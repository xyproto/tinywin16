#include "window.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint16_t window, value;
  char name[48];
} Prop;

static Prop props[256];
static uint16_t clips[16][2], cliptext;
static bool ownclip;
static SDL_AudioStream *playing;
static uint8_t *wave;
static uint32_t wavesize;
static bool looping;

static uint32_t base(const char *name, uint8_t *a) {
  const Api *tables[] = {gdi_api, user_api, kernel_api};
  for (size_t i = 0; i < SDL_arraysize(tables); i++)
    for (const Api *f = tables[i]; f->module; f++)
      if (!strcmp(f->name, name))
        return f->fn(a);
  return 0;
}

static uint32_t base3(const char *name, uint16_t dc, int x, int y) {
  uint8_t a[6];
  put16(a, y), put16(a + 2, x), put16(a + 4, dc);
  return base(name, a);
}

#define EX(name, plain)                                                        \
  static uint32_t name(uint8_t *a) {                                           \
    uint32_t old = base(plain, a + 4);                                         \
    if (D(0))                                                                  \
      put32(P(0), old);                                                        \
    return 1;                                                                  \
  }
EX(MoveToEx, "MoveTo")
EX(SetWindowOrgEx, "SetWindowOrg")
EX(SetWindowExtEx, "SetWindowExt")
EX(SetViewportOrgEx, "SetViewportOrg")
EX(SetViewportExtEx, "SetViewportExt")
EX(GetTextExtentPoint, "GetTextExtent")

static uint32_t peek(const char *setter, uint16_t dc) {
  uint32_t old = base3(setter, dc, 0, 0);
  base3(setter, dc, (int16_t)old, (int16_t)(old >> 16));
  return old;
}

#define PEEK(name, setter)                                                     \
  static uint32_t name(uint8_t *a) { return peek(setter, W(0)); }              \
  static uint32_t name##Ex(uint8_t *a) {                                       \
    put32(P(0), peek(setter, W(4)));                                           \
    return 1;                                                                  \
  }
PEEK(GetCurrentPosition, "MoveTo")
PEEK(GetWindowOrg, "SetWindowOrg")
PEEK(GetWindowExt, "SetWindowExt")
PEEK(GetViewportOrg, "SetViewportOrg")
PEEK(GetViewportExt, "SetViewportExt")

static uint32_t nudge(const char *setter, uint16_t dc, int x, int y) {
  uint32_t old = peek(setter, dc);
  base3(setter, dc, (int16_t)old + x, (int16_t)(old >> 16) + y);
  return old;
}

static uint32_t OffsetWindowOrg(uint8_t *a) {
  return nudge("SetWindowOrg", W(4), I(2), I(0));
}
static uint32_t OffsetViewportOrg(uint8_t *a) {
  return nudge("SetViewportOrg", W(4), I(2), I(0));
}
EX(OffsetWindowOrgEx, "OffsetWindowOrg")
EX(OffsetViewportOrgEx, "OffsetViewportOrg")

static uint32_t scaled(const char *setter, uint8_t *a) {
  uint32_t old = peek(setter, W(8));
  if (W(0) && W(4))
    base3(setter, W(8), (int16_t)old * I(6) / I(4),
          (int16_t)(old >> 16) * I(2) / I(0));
  return old;
}

static uint32_t ScaleWindowExt(uint8_t *a) { return scaled("SetWindowExt", a); }
static uint32_t ScaleViewportExt(uint8_t *a) {
  return scaled("SetViewportExt", a);
}

static uint32_t LineDDA(uint8_t *a) {
  int x = I(14), y = I(12), x2 = I(10), y2 = I(8), dx = abs(x2 - x),
      dy = -abs(y2 - y), e = dx + dy;
  uint32_t proc = D(4), data = D(0);
  while (x != x2 || y != y2) {
    uint16_t arg[] = {x, y, data >> 16, data};
    call16(proc, 4, arg);
    int twice = 2 * e;
    if (twice >= dy)
      e += dy, x += x < x2 ? 1 : -1;
    if (twice <= dx)
      e += dx, y += y < y2 ? 1 : -1;
  }
  return 0;
}

static uint32_t enum_fonts(uint16_t dc, const char *face, uint32_t proc,
                           uint32_t data) {
  if (!proc || (face && *face && strcasecmp(face, "System")))
    return 1;
  uint32_t log = push_text("", 146), metrics = push_text("", 72), m = metrics;
  uint8_t arg[6];
  put32(arg, metrics);
  put16(arg + 4, dc);
  base("GetTextMetrics", arg);
  uint8_t *l = far(log);
  put16(l, get16(far(m)));
  put16(l + 2, get16((uint8_t *)far(m) + 10));
  put16(l + 8, 400);
  l[17] = 34;
  strcpy((char *)l + 18, "System");
  strcpy((char *)l + 50, "System");
  strcpy((char *)l + 114, "Regular");
  uint16_t words[] = {log >> 16, log,        metrics >> 16, metrics,
                      0,         data >> 16, data};
  uint32_t r = call16(proc, 7, words);
  pop_text(72);
  pop_text(146);
  return r;
}

static uint32_t EnumFonts(uint8_t *a) {
  return enum_fonts(W(12), P(8), D(4), D(0));
}
static uint32_t EnumFontFamilies(uint8_t *a) {
  return enum_fonts(W(12), P(8), D(4), D(0));
}

static uint32_t GetTextFace(uint8_t *a) {
  return W(4) && P(0) ? SDL_min(SDL_strlcpy(P(0), "System", W(4)), W(4) - 1u)
                      : 6;
}

static uint32_t GetCharWidth(uint8_t *a) {
  uint8_t *out = P(0);
  for (int c = W(6); out && c <= W(4); c++, out += 2) {
    uint32_t s = push_text("", 2);
    *(uint8_t *)far(s) = c;
    uint8_t arg[8];
    put16(arg, 1), put32(arg + 2, s), put16(arg + 6, W(8));
    put16(out, base("GetTextExtent", arg));
    pop_text(2);
  }
  return 1;
}

static uint32_t PolyPolygon(uint8_t *a) {
  uint8_t *counts = P(2), arg[8];
  uint32_t points = D(6);
  for (int i = 0; counts && i < I(0); i++) {
    int n = get16(counts + i * 2);
    put16(arg, n), put32(arg + 2, points), put16(arg + 6, W(10));
    base("Polygon", arg);
    points += n * 4;
  }
  return 1;
}

static uint32_t CreateDiscardableBitmap(uint8_t *a) {
  return base("CreateCompatibleBitmap", a);
}
static uint32_t One(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t Two(uint8_t *a) {
  (void)a;
  return 2;
}

static uint32_t CreateDC(uint8_t *a) {
  uint16_t none = 0;
  const char *driver = P(12);
  return driver && !strcasecmp(driver, "DISPLAY")
             ? base("GetDC", (uint8_t *)&none)
             : 0;
}

static const char *prop_name(uint32_t p, char *text) {
  if (p >> 16)
    return far(p);
  SDL_snprintf(text, 16, "#%u", p);
  return text;
}

static Prop *find_prop(uint16_t h, uint32_t name, bool add) {
  char text[16];
  const char *s = prop_name(name, text);
  Prop *unused = NULL;
  for (size_t i = 0; i < SDL_arraysize(props); i++) {
    if (!window(props[i].window))
      unused = unused ? unused : &props[i];
    else if (props[i].window == h && !strcasecmp(props[i].name, s))
      return &props[i];
  }
  if (!add || !unused || !window(h))
    return NULL;
  unused->window = h;
  SDL_strlcpy(unused->name, s, sizeof(unused->name));
  return unused;
}

static uint32_t GetProp(uint8_t *a) {
  Prop *p = find_prop(W(4), D(0), false);
  return p ? p->value : 0;
}

static uint32_t SetProp(uint8_t *a) {
  Prop *p = find_prop(W(6), D(2), true);
  if (p)
    p->value = W(0);
  return !!p;
}

static uint32_t RemoveProp(uint8_t *a) {
  Prop *p = find_prop(W(4), D(0), false);
  uint16_t old = p ? p->value : 0;
  if (p)
    *p = (Prop){0};
  return old;
}

static uint16_t *clip(uint16_t format) {
  for (size_t i = 0; i < SDL_arraysize(clips); i++)
    if (clips[i][0] == format)
      return clips[i];
  return NULL;
}

static uint32_t EmptyClipboard(uint8_t *a) {
  (void)a;
  for (size_t i = 0; i < SDL_arraysize(clips); i++)
    if (clips[i][1])
      free_segment(clips[i][1]);
  memset(clips, 0, sizeof(clips));
  ownclip = true;
  return 1;
}

static uint32_t SetClipboardData(uint8_t *a) {
  uint16_t format = W(2), h = W(0), *c = clip(format);
  if (!c && !(c = clip(0)))
    return 0;
  if (c[1] && c[1] != h)
    free_segment(c[1]);
  c[0] = format, c[1] = h;
  if ((format == 1 || format == 7) && h && segment_size(h)) {
    const uint8_t *s = linear(h);
    int n = strnlen((const char *)s, segment_size(h)), k = 0;
    char *out = malloc(n * 2 + 1);
    for (int i = 0; out && i < n; i++) {
      if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n')
        continue;
      if (s[i] < 128)
        out[k++] = s[i];
      else
        out[k++] = 0xc0 | s[i] >> 6, out[k++] = 0x80 | (s[i] & 63);
    }
    if (out) {
      out[k] = '\0';
      SDL_SetClipboardText(out);
    }
    free(out);
  }
  return h;
}

static bool foreign(void) {
  return SDL_HasClipboardText() && !(ownclip && clip(1) && clip(1)[1]);
}

static uint32_t GetClipboardData(uint8_t *a) {
  uint16_t *c = clip(W(0));
  if (W(0) != 1 || !foreign())
    return c && W(0) ? c[1] : 0;
  char *text = SDL_GetClipboardText();
  int lines = 0;
  for (const char *p = text; p && *p; p++)
    lines += *p == '\n';
  if (cliptext)
    free_segment(cliptext);
  cliptext =
      text ? new_segment(SDL_min(strlen(text) + lines + 1, 65000u), false) : 0;
  uint8_t *out = cliptext ? linear(cliptext) : NULL,
          *end = out + (out ? segment_size(cliptext) - 1 : 0);
  for (const char *p = text; out && *p && out + 1 < end;) {
    uint32_t rune = SDL_StepUTF8(&p, NULL);
    if (rune == '\n')
      *out++ = '\r';
    if (rune != '\r')
      *out++ = rune < 256 ? rune : '?';
  }
  SDL_free(text);
  return cliptext;
}

static uint32_t IsClipboardFormatAvailable(uint8_t *a) {
  return (W(0) && clip(W(0))) || (W(0) == 1 && foreign());
}

static uint32_t CountClipboardFormats(uint8_t *a) {
  int n = foreign() && !clip(1);
  (void)a;
  for (size_t i = 0; i < SDL_arraysize(clips); i++)
    n += !!clips[i][0];
  return n;
}

static uint32_t RegisterName(uint8_t *a) { return base("GlobalAddAtom", a); }

static uint32_t CreateCaret(uint8_t *a) {
  caret = (Caret){
      .window = W(6), .w = W(2) ? W(2) : 1, .h = W(0) ? W(0) : 7, .hidden = 1};
  return 1;
}

static void caret_moved(void) {
  Rect16 r = place(caret.window);
  if (window(caret.window))
    gdi_caret(r.left + caret.x, r.top + caret.y, caret.w, caret.h,
              !caret.hidden);
  else
    gdi_caret(0, 0, 0, 0, false);
}

static uint32_t DestroyCaret(uint8_t *a) {
  (void)a;
  caret = (Caret){0};
  caret_moved();
  return 1;
}
static uint32_t SetCaretPos(uint8_t *a) {
  caret.x = I(2), caret.y = I(0);
  caret_moved();
  return 1;
}
static uint32_t GetCaretPos(uint8_t *a) {
  put16(P(0), caret.x);
  put16((uint8_t *)P(0) + 2, caret.y);
  return 1;
}
static uint32_t HideCaret(uint8_t *a) {
  (void)a;
  caret.hidden++;
  caret_moved();
  return 1;
}
static uint32_t ShowCaret(uint8_t *a) {
  (void)a;
  caret.hidden = SDL_max(caret.hidden - 1, 0);
  caret_moved();
  return 1;
}
static uint32_t GetCaretBlinkTime(uint8_t *a) {
  (void)a;
  return 500;
}

static uint32_t GetKeyboardState(uint8_t *a) {
  uint8_t *out = P(0);
  for (int i = 0; out && i < 256; i++) {
    uint8_t arg[2];
    put16(arg, i);
    uint32_t s = base("GetKeyState", arg);
    out[i] = (s >> 8 & 0x80) | (s & 1);
  }
  return 1;
}

static uint32_t GetClassInfo(uint8_t *a) {
  uint8_t *out = P(0);
  controls_init();
  Class *c = D(4) >> 16 ? find_class(P(4)) : NULL;
  if (!c || !out)
    return 0;
  memset(out, 0, 26);
  put16(out, c->style);
  put32(out + 2, c->proc);
  put16(out + 8, c->extra);
  put16(out + 10, W(8));
  put16(out + 12, c->icon);
  put16(out + 14, c->cursor);
  put16(out + 16, c->brush);
  put32(out + 18, c->menu);
  put32(out + 22, D(4));
  return 1;
}

static uint32_t RedrawWindow(uint8_t *a) {
  uint16_t h = W(8) ? W(8) : mainwin, flags = W(0);
  if (flags & 1)
    invalidate(h, D(4) ? P(4) : NULL, flags & 4);
  if (flags & 0x100) {
    uint8_t arg[2];
    put16(arg, h);
    base("UpdateWindow", arg);
  }
  return 1;
}

static uint32_t InvalidateRgn(uint8_t *a) {
  invalidate(W(4), NULL, W(0));
  return 1;
}
static uint32_t ValidateRgn(uint8_t *a) {
  window(W(2)) ? (void)(wins[W(2)].update = (Rect16){0}) : (void)0;
  return 1;
}

static uint32_t ShowScrollBar(uint8_t *a) {
  uint16_t h = W(4);
  Window *w = window(h);
  if (!w)
    return 0;
  uint32_t bits = W(2) == 3   ? WS_HSCROLL | WS_VSCROLL
                  : W(2) == 1 ? WS_VSCROLL
                  : W(2) == 0 ? WS_HSCROLL
                              : 0;
  if (W(2) == 2) {
    show(h, W(0));
  } else if ((w->style & bits) != (W(0) ? bits : 0)) {
    w->style = W(0) ? w->style | bits : w->style & ~bits;
    relayout(h);
  }
  return 1;
}

static uint32_t DrawFocusRect(uint8_t *a) {
  const Rect16 r = *(Rect16 *)P(0);
  int w = r.right - r.left, h = r.bottom - r.top;
  const int parts[4][4] = {
      {0, 0, w, 1}, {0, h - 1, w, 1}, {0, 1, 1, h - 2}, {w - 1, 1, 1, h - 2}};
  for (int i = 0; i < 4; i++)
    if (parts[i][2] > 0 && parts[i][3] > 0)
      blit(W(4), r.left + parts[i][0], r.top + parts[i][1], parts[i][2],
           parts[i][3], 0, 0, 0, 0x550009);
  return 1;
}

static uint32_t ScrollDC(uint8_t *a) {
  uint16_t dc = W(18);
  int dx = I(16), dy = I(14);
  if (!D(10))
    return 0;
  Rect16 r = *(Rect16 *)P(10);
  int w = r.right - r.left - abs(dx), h = r.bottom - r.top - abs(dy);
  if (w > 0 && h > 0)
    blit(dc, r.left + SDL_max(dx, 0), r.top + SDL_max(dy, 0), w, h, dc,
         r.left + SDL_max(-dx, 0), r.top + SDL_max(-dy, 0), 0xcc0020);
  if (D(0))
    *(Rect16 *)P(0) = dy ? (Rect16){r.left, dy > 0 ? r.top : r.bottom + dy,
                                    r.right, dy > 0 ? r.top + dy : r.bottom}
                         : (Rect16){dx > 0 ? r.left : r.right + dx, r.top,
                                    dx > 0 ? r.left + dx : r.right, r.bottom};
  return 1;
}

static uint32_t Same(uint8_t *a) { return W(0); }
static uint32_t IsCharUpper(uint8_t *a) { return a[0] >= 'A' && a[0] <= 'Z'; }
static uint32_t IsCharLower(uint8_t *a) { return a[0] >= 'a' && a[0] <= 'z'; }

static uint32_t AnsiUpperBuff(uint8_t *a) {
  char *s = P(2);
  for (int i = 0; s && i < W(0); i++)
    s[i] = SDL_toupper((uint8_t)s[i]);
  return W(0);
}

static uint32_t AnsiLowerBuff(uint8_t *a) {
  char *s = P(2);
  for (int i = 0; s && i < W(0); i++)
    s[i] = SDL_tolower((uint8_t)s[i]);
  return W(0);
}

static uint32_t GetWindowPlacement(uint8_t *a) {
  uint8_t *out = P(0);
  Window *w = window(W(4));
  if (!w || !out)
    return 0;
  memset(out, 0, 22);
  put16(out, 22);
  put16(out + 4, !w->visible ? 0 : w->zoomed ? 3 : 1);
  Rect16 r = w->zoomed ? w->normal : w->r;
  memcpy(out + 14, &r, 8);
  return 1;
}

static uint32_t GetSysColorBrush(uint8_t *a) {
  return gdi_color(system_color(W(0)));
}

static uint32_t EnumWindows(uint8_t *a) {
  uint32_t proc = D(4), data = D(0);
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && !(wins[i].style & WS_CHILD)) {
      uint16_t arg[] = {i, data >> 16, data};
      if (!(call16(proc, 3, arg) & 0xffff))
        return 0;
    }
  return 1;
}

static uint32_t WaitMessage(uint8_t *a) {
  (void)a;
  SDL_WaitEventTimeout(NULL, 10);
  return 1;
}
static uint32_t CopyIcon(uint8_t *a) { return W(0); }
static uint32_t GetKBCodePage(uint8_t *a) {
  (void)a;
  return 437;
}
static uint32_t OpenComm(uint8_t *a) {
  (void)a;
  return 0xfffe;
}
static uint32_t MapVirtualKey(uint8_t *a) { return W(0) == 2 ? W(2) : 0; }
static uint32_t VkKeyScan(uint8_t *a) {
  int c = W(0) & 0xff;
  return c >= 'a' && c <= 'z'                 ? c - 32
         : c >= 'A' && c <= 'Z'               ? 0x100 | c
         : c == ' ' || (c >= '0' && c <= '9') ? c
                                              : 0xffff;
}

static uint32_t LockGlobal(uint8_t *a) { return base("GlobalLock", a); }

static void SDLCALL more_sound(void *data, SDL_AudioStream *s, int need,
                               int total) {
  (void)data, (void)total;
  while (looping && wave && need > 0) {
    SDL_PutAudioStreamData(s, wave, wavesize);
    need -= wavesize;
  }
}

static void stop_sound(void) {
  looping = false;
  SDL_DestroyAudioStream(playing);
  SDL_free(wave);
  playing = NULL, wave = NULL;
}

static uint32_t play(uint32_t name, uint32_t flags) {
  SDL_AudioSpec spec;
  SDL_IOStream *io = NULL;
  char path[1100];
  if (playing && flags & 16 && SDL_GetAudioStreamQueued(playing) > 0)
    return 0;
  stop_sound();
  if (!name)
    return 1;
  if ((flags & 0x40004) == 0x40004) {
    uint32_t kind = push_text("WAVE", 0), size;
    uint8_t *p = find_resource(kind, name, &size);
    pop_text(5);
    io = p ? SDL_IOFromConstMem(p, size) : NULL;
  } else if (flags & 4) {
    uint8_t *p = far(name);
    uint32_t room = segment_size(name >> 16) - (name & 0xffff);
    io = p && room > 12 ? SDL_IOFromConstMem(p, SDL_min(get32(p + 4) + 8, room))
                        : NULL;
  } else if (dos_path(far(name), path)) {
    io = SDL_IOFromFile(path, "rb");
  }
  if (!io || !SDL_LoadWAV_IO(io, true, &spec, &wave, &wavesize) || !wavesize)
    return 0;
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
    return 0;
  looping = (flags & 9) == 9;
  playing = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
                                      more_sound, NULL);
  if (!playing)
    return 0;
  SDL_PutAudioStreamData(playing, wave, wavesize);
  SDL_FlushAudioStream(playing);
  SDL_ResumeAudioStreamDevice(playing);
  for (int i = 0;
       !(flags & 1) && i < 1000 && SDL_GetAudioStreamQueued(playing) > 0; i++)
    SDL_Delay(10);
  return 1;
}

static uint32_t sndPlaySound(uint8_t *a) { return play(D(2), W(0)); }
static uint32_t PlaySound(uint8_t *a) { return play(D(6), D(0)); }

static uint16_t active_child(uint16_t client) {
  uint16_t best = 0;
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].parent == client && wins[i].style & WS_CHILD &&
        wins[i].visible && (!best || wins[i].z > wins[best].z))
      best = i;
  return best;
}

static void activate_child(uint16_t client, uint16_t h) {
  uint16_t old = wins[client].lastfocus;
  if (!window(h) || (old == h && focus))
    return;
  wins[client].lastfocus = h;
  if (window(old) && old != h)
    send(old, 0x222, 0, h | (uint32_t)old << 16);
  raise(h);
  if (window(h))
    send(h, 0x222, 1, h | (uint32_t)(window(old) ? old : 0) << 16);
  if (window(h))
    set_focus(h);
}

static uint16_t mdi_client_of(uint16_t h) {
  for (; window(h) && wins[h].style & WS_CHILD; h = wins[h].parent)
    if (window(wins[h].parent) &&
        wins[wins[h].parent].class->proc == native_proc(9))
      return h;
  return 0;
}

void mdi_click(uint16_t h) {
  uint16_t c = mdi_client_of(h);
  if (c)
    activate_child(wins[c].parent, c);
}

static void arrange(uint16_t client, bool tile) {
  Rect16 all = inside(client);
  int n = 0, i = 0;
  for (int k = 1; k < MAXWIN; k++)
    n += wins[k].used && wins[k].parent == client && wins[k].visible;
  int cols = 1;
  while (cols * cols < n)
    cols++;
  for (int k = 1; k < MAXWIN; k++) {
    if (!wins[k].used || wins[k].parent != client || !wins[k].visible)
      continue;
    int rows = (n + cols - 1) / cols,
        w = tile ? all.right / cols : all.right * 3 / 4,
        h = tile ? all.bottom / rows : all.bottom * 3 / 4;
    int x = tile ? i % cols * w : i % 5 * (CAPTION + 2),
        y = tile ? i / cols * h : i % 5 * (CAPTION + 2);
    wins[k].zoomed = false;
    moved(k, (Rect16){x, y, x + w, y + h});
    i++;
  }
}

static uint32_t mdi_proc(uint8_t *a) {
  uint16_t h = W(8), wp = W(4), top;
  uint32_t lp = D(0);
  Window *w = window(h);
  if (!w)
    return 0;
  switch (W(6)) {
  case WM_ERASEBKGND:
    gdi_fill(wp, inside(h), gdi_color(DARK));
    return 1;
  case WM_SETFOCUS:
    if ((top = active_child(h)))
      set_focus(top);
    return 0;
  case WM_SIZE:
    for (int i = 1; i < MAXWIN; i++)
      if (wins[i].used && wins[i].parent == h && wins[i].zoomed)
        zoom(i, false), zoom(i, true);
    return 0;
  case 0x220: {
    uint8_t *m = far(lp);
    if (!m)
      return 0;
    Class *c = get32(m) >> 16 ? find_class(far(get32(m))) : NULL;
    Rect16 all = inside(h);
    int x = (int16_t)get16(m + 10), y = (int16_t)get16(m + 12),
        cx = (int16_t)get16(m + 14), cy = (int16_t)get16(m + 16),
        n = w->count++ % 5;
    if (x == INT16_MIN || y == INT16_MIN)
      x = y = n * (CAPTION + 2);
    if (cx == INT16_MIN || cx <= 0)
      cx = all.right * 3 / 4;
    if (cy == INT16_MIN || cy <= 0)
      cy = all.bottom * 3 / 4;
    uint8_t args[30] = {0};
    put32(args, lp);
    put16(args + 4, get16(m + 8));
    put32(args + 22, get32(m + 4));
    put32(args + 26, get32(m));
    uint32_t style = (get32(m + 18) & ~(WS_POPUP | 0x21000000)) | WS_CHILD |
                     WS_CLIPSIBLINGS | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME |
                     WS_VISIBLE;
    bool big = get32(m + 18) & 0x01000000 ||
               (active_child(h) && wins[active_child(h)].zoomed) ||
               screen_w < 400;
    uint16_t made = create(c, get32(m + 4) ? far(get32(m + 4)) : "", style,
                           (Rect16){x, y, x + cx, y + cy}, h,
                           w->state + w->count - 1, args);
    if (made && big)
      zoom(made, true);
    if (made)
      activate_child(h, made);
    return made;
  }
  case 0x221:
    if (window(wp)) {
      destroy(wp);
      if ((top = active_child(h)))
        activate_child(h, top);
      else
        w->lastfocus = 0;
    }
    return 0;
  case 0x222:
    activate_child(h, wp);
    return 0;
  case 0x223:
    zoom(wp, false);
    return 0;
  case 0x224: {
    uint16_t from = active_child(h), low = 0;
    for (int i = 1; i < MAXWIN; i++)
      if (wins[i].used && wins[i].parent == h && wins[i].visible &&
          (!low || wins[i].z < wins[low].z))
        low = i;
    if (low && low != from)
      activate_child(h, low);
    return 0;
  }
  case 0x225:
    zoom(wp, true);
    return 0;
  case 0x226:
    arrange(h, true);
    return 1;
  case 0x227:
    arrange(h, false);
    return 1;
  case 0x229:
    top = active_child(h);
    return top | (uint32_t)(top && wins[top].zoomed) << 16;
  case 0x230: {
    uint8_t arg[4];
    uint16_t old = wins[w->parent].menu, menu = wp && !lp ? wp : (uint16_t)lp;
    put16(arg, menu), put16(arg + 2, w->parent);
    for (const Api *f = control_api; menu && f->module; f++)
      if (!strcmp(f->name, "SetMenu"))
        f->fn(arg);
    return old;
  }
  }
  return def_proc(h, W(6), wp, lp);
}

static uint32_t DefFrameProc(uint8_t *a) {
  uint16_t frame = W(10), client = W(8), msg = W(6), wp = W(4);
  if (msg == WM_SIZE && window(client) && frame == wins[client].parent)
    moved(client, inside(frame));
  else if (msg == WM_SETFOCUS && window(client))
    set_focus(client);
  else if (msg == WM_COMMAND && window(client) && window(active_child(client)))
    send(active_child(client), msg, wp, D(0));
  return def_proc(frame, msg, wp, D(0));
}

static uint32_t DefMDIChildProc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6);
  if (msg == WM_CLOSE && window(h)) {
    send(wins[h].parent, 0x221, h, 0);
    return 0;
  }
  return def_proc(h, msg, W(4), D(0));
}

static uint32_t Nothing(uint8_t *a) {
  (void)a;
  return 0;
}

const Api extra_api[] = {
    {"GDI", 15, "OffsetWindowOrg", 6, OffsetWindowOrg},
    {"GDI", 16, "ScaleWindowExt", 10, ScaleWindowExt},
    {"GDI", 17, "OffsetViewportOrg", 6, OffsetViewportOrg},
    {"GDI", 18, "ScaleViewportExt", 10, ScaleViewportExt},
    {"GDI", 32, "OffsetClipRgn", 6, Two},
    {"GDI", 53, "CreateDC", 16, CreateDC},
    {"GDI", 70, "EnumFonts", 14, EnumFonts},
    {"GDI", 78, "GetCurrentPosition", 2, GetCurrentPosition},
    {"GDI", 84, "GetPolyFillMode", 2, One},
    {"GDI", 88, "GetStretchBltMode", 2, One},
    {"GDI", 92, "GetTextFace", 8, GetTextFace},
    {"GDI", 94, "GetViewportExt", 2, GetViewportExt},
    {"GDI", 95, "GetViewportOrg", 2, GetViewportOrg},
    {"GDI", 96, "GetWindowExt", 2, GetWindowExt},
    {"GDI", 97, "GetWindowOrg", 2, GetWindowOrg},
    {"GDI", 100, "LineDDA", 16, LineDDA},
    {"GDI", 156, "CreateDiscardableBitmap", 6, CreateDiscardableBitmap},
    {"GDI", 330, "EnumFontFamilies", 14, EnumFontFamilies},
    {"GDI", 350, "GetCharWidth", 10, GetCharWidth},
    {"GDI", 373, "SetSystemPaletteUse", 4, One},
    {"GDI", 374, "GetSystemPaletteUse", 2, One},
    {"GDI", 450, "PolyPolygon", 12, PolyPolygon},
    {"GDI", 462, "IsGDIObject", 2, One},
    {"GDI", 470, "GetCurrentPositionEx", 6, GetCurrentPositionEx},
    {"GDI", 471, "GetTextExtentPoint", 12, GetTextExtentPoint},
    {"GDI", 472, "GetViewportExtEx", 6, GetViewportExtEx},
    {"GDI", 473, "GetViewportOrgEx", 6, GetViewportOrgEx},
    {"GDI", 474, "GetWindowExtEx", 6, GetWindowExtEx},
    {"GDI", 475, "GetWindowOrgEx", 6, GetWindowOrgEx},
    {"GDI", 476, "OffsetViewportOrgEx", 10, OffsetViewportOrgEx},
    {"GDI", 477, "OffsetWindowOrgEx", 10, OffsetWindowOrgEx},
    {"GDI", 479, "SetViewportExtEx", 10, SetViewportExtEx},
    {"GDI", 480, "SetViewportOrgEx", 10, SetViewportOrgEx},
    {"GDI", 481, "SetWindowExtEx", 10, SetWindowExtEx},
    {"GDI", 482, "SetWindowOrgEx", 10, SetWindowOrgEx},
    {"GDI", 483, "MoveToEx", 10, MoveToEx},
    {"USER", 24, "RemoveProp", 6, RemoveProp},
    {"USER", 25, "GetProp", 6, GetProp},
    {"USER", 26, "SetProp", 8, SetProp},
    {"USER", 54, "EnumWindows", 8, EnumWindows},
    {"USER", 112, "WaitMessage", 0, WaitMessage},
    {"USER", 118, "RegisterWindowMessage", 4, RegisterName},
    {"USER", 126, "InvalidateRgn", 6, InvalidateRgn},
    {"USER", 128, "ValidateRgn", 4, ValidateRgn},
    {"USER", 137, "OpenClipboard", 2, One},
    {"USER", 138, "CloseClipboard", 0, One},
    {"USER", 139, "EmptyClipboard", 0, EmptyClipboard},
    {"USER", 141, "SetClipboardData", 4, SetClipboardData},
    {"USER", 142, "GetClipboardData", 2, GetClipboardData},
    {"USER", 143, "CountClipboardFormats", 0, CountClipboardFormats},
    {"USER", 145, "RegisterClipboardFormat", 4, RegisterName},
    {"USER", 163, "CreateCaret", 8, CreateCaret},
    {"USER", 164, "DestroyCaret", 0, DestroyCaret},
    {"USER", 165, "SetCaretPos", 4, SetCaretPos},
    {"USER", 166, "HideCaret", 2, HideCaret},
    {"USER", 167, "ShowCaret", 2, ShowCaret},
    {"USER", 169, "GetCaretBlinkTime", 0, GetCaretBlinkTime},
    {"USER", 183, "GetCaretPos", 4, GetCaretPos},
    {"USER", 193, "IsClipboardFormatAvailable", 2, IsClipboardFormatAvailable},
    {"USER", 200, "OpenComm", 8, OpenComm},
    {"USER", 221, "ScrollDC", 20, ScrollDC},
    {"USER", 222, "GetKeyboardState", 4, GetKeyboardState},
    {"USER", 231, "GetSystemDebugState", 0, Nothing},
    {"USER", 267, "ShowScrollBar", 6, ShowScrollBar},
    {"USER", 281, "GetSysColorBrush", 2, GetSysColorBrush},
    {"USER", 287, "GetLastActivePopup", 2, Same},
    {"USER", 290, "RedrawWindow", 10, RedrawWindow},
    {"USER", 368, "CopyIcon", 4, CopyIcon},
    {"USER", 370, "GetWindowPlacement", 6, GetWindowPlacement},
    {"USER", 403, "UnregisterClass", 6, One},
    {"USER", 404, "GetClassInfo", 10, GetClassInfo},
    {"USER", 435, "IsCharUpper", 2, IsCharUpper},
    {"USER", 436, "IsCharLower", 2, IsCharLower},
    {"USER", 437, "AnsiUpperBuff", 6, AnsiUpperBuff},
    {"USER", 438, "AnsiLowerBuff", 6, AnsiLowerBuff},
    {"USER", 445, "DefFrameProc", 12, DefFrameProc},
    {"USER", 447, "DefMDIChildProc", 10, DefMDIChildProc},
    {"USER", 466, "DrawFocusRect", 6, DrawFocusRect},
    {"KERNEL", 111, "GlobalWire", 2, LockGlobal},
    {"KERNEL", 112, "GlobalUnWire", 2, Nothing},
    {"KERNEL", 191, "GlobalPageLock", 2, One},
    {"KERNEL", 192, "GlobalPageUnlock", 2, Nothing},
    {"KERNEL", 197, "GlobalFix", 2, Nothing},
    {"KERNEL", 198, "GlobalUnfix", 2, Nothing},
    {"KEYBOARD", 129, "VkKeyScan", 2, VkKeyScan},
    {"KEYBOARD", 131, "MapVirtualKey", 4, MapVirtualKey},
    {"KEYBOARD", 132, "GetKBCodePage", 0, GetKBCodePage},
    {"MMSYSTEM", 2, "sndPlaySound", 6, sndPlaySound},
    {"MMSYSTEM", 3, "PlaySound", 10, PlaySound},
    {"CONTROL", 9, "mdi_proc", 10, mdi_proc},
    {0},
};
