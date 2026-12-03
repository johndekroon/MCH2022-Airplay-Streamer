// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gfx.h"

#include <math.h>
#include <string.h>

// ============================================================================
// Pixels
// ============================================================================

void gfx_init(gfx_t *g, uint16_t *px, int w, int h) {
  g->px = px;
  g->w = w;
  g->h = h;
  gfx_unclip(g);
}

void gfx_clip(gfx_t *g, int x0, int y0, int x1, int y1) {
  g->clip_x0 = x0 < 0 ? 0 : x0;
  g->clip_y0 = y0 < 0 ? 0 : y0;
  g->clip_x1 = x1 > g->w ? g->w : x1;
  g->clip_y1 = y1 > g->h ? g->h : y1;
}

void gfx_unclip(gfx_t *g) {
  gfx_clip(g, 0, 0, g->w, g->h);
}

gfx_rect_t gfx_save_clip(const gfx_t *g) {
  gfx_rect_t r = {g->clip_x0, g->clip_y0, g->clip_x1, g->clip_y1};
  return r;
}

void gfx_restore_clip(gfx_t *g, gfx_rect_t clip) {
  g->clip_x0 = clip.x0;
  g->clip_y0 = clip.y0;
  g->clip_x1 = clip.x1;
  g->clip_y1 = clip.y1;
}

void gfx_clip_within(gfx_t *g, int x0, int y0, int x1, int y1) {
  g->clip_x0 = x0 > g->clip_x0 ? x0 : g->clip_x0;
  g->clip_y0 = y0 > g->clip_y0 ? y0 : g->clip_y0;
  g->clip_x1 = x1 < g->clip_x1 ? x1 : g->clip_x1;
  g->clip_y1 = y1 < g->clip_y1 ? y1 : g->clip_y1;
}

// Mix fg over bg with coverage a (0..255), channel by channel in RGB565.
// x * 257 >> 16 stands in for x / 255: no divide in the inner loop.
static inline uint16_t blend(uint16_t bg, uint16_t fg, unsigned a) {
  if (a >= 255U) {
    return fg;
  }
  const int k = (int)a * 257;
  const int br = bg >> 11, bgn = (bg >> 5) & 0x3F, bb = bg & 0x1F;
  const int r = br + ((((fg >> 11) - br) * k + 32768) >> 16);
  const int gn = bgn + (((((fg >> 5) & 0x3F) - bgn) * k + 32768) >> 16);
  const int b = bb + ((((fg & 0x1F) - bb) * k + 32768) >> 16);
  return (uint16_t)((r << 11) | (gn << 5) | b);
}

static inline bool in_clip(const gfx_t *g, int x, int y) {
  return x >= g->clip_x0 && x < g->clip_x1 && y >= g->clip_y0 && y < g->clip_y1;
}

static inline void plot(gfx_t *g, int x, int y, uint16_t c, unsigned a) {
  if (a == 0U || !in_clip(g, x, y)) {
    return;
  }
  uint16_t *p = &g->px[(size_t)y * (size_t)g->w + (size_t)x];
  *p = blend(*p, c, a);
}

void gfx_fill(gfx_t *g, uint16_t c) {
  gfx_rect(g, 0, 0, g->w, g->h, c);
}

void gfx_rect(gfx_t *g, int x, int y, int w, int h, uint16_t c) {
  int x0 = x < g->clip_x0 ? g->clip_x0 : x;
  int y0 = y < g->clip_y0 ? g->clip_y0 : y;
  int x1 = x + w > g->clip_x1 ? g->clip_x1 : x + w;
  int y1 = y + h > g->clip_y1 ? g->clip_y1 : y + h;
  const uint32_t pair = ((uint32_t)c << 16) | c;
  for (int yy = y0; yy < y1; yy++) {
    uint16_t *row = &g->px[(size_t)yy * (size_t)g->w];
    int xx = x0;
    if (xx < x1 && (xx & 1)) {
      row[xx++] = c;
    }
    // Two pixels a store: the frame lives in PSRAM, where stores are dear.
    // xx is even here, so the word is aligned.
    // NOLINTNEXTLINE(bugprone-casting-through-void)
    uint32_t *words = (uint32_t *)(void *)&row[xx];
    for (; xx + 1 < x1; xx += 2) {
      *words++ = pair;
    }
    if (xx < x1) {
      row[xx] = c;
    }
  }
}

void gfx_blit(gfx_t *g, int x, int y, int w, int h, const uint16_t *src) {
  for (int yy = 0; yy < h; yy++) {
    for (int xx = 0; xx < w; xx++) {
      if (in_clip(g, x + xx, y + yy)) {
        g->px[(size_t)(y + yy) * (size_t)g->w + (size_t)(x + xx)] =
            src[(size_t)yy * (size_t)w + (size_t)xx];
      }
    }
  }
}

// ============================================================================
// Anti-aliased shapes
//
// Shapes are tested on a grid of 1/8 px in integers (the ESP32 divides
// floats in software): pixel (x, y) spans 8x..8x+8, and its 4 x 4 samples
// sit at the odd positions 8x+1, 8x+3, ... A pixel of a convex shape whose
// four corners are all inside is wholly inside and skips the samples, so
// only edge pixels cost 16 tests.
// ============================================================================

#define SUB 8 // grid steps per pixel

typedef bool (*inside_fn)(const void *ctx, int32_t x, int32_t y);

static int32_t to_sub(float v) {
  return (int32_t)lroundf(v * SUB);
}

static void raster(gfx_t *g, float bx0, float by0, float bx1, float by1,
                   inside_fn inside, const void *ctx, uint16_t c, bool convex) {
  int x0 = (int)floorf(bx0), y0 = (int)floorf(by0);
  int x1 = (int)ceilf(bx1), y1 = (int)ceilf(by1);
  x0 = x0 < g->clip_x0 ? g->clip_x0 : x0;
  y0 = y0 < g->clip_y0 ? g->clip_y0 : y0;
  x1 = x1 > g->clip_x1 ? g->clip_x1 : x1;
  y1 = y1 > g->clip_y1 ? g->clip_y1 : y1;
  for (int y = y0; y < y1; y++) {
    const int32_t sy = y * SUB;
    for (int x = x0; x < x1; x++) {
      const int32_t sx = x * SUB;
      if (convex && inside(ctx, sx, sy) && inside(ctx, sx + SUB - 1, sy) &&
          inside(ctx, sx, sy + SUB - 1) &&
          inside(ctx, sx + SUB - 1, sy + SUB - 1)) {
        g->px[(size_t)y * (size_t)g->w + (size_t)x] = c;
        continue;
      }
      unsigned n = 0;
      for (int32_t j = 1; j < SUB; j += 2) {
        for (int32_t i = 1; i < SUB; i += 2) {
          n += inside(ctx, sx + i, sy + j) ? 1U : 0U;
        }
      }
      plot(g, x, y, c, n * 255U / 16U);
    }
  }
}

typedef struct {
  int32_t x, y, w, h, r;
} rrect_t;

static rrect_t make_rrect(float x, float y, float w, float h, float r) {
  float m = fminf(w, h) / 2.0f;
  r = r > m ? m : (r < 0.0f ? 0.0f : r);
  rrect_t q = {to_sub(x), to_sub(y), to_sub(w), to_sub(h), to_sub(r)};
  return q;
}

static bool in_rrect(const rrect_t *q, int32_t px, int32_t py) {
  if (px < q->x || px >= q->x + q->w || py < q->y || py >= q->y + q->h) {
    return false;
  }
  int32_t dx = q->x + q->r - px;
  int32_t ex = px - (q->x + q->w - q->r);
  dx = dx > ex ? dx : ex;
  int32_t dy = q->y + q->r - py;
  int32_t ey = py - (q->y + q->h - q->r);
  dy = dy > ey ? dy : ey;
  if (dx <= 0 || dy <= 0) {
    return true; // in the cross between the corners
  }
  return dx * dx + dy * dy <= q->r * q->r;
}

static bool inside_rrect(const void *ctx, int32_t x, int32_t y) {
  return in_rrect(ctx, x, y);
}

void gfx_round_rect(gfx_t *g, float x, float y, float w, float h, float r,
                    uint16_t c) {
  rrect_t q = make_rrect(x, y, w, h, r);
  raster(g, x, y, x + w, y + h, inside_rrect, &q, c, true);
}

typedef struct {
  rrect_t outer, inner;
} frame_t;

static bool inside_frame(const void *ctx, int32_t x, int32_t y) {
  const frame_t *f = ctx;
  return in_rrect(&f->outer, x, y) && !in_rrect(&f->inner, x, y);
}

void gfx_round_frame(gfx_t *g, float x, float y, float w, float h, float r,
                     float t, uint16_t c) {
  frame_t f = {make_rrect(x, y, w, h, r),
               make_rrect(x + t, y + t, w - 2 * t, h - 2 * t, r - t)};
  raster(g, x, y, x + w, y + h, inside_frame, &f, c, false);
}

typedef struct {
  rrect_t q;
  int32_t r;
} corners_t;

// Outside the rounded rectangle but within its corner squares.
static bool inside_corners(const void *ctx, int32_t x, int32_t y) {
  const corners_t *c = ctx;
  const rrect_t *q = &c->q;
  const bool near_x = x < q->x + c->r || x >= q->x + q->w - c->r;
  const bool near_y = y < q->y + c->r || y >= q->y + q->h - c->r;
  return near_x && near_y && x >= q->x && x < q->x + q->w && y >= q->y &&
         y < q->y + q->h && !in_rrect(q, x, y);
}

void gfx_round_corners(gfx_t *g, float x, float y, float w, float h, float r,
                       uint16_t bg) {
  corners_t c = {make_rrect(x, y, w, h, r), 0};
  c.r = c.q.r;
  const float rr = (float)c.r / SUB + 1.0f;
  // Only the four corner squares can change.
  raster(g, x, y, x + rr, y + rr, inside_corners, &c, bg, false);
  raster(g, x + w - rr, y, x + w, y + rr, inside_corners, &c, bg, false);
  raster(g, x, y + h - rr, x + rr, y + h, inside_corners, &c, bg, false);
  raster(g, x + w - rr, y + h - rr, x + w, y + h, inside_corners, &c, bg,
         false);
}

typedef struct {
  int32_t cx, cy, r2;
} circle_t;

static bool inside_circle(const void *ctx, int32_t x, int32_t y) {
  const circle_t *q = ctx;
  const int32_t dx = x - q->cx, dy = y - q->cy;
  return dx * dx + dy * dy <= q->r2;
}

void gfx_circle(gfx_t *g, float cx, float cy, float r, uint16_t c) {
  const int32_t rs = to_sub(r);
  circle_t q = {to_sub(cx), to_sub(cy), rs * rs};
  raster(g, cx - r, cy - r, cx + r, cy + r, inside_circle, &q, c, true);
}

typedef struct {
  int32_t x0, x1, y, cx, cy, lo2, hi2, cap2;
} arc_t;

static bool inside_arc(const void *ctx, int32_t x, int32_t y) {
  const arc_t *q = ctx;
  int32_t dx = x - q->x0, dy = y - q->y;
  if (dx * dx + dy * dy <= q->cap2) {
    return true;
  }
  dx = x - q->x1;
  if (dx * dx + dy * dy <= q->cap2) {
    return true;
  }
  if (y > q->y) {
    return false;
  }
  dx = x - q->cx;
  dy = y - q->cy;
  const int32_t d2 = dx * dx + dy * dy;
  return d2 >= q->lo2 && d2 <= q->hi2;
}

void gfx_arc_top(gfx_t *g, float x0, float x1, float y, float r, float t,
                 uint16_t c) {
  const float half_chord = (x1 - x0) / 2.0f;
  const float cy = y + sqrtf(fmaxf(r * r - half_chord * half_chord, 0.0f));
  const int32_t lo = to_sub(r - t / 2.0f), hi = to_sub(r + t / 2.0f);
  const int32_t cap = to_sub(t / 2.0f);
  arc_t q = {to_sub(x0), to_sub(x1), to_sub(y), to_sub(x0 + half_chord),
             to_sub(cy), lo * lo,    hi * hi,   cap * cap};
  raster(g, x0 - t, cy - r - t, x1 + t, y + t, inside_arc, &q, c, false);
}

#define POLY_MAX 8

typedef struct {
  int32_t xy[POLY_MAX * 2];
  int n;
  int64_t half2;
} poly_t;

// Whether p lies within sqrt(half2) of the segment a-b, all in integers.
static bool near_segment(int32_t px, int32_t py, int32_t ax, int32_t ay,
                         int32_t bx, int32_t by, int64_t half2) {
  const int64_t vx = bx - ax, vy = by - ay;
  const int64_t wx = px - ax, wy = py - ay;
  const int64_t dot = wx * vx + wy * vy;
  if (dot <= 0) {
    return wx * wx + wy * wy <= half2;
  }
  const int64_t len2 = vx * vx + vy * vy;
  if (dot >= len2) {
    const int64_t ux = px - bx, uy = py - by;
    return ux * ux + uy * uy <= half2;
  }
  const int64_t cross = wx * vy - wy * vx;
  return cross * cross <= half2 * len2;
}

static bool inside_poly(const void *ctx, int32_t x, int32_t y) {
  const poly_t *q = ctx;
  for (int i = 0; i + 1 < q->n; i++) {
    const int32_t *p = q->xy + (size_t)i * 2;
    if (near_segment(x, y, p[0], p[1], p[2], p[3], q->half2)) {
      return true;
    }
  }
  return false;
}

void gfx_polyline(gfx_t *g, const float *xy, int n, float t, uint16_t c) {
  if (n < 2) {
    return;
  }
  n = n > POLY_MAX ? POLY_MAX : n;
  poly_t q = {.n = n};
  float bx0 = xy[0], by0 = xy[1], bx1 = xy[0], by1 = xy[1];
  for (int i = 0; i < n; i++) {
    const float *p = xy + (size_t)i * 2;
    q.xy[i * 2] = to_sub(p[0]);
    q.xy[i * 2 + 1] = to_sub(p[1]);
    bx0 = fminf(bx0, p[0]);
    bx1 = fmaxf(bx1, p[0]);
    by0 = fminf(by0, p[1]);
    by1 = fmaxf(by1, p[1]);
  }
  const int64_t half = to_sub(t / 2.0f);
  q.half2 = half * half;
  raster(g, bx0 - t, by0 - t, bx1 + t, by1 + t, inside_poly, &q, c, false);
}

typedef struct {
  int32_t x[3], y[3];
} tri_t;

static int64_t edge(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px,
                    int32_t py) {
  return (int64_t)(bx - ax) * (py - ay) - (int64_t)(by - ay) * (px - ax);
}

static bool inside_tri(const void *ctx, int32_t x, int32_t y) {
  const tri_t *q = ctx;
  const int64_t e0 = edge(q->x[0], q->y[0], q->x[1], q->y[1], x, y);
  const int64_t e1 = edge(q->x[1], q->y[1], q->x[2], q->y[2], x, y);
  const int64_t e2 = edge(q->x[2], q->y[2], q->x[0], q->y[0], x, y);
  return (e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0);
}

void gfx_triangle(gfx_t *g, float x0, float y0, float x1, float y1, float x2,
                  float y2, uint16_t c) {
  tri_t q = {{to_sub(x0), to_sub(x1), to_sub(x2)},
             {to_sub(y0), to_sub(y1), to_sub(y2)}};
  raster(g, fminf(x0, fminf(x1, x2)), fminf(y0, fminf(y1, y2)),
         fmaxf(x0, fmaxf(x1, x2)), fmaxf(y0, fmaxf(y1, y2)), inside_tri, &q, c,
         true);
}

// ============================================================================
// Text
// ============================================================================

#define FONT_HEADER 12
#define FONT_GLYPH  12

typedef struct {
  uint16_t cp;
  uint8_t w, h;
  int8_t left, top;
  uint16_t advance; // 1/16 px
  uint32_t offset;
} glyph_t;

static uint16_t rd16(const uint8_t *p) {
  return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static int font_count(gfx_font_t *f) {
  return rd16(f + 4);
}
int gfx_font_size(gfx_font_t *font) {
  return font[6];
}
static int font_ascent(gfx_font_t *f) {
  return (int8_t)f[7];
}
static int font_descent(gfx_font_t *f) {
  return -(int8_t)f[8];
}

static bool find_glyph(gfx_font_t *f, uint32_t cp, glyph_t *out) {
  int lo = 0, hi = font_count(f) - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    const uint8_t *e = f + FONT_HEADER + (size_t)mid * FONT_GLYPH;
    const uint16_t c = rd16(e);
    if (c == cp) {
      out->cp = c;
      out->w = e[2];
      out->h = e[3];
      out->left = (int8_t)e[4];
      out->top = (int8_t)e[5];
      out->advance = rd16(e + 6);
      out->offset = rd32(e + 8);
      return true;
    }
    if (c < cp) {
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return false;
}

// A glyph for any code point: unknown ones print as "?".
static void glyph_for(gfx_font_t *f, uint32_t cp, glyph_t *out) {
  if (!find_glyph(f, cp, out) && !find_glyph(f, '?', out)) {
    memset(out, 0, sizeof(*out));
  }
}

// Next code point of a UTF-8 string; malformed bytes come out as U+FFFD.
static uint32_t next_cp(const char **s) {
  const uint8_t *p = (const uint8_t *)*s;
  uint32_t cp;
  int n;
  if (p[0] < 0x80) {
    cp = p[0];
    n = 0;
  } else if ((p[0] & 0xE0) == 0xC0) {
    cp = p[0] & 0x1F;
    n = 1;
  } else if ((p[0] & 0xF0) == 0xE0) {
    cp = p[0] & 0x0F;
    n = 2;
  } else if ((p[0] & 0xF8) == 0xF0) {
    cp = p[0] & 0x07;
    n = 3;
  } else {
    *s += 1;
    return 0xFFFD;
  }
  for (int i = 1; i <= n; i++) {
    if ((p[i] & 0xC0) != 0x80) {
      *s += i;
      return 0xFFFD;
    }
    cp = (cp << 6) | (p[i] & 0x3F);
  }
  *s += n + 1;
  return cp;
}

#define ELLIPSIS 0x2026U

static int advance16(const gfx_style_t *st, uint32_t cp) {
  glyph_t gl;
  glyph_for(st->font, cp, &gl);
  return gl.advance + st->spacing;
}

// Width in 1/16 px of the first @p len bytes of s (len < 0: all of it).
static int width16(const gfx_style_t *st, const char *s, int len) {
  const char *end = len < 0 ? s + strlen(s) : s + len;
  int w = 0;
  while (s < end && *s) {
    w += advance16(st, next_cp(&s));
  }
  return w;
}

int gfx_text_width(const gfx_style_t *st, const char *s) {
  return (width16(st, s, -1) + 15) / 16;
}

static void draw_glyph(gfx_t *g, gfx_font_t *f, const glyph_t *gl, int x,
                       int baseline, uint16_t c) {
  const uint8_t *bm =
      f + FONT_HEADER + (size_t)font_count(f) * FONT_GLYPH + gl->offset;
  const int stride = (gl->w + 1) / 2;
  const int gx = x + gl->left;
  const int gy = baseline - gl->top;
  if (gy >= g->clip_y1 || gy + gl->h <= g->clip_y0 || gx >= g->clip_x1 ||
      gx + gl->w <= g->clip_x0) {
    return;
  }
  for (int y = 0; y < gl->h; y++) {
    for (int xx = 0; xx < gl->w; xx++) {
      const uint8_t byte = bm[(size_t)y * (size_t)stride + (size_t)xx / 2];
      const unsigned a4 = (xx & 1) ? (byte & 0x0F) : (byte >> 4);
      plot(g, gx + xx, gy + y, c, a4 * 17U);
    }
  }
}

// Draw s[0..len) from pen position x16 (1/16 px); returns the pen after it.
static int draw_run(gfx_t *g, const gfx_style_t *st, int x16, int baseline,
                    const char *s, int len) {
  const char *end = s + len;
  while (s < end && *s) {
    glyph_t gl;
    glyph_for(st->font, next_cp(&s), &gl);
    draw_glyph(g, st->font, &gl, (x16 + 8) / 16, baseline, st->color);
    x16 += gl.advance + st->spacing;
  }
  return x16;
}

// Bytes of s that fit in max16 (1/16 px), whole characters only.
static int fit_bytes(const gfx_style_t *st, const char *s, int max16) {
  const char *p = s;
  int w = 0;
  while (*p) {
    const char *q = p;
    const int a = advance16(st, next_cp(&q));
    if (w + a > max16) {
      break;
    }
    w += a;
    p = q;
  }
  return (int)(p - s);
}

static int baseline_in(const gfx_style_t *st, int top, int line_h) {
  const int asc = font_ascent(st->font), desc = font_descent(st->font);
  // CSS: half the leading above, then the ascent.
  return top + (line_h - (asc + desc) + 1) / 2 + asc;
}

// One line, cut with an ellipsis to max16 when it does not fit.
static int draw_line(gfx_t *g, const gfx_style_t *st, int x, int baseline,
                     int max16, const char *s, int len, bool force_ellipsis) {
  int w16 = width16(st, s, len);
  bool cut = force_ellipsis;
  if (max16 > 0 && w16 > max16) {
    cut = true;
  }
  if (cut) {
    const int e16 = advance16(st, ELLIPSIS);
    int n = fit_bytes(st, s, (max16 > 0 ? max16 : w16) - e16);
    n = n < len ? n : len;
    while (n > 0 && s[n - 1] == ' ') {
      n--; // "word…", not "word …"
    }
    len = n;
    w16 = width16(st, s, len) + e16;
  }
  int x16 = x * 16;
  if (st->align == GFX_RIGHT) {
    x16 -= w16;
  } else if (st->align == GFX_CENTER) {
    x16 -= w16 / 2;
  }
  x16 = draw_run(g, st, x16, baseline, s, len);
  if (cut) {
    glyph_t gl;
    glyph_for(st->font, ELLIPSIS, &gl);
    draw_glyph(g, st->font, &gl, (x16 + 8) / 16, baseline, st->color);
  }
  return (w16 + 15) / 16;
}

int gfx_text(gfx_t *g, const gfx_style_t *st, int x, int top, int line_h,
             int max_w, const char *s) {
  return draw_line(g, st, x, baseline_in(st, top, line_h), max_w * 16, s,
                   (int)strlen(s), false);
}

int gfx_text_baseline(gfx_t *g, const gfx_style_t *st, int x, int baseline,
                      int max_w, const char *s) {
  return draw_line(g, st, x, baseline, max_w * 16, s, (int)strlen(s), false);
}

int gfx_text_wrap(gfx_t *g, const gfx_style_t *st, int x, int top, int line_h,
                  int max_w, int max_lines, const char *s) {
  const int max16 = max_w * 16;
  int lines = 0;
  while (*s && lines < max_lines) {
    while (*s == ' ') {
      s++;
    }
    const int rest = (int)strlen(s);
    const int baseline = baseline_in(st, top + lines * line_h, line_h);
    if (lines == max_lines - 1 || width16(st, s, rest) <= max16) {
      draw_line(g, st, x, baseline, max16, s, rest, false);
      return lines + 1;
    }
    // The longest run of whole words that fits; a word longer than a line
    // gets the line to itself, cut.
    int fit = fit_bytes(st, s, max16);
    int brk = fit;
    while (brk > 0 && s[brk] != ' ') {
      brk--;
    }
    if (brk == 0) {
      const char *sp = strchr(s, ' ');
      brk = sp ? (int)(sp - s) : rest;
    }
    draw_line(g, st, x, baseline, max16, s, brk, false);
    s += brk;
    lines++;
  }
  return lines;
}
