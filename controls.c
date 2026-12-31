#include "window.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
  P_BUTTON = 1,
  P_STATIC,
  P_EDIT,
  P_LIST,
  P_COMBO,
  P_SCROLL,
  P_DIALOG,
  P_POPUP
};
enum { MAXMENU = 128, ROW = 10, LEVELS = 8, HIGHLIGHT = 0x800000 };
enum {
  GRAYED = 1,
  DISABLED = 2,
  CHECKED = 8,
  SUBMENU = 0x10,
  BREAKS = 0x60,
  BYPOSITION = 0x400,
  SEPARATOR = 0x800
};
enum { T_EDIT = 1, T_LIST, T_BUTTON, T_DIALOG, T_SCROLL, T_STATIC };

typedef struct {
  char *text;
  uint16_t flags, id;
} Entry;

typedef struct {
  bool used;
  Entry *items;
  int count;
} Menu;

typedef struct {
  uint16_t win, menu;
  int hot, wide;
} Level;

static Menu menus[MAXMENU];
static Level levels[LEVELS];
static int depth, barhot = -1;
static uint16_t barowner;
static Class *popup_class;

static int dialog_x(int x) { return x * (screen_w < 400 ? 6 : 7) / 4; }

static uint8_t *push_bytes(int n) {
  regs.sp = (regs.sp - ((n + 1) & ~1)) & 0xffff;
  uint8_t *p = linear(regs.ss) + regs.sp;
  memset(p, 0, n);
  return p;
}

static uint32_t here(void) { return regs.ss << 16 | regs.sp; }

void outline(uint16_t dc, Rect16 r, uint32_t c) {
  uint16_t b = gdi_color(c);
  gdi_fill(dc, (Rect16){r.left, r.top, r.right, r.top + 1}, b);
  gdi_fill(dc, (Rect16){r.left, r.bottom - 1, r.right, r.bottom}, b);
  gdi_fill(dc, (Rect16){r.left, r.top + 1, r.left + 1, r.bottom - 1}, b);
  gdi_fill(dc, (Rect16){r.right - 1, r.top + 1, r.right, r.bottom - 1}, b);
}

void box(uint16_t dc, Rect16 r, bool sunken) {
  uint16_t light = gdi_color(sunken ? DARK : PAPER),
           dark = gdi_color(sunken ? PAPER : DARK);
  gdi_fill(dc, r, gdi_color(GRAY));
  gdi_fill(dc, (Rect16){r.left, r.top, r.right - 1, r.top + 1}, light);
  gdi_fill(dc, (Rect16){r.left, r.top + 1, r.left + 1, r.bottom - 1}, light);
  gdi_fill(dc, (Rect16){r.left, r.bottom - 1, r.right, r.bottom}, dark);
  gdi_fill(dc, (Rect16){r.right - 1, r.top, r.right, r.bottom - 1}, dark);
}

static void arrow(uint16_t dc, Rect16 r, int dir) {
  int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
  uint16_t b = gdi_color(INK);
  box(dc, r, false);
  for (int i = 0; i < 3; i++) {
    int k = dir == 0 || dir == 2 ? i - 1 : 1 - i;
    if (dir < 2)
      gdi_fill(
          dc,
          (Rect16){cx - 1 - i + (dir == 1 ? 0 : 0), cy + k, cx + i, cy + k + 1},
          b);
    else
      gdi_fill(dc, (Rect16){cx + k - 1, cy - i, cx + k, cy + i + 1}, b);
  }
}

static uint16_t control_brush(uint16_t h, uint16_t dc, int type) {
  Window *w = &wins[h];
  uint16_t parent = window(w->parent) ? w->parent : h;
  gdi_ink(dc, INK, type == T_EDIT || type == T_LIST ? PAPER : GRAY, true);
  if (w->font)
    gdi_font(dc, w->font);
  uint32_t b = send(parent, WM_CTLCOLOR, dc, h | (uint32_t)type << 16) & 0xffff;
  return b ? b : gdi_color(type == T_EDIT || type == T_LIST ? PAPER : GRAY);
}

static void notify(uint16_t h, int code) {
  Window *w = window(h);
  if (w && window(w->parent))
    send(w->parent, WM_COMMAND, w->id, h | (uint32_t)code << 16);
}

static void refresh(uint16_t h) { invalidate(h, NULL, true); }

static bool common(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp,
                   uint32_t *r) {
  Window *w = &wins[h];
  switch (msg) {
  case WM_ERASEBKGND:
    *r = 1;
    return true;
  case WM_SETFONT:
    w->font = wp;
    if (lp & 0xffff)
      refresh(h);
    return true;
  case WM_GETFONT:
    *r = w->font;
    return true;
  case WM_ENABLE:
    refresh(h);
    return true;
  case WM_SETTEXT:
    set_text(h, far(lp));
    refresh(h);
    *r = 1;
    return true;
  }
  return false;
}

static void draw_item(uint16_t h, uint16_t dc, int kind, int item, int action,
                      int state, Rect16 r, uint32_t data) {
  Window *w = &wins[h];
  uint8_t *p = push_bytes(26);
  put16(p, kind), put16(p + 2, w->id), put16(p + 4, item), put16(p + 6, action),
      put16(p + 8, state), put16(p + 10, h), put16(p + 12, dc);
  memcpy(p + 14, &r, 8);
  put32(p + 22, data);
  send(w->parent, WM_DRAWITEM, w->id, here());
  pop_text(26);
}

static bool is_radio(const Window *w) {
  return (w->style & 15) == 4 || (w->style & 15) == 9;
}

static uint16_t next_control(uint16_t dialog, uint16_t from, bool back,
                             bool group) {
  int step = back ? MAXWIN - 1 : 1, start = from ? from : back ? 0 : 0;
  uint16_t parent = dialog;
  if (group && from) {
    int first = from, last = from;
    while (first > 1 && !(wins[first].style & WS_GROUP)) {
      int k = first - 1;
      while (k > 0 && !(wins[k].used && wins[k].style & WS_CHILD &&
                        wins[k].parent == parent))
        k--;
      if (!k)
        break;
      first = k;
    }
    for (int k = last + 1; k < MAXWIN; k++) {
      if (!wins[k].used || !(wins[k].style & WS_CHILD) ||
          wins[k].parent != parent)
        continue;
      if (wins[k].style & WS_GROUP)
        break;
      last = k;
    }
    for (int i = 0, k = from; i < MAXWIN; i++) {
      k = back ? (k <= first ? last : k - 1) : k >= last ? first : k + 1;
      if (wins[k].used && wins[k].parent == parent &&
          wins[k].style & WS_CHILD && wins[k].visible && !wins[k].disabled)
        return k;
    }
    return from;
  }
  for (int i = 0, k = start; i < MAXWIN; i++) {
    k = (k + step) % MAXWIN;
    Window *w = &wins[k];
    if (w->used && w->style & WS_CHILD && w->parent == parent && w->visible &&
        !w->disabled && w->style & WS_TABSTOP)
      return k;
  }
  return from;
}

static uint16_t child_with_id(uint16_t parent, uint16_t id) {
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].style & WS_CHILD && wins[i].parent == parent &&
        wins[i].id == id)
      return i;
  return 0;
}

static void check_radio(uint16_t h) {
  uint16_t parent = wins[h].parent;
  for (uint16_t k = next_control(parent, h, false, true); k && k != h;
       k = next_control(parent, k, false, true))
    if (is_radio(&wins[k]) && wins[k].state & 3 &&
        wins[k].class->proc == native_proc(P_BUTTON)) {
      wins[k].state &= ~3;
      refresh(k);
    }
  wins[h].state |= 1;
  refresh(h);
}

static void click(uint16_t h) {
  Window *w = &wins[h];
  int kind = w->style & 15, state = w->state & 3;
  if (kind == 3 || kind == 6)
    w->state = (w->state & ~3) | (state + 1) % (kind == 3 ? 2 : 3);
  else if (kind == 9)
    check_radio(h);
  refresh(h);
  notify(h, 0);
}

static void paint_button(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  Rect16 r = inside(h), t = r;
  int kind = w->style & 15, tall = r.bottom - r.top;
  uint16_t back = control_brush(h, dc, T_BUTTON);
  uint32_t ink = w->disabled ? DARK : INK;
  if (kind == 11) {
    draw_item(h, dc, 4, 0, 1,
              (w->pressed ? 1 : 0) | (w->disabled ? 4 : 0) |
                  (focus == h ? 16 : 0),
              r, 0);
    return;
  }
  if (kind == 7) {
    gdi_ink(dc, ink, GRAY, true);
    r.top = 4;
    outline(dc, r, DARK);
    t = (Rect16){6, 0, r.right - 4, 8};
    if (*w->text)
      gdi_text(dc, &t, w->text, -1, 0x20);
    return;
  }
  if (kind < 2) {
    gdi_ink(dc, ink, GRAY, false);
    outline(dc, r, INK);
    if (kind == 1 || focus == h) {
      r = (Rect16){1, 1, r.right - 1, r.bottom - 1};
      outline(dc, r, INK);
    }
    r = (Rect16){r.left + 1, r.top + 1, r.right - 1, r.bottom - 1};
    box(dc, r, w->pressed);
    int down = w->pressed ? 1 : 0;
    t = (Rect16){r.left + down, r.top + down + 1, r.right + down,
                 r.bottom + down};
    gdi_text(dc, &t, w->text, -1, 0x25);
    if (focus == h) {
      Rect16 f = {0, 0, 0, 0};
      gdi_text(dc, &f, w->text, -1, 0x420);
      int x = (t.left + t.right - f.right) / 2;
      outline(dc, (Rect16){x - 2, t.bottom - 3, x + f.right + 2, t.bottom - 2},
              DARK);
    }
    return;
  }
  gdi_fill(dc, r, back);
  int y = (tall - 9) / 2;
  Rect16 b = {0, y, 9, y + 9};
  gdi_fill(dc, b, gdi_color(w->pressed ? GRAY : PAPER));
  if (is_radio(w)) {
    gdi_fill(dc, b, back);
    gdi_fill(dc, (Rect16){1, y + 1, 8, y + 8},
             gdi_color(w->pressed ? GRAY : PAPER));
    outline(dc, (Rect16){2, y, 7, y + 9}, INK);
    outline(dc, (Rect16){0, y + 2, 9, y + 7}, INK);
    gdi_fill(dc, (Rect16){2, y + 1, 7, y + 8},
             gdi_color(w->pressed ? GRAY : PAPER));
    gdi_fill(dc, (Rect16){1, y + 2, 8, y + 7},
             gdi_color(w->pressed ? GRAY : PAPER));
    if (w->state & 3)
      gdi_fill(dc, (Rect16){3, y + 3, 6, y + 6}, gdi_color(INK));
  } else {
    outline(dc, b, INK);
    if ((w->state & 3) == 2)
      gdi_fill(dc, (Rect16){2, y + 2, 7, y + 7}, gdi_color(DARK));
    for (int i = 0; (w->state & 3) == 1 && i < 7; i++) {
      gdi_fill(dc, (Rect16){1 + i, y + 1 + i, 2 + i, y + 2 + i},
               gdi_color(INK));
      gdi_fill(dc, (Rect16){7 - i, y + 1 + i, 8 - i, y + 2 + i},
               gdi_color(INK));
    }
  }
  t.left = 13;
  gdi_ink(dc, ink, GRAY, false);
  gdi_text(dc, &t, w->text, -1, 0x24);
  if (focus == h) {
    Rect16 f = {0, 0, 0, 0};
    gdi_text(dc, &f, w->text, -1, 0x420);
    gdi_fill(dc, (Rect16){13, tall / 2 + 5, 13 + f.right, tall / 2 + 6},
             gdi_color(DARK));
  }
}

static void paint(uint16_t h, void (*draw)(uint16_t h, uint16_t dc)) {
  Rect16 u;
  bool erase;
  uint16_t dc = begin_paint(h, &u, &erase);
  draw(h, dc);
  end_paint(h, dc);
}

static uint32_t button_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  if (!w)
    return 0;
  int kind = w->style & 15;
  bool in = in_rect(inside(h), (int16_t)lp, (int16_t)(lp >> 16));
  if (common(h, msg, wp, lp, &r))
    return r;
  switch (msg) {
  case WM_CREATE:
    if (kind == 7)
      w->state |= 0x10000;
    return 0;
  case WM_PAINT:
    paint(h, paint_button);
    return 0;
  case WM_GETDLGCODE:
    return kind == 7     ? 0x100
           : kind == 0   ? 0x2020
           : kind == 1   ? 0x2010
           : is_radio(w) ? 0x2040
                         : 0x2000;
  case WM_LBUTTONDBLCLK:
  case WM_LBUTTONDOWN:
    if (kind == 7)
      return 0;
    w->pressed = true;
    capture = h;
    set_focus(h);
    refresh(h);
    return 0;
  case WM_MOUSEMOVE:
    if (capture == h && w->pressed != in)
      w->pressed = in, refresh(h);
    return 0;
  case WM_LBUTTONUP:
    if (capture != h)
      return 0;
    capture = 0;
    w->pressed = false;
    refresh(h);
    if (in)
      click(h);
    return 0;
  case WM_KEYDOWN:
    if (wp == ' ' && !w->pressed)
      w->pressed = true, refresh(h);
    return 0;
  case WM_KEYUP:
    if (wp == ' ' && w->pressed) {
      w->pressed = false;
      click(h);
    }
    return 0;
  case WM_SETFOCUS:
  case WM_KILLFOCUS:
    w->pressed = false;
    refresh(h);
    if (msg == WM_SETFOCUS && kind == 9 && !(w->state & 3) && !capture)
      click(h);
    return 0;
  case WM_USER:
    return w->state & 3;
  case WM_USER + 1:
    if (is_radio(w))
      w->style = wp ? w->style | WS_TABSTOP : w->style & ~WS_TABSTOP;
    w->state = (w->state & ~3) | SDL_min(wp, 2);
    refresh(h);
    return 0;
  case WM_USER + 2:
    return (w->state & 3) | (w->pressed ? 4 : 0) | (focus == h ? 8 : 0);
  case WM_USER + 3:
    w->pressed = wp;
    refresh(h);
    return 0;
  case WM_USER + 4:
    w->style = (w->style & ~15) | (wp & 15);
    refresh(h);
    return 0;
  }
  return def_proc(h, msg, wp, lp);
}

static void paint_static(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  Rect16 r = inside(h);
  int kind = w->style & 15;
  static const uint32_t colors[] = {INK, DARK, PAPER};
  uint16_t back = control_brush(h, dc, T_STATIC);
  if (kind >= 4 && kind <= 6) {
    gdi_fill(dc, r, gdi_color(colors[kind - 4]));
  } else if (kind >= 7 && kind <= 9) {
    outline(dc, r, colors[kind - 7]);
  } else {
    gdi_fill(dc, r, back);
    if (kind == 3)
      gdi_draw_icon(dc, 0, 0, w->icon);
    else
      gdi_text(dc, &r, w->text, -1,
               (kind < 3 ? kind | 0x50 : 0x40) | (w->style & 0x80 ? 0x800 : 0));
  }
}

static uint32_t static_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  if (!w)
    return 0;
  if (common(h, msg, wp, lp, &r))
    return r;
  int kind = w->style & 15;
  switch (msg) {
  case WM_CREATE:
    if (kind >= 7 && kind <= 9)
      w->state |= 0x10000;
    if (kind == 3 && *w->text) {
      w->icon =
          gdi_icon(w->instance, *w->text == '\1' ? (uint32_t)atoi(w->text + 1)
                                                 : push_text(w->text, 256));
      if (*w->text != '\1')
        pop_text(256);
      w->r.right = w->r.left + 32, w->r.bottom = w->r.top + 32;
    }
    return 0;
  case WM_PAINT:
    paint(h, paint_static);
    return 0;
  case WM_GETDLGCODE:
    return 0x100;
  case WM_USER: {
    uint16_t old = w->icon;
    w->icon = wp;
    refresh(h);
    return old;
  }
  case WM_USER + 1:
    return w->icon;
  }
  return def_proc(h, msg, wp, lp);
}

static int edit_line(Window *w, int start, int *next) {
  const char *s = w->text;
  bool multi = w->style & 4, wrap = multi && !(w->style & 0x80);
  Rect16 r = inside(w - wins);
  int room = r.right - 4, wide = 0, i = start, space = -1;
  for (; s[i] && s[i] != '\n' && !(s[i] == '\r' && s[i + 1] == '\n'); i++) {
    wide += gdi_width(w->font, s + i, 1);
    if (wrap && wide > room && i > start) {
      *next = space > start ? space : i;
      return *next;
    }
    if (s[i] == ' ')
      space = i + 1;
  }
  *next = s[i] == '\r' ? i + 2 : s[i] ? i + 1 : -1;
  return i;
}

static int line_of(Window *w, int at, int *start) {
  int line = 0, next;
  for (*start = 0;; line++, *start = next) {
    edit_line(w, *start, &next);
    if (next < 0 || at < next)
      return line;
  }
}

static int line_start(Window *w, int line) {
  int at = 0, next;
  while (line-- > 0) {
    edit_line(w, at, &next);
    if (next < 0)
      return -1;
    at = next;
  }
  return at;
}

static int edit_width(Window *w, int from, int to) {
  if (w->style & 0x20)
    return (to - from) * gdi_width(w->font, "*", 1);
  return gdi_width(w->font, w->text + from, to - from);
}

static int edit_left(Window *w, int start, int end) {
  Rect16 r = inside(w - wins);
  int wide = edit_width(w, start, end);
  return (w->style & 3) == 1   ? (r.right - wide) / 2
         : (w->style & 3) == 2 ? r.right - wide - 2
                               : 2 - w->pos[0];
}

static int edit_at(Window *w, int x, int y) {
  int start = line_start(w, w->style & 4 ? w->top + SDL_max(y - 1, 0) / 9 : 0),
      next;
  if (start < 0)
    return strlen(w->text);
  int end = edit_line(w, start, &next), left = edit_left(w, start, end),
      i = start;
  while (i < end &&
         left + edit_width(w, start, i + 1) - gdi_width(w->font, "n", 1) / 2 <=
             x)
    i++;
  return i;
}

static void paint_edit(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  Rect16 r = inside(h);
  uint16_t back = control_brush(h, dc, T_EDIT);
  int start = line_start(w, w->top), from = SDL_min(w->sel, w->caret),
      to = SDL_max(w->sel, w->caret);
  bool multi = w->style & 4;
  int y = multi ? 1 : (r.bottom - 8) / 2;
  gdi_fill(dc, r, back);
  if (w->disabled)
    gdi_ink(dc, DARK, PAPER, false);
  for (int next; start >= 0 && y < r.bottom; start = next, y += 9) {
    int end = edit_line(w, start, &next), left = edit_left(w, start, end);
    Rect16 t = {left, y, INT16_MAX, y + 8};
    if (w->style & 0x20) {
      char stars[256];
      int n = SDL_min(end - start, 255);
      memset(stars, '*', n);
      gdi_text(dc, &t, stars, n, 0x920);
    } else {
      gdi_text(dc, &t, w->text + start, end - start, 0x920);
    }
    int u = SDL_clamp(from, start, end), v = SDL_clamp(to, start, end);
    if (u < v && (focus == h || w->style & 0x100))
      blit(dc, left + edit_width(w, start, u), y - 1, edit_width(w, u, v), 9, 0,
           0, 0, 0x550009);
    if (focus == h && w->caret >= start && (w->caret <= end) &&
        (next < 0 || w->caret < next) && from == to)
      gdi_fill(dc,
               (Rect16){left + edit_width(w, start, w->caret) - 1, y - 1,
                        left + edit_width(w, start, w->caret), y + 8},
               gdi_color(INK));
  }
}

static void edit_show(uint16_t h) {
  Window *w = &wins[h];
  Rect16 r = inside(h);
  int start, line = line_of(w, w->caret, &start),
             rows = SDL_max((r.bottom - 1) / 9, 1);
  if (w->style & 4) {
    if (line < w->top)
      w->top = line;
    if (line >= w->top + rows)
      w->top = line - rows + 1;
  }
  int x = edit_width(w, start, w->caret), room = SDL_max(r.right - 4, 8);
  if (x < w->pos[0] || !(w->style & 0x80 || !(w->style & 4)))
    w->pos[0] = SDL_max(0, x < w->pos[0] ? x - room / 4 : 0);
  else if (x - w->pos[0] > room)
    w->pos[0] = x - room * 3 / 4;
  if (w->style & WS_VSCROLL && w->style & 4) {
    int end, all = line_of(w, strlen(w->text), &end);
    if (w->max[1] != SDL_max(all - rows + 1, 0) || w->pos[1] != w->top)
      w->max[1] = SDL_max(all - rows + 1, 0), w->pos[1] = w->top,
      w->frame = true;
  }
  refresh(h);
}

static void edit_replace(uint16_t h, const char *s) {
  Window *w = &wins[h];
  int from = SDL_min(w->sel, w->caret), to = SDL_max(w->sel, w->caret),
      len = strlen(w->text), n = strlen(s);
  if (len - (to - from) + n > w->limit) {
    n = SDL_max(w->limit - len + to - from, 0);
    notify(h, 0x501);
  }
  char *t = malloc(len - (to - from) + n + 1);
  if (!t)
    return;
  memcpy(t, w->text, from);
  for (int i = 0; i < n; i++)
    t[from + i] = w->style & 8      ? SDL_toupper(s[i])
                  : w->style & 0x10 ? SDL_tolower(s[i])
                                    : s[i];
  strcpy(t + from + n, w->text + to);
  free(w->text);
  w->text = t;
  w->caret = w->sel = from + n;
  w->state |= 1;
  edit_show(h);
  notify(h, 0x400);
  notify(h, 0x300);
}

static void edit_copy(Window *w) {
  int from = SDL_min(w->sel, w->caret), n = abs(w->sel - w->caret);
  char *t = n && !(w->style & 0x20) ? SDL_strndup(w->text + from, n) : NULL;
  if (t)
    SDL_SetClipboardText(t);
  SDL_free(t);
}

static void edit_paste(uint16_t h) {
  Window *w = &wins[h];
  char *t = SDL_GetClipboardText(), *out = t ? malloc(strlen(t) * 2 + 1) : NULL;
  int n = 0;
  for (char *p = t; out && *p; p++) {
    if (*p == '\n' && !(w->style & 4))
      break;
    if (*p == '\n' && (p == t || p[-1] != '\r'))
      out[n++] = '\r';
    out[n++] = *p;
  }
  if (out) {
    out[n] = '\0';
    edit_replace(h, out);
  }
  free(out);
  SDL_free(t);
}

static void edit_key(uint16_t h, int vk) {
  Window *w = &wins[h];
  SDL_Keymod mod = SDL_GetModState();
  int len = strlen(w->text), start, line = line_of(w, w->caret, &start), next,
      end = edit_line(w, start, &next), at = w->caret;
  Rect16 r = inside(h);
  bool read = w->style & 0x800 || w->state & 2;
  switch (vk) {
  case 0x25:
    at -= at > 0 ? at > 1 && w->text[at - 1] == '\n' && w->text[at - 2] == '\r'
                       ? 2
                       : 1
                 : 0;
    break;
  case 0x27:
    at += at < len ? w->text[at] == '\r' && w->text[at + 1] == '\n' ? 2 : 1 : 0;
    break;
  case 0x24:
    at = mod & SDL_KMOD_CTRL ? 0 : start;
    break;
  case 0x23:
    at = mod & SDL_KMOD_CTRL ? len : end;
    break;
  case 0x26:
  case 0x28:
  case 0x21:
  case 0x22: {
    int rows = vk == 0x26 ? -1
               : vk == 0x28
                   ? 1
                   : (vk == 0x21 ? -1 : 1) * SDL_max(r.bottom / 9 - 1, 1);
    if (!(w->style & 4))
      return;
    int to = SDL_max(line + rows, 0), s = line_start(w, to),
        x = edit_width(w, start, at);
    if (s < 0) {
      at = len;
      break;
    }
    int e = edit_line(w, s, &next);
    for (at = s; at < e && edit_width(w, s, at + 1) <= x; at++)
      ;
    break;
  }
  case 0x2e:
    if (read)
      return;
    if (w->sel == w->caret)
      w->sel = SDL_min(len, w->caret + (w->text[w->caret] == '\r' &&
                                                w->text[w->caret + 1] == '\n'
                                            ? 2
                                            : 1));
    if (w->sel != w->caret)
      edit_replace(h, "");
    return;
  default:
    return;
  }
  w->caret = at;
  if (!(mod & SDL_KMOD_SHIFT))
    w->sel = at;
  edit_show(h);
}

static uint32_t edit_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  int start, next, at;
  if (!w)
    return 0;
  int len = strlen(w->text);
  if (msg == WM_SETTEXT)
    w->sel = w->caret = w->top = w->pos[0] = 0;
  if (common(h, msg, wp, lp, &r)) {
    if (msg == WM_SETTEXT) {
      w->state &= ~1;
      edit_show(h);
      notify(h, 0x400);
      notify(h, 0x300);
    }
    return r;
  }
  bool read = w->style & 0x800 || w->state & 2;
  switch (msg) {
  case WM_CREATE:
    w->sel = 0;
    return 0;
  case WM_PAINT:
    paint(h, paint_edit);
    return 0;
  case WM_GETDLGCODE:
    return 0x89 | (w->style & 4 && w->style & 0x1000 ? 4 : 0);
  case WM_SETFOCUS:
    refresh(h);
    notify(h, 0x100);
    return 0;
  case WM_KILLFOCUS:
    refresh(h);
    notify(h, 0x200);
    return 0;
  case WM_LBUTTONDBLCLK:
    for (at = w->caret; at > 0 && !SDL_isspace(w->text[at - 1]); at--)
      ;
    w->sel = at;
    for (; w->text[w->caret] && !SDL_isspace(w->text[w->caret]); w->caret++)
      ;
    refresh(h);
    return 0;
  case WM_LBUTTONDOWN:
    w->sel = w->caret = edit_at(w, (int16_t)lp, (int16_t)(lp >> 16));
    capture = h;
    set_focus(h);
    refresh(h);
    return 0;
  case WM_MOUSEMOVE:
    if (capture == h &&
        (at = edit_at(w, (int16_t)lp, (int16_t)(lp >> 16))) != w->caret)
      w->caret = at, edit_show(h);
    return 0;
  case WM_LBUTTONUP:
    if (capture == h)
      capture = 0;
    return 0;
  case WM_KEYDOWN:
    edit_key(h, wp);
    return 0;
  case WM_CHAR:
    if (wp == 3 || wp == 24)
      edit_copy(w);
    if (read ||
        (wp < ' ' && wp != 8 && wp != 13 && wp != 22 && wp != 24 && wp != 9))
      return 0;
    if (wp == 22) {
      edit_paste(h);
    } else if (wp == 13) {
      if (w->style & 4)
        edit_replace(h, "\r\n");
    } else if (wp == 8 || wp == 24) {
      if (w->sel == w->caret && wp == 8 && w->caret)
        w->sel =
            w->caret - (w->caret > 1 && w->text[w->caret - 1] == '\n' ? 2 : 1);
      if (w->sel != w->caret)
        edit_replace(h, "");
    } else {
      edit_replace(h, (char[]){wp, 0});
    }
    return 0;
  case WM_VSCROLL:
  case WM_USER + 6:
    at = msg == WM_VSCROLL ? (wp == 0              ? -1
                              : wp == 1            ? 1
                              : wp == 2            ? -5
                              : wp == 3            ? 5
                              : wp == 4 || wp == 5 ? (int)(lp & 0xffff) - w->top
                                                   : 0)
                           : (int16_t)lp;
    for (at += w->top; at > 0 && line_start(w, at) < 0; at--)
      ;
    w->top = SDL_max(at, 0);
    w->pos[1] = w->top;
    w->frame = true;
    refresh(h);
    return 1;
  case 0x300:
    edit_copy(w);
    if (!read)
      edit_replace(h, "");
    return 0;
  case 0x301:
    edit_copy(w);
    return 0;
  case 0x302:
    if (!read)
      edit_paste(h);
    return 0;
  case 0x303:
    if (!read)
      edit_replace(h, "");
    return 0;
  case WM_USER:
    return SDL_min(w->sel, w->caret) | SDL_max(w->sel, w->caret) << 16;
  case WM_USER + 1: {
    int from = lp & 0xffff, to = lp >> 16;
    if (from == 0xffff)
      from = to = w->caret;
    w->sel = SDL_min(from, len), w->caret = SDL_min(to, len);
    edit_show(h);
    return 1;
  }
  case WM_USER + 2:
    *(Rect16 *)far(lp) = inside(h);
    return 0;
  case WM_USER + 8:
    return w->state & 1;
  case WM_USER + 9:
    w->state = (w->state & ~1) | !!wp;
    return 0;
  case WM_USER + 10:
    return line_of(w, len, &start) + 1;
  case WM_USER + 11:
    if (wp == 0xffff)
      return line_of(w, w->caret, &start), start;
    return (uint16_t)line_start(w, wp);
  case WM_USER + 17:
    line_of(w, wp == 0xffff ? w->caret : wp, &start);
    return edit_line(w, start, &next) - start;
  case WM_USER + 18:
    edit_replace(h, far(lp) ? far(lp) : "");
    return 0;
  case WM_USER + 20: {
    char *out = far(lp);
    int room = get16(out);
    if ((start = line_start(w, wp)) < 0)
      return 0;
    int n = SDL_min(edit_line(w, start, &next) - start, room);
    memcpy(out, w->text + start, n);
    return n;
  }
  case WM_USER + 21:
    w->limit = wp ? wp : 32000;
    return 0;
  case WM_USER + 25:
    return line_of(w, wp == 0xffff ? w->caret : wp, &start);
  case WM_USER + 30:
    return w->top;
  case WM_USER + 31:
    w->state = (w->state & ~2) | (wp ? 2 : 0);
    return 1;
  }
  return def_proc(h, msg, wp, lp);
}

static bool has_strings(const Window *w, bool combo) {
  return !(w->style & 0x30) || w->style & (combo ? 0x200 : 0x40);
}

static int list_insert(uint16_t h, int at, uint32_t lp, const char *s,
                       bool sort) {
  Window *w = &wins[h];
  bool strings = s != NULL;
  if (w->count % 64 == 0) {
    Item *n = realloc(w->items, (w->count + 64) * sizeof(*n));
    if (!n)
      return -2;
    w->items = n;
  }
  if (at < 0 || at > w->count)
    at = w->count;
  if (sort && strings)
    for (at = 0; at < w->count && strcasecmp(w->items[at].text, s) <= 0; at++)
      ;
  memmove(w->items + at + 1, w->items + at,
          (w->count++ - at) * sizeof(*w->items));
  w->items[at] = (Item){strings ? strdup(s) : NULL, strings ? 0 : lp, false};
  if (w->sel >= at)
    w->sel++;
  return at;
}

static bool list_delete(Window *w, int at) {
  if (at < 0 || at >= w->count)
    return false;
  free(w->items[at].text);
  memmove(w->items + at, w->items + at + 1,
          (--w->count - at) * sizeof(*w->items));
  if (w->sel >= at)
    w->sel = w->sel == at ? -1 : w->sel - 1;
  return true;
}

static void list_clear(Window *w) {
  for (int i = 0; i < w->count; i++)
    free(w->items[i].text);
  w->count = w->top = w->caret = 0;
  w->sel = -1;
}

static int list_find(Window *w, int after, const char *s, bool exact) {
  int n = s ? strlen(s) : 0;
  for (int i = 1; s && i <= w->count; i++) {
    int k = (SDL_max(after, -1) + i) % w->count;
    if (w->items[k].text && (exact ? !strcasecmp(w->items[k].text, s)
                                   : !strncasecmp(w->items[k].text, s, n)))
      return k;
  }
  return -1;
}

static void list_files(uint16_t h, int attributes, const char *match) {
  char name[16], text[20];
  struct stat st;
  if (!match)
    return;
  for (int i = 0; !(attributes & 0x8000) && find_file(i, match, 0, name, &st);
       i++)
    list_insert(h, -1, 0, name, true);
  if (attributes & 0x10) {
    list_insert(h, -1, 0, "[..]", true);
    for (int i = 0; find_file(i, "*.*", 0x8010, name, &st); i++) {
      SDL_snprintf(text, sizeof(text), "[%s]", name);
      list_insert(h, -1, 0, text, true);
    }
  }
}

static int row_height(const Window *w) {
  return w->limit > 0 && w->limit < 1000 ? w->limit : 9;
}

static void list_bar(uint16_t h) {
  Window *w = &wins[h];
  int rows = SDL_max(inside(h).bottom / row_height(w), 1),
      most = SDL_max(w->count - rows, 0);
  w->top = SDL_clamp(w->top, 0, most);
  if (w->style & WS_VSCROLL && (w->max[1] != most || w->pos[1] != w->top))
    w->max[1] = most, w->pos[1] = w->top, w->frame = true;
  refresh(h);
}

static void list_select(uint16_t h, int at) {
  Window *w = &wins[h];
  int rows = SDL_max(inside(h).bottom / row_height(w), 1);
  w->sel = w->caret = SDL_clamp(at, -1, w->count - 1);
  if (w->sel >= 0) {
    if (w->sel < w->top)
      w->top = w->sel;
    if (w->sel >= w->top + rows)
      w->top = w->sel - rows + 1;
  }
  list_bar(h);
}

static void paint_list(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  Rect16 r = inside(h);
  uint16_t back = control_brush(h, dc, T_LIST);
  int tall = row_height(w), y = 0;
  bool many = w->style & 0x808;
  gdi_fill(dc, r, back);
  for (int i = w->top; i < w->count && y < r.bottom; i++, y += tall) {
    Rect16 t = {0, y, r.right, y + tall};
    bool on = many ? w->items[i].on : i == w->sel;
    if (w->style & 0x30) {
      draw_item(h, dc, 2, i, 1,
                (on ? 1 : 0) | (focus == h && i == w->caret ? 16 : 0), t,
                w->items[i].data);
      continue;
    }
    if (on)
      gdi_fill(dc, t, gdi_color(HIGHLIGHT));
    gdi_ink(dc, on ? PAPER : w->disabled ? DARK : INK, PAPER, false);
    t.left += 2, t.top++;
    gdi_text(dc, &t, w->items[i].text, -1, 0x860);
    if (many && focus == h && i == w->caret)
      outline(dc, (Rect16){0, y, r.right, y + tall}, DARK);
  }
}

static uint32_t list_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  if (!w)
    return 0;
  int at = (int16_t)wp, y = (int16_t)(lp >> 16),
      rows = SDL_max(inside(h).bottom / row_height(w), 1);
  bool many = w->style & 0x808, strings = has_strings(w, false),
       tell = w->style & 1, good = at >= 0 && at < w->count;
  if (common(h, msg, wp, lp, &r))
    return r;
  switch (msg) {
  case WM_CREATE:
    w->limit = 9;
    if (w->style & 0x30) {
      uint8_t *p = push_bytes(16);
      put16(p, 2), put16(p + 2, w->id), put16(p + 8, 9);
      send(w->parent, WM_MEASUREITEM, w->id, here());
      w->limit = SDL_clamp((int16_t)get16(p + 8), 8, 200);
      pop_text(16);
    }
    return 0;
  case WM_SIZE:
    list_bar(h);
    return 0;
  case WM_PAINT:
    paint(h, paint_list);
    return 0;
  case WM_GETDLGCODE:
    return 0x81;
  case WM_SETFOCUS:
  case WM_KILLFOCUS:
    refresh(h);
    if (tell)
      notify(h, msg == WM_SETFOCUS ? 4 : 5);
    return 0;
  case WM_LBUTTONDOWN:
  case WM_LBUTTONDBLCLK:
    set_focus(h);
    at = w->top + y / row_height(w);
    if (at >= w->count)
      return 0;
    if (many)
      w->items[at].on = !w->items[at].on;
    list_select(h, at);
    capture = msg == WM_LBUTTONDOWN ? h : 0;
    if (tell)
      notify(h, msg == WM_LBUTTONDOWN ? 1 : 2);
    return 0;
  case WM_MOUSEMOVE:
    at = SDL_clamp(w->top + (y < 0 ? -1 : y / row_height(w)), 0, w->count - 1);
    if (capture == h && !many && at != w->sel) {
      list_select(h, at);
      if (tell)
        notify(h, 1);
    }
    return 0;
  case WM_LBUTTONUP:
    if (capture == h)
      capture = 0;
    return 0;
  case WM_KEYDOWN:
    if (wp == ' ' && many && w->caret < w->count)
      w->items[w->caret].on = !w->items[w->caret].on;
    at = wp == 0x26   ? -1
         : wp == 0x28 ? 1
         : wp == 0x21 ? -rows
         : wp == 0x22 ? rows
         : wp == 0x24 ? -w->count
         : wp == 0x23 ? w->count
                      : 0;
    if ((!at && wp != ' ') || !w->count)
      return 0;
    list_select(h, SDL_clamp((w->sel < 0 ? (at > 0 ? -1 : 1) : w->sel) + at, 0,
                             w->count - 1));
    if (tell)
      notify(h, 1);
    return 0;
  case WM_CHAR:
    at = wp > ' ' ? list_find(w, w->sel, (char[]){wp, 0}, false) : -1;
    if (at >= 0) {
      list_select(h, at);
      if (tell)
        notify(h, 1);
    }
    return 0;
  case WM_VSCROLL:
    w->top += wp == 0              ? -1
              : wp == 1            ? 1
              : wp == 2            ? -rows
              : wp == 3            ? rows
              : wp == 4 || wp == 5 ? (int)(lp & 0xffff) - w->top
                                   : 0;
    list_bar(h);
    return 0;
  case WM_USER + 1:
  case WM_USER + 2:
    at = list_insert(h, msg == WM_USER + 2 ? at : -1, lp,
                     strings ? far(lp) : NULL,
                     msg == WM_USER + 1 && w->style & 2);
    list_bar(h);
    return at;
  case WM_USER + 3:
    good = list_delete(w, at);
    list_bar(h);
    return good ? w->count : -1;
  case WM_USER + 5:
    list_clear(w);
    list_bar(h);
    return 0;
  case WM_USER + 6:
    for (int i = 0; i < w->count; i++)
      if ((uint16_t)lp == 0xffff || i == (int)(lp & 0xffff))
        w->items[i].on = wp;
    refresh(h);
    return 0;
  case WM_USER + 7:
    list_select(h, at);
    return good ? at : -1;
  case WM_USER + 8:
    return !good ? -1 : many ? w->items[at].on : at == w->sel;
  case WM_USER + 9:
    return many ? w->caret : w->sel;
  case WM_USER + 10:
    if (!good || !far(lp))
      return -1;
    if (!w->items[at].text)
      return put32(far(lp), w->items[at].data), 4;
    strcpy(far(lp), w->items[at].text);
    return strlen(w->items[at].text);
  case WM_USER + 11:
    return !good ? -1 : w->items[at].text ? (int)strlen(w->items[at].text) : 4;
  case WM_USER + 12:
    return w->count;
  case WM_USER + 13:
    if ((at = list_find(w, at, far(lp), false)) >= 0)
      list_select(h, at);
    return at;
  case WM_USER + 14:
    list_files(h, wp, far(lp));
    list_bar(h);
    return w->count - 1;
  case WM_USER + 15:
    return w->top;
  case WM_USER + 16:
    return list_find(w, at, far(lp), false);
  case WM_USER + 17:
  case WM_USER + 18: {
    int n = 0;
    uint16_t *out = far(lp);
    for (int i = 0; i < w->count; i++)
      if (w->items[i].on) {
        if (msg == WM_USER + 18 && n < wp)
          out[n] = i;
        n++;
      }
    return n;
  }
  case WM_USER + 24:
    w->top = at;
    list_bar(h);
    return 0;
  case WM_USER + 25: {
    int row = (at - w->top) * row_height(w);
    *(Rect16 *)far(lp) = (Rect16){0, row, inside(h).right, row + row_height(w)};
    return 0;
  }
  case WM_USER + 26:
    return good ? w->items[at].data : 0xffffffff;
  case WM_USER + 27:
    if (good)
      w->items[at].data = lp;
    return good ? 0 : -1;
  case WM_USER + 28:
    for (int i = lp & 0xffff; i <= (int)(lp >> 16) && i < w->count; i++)
      w->items[i].on = wp;
    refresh(h);
    return 0;
  case WM_USER + 33:
    w->limit = lp & 0xffff;
    list_bar(h);
    return 0;
  case WM_USER + 34:
    return row_height(w);
  case WM_USER + 35:
    return list_find(w, at, far(lp), true);
  }
  return def_proc(h, msg, wp, lp);
}

static Rect16 screen_rect(uint16_t h) { return place(h); }

static void popup_close(int to) {
  while (depth > to) {
    uint16_t h = levels[--depth].win;
    levels[depth] = (Level){0};
    destroy(h);
  }
}

static int row_size(const Entry *e) { return e->flags & SEPARATOR ? 5 : ROW; }

static int item_at(const Level *l, int y) {
  Menu *m = &menus[l->menu & 0xff];
  for (int i = 0, top = 0; i < m->count; i++) {
    if (y >= top && y < top + row_size(&m->items[i]))
      return m->items[i].flags & SEPARATOR ? -1 : i;
    top += row_size(&m->items[i]);
  }
  return -1;
}

static int text_width(const char *s) {
  int n = 0;
  for (const char *p = s; *p; p++)
    if (*p != '&' || p[1] == '&')
      n += gdi_width(0, p, 1), p += *p == '&';
  return n;
}

static bool popup_open(uint16_t owner, uint16_t menu, int x, int y, int index) {
  Menu *m = &menus[menu & 0xff];
  int wide = 0, tall = 0;
  send(owner, WM_INITMENUPOPUP, menu, index);
  if (!m->used || !m->count || depth == LEVELS)
    return false;
  for (int i = 0; i < m->count; i++) {
    wide = SDL_max(wide, text_width(m->items[i].text ? m->items[i].text : ""));
    tall += row_size(&m->items[i]);
  }
  wide += 26, tall += 2;
  if (x + wide > screen_w)
    x = SDL_max(depth ? levels[depth - 1].wide - wide : screen_w - wide, 0);
  if (y + tall > screen_h)
    y = SDL_max(screen_h - tall, 0);
  levels[depth] = (Level){0, menu, -1, x};
  depth++;
  levels[depth - 1].win =
      create(popup_class, "", WS_POPUP | WS_BORDER | WS_VISIBLE,
             (Rect16){x, y, x + wide, y + tall}, owner, 0, 0, NULL);
  if (!levels[depth - 1].win)
    depth--;
  return true;
}

static void paint_popup(uint16_t h, uint16_t dc) {
  Level *l = NULL;
  Rect16 r = inside(h);
  int y = 0;
  for (int i = 0; i < depth; i++)
    if (levels[i].win == h || !levels[i].win)
      l = &levels[i];
  gdi_fill(dc, r, gdi_color(PAPER));
  if (!l)
    return;
  Menu *m = &menus[l->menu & 0xff];
  for (int i = 0; i < m->count; i++) {
    Entry *e = &m->items[i];
    int tall = row_size(e);
    if (e->flags & SEPARATOR) {
      gdi_fill(dc, (Rect16){0, y + 2, r.right, y + 3}, gdi_color(DARK));
      y += tall;
      continue;
    }
    bool hot = i == l->hot, off = e->flags & (GRAYED | DISABLED);
    if (hot)
      gdi_fill(dc, (Rect16){0, y, r.right, y + tall}, gdi_color(HIGHLIGHT));
    gdi_ink(dc, off ? DARK : hot ? PAPER : INK, PAPER, false);
    Rect16 t = {10, y + 1, r.right - 8, y + tall};
    char *tab = strchr(e->text, '\t');
    gdi_text(dc, &t, e->text, tab ? tab - e->text : -1, 0x20);
    if (tab)
      gdi_text(dc, &t, tab + 1, -1, 0x22);
    if (e->flags & CHECKED) {
      uint16_t b = gdi_color(hot ? PAPER : INK);
      for (int k = 0; k < 6; k++)
        gdi_fill(dc,
                 (Rect16){2 + k, y + (k < 2 ? 4 + k : 7 - k), 3 + k,
                          y + (k < 2 ? 6 + k : 9 - k)},
                 b);
    }
    if (e->flags & SUBMENU)
      for (int k = 0; k < 3; k++)
        gdi_fill(
            dc,
            (Rect16){r.right - 6 + k, y + 2 + k, r.right - 5 + k, y + 7 - k},
            gdi_color(hot ? PAPER : INK));
    y += tall;
  }
}

static uint32_t popup_proc(uint8_t *a) {
  uint16_t h = W(8);
  if (window(h) && W(6) == WM_PAINT) {
    paint(h, paint_popup);
    return 0;
  }
  return W(6) == WM_ERASEBKGND ? 1 : def_proc(h, W(6), W(4), D(0));
}

static uint16_t bar_menu(const Window *w, int index, int *x, int *wide) {
  Menu *m = w->menu ? &menus[w->menu & 0xff] : NULL;
  int at = 2;
  if (w->sysbar) {
    *x = at, *wide = 14;
    if (index-- == 0)
      return w->sysmenu;
    at += 14;
  }
  for (int i = 0; m && i < m->count; i++) {
    *x = at, *wide = text_width(m->items[i].text ? m->items[i].text : "") + 10;
    if (index-- == 0)
      return m->items[i].flags & SUBMENU ? m->items[i].id : 1;
    at += *wide;
  }
  return 0;
}

void draw_bar(uint16_t h, uint16_t dc, Rect16 r) {
  Window *w = &wins[h];
  Menu *m = w->menu ? &menus[w->menu & 0xff] : NULL;
  int x, wide;
  for (int i = 0; bar_menu(w, i, &x, &wide); i++) {
    bool hot = barowner == h && barhot == i, sys = w->sysbar && !i;
    Entry *e = sys || !m ? NULL : &m->items[i - w->sysbar];
    Rect16 t = {r.left + x, r.top, r.left + x + wide, r.bottom};
    if (hot)
      gdi_fill(dc, t, gdi_color(HIGHLIGHT));
    gdi_ink(dc,
            e && e->flags & (GRAYED | DISABLED) ? DARK
            : hot                               ? PAPER
                                                : INK,
            PAPER, false);
    t.top++;
    gdi_text(dc, &t, sys ? "=" : e->text ? e->text : "", -1, 0x21);
  }
}

static int bar_at(const Window *w, int at) {
  int x, wide;
  for (int i = 0; bar_menu(w, i, &x, &wide); i++)
    if (at >= x && at < x + wide)
      return i;
  return -1;
}

static int mnemonic(const char *s) {
  for (; s && *s; s++)
    if (*s == '&' && *++s != '&')
      return SDL_toupper(*s);
  return 0;
}

static int track(uint16_t owner, uint16_t menu, int x, int y, int bar,
                 bool *system) {
  Window *w = &wins[owner];
  int chosen = 0, wide;
  uint16_t before = capture;
  bool done = false, fresh = true;
  controls_init();
  send(owner, WM_INITMENU, bar >= 0 ? w->menu : menu, 0);
  if (bar < 0 && !popup_open(owner, menu, x, y, 0))
    return 0;
  for (int next = bar; !done && window(owner);) {
    if (next >= 0) {
      popup_close(0);
      uint16_t sub = bar_menu(w, next, &x, &wide);
      int index = next - w->sysbar;
      barowner = owner, barhot = bar = next, next = -1;
      w->frame = true;
      *system = w->sysbar && !bar;
      if (sub == 1) {
        chosen = menus[w->menu & 0xff].items[index].flags & (GRAYED | DISABLED)
                     ? 0
                     : menus[w->menu & 0xff].items[index].id;
        break;
      }
      Rect16 c = place(owner);
      if (!popup_open(owner, sub, c.left + x, c.top, *system ? 1 << 16 : index))
        break;
    }
    if (!depth)
      break;
    Msg m;
    capture = levels[0].win;
    if (!step(&m))
      break;
    Level *l = &levels[depth - 1];
    Menu *n = &menus[l->menu & 0xff];
    int open = -1, pick = -1;
    if (m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN) {
      int dir = m.wp == 0x26 ? -1 : m.wp == 0x28 ? 1 : 0;
      for (int i = 0, k = l->hot < 0 && dir < 0 ? 0 : l->hot;
           dir && i < n->count; i++) {
        k = (k + dir + n->count) % n->count;
        if (!(n->items[k].flags & SEPARATOR)) {
          l->hot = k;
          break;
        }
      }
      refresh(l->win);
      if (m.wp == 0x1b || m.wp == 0x12) {
        if (depth > 1 && m.wp == 0x1b)
          popup_close(depth - 1);
        else
          done = true;
      } else if (m.wp == 0x0d || (m.wp == 0x27 && l->hot >= 0 &&
                                  n->items[l->hot].flags & SUBMENU)) {
        pick = l->hot;
      } else if (m.wp == 0x25 && depth > 1) {
        popup_close(depth - 1);
      } else if ((m.wp == 0x25 || m.wp == 0x27) && bar >= 0) {
        int count = 0, u, v;
        while (bar_menu(w, count, &u, &v))
          count++;
        next = (bar + (m.wp == 0x25 ? count - 1 : 1)) % count;
      } else if (!dir) {
        for (int i = 0; i < n->count; i++)
          if (mnemonic(n->items[i].text) == m.wp)
            l->hot = pick = i;
      }
      if (pick >= 0)
        goto picked;
      continue;
    }
    if (m.msg == WM_CHAR || m.msg == WM_KEYUP || m.msg == WM_SYSKEYUP)
      continue;
    if (m.hwnd != levels[0].win || m.msg < WM_MOUSEMOVE ||
        m.msg > WM_MBUTTONDOWN) {
      dispatch(&m);
      continue;
    }
    Rect16 o = screen_rect(levels[0].win);
    int mx = (int16_t)m.lp + o.left, my = (int16_t)(m.lp >> 16) + o.top,
        at = -1;
    for (int i = depth - 1; i >= 0 && at < 0; i--)
      if (in_rect(screen_rect(levels[i].win), mx, my))
        at = i;
    if (at < 0) {
      Rect16 c = place(owner);
      int over = bar >= 0 && my >= c.top - BAR && my < c.top
                     ? bar_at(w, mx - c.left)
                     : -1;
      if (m.msg == WM_MOUSEMOVE && over >= 0 && over != bar)
        next = over;
      else if (m.msg == WM_LBUTTONDOWN || m.msg == WM_LBUTTONDBLCLK ||
               m.msg == WM_RBUTTONDOWN)
        done = true;
      else if (m.msg == WM_LBUTTONUP && !fresh && over < 0)
        done = true;
      if (m.msg == WM_LBUTTONUP)
        fresh = false;
      continue;
    }
    l = &levels[at];
    n = &menus[l->menu & 0xff];
    int hot = item_at(l, my - screen_rect(l->win).top);
    if (m.msg == WM_MOUSEMOVE)
      fresh = false;
    if (hot != l->hot) {
      popup_close(at + 1);
      l->hot = hot;
      refresh(l->win);
      if (hot >= 0 && n->items[hot].flags & SUBMENU)
        open = hot;
    }
    if (m.msg == WM_LBUTTONUP && hot >= 0 && open < 0)
      pick = hot;
  picked:
    if (pick >= 0 &&
        !(n->items[pick].flags & (GRAYED | DISABLED | SEPARATOR))) {
      if (n->items[pick].flags & SUBMENU) {
        if (l == &levels[depth - 1])
          open = pick;
      } else {
        chosen = n->items[pick].id;
        done = true;
      }
    }
    if (open >= 0 && !(n->items[open].flags & (GRAYED | DISABLED))) {
      Rect16 c = screen_rect(l->win);
      int top = c.top;
      for (int i = 0; i < open; i++)
        top += row_size(&n->items[i]);
      popup_open(owner, n->items[open].id, c.right - 2, top, open);
    }
  }
  popup_close(0);
  capture = window(before) ? before : 0;
  barhot = -1;
  if (window(owner))
    wins[owner].frame = true;
  return chosen;
}

static void bar_open(uint16_t h, int index) {
  bool system = false;
  int id = track(h, 0, 0, 0, index, &system);
  if (id)
    post(h, system ? WM_SYSCOMMAND : WM_COMMAND, id, 0, 0);
}

void bar_click(uint16_t h, int x) {
  int i = bar_at(&wins[h], x);
  if (i >= 0)
    bar_open(h, i);
}

int bar_find(uint16_t h, int vk) {
  Window *w = &wins[h];
  Menu *m = w->menu ? &menus[w->menu & 0xff] : NULL;
  if (vk == ' ' && w->sysbar)
    return 0;
  if (vk == 0x79)
    return w->sysbar || (m && m->count) ? 0 : -1;
  for (int i = 0; m && i < m->count; i++)
    if (mnemonic(m->items[i].text) == vk)
      return i + w->sysbar;
  return -1;
}

void bar_key(uint16_t h, int vk) {
  int i = bar_find(h, vk);
  if (i >= 0)
    bar_open(h, i);
}

static void paint_combo(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  Rect16 r = inside(h), t = {1, 1, r.right - 12, r.bottom - 1};
  uint16_t back = control_brush(h, dc, T_LIST);
  outline(dc, r, INK);
  arrow(dc, (Rect16){r.right - 12, 1, r.right - 1, r.bottom - 1}, 1);
  if ((w->style & 3) != 3)
    return;
  gdi_fill(dc, t, focus == h ? gdi_color(HIGHLIGHT) : back);
  if (w->sel < 0 || w->sel >= w->count)
    return;
  if (w->style & 0x30) {
    draw_item(h, dc, 3, w->sel, 1, focus == h ? 17 : 0, t,
              w->items[w->sel].data);
    return;
  }
  gdi_ink(dc, focus == h ? PAPER : w->disabled ? DARK : INK, PAPER, false);
  t.left += 2;
  gdi_text(dc, &t, w->items[w->sel].text, -1, 0x824);
}

static void combo_pick(uint16_t h, int at, bool tell) {
  Window *w = &wins[h];
  uint16_t edit = child_with_id(h, 1001);
  w->sel = SDL_clamp(at, -1, w->count - 1);
  if (edit) {
    uint32_t s = push_text(
        w->sel >= 0 && w->items[w->sel].text ? w->items[w->sel].text : "", 256);
    send(edit, WM_SETTEXT, 0, s);
    pop_text(256);
    wins[edit].sel = 0, wins[edit].caret = strlen(wins[edit].text);
  }
  refresh(h);
  if (tell) {
    notify(h, 9);
    notify(h, 1);
  }
}

static void combo_drop(uint16_t h) {
  Window *w = &wins[h];
  Rect16 c = place(h);
  bool system;
  int slot,
      rows = SDL_min(w->count,
                     SDL_max((screen_h - c.bottom) / ROW, c.top / ROW) - 1),
      first = SDL_clamp(w->sel - rows / 2, 0, SDL_max(w->count - rows, 0));
  notify(h, 7);
  for (slot = 1; slot < MAXMENU && menus[slot].used; slot++)
    ;
  if (slot < MAXMENU && rows > 0) {
    Menu *m = &menus[slot];
    m->used = true;
    m->items = calloc(rows + 2, sizeof(Entry));
    if (first)
      m->items[m->count++] = (Entry){(char *)"...", 0, 0xfffe};
    for (int i = m->count; i < rows && first + i < w->count; i++)
      m->items[m->count++] = (Entry){
          w->items[first + i].text ? w->items[first + i].text : (char *)"-",
          first + i == w->sel ? CHECKED : 0, first + i + 1};
    if (first + rows < w->count)
      m->items[m->count - 1] = (Entry){(char *)"...", 0, 0xffff};
    int id = track(h, 0x4000 + slot, c.left, c.bottom, -1, &system);
    free(m->items);
    *m = (Menu){0};
    if (!window(h))
      return;
    if (id >= 0xfffe) {
      w->sel = SDL_clamp(w->sel + (id == 0xffff ? rows - 2 : 2 - rows), 0,
                         w->count - 1);
      combo_drop(h);
      return;
    }
    if (id)
      combo_pick(h, id - 1, true);
  }
  notify(h, 8);
}

static uint32_t combo_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  if (!w)
    return 0;
  int at = (int16_t)wp;
  uint16_t edit = child_with_id(h, 1001);
  bool strings = has_strings(w, true), good = at >= 0 && at < w->count;
  if (edit &&
      (msg == WM_SETTEXT || msg == WM_GETTEXT || msg == WM_GETTEXTLENGTH))
    return send(edit, msg, wp, lp);
  if (!edit && (msg == WM_GETTEXT || msg == WM_GETTEXTLENGTH))
    return w->sel < 0 || !w->items[w->sel].text ? 0
           : msg == WM_GETTEXTLENGTH
               ? strlen(w->items[w->sel].text)
               : SDL_min(SDL_strlcpy(far(lp), w->items[w->sel].text, wp),
                         wp - 1u);
  if (common(h, msg, wp, lp, &r))
    return r;
  switch (msg) {
  case WM_CREATE:
    w->r.bottom = w->r.top + 13;
    if ((w->style & 3) != 3) {
      Rect16 in = inside(h);
      create(find_class("EDIT"), "", WS_CHILD | WS_VISIBLE | 0x80,
             (Rect16){1, 1, in.right - 12, in.bottom - 1}, h, 1001, 0, NULL);
    }
    return 0;
  case WM_PAINT:
    paint(h, paint_combo);
    return 0;
  case WM_COMMAND:
    if (wp == 1001 && lp >> 16 == 0x300)
      notify(h, 5);
    if (wp == 1001 && lp >> 16 == 0x400)
      notify(h, 6);
    return 0;
  case WM_GETDLGCODE:
    return 0x81;
  case WM_SETFOCUS:
    if (edit)
      set_focus(edit);
    refresh(h);
    notify(h, 3);
    return 0;
  case WM_KILLFOCUS:
    refresh(h);
    notify(h, 4);
    return 0;
  case WM_LBUTTONDOWN:
  case WM_LBUTTONDBLCLK:
    set_focus(h);
    combo_drop(h);
    return 0;
  case WM_KEYDOWN:
  case WM_SYSKEYDOWN:
    if (msg == WM_SYSKEYDOWN && wp == 0x28)
      combo_drop(h);
    else if ((wp == 0x26 || wp == 0x28) && w->count)
      combo_pick(h, SDL_max(w->sel + (wp == 0x26 ? -1 : 1), 0), true);
    return 0;
  case WM_CHAR:
    if (wp > ' ' && (at = list_find(w, w->sel, (char[]){wp, 0}, false)) >= 0)
      combo_pick(h, at, true);
    return 0;
  case WM_USER + 1:
    if (edit)
      wins[edit].limit = wp ? wp : 32000;
    return 1;
  case WM_USER + 3:
    return list_insert(h, -1, lp, strings ? far(lp) : NULL, w->style & 0x100);
  case WM_USER + 4:
    good = list_delete(w, at);
    refresh(h);
    return good ? w->count : -1;
  case WM_USER + 5:
    list_files(h, wp, far(lp));
    return w->count - 1;
  case WM_USER + 6:
    return w->count;
  case WM_USER + 7:
    return w->sel;
  case WM_USER + 8:
    if (!good)
      return -1;
    if (!w->items[at].text)
      return put32(far(lp), w->items[at].data), 4;
    strcpy(far(lp), w->items[at].text);
    return strlen(w->items[at].text);
  case WM_USER + 9:
    return !good ? -1 : w->items[at].text ? (int)strlen(w->items[at].text) : 4;
  case WM_USER + 10:
    return list_insert(h, at, lp, strings ? far(lp) : NULL, false);
  case WM_USER + 11:
    list_clear(w);
    combo_pick(h, -1, false);
    return 0;
  case WM_USER + 12:
    return list_find(w, at, far(lp), false);
  case WM_USER + 13:
    if ((at = list_find(w, at, far(lp), false)) >= 0)
      combo_pick(h, at, false);
    return at;
  case WM_USER + 14:
    combo_pick(h, at, false);
    return w->sel;
  case WM_USER + 16:
    return good ? w->items[at].data : 0xffffffff;
  case WM_USER + 17:
    if (good)
      w->items[at].data = lp;
    return good ? 0 : -1;
  case WM_USER + 24:
    return list_find(w, at, far(lp), true);
  }
  return def_proc(h, msg, wp, lp);
}

static void thumb(Rect16 r, bool vertical, int pos, int min, int max, int *from,
                  int *to) {
  int start = vertical ? r.top : r.left, end = vertical ? r.bottom : r.right,
      arrows = SDL_min(BAR, (end - start) / 2);
  int room = end - start - 2 * arrows, size = SDL_min(BAR, room);
  *from = start + arrows +
          (max > min ? (int)((int64_t)(room - size) *
                             (SDL_clamp(pos, min, max) - min) / (max - min))
                     : 0);
  *to = *from + (max > min ? size : 0);
}

void draw_scroll(uint16_t dc, Rect16 r, bool vertical, int pos, int min,
                 int max) {
  int from, to,
      n = SDL_min(BAR, (vertical ? r.bottom - r.top : r.right - r.left) / 2);
  thumb(r, vertical, pos, min, max, &from, &to);
  gdi_fill(dc, r, gdi_color(PAPER));
  outline(dc, r, GRAY);
  arrow(dc,
        vertical ? (Rect16){r.left, r.top, r.right, r.top + n}
                 : (Rect16){r.left, r.top, r.left + n, r.bottom},
        vertical ? 0 : 2);
  arrow(dc,
        vertical ? (Rect16){r.left, r.bottom - n, r.right, r.bottom}
                 : (Rect16){r.right - n, r.top, r.right, r.bottom},
        vertical ? 1 : 3);
  if (from < to)
    box(dc,
        vertical ? (Rect16){r.left, from, r.right, to}
                 : (Rect16){from, r.top, to, r.bottom},
        false);
}

void track_scroll(uint16_t h, Rect16 r, bool vertical, int x, int y,
                  bool control) {
  Window *w = &wins[h];
  int k = control || vertical ? 1 : 0, from, to, code = -1, drag = 0,
      last = w->pos[k];
  uint16_t target = control ? w->parent : h,
           msg = vertical ? WM_VSCROLL : WM_HSCROLL, before = capture;
  uint32_t who = control ? h << 16 : 0;
  int at = vertical ? y : x, start = vertical ? r.top : r.left,
      end = vertical ? r.bottom : r.right, n = SDL_min(BAR, (end - start) / 2);
  thumb(r, vertical, w->pos[k], w->min[k], w->max[k], &from, &to);
  if (w->max[k] <= w->min[k] || w->disabled)
    return;
  if (at < start + n)
    code = 0;
  else if (at >= end - n)
    code = 1;
  else if (at < from)
    code = 2;
  else if (at >= to)
    code = 3;
  else
    drag = at - from;
  capture = h;
  if (code >= 0)
    send(target, msg, code, who);
  for (int wait = 300; window(h) && !quitting; wait = 50) {
    Msg m;
    if (!(SDL_GetMouseState(NULL, NULL) & SDL_BUTTON_LMASK))
      break;
    if (!poll_step(&m, wait)) {
      if (code >= 0)
        send(target, msg, code, who);
      continue;
    }
    if (m.hwnd == h && m.msg == WM_LBUTTONUP)
      break;
    if (m.hwnd == h && m.msg == WM_MOUSEMOVE) {
      Rect16 c = place(h);
      at = vertical ? (int16_t)(m.lp >> 16) + c.top : (int16_t)m.lp + c.left;
      int room = end - start - 2 * n - (to - from);
      if (code < 0 && room > 0) {
        int64_t p = (int64_t)(at - drag - start - n) * (w->max[k] - w->min[k]) +
                    room / 2;
        last = SDL_clamp(w->min[k] + (int)(p / room), w->min[k], w->max[k]);
        send(target, msg, 5, (uint16_t)last | who);
      }
      continue;
    }
    dispatch(&m);
  }
  capture = window(before) ? before : 0;
  if (code < 0)
    send(target, msg, 4, (uint16_t)last | who);
  send(target, msg, 8, who);
}

static void paint_scroll(uint16_t h, uint16_t dc) {
  Window *w = &wins[h];
  draw_scroll(dc, inside(h), w->style & 1, w->pos[1], w->min[1], w->max[1]);
}

static uint32_t scroll_proc(uint8_t *a) {
  uint16_t h = W(8), msg = W(6), wp = W(4);
  uint32_t lp = D(0), r = 0;
  Window *w = window(h);
  if (!w)
    return 0;
  if (common(h, msg, wp, lp, &r))
    return r;
  bool vertical = w->style & 1;
  switch (msg) {
  case WM_PAINT:
    paint(h, paint_scroll);
    return 0;
  case WM_GETDLGCODE:
    return 1;
  case WM_LBUTTONDOWN:
  case WM_LBUTTONDBLCLK: {
    Rect16 c = place(h);
    if (w->style & WS_TABSTOP)
      set_focus(h);
    track_scroll(h, c, vertical, c.left + (int16_t)lp,
                 c.top + (int16_t)(lp >> 16), true);
    return 0;
  }
  case WM_KEYDOWN: {
    int code = wp == 0x25 || wp == 0x26   ? 0
               : wp == 0x27 || wp == 0x28 ? 1
               : wp == 0x21               ? 2
               : wp == 0x22               ? 3
                                          : -1;
    if (code >= 0)
      send(w->parent, vertical ? WM_VSCROLL : WM_HSCROLL, code, h << 16);
    return 0;
  }
  }
  return def_proc(h, msg, wp, lp);
}

static uint32_t dialog_default(uint16_t h, uint16_t msg, uint16_t wp,
                               uint32_t lp) {
  Window *w = window(h);
  if (!w)
    return 0;
  if (w->hook && w->hook(h, msg, wp, lp))
    return 1;
  if (w->dlgproc) {
    uint16_t arg[] = {h, msg, wp, lp >> 16, lp};
    uint32_t r = call16(w->dlgproc, 5, arg) & 0xffff;
    if (!window(h))
      return 0;
    if (r)
      return msg == WM_CTLCOLOR || msg == WM_INITDIALOG || msg == 0x2e ||
                     msg == 0x2f || msg == 0x39
                 ? r
                 : get32(w->extra);
  }
  switch (msg) {
  case WM_ERASEBKGND: {
    uint32_t b = send(h, WM_CTLCOLOR, wp, h | T_DIALOG << 16) & 0xffff;
    gdi_fill(wp, inside(h), b ? b : gdi_color(GRAY));
    return 1;
  }
  case WM_ACTIVATE:
    if (!wp)
      w->lastfocus = focus;
    else if (window(w->lastfocus))
      set_focus(w->lastfocus);
    return 0;
  case WM_CLOSE:
    post(h, WM_COMMAND, 2, 0, 0);
    return 0;
  case WM_USER:
    return w->result ? w->result | 0x534b0000 : 0;
  case WM_USER + 1:
    w->result = wp;
    return 1;
  }
  return def_proc(h, msg, wp, lp);
}

static uint32_t dialog_proc(uint8_t *a) {
  return dialog_default(W(8), W(6), W(4), D(0));
}

static bool inside_of(uint16_t h, uint16_t dialog) {
  for (; window(h); h = wins[h].style & WS_CHILD ? wins[h].parent : 0)
    if (h == dialog)
      return true;
  return false;
}

static void move_focus(uint16_t h) {
  if (!h || h == focus)
    return;
  set_focus(h);
  if (send(h, WM_GETDLGCODE, 0, 0) & 8) {
    send(h, WM_USER + 1, 0, 0x7fff0000);
  }
}

static uint16_t direct_child(uint16_t h, uint16_t dialog) {
  while (window(h) && wins[h].parent != dialog && wins[h].style & WS_CHILD)
    h = wins[h].parent;
  return window(h) && wins[h].parent == dialog ? h : 0;
}

static bool by_mnemonic(uint16_t dialog, int ch) {
  uint16_t from = direct_child(focus, dialog);
  for (int i = 1; i <= MAXWIN; i++) {
    int k = (from + i) % MAXWIN;
    Window *w = &wins[k];
    if (!w->used || !(w->style & WS_CHILD) || w->parent != dialog ||
        !w->visible || w->disabled || mnemonic(w->text) != SDL_toupper(ch))
      continue;
    int code = send(k, WM_GETDLGCODE, 0, 0);
    if (code & 0x100) {
      uint16_t n = k;
      while (++n < MAXWIN && !(wins[n].used && wins[n].parent == dialog &&
                               wins[n].style & WS_TABSTOP && !wins[n].disabled))
        ;
      if (n < MAXWIN)
        move_focus(n);
      return true;
    }
    if (code & 0x89)
      continue;
    set_focus(k);
    if (code & 0x2000)
      click(k);
    return true;
  }
  return false;
}

bool dialog_message(uint16_t h, const Msg *m) {
  if (!window(h) || !inside_of(m->hwnd, h) || m->msg == WM_PAINT)
    return false;
  uint16_t at = direct_child(focus, h);
  int code = at ? send(at, WM_GETDLGCODE, 0, 0) & 0xffff : 0;
  bool shift = SDL_GetModState() & SDL_KMOD_SHIFT;
  if (m->msg == WM_KEYDOWN) {
    if (code & 4)
      return false;
    switch (m->wp) {
    case 9:
      if (code & 2)
        return false;
      move_focus(next_control(h, at, shift, false));
      return true;
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x28:
      if (code & 1)
        return false;
      if (at) {
        uint16_t to = next_control(h, at, m->wp < 0x27, true);
        move_focus(to);
        if (is_radio(&wins[to]) && send(to, WM_GETDLGCODE, 0, 0) & 0x40)
          click(to);
      }
      return true;
    case 0x1b: {
      uint16_t cancel = child_with_id(h, 2);
      if (!cancel || !wins[cancel].disabled)
        post(h, WM_COMMAND, 2, cancel, 0);
      return true;
    }
    case 0x0d: {
      uint16_t button = code & 0x30 ? at : 0,
               id = wins[h].result ? wins[h].result : 1;
      if (!button)
        button = child_with_id(h, id);
      if (button && wins[button].disabled)
        return true;
      post(h, WM_COMMAND, button ? wins[button].id : id, button, 0);
      return true;
    }
    }
  }
  if (m->msg == WM_CHAR && m->wp > ' ' && !(code & 0x84) &&
      by_mnemonic(h, m->wp))
    return true;
  if (m->msg == WM_SYSKEYDOWN && by_mnemonic(h, m->wp))
    return true;
  dispatch(m);
  return true;
}

static uint16_t new_menu(void) {
  for (int i = 1; i < MAXMENU; i++)
    if (!menus[i].used) {
      menus[i] = (Menu){.used = true};
      return 0x4000 + i;
    }
  return 0;
}

static Menu *menu_of(uint16_t h) {
  return h >> 8 == 0x40 && (h & 0xff) < MAXMENU && menus[h & 0xff].used
             ? &menus[h & 0xff]
             : NULL;
}

static void free_menu(uint16_t h) {
  Menu *m = menu_of(h);
  if (!m)
    return;
  m->used = false;
  for (int i = 0; i < m->count; i++) {
    if (m->items[i].flags & SUBMENU)
      free_menu(m->items[i].id);
    free(m->items[i].text);
  }
  free(m->items);
  *m = (Menu){0};
}

static bool menu_insert(uint16_t h, int at, int flags, uint16_t id,
                        const char *text) {
  Menu *m = menu_of(h);
  Entry *n = m ? realloc(m->items, (m->count + 1) * sizeof(*n)) : NULL;
  if (!n)
    return false;
  m->items = n;
  if (at < 0 || at > m->count)
    at = m->count;
  if (!(flags & SUBMENU) && !id && (!text || !*text))
    flags |= SEPARATOR;
  memmove(n + at + 1, n + at, (m->count++ - at) * sizeof(*n));
  n[at] = (Entry){
      strdup(text ? text : ""),
      flags & (GRAYED | DISABLED | CHECKED | SUBMENU | BREAKS | SEPARATOR), id};
  return true;
}

static const uint8_t *parse_menu(uint16_t h, const uint8_t *p,
                                 const uint8_t *end) {
  for (int flags = 0; p + 3 <= end && !(flags & 0x80);) {
    uint16_t id = 0;
    flags = get16(p), p += 2;
    if (!(flags & SUBMENU))
      id = get16(p), p += 2;
    const char *text = (const char *)p;
    p += strnlen(text, end - p) + 1;
    if (flags & SUBMENU) {
      id = new_menu();
      p = parse_menu(id, p, end);
    }
    menu_insert(h, -1, flags & ~0x80, id, text);
  }
  return p;
}

static uint16_t menu_from(const uint8_t *p, uint32_t size) {
  if (!p || size < 7 || get16(p))
    return 0;
  uint16_t h = new_menu();
  if (h)
    parse_menu(h, p + 4 + get16(p + 2), p + size);
  return h;
}

uint16_t load_menu(uint16_t instance, uint32_t name) {
  uint32_t size;
  uint8_t *p = find_resource(instance, 4, name, &size);
  return p ? menu_from(p, size) : 0;
}

static Entry *menu_item(uint16_t h, uint16_t id, int flags, Menu **in,
                        int *at) {
  Menu *m = menu_of(h);
  if (!m)
    return NULL;
  if (flags & BYPOSITION) {
    *in = m, *at = id;
    return id < m->count ? &m->items[id] : NULL;
  }
  for (int i = 0; i < m->count; i++) {
    if (m->items[i].flags & SUBMENU) {
      Entry *e = menu_item(m->items[i].id, id, flags, in, at);
      if (e)
        return e;
    } else if (m->items[i].id == id && !(m->items[i].flags & SEPARATOR)) {
      *in = m, *at = i;
      return &m->items[i];
    }
  }
  return NULL;
}

static bool menu_remove(uint16_t h, uint16_t id, int flags, bool deep) {
  Menu *m;
  int at;
  Entry *e = menu_item(h, id, flags, &m, &at);
  if (!e)
    return false;
  if (deep && e->flags & SUBMENU)
    free_menu(e->id);
  free(e->text);
  memmove(e, e + 1, (--m->count - at) * sizeof(*e));
  return true;
}

static void menu_changed(uint16_t h) {
  for (int i = 1; i < MAXWIN; i++) {
    Window *w = &wins[i];
    if (!w->used || (w->menu != h && w->sysmenu != h) || w->style & WS_CHILD)
      continue;
    bool was = w->sysbar;
    if (w->sysmenu == h)
      w->sysbar = i == mainwin && menu_of(h)->count > 7;
    w->frame = true;
    if (was != w->sysbar && !w->menu)
      relayout(i);
  }
}

static bool menu_add(uint16_t h, uint16_t before, int flags, uint16_t id,
                     uint32_t text) {
  Menu *m;
  int at = -1;
  uint16_t to = h;
  const char *s = flags & 0x104 ? (flags & 4 ? "*" : "?")
                  : text >> 16  ? far(text)
                                : "";
  if (before != 0xffff && menu_item(h, before, flags, &m, &at))
    to = 0x4000 + (m - menus);
  bool ok = menu_insert(to, at, flags, id, flags & SEPARATOR ? "" : s);
  menu_changed(h);
  return ok;
}

static uint32_t LoadMenu(uint8_t *a) { return load_menu(W(4), D(0)); }
static uint32_t LoadMenuIndirect(uint8_t *a) {
  return menu_from(P(0), segment_size(W(2)) - W(0));
}
static uint32_t CreateMenu(uint8_t *a) {
  (void)a;
  return new_menu();
}
static uint32_t CreatePopupMenu(uint8_t *a) {
  (void)a;
  return new_menu();
}
static uint32_t DestroyMenu(uint8_t *a) {
  free_menu(W(0));
  return 1;
}
static uint32_t IsMenu(uint8_t *a) { return !!menu_of(W(0)); }
static uint32_t GetMenu(uint8_t *a) {
  return window(W(0)) ? wins[W(0)].menu : 0;
}
static uint32_t InsertMenu(uint8_t *a) {
  return menu_add(W(10), W(8), W(6), W(4), D(0));
}
static uint32_t AppendMenu(uint8_t *a) {
  return menu_add(W(8), 0xffff, W(6), W(4), D(0));
}

static uint32_t SetMenu(uint8_t *a) {
  Window *w = window(W(2));
  if (!w)
    return 0;
  w->menu = W(0);
  relayout(W(2));
  return 1;
}

static uint32_t RemoveMenu(uint8_t *a) {
  bool ok = menu_remove(W(4), W(2), W(0), false);
  if (ok)
    menu_changed(W(4));
  return ok;
}

static uint32_t DeleteMenu(uint8_t *a) {
  bool ok = menu_remove(W(4), W(2), W(0), true);
  if (ok)
    menu_changed(W(4));
  return ok;
}

static uint32_t ModifyMenu(uint8_t *a) {
  Menu *m;
  int at;
  if (!menu_item(W(10), W(8), W(6), &m, &at))
    return 0;
  uint16_t in = 0x4000 + (m - menus);
  menu_remove(in, at, BYPOSITION, true);
  const char *s = W(6) & 0x104 ? "*" : W(2) ? P(0) : "";
  menu_insert(in, at, W(6), W(4), W(6) & SEPARATOR ? "" : s);
  menu_changed(W(10));
  return 1;
}

static uint32_t ChangeMenu(uint8_t *a) {
  uint16_t h = W(10), item = W(8), id = W(2), flags = W(0);
  uint8_t b[12];
  if (flags & 0x1000) {
    bool ok = menu_remove(h, item, flags & ~0x1000, false);
    menu_changed(h);
    return ok;
  }
  if (flags & 0x200)
    return menu_remove(h, item, flags & ~0x200, true);
  if (flags & 0x80) {
    put16(b + 10, h), put16(b + 8, item), put16(b + 6, flags & ~0x80),
        put16(b + 4, id), put32(b, D(4));
    return ModifyMenu(b);
  }
  return menu_add(h, flags & 0x100 ? 0xffff : item, flags & ~0x100, id, D(4));
}

static uint32_t change_item(uint16_t h, uint16_t id, int flags, int mask) {
  Menu *m;
  int at;
  Entry *e = menu_item(h, id, flags, &m, &at);
  if (!e)
    return 0xffff;
  uint16_t old = e->flags & mask;
  e->flags = (e->flags & ~mask) | (flags & mask);
  if (old != (flags & mask))
    menu_changed(h);
  return old;
}

static uint32_t CheckMenuItem(uint8_t *a) {
  return change_item(W(4), W(2), W(0), CHECKED);
}
static uint32_t EnableMenuItem(uint8_t *a) {
  return change_item(W(4), W(2), W(0), GRAYED | DISABLED);
}
static uint32_t HiliteMenuItem(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t GetMenuItemCount(uint8_t *a) {
  Menu *m = menu_of(W(0));
  return m ? m->count : 0xffff;
}

static uint32_t GetSubMenu(uint8_t *a) {
  Menu *m = menu_of(W(2));
  return m && W(0) < m->count && m->items[W(0)].flags & SUBMENU
             ? m->items[W(0)].id
             : 0;
}

static uint32_t GetMenuItemID(uint8_t *a) {
  Menu *m = menu_of(W(2));
  return !m || W(0) >= m->count || m->items[W(0)].flags & SUBMENU
             ? 0xffff
             : m->items[W(0)].id;
}

static uint32_t GetMenuState(uint8_t *a) {
  Menu *m;
  int at;
  Entry *e = menu_item(W(4), W(2), W(0), &m, &at);
  return !e ? 0xffffffff
         : e->flags & SUBMENU
             ? (menu_of(e->id) ? menu_of(e->id)->count : 0) << 8 |
                   (e->flags & 0xffu)
             : e->flags;
}

static uint32_t GetMenuString(uint8_t *a) {
  Menu *m;
  int at;
  Entry *e = menu_item(W(10), W(8), W(0), &m, &at);
  return e && I(2) > 0
             ? SDL_min((int)SDL_strlcpy(P(4), e->text, I(2)), I(2) - 1)
             : 0;
}

static uint32_t GetSystemMenu(uint8_t *a) {
  static const struct {
    const char *text;
    uint16_t id, flags;
  } items[] = {
      {"&Restore", 0xf120, GRAYED},  {"&Move", 0xf010, GRAYED},
      {"&Size", 0xf000, GRAYED},     {"Mi&nimize", 0xf020, GRAYED},
      {"Ma&ximize", 0xf030, GRAYED}, {"", 0, SEPARATOR},
      {"&Close", 0xf060, 0},
  };
  Window *w = window(W(2));
  if (!w)
    return 0;
  if (W(0) && w->sysmenu) {
    free_menu(w->sysmenu);
    w->sysmenu = 0, w->sysbar = false;
    relayout(W(2));
    return 0;
  }
  if (!w->sysmenu && (w->sysmenu = new_menu()))
    for (int i = 0; i < 7; i++)
      menu_insert(w->sysmenu, -1, items[i].flags, items[i].id, items[i].text);
  return w->sysmenu;
}

static uint32_t DrawMenuBar(uint8_t *a) {
  if (window(W(0)))
    wins[W(0)].frame = true;
  return 1;
}

static uint32_t TrackPopupMenu(uint8_t *a) {
  bool system;
  int id = track(W(4), W(14), I(10), I(8), -1, &system);
  if (id)
    post(W(4), WM_COMMAND, id, 0, 0);
  return 1;
}

static uint32_t LoadAccelerators(uint8_t *a) {
  uint32_t size;
  uint8_t *p = find_resource(W(4), 9, D(0), &size);
  uint16_t sel = p ? new_segment(size + 1, false) : 0;
  if (sel)
    memcpy(linear(sel), p, size);
  return sel;
}

static uint32_t TranslateAccelerator(uint8_t *a) {
  uint8_t *m = P(0);
  int msg = get16(m + 2), vk = get16(m + 4),
      size = W(4) ? segment_size(W(4)) : 0;
  bool key = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
  SDL_Keymod mod = SDL_GetModState();
  if (!key && msg != WM_CHAR)
    return 0;
  for (int i = 0; i + 5 <= size; i += 5) {
    uint8_t *e = linear(W(4)) + i;
    int f = e[0];
    bool hit = f & 1 ? key && get16(e + 1) == vk &&
                           !(f & 4) == !(mod & SDL_KMOD_SHIFT) &&
                           !(f & 8) == !(mod & SDL_KMOD_CTRL) &&
                           !(f & 16) == !(mod & SDL_KMOD_LALT)
                     : msg == WM_CHAR && get16(e + 1) == vk;
    if (hit) {
      Menu *in;
      int at;
      Entry *it = window(W(6))
                      ? menu_item(wins[W(6)].menu, get16(e + 3), 0, &in, &at)
                      : NULL;
      if (!it || !(it->flags & (GRAYED | DISABLED)))
        send(W(6), WM_COMMAND, get16(e + 3), 1 << 16);
      return 1;
    }
    if (f & 0x80)
      break;
  }
  return 0;
}

static const char *template_text(const uint8_t **p, char *number) {
  const char *s = (const char *)*p;
  if (**p == 0xff) {
    SDL_snprintf(number, 8, "\1%d", get16(*p + 1));
    *p += 3;
    return number;
  }
  *p += strlen(s) + 1;
  return s;
}

static uint16_t new_dialog(const uint8_t *p, uint16_t owner, uint32_t proc,
                           uint32_t param, uint16_t instance) {
  static const char *const kinds[] = {"BUTTON",  "EDIT",      "STATIC",
                                      "LISTBOX", "SCROLLBAR", "COMBOBOX"};
  char number[8];
  controls_init();
  uint32_t style = get32(p);
  int count = p[4], x = (int16_t)get16(p + 5), y = (int16_t)get16(p + 7),
      cx = dialog_x(get16(p + 9)), cy = get16(p + 11);
  Rect16 o = window(owner) ? place(owner) : (Rect16){0, 0, screen_w, screen_h};
  p += 13;
  uint32_t menu = 0;
  const char *s = template_text(&p, number);
  if (*s == '\1')
    menu = atoi(s + 1);
  else if (*s)
    menu = push_text(s, 64);
  uint16_t bar = menu ? load_menu(instance, menu) : 0;
  if (menu >> 16)
    pop_text(64);
  Class *c = find_class(template_text(&p, number));
  const char *title = template_text(&p, number);
  if (style & 0x40)
    p += 2, template_text(&p, number);
  if (style & 0x80)
    style |= WS_DLGFRAME;
  int edge = (style & WS_CAPTION) == WS_CAPTION ||
                     style & (WS_THICKFRAME | WS_DLGFRAME)
                 ? 2
             : style & WS_BORDER ? 1
                                 : 0;
  cx += 2 * edge, cy += 2 * edge +
                        ((style & WS_CAPTION) == WS_CAPTION ? CAPTION : 0) +
                        (bar ? BAR : 0);
  x = dialog_x(x) + (style & 1 ? 0 : o.left), y += style & 1 ? 0 : o.top;
  if (mainwin && !(style & WS_CHILD)) {
    x = SDL_clamp(x, 0, SDL_max(screen_w - cx, 0));
    y = SDL_clamp(y, 0, SDL_max(screen_h - cy, 0));
  }
  bool visible = style & WS_VISIBLE;
  uint16_t h =
      create(c ? c : find_class("#32770"), title, style & ~WS_VISIBLE,
             (Rect16){x, y, x + cx, y + cy}, owner, bar, instance, NULL);
  Window *w = window(h);
  if (!w)
    return 0;
  w->dialog = true;
  w->dlgproc = proc;
  for (int i = 0; i < count && window(h); i++) {
    int ix = dialog_x((int16_t)get16(p)), iy = (int16_t)get16(p + 2),
        iw = dialog_x(get16(p + 4)), ih = get16(p + 6);
    uint16_t id = get16(p + 8);
    uint32_t st = get32(p + 10) | WS_CHILD;
    char cls[64], num[8];
    p += 14;
    if (*p & 0x80) {
      int kind = *p++ & 0x7f;
      SDL_strlcpy(cls, kinds[SDL_min(kind, 5)], sizeof(cls));
    } else
      SDL_strlcpy(cls, template_text(&p, num), sizeof(cls));
    const char *text = template_text(&p, num);
    p += 1 + *p;
    Class *k = find_class(cls);
    if (!k) {
      fprintf(stderr,
              "tinywin16: %s has a dialog with an unknown control: %s\n",
              program, cls);
      continue;
    }
    uint16_t made = create(k, text, st, (Rect16){ix, iy, ix + iw, iy + ih}, h,
                           id, instance, NULL);
    if (made && k->proc == native_proc(P_BUTTON) && (st & 15) == 1)
      w->result = id;
  }
  uint16_t first = next_control(h, 0, false, false);
  if (send(h, WM_INITDIALOG, first, param) & 0xffff && window(h) && first)
    move_focus(first);
  else if (window(h) && !inside_of(focus, h))
    set_focus(first ? first : h);
  if (visible && window(h))
    show(h, true);
  return h;
}

static uint32_t run_dialog(uint16_t h, uint16_t owner, uint16_t before) {
  uint16_t top = owner;
  while (window(top) && wins[top].style & WS_CHILD)
    top = wins[top].parent;
  bool block = window(top) && !wins[top].disabled;
  if (!window(h))
    return -1;
  if (block)
    enable(top, false);
  capture = 0;
  if (!wins[h].ended)
    show(h, true);
  Msg m;
  while (window(h) && !wins[h].ended && step(&m))
    if (!dialog_message(h, &m))
      dispatch(&m);
  uint32_t r = window(h) && wins[h].ended ? (uint32_t)wins[h].code : 0;
  if (block)
    enable(top, true);
  destroy(h);
  if (!focus)
    set_focus(window(before) ? before : window(top) ? top : 0);
  return r & 0xffff;
}

static uint8_t *dialog_template(uint16_t instance, uint32_t name) {
  uint32_t size;
  return find_resource(instance, 5, name, &size);
}

static uint32_t modal(const uint8_t *p, uint16_t owner, uint32_t proc,
                      uint32_t param, uint16_t instance) {
  uint16_t before = focus;
  uint16_t h = p ? new_dialog(p, owner, proc, param, instance) : 0;
  if (!h)
    return 0xffff;
  return run_dialog(h, owner, before);
}

static uint32_t DialogBox(uint8_t *a) {
  return modal(dialog_template(W(10), D(6)), W(4), D(0), 0, W(10));
}
static uint32_t DialogBoxParam(uint8_t *a) {
  return modal(dialog_template(W(14), D(10)), W(8), D(4), D(0), W(14));
}
static uint32_t DialogBoxIndirect(uint8_t *a) {
  return modal(linear(W(6)), W(4), D(0), 0, W(8));
}
static uint32_t DialogBoxIndirectParam(uint8_t *a) {
  return modal(linear(W(10)), W(8), D(4), D(0), W(12));
}
static uint32_t CreateDialog(uint8_t *a) {
  uint8_t *p = dialog_template(W(10), D(6));
  return p ? new_dialog(p, W(4), D(0), 0, W(10)) : 0;
}
static uint32_t CreateDialogParam(uint8_t *a) {
  uint8_t *p = dialog_template(W(14), D(10));
  return p ? new_dialog(p, W(8), D(4), D(0), W(14)) : 0;
}
static uint32_t CreateDialogIndirect(uint8_t *a) {
  return new_dialog(P(6), W(4), D(0), 0, W(10));
}
static uint32_t CreateDialogIndirectParam(uint8_t *a) {
  return new_dialog(P(10), W(8), D(4), D(0), W(14));
}
static uint32_t DefDlgProc(uint8_t *a) {
  return dialog_default(W(8), W(6), W(4), D(0));
}

static void finish(uint16_t h, int code) {
  if (window(h))
    wins[h].ended = true, wins[h].code = code;
}

static uint32_t EndDialog(uint8_t *a) {
  finish(W(2), W(0));
  return 1;
}

static uint32_t IsDialogMessage(uint8_t *a) {
  uint8_t *p = P(0);
  Msg m = {get16(p), get16(p + 2), get16(p + 4), get32(p + 6), 0};
  return dialog_message(W(4), &m);
}

static uint32_t GetDlgItem(uint8_t *a) { return child_with_id(W(2), W(0)); }
static uint32_t GetDlgCtrlID(uint8_t *a) {
  return window(W(0)) ? wins[W(0)].id : 0;
}
static uint32_t SendDlgItemMessage(uint8_t *a) {
  return send(child_with_id(W(10), W(8)), W(6), W(4), D(0));
}
static uint32_t SetDlgItemText(uint8_t *a) {
  return send(child_with_id(W(6), W(4)), WM_SETTEXT, 0, D(0));
}

static uint32_t GetDlgItemText(uint8_t *a) {
  if (P(2) && W(0))
    *(char *)P(2) = '\0';
  return send(child_with_id(W(8), W(6)), WM_GETTEXT, W(0), D(2));
}

static uint32_t SetDlgItemInt(uint8_t *a) {
  char text[16];
  SDL_snprintf(text, sizeof(text), W(0) ? "%d" : "%u", W(0) ? I(2) : W(2));
  uint32_t s = push_text(text, 16);
  send(child_with_id(W(6), W(4)), WM_SETTEXT, 0, s);
  pop_text(16);
  return 1;
}

static uint32_t GetDlgItemInt(uint8_t *a) {
  uint16_t h = child_with_id(W(8), W(6)), *ok = P(2);
  char *end = NULL;
  uint32_t s = push_text("", 64);
  send(h, WM_GETTEXT, 64, s);
  const char *t = far(s);
  long v = strtol(t, &end, 10);
  if (ok)
    *ok = end != t && !*end;
  pop_text(64);
  return v & 0xffff;
}

static uint32_t CheckDlgButton(uint8_t *a) {
  send(child_with_id(W(4), W(2)), WM_USER + 1, W(0), 0);
  return 1;
}
static uint32_t IsDlgButtonChecked(uint8_t *a) {
  return send(child_with_id(W(2), W(0)), WM_USER, 0, 0);
}

static uint32_t CheckRadioButton(uint8_t *a) {
  for (int id = W(4); id <= W(2); id++)
    send(child_with_id(W(6), id), WM_USER + 1, id == W(0), 0);
  return 1;
}

static uint32_t MapDialogRect(uint8_t *a) {
  Rect16 *r = P(0);
  *r = (Rect16){dialog_x(r->left), r->top, dialog_x(r->right), r->bottom};
  return 1;
}

static uint32_t GetDialogBaseUnits(uint8_t *a) {
  (void)a;
  return 8 << 16 | (screen_w < 400 ? 6 : 7);
}
static uint32_t GetNextDlgTabItem(uint8_t *a) {
  return next_control(W(4), W(2), W(0), false);
}
static uint32_t GetNextDlgGroupItem(uint8_t *a) {
  return next_control(W(4), W(2), W(0), true);
}

static uint32_t fill_list(uint8_t *a, bool combo) {
  uint16_t dialog = W(10), h = child_with_id(dialog, W(4)),
           label = child_with_id(dialog, W(2));
  char *match = P(6), path[256];
  const char *last = match ? match : "";
  for (const char *p = last; *p; p++)
    if (*p == '\\' || *p == '/' || *p == ':')
      last = p + 1;
  Dos r = {.ax = 0x3b00, .ds = W(8), .dx = W(6)};
  if (last != match && match) {
    char keep = *last;
    *(char *)last = '\0';
    interrupt21(&r);
    *(char *)last = keep;
  }
  if (window(h)) {
    list_clear(&wins[h]);
    list_files(h, W(0), *last ? last : "*.*");
    if (combo)
      refresh(h);
    else
      list_bar(h);
  }
  if (window(label)) {
    uint32_t s = push_text("C:\\", 80);
    r = (Dos){.ax = 0x4700, .ds = s >> 16, .si = (s & 0xffff) + 3};
    interrupt21(&r);
    send(label, WM_SETTEXT, 0, s);
    pop_text(80);
  }
  if (match) {
    SDL_strlcpy(path, *last ? last : "*.*", sizeof(path));
    strcpy(match, path);
  }
  return 1;
}

static uint32_t DlgDirList(uint8_t *a) { return fill_list(a, false); }
static uint32_t DlgDirListComboBox(uint8_t *a) { return fill_list(a, true); }

static uint32_t picked_name(uint16_t h, char *out) {
  Window *w = window(h);
  const char *s =
      w && w->sel >= 0 && w->sel < w->count ? w->items[w->sel].text : NULL;
  if (!s || !out)
    return 0;
  if (*s != '[') {
    strcpy(out, s);
    return 0;
  }
  int n = strlen(s) - 2;
  memcpy(out, s + 1, n);
  strcpy(out + n, "\\");
  return 1;
}

static uint32_t DlgDirSelect(uint8_t *a) {
  return picked_name(child_with_id(W(6), W(0)), P(2));
}
static uint32_t DlgDirSelectComboBox(uint8_t *a) {
  return picked_name(child_with_id(W(6), W(0)), P(2));
}

static uint16_t add_control(uint16_t dialog, const char *class,
                            const char *text, uint32_t style, int x, int y,
                            int cx, int cy, uint16_t id) {
  return create(find_class(class), text, style | WS_CHILD | WS_VISIBLE,
                (Rect16){x, y, x + cx, y + cy}, dialog, id, 0, NULL);
}

static uint16_t own_dialog(uint16_t owner, const char *title, int cx, int cy,
                           bool (*hook)(uint16_t, uint16_t, uint16_t,
                                        uint32_t)) {
  int x, y;
  controls_init();
  cx += 4, cy += 4 + CAPTION;
  x = (screen_w - cx) / 2, y = (screen_h - cy) / 2;
  uint16_t h =
      create(find_class("#32770"), title, WS_POPUP | WS_CAPTION | WS_SYSMENU,
             (Rect16){x, y, x + cx, y + cy}, owner, 0, 0, NULL);
  if (h)
    wins[h].dialog = true, wins[h].hook = hook;
  return h;
}

static bool box_hook(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp) {
  (void)lp;
  if (msg != WM_COMMAND)
    return false;
  if (wp == 2 && !child_with_id(h, 2))
    wp = child_with_id(h, 1)                           ? 1
         : child_with_id(h, 7) && !child_with_id(h, 6) ? 7
                                                       : 0;
  if (wp)
    finish(h, wp);
  return true;
}

int message_box(uint16_t owner, const char *text, const char *title,
                int flags) {
  static const uint8_t sets[][3] = {{1},       {1, 2}, {3, 4, 5},
                                    {6, 7, 2}, {6, 7}, {4, 2}};
  static const char *const names[] = {"",       "OK",      "Cancel", "&Abort",
                                      "&Retry", "&Ignore", "&Yes",   "&No"};
  const uint8_t *set = sets[SDL_min(flags & 15, 5)];
  int count = 0, first = flags >> 8 & 3;
  while (count < 3 && set[count])
    count++;
  Rect16 r = {0, 0, SDL_min(screen_w - 30, 300), 0};
  uint16_t dc = gdi_window_dc(0, NULL);
  gdi_text(dc, &r, text ? text : "", -1, 0xc50);
  gdi_release(dc);
  int tall = SDL_min(r.bottom, screen_h - 60),
      cx = SDL_max(r.right + 16, count * 54 + 10);
  uint16_t before = focus,
           h = own_dialog(owner, title ? title : "Error", cx, tall + 36,
                          box_hook),
           button = 0;
  if (!h)
    return 0;
  add_control(h, "STATIC", text ? text : "", 0x80 | (r.bottom < 9 ? 1 : 0), 8,
              8, cx - 16, tall, 0xffff);
  for (int i = 0; i < count; i++) {
    uint16_t b = add_control(
        h, "BUTTON", names[set[i]], WS_TABSTOP | (i == first),
        (cx - count * 54 + 4) / 2 + i * 54, tall + 16, 50, 14, set[i]);
    if (i == first || !button)
      button = b;
  }
  wins[h].result = set[SDL_min(first, count - 1)];
  set_focus(button);
  return run_dialog(h, owner, before);
}

static char filefilter[64], filename[128];
static bool saving;

static void show_files(uint16_t h) {
  uint16_t list = child_with_id(h, 11), label = child_with_id(h, 12);
  char match[64];
  SDL_strlcpy(match, filefilter, sizeof(match));
  list_clear(&wins[list]);
  for (char *rest = match, *one; (one = strsep(&rest, ";"));)
    list_files(list, 0, one);
  list_files(list, 0x8010, "*.*");
  list_bar(list);
  uint32_t s = push_text("C:\\", 80);
  Dos r = {.ax = 0x4700, .ds = s >> 16, .si = (s & 0xffff) + 3};
  interrupt21(&r);
  set_text(label, far(s));
  refresh(label);
  pop_text(80);
}

static bool enter_folder(const char *name) {
  uint32_t s = push_text(name, 128);
  Dos r = {.ax = 0x3b00, .ds = s >> 16, .dx = s};
  interrupt21(&r);
  pop_text(128);
  return !r.carry;
}

static bool file_hook(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp) {
  uint16_t edit = child_with_id(h, 10), list = child_with_id(h, 11);
  char name[128], path[256];
  struct stat st;
  if (msg != WM_COMMAND)
    return false;
  if (wp == 2) {
    finish(h, 0);
  } else if (wp == 11 && lp >> 16 == 1) {
    Window *w = &wins[list];
    if (w->sel >= 0 && *w->items[w->sel].text != '[') {
      set_text(edit, w->items[w->sel].text);
      wins[edit].sel = wins[edit].caret = 0;
      refresh(edit);
    }
  } else if (wp == 1 || (wp == 11 && lp >> 16 == 2)) {
    Window *w = &wins[list];
    if (w->sel >= 0 && *w->items[w->sel].text == '[' &&
        (wp == 11 || focus == list)) {
      SDL_strlcpy(name, w->items[w->sel].text + 1, sizeof(name));
      name[strlen(name) - 1] = '\0';
      enter_folder(name);
      show_files(h);
      return true;
    }
    SDL_strlcpy(name, wins[edit].text, sizeof(name));
    if (!*name)
      return true;
    if (strpbrk(name, "*?")) {
      SDL_strlcpy(filefilter, name, sizeof(filefilter));
      show_files(h);
      return true;
    }
    if (dos_path(name, path) && !stat(path, &st) && S_ISDIR(st.st_mode)) {
      enter_folder(name);
      set_text(edit, "");
      refresh(edit);
      show_files(h);
      return true;
    }
    const char *ext = strrchr(filefilter, '.');
    if (!strchr(name, '.') && ext && !strpbrk(ext, "*?;"))
      SDL_strlcat(name, ext, sizeof(name));
    if (!dos_path(name, path) || (!saving && stat(path, &st))) {
      message_box(h, "This file was not found.", "Open", 0);
      return true;
    }
    if (saving && !stat(path, &st) &&
        message_box(h, "This file exists already. Replace it?", "Save", 4) != 6)
      return true;
    SDL_strlcpy(filename, name, sizeof(filename));
    finish(h, 1);
  }
  return true;
}

static uint32_t file_dialog(uint8_t *a, bool save) {
  uint8_t *o = P(0);
  char *out = far(get32(o + 24)), *title = far(get32(o + 44)),
       *filters = far(get32(o + 8)), *short_name = far(get32(o + 32));
  const char *folder = far(get32(o + 40));
  int index = SDL_max((int)get32(o + 20), 1), cx = SDL_min(screen_w - 12, 230),
      cy = SDL_min(screen_h - 24, 150);
  uint16_t owner = get16(o + 4), before = focus;
  SDL_strlcpy(filefilter, "*.*", sizeof(filefilter));
  for (int i = 1; filters && *filters; i++) {
    filters += strlen(filters) + 1;
    if (i == index) {
      SDL_strlcpy(filefilter, filters, sizeof(filefilter));
      break;
    }
    filters += strlen(filters) + 1;
  }
  if (folder && *folder)
    enter_folder(folder);
  saving = save;
  uint16_t h = own_dialog(owner,
                          title  ? title
                          : save ? "Save"
                                 : "Open",
                          cx, cy, file_hook);
  if (!h)
    return 0;
  add_control(h, "STATIC", "File &name:", 0, 6, 6, cx - 70, 9, 0xffff);
  uint16_t edit =
      add_control(h, "EDIT", out && *out ? out : "",
                  WS_BORDER | WS_TABSTOP | 0x80, 6, 16, cx - 70, 13, 10);
  add_control(h, "STATIC", "", 0x80, 6, 33, cx - 70, 9, 12);
  add_control(h, "LISTBOX", "", WS_BORDER | WS_VSCROLL | WS_TABSTOP | 3, 6, 44,
              cx - 70, cy - 50, 11);
  add_control(h, "BUTTON", "OK", WS_TABSTOP | 1, cx - 58, 15, 52, 14, 1);
  add_control(h, "BUTTON", "Cancel", WS_TABSTOP, cx - 58, 34, 52, 14, 2);
  wins[h].result = 1;
  show_files(h);
  set_focus(edit);
  wins[edit].sel = 0, wins[edit].caret = strlen(wins[edit].text);
  bool ok = run_dialog(h, owner, before) & 0xffff;
  if (!ok || !out)
    return 0;
  uint32_t s = push_text("", 96);
  Dos r = {.ax = 0x4700, .ds = s >> 16, .si = s};
  interrupt21(&r);
  const char *where = far(s), *base = filename;
  char full[256];
  if (filename[1] == ':' || *filename == '\\')
    SDL_strlcpy(full, filename, sizeof(full));
  else
    SDL_snprintf(full, sizeof(full), "C:\\%s%s%s", where, *where ? "\\" : "",
                 filename);
  pop_text(96);
  SDL_strlcpy(out, full, get32(o + 28) ? SDL_min(get32(o + 28), 256u) : 128);
  for (const char *p = out; *p; p++)
    if (*p == '\\' || *p == ':')
      base = p + 1;
  put16(o + 52, base >= out && base < out + 256 ? (uint32_t)(base - out) : 0u);
  const char *dot = strrchr(out, '.');
  put16(o + 54, dot ? dot + 1 - out : 0);
  if (short_name && get32(o + 36))
    SDL_strlcpy(short_name, base, get32(o + 36));
  return 1;
}

static uint32_t GetOpenFileName(uint8_t *a) { return file_dialog(a, false); }
static uint32_t GetSaveFileName(uint8_t *a) { return file_dialog(a, true); }

static uint32_t GetFileTitle(uint8_t *a) {
  const char *s = P(6), *base = s;
  for (const char *p = s; p && *p; p++)
    if (*p == '\\' || *p == ':' || *p == '/')
      base = p + 1;
  if (base && W(0))
    SDL_strlcpy(P(2), base, W(0));
  return 0;
}

static uint32_t CommDlgExtendedError(uint8_t *a) {
  (void)a;
  return 0;
}

void controls_init(void) {
  static const struct {
    const char *name;
    int proc, style;
  } made[] = {
      {"BUTTON", P_BUTTON, 0},  {"STATIC", P_STATIC, 0},
      {"EDIT", P_EDIT, 8},      {"LISTBOX", P_LIST, 8},
      {"COMBOBOX", P_COMBO, 0}, {"SCROLLBAR", P_SCROLL, 0},
      {"#32770", P_DIALOG, 0},  {"MDICLIENT", 9, 0},
      {"#32768", P_POPUP, 0},
  };
  if (popup_class)
    return;
  for (size_t i = 0; i < SDL_arraysize(made); i++)
    popup_class =
        new_class(made[i].name, native_proc(made[i].proc), made[i].style);
  popup_class->popup = true;
}

const Api control_api[] = {
    {"COMMDLG", 1, "GetOpenFileName", 4, GetOpenFileName},
    {"COMMDLG", 2, "GetSaveFileName", 4, GetSaveFileName},
    {"COMMDLG", 26, "CommDlgExtendedError", 0, CommDlgExtendedError},
    {"COMMDLG", 27, "GetFileTitle", 10, GetFileTitle},
    {"USER", 87, "DialogBox", 12, DialogBox},
    {"USER", 88, "EndDialog", 4, EndDialog},
    {"USER", 89, "CreateDialog", 12, CreateDialog},
    {"USER", 90, "IsDialogMessage", 6, IsDialogMessage},
    {"USER", 91, "GetDlgItem", 4, GetDlgItem},
    {"USER", 92, "SetDlgItemText", 8, SetDlgItemText},
    {"USER", 93, "GetDlgItemText", 10, GetDlgItemText},
    {"USER", 94, "SetDlgItemInt", 8, SetDlgItemInt},
    {"USER", 95, "GetDlgItemInt", 10, GetDlgItemInt},
    {"USER", 96, "CheckRadioButton", 8, CheckRadioButton},
    {"USER", 97, "CheckDlgButton", 6, CheckDlgButton},
    {"USER", 98, "IsDlgButtonChecked", 4, IsDlgButtonChecked},
    {"USER", 99, "DlgDirSelect", 8, DlgDirSelect},
    {"USER", 100, "DlgDirList", 12, DlgDirList},
    {"USER", 101, "SendDlgItemMessage", 12, SendDlgItemMessage},
    {"USER", 103, "MapDialogRect", 6, MapDialogRect},
    {"USER", 150, "LoadMenu", 6, LoadMenu},
    {"USER", 151, "CreateMenu", 0, CreateMenu},
    {"USER", 152, "DestroyMenu", 2, DestroyMenu},
    {"USER", 153, "ChangeMenu", 12, ChangeMenu},
    {"USER", 154, "CheckMenuItem", 6, CheckMenuItem},
    {"USER", 155, "EnableMenuItem", 6, EnableMenuItem},
    {"USER", 156, "GetSystemMenu", 4, GetSystemMenu},
    {"USER", 157, "GetMenu", 2, GetMenu},
    {"USER", 158, "SetMenu", 4, SetMenu},
    {"USER", 159, "GetSubMenu", 4, GetSubMenu},
    {"USER", 160, "DrawMenuBar", 2, DrawMenuBar},
    {"USER", 161, "GetMenuString", 12, GetMenuString},
    {"USER", 162, "HiliteMenuItem", 8, HiliteMenuItem},
    {"USER", 177, "LoadAccelerators", 6, LoadAccelerators},
    {"USER", 178, "TranslateAccelerator", 8, TranslateAccelerator},
    {"USER", 194, "DlgDirSelectComboBox", 8, DlgDirSelectComboBox},
    {"USER", 195, "DlgDirListComboBox", 12, DlgDirListComboBox},
    {"USER", 218, "DialogBoxIndirect", 10, DialogBoxIndirect},
    {"USER", 219, "CreateDialogIndirect", 12, CreateDialogIndirect},
    {"USER", 220, "LoadMenuIndirect", 4, LoadMenuIndirect},
    {"USER", 227, "GetNextDlgGroupItem", 6, GetNextDlgGroupItem},
    {"USER", 228, "GetNextDlgTabItem", 6, GetNextDlgTabItem},
    {"USER", 239, "DialogBoxParam", 16, DialogBoxParam},
    {"USER", 240, "DialogBoxIndirectParam", 14, DialogBoxIndirectParam},
    {"USER", 241, "CreateDialogParam", 16, CreateDialogParam},
    {"USER", 242, "CreateDialogIndirectParam", 16, CreateDialogIndirectParam},
    {"USER", 243, "GetDialogBaseUnits", 0, GetDialogBaseUnits},
    {"USER", 250, "GetMenuState", 6, GetMenuState},
    {"USER", 263, "GetMenuItemCount", 2, GetMenuItemCount},
    {"USER", 264, "GetMenuItemID", 4, GetMenuItemID},
    {"USER", 277, "GetDlgCtrlID", 2, GetDlgCtrlID},
    {"USER", 308, "DefDlgProc", 10, DefDlgProc},
    {"USER", 358, "IsMenu", 2, IsMenu},
    {"USER", 410, "InsertMenu", 12, InsertMenu},
    {"USER", 411, "AppendMenu", 10, AppendMenu},
    {"USER", 412, "RemoveMenu", 6, RemoveMenu},
    {"USER", 413, "DeleteMenu", 6, DeleteMenu},
    {"USER", 414, "ModifyMenu", 12, ModifyMenu},
    {"USER", 415, "CreatePopupMenu", 0, CreatePopupMenu},
    {"USER", 416, "TrackPopupMenu", 16, TrackPopupMenu},
    {"CONTROL", 1, "button_proc", 10, button_proc},
    {"CONTROL", 2, "static_proc", 10, static_proc},
    {"CONTROL", 3, "edit_proc", 10, edit_proc},
    {"CONTROL", 4, "list_proc", 10, list_proc},
    {"CONTROL", 5, "combo_proc", 10, combo_proc},
    {"CONTROL", 6, "scroll_proc", 10, scroll_proc},
    {"CONTROL", 7, "dialog_proc", 10, dialog_proc},
    {"CONTROL", 8, "popup_proc", 10, popup_proc},
    {0},
};
