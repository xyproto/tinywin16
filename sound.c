#include "window.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  MAXWAVE = 8,
  MAXMEDIA = 8,
  MAXBEAT = 16,
  MAXTONE = 256,
  RATE = 44100,
  FOREVER = -1,
  WAVE = 0x100,
  MIDI = 0x200,
  DONE = 1,
  PREPARED = 2,
  TO_WINDOW = 1,
  TO_TASK = 2,
  TO_FUNCTION = 3,
  WOM_OPEN = 0x3bb,
  WOM_CLOSE,
  WOM_DONE,
  MOM_OPEN = 0x3c7,
  MOM_CLOSE,
  MOM_DONE,
  MCINOTIFY = 0x3b9
};

typedef struct Block {
  struct Block *next;
  uint8_t *data;
  uint32_t size, loops, target, user, param;
  uint16_t to, msg, wp;
} Block;

typedef struct {
  bool used, paused;
  SDL_AudioStream *stream;
  SDL_AudioSpec spec;
  Block *head, *tail;
  uint32_t at, target, user;
  uint64_t played;
  uint16_t to;
} Wave;

typedef struct {
  uint64_t tick, frame;
  uint32_t order, msg, data, size;
} Event;

typedef struct {
  bool used, midi, playing, paused;
  char name[64];
  Wave wave;
  uint8_t *file;
  uint32_t size;
  Event *events;
  uint32_t count, at;
  uint64_t frame, end, length, first;
  Block *notice;
} Media;

typedef struct {
  uint32_t proc, user;
  uint16_t delay;
  bool again;
  uint64_t due;
} Beat;

typedef struct {
  double hz;
  int ms, rest, volume;
} Tone;

static Wave waves[MAXWAVE], effect, speaker;
static Media media[MAXMEDIA];
static Beat beats[MAXBEAT];
static Tone tones[MAXTONE];
static int ntones, tempo = 120, loudness = 128, style, raise_by;
static uint32_t wave_volume = 0xffffffff, midi_volume = 0xffffffff;
static Block *finished, *finished_tail;
static SDL_SpinLock finished_lock;
static SDL_AtomicInt pending;

static struct {
  bool used;
  uint32_t target, user;
  uint16_t to;
} synths[4];

static struct {
  void *settings, *synth;
  SDL_AudioStream *stream;
  int (*fluid_audio_driver_register)(const char **);
  void *(*new_fluid_settings)(void);
  int (*fluid_settings_setnum)(void *, const char *, double);
  int (*fluid_settings_setint)(void *, const char *, int);
  void *(*new_fluid_synth)(void *);
  void (*delete_fluid_synth)(void *);
  int (*fluid_synth_sfload)(void *, const char *, int);
  int (*fluid_synth_noteon)(void *, int, int, int);
  int (*fluid_synth_noteoff)(void *, int, int);
  int (*fluid_synth_key_pressure)(void *, int, int, int);
  int (*fluid_synth_cc)(void *, int, int, int);
  int (*fluid_synth_program_change)(void *, int, int);
  int (*fluid_synth_channel_pressure)(void *, int, int);
  int (*fluid_synth_pitch_bend)(void *, int, int);
  int (*fluid_synth_sysex)(void *, const char *, int, char *, int *, int *,
                           int);
  int (*fluid_synth_system_reset)(void *);
  int (*fluid_synth_all_notes_off)(void *, int);
  int (*fluid_synth_all_sounds_off)(void *, int);
  void (*fluid_synth_set_gain)(void *, float);
  int (*fluid_synth_write_s16)(void *, int, void *, int, int, void *, int, int);
} fluid;

static void *room(uint32_t p, uint32_t n) {
  uint32_t size = segment_size(p >> 16), at = p & 0xffff;
  return p >> 16 && at <= size && n <= size - at ? far(p) : NULL;
}

static bool audio(void) {
  if (SDL_WasInit(SDL_INIT_AUDIO))
    return true;
  SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "pipewire", SDL_HINT_DEFAULT);
  if (SDL_InitSubSystem(SDL_INIT_AUDIO))
    return true;
  SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
  return SDL_InitSubSystem(SDL_INIT_AUDIO);
}

static float gain(uint32_t volume) {
  return ((volume & 0xffff) + (volume >> 16)) / 131070.0f;
}

static void finish(Block *b) {
  SDL_free(b->data);
  b->data = NULL, b->next = NULL;
  if (!b->to && !b->param) {
    free(b);
    return;
  }
  SDL_LockSpinlock(&finished_lock);
  if (finished_tail)
    finished_tail->next = b;
  else
    finished = b;
  finished_tail = b;
  SDL_UnlockSpinlock(&finished_lock);
  SDL_SetAtomicInt(&pending, 1);
  SDL_Event e = {.type = SDL_EVENT_USER};
  SDL_PushEvent(&e);
}

static Block *notice(uint16_t to, uint32_t target, uint32_t user, uint16_t msg,
                     uint16_t wp, uint32_t param) {
  Block *b = calloc(1, sizeof(*b));
  if (!b)
    fatal("out of memory");
  b->to = to, b->target = target, b->user = user;
  b->msg = msg, b->wp = wp, b->param = param;
  return b;
}

static void tell(const Block *b) {
  if (b->msg == WOM_DONE || b->msg == MOM_DONE) {
    uint8_t *h = room(b->param, 20);
    if (h)
      put32(h + 16, (get32(h + 16) & ~(b->msg == WOM_DONE ? 16 : 4)) | DONE);
  }
  if (b->to == TO_WINDOW && (!b->target || window(b->target))) {
    post(b->target, b->msg, b->wp, b->param, 0);
  } else if (b->to == TO_TASK) {
    post(0, b->msg, b->wp, b->param, 0);
  } else if (b->to == TO_FUNCTION && room(b->target, 1)) {
    uint16_t arg[] = {
        b->wp, b->msg, b->user >> 16, b->user, b->param >> 16, b->param, 0, 0};
    call16(b->target, 8, arg);
  }
}

static uint64_t next_beat(void) {
  uint64_t due = UINT64_MAX;
  for (Beat *b = beats; b < beats + MAXBEAT; b++)
    if (b->proc)
      due = SDL_min(due, b->due);
  return due;
}

static int nbeats;

bool sound_due(void) {
  return SDL_GetAtomicInt(&pending) ||
         (nbeats && SDL_GetTicks() >= next_beat());
}

int sound_wait(int ms) {
  if (SDL_GetAtomicInt(&pending))
    return 0;
  return nbeats ? (int)SDL_clamp((int64_t)(next_beat() - SDL_GetTicks()), 0, ms)
                : ms;
}

void sound_pump(void) {
  static bool inside;
  if (inside || !sound_due())
    return;
  inside = true;
  for (;;) {
    SDL_LockSpinlock(&finished_lock);
    Block *b = finished;
    if (b && !(finished = b->next))
      finished_tail = NULL;
    if (!b)
      SDL_SetAtomicInt(&pending, 0);
    SDL_UnlockSpinlock(&finished_lock);
    if (!b)
      break;
    tell(b);
    free(b);
  }
  for (Beat *b = beats; b < beats + MAXBEAT; b++)
    for (int i = 0; b->proc && i < 8 && SDL_GetTicks() >= b->due; i++) {
      Beat now = *b;
      if (b->again)
        b->due += b->delay;
      else
        b->proc = 0, nbeats--;
      if (!room(now.proc, 1))
        break;
      uint16_t arg[] = {b - beats + 1, 0, now.user >> 16, now.user, 0, 0, 0, 0};
      call16(now.proc, 8, arg);
    }
  for (Beat *b = beats; b < beats + MAXBEAT; b++)
    if (b->proc && SDL_GetTicks() >= b->due + 100)
      b->due = SDL_GetTicks() + b->delay;
  inside = false;
}

static void SDLCALL feed(void *data, SDL_AudioStream *s, int need, int total) {
  Wave *w = data;
  uint32_t frame = SDL_AUDIO_FRAMESIZE(w->spec);
  (void)total;
  if (need <= 0 || !w->head || w->paused)
    return;
  while (need > 0 && w->head) {
    Block *b = w->head;
    uint32_t n = SDL_min(b->size - w->at, (need + frame - 1) / frame * frame);
    if (n)
      SDL_PutAudioStreamData(s, b->data + w->at, n);
    need -= n, w->at += n, w->played += n;
    if (w->at < b->size)
      continue;
    w->at = 0;
    if (b->size && b->loops > 1) {
      b->loops -= b->loops != (uint32_t)FOREVER;
      continue;
    }
    if (!(w->head = b->next))
      w->tail = NULL;
    finish(b);
  }
  if (!w->head)
    SDL_FlushAudioStream(s);
}

static bool wave_open(Wave *w, const SDL_AudioSpec *spec) {
  if (w->stream && !memcmp(&w->spec, spec, sizeof(*spec)))
    return true;
  SDL_DestroyAudioStream(w->stream);
  w->spec = *spec;
  w->stream = audio() ? SDL_OpenAudioDeviceStream(
                            SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, spec, feed, w)
                      : NULL;
  if (!w->stream)
    return false;
  SDL_SetAudioStreamGain(w->stream, gain(wave_volume));
  return SDL_ResumeAudioStreamDevice(w->stream);
}

static void wave_reset(Wave *w, uint16_t result) {
  if (!w->stream)
    return;
  SDL_LockAudioStream(w->stream);
  Block *b = w->head;
  w->head = w->tail = NULL;
  w->at = 0, w->played = 0;
  SDL_ClearAudioStream(w->stream);
  SDL_UnlockAudioStream(w->stream);
  while (b) {
    Block *next = b->next;
    if (b->msg == MCINOTIFY)
      b->wp = result;
    finish(b);
    b = next;
  }
}

static void wave_close(Wave *w) {
  wave_reset(w, 4);
  SDL_DestroyAudioStream(w->stream);
  *w = (Wave){0};
}

static void wave_add(Wave *w, Block *b) {
  b->size -= b->size % SDL_AUDIO_FRAMESIZE(w->spec);
  SDL_LockAudioStream(w->stream);
  if (w->tail)
    w->tail->next = b;
  else
    w->head = b;
  w->tail = b;
  SDL_UnlockAudioStream(w->stream);
}

static bool wave_busy(Wave *w) {
  if (!w->stream)
    return false;
  SDL_LockAudioStream(w->stream);
  bool busy = w->head || SDL_GetAudioStreamAvailable(w->stream) > 0;
  SDL_UnlockAudioStream(w->stream);
  return busy;
}

static uint32_t play(uint32_t name, uint16_t instance, uint32_t flags) {
  SDL_AudioSpec spec;
  SDL_IOStream *io = NULL;
  char path[1100];
  uint8_t *data = NULL;
  uint32_t length = 0;
  if (flags & 16 && wave_busy(&effect))
    return 0;
  wave_reset(&effect, 0);
  if (!name)
    return 1;
  if ((flags & 0x40004) == 0x40004) {
    uint32_t kind = push_text("WAVE", 0), size;
    uint8_t *p = find_resource(instance, kind, name, &size);
    pop_text(5);
    io = p ? SDL_IOFromConstMem(p, size) : NULL;
  } else if (flags & 4) {
    uint8_t *p = room(name, 12);
    io = p ? SDL_IOFromConstMem(
                 p, SDL_min(get32(p + 4) + 8,
                            segment_size(name >> 16) - (name & 0xffff)))
           : NULL;
  } else if (room(name, 1) && dos_path(far(name), path)) {
    io = SDL_IOFromFile(path, "rb");
  }
  if (!io || !SDL_LoadWAV_IO(io, true, &spec, &data, &length))
    return 0;
  if (!length || !wave_open(&effect, &spec)) {
    SDL_free(data);
    return 0;
  }
  Block *b = notice(0, 0, 0, 0, 0, 0);
  b->data = data, b->size = length;
  b->loops = (flags & 9) == 9 ? FOREVER : 1;
  wave_add(&effect, b);
  for (int i = 0; !(flags & 1) && i < 1000 && wave_busy(&effect); i++)
    SDL_Delay(10);
  return 1;
}

static uint32_t sndPlaySound(uint8_t *a) { return play(D(2), 0, W(0)); }
static uint32_t PlaySound(uint8_t *a) { return play(D(6), W(4), D(0)); }

static Wave *wave_of(uint16_t h) {
  return h >= WAVE && h < WAVE + MAXWAVE && waves[h - WAVE].used
             ? &waves[h - WAVE]
             : NULL;
}

static uint32_t waveOutGetNumDevs(uint8_t *a) {
  (void)a;
  return audio();
}

static bool device(uint16_t id) { return !id || id == 0xffff; }

static void device_name(uint8_t *p, const char *name) {
  put16(p, 1), put16(p + 2, 1), put16(p + 4, 0x30a);
  SDL_strlcpy((char *)p + 6, name, 32);
}

static uint32_t waveOutGetDevCaps(uint8_t *a) {
  uint8_t caps[48] = {0}, *p = room(D(2), W(0));
  if (!device(W(6)) || !audio())
    return 2;
  if (!p)
    return 11;
  device_name(caps, "PipeWire");
  put32(caps + 38, 0xfff), put16(caps + 42, 2), put32(caps + 44, 12);
  memcpy(p, caps, SDL_min(W(0), sizeof(caps)));
  return 0;
}

static const char *trouble(uint32_t code) {
  return !code                      ? "There is no error."
         : code == 2                ? "This sound device does not exist."
         : code == 5                ? "This sound device is not open."
         : code == 6                ? "No sound is available."
         : code == 32               ? "This sound format is not supported."
         : code == 33 || code == 65 ? "The sound is still playing."
                                    : "This sound could not be played.";
}

static uint32_t error_text(uint8_t *a) {
  char *p = W(0) ? room(D(2), W(0)) : NULL;
  if (!p)
    return 11;
  SDL_strlcpy(p, trouble(W(6)), W(0));
  return 0;
}

static uint32_t waveOutOpen(uint8_t *a) {
  uint32_t flags = D(0);
  uint8_t *f = room(D(12), 14), *out = room(D(18), 2);
  if (!device(W(16)))
    return 2;
  if (!f || (!out && !(flags & 1)))
    return 11;
  int channels = get16(f + 2), align = get16(f + 12),
      bits = channels ? align * 8 / channels : 0;
  SDL_AudioSpec spec = {bits == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE, channels,
                        get32(f + 4)};
  if (get16(f) != 1 || channels < 1 || channels > 2 ||
      (bits != 8 && bits != 16) || spec.freq < 1000 || spec.freq > 192000)
    return 32;
  if (flags & 1)
    return 0;
  for (int i = 0; i < MAXWAVE; i++) {
    Wave *w = &waves[i];
    if (w->used)
      continue;
    if (!wave_open(w, &spec))
      return 6;
    w->used = true;
    w->to = flags >> 16 & 7, w->target = D(8), w->user = D(4);
    put16(out, WAVE + i);
    finish(notice(w->to, w->target, w->user, WOM_OPEN, WAVE + i, 0));
    return 0;
  }
  return 4;
}

static uint32_t waveOutClose(uint8_t *a) {
  Wave *w = wave_of(W(0));
  if (!w)
    return 5;
  SDL_LockAudioStream(w->stream);
  bool busy = w->head;
  SDL_UnlockAudioStream(w->stream);
  if (busy)
    return 33;
  Block *b = notice(w->to, w->target, w->user, WOM_CLOSE, W(0), 0);
  for (int i = 0; i < 50 && wave_busy(w); i++)
    SDL_Delay(2);
  wave_close(w);
  finish(b);
  return 0;
}

static uint32_t prepare(uint8_t *a) {
  uint8_t *p = room(D(2), 20);
  if (!p)
    return 11;
  put32(p + 16, (get32(p + 16) & ~DONE) | PREPARED);
  return 0;
}

static uint32_t waveOutUnprepareHeader(uint8_t *a) {
  uint8_t *p = room(D(2), 20);
  if (!p)
    return 11;
  if (get32(p + 16) & 16)
    return 33;
  put32(p + 16, get32(p + 16) & ~PREPARED);
  return 0;
}

static uint32_t waveOutWrite(uint8_t *a) {
  Wave *w = wave_of(W(6));
  uint8_t *h = room(D(2), 24);
  if (!w)
    return 5;
  if (!h)
    return 11;
  uint32_t flags = get32(h + 16), size = get32(h + 4);
  uint8_t *p = room(get32(h), size);
  if (!(flags & PREPARED))
    return 34;
  if (!p)
    return 11;
  Block *b = notice(w->to, w->target, w->user, WOM_DONE, W(6), D(2));
  if (!(b->data = SDL_malloc(size + 1))) {
    free(b);
    return 7;
  }
  memcpy(b->data, p, size);
  b->size = size;
  b->loops = (flags & 12) == 12 ? get32(h + 20) : 1;
  put32(h + 16, (flags & ~DONE) | 16);
  wave_add(w, b);
  return 0;
}

static uint32_t waveOutPause(uint8_t *a) {
  Wave *w = wave_of(W(0));
  if (w)
    w->paused = true;
  return w ? 0 : 5;
}

static uint32_t waveOutRestart(uint8_t *a) {
  Wave *w = wave_of(W(0));
  if (w)
    w->paused = false;
  return w ? 0 : 5;
}

static uint32_t waveOutReset(uint8_t *a) {
  Wave *w = wave_of(W(0));
  if (!w)
    return 5;
  wave_reset(w, 0);
  w->paused = false;
  return 0;
}

static uint32_t waveOutBreakLoop(uint8_t *a) {
  Wave *w = wave_of(W(0));
  if (!w)
    return 5;
  SDL_LockAudioStream(w->stream);
  if (w->head)
    w->head->loops = 1;
  SDL_UnlockAudioStream(w->stream);
  return 0;
}

static uint32_t waveOutGetPosition(uint8_t *a) {
  Wave *w = wave_of(W(6));
  uint8_t *p = room(D(2), 6);
  if (!w)
    return 5;
  if (!p)
    return 11;
  SDL_LockAudioStream(w->stream);
  uint64_t bytes = w->played;
  SDL_UnlockAudioStream(w->stream);
  uint64_t frames = bytes / SDL_AUDIO_FRAMESIZE(w->spec);
  if (get16(p) == 1)
    put32(p + 2, frames * 1000 / w->spec.freq);
  else if (get16(p) == 2)
    put32(p + 2, frames);
  else
    put16(p, 4), put32(p + 2, bytes);
  return 0;
}

static uint32_t get_volume(uint8_t *a, uint32_t volume) {
  uint8_t *p = room(D(0), 4);
  if (p)
    put32(p, volume);
  return p ? 0 : 11;
}

static uint32_t waveOutGetVolume(uint8_t *a) {
  return get_volume(a, wave_volume);
}

static uint32_t waveOutSetVolume(uint8_t *a) {
  wave_volume = D(0);
  for (Wave *w = waves; w < waves + MAXWAVE; w++)
    if (w->stream)
      SDL_SetAudioStreamGain(w->stream, gain(wave_volume));
  for (Media *m = media; m < media + MAXMEDIA; m++)
    if (m->wave.stream)
      SDL_SetAudioStreamGain(m->wave.stream, gain(wave_volume));
  if (effect.stream)
    SDL_SetAudioStreamGain(effect.stream, gain(wave_volume));
  return 0;
}

static uint32_t get_id(uint8_t *a) {
  uint8_t *p = room(D(0), 2);
  if (p)
    put16(p, 0);
  return p ? 0 : 11;
}

static const char *soundfont(void) {
  static const char *const files[] = {
      "/usr/share/soundfonts/default.sf2",
      "/usr/share/soundfonts/default.sf3",
      "/usr/share/sounds/sf2/default-GM.sf2",
      "/usr/share/sounds/sf3/default-GM.sf3",
      "/usr/share/soundfonts/FluidR3_GM.sf2",
      "/usr/share/sounds/sf2/FluidR3_GM.sf2",
      "/usr/local/share/soundfonts/default.sf2",
  };
  for (size_t i = 0; i < SDL_arraysize(files); i++)
    if (SDL_GetPathInfo(files[i], NULL))
      return files[i];
  return NULL;
}

static bool load_fluidsynth(void) {
  static bool tried, found;
  static const char *const names[] = {"libfluidsynth.so.3",
                                      "libfluidsynth.so.2", "libfluidsynth.so"};
  if (tried)
    return found;
  tried = true;
  SDL_SharedObject *lib = NULL;
  SDL_FunctionPointer entry;
  for (size_t i = 0; soundfont() && !lib && i < SDL_arraysize(names); i++)
    lib = SDL_LoadObject(names[i]);
  if (!lib)
    return false;
#define GET(f)                                                                 \
  ((entry = SDL_LoadFunction(lib, #f)) &&                                      \
   memcpy(&fluid.f, &entry, sizeof(entry)))
  found = GET(fluid_audio_driver_register) && GET(new_fluid_settings) &&
          GET(fluid_settings_setnum) && GET(fluid_settings_setint) &&
          GET(new_fluid_synth) && GET(delete_fluid_synth) &&
          GET(fluid_synth_sfload) && GET(fluid_synth_noteon) &&
          GET(fluid_synth_noteoff) && GET(fluid_synth_key_pressure) &&
          GET(fluid_synth_cc) && GET(fluid_synth_program_change) &&
          GET(fluid_synth_channel_pressure) && GET(fluid_synth_pitch_bend) &&
          GET(fluid_synth_sysex) && GET(fluid_synth_system_reset) &&
          GET(fluid_synth_all_notes_off) && GET(fluid_synth_all_sounds_off) &&
          GET(fluid_synth_set_gain) && GET(fluid_synth_write_s16);
#undef GET
  return found;
}

static void sysex(const uint8_t *p, uint32_t n) {
  if (n && p[0] == 0xf0)
    p++, n--;
  if (n && p[n - 1] == 0xf7)
    n--;
  if (n)
    fluid.fluid_synth_sysex(fluid.synth, (const char *)p, n, NULL, NULL, NULL,
                            0);
}

static void short_message(uint32_t m) {
  int c = m & 15, x = m >> 8 & 127, y = m >> 16 & 127;
  void *s = fluid.synth;
  switch (m & 0xf0) {
  case 0x80:
    fluid.fluid_synth_noteoff(s, c, x);
    break;
  case 0x90:
    fluid.fluid_synth_noteon(s, c, x, y);
    break;
  case 0xa0:
    fluid.fluid_synth_key_pressure(s, c, x, y);
    break;
  case 0xb0:
    fluid.fluid_synth_cc(s, c, x, y);
    break;
  case 0xc0:
    fluid.fluid_synth_program_change(s, c, x);
    break;
  case 0xd0:
    fluid.fluid_synth_channel_pressure(s, c, x);
    break;
  case 0xe0:
    fluid.fluid_synth_pitch_bend(s, c, x | y << 7);
    break;
  }
}

static int message_size(uint8_t status) {
  return status < 0xf0                      ? (status & 0xe0) == 0xc0 ? 1 : 2
         : status == 0xf1 || status == 0xf3 ? 1
         : status == 0xf2                   ? 2
                                            : 0;
}

static void song_send(const Media *m, const Event *e, bool silent) {
  if (e->size)
    sysex(m->file + e->data, e->size);
  else if (!silent || (e->msg & 0xf0) > 0xa0)
    short_message(e->msg);
}

static void song_end(Media *m, uint16_t result) {
  Block *b = m->notice;
  m->playing = false, m->notice = NULL;
  if (b) {
    b->wp = result;
    finish(b);
  }
}

static int song_step(Media *m, int frames) {
  while (m->playing && m->at < m->count && m->events[m->at].frame <= m->frame &&
         m->frame < m->end)
    song_send(m, &m->events[m->at++], false);
  if (m->playing && m->frame >= m->end) {
    fluid.fluid_synth_all_notes_off(fluid.synth, -1);
    song_end(m, 1);
  }
  if (!m->playing)
    return frames;
  uint64_t next =
      m->at < m->count ? SDL_min(m->events[m->at].frame, m->end) : m->end;
  return SDL_clamp((int64_t)(next - m->frame), 1, frames);
}

static void SDLCALL render(void *data, SDL_AudioStream *s, int need,
                           int total) {
  int16_t out[1024];
  (void)data, (void)total;
  while (need > 0) {
    int n = 512;
    for (Media *m = media; m < media + MAXMEDIA; m++)
      if (m->midi && m->playing)
        n = song_step(m, n);
    fluid.fluid_synth_write_s16(fluid.synth, n, out, 0, 2, out, 1, 2);
    for (Media *m = media; m < media + MAXMEDIA; m++)
      if (m->midi && m->playing)
        m->frame += n;
    SDL_PutAudioStreamData(s, out, n * 4);
    need -= n * 4;
  }
}

static void midi_gain(void) {
  fluid.fluid_synth_set_gain(fluid.synth, 0.6f * gain(midi_volume));
}

static bool music(void) {
  static bool tried;
  SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, RATE};
  if (tried)
    return fluid.stream;
  tried = true;
  if (!load_fluidsynth() || !audio())
    return false;
  static const char *none[] = {NULL};
  fluid.fluid_audio_driver_register(none);
  fluid.settings = fluid.new_fluid_settings();
  if (!fluid.settings)
    return false;
  fluid.fluid_settings_setnum(fluid.settings, "synth.sample-rate", RATE);
  fluid.fluid_settings_setint(fluid.settings, "synth.dynamic-sample-loading",
                              1);
  fluid.fluid_settings_setint(fluid.settings, "synth.polyphony", 64);
#ifdef __i386__
  fluid.fluid_settings_setint(fluid.settings, "synth.reverb.active", 0);
  fluid.fluid_settings_setint(fluid.settings, "synth.chorus.active", 0);
#endif
  fluid.synth = fluid.new_fluid_synth(fluid.settings);
  if (!fluid.synth)
    return false;
  if (fluid.fluid_synth_sfload(fluid.synth, soundfont(), 1) < 0) {
    fluid.delete_fluid_synth(fluid.synth);
    fluid.synth = NULL;
    return false;
  }
  midi_gain();
  fluid.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                           &spec, render, NULL);
  return fluid.stream;
}

static void music_needed(void) {
  bool any = false;
  for (size_t i = 0; i < SDL_arraysize(synths); i++)
    any |= synths[i].used;
  for (Media *m = media; m < media + MAXMEDIA; m++)
    any |= m->used && m->midi;
  if (any)
    SDL_ResumeAudioStreamDevice(fluid.stream);
  else
    SDL_PauseAudioStreamDevice(fluid.stream);
}

static uint32_t midiOutGetNumDevs(uint8_t *a) {
  (void)a;
  return load_fluidsynth() && audio();
}

static uint32_t midiOutGetDevCaps(uint8_t *a) {
  uint8_t caps[50] = {0}, *p = room(D(2), W(0));
  if (!device(W(6)) || !midiOutGetNumDevs(a))
    return 2;
  if (!p)
    return 11;
  device_name(caps, "FluidSynth");
  put16(caps + 38, 2), put16(caps + 40, 64), put16(caps + 42, 64);
  put16(caps + 44, 0xffff), put32(caps + 46, 3);
  memcpy(p, caps, SDL_min(W(0), sizeof(caps)));
  return 0;
}

static int synth_of(uint16_t h) {
  return h >= MIDI && h < MIDI + SDL_arraysize(synths) && synths[h - MIDI].used
             ? h - MIDI
             : -1;
}

static uint32_t midiOutOpen(uint8_t *a) {
  uint8_t *out = room(D(14), 2);
  if (!device(W(12)))
    return 2;
  if (!out)
    return 11;
  if (!music())
    return 6;
  for (size_t i = 0; i < SDL_arraysize(synths); i++)
    if (!synths[i].used) {
      synths[i].used = true;
      synths[i].to = D(0) >> 16 & 7;
      synths[i].target = D(8), synths[i].user = D(4);
      put16(out, MIDI + i);
      music_needed();
      finish(notice(synths[i].to, synths[i].target, synths[i].user, MOM_OPEN,
                    MIDI + i, 0));
      return 0;
    }
  return 4;
}

static uint32_t midiOutClose(uint8_t *a) {
  int i = synth_of(W(0));
  if (i < 0)
    return 5;
  fluid.fluid_synth_all_notes_off(fluid.synth, -1);
  synths[i].used = false;
  music_needed();
  finish(notice(synths[i].to, synths[i].target, synths[i].user, MOM_CLOSE, W(0),
                0));
  return 0;
}

static uint32_t midiOutReset(uint8_t *a) {
  if (synth_of(W(0)) < 0)
    return 5;
  for (int c = 0; c < 16; c++)
    fluid.fluid_synth_cc(fluid.synth, c, 64, 0);
  fluid.fluid_synth_all_notes_off(fluid.synth, -1);
  return 0;
}

static uint32_t midiOutShortMsg(uint8_t *a) {
  if (synth_of(W(4)) < 0)
    return 5;
  short_message(D(0));
  return 0;
}

static uint32_t midiOutUnprepareHeader(uint8_t *a) {
  uint8_t *p = room(D(2), 20);
  if (!p)
    return 11;
  put32(p + 16, get32(p + 16) & ~PREPARED);
  return 0;
}

static uint32_t midiOutLongMsg(uint8_t *a) {
  int s = synth_of(W(6));
  uint8_t *h = room(D(2), 20);
  if (s < 0)
    return 5;
  if (!h)
    return 11;
  uint32_t size = get32(h + 4), status = 0;
  uint8_t *p = room(get32(h), size);
  if (!(get32(h + 16) & PREPARED))
    return 64;
  if (!p)
    return 11;
  for (uint32_t i = 0; i < size;) {
    if (p[i] == 0xf0) {
      uint32_t n = 1;
      while (i + n < size && p[i + n - 1] != 0xf7)
        n++;
      sysex(p + i, n);
      i += n;
      continue;
    }
    if (p[i] & 0x80)
      status = p[i++];
    uint32_t n = message_size(status);
    if (!status || i + n > size)
      break;
    short_message(status | (n > 0 ? p[i] << 8 : 0) |
                  (n > 1 ? p[i + 1] << 16 : 0));
    i += n;
    if (!n)
      status = 0;
  }
  put32(h + 16, get32(h + 16) & ~DONE);
  finish(notice(synths[s].to, synths[s].target, synths[s].user, MOM_DONE, W(6),
                D(2)));
  return 0;
}

static uint32_t midiOutGetVolume(uint8_t *a) {
  return get_volume(a, midi_volume);
}

static uint32_t midiOutSetVolume(uint8_t *a) {
  midi_volume = D(0);
  if (fluid.synth)
    midi_gain();
  return 0;
}

static uint32_t big(const uint8_t *p, int n) {
  uint32_t v = 0;
  while (n--)
    v = v << 8 | *p++;
  return v;
}

static uint32_t variable(const uint8_t *p, uint32_t *at, uint32_t end) {
  uint32_t v = 0;
  for (int i = 0; i < 4 && *at < end; i++) {
    uint8_t c = p[(*at)++];
    v = v << 7 | (c & 127);
    if (!(c & 128))
      break;
  }
  return v;
}

static int SDLCALL earlier(const void *x, const void *y) {
  const Event *a = x, *b = y;
  return a->tick != b->tick    ? (a->tick < b->tick ? -1 : 1)
         : a->order < b->order ? -1
                               : a->order > b->order;
}

static bool song_add(Media *m, uint32_t *space, Event e) {
  if (m->count == *space) {
    *space = *space ? *space * 2 : 1024;
    Event *more = realloc(m->events, *space * sizeof(Event));
    if (!more)
      return false;
    m->events = more;
  }
  e.order = m->count;
  m->events[m->count++] = e;
  return true;
}

static bool song_load(Media *m) {
  const uint8_t *p = m->file;
  uint32_t size = m->size, at = 0, space = 0;
  if (size > 20 && !memcmp(p, "RIFF", 4))
    for (at = 12; at + 8 < size && memcmp(p + at, "data", 4);)
      at += SDL_min(8 + ((get32(p + at + 4) + 1) & ~1u), size - at);
  at += at ? 8 : 0;
  if (at + 14 > size || memcmp(p + at, "MThd", 4))
    return false;
  uint32_t division = big(p + at + 12, 2), head = big(p + at + 4, 4);
  bool smpte = division & 0x8000;
  if (smpte)
    division = (256 - (division >> 8)) * (division & 255);
  if (!division || head > size - at - 8)
    return false;
  at += 8 + head;
  while (at + 8 <= size) {
    bool track = !memcmp(p + at, "MTrk", 4);
    uint32_t end = at + 8 + SDL_min(big(p + at + 4, 4), size - at - 8);
    uint64_t tick = 0;
    uint8_t status = 0;
    at += 8;
    while (track && at < end) {
      tick += variable(p, &at, end);
      if (at >= end)
        break;
      if (p[at] & 0x80)
        status = p[at++];
      Event e = {.tick = tick};
      if (status >= 0xf0) {
        uint8_t meta = status == 0xff && at < end ? p[at++] : 0;
        uint32_t n = variable(p, &at, end);
        n = SDL_min(n, end - at);
        if (status == 0xff && meta == 0x51 && n >= 3)
          e.msg = 0xff | big(p + at, 3) << 8;
        else if (status == 0xff && meta == 0x2f)
          e.msg = 0xf8;
        else if (status == 0xf0)
          e.data = at, e.size = n;
        at += n;
        status = 0;
        if ((e.msg || e.size) && !song_add(m, &space, e))
          return false;
        if (e.msg == 0xf8)
          break;
        continue;
      }
      uint32_t n = message_size(status);
      if (!status || n > end - at)
        break;
      e.msg = status | p[at] << 8 | (n > 1 ? p[at + 1] << 16 : 0);
      at += n;
      if (!song_add(m, &space, e))
        return false;
    }
    at = end;
  }
  if (!m->count)
    return false;
  SDL_qsort(m->events, m->count, sizeof(Event), earlier);
  double now = 0, each = (double)RATE / division * (smpte ? 1 : 0.5);
  uint64_t tick = 0;
  uint32_t kept = 0;
  for (uint32_t i = 0; i < m->count; i++) {
    Event e = m->events[i];
    now += (e.tick - tick) * each;
    now = SDL_min(now, 86400.0 * RATE);
    tick = e.tick;
    e.frame = m->length = (uint64_t)now;
    if ((e.msg & 0xff) == 0xff && !smpte)
      each = (double)RATE / division * (e.msg >> 8) / 1e6;
    if ((e.msg & 0xff) < 0xf0)
      m->events[kept++] = e;
  }
  m->count = kept;
  return true;
}

static void music_lock(const Media *m) {
  if (m->midi)
    SDL_LockAudioStream(fluid.stream);
}
static void music_unlock(const Media *m) {
  if (m->midi)
    SDL_UnlockAudioStream(fluid.stream);
}

static uint64_t to_units(const Media *m, uint32_t ms) {
  return m->midi ? (uint64_t)ms * RATE / 1000
                 : (uint64_t)ms * m->wave.spec.freq / 1000 *
                       SDL_AUDIO_FRAMESIZE(m->wave.spec);
}

static uint32_t to_ms(const Media *m, uint64_t units) {
  return m->midi ? (units * 1000 + RATE - 1) / RATE
                 : units / SDL_AUDIO_FRAMESIZE(m->wave.spec) * 1000 /
                       m->wave.spec.freq;
}

static bool media_playing(Media *m) {
  if (!m->midi) {
    SDL_LockAudioStream(m->wave.stream);
    bool on = m->wave.head;
    SDL_UnlockAudioStream(m->wave.stream);
    return on;
  }
  music_lock(m);
  bool on = m->playing || m->paused;
  music_unlock(m);
  return on;
}

static uint64_t media_at(Media *m) {
  uint64_t at;
  if (m->midi) {
    music_lock(m);
    at = m->frame;
    music_unlock(m);
  } else {
    SDL_LockAudioStream(m->wave.stream);
    at = m->first + m->wave.played;
    SDL_UnlockAudioStream(m->wave.stream);
  }
  return SDL_min(at, m->length);
}

static void media_stop(Media *m, uint16_t result) {
  if (m->midi) {
    music_lock(m);
    if (m->playing)
      fluid.fluid_synth_all_notes_off(fluid.synth, -1);
    song_end(m, result);
    music_unlock(m);
  } else {
    m->first = media_at(m);
    wave_reset(&m->wave, result);
    m->wave.paused = false;
  }
  m->paused = false;
}

static void media_seek(Media *m, uint64_t to) {
  media_stop(m, 4);
  to = SDL_min(to, m->length);
  if (!m->midi) {
    m->first = to - to % SDL_AUDIO_FRAMESIZE(m->wave.spec);
    return;
  }
  music_lock(m);
  if (to < m->frame || !to) {
    m->at = 0;
    fluid.fluid_synth_system_reset(fluid.synth);
  }
  for (; m->at < m->count && m->events[m->at].frame < to; m->at++)
    song_send(m, &m->events[m->at], true);
  m->frame = to;
  music_unlock(m);
}

static uint16_t media_id(const Media *m) { return m - media + 1; }

static uint32_t media_play(Media *m, const uint32_t *from, const uint32_t *to,
                           bool notify, uint16_t h) {
  if ((from && to_units(m, *from) > m->length) ||
      (to && to_units(m, *to) > m->length + to_units(m, 1)))
    return 282;
  media_stop(m, notify ? 2 : 4);
  if (from)
    media_seek(m, to_units(m, *from));
  else if (media_at(m) >= m->length)
    media_seek(m, 0);
  uint64_t end = to ? SDL_min(to_units(m, *to), m->length) : m->length;
  Block *b = notice(notify ? TO_WINDOW : 0, h, 0, MCINOTIFY, 1, media_id(m));
  if (!notify)
    b->param = 0;
  if (m->midi) {
    music_lock(m);
    m->end = end, m->playing = true, m->notice = b;
    music_unlock(m);
    return 0;
  }
  b->size = end > m->first ? end - m->first : 0;
  b->data = SDL_malloc(b->size + 1);
  if (!b->data) {
    free(b);
    return 264;
  }
  memcpy(b->data, m->file + m->first, b->size);
  b->loops = 1;
  wave_add(&m->wave, b);
  return 0;
}

static void media_wait(Media *m) {
  uint64_t limit = SDL_GetTicks() + to_ms(m, m->length) + 2000;
  while (media_playing(m) && !m->paused && SDL_GetTicks() < limit)
    SDL_Delay(5);
}

static void media_pause(Media *m, bool on) {
  if (!m->midi) {
    m->paused = m->wave.paused = on && media_playing(m);
    return;
  }
  music_lock(m);
  if (on && m->playing) {
    m->playing = false, m->paused = true;
    fluid.fluid_synth_all_notes_off(fluid.synth, -1);
  } else if (!on && m->paused) {
    m->paused = false, m->playing = true;
  }
  music_unlock(m);
}

static void media_close(Media *m) {
  media_stop(m, 4);
  bool midi = m->midi;
  music_lock(m);
  m->used = m->midi = false;
  if (midi)
    SDL_UnlockAudioStream(fluid.stream);
  wave_close(&m->wave);
  SDL_free(m->file);
  free(m->events);
  *m = (Media){0};
  if (midi)
    music_needed();
}

static Media *media_named(const char *name) {
  for (Media *m = media; m < media + MAXMEDIA; m++)
    if (m->used && !SDL_strcasecmp(m->name, name))
      return m;
  return NULL;
}

static uint32_t media_open(const char *file, const char *name, Media **out) {
  char path[1100];
  size_t size = 0;
  Media *m = media;
  while (m < media + MAXMEDIA && m->used)
    m++;
  if (media_named(name))
    return 289;
  if (m == media + MAXMEDIA)
    return 264;
  if (!dos_path(file, path))
    return 275;
  uint8_t *data = SDL_LoadFile(path, &size);
  if (!data)
    return 275;
  *m = (Media){.file = data, .size = size};
  SDL_strlcpy(m->name, name, sizeof(m->name));
  if (song_load(m)) {
    if (!music()) {
      SDL_free(m->file);
      free(m->events);
      *m = (Media){0};
      return 266;
    }
    SDL_LockAudioStream(fluid.stream);
    m->used = m->midi = true;
    SDL_UnlockAudioStream(fluid.stream);
    music_needed();
    media_seek(m, 0);
    *out = m;
    return 0;
  }
  free(m->events);
  m->events = NULL, m->count = 0;
  SDL_AudioSpec spec;
  uint8_t *sound = NULL;
  uint32_t length = 0;
  bool ok = SDL_LoadWAV_IO(SDL_IOFromConstMem(data, size), true, &spec, &sound,
                           &length);
  SDL_free(data);
  m->file = sound, m->length = length;
  if (!ok || !wave_open(&m->wave, &spec)) {
    SDL_free(sound);
    *m = (Media){0};
    return ok ? 266 : 296;
  }
  m->used = true;
  *out = m;
  return 0;
}

static int media_mode(Media *m) {
  bool on = media_playing(m);
  return m->paused && on ? 529 : on ? 526 : 525;
}

static bool media_status(Media *m, uint32_t item, uint32_t *value) {
  switch (item) {
  case 1:
    *value = to_ms(m, m->length);
    return true;
  case 2:
    *value = to_ms(m, media_at(m));
    return true;
  case 3:
  case 5:
  case 7:
  case 8:
    *value = 1;
    return true;
  case 4:
    *value = media_mode(m);
    return true;
  case 6:
    *value = 0;
    return true;
  }
  return false;
}

static uint32_t mciSendCommand(uint8_t *a) {
  uint32_t flags = D(4), id = W(10), msg = W(8), err = 0;
  uint8_t *p = D(0) ? room(D(0), msg == 0x803 ? 20 : 4) : NULL;
  bool notify = flags & 1 && p;
  uint16_t h = p ? get16(p) : 0;
  Media *m = id && id <= MAXMEDIA && media[id - 1].used ? &media[id - 1] : NULL;
  if (msg == 0x803) {
    if (!p)
      return 297;
    uint32_t kind = flags & 0x1000                                ? get16(p + 8)
                    : !(flags & 0x2000) || !room(get32(p + 8), 1) ? 0
                    : !SDL_strcasecmp(far(get32(p + 8)), "sequencer") ? 523
                    : !SDL_strcasecmp(far(get32(p + 8)), "waveaudio") ? 522
                                                                      : 1;
    if (kind && kind != 522 && kind != 523)
      return 263;
    if (kind == 523 && !midiOutGetNumDevs(a))
      return 266;
    if (!(flags & 0x200) || !room(get32(p + 12), 1))
      return kind ? 304 : 273;
    const char *file = far(get32(p + 12));
    err = media_open(
        file,
        flags & 0x400 && room(get32(p + 16), 1) ? far(get32(p + 16)) : file,
        &m);
    if (err)
      return err;
    put16(p + 4, media_id(m));
  } else if (msg == 0x804 && id == 0xffff) {
    for (Media *each = media; each < media + MAXMEDIA; each++)
      if (each->used)
        media_close(each);
    return 0;
  } else if (!m) {
    return 257;
  } else if (msg == 0x806) {
    if (flags & 12 && !room(D(0), 12))
      return 297;
    uint32_t from = flags & 4 ? get32(p + 4) : 0,
             to = flags & 8 ? get32(p + 8) : 0;
    if (!flags || !(flags & 12) || p)
      err = media_play(m, flags & 4 ? &from : NULL, flags & 8 ? &to : NULL,
                       notify, h);
    if (!err && flags & 2)
      media_wait(m);
    return err;
  } else if (msg == 0x807) {
    if (flags & 8 && !room(D(0), 8))
      return 297;
    media_seek(m, flags & 8       ? to_units(m, get32(p + 4))
                  : flags & 0x200 ? m->length
                                  : 0);
  } else if (msg == 0x804) {
    media_close(m);
  } else if (msg == 0x808) {
    media_stop(m, 4);
  } else if (msg == 0x809 || msg == 0x855) {
    media_pause(m, msg == 0x809);
  } else if (msg == 0x80d) {
    if (flags & 0x400 && room(D(0), 8) && get32(p + 4))
      return 293;
  } else if (msg == 0x814) {
    uint32_t value = 0;
    if (!room(D(0), 16))
      return 297;
    if (!(flags & 0x100))
      return 273;
    if (!(flags & 0x200) && !media_status(m, get32(p + 8), &value))
      return 274;
    put32(p + 4, value);
  } else if (msg == 0x80b) {
    if (!room(D(0), 12))
      return 297;
    uint32_t item = get32(p + 8);
    put32(p + 4, item == 4 ? (m->midi ? 523 : 522)
                           : item == 2 || item == 5 || item == 6 || item == 8);
  } else if (msg == 0x80a) {
    char *out = room(D(0), 12) ? room(get32(p + 4), get32(p + 8)) : NULL;
    if (!out)
      return 297;
    SDL_strlcpy(out,
                flags & 0x200 ? m->name
                : m->midi     ? "FluidSynth"
                              : "PipeWire",
                get32(p + 8));
  } else {
    return 274;
  }
  if (notify)
    finish(notice(TO_WINDOW, h, 0, MCINOTIFY, 1, id ? id : get16(p + 4)));
  return 0;
}

static bool word(const char **s, char *out, int size) {
  int n = 0;
  while (**s == ' ' || **s == '\t')
    ++*s;
  char quote = **s == '"' ? *(*s)++ : 0;
  bool any = quote || **s;
  for (; **s && (quote ? **s != quote : **s != ' ' && **s != '\t'); ++*s)
    if (n < size - 1)
      out[n++] = **s;
  if (quote && **s)
    ++*s;
  out[n] = 0;
  return any;
}

static bool is(const char *a, const char *b) { return !SDL_strcasecmp(a, b); }

static uint32_t command(const char *s, char *reply, int size, uint16_t h) {
  char verb[32], name[260], arg[260], kind[32] = "", alias[64] = "";
  uint32_t from = 0, to = 0, err = 0, value;
  bool has_from = false, has_to = false, notify = false, wait = false,
       start = false, end = false;
  if (!word(&s, verb, sizeof(verb)))
    return 267;
  if (!word(&s, name, sizeof(name)))
    return 292;
  const char *rest = s;
  while (word(&s, arg, sizeof(arg))) {
    if (is(arg, "notify"))
      notify = true;
    else if (is(arg, "wait"))
      wait = true;
    else if (is(arg, "type"))
      word(&s, kind, sizeof(kind));
    else if (is(arg, "alias"))
      word(&s, alias, sizeof(alias));
    else if (is(arg, "from") && word(&s, arg, sizeof(arg)))
      has_from = true, from = SDL_strtoul(arg, NULL, 10);
    else if (is(arg, "to") && word(&s, arg, sizeof(arg))) {
      start = is(arg, "start"), end = is(arg, "end");
      has_to = !start && !end, to = SDL_strtoul(arg, NULL, 10);
    }
  }
  Media *m = media_named(name);
  if (is(verb, "close") && is(name, "all")) {
    for (m = media; m < media + MAXMEDIA; m++)
      if (m->used)
        media_close(m);
    return 0;
  }
  if (is(verb, "open")) {
    char *file = strchr(name, '!');
    if (file)
      *file++ = 0, SDL_strlcpy(kind, name, sizeof(kind));
    else
      file = name;
    if (*kind && !is(kind, "sequencer") && !is(kind, "waveaudio"))
      return 263;
    if (is(file, "sequencer") || is(file, "waveaudio"))
      return 304;
    if ((err = media_open(file, *alias ? alias : file, &m)))
      return err;
    SDL_snprintf(reply, size, "%d", media_id(m));
  } else if (is(verb, "play")) {
    if (!m && (err = media_open(name, name, &m)))
      return err == 275 && !strchr(name, '.') ? 263 : err;
    err =
        media_play(m, has_from ? &from : NULL, has_to ? &to : NULL, notify, h);
    if (!err && wait)
      media_wait(m);
    return err;
  } else if (!m) {
    return 263;
  } else if (is(verb, "close")) {
    media_close(m);
  } else if (is(verb, "stop")) {
    media_stop(m, 4);
  } else if (is(verb, "pause") || is(verb, "resume")) {
    media_pause(m, is(verb, "pause"));
  } else if (is(verb, "seek")) {
    if (!start && !end && !has_to)
      return 273;
    media_seek(m, end ? m->length : start ? 0 : to_units(m, to));
  } else if (is(verb, "status")) {
    static const char *const items[] = {"length", "position", "number",
                                        "mode",   "media",    "time",
                                        "ready",  "current"};
    if (!word(&rest, arg, sizeof(arg)))
      return 273;
    uint32_t item = 0;
    while (item < SDL_arraysize(items) && !is(arg, items[item]))
      item++;
    if (!media_status(m, item + 1, &value))
      return 259;
    if (item == 3)
      SDL_strlcpy(reply,
                  value == 526   ? "playing"
                  : value == 529 ? "paused"
                                 : "stopped",
                  size);
    else if (item == 5)
      SDL_strlcpy(reply, "milliseconds", size);
    else if (item == 4 || item == 6)
      SDL_strlcpy(reply, "true", size);
    else
      SDL_snprintf(reply, size, "%u", value);
  } else if (is(verb, "capability")) {
    word(&rest, arg, sizeof(arg));
    if (is(arg, "device"))
      SDL_strlcpy(reply, m->midi ? "sequencer" : "waveaudio", size);
    else {
      bool can = is(arg, "has");
      if (can || is(arg, "can") || is(arg, "uses") || is(arg, "compound"))
        can |= is(arg, "uses") || is(arg, "compound");
      word(&rest, arg, sizeof(arg));
      can = (can && !is(arg, "video")) || is(arg, "play");
      SDL_strlcpy(reply, can ? "true" : "false", size);
    }
  } else if (is(verb, "info")) {
    word(&rest, arg, sizeof(arg));
    SDL_strlcpy(reply,
                is(arg, "file") ? m->name
                : m->midi       ? "FluidSynth"
                                : "PipeWire",
                size);
  } else if (is(verb, "set")) {
    word(&rest, arg, sizeof(arg));
    if (is(arg, "time") && word(&rest, arg, sizeof(arg)) &&
        word(&rest, arg, sizeof(arg)) && !is(arg, "ms") &&
        !is(arg, "milliseconds"))
      return 293;
  } else {
    return 261;
  }
  if (notify)
    finish(notice(TO_WINDOW, h, 0, MCINOTIFY, 1, m->used ? media_id(m) : 0));
  return 0;
}

static uint32_t mciSendString(uint8_t *a) {
  char reply[300] = "", *out = W(2) ? room(D(4), W(2)) : NULL;
  const char *s = room(D(8), 1);
  uint32_t err = s ? command(s, reply, sizeof(reply), W(0)) : 267;
  if (out)
    SDL_strlcpy(out, reply, W(2));
  return err;
}

static uint32_t mciGetDeviceID(uint8_t *a) {
  const char *name = room(D(0), 1);
  Media *m = name ? media_named(name) : NULL;
  return m ? media_id(m) : 0;
}

static uint32_t mciGetErrorString(uint8_t *a) {
  char *p = W(0) ? room(D(2), W(0)) : NULL;
  uint32_t e = D(6);
  if (p)
    SDL_strlcpy(p,
                !e                     ? ""
                : e == 257 || e == 263 ? "This device is not open."
                : e == 259 || e == 261 ? "This command is not known."
                : e == 274             ? "This device can not do that."
                : e == 275             ? "The file was not found."
                : e == 289             ? "This name is already in use."
                : e == 296             ? "This file can not be played."
                : e == 266             ? "No sound is available."
                                       : "The sound command failed.",
                W(0));
  return 1;
}

static uint32_t timeSetEvent(uint8_t *a) {
  if (!room(D(6), 1))
    return 0;
  for (int i = 0; i < MAXBEAT; i++)
    if (!beats[i].proc) {
      uint16_t delay = SDL_max(W(12), 1);
      beats[i] = (Beat){D(6), D(2), delay, W(0) & 1, SDL_GetTicks() + delay};
      nbeats++;
      return i + 1;
    }
  return 0;
}

static uint32_t timeKillEvent(uint8_t *a) {
  uint16_t i = W(0);
  if (!i || i > MAXBEAT || !beats[i - 1].proc)
    return 97;
  beats[i - 1].proc = 0;
  nbeats--;
  return 0;
}

static uint32_t OpenSound(uint8_t *a) {
  (void)a;
  ntones = 0, tempo = 120, loudness = 128, style = 0, raise_by = 0;
  return audio() ? 1 : 0xffff;
}

static uint32_t tone(double hz, double ms, double rest) {
  if (ntones == MAXTONE)
    return 0xfffc;
  tones[ntones++] =
      (Tone){hz, SDL_clamp(ms, 0, 10000), SDL_clamp(rest, 0, 10000), loudness};
  return 0;
}

static uint32_t SetVoiceNote(uint8_t *a) {
  int note = W(4), length = SDL_clamp(W(2), 1, 64), dots = SDL_min(W(0), 4);
  double ms = 240000.0 / tempo / length, more = ms;
  for (int i = 0; i < dots; i++)
    ms += more /= 2;
  if (note > 84)
    return 0xfffb;
  double rest = style == 1 ? 0 : style == 2 ? ms / 4 : ms / 8;
  return tone(note ? 440 * SDL_pow(2, (note + raise_by - 34) / 12.0) : 0,
              ms - rest, rest);
}

static uint32_t SetVoiceAccent(uint8_t *a) {
  tempo = SDL_clamp(W(6), 32, 255), loudness = SDL_min(W(4), 255);
  style = W(2), raise_by = SDL_min(W(0), 83);
  return 0;
}

static uint32_t SetVoiceSound(uint8_t *a) {
  return tone(W(4) + W(2) / 65536.0, W(0) * 54.925, 0);
}

static uint32_t SetSoundNoise(uint8_t *a) {
  return tone(-1 - (W(2) & 3), W(0) * 54.925, 0);
}

static uint32_t StartSound(uint8_t *a) {
  SDL_AudioSpec spec = {SDL_AUDIO_U8, 1, 22050};
  uint32_t size = 0, at = 0;
  double phase = 0;
  uint32_t noise = 1;
  (void)a;
  for (int i = 0; i < ntones; i++)
    size += (tones[i].ms + tones[i].rest) * 22050 / 1000;
  size = SDL_min(size, 22050 * 120);
  uint8_t *data = size && wave_open(&speaker, &spec) ? SDL_malloc(size) : NULL;
  if (!data) {
    ntones = 0;
    return 0;
  }
  memset(data, 128, size);
  for (int i = 0; i < ntones; i++) {
    const Tone *t = &tones[i];
    uint32_t n = t->ms * 22050 / 1000, quiet = t->rest * 22050 / 1000;
    int loud = t->volume / 6;
    double hz = t->hz < 0 ? 4000 / (1 << (int)(-1 - t->hz)) : t->hz;
    for (uint32_t k = 0; k < n && at < size; k++, at++) {
      phase += hz / 22050;
      if (phase >= 1) {
        phase -= SDL_floor(phase);
        noise = noise >> 1 ^ (noise & 1 ? 0xb400 : 0);
      }
      if (hz >= 20 && hz < 11025)
        data[at] = 128 + ((t->hz < 0 ? noise & 1 : phase < 0.5) ? loud : -loud);
    }
    at = SDL_min(at + quiet, size);
  }
  ntones = 0;
  Block *b = notice(0, 0, 0, 0, 0, 0);
  b->data = data, b->size = size, b->loops = 1;
  wave_add(&speaker, b);
  return 0;
}

static uint32_t StopSound(uint8_t *a) {
  (void)a;
  ntones = 0;
  wave_reset(&speaker, 0);
  return 0;
}

static uint32_t WaitSoundState(uint8_t *a) {
  (void)a;
  for (int i = 0; i < 1000 && wave_busy(&speaker); i++)
    SDL_Delay(10);
  return 0;
}

static uint32_t CountVoiceNotes(uint8_t *a) {
  (void)a;
  return ntones + wave_busy(&speaker);
}

static uint32_t Zero(uint8_t *a) {
  (void)a;
  return 0;
}

const Api sound_api[] = {
    {"SOUND", 1, "OpenSound", 0, OpenSound},
    {"SOUND", 2, "CloseSound", 0, Zero},
    {"SOUND", 3, "SetVoiceQueueSize", 4, Zero},
    {"SOUND", 4, "SetVoiceNote", 8, SetVoiceNote},
    {"SOUND", 5, "SetVoiceAccent", 10, SetVoiceAccent},
    {"SOUND", 7, "SetSoundNoise", 4, SetSoundNoise},
    {"SOUND", 8, "SetVoiceSound", 8, SetVoiceSound},
    {"SOUND", 9, "StartSound", 0, StartSound},
    {"SOUND", 10, "StopSound", 0, StopSound},
    {"SOUND", 11, "WaitSoundState", 2, WaitSoundState},
    {"SOUND", 13, "CountVoiceNotes", 2, CountVoiceNotes},
    {"MMSYSTEM", 2, "sndPlaySound", 6, sndPlaySound},
    {"MMSYSTEM", 3, "PlaySound", 10, PlaySound},
    {"MMSYSTEM", 201, "midiOutGetNumDevs", 0, midiOutGetNumDevs},
    {"MMSYSTEM", 202, "midiOutGetDevCaps", 8, midiOutGetDevCaps},
    {"MMSYSTEM", 203, "midiOutGetErrorText", 8, error_text},
    {"MMSYSTEM", 204, "midiOutOpen", 18, midiOutOpen},
    {"MMSYSTEM", 205, "midiOutClose", 2, midiOutClose},
    {"MMSYSTEM", 206, "midiOutPrepareHeader", 8, prepare},
    {"MMSYSTEM", 207, "midiOutUnprepareHeader", 8, midiOutUnprepareHeader},
    {"MMSYSTEM", 208, "midiOutShortMsg", 6, midiOutShortMsg},
    {"MMSYSTEM", 209, "midiOutLongMsg", 8, midiOutLongMsg},
    {"MMSYSTEM", 210, "midiOutReset", 2, midiOutReset},
    {"MMSYSTEM", 211, "midiOutGetVolume", 6, midiOutGetVolume},
    {"MMSYSTEM", 212, "midiOutSetVolume", 6, midiOutSetVolume},
    {"MMSYSTEM", 213, "midiOutCachePatches", 10, Zero},
    {"MMSYSTEM", 214, "midiOutCacheDrumPatches", 10, Zero},
    {"MMSYSTEM", 215, "midiOutGetID", 6, get_id},
    {"MMSYSTEM", 401, "waveOutGetNumDevs", 0, waveOutGetNumDevs},
    {"MMSYSTEM", 402, "waveOutGetDevCaps", 8, waveOutGetDevCaps},
    {"MMSYSTEM", 403, "waveOutGetErrorText", 8, error_text},
    {"MMSYSTEM", 404, "waveOutOpen", 22, waveOutOpen},
    {"MMSYSTEM", 405, "waveOutClose", 2, waveOutClose},
    {"MMSYSTEM", 406, "waveOutPrepareHeader", 8, prepare},
    {"MMSYSTEM", 407, "waveOutUnprepareHeader", 8, waveOutUnprepareHeader},
    {"MMSYSTEM", 408, "waveOutWrite", 8, waveOutWrite},
    {"MMSYSTEM", 409, "waveOutPause", 2, waveOutPause},
    {"MMSYSTEM", 410, "waveOutRestart", 2, waveOutRestart},
    {"MMSYSTEM", 411, "waveOutReset", 2, waveOutReset},
    {"MMSYSTEM", 412, "waveOutGetPosition", 8, waveOutGetPosition},
    {"MMSYSTEM", 415, "waveOutGetVolume", 6, waveOutGetVolume},
    {"MMSYSTEM", 416, "waveOutSetVolume", 6, waveOutSetVolume},
    {"MMSYSTEM", 419, "waveOutBreakLoop", 2, waveOutBreakLoop},
    {"MMSYSTEM", 420, "waveOutGetID", 6, get_id},
    {"MMSYSTEM", 602, "timeSetEvent", 14, timeSetEvent},
    {"MMSYSTEM", 603, "timeKillEvent", 2, timeKillEvent},
    {"MMSYSTEM", 701, "mciSendCommand", 12, mciSendCommand},
    {"MMSYSTEM", 702, "mciSendString", 12, mciSendString},
    {"MMSYSTEM", 703, "mciGetDeviceID", 4, mciGetDeviceID},
    {"MMSYSTEM", 706, "mciGetErrorString", 10, mciGetErrorString},
    {0},
};
