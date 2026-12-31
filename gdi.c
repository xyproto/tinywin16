#include "burnfont.h"
#include "win16.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
  BITMAP = 1,
  BRUSH,
  FONT,
  PEN,
  DC,
  REGION,
  PALETTE,
  ICON,
  MAXOBJ = 2048,
  FIRST = 0x1000,
  MAXPOINTS = 2048
};
enum { BLACK = 0, WHITE = 15, LINE = 8, SOLID = 0xf0, COPY = 0xcc };

typedef struct Object {
  int type, stock;
  int w, h;
  bool mono;
  uint8_t *px;
  int color, style;
  uint32_t rgb;
  bool fixed;
  uint16_t pattern, bitmap, brush, font, pen, window, palette;
  Rect16 limit, region;
  bool cut, opaque;
  int x, y;
  Rect16 clip;
  const Rect16 *holes;
  int nholes;
  uint32_t ink, paper;
  int rop, align, map, px0, py0;
  int wx, wy, ww, wh, vx, vy, vw, vh;
  struct Object *saved;
} Object;

typedef struct {
  int x, y;
} Point;

static uint32_t palette[256] = {
    0x000000, 0xbf0000, 0x00bf00, 0xbfbf00, 0x0000bf, 0xbf00bf,
    0x00bfbf, 0xc0c0c0, 0x808080, 0xff0000, 0x00ff00, 0xffff00,
    0x0000ff, 0xff00ff, 0x00ffff, 0xffffff,
};
static Object objs[MAXOBJ];
static uint16_t stock[17], screen_bitmap, default_bitmap;
static SDL_Rect dirty;
static bool redraw = true, recolor;
int screen_w, screen_h;

static uint16_t new_object(int type) {
  for (int i = 0; i < MAXOBJ; i++)
    if (!objs[i].type) {
      objs[i] = (Object){.type = type};
      return FIRST + i;
    }
  return 0;
}

static Object *object(uint16_t h, int type) {
  Object *o = h >= FIRST && h < FIRST + MAXOBJ ? &objs[h - FIRST] : NULL;
  return o && (type ? o->type == type : o->type) ? o : NULL;
}

static uint16_t new_bitmap(int w, int h, bool mono) {
  uint16_t b =
      w > 0 && h > 0 && w <= 8192 && h <= 8192 ? new_object(BITMAP) : 0;
  if (!b)
    return 0;
  Object *o = object(b, BITMAP);
  o->w = w, o->h = h, o->mono = mono;
  o->px = calloc(w, h);
  if (!o->px)
    o->type = 0;
  return o->px ? b : 0;
}

static uint16_t stock_object(int n) {
  static const int colors[] = {WHITE, 7, 8, 8, BLACK, -1};
  if (n < 0 || n > 16)
    return 0;
  if (!stock[n]) {
    stock[n] = new_object(n < 6     ? BRUSH
                          : n < 9   ? PEN
                          : n == 15 ? PALETTE
                                    : FONT);
    Object *o = object(stock[n], 0);
    if (!o)
      return 0;
    o->stock = 1;
    o->color = n < 6 ? colors[n] : n == 6 ? WHITE : n == 8 ? -1 : 0;
    o->rgb = n < 6 && n != 5 ? palette[colors[n]] : 0;
    if (n == 15) {
      o->w = 16;
      o->px = malloc(48);
      for (int i = 0; o->px && i < 16; i++)
        for (int k = 0; k < 3; k++)
          o->px[i * 3 + k] = palette[i] >> (16 - 8 * k);
    }
    o->fixed = n == 10 || n == 11 || n == 16;
  }
  return stock[n];
}

uint16_t gdi_white(void) { return stock_object(0); }

static uint16_t new_dc(uint16_t bitmap) {
  uint16_t h = new_object(DC);
  Object *d = object(h, DC), *b = object(bitmap, BITMAP);
  if (!d || !b)
    return 0;
  d->bitmap = bitmap;
  d->brush = stock_object(0);
  d->font = stock_object(13);
  d->pen = stock_object(7);
  d->palette = stock_object(15);
  d->paper = 0xffffff;
  d->opaque = true;
  d->rop = 13;
  d->map = 1;
  d->ww = d->wh = d->vw = d->vh = 1;
  return h;
}

uint16_t gdi_window_dc(uint16_t window, const Rect16 *limit) {
  uint16_t h = new_dc(screen_bitmap);
  Object *d = object(h, DC);
  if (!d)
    return 0;
  d->window = window;
  d->limit = limit ? *limit : (Rect16){0, 0, INT16_MAX, INT16_MAX};
  return h;
}

void gdi_limit(uint16_t dc, const Rect16 *limit) {
  Object *d = object(dc, DC);
  if (d)
    d->limit = limit ? *limit : (Rect16){0, 0, INT16_MAX, INT16_MAX};
}

static void follow(Object *d) {
  Rect16 r = {0};
  Object *b = object(d->bitmap, BITMAP);
  d->nholes = 0;
  if (d->bitmap != screen_bitmap) {
    d->x = d->y = 0;
    d->clip = (Rect16){0, 0, b ? b->w : 0, b ? b->h : 0};
    goto region;
  }
  r = (Rect16){0, 0, screen_w, screen_h};
  if (d->window)
    window_area(d->window, &r, &d->holes, &d->nholes);
  d->x = r.left, d->y = r.top;
  d->clip = (Rect16){
      SDL_max(r.left + d->limit.left, 0),
      SDL_max(r.top + d->limit.top, 0),
      SDL_min(SDL_min(r.right, r.left + d->limit.right), screen_w),
      SDL_min(SDL_min(r.bottom, r.top + d->limit.bottom), screen_h),
  };
region:
  if (d->cut)
    d->clip = (Rect16){
        SDL_max(d->clip.left, d->x + d->region.left),
        SDL_max(d->clip.top, d->y + d->region.top),
        SDL_min(d->clip.right, d->x + d->region.right),
        SDL_min(d->clip.bottom, d->y + d->region.bottom),
    };
}

static int across(const Object *d, int x) {
  return d->ww == d->vw ? x - d->wx + d->vx
                        : (x - d->wx) * d->vw / d->ww + d->vx;
}
static int down(const Object *d, int y) {
  return d->wh == d->vh ? y - d->wy + d->vy
                        : (y - d->wy) * d->vh / d->wh + d->vy;
}

void gdi_release(uint16_t dc) {
  Object *d = object(dc, DC);
  while (d && d->saved) {
    Object *s = d->saved;
    d->saved = s->saved;
    free(s);
  }
  if (d)
    d->type = 0;
}

void gdi_screen(int w, int h) {
  Object *o;
  w = SDL_clamp(w, 1, 8192), h = SDL_clamp(h, 1, 8192);
  if (!screen_bitmap) {
    screen_bitmap = new_bitmap(w, h, false);
    o = object(screen_bitmap, BITMAP);
  } else {
    o = object(screen_bitmap, BITMAP);
    uint8_t *px = calloc(w, h);
    if (!px)
      return;
    for (int y = 0; y < SDL_min(h, o->h); y++)
      memcpy(px + y * w, o->px + y * o->w, SDL_min(w, o->w));
    free(o->px);
    o->px = px, o->w = w, o->h = h;
  }
  if (!o)
    fatal("out of memory");
  screen_w = w, screen_h = h;
  redraw = true;
}

static void touch(Object *d, int x, int y, int w, int h) {
  SDL_Rect r = {x, y, w, h};
  if (d->bitmap != screen_bitmap)
    return;
  if (SDL_RectEmpty(&dirty))
    dirty = r;
  else
    SDL_GetRectUnion(&dirty, &r, &dirty);
  static int count;
  if (++count % 16 == 0)
    busy();
}

static SDL_Rect caret_rect;

void gdi_caret(int x, int y, int w, int h, bool on) {
  SDL_Rect r = on ? (SDL_Rect){x, y, w, h} : (SDL_Rect){0},
           all = {0, 0, screen_w, screen_h};
  SDL_GetRectIntersection(&r, &all, &r);
  if (!memcmp(&r, &caret_rect, sizeof(r)))
    return;
  SDL_GetRectUnion(&dirty, &caret_rect, &dirty);
  SDL_GetRectUnion(&dirty, &r, &dirty);
  caret_rect = r;
}

static void flip_caret(Object *o) {
  SDL_Rect r, all = {0, 0, o->w, o->h};
  if (!SDL_GetRectIntersection(&caret_rect, &all, &r))
    return;
  for (int y = r.y; y < r.y + r.h; y++)
    for (int x = r.x; x < r.x + r.w; x++)
      o->px[y * o->w + x] ^= 15;
}

void gdi_present(SDL_Window *win, int scale) {
  static SDL_Surface *last;
  static int lastw, lasth;
  static uint32_t colors[256];
  SDL_Rect r = dirty;
  if (!redraw && SDL_RectEmpty(&dirty))
    return;
  SDL_Surface *s = SDL_GetWindowSurface(win);
  Object *o = object(screen_bitmap, BITMAP);
  if (!s || !SDL_LockSurface(s))
    return;
  bool fresh = redraw || s != last || s->w != lastw || s->h != lasth;
  for (int i = 0; (fresh || recolor) && i < 256; i++)
    colors[i] = SDL_MapSurfaceRGB(s, palette[i] >> 16, palette[i] >> 8 & 0xff,
                                  palette[i] & 0xff);
  recolor = false;
  if (fresh) {
    SDL_ClearSurface(s, 1, 1, 1, 1);
    r = (SDL_Rect){0, 0, o->w, o->h};
  }
  last = s, lastw = s->w, lasth = s->h;
  r.w = SDL_min(r.w, s->w / scale - r.x),
  r.h = SDL_min(r.h, s->h / scale - r.y);
  int bpp = SDL_BYTESPERPIXEL(s->format);
  flip_caret(o);
  for (int y = r.y; r.w > 0 && y < r.y + r.h; y++) {
    uint8_t *from = o->px + y * o->w + r.x,
            *to =
                (uint8_t *)s->pixels + y * scale * s->pitch + r.x * scale * bpp,
            *p = to;
    for (int x = 0; x < r.w; x++)
      for (int k = 0; k < scale; k++, p += bpp) {
        uint32_t c = colors[from[x]];
        if (bpp == 4)
          put32(p, c);
        else if (bpp == 2)
          put16(p, c);
        else
          memcpy(p, &c, bpp);
      }
    for (int k = 1; k < scale; k++)
      memcpy(to + k * s->pitch, to, r.w * scale * bpp);
  }
  flip_caret(o);
  SDL_UnlockSurface(s);
  SDL_Rect u = {r.x * scale, r.y * scale, r.w * scale, r.h * scale};
  if (redraw)
    SDL_UpdateWindowSurface(win);
  else if (r.w > 0 && r.h > 0)
    SDL_UpdateWindowSurfaceRects(win, &u, 1);
  redraw = false;
  dirty = (SDL_Rect){0};
}

static void combine(uint8_t *d, const uint8_t *s, int pat, int n, int rop,
                    int mask) {
  switch (rop) {
  case 0xcc:
    memcpy(d, s, n);
    return;
  case 0x88:
    for (int i = 0; i < n; i++)
      d[i] &= s[i];
    return;
  case 0xee:
    for (int i = 0; i < n; i++)
      d[i] |= s[i];
    return;
  case 0x66:
    for (int i = 0; i < n; i++)
      d[i] ^= s[i];
    return;
  case 0x33:
    for (int i = 0; i < n; i++)
      d[i] = ~s[i] & mask;
    return;
  case 0x00:
    memset(d, 0, n);
    return;
  case 0xff:
    memset(d, mask, n);
    return;
  case 0xf0:
    memset(d, pat, n);
    return;
  }
  for (int i = 0; i < n; i++) {
    int out = 0;
    for (int k = 0; k < 8; k++)
      if (rop >> k & 1)
        out |= (k & 4 ? pat : ~pat) & (k & 2 ? s[i] : ~s[i]) &
               (k & 1 ? d[i] : ~d[i]);
    d[i] = out & mask;
  }
}

static void span(Object *d, Object *b, int x, int y, int n, const uint8_t *src,
                 int pat, int rop) {
  int start = x, end = x + n;
  while (start < end) {
    int stop = end;
    for (int i = 0; i < d->nholes; i++) {
      const Rect16 *h = &d->holes[i];
      if (y < h->top || y >= h->bottom || h->right <= start || h->left >= stop)
        continue;
      if (h->left <= start) {
        start = h->right;
        stop = end;
        i = -1;
        if (start >= end)
          return;
      } else {
        stop = h->left;
      }
    }
    combine(b->px + y * b->w + start, src ? src + start - x : b->px, pat,
            stop - start, rop, b->mono ? 1 : 15);
    start = stop;
  }
}

static int nearest(int r, int g, int b, int count) {
  int best = 0, most = INT32_MAX;
  for (int i = 0; i < count; i++) {
    int dr = r - (palette[i] >> 16), dg = g - (palette[i] >> 8 & 0xff),
        db = b - (palette[i] & 0xff);
    int dist = dr * dr + dg * dg + db * db;
    if (dist < most)
      most = dist, best = i;
  }
  return best;
}

static uint32_t real_color(const Object *d, uint32_t c) {
  const Object *p = object(d ? d->palette : stock_object(15), PALETTE);
  if (c >> 24 == 1 && p && (int)(c & 0xffff) < p->w) {
    const uint8_t *e = p->px + (c & 0xffff) * 3;
    return e[0] | e[1] << 8 | e[2] << 16;
  }
  return c & 0xffffff;
}

static int index_of(const Object *d, uint32_t c, bool mono) {
  c = real_color(d, c);
  int i = nearest(c & 0xff, c >> 8 & 0xff, c >> 16 & 0xff, 16);
  return mono ? i == WHITE : i;
}

static uint32_t color_of(int i) {
  return palette[i] >> 16 | (palette[i] & 0xff00) | (palette[i] & 0xff) << 16;
}

static int tool_color(const Object *d, const Object *o, bool mono) {
  if (o->color < 0)
    return -1;
  return index_of(d, o->rgb >> 24 == 1 ? o->rgb : color_of(o->color), mono);
}

static int rop3(int rop2) {
  int code = 0;
  for (int k = 0; k < 8; k++)
    if ((rop2 - 1) >> ((k >> 2 & 1) * 2 + (k & 1)) & 1)
      code |= 1 << k;
  return code;
}

static void brushed(Object *d, Object *b, const Object *br, int x, int y, int n,
                    const uint8_t *src, int rop) {
  const Object *p = br ? object(br->pattern, BITMAP) : NULL;
  if (y < d->clip.top || y >= d->clip.bottom)
    return;
  if (x < d->clip.left) {
    n -= d->clip.left - x;
    src += src ? d->clip.left - x : 0;
    x = d->clip.left;
  }
  n = SDL_min(n, d->clip.right - x);
  if (n <= 0)
    return;
  if (!p) {
    int c = br ? tool_color(d, br, b->mono) : 0;
    if (c >= 0)
      span(d, b, x, y, n, src, c, rop);
    return;
  }
  const uint8_t *row = p->px + ((y - d->y) % p->h + p->h) % p->h * p->w;
  int ink = index_of(d, d->ink, b->mono),
      paper = index_of(d, d->paper, b->mono);
  for (int i = 0; i < n; i++) {
    int v = row[((x + i - d->x) % p->w + p->w) % p->w];
    span(d, b, x + i, y, 1, src ? src + i : NULL,
         p->mono   ? (v ? paper : ink)
         : b->mono ? v == WHITE
                   : v,
         rop);
  }
}

static uint32_t stretch(uint16_t hd, int x, int y, int w, int h, uint16_t hs,
                        int sx, int sy, int sw, int sh, uint32_t rop) {
  Object *d = object(hd, DC), *s = object(hs, DC), *b, *sb = NULL, *br;
  static uint8_t row[8192];
  static int from[8192];
  int code = rop >> 16 & 0xff, ink = 0, paper = 0;
  bool needs = ((code >> 2) ^ code) & 0x33, uses = ((code >> 4) ^ code) & 0x0f,
       flipx = false, flipy = false;
  if (!d || !(b = object(d->bitmap, BITMAP)) ||
      (needs && (!s || !(sb = object(s->bitmap, BITMAP)))))
    return 0;
  follow(d);
  int x2 = across(d, x + w), y2 = down(d, y + h);
  x = across(d, x), y = down(d, y), w = x2 - x, h = y2 - y;
  if (needs) {
    follow(s);
    int sx2 = across(s, sx + sw), sy2 = down(s, sy + sh);
    sx = across(s, sx) + s->x, sy = down(s, sy) + s->y, sw = sx2 + s->x - sx,
    sh = sy2 + s->y - sy;
    if (sw < 0)
      sx += sw, sw = -sw, flipx = !flipx;
    if (sh < 0)
      sy += sh, sh = -sh, flipy = !flipy;
  }
  if (w < 0)
    x += w, w = -w, flipx = !flipx;
  if (h < 0)
    y += h, h = -h, flipy = !flipy;
  x += d->x, y += d->y;
  int left = SDL_max(x, d->clip.left), right = SDL_min(x + w, d->clip.right),
      top = SDL_max(y, d->clip.top), bottom = SDL_min(y + h, d->clip.bottom);
  bool same = !flipx && !flipy && w == sw && h == sh;
  if (needs && same) {
    left = SDL_max(left, x - sx), right = SDL_min(right, x + sb->w - sx);
    top = SDL_max(top, y - sy), bottom = SDL_min(bottom, y + sb->h - sy);
  }
  if (left >= right || top >= bottom || right - left > (int)sizeof(row))
    return 1;
  br = uses ? object(d->brush, BRUSH) : NULL;
  if (uses && (!br || br->color < 0))
    return 1;
  if (needs && sb->mono != b->mono) {
    ink = sb->mono ? index_of(d, d->ink, false) : 0;
    paper =
        sb->mono ? index_of(d, d->paper, false) : index_of(s, s->paper, false);
  }
  for (int i = left; needs && !same && i < right; i++)
    from[i - left] =
        sx + SDL_clamp((flipx ? x + w - 1 - i : i - x) * sw / w, 0, sw);
  bool up = needs && sb == b && sy < y;
  for (int i = 0; i < bottom - top; i++) {
    int to = up ? bottom - 1 - i : top + i;
    if (needs) {
      int line =
          same ? sy + to - y : sy + (flipy ? y + h - 1 - to : to - y) * sh / h;
      if (line < 0 || line >= sb->h)
        continue;
      const uint8_t *p = sb->px + line * sb->w;
      if (same)
        memcpy(row, p + sx + left - x, right - left);
      else
        for (int k = 0; k < right - left; k++)
          row[k] = from[k] >= 0 && from[k] < sb->w ? p[from[k]] : 0;
      if (sb->mono != b->mono)
        for (int k = 0; k < right - left; k++)
          row[k] = sb->mono ? (row[k] ? paper : ink) : row[k] == paper;
    }
    if (br)
      brushed(d, b, br, left, to, right - left, needs ? row : NULL, code);
    else
      span(d, b, left, to, right - left, needs ? row : NULL, 0, code);
  }
  touch(d, left, top, right - left, bottom - top);
  return 1;
}

uint32_t blit(uint16_t hd, int x, int y, int w, int h, uint16_t hs, int sx,
              int sy, uint32_t rop) {
  return stretch(hd, x, y, w, h, hs, sx, sy, w, h, rop);
}

void gdi_fill(uint16_t dc, Rect16 r, uint16_t brush) {
  Object *d = object(dc, DC);
  if (!d)
    return;
  uint16_t old = d->brush;
  d->brush = brush > 32 ? brush : gdi_color(system_color(brush - 1));
  blit(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, 0, 0, 0,
       0xf00021);
  d->brush = old;
}

static int glyph(uint8_t c) {
  static uint8_t known[256];
  static bool ready;
  for (int i = 0; !ready && i < (int)SDL_arraysize(burnfont); i++)
    if (burnfont[i].rune < 256)
      known[burnfont[i].rune] = i + 1;
  ready = true;
  return known[c] - 1;
}

int gdi_width(uint16_t font, const char *s, int n) {
  Object *f = object(font, FONT);
  int width = 0;
  for (; n-- > 0; s++) {
    int g = glyph(*s);
    width += f && f->fixed                 ? 7
             : g >= 0                      ? burnfont[g].width + 1
             : strchr("#$%@^`~", *s) && *s ? 6
                                           : 4;
  }
  return width * (f && f->h ? f->h : 1);
}

static int text(uint16_t dc, bool draw, int x, int y, const uint8_t *s, int n) {
  static uint8_t rows[LINE][2048], out[8192];
  Object *d = object(dc, DC), *f = d ? object(d->font, FONT) : NULL,
         *b = d ? object(d->bitmap, BITMAP) : NULL;
  int width = 0, size = f && f->h ? f->h : 1;
  if (draw)
    memset(rows, 0, sizeof(rows));
  for (; n-- > 0 && width < 2000; s++) {
    static const uint16_t extra[][7] = {
        {'#', 0x04, 0x1f, 0x0a, 0x1f, 0x04, 0},
        {'$', 0x1e, 0x05, 0x0e, 0x14, 0x0f, 0x04},
        {'%', 0x13, 0x0b, 0x04, 0x1a, 0x19, 0},
        {'@', 0x0e, 0x1d, 0x15, 0x0d, 0x01, 0x1e},
        {'^', 0x04, 0x0a, 0x11, 0, 0, 0},
        {'`', 0x02, 0x04, 0, 0, 0, 0},
        {'~', 0, 0x12, 0x0d, 0, 0, 0},
    };
    int g = glyph(*s), e = -1;
    for (int i = 0; g < 0 && i < (int)SDL_arraysize(extra); i++)
      if (extra[i][0] == *s)
        e = i;
    int wide = g >= 0 ? burnfont[g].width : 5, w = f && f->fixed ? 7
                                                   : g >= 0      ? wide + 1
                                                   : e >= 0      ? 6
                                                                 : 4;
    for (int r = 0; draw && (g >= 0 || e >= 0) && r < 6; r++)
      for (int k = 0; k < wide; k++)
        if (g >= 0 ? (burnfont[g].rows[r] >> 2 * k & 3) == 3
                   : extra[e][r + 1] >> k & 1)
          rows[r + 1][width + k] = 1;
    width += w;
  }
  if (!draw || !b)
    return width * size;
  follow(d);
  x += d->x, y += d->y;
  int full = width * size, tall = LINE * size;
  int left = SDL_max(x, d->clip.left), right = SDL_min(x + full, d->clip.right);
  int top = SDL_max(y, d->clip.top), bottom = SDL_min(y + tall, d->clip.bottom);
  if (left >= right || top >= bottom)
    return full;
  int ink = index_of(d, d->ink, b->mono),
      paper = index_of(d, d->paper, b->mono);
  for (int r = top; r < bottom; r++) {
    const uint8_t *row = rows[(r - y) / size];
    if (d->opaque) {
      for (int i = left; i < right; i++)
        out[i - left] = row[(i - x) / size] ? ink : paper;
      span(d, b, left, r, right - left, out, 0, COPY);
      continue;
    }
    for (int i = left, k; i < right; i = k) {
      for (k = i; k < right && row[(k - x) / size] == row[(i - x) / size]; k++)
        ;
      if (row[(i - x) / size])
        span(d, b, i, r, k - i, NULL, ink, SOLID);
    }
  }
  touch(d, left, top, right - left, bottom - top);
  return full;
}

static int text_height(uint16_t dc) {
  Object *d = object(dc, DC), *f = d ? object(d->font, FONT) : NULL;
  return LINE * (f && f->h ? f->h : 1);
}

static void write_text(uint16_t dc, int x, int y, const uint8_t *s, int n) {
  Object *d = object(dc, DC);
  if (!d)
    return;
  int w = text(dc, false, 0, 0, s, n), h = text_height(dc);
  if (d->align & 1)
    x = d->px0, y = d->py0;
  int px = across(d, x), py = down(d, y);
  if ((d->align & 6) == 6)
    px -= w / 2;
  else if (d->align & 2)
    px -= w;
  if ((d->align & 24) == 24)
    py -= h - h / LINE;
  else if (d->align & 8)
    py -= h;
  text(dc, true, px, py, s, n);
  if (d->align & 1)
    d->px0 += w;
}

int gdi_text(uint16_t dc, Rect16 *r, const char *s, int n, int flags) {
  Object *d = object(dc, DC);
  int tall = text_height(dc), y, most = 0, lines = 0, room = r->right - r->left;
  char out[512];
  if (!d || !s)
    return 0;
  if (n < 0)
    n = strlen(s);
  for (int pass = 0; pass < 2; pass++) {
    const char *p = s, *end = s + n;
    if (pass && (flags & 0x400)) {
      r->right = r->left + most;
      r->bottom = r->top + lines * tall;
      break;
    }
    y = r->top;
    if (flags & 0x20)
      y = flags & 4   ? r->top + (r->bottom - r->top - tall) / 2
          : flags & 8 ? r->bottom - tall
                      : y;
    lines = 0;
    Rect16 was = d->region;
    bool cut = d->cut;
    if (pass && !(flags & 0x100)) {
      d->region =
          cut ? (Rect16){SDL_max(was.left, r->left), SDL_max(was.top, r->top),
                         SDL_min(was.right, r->right),
                         SDL_min(was.bottom, r->bottom)}
              : *r;
      d->cut = true;
    }
    do {
      int len = 0, mark = -1, fit = 0;
      const char *next = NULL, *space = NULL;
      for (; p < end && len < (int)sizeof(out) - 9; p++) {
        if ((*p == '\r' || *p == '\n') && !(flags & 0x20)) {
          next = p + (*p == '\r' && p + 1 < end && p[1] == '\n' ? 2 : 1);
          break;
        }
        if (*p == '&' && !(flags & 0x800)) {
          if (p + 1 < end && p[1] == '&')
            p++;
          else {
            mark = len;
            continue;
          }
        }
        if (*p == ' ')
          space = p, fit = len;
        if (*p == '\t' && (flags & 0x40)) {
          do
            out[len++] = ' ';
          while (len % 8);
        } else {
          out[len++] = *p;
        }
        if ((flags & 0x10) && space &&
            text(dc, false, 0, 0, (uint8_t *)out, len) > room) {
          next = space + 1;
          len = fit;
          break;
        }
      }
      int w = text(dc, false, 0, 0, (uint8_t *)out, len);
      int x = flags & 1   ? r->left + (room - w) / 2
              : flags & 2 ? r->right - w
                          : r->left;
      most = SDL_max(most, w);
      if (pass) {
        text(dc, true, x, y, (uint8_t *)out, len);
        if (mark >= 0 && mark < len) {
          int before = text(dc, false, 0, 0, (uint8_t *)out, mark),
              one = text(dc, false, 0, 0, (uint8_t *)out + mark, 1);
          gdi_fill(dc,
                   (Rect16){x + before, y + tall - 1, x + before + one - 1,
                            y + tall},
                   gdi_color(d->ink));
        }
      }
      y += tall;
      lines++;
      p = next ? next : end;
    } while (p < end);
    d->region = was;
    d->cut = cut;
  }
  return lines * tall;
}

static uint32_t PatBlt(uint8_t *a) {
  return blit(W(12), I(10), I(8), I(6), I(4), 0, 0, 0, D(0));
}
static uint32_t StretchBlt(uint8_t *a) {
  return stretch(W(22), I(20), I(18), I(16), I(14), W(12), I(10), I(8), I(6),
                 I(4), D(0));
}
static uint32_t BitBlt(uint8_t *a) {
  return blit(W(18), I(16), I(14), I(12), I(10), W(8), I(6), I(4), D(0));
}

static uint32_t TextOut(uint8_t *a) {
  write_text(W(10), I(8), I(6), P(2), I(0));
  return 1;
}

static uint32_t GetTextExtent(uint8_t *a) {
  return text_height(W(6)) << 16 | text(W(6), false, 0, 0, P(2), I(0));
}

static uint32_t GetTextMetrics(uint8_t *a) {
  uint8_t *m = P(0);
  int size = text_height(W(4)) / LINE;
  memset(m, 0, 31);
  put16(m, LINE * size);
  put16(m + 2, (LINE - 1) * size);
  put16(m + 4, size);
  put16(m + 10, 6 * size);
  put16(m + 12, 7 * size);
  put16(m + 14, 400);
  m[20] = ' ';
  m[21] = '~';
  return 1;
}

static uint32_t SelectObject(uint8_t *a) {
  Object *d = object(W(2), DC), *o = object(W(0), 0);
  uint16_t *slot, old;
  if (!d || !o || o->type == DC || o->type >= PALETTE)
    return 0;
  if (o->type == REGION) {
    d->region = o->region;
    d->cut = true;
    return 2;
  }
  slot = o->type == BITMAP  ? &d->bitmap
         : o->type == BRUSH ? &d->brush
         : o->type == FONT  ? &d->font
                            : &d->pen;
  old = *slot;
  *slot = W(0);
  return old;
}

static uint32_t CreateBitmap(uint8_t *a) {
  int w = I(10), h = I(8), bits = a[4];
  uint16_t b = new_bitmap(w, h, bits == 1);
  uint8_t *from = P(0);
  if (b && from && bits == 1) {
    int stride = (w + 15) / 16 * 2;
    uint8_t *px = object(b, BITMAP)->px;
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        px[y * w + x] = from[y * stride + x / 8] >> (7 - x % 8) & 1;
  }
  return b;
}

static uint32_t CreateCompatibleBitmap(uint8_t *a) {
  Object *d = object(W(4), DC), *b = d ? object(d->bitmap, BITMAP) : NULL;
  return new_bitmap(I(2), I(0), b && b->mono);
}

static uint32_t CreateCompatibleDC(uint8_t *a) {
  (void)a;
  if (!default_bitmap) {
    default_bitmap = new_bitmap(1, 1, true);
    object(default_bitmap, BITMAP)->stock = 1;
  }
  return new_dc(default_bitmap);
}

static uint32_t DeleteObject(uint8_t *a) {
  Object *o = object(W(0), 0);
  if (!o)
    return 0;
  if (o->stock)
    return 1;
  if (o->type == DC) {
    gdi_release(W(0));
    return 1;
  }
  free(o->px);
  *o = (Object){0};
  return 1;
}

static uint32_t GetDeviceCaps(uint8_t *a) {
  switch (W(0)) {
  case 0:
    return 0x030a;
  case 2:
    return 1;
  case 4:
    return screen_w * 254 / 960;
  case 6:
    return screen_h * 254 / 960;
  case 8:
    return screen_w;
  case 10:
    return screen_h;
  case 12:
    return 4;
  case 14:
    return 1;
  case 16:
  case 18:
  case 24:
    return 16;
  case 28:
    return 0xff;
  case 30:
    return 0x7f;
  case 32:
    return 0x4c;
  case 34:
    return 7;
  case 36:
  case 40:
  case 42:
    return 36;
  case 38:
    return 0x0e99;
  case 44:
    return 51;
  case 88:
  case 90:
    return 96;
  }
  return 0;
}

static uint32_t GetObject(uint8_t *a) {
  Object *o = object(W(6), 0);
  uint8_t b[50] = {0};
  int size = 14;
  if (!o || !P(0))
    return 0;
  if (o->type == PEN) {
    put16(b, o->style), put16(b + 2, o->w), put32(b + 6, o->rgb);
    size = 10;
    goto out;
  } else if (o->type == BRUSH) {
    put16(b, o->color < 0 ? 1 : 0), put32(b + 2, o->rgb);
    size = 8;
    goto out;
  } else if (o->type == FONT) {
    put16(b, LINE * SDL_max(o->h, 1)), put16(b + 8, 400);
    b[17] = o->fixed ? 0x31 : 0x22;
    size = 50;
    goto out;
  } else if (o->type == PALETTE) {
    put16(b, o->w);
    size = 2;
    goto out;
  } else if (o->type != BITMAP) {
    return 0;
  }
  put16(b + 2, o->w);
  put16(b + 4, o->h);
  put16(b + 6, o->mono ? (o->w + 15) / 16 * 2 : (o->w * 4 + 15) / 16 * 2);
  b[8] = 1;
  b[9] = o->mono ? 1 : 4;
out:;
  int n = SDL_clamp(I(4), 0, size);
  memcpy(P(0), b, n);
  return n;
}

static uint32_t GetStockObject(uint8_t *a) { return stock_object(W(0)); }

static uint8_t *unpack(const uint8_t *p, const uint8_t *end, int w, int h,
                       int bits) {
  uint8_t *out = calloc(w, h);
  for (int x = 0, y = 0; out && p + 2 <= end && y < h;) {
    int n = p[0], v = p[1];
    p += 2;
    if (n) {
      for (int i = 0; i < n; i++, x++)
        if (x < w)
          out[y * w + x] = bits == 8 ? v : i & 1 ? v & 15 : v >> 4;
    } else if (v == 0) {
      x = 0, y++;
    } else if (v == 1) {
      break;
    } else if (v == 2) {
      if (p + 2 > end)
        break;
      x += p[0], y += p[1], p += 2;
    } else {
      int bytes = bits == 8 ? v : (v + 1) / 2;
      if (p + bytes > end)
        break;
      for (int i = 0; i < v; i++, x++)
        if (x < w)
          out[y * w + x] = bits == 8 ? p[i]
                           : i & 1   ? p[i / 2] & 15
                                     : p[i / 2] >> 4;
      p += (bytes + 1) & ~1;
    }
  }
  return out;
}

static uint16_t from_dib(const uint8_t *p, uint32_t size, const uint8_t *pixels,
                         int tall, const Object *d, bool indexes) {
  int w, h, bits, ncolors, map[256] = {0};
  if (!p || size < 12)
    return 0;
  uint32_t header = get32(p);
  bool core = header == 12;
  if (!core && (size < 40 || header < 40 || get32(p + 16) > 2))
    return 0;
  int packed = core ? 0 : get32(p + 16);
  w = core ? get16(p + 4) : get32(p + 4),
  h = core ? get16(p + 6) : get32(p + 8), bits = get16(p + (core ? 10 : 14));
  if (tall)
    h = tall;
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
      (bits != 1 && bits != 4 && bits != 8 && bits != 24))
    return 0;
  if (packed && bits != (packed == 1 ? 8 : 4))
    return 0;
  ncolors = bits == 24               ? 0
            : !core && get32(p + 32) ? SDL_min(get32(p + 32), 1u << bits)
                                     : 1u << bits;
  uint32_t stride = (w * bits + 31) / 32 * 4,
           start = header + ncolors * (indexes ? 2
                                       : core  ? 3
                                               : 4);
  if (header > size || start > size ||
      (!pixels && !packed && (uint64_t)start + (uint64_t)stride * h > size))
    return 0;
  const uint8_t *end = pixels ? pixels + stride * h * 2 : p + size;
  if (!pixels)
    pixels = p + start;
  uint8_t *plain = packed ? unpack(pixels, end, w, h, bits) : NULL;
  if (packed && !plain)
    return 0;
  for (int i = 0; i < ncolors; i++) {
    const uint8_t *c = p + header + i * (core ? 3 : 4);
    map[i] = indexes
                 ? index_of(d, 0x01000000 | get16(p + header + i * 2), false)
                 : nearest(c[2], c[1], c[0], 16);
  }
  bool mono = bits == 1 && map[0] == BLACK && map[1] == WHITE;
  uint16_t b = new_bitmap(w, h, mono);
  if (!b) {
    free(plain);
    return 0;
  }
  uint8_t *px = object(b, BITMAP)->px;
  for (int i = 0; plain && i < w * h; i++)
    px[i] = map[plain[(h - 1 - i / w) * w + i % w]];
  free(plain);
  if (packed)
    return b;
  for (int y = 0; y < h; y++) {
    const uint8_t *from = pixels + (h - 1 - y) * stride;
    for (int x = 0; x < w; x++) {
      if (bits == 24) {
        px[y * w + x] =
            nearest(from[x * 3 + 2], from[x * 3 + 1], from[x * 3], 16);
        continue;
      }
      int v =
          from[x * bits / 8] >> (8 - bits - x * bits % 8) & ((1 << bits) - 1);
      px[y * w + x] = mono ? v : map[v];
    }
  }
  return b;
}

static uint32_t LoadBitmap(uint8_t *a) {
  uint32_t size;
  uint8_t *p = W(4) ? find_resource(W(4), 2, D(0), &size) : NULL;
  return p ? from_dib(p, size, NULL, 0, NULL, false) : 0;
}

static uint32_t GetBitmapBits(uint8_t *a) {
  Object *o = object(W(8), BITMAP);
  uint8_t *to = P(0);
  uint32_t size = D(4), stride, n = 0;
  if (!o || !to || !o->mono)
    return 0;
  stride = (o->w + 15) / 16 * 2;
  for (int y = 0; y < o->h; y++)
    for (uint32_t k = 0; k < stride && n < size; k++, n++) {
      to[n] = 0;
      for (int i = 0; i < 8 && (int)k * 8 + i < o->w; i++)
        to[n] |= o->px[y * o->w + k * 8 + i] << (7 - i);
    }
  return n;
}

static uint32_t StretchDIBits(uint8_t *a) {
  static uint8_t row[8192], used[256], map[256];
  static uint16_t from[8192];
  Object *d = object(W(30), DC), *b = d ? object(d->bitmap, BITMAP) : NULL;
  int sh = I(14), sw = I(16), sy = I(18), sx = I(20), h = I(22), w = I(24),
      y = I(26), x = I(28), slots = 16;
  uint8_t *info = P(6), *bits = P(10), *colors = info + get32(info);
  int iw = get32(info + 4), ih = get32(info + 8);
  uint32_t stride = (iw + 3) & ~3;
  if (!b || !bits)
    return 0;
  if (get16(info + 14) != 8 || get32(info + 16) || w <= 0 || h <= 0 ||
      sw <= 0 || sh <= 0 || d->ww != d->vw || W(4) || (D(0) != 0xcc0020)) {
    uint16_t t = from_dib(info, 1 << 20, bits, 0, d, W(4)),
             m = t ? new_dc(t) : 0;
    if (!m)
      return 0;
    stretch(W(30), x, y, w, h, m, sx, object(t, BITMAP)->h - sy - sh, sw, sh,
            D(0));
    free(object(t, BITMAP)->px);
    *object(t, BITMAP) = (Object){0};
    gdi_release(m);
    return sh;
  }
  x = across(d, x), y = down(d, y);
  if (iw <= 0 || iw > 8192 || ih <= 0 || sx < 0 || sy < 0 || sx + sw > iw ||
      sy + sh > ih)
    return 0;
  if (D(10) % 65536 + (uint64_t)stride * ih > segment_size(W(12)))
    return 0;
  memset(used, 0, sizeof(used));
  for (int i = 0; i < ih; i++)
    for (int k = 0; k < iw; k++)
      used[bits[i * stride + k]] = 1;
  for (int i = 0; i < 256; i++) {
    uint8_t *c = colors + i * 4;
    if (!used[i])
      continue;
    if (b != object(screen_bitmap, BITMAP) || slots == 256) {
      map[i] = nearest(c[2], c[1], c[0], slots);
      continue;
    }
    palette[slots] = c[2] << 16 | c[1] << 8 | c[0];
    map[i] = slots++;
    recolor = true;
  }
  follow(d);
  x += d->x, y += d->y;
  int left = SDL_max(x, d->clip.left), right = SDL_min(x + w, d->clip.right);
  int top = SDL_max(y, d->clip.top), bottom = SDL_min(y + h, d->clip.bottom),
      last = -1;
  if (left >= right || top >= bottom || right - left > (int)sizeof(row))
    return sh;
  for (int i = left; i < right; i++)
    from[i - left] = sx + (i - x) * sw / w;
  for (int i = top; i < bottom; i++) {
    int line = sy + sh - 1 - (i - y) * sh / h;
    const uint8_t *p = bits + line * stride;
    for (int k = 0; line != last && k < right - left; k++)
      row[k] = map[p[from[k]]];
    last = line;
    span(d, b, left, i, right - left, row, 0, 0xcc);
  }
  touch(d, left, top, right - left, bottom - top);
  return sh;
}

static uint32_t FillRect(uint8_t *a) {
  gdi_fill(W(6), *(Rect16 *)P(2), W(0));
  return 1;
}

static uint32_t FrameRect(uint8_t *a) {
  Rect16 r = *(Rect16 *)P(2);
  gdi_fill(W(6), (Rect16){r.left, r.top, r.right, r.top + 1}, W(0));
  gdi_fill(W(6), (Rect16){r.left, r.bottom - 1, r.right, r.bottom}, W(0));
  gdi_fill(W(6), (Rect16){r.left, r.top, r.left + 1, r.bottom}, W(0));
  gdi_fill(W(6), (Rect16){r.right - 1, r.top, r.right, r.bottom}, W(0));
  return 1;
}

uint16_t gdi_color(uint32_t rgb) {
  static uint16_t brushes[16];
  int i = index_of(NULL, rgb, false);
  if (!brushes[i]) {
    brushes[i] = new_object(BRUSH);
    Object *o = object(brushes[i], BRUSH);
    if (!o)
      return stock_object(0);
    o->stock = 1, o->color = i, o->rgb = color_of(i);
  }
  return brushes[i];
}

void gdi_ink(uint16_t dc, uint32_t ink, uint32_t paper, bool opaque) {
  Object *d = object(dc, DC);
  if (d)
    d->ink = ink, d->paper = paper, d->opaque = opaque;
}

uint16_t gdi_font(uint16_t dc, uint16_t font) {
  Object *d = object(dc, DC);
  uint16_t old = d ? d->font : 0;
  if (d && object(font, FONT))
    d->font = font;
  return old;
}

static void dot(Object *d, Object *b, int x, int y, int size, int c, int rop) {
  for (int i = 0; i < size; i++) {
    int l = SDL_max(x - size / 2, d->clip.left),
        r = SDL_min(x - size / 2 + size, d->clip.right), row = y - size / 2 + i;
    if (l < r && row >= d->clip.top && row < d->clip.bottom)
      span(d, b, l, row, r - l, NULL, c, rop);
  }
}

static void line(Object *d, Object *b, Point p, Point q, bool last) {
  const Object *pen = object(d->pen, PEN);
  int c = pen ? tool_color(d, pen, b->mono) : -1, rop = rop3(d->rop),
      size = pen ? SDL_max(pen->w, 1) : 1;
  int dx = abs(q.x - p.x), dy = -abs(q.y - p.y), sx = p.x < q.x ? 1 : -1,
      sy = p.y < q.y ? 1 : -1, e = dx + dy;
  if (c < 0)
    return;
  touch(d, SDL_max(SDL_min(p.x, q.x) - size, 0),
        SDL_max(SDL_min(p.y, q.y) - size, 0), dx + 2 * size + 1,
        -dy + 2 * size + 1);
  if (size == 1 && !dy && !pen->style) {
    int l = SDL_max(sx > 0 ? p.x : q.x + !last, d->clip.left),
        r = SDL_min(sx > 0 ? q.x + last : p.x + 1, d->clip.right);
    if (l < r && p.y >= d->clip.top && p.y < d->clip.bottom)
      span(d, b, l, p.y, r - l, NULL, c, rop);
    return;
  }
  for (int i = 0; p.x != q.x || p.y != q.y || last; i++) {
    if (!pen->style || pen->style > 4 || i % 6 < 4)
      dot(d, b, p.x, p.y, size, c, rop);
    if (p.x == q.x && p.y == q.y)
      break;
    int e2 = 2 * e;
    if (e2 >= dy)
      e += dy, p.x += sx;
    if (e2 <= dx)
      e += dx, p.y += sy;
  }
}

static bool target(uint16_t h, Object **d, Object **b) {
  *d = object(h, DC);
  *b = *d ? object((*d)->bitmap, BITMAP) : NULL;
  if (*b)
    follow(*d);
  return *b != NULL;
}

static Point spot(const Object *d, int x, int y) {
  return (Point){across(d, x) + d->x, down(d, y) + d->y};
}

static bool edge(int w, int h, int rx, int ry, int y, int *from, int *to) {
  double off = y < ry ? ry - y - .5 : y >= h - ry ? y - (h - ry) + .5 : 0;
  if (w <= 0 || h <= 0 || y < 0 || y >= h)
    return false;
  int in =
      ry && off
          ? (int)(rx -
                  rx * sqrt(SDL_max(0, 1 - off * off / ((double)ry * ry))) + .5)
          : 0;
  *from = in, *to = w - in;
  return *from < *to;
}

static uint32_t shape(uint16_t dc, int l, int t, int r, int bottom, int rx,
                      int ry) {
  Object *d, *b;
  if (!target(dc, &d, &b))
    return 0;
  Point p = spot(d, l, t), q = spot(d, r, bottom);
  l = SDL_min(p.x, q.x), r = SDL_max(p.x, q.x), t = SDL_min(p.y, q.y),
  bottom = SDL_max(p.y, q.y);
  const Object *pen = object(d->pen, PEN), *br = object(d->brush, BRUSH);
  int w = r - l, h = bottom - t, size = pen ? SDL_max(pen->w, 1) : 1,
      c = pen ? tool_color(d, pen, b->mono) : -1, rop = rop3(d->rop);
  if (rx < 0)
    rx = (w + 1) / 2, ry = (h + 1) / 2;
  rx = SDL_min(rx, (w + 1) / 2), ry = SDL_min(ry, (h + 1) / 2);
  Object ink = {.color = BLACK};
  if (c >= 0)
    ink = *pen;
  else
    size = 0;
  for (int y = SDL_max(0, d->clip.top - t); y < h && t + y < d->clip.bottom;
       y++) {
    int from, to, a, z;
    if (!edge(w, h, rx, ry, y, &from, &to))
      continue;
    bool inside = edge(w - 2 * size, h - 2 * size, SDL_max(rx - size, 0),
                       SDL_max(ry - size, 0), y - size, &a, &z);
    a += size, z += size;
    if (!inside)
      a = z = to;
    if (size) {
      brushed(d, b, &ink, l + from, t + y, a - from, NULL, rop);
      brushed(d, b, &ink, l + z, t + y, to - z, NULL, rop);
    }
    if (inside && br && br->color >= 0)
      brushed(d, b, br, l + a, t + y, z - a, NULL, rop);
  }
  touch(d, SDL_max(l, 0), SDL_max(t, 0), w, h);
  return 1;
}

static int by_value(const void *a, const void *b) {
  return *(const int *)a - *(const int *)b;
}

static void polygon(Object *d, Object *b, const Point *p, int n) {
  const Object *br = object(d->brush, BRUSH);
  int top = INT32_MAX, bottom = INT32_MIN, left = INT32_MAX, right = INT32_MIN;
  static int at[MAXPOINTS];
  for (int i = 0; i < n; i++) {
    top = SDL_min(top, p[i].y), bottom = SDL_max(bottom, p[i].y);
    left = SDL_min(left, p[i].x), right = SDL_max(right, p[i].x);
  }
  for (int y = SDL_max(top, d->clip.top);
       br && br->color >= 0 && y < bottom && y < d->clip.bottom; y++) {
    int k = 0;
    for (int i = 0; i < n; i++) {
      Point u = p[i], v = p[(i + 1) % n];
      if ((u.y <= y) != (v.y <= y))
        at[k++] =
            u.x + (int)floor((y - u.y + .5) * (v.x - u.x) / (v.y - u.y) + .5);
    }
    qsort(at, k, sizeof(*at), by_value);
    for (int i = 0; i + 1 < k; i += 2)
      brushed(d, b, br, at[i], y, at[i + 1] - at[i], NULL, rop3(d->rop));
  }
  for (int i = 0; i < n; i++)
    line(d, b, p[i], p[(i + 1) % n], false);
  if (n && right >= 0 && bottom >= 0)
    touch(d, SDL_max(left, 0), SDL_max(top, 0), right - SDL_max(left, 0) + 1,
          bottom - SDL_max(top, 0) + 1);
}

static uint32_t points(uint8_t *a, bool closed) {
  static Point p[MAXPOINTS];
  Object *d, *b;
  int n = SDL_min(W(0), MAXPOINTS);
  int16_t *from = P(2);
  if (!from || !target(W(6), &d, &b))
    return 0;
  for (int i = 0; i < n; i++)
    p[i] = spot(d, from[i * 2], from[i * 2 + 1]);
  if (closed)
    polygon(d, b, p, n);
  for (int i = 0; !closed && i + 1 < n; i++)
    line(d, b, p[i], p[i + 1], false);
  return 1;
}

static uint32_t arc(uint8_t *a, int kind) {
  Point p[200];
  Object *d, *b;
  if (!target(W(16), &d, &b))
    return 0;
  Point s = spot(d, I(14), I(12)), q = spot(d, I(10), I(8)),
        from = spot(d, I(6), I(4)), to = spot(d, I(2), I(0));
  double cx = (s.x + q.x - 1) / 2., cy = (s.y + q.y - 1) / 2.,
         rx = fabs(q.x - s.x - 1.) / 2, ry = fabs(q.y - s.y - 1.) / 2;
  if (rx < .5 || ry < .5)
    return 0;
  double u = atan2((cy - from.y) / ry, (from.x - cx) / rx),
         v = atan2((cy - to.y) / ry, (to.x - cx) / rx);
  if (v <= u)
    v += 2 * M_PI;
  int n = SDL_clamp((int)((rx + ry) * (v - u) / 4), 8, 190), k = 0;
  for (int i = 0; i <= n; i++) {
    double t = u + (v - u) * i / n;
    p[k++] = (Point){(int)floor(cx + rx * cos(t) + .5),
                     (int)floor(cy - ry * sin(t) + .5)};
  }
  if (kind == 1)
    p[k++] = (Point){(int)(cx + .5), (int)(cy + .5)};
  if (kind)
    polygon(d, b, p, k);
  for (int i = 0; !kind && i + 1 < k; i++)
    line(d, b, p[i], p[i + 1], false);
  return 1;
}

static uint32_t Arc(uint8_t *a) { return arc(a, 0); }
static uint32_t Pie(uint8_t *a) { return arc(a, 1); }
static uint32_t Chord(uint8_t *a) { return arc(a, 2); }
static uint32_t Polygon(uint8_t *a) { return points(a, true); }
static uint32_t Polyline(uint8_t *a) { return points(a, false); }
static uint32_t Rectangle(uint8_t *a) {
  return shape(W(8), I(6), I(4), I(2), I(0), 0, 0);
}
static uint32_t Ellipse(uint8_t *a) {
  return shape(W(8), I(6), I(4), I(2), I(0), -1, -1);
}
static uint32_t RoundRect(uint8_t *a) {
  return shape(W(12), I(10), I(8), I(6), I(4), abs(I(2)) / 2, abs(I(0)) / 2);
}

static uint32_t MoveTo(uint8_t *a) {
  Object *d = object(W(4), DC);
  if (!d)
    return 0;
  uint32_t old = (uint16_t)d->px0 | d->py0 << 16;
  d->px0 = I(2), d->py0 = I(0);
  return old;
}

static uint32_t LineTo(uint8_t *a) {
  Object *d, *b;
  if (!target(W(4), &d, &b))
    return 0;
  line(d, b, spot(d, d->px0, d->py0), spot(d, I(2), I(0)), false);
  d->px0 = I(2), d->py0 = I(0);
  return 1;
}

static uint32_t SetPixel(uint8_t *a) {
  Object *d, *b;
  if (!target(W(8), &d, &b))
    return 0xffffffff;
  Point p = spot(d, I(6), I(4));
  int c = index_of(d, D(0), b->mono);
  if (p.x < d->clip.left || p.x >= d->clip.right || p.y < d->clip.top ||
      p.y >= d->clip.bottom)
    return 0xffffffff;
  span(d, b, p.x, p.y, 1, NULL, c, SOLID);
  touch(d, p.x, p.y, 1, 1);
  return color_of(b->mono && c ? WHITE : c);
}

static uint32_t GetPixel(uint8_t *a) {
  Object *d, *b;
  if (!target(W(4), &d, &b))
    return 0xffffffff;
  Point p = spot(d, I(2), I(0));
  if (p.x < d->clip.left || p.x >= d->clip.right || p.y < d->clip.top ||
      p.y >= d->clip.bottom)
    return 0xffffffff;
  int c = b->px[p.y * b->w + p.x];
  return color_of(b->mono && c ? WHITE : c);
}

static uint32_t flood(uint16_t dc, int x, int y, uint32_t c, bool same) {
  Object *d, *b;
  if (!target(dc, &d, &b))
    return 0;
  Point p = spot(d, x, y), *stack;
  const Object *br = object(d->brush, BRUSH);
  int stop = index_of(d, c, b->mono), n = 0,
      room = (d->clip.right - d->clip.left) * (d->clip.bottom - d->clip.top);
  if (!br || room <= 0 || !(stack = malloc(room * sizeof(*stack))))
    return 0;
  uint8_t *seen = calloc(b->w, b->h);
  const int dirs[][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  for (int first = 1; seen && (first || n); first = 0) {
    Point at = first ? p : stack[--n];
    if (!first)
      brushed(d, b, br, at.x, at.y, 1, NULL, rop3(d->rop));
    for (int i = !first; i < (first ? 1 : 5); i++) {
      Point q = {at.x + dirs[i][0], at.y + dirs[i][1]};
      if (q.x < d->clip.left || q.x >= d->clip.right || q.y < d->clip.top ||
          q.y >= d->clip.bottom || seen[q.y * b->w + q.x])
        continue;
      if ((b->px[q.y * b->w + q.x] == stop) != same)
        continue;
      seen[q.y * b->w + q.x] = 1;
      stack[n++] = q;
    }
  }
  free(seen);
  free(stack);
  touch(d, d->clip.left, d->clip.top, d->clip.right - d->clip.left,
        d->clip.bottom - d->clip.top);
  return 1;
}

static uint32_t FloodFill(uint8_t *a) {
  return flood(W(8), I(6), I(4), D(0), false);
}
static uint32_t ExtFloodFill(uint8_t *a) {
  return flood(W(10), I(8), I(6), D(2), W(0));
}

static uint16_t new_pen(int style, int w, uint32_t rgb) {
  uint16_t h = new_object(PEN);
  Object *o = object(h, PEN);
  if (o) {
    o->style = style == 6 ? 0 : style, o->w = SDL_clamp(w, 0, 64), o->rgb = rgb;
    o->color = style == 5 ? -1 : index_of(NULL, rgb, false);
  }
  return h;
}

static uint16_t new_brush(int style, uint32_t rgb, uint16_t hatch) {
  static const uint8_t lines[][8] = {
      {0xff, 0xff, 0xff, 0, 0xff, 0xff, 0xff, 0xff},
      {0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7},
      {0xfe, 0xfd, 0xfb, 0xf7, 0xef, 0xdf, 0xbf, 0x7f},
      {0x7f, 0xbf, 0xdf, 0xef, 0xf7, 0xfb, 0xfd, 0xfe},
      {0xf7, 0xf7, 0xf7, 0, 0xf7, 0xf7, 0xf7, 0xf7},
      {0x7e, 0xbd, 0xdb, 0xe7, 0xe7, 0xdb, 0xbd, 0x7e},
  };
  uint16_t h = new_object(BRUSH);
  Object *o = object(h, BRUSH),
         *from = style == 3 ? object(hatch, BITMAP) : NULL;
  if (!o)
    return 0;
  o->color = style == 1 ? -1 : index_of(NULL, rgb, false), o->rgb = rgb;
  if (from) {
    o->pattern = new_bitmap(from->w, from->h, from->mono);
    if (object(o->pattern, BITMAP))
      memcpy(object(o->pattern, BITMAP)->px, from->px, from->w * from->h);
    o->color = 0;
  } else if (style == 2) {
    uint16_t p = new_bitmap(8, 8, false);
    Object *b = object(p, BITMAP);
    for (int i = 0; b && i < 64; i++)
      b->px[i] = lines[hatch % 6][i / 8] >> (7 - i % 8) & 1 ? WHITE : o->color;
    o->pattern = p;
    o->color = SDL_max(o->color, 0);
  }
  return h;
}

static uint16_t new_font(int height, int pitch, const char *face) {
  uint16_t h = new_object(FONT);
  Object *o = object(h, FONT);
  if (o) {
    o->h = SDL_clamp((abs(height) + 3) / LINE / 2 + (abs(height) >= 24), 1, 8);
    if (abs(height) < 24)
      o->h = abs(height) >= 18 ? 2 : 1;
    else
      o->h = SDL_clamp((abs(height) + 4) / 10, 2, 8);
    o->fixed = (pitch & 3) == 1 || (face && !strncasecmp(face, "Courier", 7)) ||
               (face && !strncasecmp(face, "Terminal", 8));
  }
  return h;
}

static uint32_t CreatePen(uint8_t *a) { return new_pen(I(6), I(4), D(0)); }
static uint32_t CreatePenIndirect(uint8_t *a) {
  uint8_t *p = P(0);
  return new_pen(get16(p), get16(p + 2), get32(p + 6));
}
static uint32_t CreateSolidBrush(uint8_t *a) { return new_brush(0, D(0), 0); }
static uint32_t CreateHatchBrush(uint8_t *a) {
  return new_brush(2, D(0), W(4));
}
static uint32_t CreatePatternBrush(uint8_t *a) {
  return object(W(0), BITMAP) ? new_brush(3, 0, W(0)) : 0;
}
static uint32_t CreateBrushIndirect(uint8_t *a) {
  uint8_t *p = P(0);
  return new_brush(get16(p), get32(p + 2), get16(p + 6));
}
static uint32_t CreateFont(uint8_t *a) { return new_font(I(26), a[4], P(0)); }
static uint32_t CreateFontIndirect(uint8_t *a) {
  uint8_t *p = P(0);
  return new_font((int16_t)get16(p), p[17], (char *)p + 18);
}

static uint16_t new_region(Rect16 r) {
  uint16_t h = new_object(REGION);
  if (h)
    object(h, REGION)->region = r;
  return h;
}

static uint32_t CreateRectRgn(uint8_t *a) {
  return new_region((Rect16){I(6), I(4), I(2), I(0)});
}
static uint32_t CreateRectRgnIndirect(uint8_t *a) {
  return new_region(*(Rect16 *)P(0));
}

static uint32_t SelectClipRgn(uint8_t *a) {
  Object *d = object(W(2), DC), *r = object(W(0), REGION);
  if (!d)
    return 0;
  d->cut = r != NULL;
  if (r)
    d->region = r->region;
  return 2;
}

static uint32_t IntersectClipRect(uint8_t *a) {
  Object *d = object(W(8), DC);
  if (!d)
    return 0;
  Rect16 r = {across(d, I(6)), down(d, I(4)), across(d, I(2)), down(d, I(0))};
  if (d->cut)
    r = (Rect16){SDL_max(r.left, d->region.left), SDL_max(r.top, d->region.top),
                 SDL_min(r.right, d->region.right),
                 SDL_min(r.bottom, d->region.bottom)};
  d->region = r, d->cut = true;
  return 2;
}

static uint32_t GetClipBox(uint8_t *a) {
  Object *d = object(W(4), DC);
  if (!d)
    return 0;
  follow(d);
  *(Rect16 *)P(0) = (Rect16){d->clip.left - d->x, d->clip.top - d->y,
                             d->clip.right - d->x, d->clip.bottom - d->y};
  return 2;
}

#define SETTER(name, field)                                                    \
  static uint32_t name(uint8_t *a) {                                           \
    Object *d = object(W(2), DC);                                              \
    uint32_t old = d ? d->field : 0;                                           \
    if (d)                                                                     \
      d->field = W(0);                                                         \
    return old;                                                                \
  }
#define GETTER(name, field)                                                    \
  static uint32_t name(uint8_t *a) {                                           \
    Object *d = object(W(0), DC);                                              \
    return d ? d->field : 0;                                                   \
  }
#define COLOR(name, field)                                                     \
  static uint32_t name(uint8_t *a) {                                           \
    Object *d = object(W(4), DC);                                              \
    uint32_t old = d ? d->field : 0;                                           \
    if (d)                                                                     \
      d->field = D(0);                                                         \
    return old;                                                                \
  }
#define PLACE(name, u, v)                                                      \
  static uint32_t name(uint8_t *a) {                                           \
    Object *d = object(W(4), DC);                                              \
    uint32_t old = d ? (uint16_t)d->u | d->v << 16 : 0;                        \
    if (d)                                                                     \
      d->u = I(2), d->v = I(0);                                                \
    return old;                                                                \
  }
#define EXTENT(name, u, v)                                                     \
  static uint32_t name(uint8_t *a) {                                           \
    Object *d = object(W(4), DC);                                              \
    uint32_t old = d ? (uint16_t)d->u | d->v << 16 : 0;                        \
    if (d && I(2) && I(0) && (d->map == 7 || d->map == 8))                     \
      d->u = I(2), d->v = I(0);                                                \
    return old;                                                                \
  }
SETTER(SetROP2, rop)
SETTER(SetTextAlign, align)
GETTER(GetROP2, rop)
GETTER(GetTextAlign, align)
GETTER(GetMapMode, map)
GETTER(GetTextColor, ink)
GETTER(GetBkColor, paper)
COLOR(SetTextColor, ink)
COLOR(SetBkColor, paper)
PLACE(SetWindowOrg, wx, wy)
PLACE(SetViewportOrg, vx, vy)
EXTENT(SetWindowExt, ww, wh)
EXTENT(SetViewportExt, vw, vh)

static uint32_t SetBkMode(uint8_t *a) {
  Object *d = object(W(2), DC);
  int old = d ? d->opaque + 1 : 0;
  if (d)
    d->opaque = W(0) == 2;
  return old;
}

static uint32_t GetBkMode(uint8_t *a) {
  Object *d = object(W(0), DC);
  return d ? d->opaque + 1 : 0;
}

static uint32_t SetMapMode(uint8_t *a) {
  static const int units[] = {0, 1, 254, 2540, 100, 1000, 1440};
  Object *d = object(W(2), DC);
  int old = d ? d->map : 0, m = W(0);
  if (!d || m < 1 || m > 8)
    return 0;
  d->map = m;
  if (m == 8 || m == old)
    return old;
  d->ww = d->wh = d->vw = d->vh = 1;
  if (m > 1 && m < 7)
    d->ww = d->wh = units[m], d->vw = 96, d->vh = -96;
  return old;
}

static uint32_t convert(uint8_t *a, bool back) {
  Object *d = object(W(6), DC);
  int16_t *p = P(2);
  for (int i = 0; d && p && i < I(0); i++, p += 2) {
    p[0] = back ? (p[0] - d->vx) * d->ww / d->vw + d->wx : across(d, p[0]);
    p[1] = back ? (p[1] - d->vy) * d->wh / d->vh + d->wy : down(d, p[1]);
  }
  return d != NULL;
}

static uint32_t DPtoLP(uint8_t *a) { return convert(a, true); }
static uint32_t LPtoDP(uint8_t *a) { return convert(a, false); }

static uint32_t SaveDC(uint8_t *a) {
  Object *d = object(W(0), DC), *s = d ? malloc(sizeof(*s)) : NULL;
  int n = 1;
  if (!s)
    return 0;
  *s = *d;
  d->saved = s;
  while ((s = s->saved))
    n++;
  return n;
}

static uint32_t RestoreDC(uint8_t *a) {
  Object *d = object(W(2), DC);
  int n = 0, to = I(0);
  for (Object *s = d ? d->saved : NULL; s; s = s->saved)
    n++;
  if (to < 0)
    to += n + 1;
  if (to < 1 || to > n)
    return 0;
  for (; n >= to; n--) {
    Object *s = d->saved;
    *d = *s;
    free(s);
  }
  return 1;
}

static uint32_t CreatePalette(uint8_t *a) {
  uint8_t *p = P(0);
  uint16_t h = new_object(PALETTE);
  Object *o = object(h, PALETTE);
  int n = p ? SDL_min(get16(p + 2), 1024) : 0;
  if (!o)
    return 0;
  o->w = n;
  o->px = malloc(n * 3 + 1);
  for (int i = 0; o->px && i < n; i++)
    memcpy(o->px + i * 3, p + 4 + i * 4, 3);
  if (!o->px)
    o->type = 0;
  return o->px ? h : 0;
}

static uint32_t AnimatePalette(uint8_t *a) {
  Object *o = object(W(8), PALETTE);
  uint8_t *p = P(0);
  for (int i = 0; o && !o->stock && p && i < W(4) && W(6) + i < o->w; i++)
    memcpy(o->px + (W(6) + i) * 3, p + i * 4, 3);
  return o ? W(4) : 0;
}

static uint32_t GetPaletteEntries(uint8_t *a) {
  Object *o = object(W(8), PALETTE);
  uint8_t *p = P(0);
  int n = 0;
  for (; o && p && n < W(4) && W(6) + n < o->w; n++) {
    memcpy(p + n * 4, o->px + (W(6) + n) * 3, 3);
    p[n * 4 + 3] = 0;
  }
  return n;
}

static uint32_t GetNearestPaletteIndex(uint8_t *a) {
  Object *o = object(W(4), PALETTE);
  int best = 0, most = INT32_MAX;
  for (int i = 0; o && i < o->w; i++) {
    int dr = o->px[i * 3] - a[0], dg = o->px[i * 3 + 1] - a[1],
        db = o->px[i * 3 + 2] - a[2], v = dr * dr + dg * dg + db * db;
    if (v < most)
      most = v, best = i;
  }
  return best;
}

static uint32_t SelectPalette(uint8_t *a) {
  Object *d = object(W(4), DC);
  uint16_t old = d ? d->palette : 0;
  if (!d || !object(W(2), PALETTE))
    return 0;
  d->palette = W(2);
  return old;
}

static uint32_t RealizePalette(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t UnrealizeObject(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t SetBrushOrg(uint8_t *a) {
  (void)a;
  return 0;
}
static uint32_t SetStretchBltMode(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t SetPolyFillMode(uint8_t *a) {
  (void)a;
  return 1;
}
static uint32_t GetNearestColor(uint8_t *a) {
  return color_of(index_of(object(W(4), DC), D(0), false));
}
static uint32_t CreateIC(uint8_t *a) {
  (void)a;
  return gdi_window_dc(0, NULL);
}

static uint32_t Escape(uint8_t *a) {
  (void)a;
  return 0;
}

static uint32_t MulDiv(uint8_t *a) {
  int32_t n = I(4) * I(2), by = I(0);
  if (!by)
    return 0x8000;
  n = (n + ((n < 0) == (by < 0) ? 1 : -1) * abs(by) / 2) / by;
  return n > 32767 || n < -32767 ? 0x8000 : n & 0xffff;
}

static uint32_t CreateDIBitmap(uint8_t *a) {
  Object *d = object(W(18), DC);
  uint8_t *header = P(14), *info = P(2);
  if (D(10) & 4 && P(6) && info)
    return from_dib(info, 1 << 20, P(6), 0, d, W(0));
  return header
             ? new_bitmap(
                   get32(header) == 12 ? get16(header + 4) : get32(header + 4),
                   get32(header) == 12 ? get16(header + 6) : get32(header + 8),
                   false)
             : 0;
}

static uint32_t CreateBitmapIndirect(uint8_t *a) {
  uint8_t *p = P(0), b[12];
  put32(b, get32(p + 10)), b[4] = p[9], b[5] = b[7] = 0, b[6] = p[8];
  put16(b + 8, get16(p + 4)), put16(b + 10, get16(p + 2));
  return CreateBitmap(b);
}

static uint32_t SetBitmapBits(uint8_t *a) {
  Object *o = object(W(8), BITMAP);
  uint8_t *from = P(0);
  uint32_t size = D(4);
  int stride =
      o ? o->mono ? (o->w + 15) / 16 * 2 : (o->w * 4 + 15) / 16 * 2 : 0;
  for (int y = 0; o && from && y < o->h && (uint32_t)((y + 1) * stride) <= size;
       y++)
    for (int x = 0; x < o->w; x++)
      o->px[y * o->w + x] =
          o->mono ? from[y * stride + x / 8] >> (7 - x % 8) & 1
                  : from[y * stride + x / 2] >> (x % 2 ? 0 : 4) & 15;
  return o ? size : 0;
}

static uint32_t SetDIBitsToDevice(uint8_t *a) {
  Object *d = object(W(26), DC);
  uint8_t *info = P(2);
  uint16_t t = d && info && P(6) ? from_dib(info, 1 << 20, P(6), W(10), d, W(0))
                                 : 0,
           m = t ? new_dc(t) : 0;
  if (!m)
    return 0;
  stretch(W(26), I(24), I(22), I(20), I(18), m, I(16), W(10) - I(14) - I(18),
          I(20), I(18), 0xcc0020);
  free(object(t, BITMAP)->px);
  *object(t, BITMAP) = (Object){0};
  gdi_release(m);
  return W(10);
}

static uint32_t ExtTextOut(uint8_t *a) {
  Object *d = object(W(20), DC);
  Rect16 *r = P(10);
  if (!d)
    return 0;
  if (r && W(14) & 2)
    gdi_fill(W(20), *r, gdi_color(d->paper));
  Rect16 was = d->region;
  bool cut = d->cut;
  if (r && W(14) & 4) {
    uint8_t b[10];
    put16(b, r->bottom), put16(b + 2, r->right), put16(b + 4, r->top),
        put16(b + 6, r->left), put16(b + 8, W(20));
    IntersectClipRect(b);
  }
  if (P(6))
    write_text(W(20), I(18), I(16), P(6), W(4));
  d->region = was, d->cut = cut;
  return 1;
}

static uint32_t GetTabbedTextExtent(uint8_t *a) {
  uint8_t *s = P(8), *end = s + I(6);
  int16_t *tabs = P(0);
  int x = 0, count = W(4), step = count == 1 && tabs ? tabs[0] : 48;
  if (!object(W(12), DC) || !s)
    return 0;
  for (int tab = 0; s < end; s++, tab++) {
    uint8_t *stop = memchr(s, '\t', end - s);
    x += text(W(12), false, 0, 0, s, (stop ? stop : end) - s);
    if (!stop)
      break;
    s = stop;
    int next = count > 1 && tabs && tab < count ? tabs[tab] : 0;
    while (next <= x)
      next += SDL_max(step, 8);
    x = next;
  }
  return (uint16_t)x | text_height(W(12)) << 16;
}

static uint32_t TabbedTextOut(uint8_t *a) {
  uint8_t *s = P(10), *end = s + I(8);
  int16_t *tabs = P(2);
  int x = I(16), base = I(0), count = W(6), start = x;
  Object *d = object(W(18), DC);
  if (!d || !s)
    return 0;
  for (int tab = 0; s < end; s++, tab++) {
    uint8_t *stop = memchr(s, '\t', end - s);
    if (!stop)
      stop = end;
    write_text(W(18), x, I(14), s, stop - s);
    x += text(W(18), false, 0, 0, s, stop - s);
    s = stop;
    if (s == end)
      break;
    int step = count == 1 && tabs ? tabs[0] : 48, next = base;
    if (count > 1 && tabs && tab < count)
      next = base + tabs[tab];
    while (next <= x)
      next += SDL_max(step, 8);
    x = next;
  }
  return (uint16_t)(x - start) | text_height(W(18)) << 16;
}

static uint32_t DrawText(uint8_t *a) {
  return gdi_text(W(12), P(2), P(8), I(6), W(0));
}

static uint32_t InvertRect(uint8_t *a) {
  Rect16 *r = P(0);
  return blit(W(4), r->left, r->top, r->right - r->left, r->bottom - r->top, 0,
              0, 0, 0x550009);
}

static uint16_t make_icon(int w, int h, const uint8_t *px,
                          const uint8_t *mask) {
  uint16_t i = new_object(ICON);
  Object *o = object(i, ICON);
  if (!o || !(o->px = malloc(w * h * 2)))
    return 0;
  o->w = w, o->h = h;
  memcpy(o->px, px, w * h);
  memcpy(o->px + w * h, mask, w * h);
  return i;
}

uint16_t gdi_icon(uint16_t instance, uint32_t name) {
  uint32_t size;
  uint8_t *group = find_resource(instance, 14, name, &size), *p, px[64 * 64],
          mask[64 * 64];
  if (group && size >= 20) {
    int best = 0;
    for (int i = 0; i < get16(group + 4) && 6 + (i + 1) * 14u <= size; i++)
      if (group[6 + i * 14] == 32 && group[6 + i * 14 + 2] <= 16)
        best = i;
    p = find_resource(instance, 3, get16(group + 6 + best * 14 + 12), &size);
  } else {
    p = find_resource(instance, 3, name, &size);
  }
  if (!p || size < 40)
    return 0;
  int w = get32(p + 4), h = get32(p + 8) / 2, stride = (w + 31) / 32 * 4;
  uint16_t b = w > 0 && h > 0 && w <= 64 && h <= 64
                   ? from_dib(p, size, NULL, h, NULL, false)
                   : 0;
  Object *o = object(b, BITMAP);
  if (!o || size < (uint32_t)stride * h)
    return 0;
  uint32_t bpp = get16(p + 14), colors = get32(p + 32),
           at = get32(p) +
                (bpp > 8  ? 0
                 : colors ? colors
                          : 1u << bpp) *
                    4 +
                (w * bpp + 31) / 32 * 4 * h;
  uint8_t *bits = p + SDL_min(at, size - stride * h);
  for (int i = 0; i < w * h; i++) {
    px[i] = o->mono ? (o->px[i] ? WHITE : BLACK) : o->px[i];
    mask[i] = bits[(h - 1 - i / w) * stride + i % w / 8] >> (7 - i % w % 8) & 1;
  }
  free(o->px);
  *o = (Object){0};
  return make_icon(w, h, px, mask);
}

void gdi_draw_icon(uint16_t dc, int x, int y, uint16_t icon) {
  Object *d, *b, *o = object(icon, ICON);
  if (!o || !target(dc, &d, &b))
    return;
  Point p = spot(d, x, y);
  for (int i = 0; i < o->w * o->h; i++) {
    int at = p.x + i % o->w, row = p.y + i / o->w, c = o->px[i],
        through = o->px[o->w * o->h + i];
    if (at < d->clip.left || at >= d->clip.right || row < d->clip.top ||
        row >= d->clip.bottom || (through && !c))
      continue;
    span(d, b, at, row, 1, NULL, b->mono ? c == WHITE : c,
         through ? 0x5a : SOLID);
  }
  touch(d, SDL_max(p.x, 0), SDL_max(p.y, 0), o->w, o->h);
}

static uint32_t LoadIcon(uint8_t *a) {
  uint16_t i = W(4) ? gdi_icon(W(4), D(0)) : 0;
  return i ? i : 1;
}

static uint32_t DrawIcon(uint8_t *a) {
  gdi_draw_icon(W(6), I(4), I(2), W(0));
  return 1;
}

static uint32_t CreateIcon(uint8_t *a) {
  int w = I(14), h = I(12), n = a[8] * a[10];
  uint8_t *mask = P(4), *bits = P(0), px[64 * 64], cut[64 * 64];
  int stride = (w + 15) / 16 * 2, wide = (w * n + 15) / 16 * 2;
  if (w <= 0 || h <= 0 || w > 64 || h > 64 || !mask || !bits ||
      (n != 1 && n != 4))
    return 0;
  for (int i = 0; i < w * h; i++) {
    int x = i % w, y = i / w;
    cut[i] = mask[y * stride + x / 8] >> (7 - x % 8) & 1;
    px[i] = n == 1 ? (bits[y * wide + x / 8] >> (7 - x % 8) & 1) * WHITE
                   : bits[y * wide + x / 2] >> (x % 2 ? 0 : 4) & 15;
  }
  return make_icon(w, h, px, cut);
}

static Rect16 *region(uint16_t h) {
  Object *o = object(h, REGION);
  return o ? &o->region : NULL;
}

static uint32_t kind(const Rect16 *r) {
  return r->left < r->right && r->top < r->bottom ? 2 : 1;
}

static uint32_t CombineRgn(uint8_t *a) {
  Rect16 *to = region(W(6)), *p = region(W(4)), *q = region(W(2)), u, v = {0};
  int mode = W(0);
  if (!to || !p || (!q && mode != 5))
    return 0;
  u = *p;
  if (mode != 5)
    v = *q;
  if (mode == 1) {
    u = (Rect16){SDL_max(u.left, v.left), SDL_max(u.top, v.top),
                 SDL_min(u.right, v.right), SDL_min(u.bottom, v.bottom)};
  } else if (mode == 2 || mode == 3) {
    if (kind(&u) == 1)
      u = v;
    else if (kind(&v) == 2)
      u = (Rect16){SDL_min(u.left, v.left), SDL_min(u.top, v.top),
                   SDL_max(u.right, v.right), SDL_max(u.bottom, v.bottom)};
  }
  *to = u;
  return kind(to);
}

static uint32_t OffsetRgn(uint8_t *a) {
  Rect16 *r = region(W(4));
  if (!r)
    return 0;
  *r = (Rect16){r->left + I(2), r->top + I(0), r->right + I(2),
                r->bottom + I(0)};
  return kind(r);
}

static uint32_t PtInRegion(uint8_t *a) {
  Object *o = object(W(4), REGION);
  if (!o)
    return 0;
  Rect16 r = o->region;
  int x = I(2), y = I(0);
  if (x < r.left || x >= r.right || y < r.top || y >= r.bottom)
    return 0;
  int64_t w = r.right - r.left, h = r.bottom - r.top,
          dx = 2 * x + 1 - r.left - r.right, dy = 2 * y + 1 - r.top - r.bottom;
  return !o->style || dx * dx * h * h + dy * dy * w * w <= w * w * h * h;
}

static uint32_t GetRgnBox(uint8_t *a) {
  Rect16 *r = region(W(4));
  if (!r || !P(0))
    return 0;
  *(Rect16 *)P(0) = *r;
  return kind(r);
}

static uint32_t SetRectRgn(uint8_t *a) {
  Rect16 *r = region(W(8));
  if (r)
    *r = (Rect16){I(6), I(4), I(2), I(0)};
  return !!r;
}

static uint32_t EqualRgn(uint8_t *a) {
  Rect16 *p = region(W(2)), *q = region(W(0));
  return p && q && !memcmp(p, q, sizeof(*p));
}

static uint32_t RectInRegion(uint8_t *a) {
  Rect16 *r = region(W(4)), *q = P(0);
  return r && q && q->left < r->right && q->right > r->left &&
         q->top < r->bottom && q->bottom > r->top;
}

static uint32_t paint_region(uint16_t dc, uint16_t h, uint16_t brush,
                             uint32_t rop) {
  Object *d = object(dc, DC), *o = object(h, REGION);
  if (!d || !o)
    return 0;
  Rect16 r = o->region;
  uint16_t oldbrush = d->brush, oldpen = d->pen;
  d->brush = brush ? brush : d->brush;
  if (o->style && rop == 0xf00021) {
    uint8_t arg[10];
    d->pen = stock_object(8);
    put16(arg, r.bottom + 1), put16(arg + 2, r.right + 1),
        put16(arg + 4, r.top), put16(arg + 6, r.left), put16(arg + 8, dc);
    Ellipse(arg);
  } else {
    blit(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, 0, 0, 0, rop);
  }
  d->brush = oldbrush, d->pen = oldpen;
  return 1;
}

static uint32_t FillRgn(uint8_t *a) {
  return paint_region(W(4), W(2), W(0), 0xf00021);
}
static uint32_t PaintRgn(uint8_t *a) {
  return paint_region(W(2), W(0), 0, 0xf00021);
}
static uint32_t InvertRgn(uint8_t *a) {
  return paint_region(W(2), W(0), 0, 0x550009);
}

static uint32_t CreateEllipticRgn(uint8_t *a) {
  uint16_t h = new_region((Rect16){I(6), I(4), I(2), I(0)});
  if (h)
    object(h, REGION)->style = 1;
  return h;
}

static uint32_t CreateEllipticRgnIndirect(uint8_t *a) {
  uint16_t h = P(0) ? new_region(*(Rect16 *)P(0)) : 0;
  if (h)
    object(h, REGION)->style = 1;
  return h;
}

static uint32_t CreateRoundRectRgn(uint8_t *a) {
  return new_region((Rect16){I(10), I(8), I(6), I(4)});
}

static uint32_t CreatePolygonRgn(uint8_t *a) {
  const int16_t *p = P(4);
  if (!p || I(2) < 1)
    return 0;
  Rect16 r = {p[0], p[1], p[0], p[1]};
  for (int i = 1; i < I(2); i++) {
    r.left = SDL_min(r.left, p[i * 2]), r.right = SDL_max(r.right, p[i * 2]);
    r.top = SDL_min(r.top, p[i * 2 + 1]),
    r.bottom = SDL_max(r.bottom, p[i * 2 + 1]);
  }
  return new_region(r);
}

static uint32_t RectVisible(uint8_t *a) {
  Object *d = object(W(4), DC);
  const Rect16 *q = P(0);
  if (!d || !q)
    return 0;
  follow(d);
  Point p = spot(d, q->left, q->top), e = spot(d, q->right, q->bottom);
  return p.x < d->clip.right && e.x > d->clip.left && p.y < d->clip.bottom &&
         e.y > d->clip.top;
}

static uint32_t PtVisible(uint8_t *a) {
  Object *d = object(W(4), DC);
  if (!d)
    return 0;
  follow(d);
  Point p = spot(d, I(2), I(0));
  return p.x >= d->clip.left && p.x < d->clip.right && p.y >= d->clip.top &&
         p.y < d->clip.bottom;
}

static uint32_t ExcludeClipRect(uint8_t *a) { return object(W(8), DC) ? 3 : 0; }

static uint32_t SetDIBits(uint8_t *a) {
  Object *o = object(W(14), BITMAP), *d = object(W(16), DC);
  const uint8_t *info = P(2), *bits = P(6);
  int start = W(12), n = W(10);
  if (!o || !info || !bits || n < 1)
    return 0;
  uint16_t h = from_dib(info, 0x100000, bits, n, d, W(0) == 1);
  Object *s = object(h, BITMAP);
  for (int y = 0; s && y < n; y++) {
    int to = o->h - start - n + y;
    if (to < 0 || to >= o->h)
      continue;
    for (int x = 0; x < o->w && x < s->w; x++) {
      int c =
          s->mono ? (s->px[y * s->w + x] ? WHITE : BLACK) : s->px[y * s->w + x];
      o->px[to * o->w + x] = o->mono ? c == WHITE : c;
    }
  }
  if (s) {
    free(s->px);
    *s = (Object){0};
  }
  return n;
}

static uint32_t GetDIBits(uint8_t *a) {
  Object *o = object(W(14), BITMAP);
  uint8_t *info = P(2), *bits = P(6);
  int start = W(12), n = W(10);
  if (!o || !info || get32(info) < 40)
    return 0;
  int depth = get16(info + 14);
  if (!bits && !depth) {
    put32(info + 4, o->w), put32(info + 8, o->h);
    put16(info + 12, 1), put16(info + 14, depth = o->mono ? 1 : 4);
    put32(info + 16, 0), put32(info + 20, (o->w * depth + 31) / 32 * 4 * o->h);
    return o->h;
  }
  if (depth != 1 && depth != 4 && depth != 8 && depth != 24)
    return 0;
  int stride = (o->w * depth + 31) / 32 * 4,
      colors = depth == 24 ? 0 : 1 << depth;
  put32(info + 20, stride * o->h);
  for (int i = 0; i < colors; i++) {
    if (W(0) == 1)
      put16(info + 40 + i * 2, i);
    else
      put32(info + 40 + i * 4, depth == 1 ? i * 0xffffffu : palette[i]);
  }
  for (int k = 0; bits && k < n && start + k < o->h; k++, bits += stride) {
    const uint8_t *from = o->px + (o->h - 1 - start - k) * o->w;
    memset(bits, 0, stride);
    for (int x = 0; x < o->w; x++) {
      int c = o->mono ? (from[x] ? WHITE : BLACK) : from[x];
      if (depth == 24)
        bits[x * 3] = palette[c], bits[x * 3 + 1] = palette[c] >> 8,
                 bits[x * 3 + 2] = palette[c] >> 16;
      else
        bits[x * depth / 8] |= (depth == 1   ? c == WHITE
                                : depth == 4 ? c & 15
                                             : c)
                               << (8 - depth - x * depth % 8);
    }
  }
  return n;
}

static uint32_t GetSystemPaletteEntries(uint8_t *a) {
  uint8_t *out = P(0);
  int start = W(6), n = W(4);
  for (int i = 0; out && i < n && start + i < 256; i++) {
    uint32_t c = palette[start + i];
    out[i * 4] = c >> 16, out[i * 4 + 1] = c >> 8, out[i * 4 + 2] = c,
            out[i * 4 + 3] = 0;
  }
  return n;
}

static uint32_t PlayMetaFile(uint8_t *a);
static uint32_t SetMetaFileBits(uint8_t *a) { return W(0); }
static uint32_t CopyMetaFile(uint8_t *a) {
  uint32_t size = segment_size(W(4));
  uint16_t h = size ? new_segment(size, false) : 0;
  if (h)
    memcpy(linear(h), linear(W(4)), size);
  return h;
}
static uint32_t DeleteMetaFile(uint8_t *a) {
  free_segment(W(0));
  return 1;
}

const Api gdi_api[] = {
    {"GDI", 21, "ExcludeClipRect", 10, ExcludeClipRect},
    {"GDI", 40, "FillRgn", 6, FillRgn},
    {"GDI", 42, "InvertRgn", 4, InvertRgn},
    {"GDI", 43, "PaintRgn", 4, PaintRgn},
    {"GDI", 47, "CombineRgn", 8, CombineRgn},
    {"GDI", 54, "CreateEllipticRgn", 8, CreateEllipticRgn},
    {"GDI", 55, "CreateEllipticRgnIndirect", 4, CreateEllipticRgnIndirect},
    {"GDI", 63, "CreatePolygonRgn", 8, CreatePolygonRgn},
    {"GDI", 72, "EqualRgn", 4, EqualRgn},
    {"GDI", 101, "OffsetRgn", 6, OffsetRgn},
    {"GDI", 103, "PtVisible", 6, PtVisible},
    {"GDI", 134, "GetRgnBox", 6, GetRgnBox},
    {"GDI", 161, "PtInRegion", 6, PtInRegion},
    {"GDI", 172, "SetRectRgn", 10, SetRectRgn},
    {"GDI", 375, "GetSystemPaletteEntries", 10, GetSystemPaletteEntries},
    {"GDI", 440, "SetDIBits", 18, SetDIBits},
    {"GDI", 441, "GetDIBits", 18, GetDIBits},
    {"GDI", 444, "CreateRoundRectRgn", 12, CreateRoundRectRgn},
    {"GDI", 465, "RectVisible", 6, RectVisible},
    {"GDI", 466, "RectInRegion", 6, RectInRegion},
    {"GDI", 123, "PlayMetaFile", 4, PlayMetaFile},
    {"GDI", 127, "DeleteMetaFile", 2, DeleteMetaFile},
    {"GDI", 159, "GetMetaFileBits", 2, SetMetaFileBits},
    {"GDI", 160, "SetMetaFileBits", 2, SetMetaFileBits},
    {"GDI", 1, "SetBkColor", 6, SetBkColor},
    {"GDI", 2, "SetBkMode", 4, SetBkMode},
    {"GDI", 3, "SetMapMode", 4, SetMapMode},
    {"GDI", 4, "SetROP2", 4, SetROP2},
    {"GDI", 9, "SetTextColor", 6, SetTextColor},
    {"GDI", 11, "SetWindowOrg", 6, SetWindowOrg},
    {"GDI", 12, "SetWindowExt", 6, SetWindowExt},
    {"GDI", 13, "SetViewportOrg", 6, SetViewportOrg},
    {"GDI", 14, "SetViewportExt", 6, SetViewportExt},
    {"GDI", 19, "LineTo", 6, LineTo},
    {"GDI", 20, "MoveTo", 6, MoveTo},
    {"GDI", 22, "IntersectClipRect", 10, IntersectClipRect},
    {"GDI", 23, "Arc", 18, Arc},
    {"GDI", 24, "Ellipse", 10, Ellipse},
    {"GDI", 25, "FloodFill", 10, FloodFill},
    {"GDI", 26, "Pie", 18, Pie},
    {"GDI", 27, "Rectangle", 10, Rectangle},
    {"GDI", 28, "RoundRect", 14, RoundRect},
    {"GDI", 29, "PatBlt", 14, PatBlt},
    {"GDI", 30, "SaveDC", 2, SaveDC},
    {"GDI", 31, "SetPixel", 10, SetPixel},
    {"GDI", 33, "TextOut", 12, TextOut},
    {"GDI", 34, "BitBlt", 20, BitBlt},
    {"GDI", 35, "StretchBlt", 24, StretchBlt},
    {"GDI", 36, "Polygon", 8, Polygon},
    {"GDI", 37, "Polyline", 8, Polyline},
    {"GDI", 38, "Escape", 14, Escape},
    {"GDI", 39, "RestoreDC", 4, RestoreDC},
    {"GDI", 44, "SelectClipRgn", 4, SelectClipRgn},
    {"GDI", 45, "SelectObject", 4, SelectObject},
    {"GDI", 48, "CreateBitmap", 12, CreateBitmap},
    {"GDI", 49, "CreateBitmapIndirect", 4, CreateBitmapIndirect},
    {"GDI", 50, "CreateBrushIndirect", 4, CreateBrushIndirect},
    {"GDI", 51, "CreateCompatibleBitmap", 6, CreateCompatibleBitmap},
    {"GDI", 52, "CreateCompatibleDC", 2, CreateCompatibleDC},
    {"GDI", 56, "CreateFont", 30, CreateFont},
    {"GDI", 57, "CreateFontIndirect", 4, CreateFontIndirect},
    {"GDI", 58, "CreateHatchBrush", 6, CreateHatchBrush},
    {"GDI", 60, "CreatePatternBrush", 2, CreatePatternBrush},
    {"GDI", 61, "CreatePen", 8, CreatePen},
    {"GDI", 62, "CreatePenIndirect", 4, CreatePenIndirect},
    {"GDI", 64, "CreateRectRgn", 8, CreateRectRgn},
    {"GDI", 65, "CreateRectRgnIndirect", 4, CreateRectRgnIndirect},
    {"GDI", 66, "CreateSolidBrush", 4, CreateSolidBrush},
    {"GDI", 67, "DPtoLP", 8, DPtoLP},
    {"GDI", 68, "DeleteDC", 2, DeleteObject},
    {"GDI", 69, "DeleteObject", 2, DeleteObject},
    {"GDI", 74, "GetBitmapBits", 10, GetBitmapBits},
    {"GDI", 75, "GetBkColor", 2, GetBkColor},
    {"GDI", 76, "GetBkMode", 2, GetBkMode},
    {"GDI", 77, "GetClipBox", 6, GetClipBox},
    {"GDI", 80, "GetDeviceCaps", 4, GetDeviceCaps},
    {"GDI", 81, "GetMapMode", 2, GetMapMode},
    {"GDI", 82, "GetObject", 8, GetObject},
    {"GDI", 83, "GetPixel", 6, GetPixel},
    {"GDI", 85, "GetROP2", 2, GetROP2},
    {"GDI", 87, "GetStockObject", 2, GetStockObject},
    {"GDI", 90, "GetTextColor", 2, GetTextColor},
    {"GDI", 91, "GetTextExtent", 8, GetTextExtent},
    {"GDI", 93, "GetTextMetrics", 6, GetTextMetrics},
    {"GDI", 99, "LPtoDP", 8, LPtoDP},
    {"GDI", 106, "SetBitmapBits", 10, SetBitmapBits},
    {"GDI", 128, "MulDiv", 6, MulDiv},
    {"GDI", 153, "CreateIC", 16, CreateIC},
    {"GDI", 154, "GetNearestColor", 6, GetNearestColor},
    {"GDI", 345, "GetTextAlign", 2, GetTextAlign},
    {"GDI", 346, "SetTextAlign", 4, SetTextAlign},
    {"GDI", 348, "Chord", 18, Chord},
    {"GDI", 351, "ExtTextOut", 22, ExtTextOut},
    {"GDI", 360, "CreatePalette", 4, CreatePalette},
    {"GDI", 151, "CopyMetaFile", 6, CopyMetaFile},
    {"GDI", 364, "SetPaletteEntries", 10, AnimatePalette},
    {"GDI", 363, "GetPaletteEntries", 10, GetPaletteEntries},
    {"GDI", 367, "AnimatePalette", 10, AnimatePalette},
    {"GDI", 370, "GetNearestPaletteIndex", 6, GetNearestPaletteIndex},
    {"GDI", 372, "ExtFloodFill", 12, ExtFloodFill},
    {"GDI", 439, "StretchDIBits", 0, StretchDIBits},
    {"GDI", 442, "CreateDIBitmap", 20, CreateDIBitmap},
    {"GDI", 443, "SetDIBitsToDevice", 28, SetDIBitsToDevice},
    {"GDI", 6, "SetPolyFillMode", 4, SetPolyFillMode},
    {"GDI", 7, "SetStretchBltMode", 4, SetStretchBltMode},
    {"GDI", 148, "SetBrushOrg", 6, SetBrushOrg},
    {"GDI", 150, "UnrealizeObject", 2, UnrealizeObject},
    {"USER", 283, "RealizePalette", 2, RealizePalette},
    {"USER", 81, "FillRect", 8, FillRect},
    {"USER", 82, "InvertRect", 6, InvertRect},
    {"USER", 83, "FrameRect", 8, FrameRect},
    {"USER", 84, "DrawIcon", 8, DrawIcon},
    {"USER", 85, "DrawText", 14, DrawText},
    {"USER", 174, "LoadIcon", 6, LoadIcon},
    {"USER", 175, "LoadBitmap", 6, LoadBitmap},
    {"USER", 196, "TabbedTextOut", 20, TabbedTextOut},
    {"USER", 197, "GetTabbedTextExtent", 14, GetTabbedTextExtent},
    {"USER", 282, "SelectPalette", 6, SelectPalette},
    {"USER", 407, "CreateIcon", 18, CreateIcon},
    {"USER", 457, "DestroyIcon", 2, DeleteObject},
    {0},
};

static uint32_t gdi_call(int ordinal, int size, uint8_t *a) {
  for (const Api *f = gdi_api; f->module; f++)
    if (f->ordinal == ordinal && !strcmp(f->module, "GDI"))
      return f->args == size ? f->fn(a) : 0;
  return 0;
}

static uint32_t PlayMetaFile(uint8_t *a) {
  uint16_t dc = W(2), sel = W(0), made[256] = {0};
  uint32_t size = segment_size(sel);
  uint8_t *p = size >= 18 ? linear(sel) : NULL;
  if (!p || get16(p + 2) != 9)
    return 0;
  uint16_t saved = gdi_call(30, 2, (uint8_t *)&dc);
  for (uint32_t at = 18, len;
       at + 6 <= size && (len = get32(p + at)) >= 3 && len <= (size - at) / 2;
       at += len * 2) {
    uint8_t *v = p + at + 6, arg[32] = {0};
    uint32_t n = len * 2 - 6, where = (uint32_t)(sel + (at + 6) / 65536 * 8)
                                          << 16 |
                                      ((at + 6) & 0xffff);
    int op = get16(p + at + 4), k;
    if (!op)
      break;
    switch (op) {
    case 0x1f0:
    case 0x12d:
      k = n >= 2 ? get16(v) : 256;
      if (k > 255 || !made[k])
        break;
      put16(arg, made[k]);
      put16(arg + 2, dc);
      gdi_call(op == 0x12d ? 45 : 69, op == 0x12d ? 4 : 2, arg);
      if (op == 0x1f0)
        made[k] = 0;
      break;
    case 0x2fa:
    case 0x2fb:
    case 0x2fc:
    case 0x0f7:
      put32(arg, where);
      for (k = 0; k < 255 && made[k]; k++)
        ;
      made[k] = op == 0x0f7 ? stock_object(15)
                            : gdi_call(op == 0x2fa   ? 62
                                       : op == 0x2fb ? 57
                                                     : 50,
                                       4, arg);
      break;
    case 0x324:
    case 0x325:
      if (n < 2 || get16(v) * 4u + 2 > n)
        break;
      memcpy(arg, v, 2);
      put32(arg + 2, where + 2);
      put16(arg + 6, dc);
      gdi_call(op & 0xff, 8, arg);
      break;
    case 0x521:
      k = n >= 6 ? get16(v) : 65535;
      if (k + 6u > n)
        break;
      put16(arg, k);
      put32(arg + 2, where + 2);
      memcpy(arg + 6, v + 2 + (k + 1) / 2 * 2, 4);
      put16(arg + 10, dc);
      gdi_call(33, 12, arg);
      break;
    default:
      if (n > 24 || op >> 8 == 0 || op == 0x127)
        break;
      memcpy(arg, v, n);
      put16(arg + n, dc);
      gdi_call(op & 0xff, n + 2, arg);
    }
  }
  uint8_t back[4];
  put16(back, saved);
  put16(back + 2, dc);
  gdi_call(39, 4, back);
  for (int i = 0; i < 256; i++)
    if (made[i])
      gdi_call(69, 2, (uint8_t *)&made[i]);
  return 1;
}
