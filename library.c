#define _GNU_SOURCE
#include "win16.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
  LZ_IN = -1,
  LZ_OUT = -2,
  LZ_READ = -3,
  LZ_WRITE = -4,
  LZ_MAX = 64 << 20
};

static const uint8_t magic[] = {'S', 'Z', 'D', 'D', 0x88, 0xf0, 0x27, 0x33};

static uint32_t nothing(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t yes(uint8_t *a) {
  (void)a;
  return 1;
}

static uint32_t Ctl3dGetVer(uint8_t *a) {
  (void)a;
  return 0x021f;
}

static bool is_packed(int fd, uint8_t *head) {
  return pread(fd, head, 14, 0) == 14 && !memcmp(head, magic, sizeof(magic)) &&
         head[8] == 'A';
}

static bool unpack(int from, int to) {
  uint8_t window[4096], head[14];
  FILE *in, *out;
  if (!is_packed(from, head) || lseek(from, 14, SEEK_SET) != 14)
    return false;
  in = fdopen(dup(from), "rb");
  out = fdopen(dup(to), "wb");
  uint32_t left = SDL_min(get32(head + 10), (uint32_t)LZ_MAX);
  int at = sizeof(window) - 16;
  memset(window, ' ', sizeof(window));
  while (in && out && left) {
    int flags = getc(in);
    if (flags == EOF)
      break;
    for (int bit = 0; bit < 8 && left; bit++) {
      int a = getc(in), b = flags >> bit & 1 ? 0 : getc(in);
      if (a == EOF || b == EOF)
        break;
      if (flags >> bit & 1) {
        putc(a, out), left--;
        window[at++ & 4095] = a;
        continue;
      }
      int pos = a | (b & 0xf0) << 4, n = (b & 15) + 3;
      for (; n && left; n--, left--) {
        uint8_t c = window[pos++ & 4095];
        putc(c, out);
        window[at++ & 4095] = c;
      }
    }
  }
  bool ok = in && out && !ferror(in) && !ferror(out);
  if (in)
    fclose(in);
  if (out && fclose(out))
    ok = false;
  return ok;
}

static uint32_t LZInit(uint8_t *a) {
  uint8_t head[14];
  int from = file_number(W(0)), to;
  if (from < 0)
    return LZ_IN & 0xffff;
  if (!is_packed(from, head))
    return W(0);
  if ((to = memfd_create("unpacked", MFD_CLOEXEC)) < 0)
    return LZ_READ & 0xffff;
  if (!unpack(from, to) || lseek(to, 0, SEEK_SET) || !replace_file(W(0), to)) {
    close(to);
    return LZ_READ & 0xffff;
  }
  return W(0);
}

static uint32_t LZOpenFile(uint8_t *a) {
  uint32_t h = OpenFile(a);
  uint8_t arg[2];
  if (h == 0xffff || W(0) & ~0xf0)
    return h;
  put16(arg, h);
  return LZInit(arg);
}

static int32_t copy(int from, int to) {
  uint8_t head[14], block[16384];
  int32_t total = 0;
  if (is_packed(from, head)) {
    off_t was = lseek(to, 0, SEEK_CUR);
    return unpack(from, to) ? (int32_t)(lseek(to, 0, SEEK_CUR) - was) : LZ_READ;
  }
  for (ssize_t n; (n = read(from, block, sizeof(block)));) {
    if (n < 0)
      return LZ_READ;
    if (write(to, block, n) != n)
      return LZ_WRITE;
    total += n;
  }
  return total;
}

static uint32_t LZCopy(uint8_t *a) {
  int from = file_number(W(2)), to = file_number(W(0));
  return from < 0 ? LZ_IN : to < 0 ? LZ_OUT : copy(from, to);
}

static uint32_t GetExpandedName(uint8_t *a) {
  const char *from = P(4);
  char path[ROOM], *to = P(0), *end;
  uint8_t head[14];
  if (!from || !to)
    return -7 & 0xffff;
  int fd = dos_path(from, path) ? open(path, O_RDONLY | O_CLOEXEC) : -1;
  if (fd < 0)
    return LZ_IN & 0xffff;
  bool packed = is_packed(fd, head);
  close(fd);
  size_t n = strlen(from);
  memmove(to, from, n + 1);
  end = to + n - 1;
  if (packed && n && *end == '_')
    *end = SDL_toupper(head[9]);
  if (packed && n && !*end && end[-1] == '.')
    end[-1] = '\0';
  return 1;
}

static uint32_t GetFileResourceSize(uint8_t *a) {
  uint32_t size = 0;
  uint8_t *p = file_resource(P(12), D(8), D(4), &size);
  if (P(0))
    put32(P(0), 0);
  free(p);
  return p ? size : 0;
}

static bool fill(uint32_t to, uint32_t room, uint8_t *p, uint32_t size) {
  uint32_t space = to >> 16 ? segment_size(to >> 16) : 0;
  if (p && space > (to & 0xffff))
    memcpy(far(to), p, SDL_min(SDL_min(room, size), space - (to & 0xffff)));
  free(p);
  return p && space;
}

static uint32_t GetFileResource(uint8_t *a) {
  uint32_t size = 0;
  uint8_t *p = file_resource(P(20), D(16), D(12), &size);
  return fill(D(0), D(4), p, size);
}

static uint32_t GetFileVersionInfoSize(uint8_t *a) {
  uint32_t size = 0;
  uint8_t *p = file_resource(P(4), 16, 1, &size);
  if (P(0))
    put32(P(0), 0);
  free(p);
  return p ? size : 0;
}

static uint32_t GetFileVersionInfo(uint8_t *a) {
  uint32_t size = 0;
  uint8_t *p = file_resource(P(12), 16, 1, &size);
  return fill(D(0), D(4), p, size);
}

static uint32_t VerQueryValue(uint8_t *a) {
  uint32_t block = D(12), at = 0, room = segment_size(block >> 16);
  const char *path = P(8);
  uint8_t *b = far(block);
  if (!b || !path)
    return 0;
  room -= SDL_min(room, block & 0xffff);
  uint32_t end = room < 4 ? 0 : SDL_min(get16(b), room);
  for (;;) {
    size_t n;
    if (at + 5 > end)
      return 0;
    uint32_t value =
                 (at + 4 + strnlen((char *)b + at + 4, end - at - 4) + 4) & ~3u,
             size = get16(b + at + 2);
    if (value + size > end)
      return 0;
    path += strspn(path, "\\/");
    n = strcspn(path, "\\/");
    if (!n) {
      if (P(4))
        put32(P(4), block + value);
      if (P(0))
        put16(P(0), size);
      return 1;
    }
    uint32_t child = (value + size + 3) & ~3u;
    for (;;) {
      if (child + 5 > end || !get16(b + child))
        return 0;
      const char *key = (char *)b + child + 4;
      if (strnlen(key, end - child - 4) == n && !strncasecmp(key, path, n))
        break;
      child = (child + get16(b + child) + 3) & ~3u;
    }
    end = SDL_min(child + get16(b + child), end);
    at = child;
    path += n;
  }
}

static uint32_t VerLanguageName(uint8_t *a) {
  static const struct {
    uint16_t id;
    const char *name;
  } names[] = {{0x0407, "German"},
               {0x0409, "U.S. English"},
               {0x040a, "Castilian Spanish"},
               {0x040c, "French"},
               {0x0410, "Italian"},
               {0x0411, "Japanese"},
               {0x0413, "Dutch"},
               {0x0414, "Norwegian - Bokm\xe5l"},
               {0x041d, "Swedish"},
               {0x0406, "Danish"},
               {0x0809, "U.K. English"}};
  const char *s = "Language Neutral";
  for (size_t i = 0; i < SDL_arraysize(names); i++)
    if (names[i].id == W(6))
      s = names[i].name;
  if (P(2) && W(0))
    SDL_strlcpy(P(2), s, W(0));
  return strlen(s);
}

static void put_text(uint32_t to, uint32_t length, const char *s) {
  uint8_t *n = far(length);
  if (n && far(to))
    SDL_strlcpy(far(to), s, get16(n));
  if (n)
    put16(n, strlen(s) + 1);
}

static uint32_t VerFindFile(uint8_t *a) {
  const char *file = P(24), *windows = P(20), *own = P(16);
  char path[ROOM], full[ROOM];
  const char *to = W(28) & 1 ? (windows ? windows : "C:\\") : own ? own : "";
  struct stat st;
  SDL_snprintf(full, sizeof(full), "%s\\%s", to, file ? file : "");
  bool there = file && dos_path(full, path) && !stat(path, &st);
  put_text(D(12), D(8), there ? to : "");
  put_text(D(4), D(0), to);
  return 0;
}

static uint32_t VerInstallFile(uint8_t *a) {
  const char *from = P(24), *to = P(20), *source = P(16), *target = P(12);
  char name[ROOM], in[ROOM], out[ROOM];
  if (!from || !to || !source || !target)
    return 0x10000;
  SDL_snprintf(name, sizeof(name), "%s\\%s", source, from);
  int fd = dos_path(name, in) ? open(in, O_RDONLY | O_CLOEXEC) : -1;
  if (fd < 0)
    return 0x10000;
  SDL_snprintf(name, sizeof(name), "%s\\%s", target, to);
  int made = dos_path(name, out)
                 ? open(out, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)
                 : -1;
  int32_t n = made < 0 ? -1 : copy(fd, made);
  close(fd);
  if (made >= 0)
    close(made);
  return made < 0 ? 0x800 : n < 0 ? 0x100 : 0;
}

static uint32_t TimerCount(uint8_t *a) {
  uint8_t *p = P(0);
  if (!p)
    return 0;
  put32(p + 4, SDL_GetTicks());
  put32(p + 8, SDL_GetTicks());
  return 1;
}

static uint32_t MemManInfo(uint8_t *a) {
  static const uint32_t pages[] = {2048, 2048, 4096, 2048, 2048, 4096, 2048, 0};
  uint8_t *p = P(0);
  if (!p)
    return 0;
  put32(p + 4, 8 << 20);
  for (int i = 0; i < 8; i++)
    put32(p + 8 + i * 4, pages[i]);
  put16(p + 40, 4096);
  return 1;
}

static uint32_t SystemHeapInfo(uint8_t *a) {
  uint8_t *p = P(0);
  if (!p)
    return 0;
  put16(p + 4, 90), put16(p + 6, 90);
  put16(p + 8, 0), put16(p + 10, 0);
  return 1;
}

static bool describe_module(uint8_t *p, int i) {
  ModuleInfo m;
  if (!p || !module_info(i, &m))
    return false;
  SDL_strlcpy((char *)p + 4, m.name, 10);
  put16(p + 14, m.instance);
  put16(p + 16, m.users);
  SDL_snprintf((char *)p + 18, 256, "C:\\%s", m.file);
  put16(p + 274, i + 1);
  return true;
}

static uint32_t ModuleFirst(uint8_t *a) { return describe_module(P(0), 0); }
static uint32_t ModuleNext(uint8_t *a) {
  return P(0) && describe_module(P(0), get16((uint8_t *)P(0) + 274));
}

static uint32_t ModuleFindName(uint8_t *a) {
  ModuleInfo m;
  for (int i = 0; P(0) && module_info(i, &m); i++)
    if (!strcasecmp(m.name, P(0)))
      return describe_module(P(4), i) ? m.instance : 0;
  return 0;
}

static uint32_t ModuleFindHandle(uint8_t *a) {
  ModuleInfo m;
  for (int i = 0; module_info(i, &m); i++)
    if (m.instance == W(0))
      return describe_module(P(2), i) ? m.instance : 0;
  return 0;
}

static uint32_t TaskFirst(uint8_t *a) {
  uint8_t *p = P(0);
  ModuleInfo m;
  if (!p || !module_info(0, &m))
    return 0;
  memset(p + 4, 0, 36);
  put16(p + 4, current_task());
  put16(p + 8, m.instance), put16(p + 10, m.instance);
  put16(p + 12, regs.ss), put16(p + 14, regs.sp);
  SDL_strlcpy((char *)p + 26, m.name, 10);
  return 1;
}

static uint32_t TaskFindHandle(uint8_t *a) {
  return W(0) == current_task() ? TaskFirst(a + 2) : 0;
}

static uint32_t GlobalHandleToSel(uint8_t *a) { return W(0); }

static uint32_t GlobalEntryHandle(uint8_t *a) {
  uint8_t *p = P(2);
  uint32_t size = segment_size(W(0));
  if (!p || !size)
    return 0;
  put32(p + 4, 0x10000);
  put32(p + 8, size);
  put16(p + 12, W(0));
  memset(p + 14, 0, 24);
  return 1;
}

static uint32_t transfer(uint8_t *a, bool out) {
  uint32_t size = segment_size(W(12)), at = D(8), n = D(0),
           room = D(4) >> 16 ? segment_size(D(4) >> 16) : 0;
  room -= SDL_min(room, D(4) & 0xffff);
  if (at >= size)
    return 0;
  n = SDL_min(SDL_min(n, size - at), room);
  if (!n)
    return 0;
  uint8_t *there = linear(W(12)) + at, *here = P(4);
  memmove(out ? there : here, out ? here : there, n);
  return n;
}

static uint32_t MemoryRead(uint8_t *a) { return transfer(a, false); }
static uint32_t MemoryWrite(uint8_t *a) { return transfer(a, true); }

static uint32_t TerminateApp(uint8_t *a) { exit(W(0) & 0xff); }

#define CTL3D_API(module)                                                      \
  {module, 1, "Ctl3dGetVer", 0, Ctl3dGetVer},                                  \
      {module, 2, "Ctl3dSubclassDlg", 4, yes},                                 \
      {module, 3, "Ctl3dSubclassCtl", 2, yes},                                 \
      {module, 4, "Ctl3dCtlColor", 6, nothing},                                \
      {module, 5, "Ctl3dEnabled", 0, yes},                                     \
      {module, 6, "Ctl3dColorChange", 0, yes},                                 \
      {module, 12, "Ctl3dRegister", 2, yes},                                   \
      {module, 13, "Ctl3dUnregister", 2, yes},                                 \
      {module, 16, "Ctl3dAutoSubclass", 2, yes},                               \
      {module, 17, "Ctl3dDlgProc", 10, nothing},                               \
      {module, 18, "Ctl3dCtlColorEx", 8, nothing},                             \
      {module, 20, "Ctl3dDlgFramePaint", 10, nothing},                         \
      {module, 21, "Ctl3dSubclassDlgEx", 6, yes},                              \
      {module, 22, "Ctl3dWinIniChange", 0, nothing},                           \
      {module, 23, "Ctl3dIsAutoSubclass", 0, yes},                             \
      {module, 24, "Ctl3dUnAutoSubclass", 0, yes},                             \
      {module, 25, "Ctl3dSubclassCtlEx", 4, yes},                              \
      {module, 26, "Ctl3dUnsubclassCtl", 2, yes}, {                            \
    module, 27, "Ctl3dAutoSubclassEx", 6, yes                                  \
  }

const Api library_api[] = {
    CTL3D_API("CTL3D"),
    CTL3D_API("CTL3DV2"),
    {"VER", 2, "GetFileResourceSize", 16, GetFileResourceSize},
    {"VER", 3, "GetFileResource", 24, GetFileResource},
    {"VER", 6, "GetFileVersionInfoSize", 8, GetFileVersionInfoSize},
    {"VER", 7, "GetFileVersionInfo", 16, GetFileVersionInfo},
    {"VER", 8, "VerFindFile", 30, VerFindFile},
    {"VER", 9, "VerInstallFile", 30, VerInstallFile},
    {"VER", 10, "VerLanguageName", 8, VerLanguageName},
    {"VER", 11, "VerQueryValue", 16, VerQueryValue},
    {"LZEXPAND", 1, "LZCopy", 4, LZCopy},
    {"LZEXPAND", 2, "LZOpenFile", 10, LZOpenFile},
    {"LZEXPAND", 3, "LZInit", 2, LZInit},
    {"LZEXPAND", 4, "LZSeek", 8, _llseek},
    {"LZEXPAND", 5, "LZRead", 8, _lread},
    {"LZEXPAND", 6, "LZClose", 2, _lclose},
    {"LZEXPAND", 7, "LZStart", 0, yes},
    {"LZEXPAND", 8, "CopyLZFile", 4, LZCopy},
    {"LZEXPAND", 9, "LZDone", 0, yes},
    {"LZEXPAND", 10, "GetExpandedName", 8, GetExpandedName},
    {"TOOLHELP", 50, "GlobalHandleToSel", 2, GlobalHandleToSel},
    {"TOOLHELP", 51, "GlobalFirst", 6, nothing},
    {"TOOLHELP", 52, "GlobalNext", 6, nothing},
    {"TOOLHELP", 53, "GlobalInfo", 4, nothing},
    {"TOOLHELP", 54, "GlobalEntryHandle", 6, GlobalEntryHandle},
    {"TOOLHELP", 55, "GlobalEntryModule", 8, nothing},
    {"TOOLHELP", 56, "LocalInfo", 6, nothing},
    {"TOOLHELP", 57, "LocalFirst", 6, nothing},
    {"TOOLHELP", 58, "LocalNext", 4, nothing},
    {"TOOLHELP", 59, "ModuleFirst", 4, ModuleFirst},
    {"TOOLHELP", 60, "ModuleNext", 4, ModuleNext},
    {"TOOLHELP", 61, "ModuleFindName", 8, ModuleFindName},
    {"TOOLHELP", 62, "ModuleFindHandle", 6, ModuleFindHandle},
    {"TOOLHELP", 63, "TaskFirst", 4, TaskFirst},
    {"TOOLHELP", 64, "TaskNext", 4, nothing},
    {"TOOLHELP", 65, "TaskFindHandle", 6, TaskFindHandle},
    {"TOOLHELP", 66, "StackTraceFirst", 6, nothing},
    {"TOOLHELP", 67, "StackTraceCSIPFirst", 12, nothing},
    {"TOOLHELP", 68, "StackTraceNext", 4, nothing},
    {"TOOLHELP", 69, "ClassFirst", 4, nothing},
    {"TOOLHELP", 70, "ClassNext", 4, nothing},
    {"TOOLHELP", 71, "SystemHeapInfo", 4, SystemHeapInfo},
    {"TOOLHELP", 72, "MemManInfo", 4, MemManInfo},
    {"TOOLHELP", 73, "NotifyRegister", 8, yes},
    {"TOOLHELP", 74, "NotifyUnregister", 2, yes},
    {"TOOLHELP", 75, "InterruptRegister", 6, yes},
    {"TOOLHELP", 76, "InterruptUnRegister", 2, yes},
    {"TOOLHELP", 77, "TerminateApp", 4, TerminateApp},
    {"TOOLHELP", 78, "MemoryRead", 14, MemoryRead},
    {"TOOLHELP", 79, "MemoryWrite", 14, MemoryWrite},
    {"TOOLHELP", 80, "TimerCount", 4, TimerCount},
    {0},
};
