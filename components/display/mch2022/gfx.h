// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * A small RGB565 drawing layer for the MCH2022 badge UI: filled shapes with
 * anti-aliased edges, anti-aliased text from the font blobs that
 * scripts/gen_mch2022_fonts.py writes, and image blits. Pure C, no ESP-IDF,
 * so tests/mch2022_ui renders the screens on the host.
 *
 * Coordinates of shapes are floats in pixels with the SVG convention: pixel
 * (x, y) covers [x, x+1) x [y, y+1), so a rectangle from 16 to 304 covers
 * pixels 16..303. Colours are native RGB565 (the panel driver swaps bytes).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GFX_RGB(hex)                                              \
  ((uint16_t)((((hex) >> 8) & 0xF800) | (((hex) >> 5) & 0x07E0) | \
              (((hex) >> 3) & 0x001F)))

typedef struct {
  uint16_t *px; ///< w * h pixels, row by row
  int w, h;
  int clip_x0, clip_y0, clip_x1, clip_y1; ///< drawing is limited to these
} gfx_t;

/** A font blob from scripts/gen_mch2022_fonts.py. */
typedef const uint8_t gfx_font_t;

void gfx_init(gfx_t *g, uint16_t *px, int w, int h);

/** Limit drawing to [x0, x1) x [y0, y1), within the buffer. */
void gfx_clip(gfx_t *g, int x0, int y0, int x1, int y1);
void gfx_unclip(gfx_t *g);

typedef struct {
  int x0, y0, x1, y1;
} gfx_rect_t;

/** The current clip, to put back with gfx_restore_clip(). */
gfx_rect_t gfx_save_clip(const gfx_t *g);
void gfx_restore_clip(gfx_t *g, gfx_rect_t clip);
/** Narrow the clip to its overlap with [x0, x1) x [y0, y1). */
void gfx_clip_within(gfx_t *g, int x0, int y0, int x1, int y1);

void gfx_fill(gfx_t *g, uint16_t c);
/** Whole-pixel rectangle: x, y, w, h in pixels. */
void gfx_rect(gfx_t *g, int x, int y, int w, int h, uint16_t c);
/** Rectangle with rounded corners of radius r, edges anti-aliased. */
void gfx_round_rect(gfx_t *g, float x, float y, float w, float h, float r,
                    uint16_t c);
/** The outline of a rounded rectangle, stroke width t inside its edge. */
void gfx_round_frame(gfx_t *g, float x, float y, float w, float h, float r,
                     float t, uint16_t c);
void gfx_circle(gfx_t *g, float cx, float cy, float r, uint16_t c);
/** The upper arc of a circle between two points at the same height, as an
 *  SVG "A r r 0 0 1" from (x0, y) to (x1, y), stroke width t, round caps. */
void gfx_arc_top(gfx_t *g, float x0, float x1, float y, float r, float t,
                 uint16_t c);
/** A stroked open polyline of n points (xy pairs), round caps and joins. */
void gfx_polyline(gfx_t *g, const float *xy, int n, float t, uint16_t c);
/** Filled triangle. */
void gfx_triangle(gfx_t *g, float x0, float y0, float x1, float y1, float x2,
                  float y2, uint16_t c);

/** Copy a w x h RGB565 image to (x, y). */
void gfx_blit(gfx_t *g, int x, int y, int w, int h, const uint16_t *src);
/** Paint @p bg over what lies outside a rounded rectangle in its corners:
 *  rounds the corners of something already drawn there. */
void gfx_round_corners(gfx_t *g, float x, float y, float w, float h, float r,
                       uint16_t bg);

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

typedef enum {
  GFX_LEFT,
  GFX_RIGHT,  ///< x is the right edge
  GFX_CENTER, ///< x is the centre
} gfx_align_t;

typedef struct {
  gfx_font_t *font;
  uint16_t color;
  int spacing; ///< letter spacing in 1/16 px, added after every character
  gfx_align_t align;
} gfx_style_t;

/** CSS letter-spacing in em, as 1/16 px for a font of size px. */
#define GFX_EM_SPACING(em, size) ((int)((em) * (size) * 16.0f + 0.5f))

int gfx_font_size(gfx_font_t *font);

/** Width of @p s in whole pixels (rounded up). */
int gfx_text_width(const gfx_style_t *st, const char *s);

/**
 * Draw one line of @p s in a CSS line box of height @p line_h whose top is
 * @p top: the baseline sits where a browser would put it. Text wider than
 * @p max_w (0: no limit) is cut at a character and ends in "…". Returns the
 * width drawn.
 */
int gfx_text(gfx_t *g, const gfx_style_t *st, int x, int top, int line_h,
             int max_w, const char *s);

/** One line of @p s with its baseline at @p baseline, cut like gfx_text(). */
int gfx_text_baseline(gfx_t *g, const gfx_style_t *st, int x, int baseline,
                      int max_w, const char *s);

/**
 * Word-wrap @p s into at most @p max_lines lines of @p max_w, each a line box
 * of @p line_h; the last line ends in "…" if text is left. Returns the number
 * of lines drawn.
 */
int gfx_text_wrap(gfx_t *g, const gfx_style_t *st, int x, int top, int line_h,
                  int max_w, int max_lines, const char *s);
