#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __i386__
#define SEL(i) ((uint16_t)((i) << 3 | 7))
#else
#define SEL(i) ((uint16_t)((i) << 3))
#endif

enum { MAXSEG = 1024, MAXTHUNK = 1024, ROOM = 256 };

typedef struct {
  uint32_t ax, bx, cx, dx, si, di, bp;
  uint32_t ip;
  uint16_t cs, pad;
  uint32_t sp;
  uint16_t ss, pad2;
  uint16_t ds, pad3;
  uint16_t es, pad4;
} Regs;

typedef struct {
  uint16_t ax, bx, cx, dx, si, di, ds, es;
  bool carry;
} Dos;

typedef struct {
  const char *module;
  int ordinal;
  const char *name;
  int args;
  uint32_t (*fn)(uint8_t *a);
} Api;

typedef struct {
  int16_t left, top, right, bottom;
} Rect16;

typedef struct {
  const char *name, *file;
  uint16_t instance;
  int users;
} ModuleInfo;

extern Regs regs;
extern const Api gdi_api[], user_api[], kernel_api[], control_api[],
    extra_api[], library_api[], sound_api[];
extern uint16_t dgroup;
extern const char *program;

static inline uint16_t get16(const void *p) { return *(const uint16_t *)p; }
static inline uint32_t get32(const void *p) { return *(const uint32_t *)p; }
static inline void put16(void *p, uint32_t v) { *(uint16_t *)p = v; }
static inline void put32(void *p, uint32_t v) { *(uint32_t *)p = v; }

#define W(o) get16(a + (o))
#define I(o) ((int16_t)get16(a + (o)))
#define D(o) get32(a + (o))
#define P(o) far(D(o))

void cpu_init(void);
uint8_t *cpu_map(int i, uint32_t size, bool code);
void cpu_unmap(int i, uint8_t *p, uint32_t size);
void cpu_thunks(uint16_t sel, uint8_t *p);
int cpu_run(void);
void cpu_alias(int i, uint8_t *p, uint32_t size, bool code);
void interrupt21(Dos *r);
bool interrupt(int n, Dos *r);

struct stat;
bool dos_path(const char *name, char *out);
bool find_file(int skip, const char *match, int attributes, char *name,
               struct stat *st);
void fatal(const char *fmt, ...)
    __attribute__((noreturn, format(printf, 1, 2)));
uint16_t new_segment(uint32_t size, bool code);
void free_segment(uint16_t sel);
uint32_t segment_size(uint16_t sel);
uint8_t *linear(uint16_t sel);
void *far(uint32_t p);
uint32_t call16(uint32_t proc, int words, const uint16_t *arg);
uint32_t native_proc(int ordinal);
uint8_t *find_resource(uint16_t instance, uint32_t type, uint32_t name,
                       uint32_t *size);
uint8_t *file_resource(const char *name, uint32_t type, uint32_t id,
                       uint32_t *size);
bool module_info(int i, ModuleInfo *info);
int file_number(uint16_t h);
uint16_t current_task(void);
bool replace_file(uint16_t h, int fd);
uint32_t OpenFile(uint8_t *a);
uint32_t _lclose(uint8_t *a);
uint32_t _lread(uint8_t *a);
uint32_t _llseek(uint8_t *a);

uint16_t gdi_window_dc(uint16_t window, const Rect16 *limit);
void window_area(uint16_t h, Rect16 *r, const Rect16 **holes, int *n);
void gdi_release(uint16_t dc);
void gdi_limit(uint16_t dc, const Rect16 *limit);
void gdi_fill(uint16_t dc, Rect16 r, uint16_t brush);
uint16_t gdi_white(void);
uint16_t gdi_color(uint32_t rgb);
uint16_t gdi_font(uint16_t dc, uint16_t font);
uint16_t gdi_icon(uint16_t instance, uint32_t name);
void gdi_draw_icon(uint16_t dc, int x, int y, uint16_t icon);
void gdi_ink(uint16_t dc, uint32_t ink, uint32_t paper, bool opaque);
int gdi_width(uint16_t font, const char *s, int n);
int gdi_text(uint16_t dc, Rect16 *r, const char *s, int n, int flags);
uint32_t blit(uint16_t hd, int x, int y, int w, int h, uint16_t hs, int sx,
              int sy, uint32_t rop);
uint32_t system_color(int i);
void gdi_screen(int w, int h);
void busy(void);
bool sound_due(void);
int sound_wait(int ms);
void sound_pump(void);
void gdi_caret(int x, int y, int w, int h, bool on);
void gdi_present(SDL_Window *win, int scale);
extern int screen_w, screen_h;
