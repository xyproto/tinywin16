#define _GNU_SOURCE
#include "stubs.h"
#include "version.h"
#include "win16.h"
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { MAXFILE = 32, MAXRES = 512, MAXLIB = 64 };

typedef struct {
  uint8_t *base;
  uint32_t size;
  bool alias, code;
} Segment;

typedef struct {
  char module[9], name[32];
  int ordinal;
  const Api *api;
  const char *missing;
  int args;
  bool told, lost;
} Thunk;

typedef struct {
  uint16_t off, size;
  bool table;
} Block;

typedef struct {
  uint32_t start, end;
  int count, room;
  Block *blocks;
} Heap;

typedef struct {
  char name[9], file[64];
  uint8_t *exe;
  size_t exelen;
  uint32_t ne;
  uint16_t instance, segsel[256];
  int users;
} Module;

typedef struct {
  uint8_t *data;
  uint32_t size;
  uint16_t sel;
  int count;
} Resource;

Regs regs;
uint16_t dgroup;
const char *program;

static Segment segs[MAXSEG];
static Thunk thunks[MAXTHUNK] = {{.module = "return"}};
static int nthunks = 1;
static uint16_t thunkseg, psp;
static Module app, *libs[MAXLIB], *waiting[MAXLIB];
static int nlibs, nwaiting;
static char folder[ROOM];
static uint16_t owner[MAXSEG];
static int files[MAXFILE];
static char here[ROOM], pattern[64];
static uint32_t transfer;
static Resource resources[MAXRES];
static int nresources;
static Heap *heaps[MAXSEG];
static uint32_t stackbottom, stacktop;

void fatal(const char *fmt, ...) {
  va_list ap;
  fprintf(stderr, "tinywin16: ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  exit(1);
}

static int free_slots(int n) {
  for (int i = 1, run = 0; i < MAXSEG; i++) {
    run = segs[i].base ? 0 : run + 1;
    if (run == n)
      return i - n + 1;
  }
  return 0;
}

static uint16_t new_alias(uint16_t sel, uint32_t off, bool code) {
  Segment *s = &segs[sel >> 3];
  int i = free_slots(1);
  if ((sel >> 3) >= MAXSEG || !s->base || !i)
    return 0;
  cpu_alias(i, s->base + off, s->size - off, code);
  segs[i] = (Segment){s->base + off, s->size - off, true, code};
  return SEL(i);
}

uint16_t new_segment(uint32_t size, bool code) {
  int n = size > 65536 ? (size + 65535) / 65536 : 1, i = free_slots(n);
  if (!i || size > 1 << 20)
    return 0;
  uint8_t *p = cpu_map(i, size, code);
  if (!p)
    return 0;
  segs[i] = (Segment){p, size, false, code};
  for (int k = 1; k < n; k++) {
    uint32_t off = k * 65536;
    cpu_alias(i + k, p + off, size - off, code);
    segs[i + k] = (Segment){p + off, size - off, true, code};
  }
  return SEL(i);
}

static Heap *new_heap(uint16_t sel, uint32_t start, uint32_t end) {
  Heap *h = calloc(1, sizeof(*h));
  if (!h)
    fatal("out of memory");
  h->start = (SDL_max(start, 4) + 3) & ~3;
  h->end = SDL_min(end, segment_size(sel)) & ~3;
  return heaps[sel >> 3] = h;
}

static void drop_heap(int i) {
  if (heaps[i])
    free(heaps[i]->blocks);
  free(heaps[i]);
  heaps[i] = NULL;
}

void free_segment(uint16_t sel) {
  int i = sel >> 3;
  if (i >= MAXSEG || !segs[i].base)
    return;
  Segment s = segs[i];
  if (s.alias) {
    cpu_alias(i, NULL, 0, false);
    segs[i] = (Segment){0};
    return;
  }
  drop_heap(i);
  cpu_unmap(i, s.base, s.size);
  for (int k = 0; k < MAXSEG; k++)
    if (segs[k].base >= s.base && segs[k].base < s.base + SDL_max(s.size, 1)) {
      if (k != i)
        cpu_alias(k, NULL, 0, false);
      segs[k] = (Segment){0};
    }
}

static uint16_t move_segment(uint16_t from, uint16_t to) {
  int i = from >> 3, t = to >> 3,
      n = (SDL_max(segs[i].size, 1) + 65535) / 65536;
  uint8_t *was = segs[t].base, *end = was + SDL_max(segs[t].size, 1);
  bool fits = t + n <= MAXSEG && !segs[t].alias;
  for (int k = 1; k < n && fits; k++)
    fits = !segs[t + k].base ||
           (segs[t + k].base >= was && segs[t + k].base < end);
  Heap *heap = heaps[t];
  heaps[t] = NULL;
  free_segment(to);
  heaps[fits ? t : i] = heap;
  if (!fits)
    return from;
  for (int k = 0; k < n; k++) {
    segs[t + k] = segs[i + k];
    cpu_alias(t + k, segs[i + k].base, segs[i + k].size, false);
    segs[i + k] = (Segment){0};
    cpu_alias(i + k, NULL, 0, false);
  }
  return to;
}

static uint32_t PrestoChangoSelector(uint8_t *a) {
  int from = W(2) >> 3, to = W(0) >> 3;
  if (from >= MAXSEG || to >= MAXSEG || !segs[from].base || !to ||
      (segs[to].base && !segs[to].alias && to != from))
    return 0;
  Segment s = segs[from];
  s.alias |= to != from;
  s.code = !s.code;
  cpu_alias(to, s.base, s.size, s.code);
  segs[to] = s;
  return SEL(to);
}

uint32_t segment_size(uint16_t sel) {
  return (sel >> 3) < MAXSEG ? segs[sel >> 3].size : 0;
}

uint8_t *linear(uint16_t sel) {
  if ((sel >> 3) >= MAXSEG || !segs[sel >> 3].base)
    fatal("%s uses an unknown segment: %04x", program, sel);
  return segs[sel >> 3].base;
}

void *far(uint32_t p) {
  return p >> 16 ? linear(p >> 16) + (p & 0xffff) : NULL;
}

bool dos_path(const char *name, char *out) {
  char want[ROOM], *part, *rest = want;
  int len = 0;
  if (!name || !*name)
    return false;
  bool root = !strncasecmp(name, "z:", 2);
  if (name[1] == ':')
    name += 2;
  SDL_snprintf(want, sizeof(want), "%s/%s",
               *name == '\\' || *name == '/' ? "" : here, name);
  for (char *p = want; *p; p++)
    if (*p == '\\')
      *p = '/';
  SDL_strlcpy(out, root ? "/" : "./", ROOM);
  int base = len = strlen(out);
  while ((part = strsep(&rest, "/"))) {
    char *start = out + base;
    if (!*part || !strcmp(part, "."))
      continue;
    if (!strcmp(part, "..")) {
      while (len > base && out[--len] != '/')
        ;
      out[len] = '\0';
      continue;
    }
    if (len > base && len + 1 < ROOM)
      out[len++] = '/', out[len] = '\0';
    struct stat st;
    char *slot = out + len;
    SDL_strlcpy(slot, part, ROOM - len);
    if (stat(out, &st)) {
      *slot = '\0';
      DIR *d = opendir(len > base || root ? out : ".");
      SDL_strlcpy(slot, part, ROOM - len);
      for (struct dirent *e; d && (e = readdir(d));)
        if (!strcasecmp(e->d_name, part)) {
          SDL_strlcpy(slot, e->d_name, ROOM - len);
          break;
        }
      if (d)
        closedir(d);
    }
    len = strlen(out);
    (void)start;
  }
  return len > base || root;
}

static int add_file(const char *path, int flags) {
  int i, fd;
  for (i = 0; i < MAXFILE && files[i]; i++)
    ;
  if (i == MAXFILE || (fd = open(path, flags | O_CLOEXEC, 0644)) < 0)
    return -1;
  files[i] = fd + 1;
  return 5 + i;
}

int file_number(uint16_t h) {
  return h >= 5 && h < 5 + MAXFILE ? files[h - 5] - 1
         : h == 1 || h == 2        ? 2
                                   : -1;
}

bool replace_file(uint16_t h, int fd) {
  int old = file_number(h);
  if (old < 0 || h < 5)
    return false;
  close(old);
  files[h - 5] = fd + 1;
  return true;
}

static int close_file(uint16_t h) {
  int fd = file_number(h);
  if (fd < 0 || h < 5)
    return -1;
  files[h - 5] = 0;
  return close(fd);
}

static uint32_t dos_time(time_t when) {
  struct tm *t = localtime(&when);
  return (uint32_t)((t->tm_year - 80) << 9 | (t->tm_mon + 1) << 5 | t->tm_mday)
             << 16 |
         t->tm_hour << 11 | t->tm_min << 5 | t->tm_sec / 2;
}

bool find_file(int skip, const char *match, int attributes, char *name,
               struct stat *st) {
  char dir[ROOM];
  const char *last = match;
  for (const char *p = match; *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      last = p + 1;
  char folder[ROOM];
  SDL_strlcpy(folder, match,
              SDL_min((size_t)(last - match) + 1, sizeof(folder)));
  if (!*folder)
    SDL_strlcpy(folder, ".", sizeof(folder));
  if (!dos_path(folder, dir) && !*dir)
    return false;
  if (!strcmp(last, "*.*"))
    last = "*";
  DIR *d = opendir(dir);
  bool found = false;
  for (struct dirent *e; d && !found && (e = readdir(d));) {
    char path[ROOM * 2 + 2];
    if (e->d_name[0] == '.' || strlen(e->d_name) > 12 ||
        fnmatch(last, e->d_name, FNM_CASEFOLD))
      continue;
    SDL_snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if (stat(path, st) || (S_ISDIR(st->st_mode) && !(attributes & 0x10)) ||
        (!S_ISDIR(st->st_mode) && attributes & 0x8000))
      continue;
    if (skip--)
      continue;
    SDL_strlcpy(name, e->d_name, 13);
    SDL_strupr(name);
    found = true;
  }
  if (d)
    closedir(d);
  return found;
}

void interrupt21(Dos *r) {
  static int found, wanted;
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  int op = r->ax >> 8, fd = file_number(r->bx), error = 2;
  char path[ROOM];
  struct stat st;
  ssize_t n;
#define TEXT(sel, off) ((char *)linear(sel) + (off))
  r->carry = false;
  switch (op) {
  case 0x0d:
  case 0x25:
  case 0x33:
    return;
  case 0x0e:
    r->ax = (r->ax & 0xff00) | 26;
    return;
  case 0x19:
    r->ax = (r->ax & 0xff00) | 2;
    return;
  case 0x1a:
    transfer = r->ds << 16 | r->dx;
    return;
  case 0x2a:
    r->cx = t->tm_year + 1900;
    r->dx = (t->tm_mon + 1) << 8 | t->tm_mday;
    r->ax = (r->ax & 0xff00) | t->tm_wday;
    return;
  case 0x2c:
    r->cx = t->tm_hour << 8 | t->tm_min;
    r->dx = t->tm_sec << 8 | SDL_GetTicks() / 10 % 100;
    return;
  case 0x2f:
    r->es = transfer >> 16, r->bx = transfer;
    return;
  case 0x30:
    r->ax = 5, r->bx = r->cx = 0;
    return;
  case 0x35:
    r->es = r->bx = 0;
    return;
  case 0x36:
    r->ax = 32, r->bx = 32767, r->cx = 512, r->dx = 65535;
    return;
  case 0x39:
    if (dos_path(TEXT(r->ds, r->dx), path) && !mkdir(path, 0755))
      return;
    error = 5;
    break;
  case 0x3a:
    if (dos_path(TEXT(r->ds, r->dx), path) && !rmdir(path))
      return;
    error = 5;
    break;
  case 0x3b:
    dos_path(TEXT(r->ds, r->dx), path);
    if (!strncmp(path, "./", 2) && !stat(path, &st) && S_ISDIR(st.st_mode)) {
      SDL_strlcpy(here, path + 2, sizeof(here));
      return;
    }
    error = 3;
    break;
  case 0x3c:
  case 0x5b:
    if (dos_path(TEXT(r->ds, r->dx), path) &&
        (r->ax = add_file(path, O_RDWR | O_CREAT |
                                    (op == 0x3c ? O_TRUNC : O_EXCL))) != 0xffff)
      return;
    error = 5;
    break;
  case 0x3d:
    if (dos_path(TEXT(r->ds, r->dx), path) &&
        (r->ax = add_file(path, (r->ax & 3) == 1 ? O_WRONLY
                                : r->ax & 3      ? O_RDWR
                                                 : O_RDONLY)) != 0xffff)
      return;
    break;
  case 0x3e:
    if (r->bx < 5 || !close_file(r->bx))
      return;
    error = 6;
    break;
  case 0x3f:
  case 0x40:
    error = 6;
    n = SDL_min(r->cx, (int)segment_size(r->ds) - r->dx);
    if (op == 0x40 && !r->cx)
      n = fd >= 0 && !ftruncate(fd, lseek(fd, 0, SEEK_CUR)) ? 0 : -1;
    else
      n = fd < 0 || n < 0 ? -1
          : op == 0x3f    ? read(fd, TEXT(r->ds, r->dx), n)
                          : write(fd, TEXT(r->ds, r->dx), n);
    if (n < 0)
      break;
    r->ax = n;
    return;
  case 0x41:
    if (dos_path(TEXT(r->ds, r->dx), path) && !unlink(path))
      return;
    break;
  case 0x42:
    n = fd < 0 ? -1 : lseek(fd, (int32_t)(r->cx << 16 | r->dx), r->ax & 3);
    error = 6;
    if (n < 0)
      break;
    r->ax = n, r->dx = n >> 16;
    return;
  case 0x43:
    if (!dos_path(TEXT(r->ds, r->dx), path) || stat(path, &st))
      break;
    if (!(r->ax & 0xff))
      r->cx =
          (S_ISDIR(st.st_mode) ? 0x10 : 0x20) | (access(path, W_OK) ? 1 : 0);
    return;
  case 0x44:
    if ((r->ax & 0xff) == 0)
      r->dx = r->bx < 5 ? 0x80d3 : 2;
    else if ((r->ax & 0xff) == 8)
      r->ax = 1;
    return;
  case 0x47: {
    char *out = TEXT(r->ds, r->si);
    SDL_strlcpy(out, here, 64);
    SDL_strupr(out);
    for (; *out; out++)
      if (*out == '/')
        *out = '\\';
    return;
  }
  case 0x4c:
    _exit(r->ax & 0xff);
  case 0x4e:
  case 0x4f: {
    char name[13];
    uint8_t *out = far(transfer);
    if (op == 0x4e)
      SDL_strlcpy(pattern, TEXT(r->ds, r->dx), sizeof(pattern)), found = 0,
                                                                 wanted = r->cx;
    error = 18;
    if (!out || !find_file(found, pattern, wanted, name, &st))
      break;
    found++;
    out[0x15] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
    put32(out + 0x16, dos_time(st.st_mtime));
    put32(out + 0x1a, st.st_size);
    memcpy(out + 0x1e, name, 13);
    return;
  }
  case 0x54:
    r->ax &= 0xff00;
    return;
  case 0x56: {
    char to[ROOM];
    if (dos_path(TEXT(r->ds, r->dx), path) &&
        dos_path(TEXT(r->es, r->di), to) && !rename(path, to))
      return;
    error = 5;
    break;
  }
  case 0x57:
    if (fd >= 0 && !fstat(fd, &st)) {
      uint32_t when = dos_time(st.st_mtime);
      if (!(r->ax & 0xff))
        r->cx = when, r->dx = when >> 16;
      return;
    }
    error = 6;
    break;
  case 0x59:
    r->ax = 2, r->bx = 0x0803, r->cx = 0;
    return;
  default:
    fprintf(stderr, "tinywin16: %s uses DOS function %02x, which is missing\n",
            program, op);
    error = 1;
  }
  r->carry = true;
  r->ax = error;
#undef TEXT
}

bool interrupt(int n, Dos *r) {
  if (n == 0x1a && r->ax >> 8 == 0) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    uint32_t ms = ((t->tm_hour * 60 + t->tm_min) * 60 + t->tm_sec) * 1000u +
                  SDL_GetTicks() % 1000,
             ticks = (uint32_t)(ms * 18.2065 / 1000);
    r->ax = 0, r->cx = ticks >> 16, r->dx = ticks;
    r->carry = false;
    return true;
  }
  if (n != 0x21)
    return false;
  interrupt21(r);
  return true;
}

static int builtin(const char *name) {
  for (int i = 0; i < (int)SDL_arraysize(modules); i++)
    if (!strcasecmp(name, modules[i]))
      return i;
  return -1;
}

static uint16_t thunk(const char *module, int ordinal, const char *name) {
  const Api *tables[] = {kernel_api, gdi_api,     user_api, control_api,
                         extra_api,  library_api, sound_api};
  int i;
  for (i = 1; i < nthunks; i++)
    if (thunks[i].ordinal == ordinal && !strcmp(thunks[i].module, module) &&
        (ordinal || !strcasecmp(thunks[i].name, name)))
      return i * 16;
  if (nthunks == MAXTHUNK)
    fatal("%s imports too many functions", program);
  Thunk *t = &thunks[nthunks++];
  SDL_strlcpy(t->module, module, sizeof(t->module));
  SDL_strlcpy(t->name, name ? name : "", sizeof(t->name));
  t->ordinal = ordinal;
  for (size_t k = 0; ordinal && k < SDL_arraysize(tables); k++)
    for (const Api *a = tables[k]; a->module; a++)
      if (a->ordinal == ordinal && !strcmp(a->module, module))
        t->api = a;
  for (size_t k = 0; ordinal && !t->api && k < SDL_arraysize(stubs); k++)
    if (stubs[k].ordinal == ordinal &&
        !strcmp(modules[stubs[k].module], module))
      t->missing = stubs[k].name, t->args = stubs[k].args;
  if (ordinal == 102 && !strcmp(module, "KERNEL"))
    memcpy(linear(thunkseg) + i * 16, "\xcd\x21\xcb", 3);
  return i * 16;
}

static int ordinal_of(const char *module, const char *name) {
  const Api *tables[] = {kernel_api, gdi_api,     user_api,
                         extra_api,  library_api, sound_api};
  for (size_t k = 0; k < SDL_arraysize(tables); k++)
    for (const Api *a = tables[k]; a->module; a++)
      if (!strcmp(a->module, module) && !strcasecmp(a->name, name))
        return a->ordinal;
  for (size_t k = 0; k < SDL_arraysize(stubs); k++)
    if (!strcmp(modules[stubs[k].module], module) &&
        !strcasecmp(stubs[k].name, name))
      return stubs[k].ordinal;
  return 0;
}

uint32_t native_proc(int ordinal) {
  return thunkseg << 16 | thunk("CONTROL", ordinal, NULL);
}

static uint32_t run16(void) {
  for (;;) {
    if (!segment_size(regs.es))
      regs.es = 0;
    if (!segment_size(regs.ds))
      regs.ds = 0;
    int i = cpu_run();
    uint8_t *sp = linear(regs.ss) + regs.sp;
    if (!i)
      return (regs.ax & 0xffff) | regs.dx << 16;
    Thunk *t = &thunks[i < nthunks ? i : 0];
    const Api *api = t->api;
    regs.ip = get16(sp);
    regs.cs = get16(sp + 2);
    if (!api && t->lost)
      fatal("%s needs %s.DLL, which is missing", program, t->module);
    if (!api && !t->missing && *t->name)
      fatal("%s uses %s from %s, which is missing", program, t->name,
            t->module);
    if (!api && !t->missing)
      fatal("%s uses %s.%d, which is missing", program, t->module, t->ordinal);
    if (!api) {
      if (!t->told)
        fprintf(stderr, "tinywin16: %s uses %s, which does nothing here\n",
                program, t->missing);
      t->told = true;
      regs.sp = (regs.sp + 4 + t->args) & 0xffff;
      regs.ax = regs.dx = 0;
      continue;
    }
    uint32_t r = api->fn(sp + 4);
    regs.sp = (regs.sp + 4 + api->args) & 0xffff;
    regs.ax = r & 0xffff;
    regs.dx = r >> 16;
    sound_pump();
  }
}

uint32_t call16(uint32_t proc, int words, const uint16_t *arg) {
  Regs saved = regs;
  uint8_t *ss = linear(regs.ss);
  for (int i = 0; i < words; i++)
    put16(ss + (regs.sp -= 2), arg[i]);
  put16(ss + (regs.sp -= 2), thunkseg);
  put16(ss + (regs.sp -= 2), 0);
  regs.cs = proc >> 16;
  regs.ip = proc & 0xffff;
  regs.ds = regs.ax =
      owner[(proc >> 19) % MAXSEG] ? owner[(proc >> 19) % MAXSEG] : dgroup;
  uint32_t r = run16();
  regs = saved;
  return r;
}

static uint8_t *at(const Module *m, uint32_t off, uint32_t len) {
  if (off > m->exelen || len > m->exelen - off)
    fatal("%s is damaged", m->file);
  return m->exe + off;
}

static uint16_t hdr(const Module *m, int off) {
  return get16(at(m, m->ne + off, 2));
}

static uint32_t entry_point(const Module *m, int n) {
  uint8_t *p = at(m, m->ne + hdr(m, 4), hdr(m, 6)), *end = p + hdr(m, 6);
  for (int i = 1; n > 0 && p + 2 <= end && p[0];) {
    int count = p[0], type = p[1], size = !type ? 0 : type == 0xff ? 6 : 3;
    p += 2;
    if (p + count * size > end)
      break;
    if (n < i + count) {
      p += (n - i) * size;
      return !type          ? 0
             : type == 0xfe ? 0xffff0000 | get16(p + 1)
             : type == 0xff ? (uint32_t)m->segsel[p[3]] << 16 | get16(p + 4)
                            : (uint32_t)m->segsel[type] << 16 | get16(p + 1);
    }
    i += count;
    p += count * size;
  }
  return 0;
}

static int named_entry(const Module *m, const char *name) {
  uint32_t tables[][2] = {{m->ne + hdr(m, 38), hdr(m, 40) - hdr(m, 38)},
                          {get32(at(m, m->ne + 44, 4)), hdr(m, 32)}};
  for (int t = 0; t < 2; t++) {
    uint32_t off = tables[t][0], end = off + tables[t][1];
    for (int i = 0; off < end; i++) {
      int n = *at(m, off, 1);
      if (!n)
        break;
      uint8_t *p = at(m, off + 1, n + 2);
      if (i && (int)strlen(name) == n && !strncasecmp((char *)p, name, n))
        return get16(p + n);
      off += n + 3;
    }
  }
  return 0;
}

static void patch_exports(const Module *m) {
  uint8_t *p = at(m, m->ne + hdr(m, 4), hdr(m, 6)), *end = p + hdr(m, 6);
  while (p + 2 <= end && p[0]) {
    int count = p[0], type = p[1], size = type == 0xff ? 6 : 3;
    p += 2;
    for (int i = 0; type && i < count && p + size <= end; i++, p += size) {
      uint16_t sel = m->segsel[type == 0xff ? p[3] : type];
      uint32_t off = get16(p + (type == 0xff ? 4 : 1));
      if (type == 0xfe || off + 3 > segment_size(sel))
        continue;
      uint8_t *f = linear(sel) + off;
      if ((p[0] & 1) &&
          ((f[0] == 0x1e && f[1] == 0x58) || (f[0] == 0x8c && f[1] == 0xd8)) &&
          f[2] == 0x90) {
        f[0] = 0xb8;
        put16(f + 1, m->instance);
      }
    }
  }
}

static int fixed_value(int ordinal) {
  static uint16_t low;
  switch (ordinal) {
  case 113:
    return 3;
  case 114:
    return 8;
  case 178:
    return 0x0419;
  case 173:
  case 174:
  case 179:
  case 181:
  case 182:
  case 183:
  case 190:
  case 193:
  case 194:
  case 195:
    if (!low)
      low = new_segment(65536, false);
    return low;
  }
  return -1;
}

static Module *load_library(const char *name);

static uint32_t import(const char *module, int ordinal, const char *name) {
  Module *lib = NULL;
  if (builtin(module) >= 0) {
    if (name)
      ordinal = ordinal_of(module, name);
  } else if ((lib = load_library(module))) {
    uint32_t p = entry_point(lib, name ? named_entry(lib, name) : ordinal);
    if (p)
      return p;
  }
  uint16_t off = thunk(module, ordinal, name);
  thunks[off / 16].lost = builtin(module) < 0 && !lib;
  return thunkseg << 16 | off;
}

static void relocate(const Module *m, uint8_t *seg, uint32_t size,
                     uint32_t off) {
  int count = get16(at(m, off, 2));
  uint8_t *r = at(m, off + 2, count * 8);
  for (; count--; r += 8) {
    int source = r[0] & 15, kind = r[1] & 3;
    uint32_t target = 0, o = get16(r + 2);
    if (kind == 3)
      continue;
    if (kind == 0) {
      target = r[4] == 0xff ? entry_point(m, get16(r + 6))
                            : (uint32_t)m->segsel[r[4]] << 16 | get16(r + 6);
      if (!target)
        fatal("%s has no entry %d", m->file, get16(r + 6));
    } else {
      uint32_t names = m->ne + hdr(m, 42);
      uint8_t *from = at(
          m, names + get16(at(m, m->ne + hdr(m, 40) + get16(r + 4) * 2 - 2, 2)),
          1);
      char module[9] = "", text[64] = "";
      at(m, from + 1 - m->exe, from[0]);
      memcpy(module, from + 1, SDL_min(from[0], 8));
      SDL_strupr(module);
      int ordinal = get16(r + 6);
      if (kind == 2) {
        uint8_t *name = at(m, names + ordinal, 1);
        at(m, name + 1 - m->exe, name[0]);
        memcpy(text, name + 1, SDL_min(name[0], 63));
        ordinal = 0;
      }
      if (!strcmp(module, "KERNEL") && fixed_value(ordinal) >= 0)
        target = fixed_value(ordinal);
      else
        target = import(module, ordinal, *text ? text : NULL);
    }
    for (int n = 0; o != 0xffff && n < 32768; n++) {
      if (o + (source == 3 ? 4 : 2) > size)
        fatal("%s is damaged", m->file);
      uint8_t *p = seg + o;
      bool add = r[1] & 4;
      o = get16(p);
      switch (source) {
      case 2:
        put16(p, (add ? get16(p) : 0u) + (target >> 16));
        break;
      case 3:
        put16(p, (add ? get16(p) : 0u) + target);
        put16(p + 2, (add ? get16(p + 2) : 0u) + (target >> 16));
        break;
      case 5:
        put16(p, (add ? get16(p) : 0u) + target);
        break;
      default:
        fatal("%s has an unknown kind of relocation: %d", m->file, source);
      }
      if (add)
        break;
    }
  }
}

static bool open_module(Module *m, const char *path) {
  *m = (Module){0};
  m->exe = SDL_LoadFile(path, &m->exelen);
  const char *file = strrchr(path, '/');
  SDL_strlcpy(m->file, file ? file + 1 : path, sizeof(m->file));
  if (!m->exe)
    return false;
  if (m->exelen >= 64)
    m->ne = get32(m->exe + 0x3c);
  if (m->exelen < 64 || memcmp(m->exe, "MZ", 2) || m->ne > m->exelen ||
      m->exelen - m->ne < 64 || memcmp(m->exe + m->ne, "NE", 2) ||
      (m->exe[m->ne + 0x36] != 2 && m->exe[m->ne + 0x36] != 0)) {
    SDL_free(m->exe);
    m->exe = NULL;
    return SDL_SetError("%s is not a 16-bit Windows program", m->file);
  }
  uint8_t *name = at(m, m->ne + hdr(m, 38), 1);
  at(m, name + 1 - m->exe, name[0]);
  memcpy(m->name, name + 1, SDL_min(name[0], 8));
  return true;
}

static void load(Module *m) {
  int count = hdr(m, 28), shift = hdr(m, 50) ? hdr(m, 50) : 9;
  uint8_t *table = at(m, m->ne + hdr(m, 34), count * 8);
  if (count > 253)
    fatal("%s has too many segments", m->file);
  for (int i = 1; i <= count; i++) {
    uint8_t *s = table + (i - 1) * 8;
    uint32_t size = get16(s + 6) ? get16(s + 6) : 65536;
    uint16_t sel =
        new_segment(i == hdr(m, 14) ? 65536 : size, !(get16(s + 4) & 1));
    if (!sel)
      fatal("out of memory");
    m->segsel[i] = sel;
    if (i != hdr(m, 14))
      continue;
    m->instance = sel;
    if (m == &app) {
      dgroup = sel;
      stackbottom = (size + 1) & ~1;
      stacktop = stackbottom + SDL_max(hdr(m, 18), 8192);
      size = stacktop + 2;
      if (size + hdr(m, 16) > 65536)
        fatal("%s needs too much memory in its data segment", program);
    }
    new_heap(sel, size, 65532);
  }
  if (!m->instance && !(m->instance = new_segment(16, false)))
    fatal("out of memory");
  for (int i = 1; m != &app && i <= count; i++)
    owner[m->segsel[i] >> 3] = m->instance;
  for (int i = 1; i <= count; i++) {
    uint8_t *s = table + (i - 1) * 8;
    uint32_t off = get16(s) << shift, len = get16(s + 2) ? get16(s + 2) : 65536;
    if (!get16(s))
      continue;
    memcpy(linear(m->segsel[i]), at(m, off, len),
           SDL_min(len, segment_size(m->segsel[i])));
    if (get16(s + 4) & 0x100)
      relocate(m, linear(m->segsel[i]), segment_size(m->segsel[i]), off + len);
  }
  patch_exports(m);
}

static bool find_library(const char *name, char *path) {
  const char *base = name;
  char want[ROOM];
  for (const char *p = name; *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      base = p + 1;
  if (!*base)
    return false;
  for (int i = strchr(base, '.') ? 0 : 1; i < 2; i++) {
    struct stat st;
    SDL_snprintf(want, sizeof(want), "%s%s", name, i ? ".DLL" : "");
    if (dos_path(want, path) && !stat(path, &st) && S_ISREG(st.st_mode))
      return true;
    SDL_strlcpy(want, base, sizeof(want));
    if (i)
      SDL_strlcat(want, ".DLL", sizeof(want));
    DIR *d = opendir(folder);
    for (struct dirent *e; d && (e = readdir(d));)
      if (!strcasecmp(e->d_name, want)) {
        SDL_snprintf(path, ROOM, "%s/%s", folder, e->d_name);
        closedir(d);
        return true;
      }
    if (d)
      closedir(d);
  }
  return false;
}

static Module *loaded(const char *name) {
  char base[64];
  const char *start = name;
  for (const char *p = name; *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      start = p + 1;
  SDL_strlcpy(base, start, sizeof(base));
  size_t stem = strcspn(base, ".");
  for (int i = 0; i < nlibs; i++) {
    const Module *m = libs[i];
    if (!strcasecmp(m->file, base) ||
        (!base[stem] ? !strcasecmp(m->name, base) ||
                           (!strncasecmp(m->file, base, stem) &&
                            !strcasecmp(m->file + stem, ".DLL"))
                     : false))
      return libs[i];
  }
  return NULL;
}

static Module *load_library(const char *name) {
  char path[ROOM];
  Module *m = loaded(name);
  if (m) {
    m->users++;
    return m;
  }
  if (nlibs == MAXLIB || !find_library(name, path) ||
      !(m = calloc(1, sizeof(*m))))
    return NULL;
  if (!open_module(m, path)) {
    fprintf(stderr, "tinywin16: %s\n", SDL_GetError());
    free(m);
    return NULL;
  }
  m->users = 1;
  libs[nlibs++] = m;
  load(m);
  waiting[nwaiting++] = m;
  return m;
}

static bool start_libraries(void) {
  bool ok = true;
  Module *next[MAXLIB];
  int n = nwaiting;
  memcpy(next, waiting, sizeof(next));
  nwaiting = 0;
  for (int i = 0; i < n; i++) {
    const Module *m = next[i];
    if (!hdr(m, 22))
      continue;
    Regs saved = regs;
    uint8_t *ss = linear(regs.ss);
    put16(ss + (regs.sp -= 2), thunkseg);
    put16(ss + (regs.sp -= 2), 0);
    regs.cs = m->segsel[hdr(m, 22) & 255];
    regs.ip = hdr(m, 20);
    regs.ax = regs.bx = regs.dx = regs.si = regs.es = 0;
    regs.ds = regs.di = m->instance;
    regs.cx = hdr(m, 16);
    if (!(run16() & 0xffff)) {
      fprintf(stderr, "tinywin16: %s could not start %s\n", program, m->file);
      ok = false;
    }
    regs = saved;
  }
  return ok;
}

static Module *module_of(uint16_t instance) {
  for (int i = 0; instance && i < nlibs; i++)
    if (libs[i]->instance == instance)
      return libs[i];
  return &app;
}

bool module_info(int i, ModuleInfo *info) {
  if (i < 0 || i > nlibs)
    return false;
  const Module *m = i ? libs[i - 1] : &app;
  *info = (ModuleInfo){m->name, m->file, m->instance, i ? m->users : 1};
  return true;
}

static bool harmless(const Thunk *t) {
  static const char *const modules[] = {"SOUND", "MMSYSTEM", "COMMDLG",
                                        "WIN87EM", "KEYBOARD"};
  static const char *const names[] = {
      "SetTextJustification",
      "SetTextCharacterExtra",
      "GetTextCharacterExtra",
      "SetMapperFlags",
      "GetBrushOrg",
      "AddFontResource",
      "RemoveFontResource",
      "StartDoc",
      "EndDoc",
      "StartPage",
      "EndPage",
      "AbortDoc",
      "SetAbortProc",
      "UpdateColors",
      "GetLastError",
      "SetLastError",
      "ValidateFreeSpaces",
      "IsBadReadPtr",
      "IsBadWritePtr",
      "IsBadCodePtr",
      "IsBadStringPtr",
      "IsBadHugeReadPtr",
      "IsBadHugeWritePtr",
      "GlobalNotify",
      "FreeModule",
      "ClipCursor",
      "GetClipCursor",
      "SetDoubleClickTime",
      "FlashWindow",
      "SetSysColors",
      "SwapMouseButton",
      "SetSysModalWindow",
      "GetSysModalWindow",
      "InSendMessage",
      "ReplyMessage",
      "SetCaretBlinkTime",
      "GetCursor",
      "SetClipboardViewer",
      "GetClipboardViewer",
      "ChangeClipboardChain",
      "GetClipboardOwner",
      "SystemParametersInfo",
      "LockWindowUpdate",
      "GetMessageExtraInfo",
      "SetMenuItemBitmaps",
      "TranslateMDISysAccel",
      "ArrangeIconicWindows",
      "UnregisterClass",
      "GetLastActivePopup",
      "ExitWindows",
      "WriteOutProfiles",
      "SetKeyboardState",
      "DestroyCursor",
  };
  for (size_t i = 0; i < SDL_arraysize(modules); i++)
    if (!strcmp(t->module, modules[i]))
      return t->missing;
  for (size_t i = 0; t->missing && i < SDL_arraysize(names); i++)
    if (!strcmp(t->missing, names[i]))
      return true;
  return false;
}

static bool runs_here(void) {
  bool all = true;
  for (int i = 1; i < nthunks; i++)
    if (!thunks[i].api && !harmless(&thunks[i])) {
      fprintf(stderr, "%s.%d %s\n", thunks[i].module, thunks[i].ordinal,
              thunks[i].missing ? thunks[i].missing : thunks[i].name);
      all = false;
    }
  return all;
}

static bool same_name(uint8_t *s, const char *name) {
  return s[0] == strlen(name) && !strncasecmp((char *)s + 1, name, s[0]);
}

static uint8_t *module_resource(const Module *m, uint32_t type, uint32_t name,
                                uint32_t *size);

static uint8_t *listed_resource(const Module *m, uint32_t type, uint32_t name,
                                uint32_t *size) {
  uint32_t len = 0;
  uint8_t *p = module_resource(m, 15, 1, &len), *end = p + len;
  const char *kind = far(type), *text = far(name);
  while (p && end - p > 8 && get16(p) > 7 && get16(p) <= end - p) {
    const char *k = (char *)p + 6;
    size_t room = get16(p) - 6, n = strnlen(k, room);
    int t = get16(p + 2) & 0x7fff, id = get16(p + 4) & 0x7fff;
    if (n + 1 < room && (kind ? !strcasecmp(k, kind) : t == (int)type) &&
        strnlen(k + n + 1, room - n - 1) < room - n - 1 &&
        !strcasecmp(k + n + 1, text))
      return module_resource(m, kind && t ? (uint32_t)t : type, id, size);
    p += get16(p);
  }
  return NULL;
}

static uint8_t *module_resource(const Module *m, uint32_t type, uint32_t name,
                                uint32_t *size) {
  if (hdr(m, 36) == hdr(m, 38))
    return NULL;
  uint32_t table = m->ne + hdr(m, 36), p = table + 2;
  int shift = get16(at(m, table, 2)), id = name >> 16 ? 0 : name;
  const char *text = far(name), *kind = far(type);
  if (text && *text == '#')
    id = atoi(text + 1);
  if (kind && *kind == '#')
    type = atoi(kind + 1), kind = NULL;
  while (get16(at(m, p, 2))) {
    int t = get16(at(m, p, 8)), n = get16(at(m, p + 2, 2));
    p += 8;
    for (int i = 0; i < n; i++, p += 12) {
      uint8_t *r = at(m, p, 12);
      int rid = get16(r + 6);
      if ((kind ? (t & 0x8000) || !same_name(at(m, table + t, 1), kind)
                : t != (int)(0x8000 | type)) ||
          (id ? rid != (0x8000 | id)
              : (rid & 0x8000) || !same_name(at(m, table + rid, 1), text)))
        continue;
      uint32_t start = get16(r) << shift;
      at(m, start, 0);
      *size = SDL_min((uint32_t)get16(r + 2) << shift, m->exelen - start);
      return m->exe + start;
    }
  }
  return text && !id ? listed_resource(m, type, name, size) : NULL;
}

uint8_t *find_resource(uint16_t instance, uint32_t type, uint32_t name,
                       uint32_t *size) {
  return module_resource(module_of(instance), type, name, size);
}

uint8_t *file_resource(const char *name, uint32_t type, uint32_t id,
                       uint32_t *size) {
  char path[ROOM];
  Module m = {0};
  uint8_t *p = NULL, *copy = NULL;
  if (name && find_library(name, path) && open_module(&m, path) &&
      (p = module_resource(&m, type, id, size)) && (copy = malloc(*size + 1)))
    memcpy(copy, p, *size);
  SDL_free(m.exe);
  return copy;
}

static uint16_t heap_segment(void) {
  return regs.ds >> 3 < MAXSEG && heaps[regs.ds >> 3] ? regs.ds : dgroup;
}

static Heap *local_heap(void) { return heaps[heap_segment() >> 3]; }

static bool local_insert(Heap *h, int i, Block b) {
  if (h->count == h->room) {
    int room = h->room ? h->room * 2 : 64;
    Block *more = realloc(h->blocks, room * sizeof(*more));
    if (!more)
      return false;
    h->blocks = more, h->room = room;
  }
  memmove(h->blocks + i + 1, h->blocks + i, (h->count++ - i) * sizeof(b));
  h->blocks[i] = b;
  return true;
}

static bool grow_heap(uint32_t need) {
  uint16_t sel = heap_segment();
  Heap *h = heaps[sel >> 3];
  uint32_t old = segment_size(sel), size = SDL_min(old + need + 4096, 65536);
  if (segs[sel >> 3].alias || size <= old || h->end + 32 < old)
    return false;
  uint16_t to = new_segment(size, segs[sel >> 3].code);
  if (!to)
    return false;
  memcpy(linear(to), linear(sel), old);
  if (move_segment(to, sel) != sel)
    return false;
  h->end = (size - 4) & ~3;
  return true;
}

static uint32_t local_alloc(uint16_t flags, uint32_t size) {
  Heap *h = local_heap();
  uint32_t off = h->start;
  int i;
  size = (SDL_max(size, 2) + 3) & ~3;
  for (i = 0; i < h->count && h->blocks[i].off - off < size; i++)
    off = h->blocks[i].off + h->blocks[i].size;
  if ((off + size > h->end && !grow_heap(off + size - h->end)) ||
      off + size > h->end || !local_insert(h, i, (Block){off, size, false}))
    return 0;
  if (flags & 0x40)
    memset(linear(heap_segment()) + off, 0, size);
  return off;
}

static int local_find(uint16_t off) {
  Heap *h = local_heap();
  for (int i = 0; i < h->count; i++)
    if (h->blocks[i].off == off)
      return i;
  return -1;
}

static uint16_t *local_handle(uint16_t h) {
  return (h & 3) == 2 && local_find((h - 2) & ~255) >= 0
             ? (uint16_t *)(linear(heap_segment()) + h)
             : NULL;
}

static uint16_t local_pointer(uint16_t h) {
  uint16_t *slot = local_handle(h);
  return slot ? *slot : h;
}

static void local_drop(uint16_t off) {
  Heap *h = local_heap();
  int i = local_find(off);
  if (i >= 0)
    memmove(h->blocks + i, h->blocks + i + 1,
            (--h->count - i) * sizeof(*h->blocks));
}

static uint32_t LocalFree(uint8_t *a) {
  uint16_t *slot = local_handle(W(0));
  if (local_find(local_pointer(W(0))) < 0)
    return W(0);
  local_drop(local_pointer(W(0)));
  if (slot)
    *slot = 0, slot[-1] = 0;
  return 0;
}

static uint32_t LocalAlloc(uint8_t *a) {
  Heap *b = local_heap();
  uint32_t p = local_alloc(W(2), W(0)), h = 0;
  uint8_t *d = linear(heap_segment());
  if (!p || !(W(2) & 2))
    return p;
  for (int i = 0; i < b->count && !h; i++)
    if (b->blocks[i].table)
      for (int k = 0; k < 256 && !h; k += 4)
        if (!get16(d + b->blocks[i].off + k))
          h = b->blocks[i].off + k + 2;
  if (!h) {
    uint32_t off = (b->start + 255) & ~255u;
    for (int i = 0; i < b->count && b->blocks[i].off < off + 256; i++)
      if (b->blocks[i].off + b->blocks[i].size > off)
        off = (b->blocks[i].off + b->blocks[i].size + 255) & ~255u;
    int i = 0;
    while (i < b->count && b->blocks[i].off < off)
      i++;
    if (off + 256 > b->end || !local_insert(b, i, (Block){off, 256, true})) {
      local_drop(p);
      return 0;
    }
    memset(d + off, 0, 256);
    h = off + 2;
  }
  put16(d + h - 2, 1);
  put16(d + h, p);
  return h;
}

static uint32_t LocalReAlloc(uint8_t *a) {
  uint16_t *slot = local_handle(W(4)), off = local_pointer(W(4)), size = W(2);
  int i = local_find(off);
  if (i < 0 || W(0) & 0x80)
    return i < 0 ? 0 : W(4);
  uint16_t old = local_heap()->blocks[i].size;
  if (size <= old)
    return W(4);
  uint32_t to = local_alloc(W(0), size);
  if (!to)
    return 0;
  uint8_t *d = linear(heap_segment());
  memcpy(d + to, d + off, old);
  local_drop(off);
  if (!slot)
    return to;
  put16(d + W(4), to);
  return W(4);
}

static uint32_t GlobalAlloc(uint8_t *a) { return new_segment(D(0), false); }

static uint32_t GlobalReAlloc(uint8_t *a) {
  uint16_t old = W(6), sel;
  if (W(0) & 0x80 || !D(2) || !segment_size(old))
    return segment_size(old) ? old : 0;
  if (!(sel = new_segment(D(2), false)))
    return 0;
  memcpy(linear(sel), linear(old),
         SDL_min(segment_size(sel), segment_size(old)));
  return move_segment(sel, old);
}

static uint32_t GlobalFree(uint8_t *a) {
  free_segment(W(0));
  return 0;
}

static uint32_t GetVersion(uint8_t *a) {
  (void)a;
  return 0x05000a03;
}
static uint32_t GlobalLock(uint8_t *a) {
  return segment_size(W(0)) ? W(0) << 16 : 0;
}

static uint32_t GetModuleFileName(uint8_t *a) {
  return SDL_snprintf(P(2), W(0), "C:\\%s", module_of(W(6))->file);
}

static uint32_t _lopen(uint8_t *a) {
  char path[ROOM];
  return dos_path(P(2), path) ? add_file(path, (W(0) & 3) == 1 ? O_WRONLY
                                               : W(0) & 3      ? O_RDWR
                                                               : O_RDONLY) &
                                    0xffff
                              : 0xffff;
}

static uint32_t _lcreat(uint8_t *a) {
  char path[ROOM];
  return dos_path(P(2), path)
             ? add_file(path, O_RDWR | O_CREAT | O_TRUNC) & 0xffff
             : 0xffff;
}

uint32_t _lclose(uint8_t *a) { return close_file(W(0)) ? 0xffff : 0; }

static uint32_t transfer_file(int fd, uint32_t to, uint32_t size, bool out) {
  int32_t room =
      SDL_min((int64_t)size, (int64_t)segment_size(to >> 16) - (to & 0xffff));
  return fd < 0 || room < 0 ? -1
         : out              ? write(fd, far(to), room)
                            : read(fd, far(to), room);
}

uint32_t _lread(uint8_t *a) {
  return transfer_file(file_number(W(6)), D(2), W(0), false) & 0xffff;
}
static uint32_t _lwrite(uint8_t *a) {
  return transfer_file(file_number(W(6)), D(2), W(0), true) & 0xffff;
}
static uint32_t _hread(uint8_t *a) {
  return transfer_file(file_number(W(8)), D(4), D(0), false);
}
static uint32_t _hwrite(uint8_t *a) {
  return transfer_file(file_number(W(8)), D(4), D(0), true);
}
uint32_t _llseek(uint8_t *a) {
  return file_number(W(6)) < 0
             ? -1
             : lseek(file_number(W(6)), (int32_t)D(2), W(0) & 3);
}

uint32_t OpenFile(uint8_t *a) {
  uint8_t *of = P(2);
  const char *name = W(0) & 0x8000 ? (char *)of + 8 : P(6);
  char path[ROOM];
  int flags = (W(0) & 3) == 1 ? O_WRONLY : W(0) & 3 ? O_RDWR : O_RDONLY, h;
  if (!of || !dos_path(name, path))
    return 0xffff;
  if (!(W(0) & 0x8000)) {
    memset(of, 0, 8);
    of[0] = 136;
    of[1] = 1;
    SDL_snprintf((char *)of + 8, 128, "%s%s", name[1] == ':' ? "" : "C:\\",
                 name + (name[1] != ':' && *name == '\\'));
    SDL_strupr((char *)of + 8);
  }
  if (W(0) & 0x100)
    return 0;
  if (W(0) & 0x200) {
    if (unlink(path))
      goto missing;
    return 1;
  }
  if (W(0) & 0x1000)
    flags = O_RDWR | O_CREAT | O_TRUNC;
  if ((h = add_file(path, flags)) < 0)
    goto missing;
  if (W(0) & 0x4000)
    close_file(h);
  return h;
missing:
  put16(of + 2, 2);
  return 0xffff;
}

static uint32_t GetTempFileName(uint8_t *a) {
  static int count;
  char *out = P(0), path[ROOM];
  const char *prefix = P(6);
  int n = W(4) ? W(4) : (int)(SDL_GetTicks() + count++) & 0xffff;
  SDL_snprintf(out, 144, "C:\\~%.3s%04X.TMP", prefix ? prefix : "", n ? n : 1);
  if (!W(4) && dos_path(out, path)) {
    int h = add_file(path, O_RDWR | O_CREAT);
    if (h >= 0)
      close_file(h);
  }
  return n;
}

static uint32_t DeleteFile(uint8_t *a) {
  char path[ROOM];
  return dos_path(P(0), path) && !unlink(path);
}

static uint32_t FindResource(uint8_t *a) {
  uint32_t size;
  uint8_t *p = find_resource(W(8), D(0), D(4), &size);
  if (!p)
    return 0;
  for (int i = 0; i < nresources; i++)
    if (resources[i].data == p)
      return i + 1;
  if (nresources == MAXRES)
    return 0;
  resources[nresources++] = (Resource){.data = p, .size = size};
  return nresources;
}

static Resource *resource(uint16_t h) {
  return h && h <= nresources ? &resources[h - 1] : NULL;
}

static uint32_t LoadResource(uint8_t *a) {
  Resource *r = resource(W(0));
  if (!r)
    return 0;
  if (!segment_size(r->sel) || !r->sel) {
    r->sel = new_segment(r->size, false);
    r->count = 0;
    if (!r->sel)
      return 0;
    memcpy(linear(r->sel), r->data, r->size);
  }
  r->count++;
  return r->sel;
}

static uint32_t FreeResource(uint8_t *a) {
  for (int i = 0; i < nresources; i++)
    if (resources[i].sel == W(0) && W(0)) {
      if (--resources[i].count <= 0) {
        free_segment(resources[i].sel);
        resources[i].sel = 0;
      }
      return 0;
    }
  free_segment(W(0));
  return 0;
}

static uint32_t LockResource(uint8_t *a) {
  return segment_size(W(0)) ? W(0) << 16 : 0;
}
static uint32_t SizeofResource(uint8_t *a) {
  Resource *r = resource(W(0));
  return r ? r->size : 0;
}

static uint32_t AccessResource(uint8_t *a) {
  Resource *r = resource(W(0));
  int fd = r ? memfd_create("resource", MFD_CLOEXEC) : -1, i;
  for (i = 0; i < MAXFILE && files[i]; i++)
    ;
  if (fd < 0 || i == MAXFILE || write(fd, r->data, r->size) != (ssize_t)r->size)
    return 0xffff;
  lseek(fd, 0, SEEK_SET);
  files[i] = fd + 1;
  return 5 + i;
}

static uint32_t LocalLock(uint8_t *a) {
  return local_find(local_pointer(W(0))) < 0 ? 0 : local_pointer(W(0));
}
static uint32_t LocalUnlock(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t LocalSize(uint8_t *a) {
  int i = local_find(local_pointer(W(0)));
  return i < 0 ? 0u : local_heap()->blocks[i].size;
}

static uint32_t LocalHandle(uint8_t *a) {
  Heap *h = local_heap();
  uint8_t *d = linear(heap_segment());
  for (int i = 0; i < h->count; i++)
    for (int k = 0, off = h->blocks[i].off; h->blocks[i].table && k < 256;
         k += 4)
      if (get16(d + off + k) && get16(d + off + k + 2) == W(0))
        return off + k + 2;
  return W(0);
}

static uint32_t LocalFlags(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t LocalCompact(uint8_t *a) {
  (void)a;
  Heap *h = local_heap();
  const Block *last = h->count ? &h->blocks[h->count - 1] : NULL;
  return h->end - (last ? (uint32_t)last->off + last->size : h->start);
}
static uint32_t LocalInit(uint8_t *a) {
  uint16_t sel = W(4) ? W(4) : regs.ds;
  uint32_t size = segment_size(sel), start = W(2), end = W(0);
  if (size < 32 || heaps[sel >> 3])
    return size >= 32;
  if (!start)
    start = size > end + 1u ? size - end - 1 : 0, end = size - 1;
  return end > start && new_heap(sel, start, end + 1);
}
static uint32_t GlobalSize(uint8_t *a) { return segment_size(W(0)); }
static uint32_t GlobalHandle(uint8_t *a) {
  return segment_size(W(0)) ? W(0) << 16 | W(0) : 0;
}
static uint32_t GlobalFlags(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t GlobalUnlock(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t GlobalCompact(uint8_t *a) {
  (void)a;
  return 8 << 20;
}
static uint32_t GetFreeSpace(uint8_t *a) {
  (void)a;
  return 8 << 20;
}
static uint32_t GetWinFlags(uint8_t *a) {
  (void)a;
  return 0x0419;
}
static uint32_t GetCodeHandle(uint8_t *a) { return W(2) | W(2) << 16; }
static uint32_t AllocCStoDSAlias(uint8_t *a) {
  return new_alias(W(0), 0, false);
}
static uint32_t AllocDStoCSAlias(uint8_t *a) {
  return new_alias(W(0), 0, true);
}
static uint32_t AllocSelector(uint8_t *a) {
  return new_alias(W(0) ? W(0) : dgroup, 0, false);
}
static uint32_t FreeSelector(uint8_t *a) {
  free_segment(W(0));
  return 0;
}
static uint32_t GetSelectorLimit(uint8_t *a) { return segment_size(W(0)) - 1; }
static uint32_t UnlockSegment(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t MakeProcInstance(uint8_t *a) { return D(2); }
static uint32_t FreeProcInstance(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t GetInstanceData(uint8_t *a) { return W(0); }
static uint32_t GetCurrentTask(uint8_t *a) {
  (void)a;
  return psp;
}
uint16_t current_task(void) { return psp; }
static uint32_t GetCurrentPDB(uint8_t *a) {
  (void)a;
  return psp;
}
static uint32_t GetNumTasks(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t GetModuleUsage(uint8_t *a) {
  const Module *m = module_of(W(0));
  return m == &app ? 1 : m->users;
}
static uint32_t GetExpWinVer(uint8_t *a) {
  (void)a;
  return 0x030a;
}
static uint32_t SetErrorMode(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t SetHandleCount(uint8_t *a) { return W(0); }
static uint32_t GetDriveType(uint8_t *a) { return W(0) == 2 ? 3 : 0; }
static uint32_t Yield(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t GetDOSEnvironment(uint8_t *a) {
  (void)a;
  return get16(linear(psp) + 0x2c) << 16;
}
static uint32_t DOS3Call(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t Catch(uint8_t *a) {
  uint8_t *b = P(0);
  put16(b, regs.ip), put16(b + 2, regs.cs), put16(b + 4, regs.sp + 8),
      put16(b + 6, regs.bp);
  put16(b + 8, regs.si), put16(b + 10, regs.di), put16(b + 12, regs.ds),
      put16(b + 14, regs.ss);
  return 0;
}

static uint32_t Throw(uint8_t *a) {
  uint8_t *b = P(2);
  uint16_t value = W(0);
  regs.ip = get16(b), regs.cs = get16(b + 2),
  regs.sp = (get16(b + 4) - 10) & 0xffff, regs.bp = get16(b + 6);
  regs.si = get16(b + 8), regs.di = get16(b + 10), regs.ds = get16(b + 12);
  return value;
}

static int module_number(const char *name) {
  char base[16];
  const char *start = name;
  for (const char *p = name; p && *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      start = p + 1;
  SDL_strlcpy(base, start ? start : "", sizeof(base));
  base[strcspn(base, ".")] = '\0';
  return builtin(base);
}

static uint32_t GetModuleHandle(uint8_t *a) {
  const char *name = P(0);
  if (!name)
    return module_of(D(0))->instance;
  int i = module_number(name);
  const Module *m = i >= 0 ? NULL
                    : !strcasecmp(name, program) || !strcasecmp(name, app.name)
                        ? &app
                        : loaded(name);
  return i >= 0 ? 0xf000 + i : m ? m->instance : 0;
}

static uint32_t LoadLibrary(uint8_t *a) {
  const char *name = P(0);
  int i = module_number(name);
  if (i >= 0)
    return 0xf000 + i;
  Module *m = name && *name ? load_library(name) : NULL;
  if (!m)
    fprintf(stderr, "tinywin16: %s could not load %s\n", program,
            name ? name : "a library");
  return m && start_libraries() ? m->instance : 2;
}

static uint32_t FreeLibrary(uint8_t *a) {
  Module *m = module_of(W(0));
  if (m != &app && m->users > 1)
    m->users--;
  return 1;
}

static uint32_t GetProcAddress(uint8_t *a) {
  int i = W(4) - 0xf000, ordinal;
  const char *name = P(0);
  if (name && *name == '#')
    ordinal = atoi(name + 1), name = NULL;
  else
    ordinal = W(0);
  if (i >= 0 && i < (int)SDL_arraysize(modules)) {
    if (name)
      ordinal = ordinal_of(modules[i], name);
    return ordinal ? thunkseg << 16 | thunk(modules[i], ordinal, NULL) : 0;
  }
  const Module *m = module_of(W(4));
  return entry_point(m, name ? named_entry(m, name) : ordinal);
}

static uint32_t WinExec(uint8_t *a) {
  (void)a;
  return 2;
}
static uint32_t GetWindowsDirectory(uint8_t *a) {
  SDL_strlcpy(P(2), "C:\\", W(0));
  return 3;
}
static uint32_t GetSystemDirectory(uint8_t *a) {
  return GetWindowsDirectory(a);
}
static uint32_t lstrcat(uint8_t *a) {
  strcat(P(4), P(0));
  return D(4);
}
static uint32_t lstrcpyn(uint8_t *a) {
  SDL_strlcpy(P(6), P(2), W(0));
  return D(6);
}
static uint32_t hmemcpy(uint8_t *a) {
  memmove(P(8), P(4), D(0));
  return 0;
}
static uint32_t IsDBCSLeadByte(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t __fpMath(uint8_t *a) {
  (void)a;
  uint16_t op = regs.bx;
  return op == 11;
}

static char *atoms[256];

static uint32_t AddAtom(uint8_t *a) {
  const char *s = P(0);
  int slot = -1;
  if (!s)
    return W(0);
  for (int i = 0; i < 256; i++) {
    if (atoms[i] && !strcasecmp(atoms[i], s))
      return 0xc000 + i;
    if (!atoms[i] && slot < 0)
      slot = i;
  }
  if (slot >= 0)
    atoms[slot] = strdup(s);
  return slot < 0 ? 0 : 0xc000 + slot;
}

static uint32_t FindAtom(uint8_t *a) {
  const char *s = P(0);
  for (int i = 0; s && i < 256; i++) {
    if (atoms[i] && !strcasecmp(atoms[i], s))
      return 0xc000 + i;
  }
  return s ? 0 : W(0);
}

static uint32_t DeleteAtom(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t GetAtomName(uint8_t *a) {
  const char *s = W(6) >= 0xc000 && W(6) < 0xc100 ? atoms[W(6) - 0xc000] : NULL;
  return s && W(0) ? SDL_min(SDL_strlcpy(P(2), s, W(0)), W(0) - 1u) : 0u;
}

static uint32_t LockSegment(uint8_t *a) {
  return W(0) == 0xffff ? regs.ds : W(0);
}
static uint32_t WaitEvent(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t FatalExit(uint8_t *a) {
  fatal("%s stopped with code %d", program, I(0));
}
static uint32_t FatalAppExit(uint8_t *a) {
  fatal("%s stopped: %s", program, (char *)P(0));
}
static uint32_t lstrlen(uint8_t *a) { return P(0) ? strlen(P(0)) : 0; }

static uint32_t lstrcpy(uint8_t *a) {
  memmove(P(4), P(0), strlen(P(0)) + 1);
  return D(4);
}

static uint32_t OutputDebugString(uint8_t *a) {
  fprintf(stderr, "%s", (char *)P(0));
  return 0;
}

static uint32_t InitTask(uint8_t *a) {
  uint8_t *d = linear(dgroup);
  (void)a;
  put16(d + 10, stackbottom);
  put16(d + 12, stacktop);
  put16(d + 14, stacktop);
  regs.bx = 0x81;
  regs.cx = stacktop - stackbottom;
  regs.si = 0;
  regs.di = dgroup;
  regs.es = psp;
  return 1 | 1 << 16;
}

static char *profile_path(const char *name) {
  static char *dir;
  char *path, lower[64];
  const char *base = name;
  for (const char *p = name; *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      base = p + 1;
  if (!dir)
    dir = SDL_GetPrefPath(NULL, "tinywin16");
  SDL_strlcpy(lower, base, sizeof(lower));
  SDL_strlwr(lower);
  if (!dir || SDL_asprintf(&path, "%s%s", dir, lower) < 0)
    return NULL;
  return path;
}

static bool section_is(const char *line, const char *app) {
  size_t n = strlen(app);
  return *line == '[' && !strncasecmp(line + 1, app, n) && line[n + 1] == ']';
}

static bool key_is(const char *line, const char *key) {
  size_t n = strlen(key);
  return !strncasecmp(line, key, n) && line[n] == '=';
}

static uint32_t read_profile(const char *app, const char *key, const char *def,
                             char *out, uint32_t size, const char *file) {
  char *path = profile_path(file), line[1024];
  uint32_t n = 0;
  bool in = false, found = false;
  FILE *f = path ? fopen(path, "r") : NULL;
  SDL_free(path);
  if (!size)
    return 0;
  while (f && app && fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = '\0';
    if (*line == '[') {
      in = section_is(line, app);
    } else if (in && !key) {
      line[strcspn(line, "=")] = '\0';
      if (*line && n + strlen(line) + 2 < size)
        n += SDL_strlcpy(out + n, line, size - n) + 1;
    } else if (in && key_is(line, key)) {
      SDL_strlcpy(out, line + strlen(key) + 1, size);
      found = true;
      break;
    }
  }
  if (f)
    fclose(f);
  if (!key) {
    out[n] = '\0';
    return n;
  }
  if (!found)
    SDL_strlcpy(out, def ? def : "", size);
  return strlen(out);
}

static uint32_t read_number(const char *app, const char *key, uint16_t def,
                            const char *file) {
  char text[32];
  return app && key && read_profile(app, key, "", text, sizeof(text), file)
             ? atoi(text) & 0xffff
             : def;
}

static uint32_t GetPrivateProfileString(uint8_t *a) {
  return read_profile(P(18), P(14), P(10), P(6), W(4), P(0));
}
static uint32_t GetProfileString(uint8_t *a) {
  return read_profile(P(14), P(10), P(6), P(2), W(0), "win.ini");
}
static uint32_t GetPrivateProfileInt(uint8_t *a) {
  return read_number(P(10), P(6), W(4), P(0));
}
static uint32_t GetProfileInt(uint8_t *a) {
  return read_number(P(6), P(2), W(0), "win.ini");
}

static uint32_t write_profile(const char *app, const char *key,
                              const char *value, const char *file) {
  char *path = profile_path(file), *old = NULL, *next;
  size_t len;
  bool in = false, done = false;
  if (!path || !app)
    return 0;
  old = SDL_LoadFile(path, &len);
  FILE *f = fopen(path, "w");
  SDL_free(path);
  if (!f) {
    SDL_free(old);
    return 0;
  }
  for (char *line = old; line && *line; line = next) {
    next = strchr(line, '\n');
    if (next)
      *next++ = '\0';
    if (*line == '[') {
      if (in && !done && key && value)
        done = fprintf(f, "%s=%s\n", key, value) > 0;
      in = section_is(line, app);
      if (in && !key)
        continue;
    } else if (in && (!key || key_is(line, key))) {
      if (key && value && !done)
        done = fprintf(f, "%s=%s\n", key, value) > 0;
      continue;
    }
    fprintf(f, "%s\n", line);
  }
  if (!done && key && value)
    fprintf(f, in ? "%s%s=%s\n" : "[%s]\n%s=%s\n", in ? "" : app, key, value);
  SDL_free(old);
  return !fclose(f);
}

static uint32_t WritePrivateProfileString(uint8_t *a) {
  return write_profile(P(12), P(8), P(4), P(0));
}
static uint32_t WriteProfileString(uint8_t *a) {
  return write_profile(P(8), P(4), P(0), "win.ini");
}

const Api kernel_api[] = {
    {"KERNEL", 1, "FatalExit", 0, FatalExit},
    {"KERNEL", 3, "GetVersion", 0, GetVersion},
    {"KERNEL", 4, "LocalInit", 6, LocalInit},
    {"KERNEL", 5, "LocalAlloc", 4, LocalAlloc},
    {"KERNEL", 6, "LocalReAlloc", 6, LocalReAlloc},
    {"KERNEL", 7, "LocalFree", 2, LocalFree},
    {"KERNEL", 8, "LocalLock", 2, LocalLock},
    {"KERNEL", 9, "LocalUnlock", 2, LocalUnlock},
    {"KERNEL", 10, "LocalSize", 2, LocalSize},
    {"KERNEL", 11, "LocalHandle", 2, LocalHandle},
    {"KERNEL", 12, "LocalFlags", 2, LocalFlags},
    {"KERNEL", 13, "LocalCompact", 2, LocalCompact},
    {"KERNEL", 15, "GlobalAlloc", 6, GlobalAlloc},
    {"KERNEL", 16, "GlobalReAlloc", 8, GlobalReAlloc},
    {"KERNEL", 17, "GlobalFree", 2, GlobalFree},
    {"KERNEL", 18, "GlobalLock", 2, GlobalLock},
    {"KERNEL", 19, "GlobalUnlock", 2, GlobalUnlock},
    {"KERNEL", 20, "GlobalSize", 2, GlobalSize},
    {"KERNEL", 21, "GlobalHandle", 2, GlobalHandle},
    {"KERNEL", 22, "GlobalFlags", 2, GlobalFlags},
    {"KERNEL", 23, "LockSegment", 2, LockSegment},
    {"KERNEL", 24, "UnlockSegment", 2, UnlockSegment},
    {"KERNEL", 25, "GlobalCompact", 4, GlobalCompact},
    {"KERNEL", 29, "Yield", 0, Yield},
    {"KERNEL", 30, "WaitEvent", 2, WaitEvent},
    {"KERNEL", 36, "GetCurrentTask", 0, GetCurrentTask},
    {"KERNEL", 37, "GetCurrentPDB", 0, GetCurrentPDB},
    {"KERNEL", 47, "GetModuleHandle", 4, GetModuleHandle},
    {"KERNEL", 48, "GetModuleUsage", 2, GetModuleUsage},
    {"KERNEL", 49, "GetModuleFileName", 8, GetModuleFileName},
    {"KERNEL", 50, "GetProcAddress", 6, GetProcAddress},
    {"KERNEL", 51, "MakeProcInstance", 6, MakeProcInstance},
    {"KERNEL", 52, "FreeProcInstance", 4, FreeProcInstance},
    {"KERNEL", 54, "GetInstanceData", 6, GetInstanceData},
    {"KERNEL", 55, "Catch", 4, Catch},
    {"KERNEL", 56, "Throw", 6, Throw},
    {"KERNEL", 57, "GetProfileInt", 10, GetProfileInt},
    {"KERNEL", 58, "GetProfileString", 18, GetProfileString},
    {"KERNEL", 59, "WriteProfileString", 12, WriteProfileString},
    {"KERNEL", 60, "FindResource", 10, FindResource},
    {"KERNEL", 61, "LoadResource", 4, LoadResource},
    {"KERNEL", 62, "LockResource", 2, LockResource},
    {"KERNEL", 63, "FreeResource", 2, FreeResource},
    {"KERNEL", 64, "AccessResource", 4, AccessResource},
    {"KERNEL", 65, "SizeofResource", 4, SizeofResource},
    {"KERNEL", 69, "FindAtom", 4, FindAtom},
    {"KERNEL", 70, "AddAtom", 4, AddAtom},
    {"KERNEL", 71, "DeleteAtom", 2, DeleteAtom},
    {"KERNEL", 72, "GetAtomName", 8, GetAtomName},
    {"KERNEL", 74, "OpenFile", 10, OpenFile},
    {"KERNEL", 81, "_lclose", 2, _lclose},
    {"KERNEL", 82, "_lread", 8, _lread},
    {"KERNEL", 83, "_lcreat", 6, _lcreat},
    {"KERNEL", 84, "_llseek", 8, _llseek},
    {"KERNEL", 85, "_lopen", 6, _lopen},
    {"KERNEL", 86, "_lwrite", 8, _lwrite},
    {"KERNEL", 88, "lstrcpy", 8, lstrcpy},
    {"KERNEL", 89, "lstrcat", 8, lstrcat},
    {"KERNEL", 90, "lstrlen", 4, lstrlen},
    {"KERNEL", 91, "InitTask", 0, InitTask},
    {"KERNEL", 95, "LoadLibrary", 4, LoadLibrary},
    {"KERNEL", 96, "FreeLibrary", 2, FreeLibrary},
    {"KERNEL", 97, "GetTempFileName", 12, GetTempFileName},
    {"KERNEL", 102, "DOS3Call", 0, DOS3Call},
    {"KERNEL", 107, "SetErrorMode", 2, SetErrorMode},
    {"KERNEL", 115, "OutputDebugString", 4, OutputDebugString},
    {"KERNEL", 127, "GetPrivateProfileInt", 14, GetPrivateProfileInt},
    {"KERNEL", 128, "GetPrivateProfileString", 22, GetPrivateProfileString},
    {"KERNEL", 129, "WritePrivateProfileString", 16, WritePrivateProfileString},
    {"KERNEL", 131, "GetDOSEnvironment", 0, GetDOSEnvironment},
    {"KERNEL", 132, "GetWinFlags", 0, GetWinFlags},
    {"KERNEL", 134, "GetWindowsDirectory", 6, GetWindowsDirectory},
    {"KERNEL", 135, "GetSystemDirectory", 6, GetSystemDirectory},
    {"KERNEL", 136, "GetDriveType", 2, GetDriveType},
    {"KERNEL", 137, "FatalAppExit", 6, FatalAppExit},
    {"KERNEL", 146, "DeleteFile", 4, DeleteFile},
    {"KERNEL", 152, "GetNumTasks", 0, GetNumTasks},
    {"KERNEL", 166, "WinExec", 6, WinExec},
    {"KERNEL", 167, "GetExpWinVer", 2, GetExpWinVer},
    {"KERNEL", 169, "GetFreeSpace", 2, GetFreeSpace},
    {"KERNEL", 170, "AllocCStoDSAlias", 2, AllocCStoDSAlias},
    {"KERNEL", 171, "AllocDStoCSAlias", 2, AllocDStoCSAlias},
    {"KERNEL", 175, "AllocSelector", 2, AllocSelector},
    {"KERNEL", 176, "FreeSelector", 2, FreeSelector},
    {"KERNEL", 177, "PrestoChangoSelector", 4, PrestoChangoSelector},
    {"KERNEL", 93, "GetCodeHandle", 4, GetCodeHandle},
    {"KERNEL", 188, "GetSelectorLimit", 2, GetSelectorLimit},
    {"KERNEL", 199, "SetHandleCount", 2, SetHandleCount},
    {"KERNEL", 207, "IsDBCSLeadByte", 2, IsDBCSLeadByte},
    {"KERNEL", 348, "hmemcpy", 12, hmemcpy},
    {"KERNEL", 349, "_hread", 10, _hread},
    {"KERNEL", 350, "_hwrite", 10, _hwrite},
    {"KERNEL", 353, "lstrcpyn", 10, lstrcpyn},
    {"WIN87EM", 1, "__fpMath", 0, __fpMath},
    {"USER", 268, "GlobalAddAtom", 4, AddAtom},
    {"USER", 269, "GlobalDeleteAtom", 2, DeleteAtom},
    {"USER", 270, "GlobalFindAtom", 4, FindAtom},
    {"USER", 271, "GlobalGetAtomName", 8, GetAtomName},
    {0},
};

int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "--version")) {
    puts("tinywin16 " VERSION);
    return 0;
  }
  if (argc < 2) {
    fprintf(stderr, "usage: tinywin16 PROGRAM.EXE [ARGUMENT]...\n       "
                    "tinywin16 --version\n");
    return 2;
  }
  cpu_init();
  bool check = !strcmp(argv[1], "--check") && argc > 2;
  argv += check;
  argc -= check;
  program = strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1];
  SDL_strlcpy(folder, argv[1], sizeof(folder));
  char *slash = strrchr(folder, '/');
  if (slash)
    slash[slash == folder] = '\0';
  else
    strcpy(folder, ".");
  thunkseg = new_segment(MAXTHUNK * 16, true);
  if (!thunkseg)
    fatal("out of memory");
  cpu_thunks(thunkseg, linear(thunkseg));
  if (!open_module(&app, argv[1]))
    fatal("%s", SDL_GetError());
  load(&app);
  if (!dgroup)
    fatal("%s has no data segment", program);
  if (check)
    return !runs_here();
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  SDL_SetHint(SDL_HINT_APP_ID, "tinywin16");
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
  SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
  if (!SDL_Init(SDL_INIT_VIDEO))
    fatal("%s", SDL_GetError());
  psp = new_segment(256, false);
  uint16_t env = new_segment(256, false);
  if (!psp || !env)
    fatal("out of memory");
  put16(linear(psp) + 0x2c, env);
  put16(linear(env) + 2, 1);
  SDL_snprintf((char *)linear(env) + 4, 128, "C:\\%s", program);
  char *cmd = (char *)linear(psp) + 0x81;
  for (int i = 2; i < argc; i++) {
    SDL_strlcat(cmd, argv[i], 126);
    if (i + 1 < argc)
      SDL_strlcat(cmd, " ", 126);
  }
  cmd[-1] = strlen(cmd);
  regs.ss = regs.ds = dgroup;
  regs.sp = stacktop;
  if (!start_libraries())
    return 1;
  regs.cs = app.segsel[hdr(&app, 22) & 255];
  regs.ip = hdr(&app, 20);
  regs.es = psp;
  regs.bx = stacktop - stackbottom;
  regs.cx = hdr(&app, 16);
  regs.di = dgroup;
  run16();
  return 0;
}
