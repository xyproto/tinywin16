#pragma once
#include "win16.h"

enum { MAXWIN = 256, MAXCLASS = 64, BAR = 10, CAPTION = 11 };
enum {
  WM_CREATE = 1,
  WM_DESTROY = 2,
  WM_MOVE = 3,
  WM_SIZE = 5,
  WM_ACTIVATE = 6,
  WM_SETFOCUS = 7,
  WM_KILLFOCUS = 8,
  WM_ENABLE = 10,
  WM_SETTEXT = 12,
  WM_GETTEXT = 13,
  WM_GETTEXTLENGTH = 14,
  WM_PAINT = 15,
  WM_CLOSE = 16,
  WM_QUERYENDSESSION = 17,
  WM_QUIT = 18,
  WM_ERASEBKGND = 20,
  WM_SHOWWINDOW = 24,
  WM_CTLCOLOR = 25,
  WM_DRAWITEM = 43,
  WM_MEASUREITEM = 44,
  WM_SETFONT = 48,
  WM_GETFONT = 49,
  WM_NCCREATE = 0x81,
  WM_NCDESTROY = 0x82,
  WM_NCHITTEST = 0x84,
  WM_GETDLGCODE = 0x87,
  WM_KEYDOWN = 256,
  WM_KEYUP = 257,
  WM_CHAR = 258,
  WM_SYSKEYDOWN = 260,
  WM_SYSKEYUP = 261,
  WM_INITDIALOG = 0x110,
  WM_COMMAND = 0x111,
  WM_SYSCOMMAND = 0x112,
  WM_TIMER = 0x113,
  WM_HSCROLL = 0x114,
  WM_VSCROLL = 0x115,
  WM_INITMENU = 0x116,
  WM_INITMENUPOPUP = 0x117,
  WM_MOUSEMOVE = 512,
  WM_LBUTTONDOWN = 513,
  WM_LBUTTONUP = 514,
  WM_LBUTTONDBLCLK = 515,
  WM_RBUTTONDOWN = 516,
  WM_MBUTTONDOWN = 519,
  WM_USER = 1024,
};
enum {
  WS_POPUP = (int)0x80000000,
  WS_CHILD = 0x40000000,
  WS_VISIBLE = 0x10000000,
  WS_DISABLED = 0x08000000,
  WS_CLIPSIBLINGS = 0x04000000,
  WS_CAPTION = 0x00c00000,
  WS_BORDER = 0x00800000,
  WS_DLGFRAME = 0x00400000,
  WS_VSCROLL = 0x00200000,
  WS_HSCROLL = 0x00100000,
  WS_SYSMENU = 0x00080000,
  WS_THICKFRAME = 0x00040000,
  WS_GROUP = 0x00020000,
  WS_TABSTOP = 0x00010000,
};
enum {
  GRAY = 0xc0c0c0,
  DARK = 0x808080,
  INK = 0,
  PAPER = 0xffffff,
  TEAL = 0x808000
};

typedef struct {
  char name[64];
  uint32_t proc, menu;
  uint16_t brush, style, icon, cursor, instance;
  int extra;
  bool popup;
} Class;

typedef struct {
  char *text;
  uint32_t data;
  bool on;
} Item;

typedef struct {
  bool used, visible, erase, disabled, frame, dialog, ended, sysbar, pressed,
      zoomed;
  Class *class;
  uint32_t style, proc, dlgproc;
  uint16_t parent, id, menu, sysmenu, dc, font, icon, instance, lastfocus;
  int z, nextra, result, code;
  Rect16 r, in, update, normal;
  char *text;
  uint8_t *extra;
  int pos[2], min[2], max[2];
  Item *items;
  int count, sel, top, caret, limit, state;
  bool (*hook)(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp);
} Window;

typedef struct {
  uint16_t hwnd, msg, wp;
  uint32_t lp;
  int ch;
} Msg;

extern Window wins[MAXWIN];
extern uint16_t mainwin, focus, capture;
extern bool quitting;

typedef struct {
  uint16_t window;
  int x, y, w, h, hidden;
} Caret;

extern Caret caret;

Window *window(uint16_t h);
Class *find_class(const char *name);
Class *class_at(uint32_t name);
Class *new_class(const char *name, uint32_t proc, uint16_t style);
uint16_t create(Class *c, const char *title, uint32_t style, Rect16 r,
                uint16_t parent, uint16_t id, uint16_t instance,
                const uint8_t *a);
void destroy(uint16_t h);
void show(uint16_t h, bool on);
uint32_t send(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp);
void post(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp, int ch);
void invalidate(uint16_t h, const Rect16 *r, bool erase);
void set_focus(uint16_t h);
void set_text(uint16_t h, const char *s);
void enable(uint16_t h, bool on);
void raise(uint16_t h);
void frames(uint16_t h);
void moved(uint16_t h, Rect16 r);
void zoom(uint16_t h, bool on);
void mdi_click(uint16_t h);
bool step(Msg *m);
bool poll_step(Msg *m, int ms);
void relayout(uint16_t h);
void dispatch(const Msg *m);
uint32_t def_proc(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp);
uint16_t begin_paint(uint16_t h, Rect16 *u, bool *erase);
void end_paint(uint16_t h, uint16_t dc);
uint32_t push_text(const char *s, int room);
void pop_text(int room);
Rect16 place(uint16_t h);
Rect16 inside(uint16_t h);
bool empty(Rect16 r);
bool in_rect(Rect16 r, int x, int y);

void controls_init(void);
void draw_bar(uint16_t h, uint16_t dc, Rect16 r);
void bar_click(uint16_t h, int x);
int bar_find(uint16_t h, int vk);
void bar_key(uint16_t h, int vk);
void draw_scroll(uint16_t dc, Rect16 r, bool vertical, int pos, int min,
                 int max);
void track_scroll(uint16_t h, Rect16 r, bool vertical, int x, int y,
                  bool control);
uint16_t load_menu(uint16_t instance, uint32_t name);
int message_box(uint16_t owner, const char *text, const char *title, int flags);
bool dialog_message(uint16_t h, const Msg *m);
void box(uint16_t dc, Rect16 r, bool sunken);
void outline(uint16_t dc, Rect16 r, uint32_t c);
