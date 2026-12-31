#include "window.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { QUEUE = 256, MAXTIMER = 32 };

typedef struct {
  uint16_t hwnd, id;
  uint32_t proc, interval;
  uint64_t due;
} Timer;

static Timer timers[MAXTIMER];
static Class classes[MAXCLASS];
static int nclasses, zorder;
Window wins[MAXWIN];
static Msg queue[QUEUE];
static bool moving;
static int qhead, qlen, typed, mousex, mousey, scale = 1;
static uint16_t quitcode, dragging, lastclick;
static int dragx, dragy;
static uint64_t clicked;
static bool keys_down[256];
bool quitting;
uint16_t mainwin, focus, capture;
Caret caret;
static SDL_Window *sdlwin;
static int display_w, display_h;

Window *window(uint16_t h) {
  return h && h < MAXWIN && wins[h].used ? &wins[h] : NULL;
}

bool empty(Rect16 r) { return r.left >= r.right || r.top >= r.bottom; }
bool in_rect(Rect16 r, int x, int y) {
  return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

static Rect16 both(Rect16 a, Rect16 b) {
  return (Rect16){SDL_max(a.left, b.left), SDL_max(a.top, b.top),
                  SDL_min(a.right, b.right), SDL_min(a.bottom, b.bottom)};
}

static Rect16 shift(Rect16 r, int x, int y) {
  return (Rect16){r.left + x, r.top + y, r.right + x, r.bottom + y};
}
static bool child(const Window *w) { return w->style & WS_CHILD; }

static Rect16 whole(uint16_t h) {
  Rect16 r = wins[h].r;
  for (Window *w = &wins[h]; child(w) && (w = window(w->parent));)
    r = shift(r, w->r.left + w->in.left, w->r.top + w->in.top);
  return r;
}

Rect16 place(uint16_t h) {
  Rect16 r = whole(h), in = wins[h].in;
  return (Rect16){r.left + in.left, r.top + in.top, r.right - in.right,
                  r.bottom - in.bottom};
}

Rect16 inside(uint16_t h) {
  Rect16 r = place(h);
  return (Rect16){0, 0, SDL_max(r.right - r.left, 0),
                  SDL_max(r.bottom - r.top, 0)};
}

static uint16_t top_of(uint16_t h) {
  while (window(h) && child(&wins[h]) && window(wins[h].parent))
    h = wins[h].parent;
  return h;
}

static bool shown(uint16_t h) {
  for (Window *w = window(h); w; w = child(w) ? window(w->parent) : NULL)
    if (!w->visible)
      return false;
  return true;
}

static void frame_size(uint32_t style, bool menu, Rect16 *in) {
  int edge = (style & WS_CAPTION) == WS_CAPTION ||
                     style & (WS_THICKFRAME | WS_DLGFRAME)
                 ? 2
             : style & WS_BORDER ? 1
                                 : 0;
  *in = (Rect16){edge,
                 edge + ((style & WS_CAPTION) == WS_CAPTION ? CAPTION : 0) +
                     (menu ? BAR : 0),
                 edge, edge};
}

static bool has_bar(const Window *w) {
  return !child(w) && (w->menu || w->sysbar);
}

void frames(uint16_t h) {
  Window *w = &wins[h];
  if (h == mainwin)
    w->in = (Rect16){0, has_bar(w) ? BAR : 0, 0, 0};
  else
    frame_size(w->style, has_bar(w), &w->in);
  w->in.right += w->style & WS_VSCROLL ? BAR : 0;
  w->in.bottom += w->style & WS_HSCROLL ? BAR : 0;
  w->frame = true;
}

uint32_t send(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp) {
  Window *w = window(h);
  uint16_t arg[] = {h, msg, wp, lp >> 16, lp};
  return w && w->proc ? call16(w->proc, 5, arg) : 0;
}

void post(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp, int ch) {
  if (qlen && msg == WM_MOUSEMOVE) {
    Msg *last = &queue[(qhead + qlen - 1) % QUEUE];
    if (last->msg == msg && last->hwnd == h) {
      last->lp = lp;
      return;
    }
  }
  if (qlen < QUEUE)
    queue[(qhead + qlen++) % QUEUE] = (Msg){h, msg, wp, lp, ch};
}

void invalidate(uint16_t h, const Rect16 *r, bool erase) {
  Window *w = window(h);
  if (!w)
    return;
  Rect16 all = inside(h), n = r ? both(*r, all) : all;
  if (empty(n))
    return;
  if (!empty(w->update))
    n = (Rect16){SDL_min(n.left, w->update.left), SDL_min(n.top, w->update.top),
                 SDL_max(n.right, w->update.right),
                 SDL_max(n.bottom, w->update.bottom)};
  w->update = n;
  w->erase |= erase;
}

static bool covered(uint16_t h, Rect16 r) {
  uint16_t top = top_of(h);
  for (int i = 1; i < MAXWIN; i++) {
    const Window *o = &wins[i];
    if (!o->used || !o->visible || child(o) || i == top || o->z <= wins[top].z)
      continue;
    Rect16 b = whole(i);
    if (b.left <= r.left && b.top <= r.top && b.right >= r.right &&
        b.bottom >= r.bottom)
      return true;
  }
  return false;
}

static void expose(Rect16 r) {
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].visible && !empty(both(whole(i), r)) &&
        !covered(i, both(whole(i), r))) {
      Rect16 p = place(i), local = shift(r, -p.left, -p.top);
      invalidate(i, &local, true);
      wins[i].frame = true;
    }
}

void window_area(uint16_t h, Rect16 *r, const Rect16 **holes, int *n) {
  static Rect16 pool[4][MAXWIN];
  static int turn;
  bool all = h & 0x8000;
  h &= 0x7fff;
  Window *w = window(h);
  if (!w)
    return;
  *r = all ? whole(h) : place(h);
  Rect16 mine = *r;
  Rect16 *out = pool[turn++ % 4];
  int count = 0, z = wins[top_of(h)].z;
  if (!shown(h))
    r->right = r->left;
  for (int i = 1; i < MAXWIN; i++) {
    Window *o = &wins[i];
    if (!o->used || !o->visible || i == h)
      continue;
    bool covers = child(o) ? o->parent == h && !(o->state & 0x10000)
                           : top_of(h) != i && o->z > z;
    for (Window *p = w; !covers && child(o) && child(p) && window(p->parent);
         p = &wins[p->parent])
      covers = o != p && o->parent == p->parent && p->style & WS_CLIPSIBLINGS &&
               o->z > p->z;
    if (covers && !empty(both(whole(i), mine)))
      out[count++] = whole(i);
  }
  for (Window *p = w; child(p) && window(p->parent); p = &wins[p->parent])
    *r = both(*r, (Rect16){r->left, r->top,
                           SDL_max(r->left, place(p->parent).right),
                           SDL_max(r->top, place(p->parent).bottom)});
  *holes = out;
  *n = count;
}

void relayout(uint16_t h) {
  frames(h);
  Rect16 in = inside(h);
  if (!wins[h].visible)
    return;
  send(h, WM_SIZE, 0, (uint16_t)in.right | in.bottom << 16);
  expose(whole(h));
}

void moved(uint16_t h, Rect16 r) {
  Window *w = window(h);
  Rect16 old = w->r, was = whole(h);
  w->r = r;
  Rect16 in = inside(h);
  if (old.left != r.left || old.top != r.top)
    send(h, WM_MOVE, 0,
         (uint16_t)(r.left + w->in.left) | (uint32_t)(r.top + w->in.top) << 16);
  if (old.right - old.left != r.right - r.left ||
      old.bottom - old.top != r.bottom - r.top)
    send(h, WM_SIZE, 0, (uint16_t)in.right | in.bottom << 16);
  if (!w->used || !w->visible || !memcmp(&old, &r, sizeof(r)))
    return;
  if (h != mainwin)
    expose(was);
  expose(whole(h));
}

static void resized(void) {
  int w, h;
  SDL_GetWindowSizeInPixels(sdlwin, &w, &h);
  w = SDL_max(w / scale, 1), h = SDL_max(h / scale, 1);
  if (w == screen_w && h == screen_h)
    return;
  gdi_screen(w, h);
  if (window(mainwin))
    moved(mainwin, (Rect16){0, 0, w, h});
}

static int virtual_key(SDL_Keycode k) {
  static const struct {
    SDL_Keycode key;
    int vk;
  } keys[] = {
      {SDLK_LEFT, 0x25},        {SDLK_UP, 0x26},        {SDLK_RIGHT, 0x27},
      {SDLK_DOWN, 0x28},        {SDLK_RETURN, 0x0d},    {SDLK_KP_ENTER, 0x0d},
      {SDLK_ESCAPE, 0x1b},      {SDLK_SPACE, 0x20},     {SDLK_BACKSPACE, 0x08},
      {SDLK_TAB, 0x09},         {SDLK_PAGEUP, 0x21},    {SDLK_PAGEDOWN, 0x22},
      {SDLK_END, 0x23},         {SDLK_HOME, 0x24},      {SDLK_INSERT, 0x2d},
      {SDLK_DELETE, 0x2e},      {SDLK_LSHIFT, 0x10},    {SDLK_RSHIFT, 0x10},
      {SDLK_LCTRL, 0x11},       {SDLK_RCTRL, 0x11},     {SDLK_PAUSE, 0x13},
      {SDLK_KP_MULTIPLY, 0x6a}, {SDLK_KP_PLUS, 0x6b},   {SDLK_KP_MINUS, 0x6d},
      {SDLK_KP_PERIOD, 0x6e},   {SDLK_KP_DIVIDE, 0x6f}, {SDLK_KP_0, 0x60},
  };
  if (k >= 'a' && k <= 'z')
    return k - 'a' + 'A';
  if (k >= '0' && k <= '9')
    return k;
  if (k >= SDLK_KP_1 && k <= SDLK_KP_9)
    return 0x61 + (k - SDLK_KP_1);
  if (k >= SDLK_F1 && k <= SDLK_F12)
    return 0x70 + (k - SDLK_F1);
  for (size_t i = 0; i < SDL_arraysize(keys); i++)
    if (keys[i].key == k)
      return keys[i].vk;
  static const uint8_t others[][2] = {
      {';', 0xba},  {'=', 0xbb},  {'+', 0xbb},  {',', 0xbc},  {'-', 0xbd},
      {'.', 0xbe},  {'/', 0xbf},  {'\'', 0xbf}, {'`', 0xc0},  {'[', 0xdb},
      {'\\', 0xdc}, {']', 0xdd},  {0xf8, 0xc0}, {0xf6, 0xc0}, {0xe6, 0xde},
      {0xe4, 0xde}, {0xe5, 0xdd}, {'<', 0xe2},
  };
  for (size_t i = 0; i < SDL_arraysize(others); i++)
    if (others[i][0] == k)
      return others[i][1];
  return k > ' ' && k < 256 && k != 127 ? 0xdf : 0;
}

static uint16_t hit(int x, int y) {
  int best = 0, z = -1;
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].visible && !child(&wins[i]) && wins[i].z > z &&
        in_rect(whole(i), x, y))
      best = i, z = wins[i].z;
  for (bool again = best; again;) {
    again = false;
    if (!in_rect(place(best), x, y))
      break;
    for (int i = MAXWIN - 1; i > 0; i--)
      if (wins[i].used && wins[i].visible && child(&wins[i]) &&
          wins[i].parent == best && !(wins[i].state & 0x10000) &&
          in_rect(whole(i), x, y)) {
        best = i;
        again = !wins[i].disabled;
        break;
      }
  }
  return best;
}

static void frame_click(uint16_t h, int x, int y) {
  Window *w = &wins[h];
  Rect16 r = whole(h), c = place(h);
  int top = c.top - (has_bar(w) ? BAR : 0);
  if (y >= c.top && y < c.bottom && x >= c.right && w->style & WS_VSCROLL)
    track_scroll(h, (Rect16){c.right, c.top, c.right + BAR, c.bottom}, true, x,
                 y, false);
  else if (x >= c.left && x < c.right && y >= c.bottom && w->style & WS_HSCROLL)
    track_scroll(h, (Rect16){c.left, c.bottom, c.right, c.bottom + BAR}, false,
                 x, y, false);
  else if (y >= top && y < c.top)
    bar_click(h, x - c.left);
  else if (h != mainwin && y < top) {
    if (w->style & WS_SYSMENU && x < r.left + 2 + CAPTION)
      post(h, WM_SYSCOMMAND, 0xf060, 0, 0);
    else
      dragging = h, dragx = x - r.left, dragy = y - r.top;
  }
}

static uint16_t buttons(void) {
  SDL_MouseButtonFlags b = SDL_GetMouseState(NULL, NULL);
  return (b & SDL_BUTTON_LMASK ? 1 : 0) | (b & SDL_BUTTON_RMASK ? 2 : 0) |
         (b & SDL_BUTTON_MMASK ? 16 : 0) | (keys_down[0x10] ? 4 : 0) |
         (keys_down[0x11] ? 8 : 0);
}

static uint16_t active;

static void activate(uint16_t h) {
  uint16_t old = window(active) ? active : 0;
  if (!window(h) || h == old)
    return;
  active = h;
  if (old)
    send(old, WM_ACTIVATE, 0, h);
  if (window(h) && active == h)
    send(h, WM_ACTIVATE, 1, old);
}

static void mouse(uint16_t msg, float fx, float fy) {
  float density = SDL_GetWindowPixelDensity(sdlwin);
  int x = fx * density / scale, y = fy * density / scale;
  bool press = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN;
  if (msg == WM_MOUSEMOVE && x == mousex && y == mousey)
    return;
  mousex = x, mousey = y;
  if (window(dragging)) {
    Rect16 r = wins[dragging].r;
    if (msg == WM_LBUTTONUP)
      dragging = 0;
    else if (msg == WM_MOUSEMOVE)
      moved(dragging, shift(r, x - dragx - whole(dragging).left,
                            y - dragy - whole(dragging).top));
    return;
  }
  uint16_t h = window(capture) ? capture : hit(x, y);
  if (press && !capture)
    mdi_click(h);
  if (msg == WM_LBUTTONDOWN && !capture && window(h) && !wins[h].disabled &&
      !wins[top_of(h)].disabled && !in_rect(place(h), x, y)) {
    if (wins[top_of(h)].z < zorder && top_of(h) != mainwin)
      raise(top_of(h)), activate(top_of(h));
    post(h, 0xa1, 0, (uint16_t)x | (uint32_t)y << 16, 0);
    return;
  }
  if (!window(h))
    return;
  if (press && !capture) {
    uint16_t top = top_of(h);
    if (wins[top].disabled || wins[h].disabled)
      return;
    if (wins[top].z < zorder && !child(&wins[top]) && top != mainwin)
      raise(top), activate(top);
    if (!in_rect(place(h), x, y))
      return;
  } else if (!capture &&
             (wins[top_of(h)].disabled || !in_rect(place(h), x, y))) {
    return;
  }
  if (msg == WM_LBUTTONDOWN) {
    uint64_t now = SDL_GetTicks();
    if (wins[h].class->style & 8 && lastclick == h && now - clicked < 400)
      msg = WM_LBUTTONDBLCLK, now = 0;
    clicked = now, lastclick = h;
  }
  Rect16 r = place(h);
  post(h, msg, buttons(), (uint16_t)(x - r.left) | (uint32_t)(y - r.top) << 16,
       0);
}

static void event(const SDL_Event *e) {
  uint16_t to = window(focus) ? focus : mainwin;
  int vk;
  switch (e->type) {
  case SDL_EVENT_QUIT:
  case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    if (!qlen || queue[(qhead + qlen - 1) % QUEUE].msg != WM_CLOSE)
      post(mainwin, WM_CLOSE, 0, 0, 0);
    break;
  case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    resized();
    break;
  case SDL_EVENT_WINDOW_EXPOSED:
    gdi_screen(screen_w, screen_h);
    break;
  case SDL_EVENT_WINDOW_FOCUS_GAINED:
    send(window(active) ? active : mainwin, WM_ACTIVATE, 1, 0);
    send(window(focus) ? focus : mainwin, WM_SETFOCUS, 0, 0);
    break;
  case SDL_EVENT_WINDOW_FOCUS_LOST:
    memset(keys_down, 0, sizeof(keys_down));
    send(window(active) ? active : mainwin, WM_ACTIVATE, 0, 0);
    send(window(focus) ? focus : mainwin, WM_KILLFOCUS, 0, 0);
    break;
  case SDL_EVENT_KEY_DOWN:
  case SDL_EVENT_KEY_UP:
    if (!(vk = virtual_key(e->key.key)) || (e->key.mod & SDL_KMOD_GUI))
      break;
    keys_down[vk] = e->key.down;
    if (e->key.mod & SDL_KMOD_LALT || vk == 0x79) {
      uint16_t top = top_of(to);
      if (e->key.down && window(top) && !wins[top].disabled &&
          (vk == 0x73 || bar_find(top, vk) >= 0)) {
        post(top, WM_SYSCOMMAND, vk == 0x73 ? 0xf060 : 0xf100, vk, 0);
        break;
      }
      if (vk != 0x79) {
        post(to, e->key.down ? WM_SYSKEYDOWN : WM_SYSKEYUP, vk, 1 | 1 << 29, 0);
        break;
      }
    }
    SDL_Keycode c = SDL_GetKeyFromScancode(e->key.scancode, e->key.mod, false);
    if (c >= 'a' && c <= 'z' && e->key.mod & SDL_KMOD_CTRL)
      c = c - 'a' + 1;
    if (vk == 0x0d)
      c = 13;
    if (vk >= 0x60 && vk <= 0x69 && e->key.mod & SDL_KMOD_NUM)
      c = '0' + vk - 0x60;
    else if (vk >= 0x6a && vk <= 0x6f)
      c = "*+\0-./"[vk - 0x6a];
    post(to, e->key.down ? WM_KEYDOWN : WM_KEYUP, vk,
         e->key.down ? 1 | (uint32_t)e->key.repeat << 30 : 0xc0000001,
         c < 256 ? c : 0);
    break;
  case SDL_EVENT_MOUSE_MOTION:
    moving = true;
    mouse(WM_MOUSEMOVE, e->motion.x, e->motion.y);
    break;
  case SDL_EVENT_MOUSE_BUTTON_DOWN:
  case SDL_EVENT_MOUSE_BUTTON_UP:
    vk = e->button.button == SDL_BUTTON_LEFT    ? WM_LBUTTONDOWN
         : e->button.button == SDL_BUTTON_RIGHT ? WM_RBUTTONDOWN
                                                : WM_MBUTTONDOWN;
    if (e->button.button <= SDL_BUTTON_RIGHT)
      mouse(vk + !e->button.down, e->button.x, e->button.y);
    break;
  }
}

static void pan(uint16_t h, int dx, int dy) {
  Window *w = window(h);
  if (!w || h == mainwin || child(w))
    return;
  Rect16 r = w->r;
  int wide = r.right - r.left - screen_w, tall = r.bottom - r.top - screen_h;
  dx = wide > 0 ? SDL_clamp(r.left + dx, -wide, 0) - r.left : 0;
  dy = tall > 0 ? SDL_clamp(r.top + dy, -tall, 0) - r.top : 0;
  if (dx || dy)
    moved(h, (Rect16){r.left + dx, r.top + dy, r.right + dx, r.bottom + dy});
}

static void pump(void) {
  static uint64_t panned;
  SDL_Event e;
  while (SDL_PollEvent(&e))
    event(&e);
  if (moving && !capture && SDL_GetTicks() - panned > 30) {
    panned = SDL_GetTicks();
    pan(top_of(hit(mousex, mousey)),
        mousex < 5               ? 8
        : mousex >= screen_w - 5 ? -8
                                 : 0,
        mousey < 5               ? 8
        : mousey >= screen_h - 5 ? -8
                                 : 0);
  }
}

static void paint_frame(uint16_t h) {
  Window *w = &wins[h];
  Rect16 r = whole(h), in = w->in;
  int wide = r.right - r.left, tall = r.bottom - r.top,
      edge = h == mainwin ? 0 : in.left;
  w->frame = false;
  if (!in.left && !in.top && !in.right && !in.bottom)
    return;
  uint16_t dc = gdi_window_dc(h | 0x8000, NULL);
  if (edge) {
    outline(dc, (Rect16){0, 0, wide, tall}, INK);
    if (edge > 1)
      outline(dc, (Rect16){1, 1, wide - 1, tall - 1}, GRAY);
  }
  int top = edge;
  if (h != mainwin && (w->style & WS_CAPTION) == WS_CAPTION) {
    Rect16 c = {edge, edge, wide - edge, edge + CAPTION};
    gdi_fill(dc, c, gdi_color(TEAL));
    if (w->style & WS_SYSMENU) {
      Rect16 b = {edge, edge, edge + CAPTION, edge + CAPTION};
      box(dc, b, false);
      gdi_ink(dc, INK, GRAY, false);
      b.top++;
      gdi_text(dc, &b, "x", 1, 0x825);
    }
    c.top++;
    gdi_ink(dc, PAPER, TEAL, false);
    gdi_text(dc, &c, w->text ? w->text : "", -1, 0x825);
    top += CAPTION;
  }
  if (has_bar(w)) {
    Rect16 b = {edge, top, wide - edge, top + BAR};
    gdi_fill(dc, b, gdi_color(PAPER));
    gdi_release(dc);
    dc = gdi_window_dc(h | 0x8000, &b);
    draw_bar(h, dc, b);
  }
  if (w->style & WS_VSCROLL)
    draw_scroll(dc,
                (Rect16){wide - in.right, in.top, wide - in.right + BAR,
                         tall - in.bottom},
                true, w->pos[1], w->min[1], w->max[1]);
  if (w->style & WS_HSCROLL)
    draw_scroll(dc,
                (Rect16){in.left, tall - in.bottom, wide - in.right,
                         tall - in.bottom + BAR},
                false, w->pos[0], w->min[0], w->max[0]);
  if (w->style & WS_VSCROLL && w->style & WS_HSCROLL)
    gdi_fill(
        dc,
        (Rect16){wide - in.right, tall - in.bottom, wide - edge, tall - edge},
        gdi_color(GRAY));
  gdi_release(dc);
}

enum {
  MAXHOOK = 16,
  HOOK = 0x5a0000,
  WH_KEYBOARD = 2,
  WH_GETMESSAGE = 3,
  WH_MOUSE = 7
};

typedef struct {
  uint32_t proc;
  int kind;
} Hook;

static Hook hooks[MAXHOOK];

static bool inside_window(uint16_t parent, uint16_t h) {
  while (window(h) && h != parent && wins[h].style & WS_CHILD)
    h = wins[h].parent;
  return h == parent;
}

static bool wanted(const Msg *m, uint16_t h, uint16_t low, uint16_t high) {
  return (!h || !m->hwnd || m->hwnd == h || inside_window(h, m->hwnd)) &&
         ((!low && !high) || (m->msg >= low && m->msg <= high));
}

static bool next_of(Msg *m, bool take, uint16_t h, uint16_t low,
                    uint16_t high) {
  pump();
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].frame && shown(i))
      paint_frame(i);
  for (int i = 0; i < qlen; i++) {
    int at = (qhead + i) % QUEUE;
    if (!wanted(&queue[at], h, low, high))
      continue;
    *m = queue[at];
    if (take) {
      for (; i > 0; i--, at = (at + QUEUE - 1) % QUEUE)
        queue[at] = queue[(at + QUEUE - 1) % QUEUE];
      qhead = (qhead + 1) % QUEUE;
      qlen--;
      if (m->msg == WM_KEYDOWN)
        typed = m->ch;
    }
    return true;
  }
  if (quitting) {
    *m = (Msg){0, WM_QUIT, quitcode, 0, 0};
    return true;
  }
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && !empty(wins[i].update) && shown(i)) {
      *m = (Msg){i, WM_PAINT, 0, 0, 0};
      if (wanted(m, 0, low, high))
        return true;
    }
  for (Timer *t = timers; t < timers + MAXTIMER; t++)
    if (t->interval && SDL_GetTicks() >= t->due) {
      *m = (Msg){t->hwnd, WM_TIMER, t->id, t->proc, 0};
      if (!wanted(m, h, low, high))
        continue;
      if (take)
        t->due = SDL_GetTicks() + t->interval;
      return true;
    }
  return false;
}

static bool next(Msg *m, bool take) { return next_of(m, take, 0, 0, 0); }

static uint64_t shown_at;

void busy(void) {
  uint64_t now = SDL_GetTicks();
  if (!sdlwin || now - shown_at < 100)
    return;
  shown_at = now;
  gdi_present(sdlwin, scale);
}

static void idle(int ms) {
  shown_at = SDL_GetTicks();
  if (sdlwin)
    gdi_present(sdlwin, scale);
  for (Timer *t = timers; t < timers + MAXTIMER; t++)
    if (t->interval)
      ms = SDL_clamp((int64_t)(t->due - SDL_GetTicks()), 0, ms);
  SDL_WaitEventTimeout(NULL, sound_wait(ms));
  sound_pump();
}

static void store(uint8_t *p, const Msg *m) {
  put16(p, m->hwnd);
  put16(p + 2, m->msg);
  put16(p + 4, m->wp);
  put32(p + 6, m->lp);
  put32(p + 10, SDL_GetTicks());
  put16(p + 14, mousex);
  put16(p + 16, mousey);
}

bool poll_step(Msg *m, int ms) {
  if (next(m, true))
    return true;
  idle(ms);
  return next(m, true);
}

bool step(Msg *m) {
  while (!next(m, true))
    idle(1000);
  return m->msg != WM_QUIT;
}

void dispatch(const Msg *m) {
  if (m->msg == WM_KEYDOWN && typed) {
    post(m->hwnd, WM_CHAR, typed, m->lp, 0);
    typed = 0;
  }
  if (m->msg == WM_TIMER && m->lp) {
    uint32_t now = SDL_GetTicks();
    uint16_t arg[] = {m->hwnd, WM_TIMER, m->wp, now >> 16, now};
    call16(m->lp, 5, arg);
    return;
  }
  send(m->hwnd, m->msg, m->wp, m->lp);
}

static uint32_t call_hook(int i, int code, uint16_t wp, uint32_t lp) {
  uint16_t arg[] = {code, wp, lp >> 16, lp};
  return call16(hooks[i].proc, 4, arg);
}

static int hook_before(int i, int kind) {
  while (--i >= 0 && (!hooks[i].proc || hooks[i].kind != kind))
    ;
  return i;
}

static bool swallowed(const Msg *m) {
  int key = hook_before(MAXHOOK, WH_KEYBOARD),
      pointer = hook_before(MAXHOOK, WH_MOUSE);
  if (key >= 0 && m->msg >= WM_KEYDOWN && m->msg <= WM_SYSKEYUP &&
      (m->msg & 3) < 2)
    return call_hook(key, 0, m->wp, m->lp);
  if (pointer < 0 || m->msg < WM_MOUSEMOVE || m->msg > WM_MBUTTONDOWN + 2)
    return false;
  regs.sp = (regs.sp - 12) & 0xffff;
  uint8_t *p = linear(regs.ss) + regs.sp;
  put16(p, mousex), put16(p + 2, mousey), put16(p + 4, m->hwnd);
  put16(p + 6, 1), put32(p + 8, 0);
  bool stop = call_hook(pointer, 0, m->msg, regs.ss << 16 | regs.sp);
  regs.sp = (regs.sp + 12) & 0xffff;
  return stop;
}

static void hand_over(uint32_t to, const Msg *m, bool taken) {
  int i = hook_before(MAXHOOK, WH_GETMESSAGE);
  store(far(to), m);
  if (i >= 0)
    call_hook(i, 0, taken, to);
}

static uint32_t PeekMessage(uint8_t *a) {
  Msg m;
  bool take = W(0) & 1;
  do
    if (!next_of(&m, take, W(6), W(4), W(2))) {
      idle(10);
      return 0;
    }
  while (take && swallowed(&m));
  quitting &= !take || m.msg != WM_QUIT;
  hand_over(D(8), &m, take);
  return 1;
}

static uint32_t GetMessage(uint8_t *a) {
  Msg m;
  do
    while (!next_of(&m, true, W(4), W(2), W(0)))
      idle(1000);
  while (swallowed(&m));
  quitting &= m.msg != WM_QUIT;
  hand_over(D(6), &m, true);
  return m.msg != WM_QUIT;
}

static uint32_t add_hook(int kind, uint32_t proc) {
  for (int i = 0; i < MAXHOOK; i++)
    if (!hooks[i].proc) {
      hooks[i] = (Hook){proc, kind};
      return HOOK | i;
    }
  return 0;
}

static uint32_t SetWindowsHook(uint8_t *a) { return add_hook(I(4), D(0)); }
static uint32_t SetWindowsHookEx(uint8_t *a) { return add_hook(I(8), D(4)); }

static int hook_number(uint32_t h) {
  return (h & ~255u) == HOOK && (h & 255) < MAXHOOK && hooks[h & 255].proc
             ? (int)(h & 255)
             : -1;
}

static uint32_t UnhookWindowsHook(uint8_t *a) {
  for (int i = MAXHOOK; i--;)
    if (hooks[i].proc == D(0) && hooks[i].kind == I(4)) {
      hooks[i].proc = 0;
      return 1;
    }
  return 0;
}

static uint32_t UnhookWindowsHookEx(uint8_t *a) {
  int i = hook_number(D(0));
  if (i >= 0)
    hooks[i].proc = 0;
  return i >= 0;
}

static uint32_t next_hook(uint32_t h, int code, uint16_t wp, uint32_t lp) {
  int i = hook_number(h);
  if (i >= 0)
    i = hook_before(i, hooks[i].kind);
  return i < 0 ? 0 : call_hook(i, code, wp, lp);
}

static uint32_t CallNextHookEx(uint8_t *a) {
  return next_hook(D(8), I(6), W(4), D(0));
}

static uint32_t DefHookProc(uint8_t *a) {
  return P(0) ? next_hook(get32(P(0)), I(10), W(8), D(4)) : 0;
}

static uint32_t SetMessageQueue(uint8_t *a) {
  (void)a;
  return 1;
}

static uint32_t GetWindowTask(uint8_t *a) {
  return window(W(0)) ? current_task() : 0;
}

static uint32_t ExcludeUpdateRgn(uint8_t *a) {
  (void)a;
  return 2;
}

static uint32_t GetMenuCheckMarkDimensions(uint8_t *a) {
  (void)a;
  return 8 << 16 | 8;
}

static uint32_t TranslateMessage(uint8_t *a) {
  uint8_t *m = P(0);
  if (get16(m + 2) != WM_KEYDOWN || !typed)
    return 0;
  post(get16(m), WM_CHAR, typed, get32(m + 6), 0);
  typed = 0;
  return 1;
}

static uint32_t DispatchMessage(uint8_t *a) {
  uint8_t *m = P(0);
  if (get16(m + 2) == WM_TIMER && get32(m + 6)) {
    uint32_t now = SDL_GetTicks();
    uint16_t arg[] = {get16(m), WM_TIMER, get16(m + 4), now >> 16, now};
    return call16(get32(m + 6), 5, arg);
  }
  return send(get16(m), get16(m + 2), get16(m + 4), get32(m + 6));
}

static uint32_t SendMessage(uint8_t *a) { return send(W(8), W(6), W(4), D(0)); }
static uint32_t PostMessage(uint8_t *a) {
  post(W(8), W(6), W(4), D(0), 0);
  return 1;
}
static uint32_t PostAppMessage(uint8_t *a) {
  post(0, W(6), W(4), D(0), 0);
  return 1;
}

static uint32_t CallWindowProc(uint8_t *a) {
  uint16_t arg[] = {W(8), W(6), W(4), W(2), W(0)};
  return D(10) ? call16(D(10), 5, arg) : 0;
}

static Timer *find_timer(uint16_t h, uint16_t id) {
  for (Timer *t = timers; t < timers + MAXTIMER; t++)
    if (t->interval && t->hwnd == h && t->id == id)
      return t;
  return NULL;
}

static uint32_t SetTimer(uint8_t *a) {
  uint16_t h = W(8), id = W(6);
  Timer *t = find_timer(h, id);
  for (int i = 0; !t && i < MAXTIMER; i++)
    if (!timers[i].interval) {
      t = &timers[i];
      if (!h)
        id = i + 1;
    }
  if (!t)
    return 0;
  *t = (Timer){h, id, D(0), SDL_max(W(4), 10), SDL_GetTicks() + W(4)};
  return id ? id : 1;
}

static uint32_t KillTimer(uint8_t *a) {
  Timer *t = find_timer(W(2), W(0));
  if (t)
    t->interval = 0;
  return !!t;
}

Class *find_class(const char *name) {
  for (int i = 0; name && i < nclasses; i++)
    if (!strcasecmp(classes[i].name, name))
      return &classes[i];
  return NULL;
}

static const char *class_text(uint32_t name) {
  static char number[8];
  if (name >> 16 || !name)
    return far(name);
  SDL_snprintf(number, sizeof(number), "#%d", name);
  return number;
}

Class *class_at(uint32_t name) {
  return name > 0xc000 && name <= 0xc000u + nclasses
             ? &classes[name - 0xc001]
             : find_class(class_text(name));
}

Class *new_class(const char *name, uint32_t proc, uint16_t style) {
  if (nclasses == MAXCLASS)
    fatal("%s has too many window classes", program);
  Class *k = &classes[nclasses++];
  *k = (Class){.proc = proc, .style = style};
  SDL_strlcpy(k->name, name, sizeof(k->name));
  return k;
}

static uint32_t RegisterClass(uint8_t *a) {
  uint8_t *c = P(0);
  const char *name = class_text(get32(c + 22));
  controls_init();
  if (!name || find_class(name))
    return 0;
  Class *k = new_class(name, get32(c + 2), get16(c));
  k->extra = SDL_clamp((int16_t)get16(c + 8), 0, 256);
  k->icon = get16(c + 12);
  k->cursor = get16(c + 14);
  k->brush = get16(c + 16);
  k->menu = get32(c + 18);
  k->instance = get16(c + 10);
  return 0xc000 + nclasses;
}

uint32_t push_text(const char *s, int room) {
  int n = SDL_max((int)strlen(s) + 1, room);
  regs.sp = (regs.sp - ((n + 1) & ~1)) & 0xffff;
  char *p = (char *)linear(regs.ss) + regs.sp;
  memset(p, 0, n);
  strcpy(p, s);
  return regs.ss << 16 | regs.sp;
}

void pop_text(int room) { regs.sp = (regs.sp + ((room + 1) & ~1)) & 0xffff; }

static void main_size(int cx, int cy) {
  Rect16 in;
  frame_size(wins[mainwin].style, false, &in);
  cx -= in.left + in.right, cy -= in.top + in.bottom;
  if (display_h >= 400 && cx > 16 && cy > 16) {
    SDL_SetWindowSize(sdlwin, cx * scale, cy * scale);
    SDL_SyncWindow(sdlwin);
    resized();
  }
}

static bool titled(const Window *w) {
  return (w->style & WS_CAPTION) == WS_CAPTION && !w->dialog;
}

static void promote(uint16_t h) {
  Window *w = window(h), *m = window(mainwin);
  Rect16 in;
  if (!w || h == mainwin)
    return;
  uint16_t old = mainwin;
  mainwin = h;
  if (m) {
    frame_size(m->style, has_bar(m), &in);
    m->r = (Rect16){0, 0, m->r.right + in.left + in.right,
                    m->r.bottom + in.top + in.bottom - (has_bar(m) ? BAR : 0)};
    frames(old);
  }
  frames(h);
  SDL_SetWindowTitle(sdlwin, w->text);
  int cx = w->r.right - w->r.left, cy = w->r.bottom - w->r.top;
  main_size(cx, cy);
  if (mainwin == h && window(h))
    moved(h, (Rect16){0, 0, screen_w, screen_h});
  expose((Rect16){0, 0, screen_w, screen_h});
}

static uint16_t guest;
static int guest_w, guest_h;

static void make_room(uint16_t h) {
  Rect16 r = wins[h].r;
  int w = SDL_min(r.right - r.left, display_w),
      t = SDL_min(r.bottom - r.top, display_h);
  if (guest || display_h < 400 || (w <= screen_w && t <= screen_h))
    return;
  guest = h, guest_w = screen_w, guest_h = screen_h;
  SDL_SetWindowSize(sdlwin, SDL_max(w, screen_w) * scale,
                    SDL_max(t, screen_h) * scale);
  SDL_SyncWindow(sdlwin);
  resized();
  if (window(h))
    moved(h, shift(r, SDL_min(0, screen_w - r.right),
                   SDL_min(0, screen_h - r.bottom)));
}

static void guest_left(uint16_t h) {
  if (h != guest || !guest)
    return;
  guest = 0;
  if (sdlwin && window(mainwin)) {
    SDL_SetWindowSize(sdlwin, guest_w * scale, guest_h * scale);
    SDL_SyncWindow(sdlwin);
    resized();
  }
}

static uint16_t heir(uint16_t from) {
  uint16_t best = 0;
  int most = -1;
  for (int i = 1; i < MAXWIN; i++) {
    const Window *w = &wins[i];
    if (!w->used || i == from || child(w) || w->class->popup || !w->visible)
      continue;
    int area = (w->r.right - w->r.left) * (w->r.bottom - w->r.top) / 4 +
               (titled(w) ? 1 << 24 : 0);
    if (area > most)
      most = area, best = i;
  }
  return best;
}

void destroy(uint16_t h) {
  Window *w = window(h);
  if (!w)
    return;
  Rect16 r = whole(h);
  bool seen = shown(h);
  w->visible = false;
  send(h, WM_DESTROY, 0, 0);
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].parent == h)
      destroy(i);
  send(h, WM_NCDESTROY, 0, 0);
  for (Timer *t = timers; t < timers + MAXTIMER; t++)
    if (t->hwnd == h)
      t->interval = 0;
  for (int i = 0; i < qlen; i++)
    if (queue[(qhead + i) % QUEUE].hwnd == h)
      queue[(qhead + i) % QUEUE] = (Msg){0};
  if (focus == h)
    focus = 0;
  if (active == h)
    active = 0;
  if (capture == h)
    capture = 0;
  if (w->dc)
    gdi_release(w->dc);
  for (int i = 0; i < w->count; i++)
    free(w->items[i].text);
  free(w->items);
  free(w->text);
  free(w->extra);
  *w = (Window){0};
  if (h == mainwin && heir(h)) {
    promote(heir(h));
  } else if (h == mainwin) {
    SDL_DestroyWindow(sdlwin);
    sdlwin = NULL;
    mainwin = 0;
  } else if (seen) {
    expose(r);
  }
  guest_left(h);
}

uint16_t create(Class *c, const char *title, uint32_t style, Rect16 r,
                uint16_t parent, uint16_t id, uint16_t instance,
                const uint8_t *a) {
  int h, cx = r.right - r.left, cy = r.bottom - r.top;
  static int next = 1;
  if (next > MAXWIN - 1 || (next > MAXWIN / 2 && !(style & WS_CHILD)))
    next = 1;
  for (h = next; h < MAXWIN && wins[h].used; h++)
    ;
  if (h == MAXWIN)
    for (h = 1; h < MAXWIN && wins[h].used; h++)
      ;
  next = h + 1;
  if (!c || h == MAXWIN || (style & WS_CHILD && !window(parent)))
    return 0;
  wins[h] = (Window){.used = true,
                     .class = c,
                     .style = style,
                     .proc = c->proc,
                     .parent = parent,
                     .z = ++zorder,
                     .r = r,
                     .sel = -1,
                     .caret = 0,
                     .limit = 32000};
  Window *w = &wins[h];
  w->disabled = style & WS_DISABLED;
  w->text = strdup(title ? title : "");
  w->instance = instance;
  w->nextra = SDL_max(c->extra, 32);
  w->extra = calloc(1, w->nextra);
  if (!w->text || !w->extra)
    fatal("out of memory");
  if (style & WS_CHILD)
    w->id = id;
  else
    w->menu = id ? id : c->menu ? load_menu(c->instance, c->menu) : 0;
  if (!mainwin && !(style & WS_CHILD)) {
    Rect16 in;
    frame_size(style, false, &in);
    cx = SDL_max(cx - in.left - in.right, 1),
    cy = SDL_max(cy - in.top - in.bottom, 1);
    if (display_h < 400)
      cx = screen_w;
    sdlwin =
        SDL_CreateWindow(title ? title : "", cx * scale, cy * scale,
                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!sdlwin)
      fatal("%s", SDL_GetError());
    int pw, ph;
    SDL_GetWindowSizeInPixels(sdlwin, &pw, &ph);
    gdi_screen(pw / scale, ph / scale);
    w->r = (Rect16){0, 0, screen_w, screen_h};
    cx = screen_w, cy = screen_h;
    mainwin = h;
  }
  frames(h);
  regs.sp = (regs.sp - 38) & 0xffff;
  uint32_t cs = regs.ss << 16 | regs.sp;
  uint8_t *p = linear(regs.ss) + regs.sp;
  memset(p, 0, 38);
  if (a) {
    put32(p, D(0));
    put16(p + 6, W(6));
    put32(p + 22, D(22));
    put32(p + 26, D(26));
  }
  put16(p + 4, instance);
  put16(p + 8, parent);
  put16(p + 10, cy);
  put16(p + 12, cx);
  put16(p + 14, w->r.top);
  put16(p + 16, w->r.left);
  put32(p + 18, style);
  send(h, WM_NCCREATE, 0, cs);
  uint32_t result = send(h, WM_CREATE, 0, cs);
  regs.sp = (regs.sp + 38) & 0xffff;
  if ((result & 0xffff) == 0xffff) {
    destroy(h);
    return 0;
  }
  Rect16 in = inside(h);
  bool early = style & (WS_CHILD | WS_POPUP);
  if (window(h) && early)
    send(h, WM_SIZE, 0, (uint16_t)in.right | in.bottom << 16);
  if (window(h) && early)
    send(h, WM_MOVE, 0,
         (uint16_t)(w->r.left + w->in.left) | (uint32_t)(w->r.top + w->in.top)
                                                  << 16);
  if (style & WS_VISIBLE && window(h)) {
    if (style & WS_CHILD) {
      w->visible = true;
      invalidate(h, NULL, true);
    } else {
      show(h, true);
    }
  }
  return window(h) ? h : 0;
}

static uint32_t CreateWindow(uint8_t *a) {
  int x = I(16), y = I(14), cx = I(12), cy = I(10);
  uint32_t style = D(18);
  controls_init();
  Class *c = class_at(D(26));
  if (!(style & WS_CHILD)) {
    if (cx == INT16_MIN || cx <= 0)
      cx = mainwin ? screen_w * 3 / 4 : screen_w;
    if (cy == INT16_MIN || cy <= 0)
      cy = mainwin ? screen_h * 3 / 4 : screen_h;
    if (x == INT16_MIN)
      x = y = mainwin ? 16 : 0;
    if (y == INT16_MIN)
      y = x;
  }
  return create(c, P(22), style, (Rect16){x, y, x + cx, y + cy}, W(8), W(6),
                W(4), a);
}

static uint32_t CreateWindowEx(uint8_t *a) { return CreateWindow(a); }

void raise(uint16_t h) {
  if (!window(h) || h == mainwin)
    return;
  wins[h].z = ++zorder;
  if (wins[h].visible)
    expose(whole(h));
}

void set_focus(uint16_t h) {
  if (window(h) && shown(h))
    activate(top_of(h));
  uint16_t old = focus;
  if (old == h)
    return;
  focus = h;
  if (window(old))
    send(old, WM_KILLFOCUS, h, 0);
  if (window(h) && focus == h)
    send(h, WM_SETFOCUS, old, 0);
  if (window(h) && focus == h && child(&wins[h])) {
    Rect16 r = whole(h);
    pan(top_of(h),
        r.right > screen_w - 4 ? screen_w - 4 - r.right
        : r.left < 4           ? 4 - r.left
                               : 0,
        r.bottom > screen_h - 4 ? screen_h - 4 - r.bottom
        : r.top < 4             ? 4 - r.top
                                : 0);
  }
}

void show(uint16_t h, bool on) {
  Window *w = window(h);
  if (!w || on == w->visible)
    return;
  send(h, WM_SHOWWINDOW, on, 0);
  Rect16 r = whole(h), in = inside(h);
  bool seen = shown(h);
  w->visible = on;
  if (!on) {
    if (seen)
      expose(r);
    if (focus == h)
      set_focus(window(w->parent) ? w->parent : 0);
    if (h == mainwin && heir(h))
      promote(heir(h));
    guest_left(h);
    return;
  }
  const Window *m = window(mainwin);
  if (!child(w) && h != mainwin && m && !w->class->popup &&
      (titled(w) ? !m->visible || !titled(m)
                 : !m->visible && display_h >= 400 && !titled(m)))
    promote(h);
  if (!child(w) && h != mainwin && m && !w->class->popup)
    make_room(h);
  if (!child(w)) {
    if (h != mainwin)
      w->z = ++zorder;
    if (!w->disabled && !w->class->popup) {
      activate(h);
      if (!w->dialog)
        set_focus(h);
    }
  }
  if (h == mainwin)
    post(h, 0, 0, 0, 0);
  send(h, WM_SIZE, 0, (uint16_t)in.right | in.bottom << 16);
  send(h, WM_MOVE, 0,
       (uint16_t)(w->r.left + w->in.left) | (uint32_t)(w->r.top + w->in.top)
                                                << 16);
  expose(whole(h));
}

void zoom(uint16_t h, bool on) {
  Window *w = window(h);
  if (!w || h == mainwin || w->zoomed == on)
    return;
  Rect16 all = child(w) && window(w->parent)
                   ? inside(w->parent)
                   : (Rect16){0, 0, screen_w, screen_h};
  int edge = w->in.left;
  w->zoomed = on;
  if (on)
    w->normal = w->r;
  moved(h, on ? (Rect16){-edge, -edge, all.right + edge, all.bottom + edge}
              : w->normal);
}

static uint32_t ShowWindow(uint8_t *a) {
  Window *w = window(W(2));
  bool was = w && w->visible;
  if (W(0) == 3)
    zoom(W(2), true);
  else if (W(0) == 1 || W(0) == 9)
    zoom(W(2), false);
  show(W(2), W(0) != 0);
  return was;
}

static uint32_t UpdateWindow(uint8_t *a) {
  Window *w = window(W(0));
  if (w && !empty(w->update) && shown(W(0)))
    send(W(0), WM_PAINT, 0, 0);
  return 1;
}

uint16_t begin_paint(uint16_t h, Rect16 *u, bool *erase) {
  Window *w = window(h);
  uint16_t dc;
  *u = w->update;
  *erase = w->erase;
  w->update = (Rect16){0};
  w->erase = false;
  if (w->dc)
    gdi_limit(dc = w->dc, u);
  else
    dc = gdi_window_dc(h, u);
  if (*erase)
    *erase = !(send(h, WM_ERASEBKGND, dc, 0) & 0xffff);
  return dc;
}

void end_paint(uint16_t h, uint16_t dc) {
  Window *w = window(h);
  if (w && w->dc == dc)
    gdi_limit(dc, NULL);
  else
    gdi_release(dc);
}

static uint32_t BeginPaint(uint8_t *a) {
  uint8_t *p = P(0);
  Rect16 u;
  bool erase;
  if (!window(W(4)))
    return 0;
  uint16_t dc = begin_paint(W(4), &u, &erase);
  memset(p, 0, 32);
  put16(p, dc);
  put16(p + 2, erase);
  memcpy(p + 4, &u, sizeof(u));
  return dc;
}

static uint32_t EndPaint(uint8_t *a) {
  end_paint(W(4), get16(P(0)));
  return 1;
}

static uint32_t GetDC(uint8_t *a) {
  Window *w = window(W(0));
  if (w && w->class->style & 0x20 && !w->dc)
    w->dc = gdi_window_dc(W(0), NULL);
  return w && w->dc ? w->dc : gdi_window_dc(w ? W(0) : 0, NULL);
}

static uint32_t GetWindowDC(uint8_t *a) {
  return gdi_window_dc(window(W(0)) ? W(0) | 0x8000 : 0, NULL);
}

static uint32_t ReleaseDC(uint8_t *a) {
  Window *w = window(W(2));
  if (!w || w->dc != W(0))
    gdi_release(W(0));
  return 1;
}

static uint32_t InvalidateRect(uint8_t *a) {
  invalidate(W(6), P(2), W(0));
  return 1;
}

static uint32_t ValidateRect(uint8_t *a) {
  Window *w = window(W(4));
  if (w && !P(0))
    w->update = (Rect16){0}, w->erase = false;
  return 1;
}

static uint32_t GetUpdateRect(uint8_t *a) {
  Window *w = window(W(6));
  if (w && P(2))
    *(Rect16 *)P(2) = w->update;
  return w && !empty(w->update);
}

void set_text(uint16_t h, const char *s) {
  Window *w = window(h);
  if (!w)
    return;
  char *copy = strdup(s ? s : "");
  free(w->text);
  w->text = copy;
  if (h == mainwin)
    SDL_SetWindowTitle(sdlwin, copy);
  w->frame = true;
}

uint32_t def_proc(uint16_t h, uint16_t msg, uint16_t wp, uint32_t lp) {
  Window *w = window(h);
  char *out;
  if (!w)
    return 0;
  switch (msg) {
  case WM_NCCREATE:
  case WM_QUERYENDSESSION:
  case WM_NCHITTEST:
    return 1;
  case WM_CLOSE:
    destroy(h);
    break;
  case WM_PAINT: {
    Rect16 u;
    bool erase;
    end_paint(h, begin_paint(h, &u, &erase));
    break;
  }
  case WM_ERASEBKGND:
    if (!w->class->brush)
      return 0;
    gdi_fill(wp, inside(h), w->class->brush);
    return 1;
  case WM_SETTEXT:
    set_text(h, far(lp));
    return 1;
  case WM_GETTEXTLENGTH:
    return strlen(w->text);
  case WM_GETTEXT:
    out = far(lp);
    return out && wp ? SDL_min(SDL_strlcpy(out, w->text, wp), wp - 1u) : 0;
  case WM_SYSCOMMAND:
    if ((wp & 0xfff0) == 0xf060)
      send(h, WM_CLOSE, 0, 0);
    else if ((wp & 0xfff0) == 0xf100)
      bar_key(h, lp);
    break;
  case 0xa1:
    frame_click(h, (int16_t)lp, (int16_t)(lp >> 16));
    break;
  case WM_CTLCOLOR:
    gdi_ink(wp, INK, (lp >> 16) > 2 && w->dialog ? GRAY : PAPER, true);
    return gdi_color((lp >> 16) > 2 && w->dialog ? GRAY : PAPER);
  }
  return 0;
}

static uint32_t DefWindowProc(uint8_t *a) {
  return def_proc(W(8), W(6), W(4), D(0));
}

static Rect16 onscreen(uint16_t h, Rect16 r) {
  int16_t w = r.right - r.left, t = r.bottom - r.top;
  if (h == mainwin || child(&wins[h]) || w <= 0 || t <= 0)
    return r;
  return shift(
      r,
      SDL_clamp(r.left, SDL_min(0, screen_w - w), SDL_max(0, screen_w - w)) -
          r.left,
      SDL_clamp(r.top, SDL_min(0, screen_h - t), SDL_max(0, screen_h - t)) -
          r.top);
}

static uint32_t MoveWindow(uint8_t *a) {
  Window *w = window(W(10));
  if (w && W(10) == mainwin)
    main_size(I(4), I(2));
  else if (w)
    moved(W(10),
          onscreen(W(10), (Rect16){I(8), I(6), I(8) + I(4), I(6) + I(2)}));
  return !!w;
}

static uint32_t SetWindowPos(uint8_t *a) {
  uint16_t h = W(12), flags = W(0);
  Window *w = window(h);
  if (!w)
    return 0;
  if (h == mainwin) {
    if (!(flags & 1))
      main_size(I(4), I(2));
    if (flags & 0xc0)
      show(h, flags & 0x40);
    else
      SDL_RaiseWindow(sdlwin);
    return 1;
  }
  Rect16 r = w->r;
  int cx = flags & 1 ? r.right - r.left : I(4),
      cy = flags & 1 ? r.bottom - r.top : I(2);
  int x = flags & 2 ? r.left : I(8), y = flags & 2 ? r.top : I(6);
  if (!(flags & 4) && !W(10))
    w->z = ++zorder;
  if ((flags & 3) != 3)
    moved(h, onscreen(h, (Rect16){x, y, x + cx, y + cy}));
  if (flags & 0xc0)
    show(h, flags & 0x40);
  return 1;
}

static uint32_t BeginDeferWindowPos(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t DeferWindowPos(uint8_t *a) {
  SetWindowPos(a);
  return 1;
}
static uint32_t EndDeferWindowPos(uint8_t *a) {
  (void)a;
  return 1;
}

static uint32_t GetClientRect(uint8_t *a) {
  Rect16 *r = P(0);
  *r = window(W(4)) ? inside(W(4)) : (Rect16){0, 0, screen_w, screen_h};
  return 1;
}

static uint32_t GetWindowRect(uint8_t *a) {
  Rect16 *r = P(0);
  *r = window(W(4)) ? whole(W(4)) : (Rect16){0, 0, screen_w, screen_h};
  return 1;
}

static uint32_t AdjustWindowRect(uint8_t *a) {
  Rect16 *r = P(6), in;
  frame_size(D(2), W(0), &in);
  *r = (Rect16){r->left - in.left, r->top - in.top, r->right + in.right,
                r->bottom + in.bottom};
  return 1;
}

static uint32_t AdjustWindowRectEx(uint8_t *a) {
  uint8_t b[10];
  memcpy(b, a + 4, 10);
  return AdjustWindowRect(b);
}

static uint32_t points(uint8_t *a, int sign) {
  int16_t *p = P(0);
  Rect16 r = window(W(4)) ? place(W(4)) : (Rect16){0};
  p[0] += sign * r.left, p[1] += sign * r.top;
  return 1;
}

static uint32_t ClientToScreen(uint8_t *a) { return points(a, 1); }
static uint32_t ScreenToClient(uint8_t *a) { return points(a, -1); }

static uint32_t MapWindowPoints(uint8_t *a) {
  int16_t *p = P(2);
  Rect16 f = window(W(8)) ? place(W(8)) : (Rect16){0},
         t = window(W(6)) ? place(W(6)) : (Rect16){0};
  for (int i = 0; i < W(0); i++)
    p[i * 2] += f.left - t.left, p[i * 2 + 1] += f.top - t.top;
  return 1;
}

static uint32_t SetWindowText(uint8_t *a) {
  return send(W(4), WM_SETTEXT, 0, D(0));
}
static uint32_t GetWindowText(uint8_t *a) {
  return send(W(6), WM_GETTEXT, W(0), D(2));
}
static uint32_t GetWindowTextLength(uint8_t *a) {
  return send(W(0), WM_GETTEXTLENGTH, 0, 0);
}
static uint32_t SetFocus(uint8_t *a) {
  uint16_t old = focus;
  set_focus(W(0));
  return old;
}
static uint32_t GetFocus(uint8_t *a) {
  (void)a;
  return focus;
}
static uint32_t SetCapture(uint8_t *a) {
  uint16_t old = capture;
  capture = W(0);
  return old;
}
static uint32_t ReleaseCapture(uint8_t *a) {
  (void)a;
  capture = 0;
  return 1;
}
static uint32_t GetCapture(uint8_t *a) {
  (void)a;
  return capture;
}
static uint32_t IsWindow(uint8_t *a) { return !!window(W(0)); }
static uint32_t IsWindowVisible(uint8_t *a) {
  return window(W(0)) && shown(W(0));
}
static uint32_t IsWindowEnabled(uint8_t *a) {
  return window(W(0)) && !wins[W(0)].disabled;
}
static uint32_t GetParent(uint8_t *a) {
  return window(W(0)) ? wins[W(0)].parent : 0;
}
static uint32_t GetDesktopWindow(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t IsChild(uint8_t *a) {
  Window *w = window(W(0));
  while (w && child(w) && w->parent != W(2))
    w = window(w->parent);
  return w && child(w);
}

void enable(uint16_t h, bool on) {
  Window *w = window(h);
  if (!w || w->disabled == !on)
    return;
  w->disabled = !on;
  w->style = on ? w->style & ~WS_DISABLED : w->style | WS_DISABLED;
  send(h, WM_ENABLE, on, 0);
}

static uint32_t EnableWindow(uint8_t *a) {
  Window *w = window(W(2));
  bool was = w && w->disabled;
  enable(W(2), W(0));
  return was;
}

static uint32_t BringWindowToTop(uint8_t *a) {
  if (W(0) == mainwin)
    SDL_RaiseWindow(sdlwin);
  else
    raise(W(0));
  return 1;
}

static uint32_t topmost(void) {
  int best = 0;
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && wins[i].visible && !child(&wins[i]) &&
        !wins[i].disabled && (!best || wins[i].z > wins[best].z))
      best = i;
  return best;
}

static uint32_t GetActiveWindow(uint8_t *a) {
  (void)a;
  return window(active) ? active : topmost();
}

static uint32_t SetActiveWindow(uint8_t *a) {
  uint16_t old = window(active) ? active : topmost();
  raise(W(0));
  activate(W(0));
  return old;
}

static uint32_t GetWindow(uint8_t *a) {
  uint16_t h = W(2), best = 0;
  Window *w = window(h);
  int kind = W(0);
  if (!w)
    return 0;
  if (kind == 4)
    return child(w) ? 0 : w->parent;
  if (kind == 5) {
    for (int i = 1; i < MAXWIN && !best; i++)
      if (wins[i].used && child(&wins[i]) && wins[i].parent == h)
        best = i;
    return best;
  }
  for (int i = 1; i < MAXWIN; i++) {
    if (!wins[i].used || wins[i].parent != w->parent ||
        child(&wins[i]) != child(w))
      continue;
    if ((kind == 0 && !best) || kind == 1 || (kind == 2 && i > h && !best) ||
        (kind == 3 && i < h))
      best = i;
  }
  return best;
}

static uint32_t GetTopWindow(uint8_t *a) {
  uint8_t b[4];
  put16(b, 5), put16(b + 2, W(0));
  return GetWindow(b);
}

static uint32_t GetNextWindow(uint8_t *a) { return GetWindow(a); }

static uint32_t WindowFromPoint(uint8_t *a) { return hit(I(0), I(2)); }

static uint32_t ChildWindowFromPoint(uint8_t *a) {
  uint16_t h = W(4);
  if (!window(h) || !in_rect(inside(h), I(0), I(2)))
    return 0;
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && child(&wins[i]) && wins[i].parent == h &&
        in_rect(wins[i].r, I(0), I(2)))
      return i;
  return h;
}

static uint32_t DestroyWindow(uint8_t *a) {
  destroy(W(0));
  return 1;
}

static uint32_t PostQuitMessage(uint8_t *a) {
  quitting = true;
  quitcode = W(0);
  return 0;
}

static uint32_t MessageBox(uint8_t *a) {
  controls_init();
  return message_box(W(10), P(6), P(2), W(0));
}

static uint32_t long_at(uint8_t *a, int index, uint32_t value, bool set,
                        bool wide) {
  Window *w = window(W(0));
  uint32_t old = 0;
  if (!w)
    return 0;
  if (index >= 0) {
    if (index + (wide ? 4 : 2) > w->nextra)
      return 0;
    if (w->dialog && index == 4 && wide) {
      old = w->dlgproc;
      if (set)
        w->dlgproc = value;
      return old;
    }
    old = wide ? get32(w->extra + index) : get16(w->extra + index);
    if (set && wide)
      put32(w->extra + index, value);
    else if (set)
      put16(w->extra + index, value);
    return old;
  }
  switch (index) {
  case -4:
    old = w->proc;
    if (set)
      w->proc = value;
    break;
  case -6:
    old = w->instance;
    break;
  case -8:
    old = w->parent;
    if (set)
      w->parent = value;
    break;
  case -12:
    old = w->id;
    if (set)
      w->id = value;
    break;
  case -16:
    old = (w->style & ~WS_VISIBLE) | (w->visible ? WS_VISIBLE : 0);
    if (set) {
      w->style = value;
      frames(W(0));
    }
    break;
  }
  return old;
}

static uint32_t GetWindowWord(uint8_t *a) {
  uint8_t b[2];
  put16(b, W(2));
  return long_at(b, I(0), 0, false, false) & 0xffff;
}
static uint32_t SetWindowWord(uint8_t *a) {
  uint8_t b[2];
  put16(b, W(4));
  return long_at(b, I(2), W(0), true, false) & 0xffff;
}
static uint32_t GetWindowLong(uint8_t *a) {
  uint8_t b[2];
  put16(b, W(2));
  return long_at(b, I(0), 0, false, true);
}
static uint32_t SetWindowLong(uint8_t *a) {
  uint8_t b[2];
  put16(b, W(6));
  return long_at(b, I(4), D(0), true, true);
}

static uint16_t *class_word(uint16_t h, int index) {
  Window *w = window(h);
  return !w             ? NULL
         : index == -10 ? &w->class->brush
         : index == -12 ? &w->class->cursor
         : index == -14 ? &w->class->icon
         : index == -26 ? &w->class->style
                        : NULL;
}

static uint32_t GetClassWord(uint8_t *a) {
  const Window *w = window(W(2));
  uint16_t *p = class_word(W(2), I(0));
  return p                  ? *p
         : w && I(0) == -18 ? w->class->extra
         : w && I(0) == -16 ? w->class->instance
         : w && I(0) == -32 ? 0xc001 + (w->class - classes)
                            : 0;
}

static uint32_t SetClassWord(uint8_t *a) {
  uint16_t *p = class_word(W(4), I(2)), old = p ? *p : 0;
  if (p)
    *p = W(0);
  return old;
}

static uint32_t GetClassLong(uint8_t *a) {
  Window *w = window(W(2));
  return w && I(0) == -24 ? w->class->proc : 0;
}

static uint32_t SetClassLong(uint8_t *a) {
  Window *w = window(W(6));
  uint32_t old = w && I(4) == -24 ? w->class->proc : 0;
  if (old)
    w->class->proc = D(0);
  return old;
}

static uint32_t GetClassName(uint8_t *a) {
  Window *w = window(W(6));
  return w && I(0) > 0
             ? SDL_min((int)SDL_strlcpy(P(2), w->class->name, I(0)), I(0) - 1)
             : 0;
}

static uint32_t SetParent(uint8_t *a) {
  Window *w = window(W(2));
  uint16_t old = w ? w->parent : 0;
  if (w) {
    expose(whole(W(2)));
    w->parent = W(0);
    expose(whole(W(2)));
  }
  return old;
}

static uint32_t ScrollWindow(uint8_t *a) {
  uint16_t h = W(12);
  Rect16 all = inside(h), *part = P(4), *cut = P(0),
         r = part ? both(*part, all) : all;
  int dx = I(10), dy = I(8);
  if (!window(h))
    return 0;
  if (cut)
    r = both(r, *cut);
  Rect16 to = both(shift(r, dx, dy), r);
  if (!empty(wins[h].update) || empty(to)) {
    invalidate(h, &r, true);
  } else {
    uint16_t dc = gdi_window_dc(h, NULL);
    blit(dc, to.left, to.top, to.right - to.left, to.bottom - to.top, dc,
         to.left - dx, to.top - dy, 0xcc0020);
    gdi_release(dc);
    if (dy)
      invalidate(h,
                 &(Rect16){r.left, dy > 0 ? r.top : to.bottom, r.right,
                           dy > 0 ? to.top : r.bottom},
                 true);
    if (dx)
      invalidate(h,
                 &(Rect16){dx > 0 ? r.left : to.right, r.top,
                           dx > 0 ? to.left : r.right, r.bottom},
                 true);
  }
  for (int i = 1; i < MAXWIN && !part; i++)
    if (wins[i].used && child(&wins[i]) && wins[i].parent == h)
      moved(i, shift(wins[i].r, dx, dy));
  return 1;
}

static int *scroll_part(uint16_t h, int bar, int which) {
  Window *w = window(h);
  int k = bar == 0 ? 0 : 1;
  return !w           ? NULL
         : which == 0 ? &w->pos[k]
         : which == 1 ? &w->min[k]
                      : &w->max[k];
}

static void scroll_changed(uint16_t h, int bar) {
  if (bar == 2)
    invalidate(h, NULL, false);
  else
    wins[h].frame = true;
}

static uint32_t SetScrollPos(uint8_t *a) {
  Window *w = window(W(6));
  int *p = scroll_part(W(6), W(4), 0), old = p ? *p : 0, k = W(4) ? 1 : 0;
  if (!w)
    return 0;
  *p = SDL_clamp(I(2), w->min[k], SDL_max(w->min[k], w->max[k]));
  if (*p != old && W(0))
    scroll_changed(W(6), W(4));
  return old;
}

static uint32_t GetScrollPos(uint8_t *a) {
  int *p = scroll_part(W(2), W(0), 0);
  return p ? *p : 0;
}

static uint32_t SetScrollRange(uint8_t *a) {
  Window *w = window(W(8));
  int k = W(6) ? 1 : 0;
  if (!w)
    return 0;
  w->min[k] = I(4), w->max[k] = I(2);
  w->pos[k] = SDL_clamp(w->pos[k], w->min[k], SDL_max(w->min[k], w->max[k]));
  if (W(6) != 2) {
    uint32_t bit = W(6) ? WS_VSCROLL : WS_HSCROLL, was = w->style;
    w->style = w->min[k] == w->max[k] ? w->style & ~bit : w->style | bit;
    if (was != w->style) {
      frames(W(8));
      Rect16 in = inside(W(8));
      if (w->visible) {
        send(W(8), WM_SIZE, 0, (uint16_t)in.right | in.bottom << 16);
        expose(whole(W(8)));
      }
    }
  }
  scroll_changed(W(8), W(6));
  return 1;
}

static uint32_t GetScrollRange(uint8_t *a) {
  Window *w = window(W(10));
  int k = W(8) ? 1 : 0;
  put16(P(4), w ? w->min[k] : 0);
  put16(P(0), w ? w->max[k] : 0);
  return 1;
}

static uint32_t GetCursorPos(uint8_t *a) {
  pump();
  int16_t *p = P(0);
  p[0] = mousex, p[1] = mousey;
  return 1;
}

static uint32_t SetCursorPos(uint8_t *a) {
  mousex = I(2), mousey = I(0);
  if (sdlwin)
    SDL_WarpMouseInWindow(sdlwin, mousex * scale, mousey * scale);
  return 1;
}

static uint32_t ShowCursor(uint8_t *a) {
  static int count;
  count += W(0) ? 1 : -1;
  if (count < 0)
    SDL_HideCursor();
  else
    SDL_ShowCursor();
  return count;
}

static uint32_t LoadCursor(uint8_t *a) {
  static const uint16_t ids[] = {32512, 32513, 32514, 32515};
  for (int i = 0; i < 4; i++)
    if (!W(4) && D(0) == ids[i])
      return i + 1;
  return W(4) ? 4 : 1;
}

static uint32_t SetCursor(uint8_t *a) {
  static const SDL_SystemCursor kinds[] = {
      SDL_SYSTEM_CURSOR_DEFAULT, SDL_SYSTEM_CURSOR_TEXT, SDL_SYSTEM_CURSOR_WAIT,
      SDL_SYSTEM_CURSOR_CROSSHAIR};
  static SDL_Cursor *made[4];
  static uint16_t now = 1;
  uint16_t old = now, h = W(0);
  if (h == now || h < 1 || h > 4)
    return old;
  if (!made[h - 1])
    made[h - 1] = SDL_CreateSystemCursor(kinds[h - 1]);
  SDL_SetCursor(made[h - 1]);
  now = h;
  return old;
}

static uint32_t key_state(uint8_t *a) {
  int vk = W(0) & 0xff;
  pump();
  if (vk == 1 || vk == 2)
    return buttons() & vk ? 0x8001 : 0;
  return keys_down[vk] ? 0x8001 : 0;
}

static uint32_t GetKeyState(uint8_t *a) { return key_state(a); }
static uint32_t GetAsyncKeyState(uint8_t *a) { return key_state(a); }

uint32_t system_color(int i) {
  static const uint32_t colors[] = {
      GRAY, TEAL,  TEAL, DARK,  PAPER, PAPER, INK,  INK, INK, PAPER, GRAY,
      GRAY, PAPER, TEAL, PAPER, GRAY,  DARK,  DARK, INK, INK, PAPER,
  };
  return i >= 0 && i < (int)SDL_arraysize(colors) ? colors[i] : PAPER;
}

static uint32_t GetSysColor(uint8_t *a) { return system_color(W(0)); }

static uint32_t GetSystemMetrics(uint8_t *a) {
  const Window *m = window(mainwin);
  bool small = m && titled(m) && m->visible;
  switch (W(0)) {
  case 0:
  case 16:
    return small ? screen_w : display_w;
  case 1:
    return small ? screen_h : display_h;
  case 17:
    return screen_h - CAPTION;
  case 2:
  case 3:
  case 9:
  case 10:
  case 20:
  case 21:
    return BAR;
  case 4:
    return CAPTION;
  case 15:
    return BAR;
  case 5:
  case 6:
  case 19:
    return 1;
  case 7:
  case 8:
  case 32:
  case 33:
    return 2;
  case 11:
  case 12:
  case 13:
  case 14:
    return 32;
  case 28:
  case 34:
    return 64;
  case 29:
  case 35:
    return 32;
  case 30:
  case 31:
    return BAR;
  case 36:
  case 37:
    return 4;
  case 38:
  case 39:
    return 72;
  }
  return 0;
}

static uint32_t MessageBeep(uint8_t *a) {
  (void)a;
  return 1;
}

static uint32_t InitApp(uint8_t *a) {
  SDL_Rect r = {0, 0, 640, 480};
  const SDL_DisplayMode *mode =
      SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
  (void)a;
  SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &r);
  if (mode)
    scale = SDL_max(1, SDL_min(r.w / 640, r.h / 400));
  display_w = r.w / scale, display_h = r.h / scale;
  gdi_screen(display_w, display_h);
  return 1;
}

static uint32_t SetRect(uint8_t *a) {
  *(Rect16 *)P(8) = (Rect16){I(6), I(4), I(2), I(0)};
  return 1;
}
static uint32_t SetRectEmpty(uint8_t *a) {
  *(Rect16 *)P(0) = (Rect16){0};
  return 1;
}
static uint32_t CopyRect(uint8_t *a) {
  *(Rect16 *)P(4) = *(Rect16 *)P(0);
  return 1;
}
static uint32_t IsRectEmpty(uint8_t *a) { return empty(*(Rect16 *)P(0)); }
static uint32_t EqualRect(uint8_t *a) { return !memcmp(P(0), P(4), 8); }
static uint32_t PtInRect(uint8_t *a) {
  return in_rect(*(Rect16 *)P(4), I(0), I(2));
}
static uint32_t OffsetRect(uint8_t *a) {
  Rect16 *r = P(4);
  *r = shift(*r, I(2), I(0));
  return 1;
}
static uint32_t InflateRect(uint8_t *a) {
  Rect16 *r = P(4);
  *r = (Rect16){r->left - I(2), r->top - I(0), r->right + I(2),
                r->bottom + I(0)};
  return 1;
}

static uint32_t IntersectRect(uint8_t *a) {
  Rect16 r = both(*(Rect16 *)P(4), *(Rect16 *)P(0));
  *(Rect16 *)P(8) = empty(r) ? (Rect16){0} : r;
  return !empty(r);
}

static uint32_t UnionRect(uint8_t *a) {
  Rect16 x = *(Rect16 *)P(4), y = *(Rect16 *)P(0);
  if (!empty(x) && !empty(y))
    x = (Rect16){SDL_min(x.left, y.left), SDL_min(x.top, y.top),
                 SDL_max(x.right, y.right), SDL_max(x.bottom, y.bottom)};
  else if (empty(x))
    x = y;
  *(Rect16 *)P(8) = x;
  return !empty(x);
}

static uint32_t FindWindow(uint8_t *a) {
  Class *c = class_at(D(4));
  const char *title = P(0);
  for (int i = 1; i < MAXWIN; i++)
    if (wins[i].used && !child(&wins[i]) && (!D(4) || wins[i].class == c) &&
        (!title || !strcasecmp(wins[i].text, title)))
      return i;
  return 0;
}

static uint32_t EnumChildWindows(uint8_t *a) {
  for (int i = 1; i < MAXWIN; i++) {
    uint16_t arg[] = {i, W(2), W(0)};
    if (wins[i].used && child(&wins[i]) && wins[i].parent == W(8) &&
        !(call16(D(4), 3, arg) & 0xffff))
      break;
  }
  return 1;
}

static uint32_t LoadString(uint8_t *a) {
  uint32_t size;
  int id = W(6), room = I(0);
  uint8_t *p = find_resource(W(8), 6, id / 16 + 1, &size), *end = p + size;
  char *out = P(2);
  if (room <= 0 || !out)
    return 0;
  *out = '\0';
  for (int i = 0; p && p < end && i < id % 16; i++)
    p += 1 + *p;
  if (!p || p >= end || p + 1 + *p > end)
    return 0;
  int n = SDL_min(*p, room - 1);
  memcpy(out, p + 1, n);
  out[n] = '\0';
  return n;
}

static uint32_t format(char *out, const char *f, uint8_t *a) {
  char *start = out;
  uint8_t *v = a;
  while (*f) {
    char spec[16] = "%", part[64];
    size_t n = 1;
    bool big = false;
    if (*f != '%' || f[1] == '%') {
      f += *f == '%';
      *out++ = *f++;
      continue;
    }
    for (f++; *f && strchr("-#0123456789.", *f); f++)
      if (n < 8)
        spec[n++] = *f;
    if (*f == 'l')
      big = true, f++;
    char c = *f ? *f++ : 'd';
    if (c == 's') {
      spec[n] = 's';
      out += sprintf(out, spec, P(v - a) ? (char *)P(v - a) : "");
      v += 4;
      continue;
    }
    if (c == 'c') {
      *out++ = *v;
      v += 2;
      continue;
    }
    spec[n++] = 'l';
    spec[n] = c == 'i' ? 'd' : c;
    snprintf(part, sizeof(part), spec,
             c == 'd' || c == 'i'
                 ? big ? (long)(int32_t)get32(v) : (long)(int16_t)get16(v)
             : big ? (long)get32(v)
                   : (long)get16(v));
    v += big ? 4 : 2;
    out += SDL_strlcpy(out, part, sizeof(part));
  }
  *out = '\0';
  return out - start;
}

static uint32_t wsprintf16(uint8_t *a) { return format(P(0), P(4), a + 8); }

static uint32_t wvsprintf(uint8_t *a) { return format(P(8), P(4), P(0)); }

static uint32_t change_case(uint8_t *a, bool up) {
  if (!(D(0) >> 16))
    return up ? SDL_toupper(W(0)) : SDL_tolower(W(0));
  for (char *p = P(0); *p; p++)
    *p = up ? SDL_toupper(*p) : SDL_tolower(*p);
  return D(0);
}

static uint32_t AnsiUpper(uint8_t *a) { return change_case(a, true); }
static uint32_t AnsiLower(uint8_t *a) { return change_case(a, false); }
static uint32_t AnsiNext(uint8_t *a) { return *(char *)P(0) ? D(0) + 1 : D(0); }
static uint32_t AnsiPrev(uint8_t *a) { return W(0) > W(4) ? D(0) - 1 : D(4); }
static uint32_t IsCharAlpha(uint8_t *a) { return !!SDL_isalpha(a[0]); }
static uint32_t IsCharAlphaNumeric(uint8_t *a) { return !!SDL_isalnum(a[0]); }
static uint32_t lstrcmpi(uint8_t *a) {
  return (uint16_t)strcasecmp(P(4), P(0));
}
static uint32_t lstrcmp(uint8_t *a) { return (uint16_t)strcmp(P(4), P(0)); }
static uint32_t GetTickCount(uint8_t *a) {
  (void)a;
  return SDL_GetTicks();
}
static uint32_t GetCurrentTime(uint8_t *a) {
  (void)a;
  return SDL_GetTicks();
}
static uint32_t GetMessageTime(uint8_t *a) {
  (void)a;
  return SDL_GetTicks();
}
static uint32_t GetMessagePos(uint8_t *a) {
  (void)a;
  return (uint16_t)mousex | mousey << 16;
}
static uint32_t GetDoubleClickTime(uint8_t *a) {
  (void)a;
  return 400;
}
static uint32_t IsIconic(uint8_t *a) {
  return W(0) == mainwin && sdlwin &&
         SDL_GetWindowFlags(sdlwin) & SDL_WINDOW_MINIMIZED;
}
static uint32_t IsZoomed(uint8_t *a) {
  return window(W(0)) && wins[W(0)].zoomed;
}
static uint32_t OpenIcon(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t WinHelp(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t copy_text(uint8_t *a) {
  memmove(P(0), P(4), strlen(P(4)) + 1);
  return 0xffffffff;
}

const Api user_api[] = {
    {"USER", 1, "MessageBox", 12, MessageBox},
    {"USER", 5, "InitApp", 2, InitApp},
    {"USER", 6, "PostQuitMessage", 2, PostQuitMessage},
    {"USER", 10, "SetTimer", 10, SetTimer},
    {"USER", 12, "KillTimer", 4, KillTimer},
    {"USER", 13, "GetTickCount", 0, GetTickCount},
    {"USER", 15, "GetCurrentTime", 0, GetCurrentTime},
    {"USER", 17, "GetCursorPos", 4, GetCursorPos},
    {"USER", 18, "SetCapture", 2, SetCapture},
    {"USER", 19, "ReleaseCapture", 0, ReleaseCapture},
    {"USER", 21, "GetDoubleClickTime", 0, GetDoubleClickTime},
    {"USER", 22, "SetFocus", 2, SetFocus},
    {"USER", 23, "GetFocus", 0, GetFocus},
    {"USER", 28, "ClientToScreen", 6, ClientToScreen},
    {"USER", 29, "ScreenToClient", 6, ScreenToClient},
    {"USER", 30, "WindowFromPoint", 4, WindowFromPoint},
    {"USER", 31, "IsIconic", 2, IsIconic},
    {"USER", 32, "GetWindowRect", 6, GetWindowRect},
    {"USER", 33, "GetClientRect", 6, GetClientRect},
    {"USER", 34, "EnableWindow", 4, EnableWindow},
    {"USER", 35, "IsWindowEnabled", 2, IsWindowEnabled},
    {"USER", 36, "GetWindowText", 8, GetWindowText},
    {"USER", 37, "SetWindowText", 6, SetWindowText},
    {"USER", 38, "GetWindowTextLength", 2, GetWindowTextLength},
    {"USER", 39, "BeginPaint", 6, BeginPaint},
    {"USER", 40, "EndPaint", 6, EndPaint},
    {"USER", 41, "CreateWindow", 30, CreateWindow},
    {"USER", 42, "ShowWindow", 4, ShowWindow},
    {"USER", 44, "OpenIcon", 2, OpenIcon},
    {"USER", 45, "BringWindowToTop", 2, BringWindowToTop},
    {"USER", 46, "GetParent", 2, GetParent},
    {"USER", 47, "IsWindow", 2, IsWindow},
    {"USER", 48, "IsChild", 4, IsChild},
    {"USER", 49, "IsWindowVisible", 2, IsWindowVisible},
    {"USER", 50, "FindWindow", 8, FindWindow},
    {"USER", 53, "DestroyWindow", 2, DestroyWindow},
    {"USER", 55, "EnumChildWindows", 10, EnumChildWindows},
    {"USER", 56, "MoveWindow", 12, MoveWindow},
    {"USER", 57, "RegisterClass", 4, RegisterClass},
    {"USER", 58, "GetClassName", 8, GetClassName},
    {"USER", 59, "SetActiveWindow", 2, SetActiveWindow},
    {"USER", 60, "GetActiveWindow", 0, GetActiveWindow},
    {"USER", 61, "ScrollWindow", 14, ScrollWindow},
    {"USER", 62, "SetScrollPos", 8, SetScrollPos},
    {"USER", 63, "GetScrollPos", 4, GetScrollPos},
    {"USER", 64, "SetScrollRange", 10, SetScrollRange},
    {"USER", 65, "GetScrollRange", 12, GetScrollRange},
    {"USER", 66, "GetDC", 2, GetDC},
    {"USER", 67, "GetWindowDC", 2, GetWindowDC},
    {"USER", 68, "ReleaseDC", 4, ReleaseDC},
    {"USER", 69, "SetCursor", 2, SetCursor},
    {"USER", 70, "SetCursorPos", 4, SetCursorPos},
    {"USER", 71, "ShowCursor", 2, ShowCursor},
    {"USER", 72, "SetRect", 12, SetRect},
    {"USER", 73, "SetRectEmpty", 4, SetRectEmpty},
    {"USER", 74, "CopyRect", 8, CopyRect},
    {"USER", 75, "IsRectEmpty", 4, IsRectEmpty},
    {"USER", 76, "PtInRect", 8, PtInRect},
    {"USER", 77, "OffsetRect", 8, OffsetRect},
    {"USER", 78, "InflateRect", 8, InflateRect},
    {"USER", 79, "IntersectRect", 12, IntersectRect},
    {"USER", 80, "UnionRect", 12, UnionRect},
    {"USER", 102, "AdjustWindowRect", 10, AdjustWindowRect},
    {"USER", 104, "MessageBeep", 2, MessageBeep},
    {"USER", 106, "GetKeyState", 2, GetKeyState},
    {"USER", 107, "DefWindowProc", 10, DefWindowProc},
    {"USER", 108, "GetMessage", 10, GetMessage},
    {"USER", 109, "PeekMessage", 12, PeekMessage},
    {"USER", 110, "PostMessage", 10, PostMessage},
    {"USER", 111, "SendMessage", 10, SendMessage},
    {"USER", 113, "TranslateMessage", 4, TranslateMessage},
    {"USER", 114, "DispatchMessage", 4, DispatchMessage},
    {"USER", 116, "PostAppMessage", 10, PostAppMessage},
    {"USER", 119, "GetMessagePos", 0, GetMessagePos},
    {"USER", 120, "GetMessageTime", 0, GetMessageTime},
    {"USER", 122, "CallWindowProc", 14, CallWindowProc},
    {"USER", 124, "UpdateWindow", 2, UpdateWindow},
    {"USER", 125, "InvalidateRect", 8, InvalidateRect},
    {"USER", 127, "ValidateRect", 6, ValidateRect},
    {"USER", 129, "GetClassWord", 4, GetClassWord},
    {"USER", 130, "SetClassWord", 6, SetClassWord},
    {"USER", 131, "GetClassLong", 4, GetClassLong},
    {"USER", 132, "SetClassLong", 8, SetClassLong},
    {"USER", 133, "GetWindowWord", 4, GetWindowWord},
    {"USER", 134, "SetWindowWord", 6, SetWindowWord},
    {"USER", 135, "GetWindowLong", 4, GetWindowLong},
    {"USER", 136, "SetWindowLong", 8, SetWindowLong},
    {"USER", 171, "WinHelp", 12, WinHelp},
    {"USER", 173, "LoadCursor", 6, LoadCursor},
    {"USER", 176, "LoadString", 10, LoadString},
    {"USER", 179, "GetSystemMetrics", 2, GetSystemMetrics},
    {"USER", 180, "GetSysColor", 2, GetSysColor},
    {"USER", 190, "GetUpdateRect", 8, GetUpdateRect},
    {"USER", 191, "ChildWindowFromPoint", 6, ChildWindowFromPoint},
    {"USER", 229, "GetTopWindow", 2, GetTopWindow},
    {"USER", 230, "GetNextWindow", 4, GetNextWindow},
    {"USER", 232, "SetWindowPos", 14, SetWindowPos},
    {"USER", 233, "SetParent", 4, SetParent},
    {"USER", 236, "GetCapture", 0, GetCapture},
    {"USER", 244, "EqualRect", 8, EqualRect},
    {"USER", 249, "GetAsyncKeyState", 2, GetAsyncKeyState},
    {"USER", 258, "MapWindowPoints", 10, MapWindowPoints},
    {"USER", 259, "BeginDeferWindowPos", 2, BeginDeferWindowPos},
    {"USER", 260, "DeferWindowPos", 16, DeferWindowPos},
    {"USER", 261, "EndDeferWindowPos", 2, EndDeferWindowPos},
    {"USER", 262, "GetWindow", 4, GetWindow},
    {"USER", 272, "IsZoomed", 2, IsZoomed},
    {"USER", 286, "GetDesktopWindow", 0, GetDesktopWindow},
    {"USER", 278, "GetDesktopHwnd", 0, GetDesktopWindow},
    {"USER", 121, "SetWindowsHook", 6, SetWindowsHook},
    {"USER", 234, "UnhookWindowsHook", 6, UnhookWindowsHook},
    {"USER", 235, "DefHookProc", 12, DefHookProc},
    {"USER", 291, "SetWindowsHookEx", 10, SetWindowsHookEx},
    {"USER", 292, "UnhookWindowsHookEx", 4, UnhookWindowsHookEx},
    {"USER", 293, "CallNextHookEx", 12, CallNextHookEx},
    {"USER", 266, "SetMessageQueue", 2, SetMessageQueue},
    {"USER", 224, "GetWindowTask", 2, GetWindowTask},
    {"USER", 238, "ExcludeUpdateRgn", 4, ExcludeUpdateRgn},
    {"USER", 417, "GetMenuCheckMarkDimensions", 0, GetMenuCheckMarkDimensions},
    {"USER", 420, "_wsprintf", 0, wsprintf16},
    {"USER", 421, "wvsprintf", 12, wvsprintf},
    {"USER", 430, "lstrcmp", 8, lstrcmp},
    {"USER", 431, "AnsiUpper", 4, AnsiUpper},
    {"USER", 432, "AnsiLower", 4, AnsiLower},
    {"USER", 433, "IsCharAlpha", 2, IsCharAlpha},
    {"USER", 434, "IsCharAlphaNumeric", 2, IsCharAlphaNumeric},
    {"USER", 452, "CreateWindowEx", 34, CreateWindowEx},
    {"USER", 454, "AdjustWindowRectEx", 14, AdjustWindowRectEx},
    {"USER", 471, "lstrcmpi", 8, lstrcmpi},
    {"USER", 472, "AnsiNext", 4, AnsiNext},
    {"USER", 473, "AnsiPrev", 8, AnsiPrev},
    {"KEYBOARD", 5, "AnsiToOem", 8, copy_text},
    {"KEYBOARD", 6, "OemToAnsi", 8, copy_text},
    {0},
};
