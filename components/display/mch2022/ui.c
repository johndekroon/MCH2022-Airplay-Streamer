// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Positions and sizes follow the design canvas pixel for pixel: a status bar
// at the top, a 288 px column with 16 px margins, overlays over the bottom
// 64 rows.

#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define W UI_W
#define H UI_H

#define C_BG      GFX_RGB(0x331a38) // MCH aubergine
#define C_DIM     GFX_RGB(0x9d8bb8)
#define C_LILAC   GFX_RGB(0xcbbde6)
#define C_WHITE   GFX_RGB(0xffffff)
#define C_YELLOW  GFX_RGB(0xfec859) // MCH yellow
#define C_RULE    GFX_RGB(0x56385e)
#define C_BATTERY GFX_RGB(0x54395c)
#define C_OVERLAY GFX_RGB(0x45284d)

#define X0     16
#define COL_W  288
#define X1     (X0 + COL_W)
#define OVER_Y 176 // overlays cover from here down

const char *const ui_font_names[UI_FONT_COUNT] = {
    "r13", "r15", "r16", "r18", "r20", "r22", "r24", "r26", "r28",
    "r30", "r38", "s10", "s11", "s12", "s13", "m12", "l58",
};

static gfx_font_t *s_fonts[UI_FONT_COUNT];

void ui_set_font(ui_font_t font, gfx_font_t *blob) {
  s_fonts[font] = blob;
}

// ============================================================================
// Helpers
// ============================================================================

static gfx_style_t style(ui_font_t font, uint16_t color, float spacing_em) {
  gfx_style_t st = {
      .font = s_fonts[font],
      .color = color,
      .spacing = GFX_EM_SPACING(spacing_em, gfx_font_size(s_fonts[font])),
      .align = GFX_LEFT,
  };
  return st;
}

static int text(gfx_t *g, ui_font_t font, uint16_t color, int x, int top,
                int line_h, int max_w, const char *s) {
  gfx_style_t st = style(font, color, 0.0f);
  return gfx_text(g, &st, x, top, line_h, max_w, s);
}

// Small capitals labels: SemiBold with wide tracking.
static int label(gfx_t *g, ui_font_t font, uint16_t color, float spacing_em,
                 gfx_align_t align, int x, int top, int line_h, int max_w,
                 const char *s) {
  gfx_style_t st = style(font, color, spacing_em);
  st.align = align;
  return gfx_text(g, &st, x, top, line_h, max_w, s);
}

// Upper case for ASCII and Latin-1 letters, other characters as they are.
// s[1] is read only after a non-NUL s[0], so it is still in the string; the
// analyzer cannot see that through the loop.
// NOLINTBEGIN(clang-analyzer-security.ArrayBound)
static void upper(char *dst, size_t len, const char *src) {
  size_t i = 0;
  const uint8_t *s = (const uint8_t *)src;
  while (*s && i + 1 < len) {
    if (*s >= 'a' && *s <= 'z') {
      dst[i++] = (char)(*s - 32);
      s++;
    } else if (s[0] == 0xC3 && s[1] >= 0xA0 && s[1] <= 0xBE && s[1] != 0xB7 &&
               i + 2 < len) {
      dst[i++] = (char)0xC3; // à-þ (not ÷) to À-Þ
      dst[i++] = (char)(s[1] - 0x20);
      s += 2;
    } else {
      dst[i++] = (char)*s++;
    }
  }
  dst[i] = '\0';
}
// NOLINTEND(clang-analyzer-security.ArrayBound)

static void format_time(char *buf, size_t len, uint32_t s) {
  if (s >= 3600) {
    snprintf(buf, len, "%u:%02u:%02u", (unsigned)(s / 3600),
             (unsigned)(s / 60 % 60), (unsigned)(s % 60));
  } else {
    snprintf(buf, len, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
  }
}

// ============================================================================
// Status bar: a label on the left, Wi-Fi, Bluetooth and battery on the right,
// all in the dim colour, over a rule at y 35.
// ============================================================================

#define BAR_TOP 12
#define BAR_H   14 // the label's line box; the row centres everything on it

typedef enum {
  ICON_NONE,
  ICON_PLAY,
  ICON_PAUSE,
} bar_icon_t;

// Dot, small arc, large arc: as many lit as @p bars, the rest in the
// battery's empty colour, so the icon keeps its shape.
static void icon_wifi(gfx_t *g, float x, float y, int bars) {
  gfx_arc_top(g, x + 1.0f, x + 14.0f, y + 4.2f, 9.5f, 1.5f,
              bars >= 3 ? C_DIM : C_BATTERY);
  gfx_arc_top(g, x + 3.5f, x + 11.5f, y + 6.9f, 5.8f, 1.5f,
              bars >= 2 ? C_DIM : C_BATTERY);
  gfx_circle(g, x + 7.5f, y + 9.6f, 1.4f, C_DIM);
}

// Where two and three bars start, in dBm, and how far past that a signal
// has to be to change the icon.
#define WIFI_TWO_BARS_DBM   (-70)
#define WIFI_THREE_BARS_DBM (-60)
#define WIFI_HYSTERESIS_DB  2

int ui_wifi_bars(int rssi, int bars) {
  const int h = WIFI_HYSTERESIS_DB;
  const int up =
      1 + (rssi >= WIFI_TWO_BARS_DBM + h) + (rssi >= WIFI_THREE_BARS_DBM + h);
  const int down =
      1 + (rssi >= WIFI_TWO_BARS_DBM - h) + (rssi >= WIFI_THREE_BARS_DBM - h);
  if (bars < up) {
    return up;
  }
  if (bars > down) {
    return down;
  }
  return bars;
}

static void icon_bluetooth(gfx_t *g, float x, float y) {
  const float p[] = {x + 1.2f, y + 3.4f,  x + 6.6f, y + 8.4f,
                     x + 4.0f, y + 11.0f, x + 4.0f, y + 1.0f,
                     x + 6.6f, y + 3.6f,  x + 1.2f, y + 8.6f};
  gfx_polyline(g, p, 6, 1.4f, C_DIM);
}

// A pill with the percentage in it: the full part dim with dark digits, the
// empty part darker with light ones.
static void icon_battery(gfx_t *g, float x, float y, int percent) {
  percent = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
  const int full = (23 * percent + 50) / 100;
  const gfx_rect_t clip = gfx_save_clip(g);
  gfx_round_rect(g, x, y, 23.0f, 11.0f, 2.5f, C_BATTERY);
  gfx_clip_within(g, (int)x, 0, (int)x + full, H);
  gfx_round_rect(g, x, y, 23.0f, 11.0f, 2.5f, C_DIM);
  gfx_restore_clip(g, clip);
  gfx_round_rect(g, x + 24.0f, y + 3.5f, 2.0f, 4.0f, 1.0f, C_BATTERY);

  char digits[8];
  snprintf(digits, sizeof(digits), "%d", percent);
  gfx_style_t st = style(UI_S11, C_BG, 0.0f);
  st.align = GFX_CENTER;
  const int cx = (int)(x + 11.5f + 0.5f);
  const int baseline = (int)(y + 9.4f + 0.5f);
  gfx_clip_within(g, (int)x, 0, (int)x + full, H);
  gfx_text_baseline(g, &st, cx, baseline, 0, digits);
  gfx_restore_clip(g, clip);
  st.color = C_LILAC;
  gfx_clip_within(g, (int)x + full, 0, (int)x + 26, H);
  gfx_text_baseline(g, &st, cx, baseline, 0, digits);
  gfx_restore_clip(g, clip);
}

static void status_bar(gfx_t *g, const ui_state_t *st, bar_icon_t icon,
                       const char *text_upper) {
  const float mid = BAR_TOP + BAR_H / 2.0f;
  int x = X0;
  if (icon == ICON_PLAY) {
    gfx_triangle(g, X0, mid - 4.5f, X0 + 8.0f, mid, X0, mid + 4.5f, C_DIM);
    x += 16;
  } else if (icon == ICON_PAUSE) {
    gfx_round_rect(g, X0, mid - 4.5f, 2.5f, 9.0f, 0.5f, C_DIM);
    gfx_round_rect(g, X0 + 5.5f, mid - 4.5f, 2.5f, 9.0f, 0.5f, C_DIM);
    x += 16;
  }

  // Right to left, 10 px apart.
  float right = X1;
  if (st->has_battery) {
    right -= 26.0f;
    icon_battery(g, right, mid - 5.5f, st->battery_percent);
    right -= 10.0f;
  }
  if (st->bluetooth) {
    right -= 8.0f;
    icon_bluetooth(g, right, mid - 6.0f);
    right -= 10.0f;
  }
  if (st->wifi) {
    right -= 15.0f;
    icon_wifi(g, right, mid - 5.5f, st->wifi_bars);
    right -= 10.0f;
  }

  label(g, UI_S12, C_DIM, 0.16f, GFX_LEFT, x, BAR_TOP, BAR_H, (int)right - x,
        text_upper);
  gfx_rect(g, X0, 35, COL_W, 1, C_RULE);
}

// ============================================================================
// Pieces
// ============================================================================

// A thin yellow line with a thicker run and a knob up to @p filled px:
// track 1 px at y_track, the run `run_h` tall around it, knob radius r.
static void slider(gfx_t *g, int y_track, int filled, float run_h, float r,
                   uint16_t c) {
  filled = filled < 0 ? 0 : (filled > COL_W ? COL_W : filled);
  gfx_rect(g, X0, y_track, COL_W, 1, c);
  const float mid = (float)y_track + 0.5f;
  if (filled > 0) {
    gfx_round_rect(g, X0, mid - run_h / 2.0f, (float)filled, run_h,
                   run_h / 2.0f, c);
  }
  // The knob stays inside the column at either end.
  float knob = (float)(X0 + filled);
  knob = knob < X0 + r ? X0 + r : (knob > X1 - r ? X1 - r : knob);
  gfx_circle(g, knob, mid, r, c);
}

static void progress(gfx_t *g, const ui_state_t *st) {
  if (st->duration_s == 0) {
    return;
  }
  uint32_t pos =
      st->position_s > st->duration_s ? st->duration_s : st->position_s;
  slider(g, 187, (int)((uint64_t)COL_W * pos / st->duration_s), 3.0f, 3.5f,
         C_YELLOW);
  char a[16];
  char b[16];
  format_time(a, sizeof(a), pos);
  format_time(b, sizeof(b), st->duration_s);
  label(g, UI_M12, C_DIM, 0.08f, GFX_LEFT, X0, 198, 14, 0, a);
  label(g, UI_M12, C_DIM, 0.08f, GFX_RIGHT, X1, 198, 14, 0, b);
}

// A key cap (a rounded square with its letter) and what it does.
static void key_hint(gfx_t *g, int y, const char *key, const char *what,
                     uint16_t c) {
  gfx_round_frame(g, X0, (float)y, 18.0f, 18.0f, 2.5f, 1.0f, c);
  label(g, UI_S12, c, 0.0f, GFX_CENTER, X0 + 9, y + 1, 16, 0, key);
  label(g, UI_S12, c, 0.16f, GFX_LEFT, X0 + 26, y + 2, 14, 0, what);
}

static void overlay(gfx_t *g, const ui_state_t *st) {
  if (st->toast) {
    gfx_rect(g, 0, OVER_Y, W, H - OVER_Y, C_OVERLAY);
    text(g, UI_R18, C_YELLOW, X0, OVER_Y + 22, 20, COL_W, st->toast);
  } else if (st->show_volume) {
    gfx_rect(g, 0, OVER_Y, W, H - OVER_Y, C_OVERLAY);
    label(g, UI_S11, C_LILAC, 0.16f, GFX_LEFT, X0, OVER_Y + 18, 12, 0,
          "VOLUME");
    char pct[16];
    snprintf(pct, sizeof(pct), "%d%%", st->volume_percent);
    label(g, UI_S11, C_LILAC, 0.08f, GFX_RIGHT, X1, OVER_Y + 18, 12, 0,
          st->muted ? "MUTED" : pct);
    slider(g, OVER_Y + 42, COL_W * st->volume_percent / 100, 5.0f, 4.5f,
           st->muted ? C_DIM : C_YELLOW);
  }
}

// ============================================================================
// Screens
// ============================================================================

// The network comes from the launcher, which the app reads as it starts.
static void draw_setup(gfx_t *g, const ui_state_t *st) {
  status_bar(g, st, ICON_NONE, "SET UP");
  text(g, UI_R30, C_WHITE, X0, 50, 32, COL_W, "Set up Wi-Fi");
  text(g, UI_R20, C_LILAC, X0, 86, 24, COL_W,
       "Settings \xE2\x80\xBA WiFi settings"); // ›
  text(g, UI_R16, C_DIM, X0, 112, 20, COL_W,
       "in the badge launcher, then open");
  text(g, UI_R16, C_DIM, X0, 132, 20, COL_W,
       "this app again. Not WPA2-Enterprise.");
}

static void draw_connecting(gfx_t *g, const ui_state_t *st) {
  status_bar(g, st, ICON_NONE, "CONNECTING");
  text(g, UI_R38, C_WHITE, X0, 50, 40, COL_W, st->ssid);
  // An indeterminate bar: a 64 px run sweeping to and fro.
  gfx_rect(g, X0, 103, COL_W, 1, C_YELLOW);
  const uint32_t period = 24;
  const uint32_t phase = st->tick % period;
  const uint32_t tri = phase < period / 2 ? phase : period - phase;
  const float x =
      X0 + (float)(COL_W - 64) * (float)tri / ((float)period / 2.0f);
  gfx_round_rect(g, x, 102.0f, 64.0f, 3.0f, 1.5f, C_YELLOW);
  text(g, UI_R16, C_DIM, X0, 134, 18, COL_W,
       "Wi-Fi is set in the badge launcher.");
}

static void draw_ready(gfx_t *g, const ui_state_t *st) {
  char name[sizeof(st->device_name) * 2];
  upper(name, sizeof(name), st->device_name);
  status_bar(g, st, ICON_NONE, name);
  text(g, UI_R30, C_WHITE, X0, 50, 32, COL_W, "Ready when you are");
  text(g, UI_R20, C_LILAC, X0, 86, 24, COL_W, "Connect and play some music");
  label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, X0, 138, 12, 0, "NETWORK");
  if (st->wifi_off) {
    text(g, UI_R20, C_WHITE, X0, 152, 22, COL_W, "Wi-Fi off: Bluetooth only");
    text(g, UI_R15, C_DIM, X0, 176, 16, COL_W,
         "Turn it on in Settings \xE2\x80\xBA Streaming.");
    return;
  }
  text(g, UI_R20, C_WHITE, X0, 152, 22, COL_W,
       st->ethernet ? "Ethernet" : st->ssid);
  label(g, UI_R15, C_DIM, 0.06f, GFX_LEFT, X0, 176, 16, COL_W, st->ip);
}

static void draw_pairing(gfx_t *g, const ui_state_t *st) {
  status_bar(g, st, ICON_NONE, "BLUETOOTH");
  text(g, UI_R18, C_LILAC, X0, 52, 20, COL_W,
       "Does your phone show this number?");
  const unsigned n = (unsigned)(st->pair_number % 1000000U);
  char number[16];
  snprintf(number, sizeof(number), "%03u %03u", n / 1000U, n % 1000U);
  label(g, UI_L58, C_YELLOW, 0.04f, GFX_LEFT, X0, 78, 62, COL_W, number);
  key_hint(g, 162, "A", "PAIR", C_YELLOW);
  key_hint(g, 190, "B", "CANCEL", C_DIM);
}

static void draw_playing(gfx_t *g, const ui_state_t *st) {
  char bar[48];
  char src[24];
  upper(src, sizeof(src), st->source ? st->source : "");
  snprintf(bar, sizeof(bar), st->paused ? "%s \xC2\xB7 PAUSED" : "%s", src);
  status_bar(g, st, st->paused ? ICON_PAUSE : ICON_PLAY, bar);

  const char *title = st->title[0] ? st->title : "Connected";
  if (st->cover) {
    gfx_blit(g, X0, 48, UI_COVER, UI_COVER, st->cover);
    gfx_round_corners(g, X0, 48.0f, UI_COVER, UI_COVER, 2.5f, C_BG);
    const int x = X0 + UI_COVER + 12;
    const int w = X1 - x;
    gfx_style_t ts = style(UI_R26, C_WHITE, 0.0f);
    gfx_text_wrap(g, &ts, x, 46, 28, w, 2, title);
    text(g, UI_R18, C_LILAC, x, 106, 22, w, st->artist);
    text(g, UI_R15, C_DIM, x, 130, 18, w, st->album);
  } else {
    text(g, UI_R38, C_WHITE, X0, 54, 42, COL_W, title);
    text(g, UI_R20, C_LILAC, X0, 100, 24, COL_W, st->artist);
    text(g, UI_R16, C_DIM, X0, 126, 20, COL_W, st->album);
  }
  progress(g, st);
}

// ============================================================================
// Settings menu
// ============================================================================

#define ROW_TOP   50 // first row's line box
#define ROW_STEP  30
#define VALUE_X   296 // right edge of a row's value, left of the chevron
#define HINT_TOP  220
#define NOTE_TEXT C_DIM

static void chevron(gfx_t *g, int top, uint16_t c) {
  const float x = 299.0f, y = (float)top + 5.0f;
  const float p[] = {x + 1.2f, y + 1.2f, x + 4.8f,
                     y + 5.0f, x + 1.2f, y + 8.8f};
  gfx_polyline(g, p, 3, 1.5f, c);
}

// The yellow tick left of the selected row.
static void cursor_mark(gfx_t *g, int top) {
  gfx_round_rect(g, 8.0f, (float)top + 2.0f, 3.0f, 16.0f, 1.5f, C_YELLOW);
}

static void hints(gfx_t *g, const ui_menu_t *m) {
  int x = X0;
  // EQ Pro lists filters a little lower.
  const int top = m->kind == UI_PAGE_EQ_PRO ? HINT_TOP + 4 : HINT_TOP;
  for (int i = 0; i < UI_MENU_HINTS; i++) {
    if (m->hints[i][0]) {
      x += label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, x, top, 12, 0, m->hints[i]);
      x += 14;
    }
  }
}

static void list_row(gfx_t *g, const ui_row_t *row, int top, bool selected) {
  const uint16_t label_c =
      row->dimmed ? C_DIM : (selected ? C_YELLOW : C_WHITE);
  const uint16_t value_c =
      row->dimmed ? C_DIM : (selected ? C_YELLOW : C_LILAC);
  if (selected) {
    cursor_mark(g, top);
  }
  if (row->kind == UI_ROW_RADIO) {
    const float cx = X0 + 7.0f, cy = (float)top + 10.0f;
    gfx_circle(g, cx, cy, 6.75f, label_c);
    gfx_circle(g, cx, cy, 5.25f, C_BG);
    if (row->checked) {
      gfx_circle(g, cx, cy, 3.0f, label_c);
    }
    text(g, UI_R18, label_c, X0 + 24, top - 1, 20, COL_W - 24, row->label);
    return;
  }
  text(g, UI_R18, label_c, X0, top, 20, 170, row->label);
  char value[sizeof(row->value) + 16];
  if (row->kind == UI_ROW_ADJUST && selected) {
    snprintf(value, sizeof(value), "\xE2\x97\x82 %s \xE2\x96\xB8",
             row->value); // ◂ value ▸
  } else {
    snprintf(value, sizeof(value), "%s", row->value);
  }
  gfx_style_t vs = style(UI_R15, value_c, 0.0f);
  vs.align = GFX_RIGHT;
  const int right = row->kind == UI_ROW_LINK ? VALUE_X : X1;
  gfx_text(g, &vs, right, top, 20, right - (X0 + 162), value);
  if (row->kind == UI_ROW_LINK) {
    chevron(g, top, value_c);
  }
}

static void draw_menu_list(gfx_t *g, const ui_menu_t *m) {
  int top = ROW_TOP;
  for (int i = 0; i < m->row_count; i++) {
    const bool radio = m->rows[i].kind == UI_ROW_RADIO;
    list_row(g, &m->rows[i], top, i == m->cursor);
    if (!radio && i + 1 < m->row_count) {
      gfx_rect(g, X0, top + 26, COL_W, 1, C_RULE);
    }
    top += ROW_STEP;
  }
  if (m->note[0]) {
    // As the design places it: just under radio rows, a little higher
    // under a list (whose rows end in a rule, not a ring).
    const bool radio =
        m->row_count > 0 && m->rows[m->row_count - 1].kind == UI_ROW_RADIO;
    gfx_style_t ns = style(UI_R13, NOTE_TEXT, 0.0f);
    gfx_text_wrap(g, &ns, X0, top + (radio ? 2 : -2), 16, COL_W, 2, m->note);
  }
}

static void draw_menu_info(gfx_t *g, const ui_menu_t *m) {
  for (int i = 0; i < m->row_count; i++) {
    const int top = ROW_TOP + i * 28;
    text(g, UI_R15, C_DIM, X0, top, 18, 120, m->rows[i].label);
    gfx_style_t vs = style(UI_R15, C_WHITE, 0.0f);
    vs.align = GFX_RIGHT;
    gfx_text(g, &vs, X1, top, 18, 168, m->rows[i].value);
  }
}

// The keyboard: three rows of ten characters and a row of keys.
static const char *const k_keys_letters[3] = {"qwertyuiop", "asdfghjkl'",
                                              "zxcvbnm-.!"};
static const char *const k_keys_digits[3] = {"1234567890", "@#&()_+:;?",
                                             "/*=%,~$<>\""};
static const struct {
  int x, w;
  const char *label;
} k_bottom[5] = {{16, 40, "\xE2\x87\xA7"}, // ⇧
                 {61, 40, "123"},
                 {106, 120, "space"},
                 {231, 34, "\xE2\x8C\xAB"}, // ⌫
                 {270, 34, "OK"}};

char ui_keyboard_char(const ui_menu_t *m, int row, int col) {
  const char *const *rows = m->kb_digits ? k_keys_digits : k_keys_letters;
  char c = rows[row][col];
  if (m->kb_shift && c >= 'a' && c <= 'z') {
    c = (char)(c - 32);
  }
  return c;
}

int ui_keyboard_bottom_col(int col_in_row) {
  // The key under a letter column: by the middle of that column.
  const int x = X0 + col_in_row * 29 + 13;
  for (int i = 4; i >= 0; i--) {
    if (x >= k_bottom[i].x) {
      return i;
    }
  }
  return 0;
}

int ui_keyboard_row_col(int bottom) {
  const int x = k_bottom[bottom].x + k_bottom[bottom].w / 2;
  const int col = (x - X0) / 29;
  return col > 9 ? 9 : col;
}

static void draw_menu_keyboard(gfx_t *g, const ui_menu_t *m) {
  label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, X0, 46, 12, 0, m->kb_label);
  // The name with a caret after it, the end kept in view.
  char shown[sizeof(m->kb_text) + 2];
  snprintf(shown, sizeof(shown), "%s|", m->kb_text);
  gfx_style_t ts = style(UI_R22, C_WHITE, 0.0f);
  const int w = gfx_text_width(&ts, shown);
  if (w > COL_W) {
    ts.align = GFX_RIGHT;
    const gfx_rect_t clip = gfx_save_clip(g);
    gfx_clip_within(g, X0, 0, X1, H);
    gfx_text(g, &ts, X1, 60, 26, 0, shown);
    gfx_restore_clip(g, clip);
  } else {
    gfx_text(g, &ts, X0, 60, 26, 0, shown);
  }
  gfx_rect(g, X0, 88, COL_W, 1, C_LILAC);

  for (int r = 0; r < 3; r++) {
    const int top = 100 + r * 28;
    const bool row_sel = m->kb_row == r;
    for (int c = 0; c < 10; c++) {
      const int x = X0 + c * 29;
      const bool sel = row_sel && m->kb_col == c;
      char key[2] = {ui_keyboard_char(m, r, c), '\0'};
      if (sel) {
        gfx_round_rect(g, (float)x, (float)top, 26.0f, 24.0f, 2.5f, C_YELLOW);
      }
      gfx_style_t ks =
          style(UI_R16, sel ? C_BG : (row_sel ? C_YELLOW : C_LILAC), 0.0f);
      ks.align = GFX_CENTER;
      gfx_text(g, &ks, x + 13, top, 23, 0, key);
    }
  }
  const bool bottom_sel = m->kb_row == 3;
  for (int i = 0; i < 5; i++) {
    const bool sel = bottom_sel && m->kb_col == i;
    const uint16_t c = bottom_sel ? C_YELLOW : C_LILAC;
    if (sel) {
      gfx_round_rect(g, (float)k_bottom[i].x, 184.0f, (float)k_bottom[i].w,
                     24.0f, 2.5f, C_YELLOW);
    } else {
      gfx_round_frame(g, (float)k_bottom[i].x, 184.0f, (float)k_bottom[i].w,
                      24.0f, 2.5f, 1.0f, c);
    }
    const bool lit = (i == 0 && m->kb_shift) || (i == 1 && m->kb_digits);
    gfx_style_t ks = style(UI_S13, sel ? C_BG : c, 0.06f);
    ks.align = GFX_CENTER;
    gfx_text(g, &ks, k_bottom[i].x + k_bottom[i].w / 2, 185, 22, 0,
             i == 1 && m->kb_digits ? "abc" : k_bottom[i].label);
    if (lit && !sel) {
      gfx_rect(g, k_bottom[i].x + 6, 204, k_bottom[i].w - 12, 1, c);
    }
  }
}

// ----------------------------------------------------------------------------
// Equaliser pages
// ----------------------------------------------------------------------------

static void format_db(char *buf, size_t len, int half_db, bool decimals) {
  const char *sign = half_db > 0 ? "+" : (half_db < 0 ? "\xE2\x88\x92" : "");
  const int a = half_db < 0 ? -half_db : half_db;
  if (decimals) {
    snprintf(buf, len, "%s%d.%d dB", sign, a / 2, (a % 2) * 5);
  } else if (a % 2) {
    snprintf(buf, len, "%s%d.5 dB", sign, a / 2);
  } else {
    snprintf(buf, len, "%s%d dB", sign, a / 2);
  }
}

// Bass, mid and treble: a slider each from -12 to +12 dB around a centre
// tick, and "Reset to flat" under them.
static void draw_eq_basic(gfx_t *g, const ui_menu_t *m) {
  const float px_per_half_db = 80.0f / 24.0f;
  for (int i = 0; i < m->eq_bands; i++) {
    const int top = 48 + i * 34;
    const bool sel = m->cursor == i;
    const uint16_t c = sel ? C_YELLOW : C_WHITE;
    if (sel) {
      cursor_mark(g, top);
    }
    text(g, UI_R18, c, X0, top, 20, 70, m->rows[i].label);
    const float mid = (float)top + 10.5f;
    gfx_rect(g, 96, top + 10, 160, 1, c);
    gfx_rect(g, 176, top + 6, 1, 9, c);
    const float x = 176.5f + (float)m->eq_half_db[i] * px_per_half_db;
    if (x != 176.5f) {
      const float x0 = x < 176.5f ? x : 176.5f;
      gfx_round_rect(g, x0, mid - 1.5f, fabsf(x - 176.5f), 3.0f, 1.5f, c);
    }
    gfx_circle(g, x, mid, 4.5f, c);
    char db[16];
    format_db(db, sizeof(db), m->eq_half_db[i], false);
    gfx_style_t vs = style(UI_R15, c, 0.0f);
    vs.align = GFX_RIGHT;
    gfx_text(g, &vs, X1, top, 20, 0, db);
  }
  gfx_rect(g, X0, 154, COL_W, 1, C_RULE);
  const bool sel = m->cursor == m->eq_bands;
  if (sel) {
    cursor_mark(g, 164);
  }
  text(g, UI_R18, sel ? C_YELLOW : C_WHITE, X0, 164, 20, COL_W,
       "Reset to flat");
}

static void dashed_hline(gfx_t *g, int x0, int x1, int y, int dash, int step,
                         uint16_t c) {
  for (int x = x0; x < x1; x += step) {
    gfx_rect(g, x, y, x + dash > x1 ? x1 - x : dash, 1, c);
  }
}

// Fifteen bands as vertical sliders, 4 px a dB around a dashed 0 dB line.
static void draw_eq_advanced(gfx_t *g, const ui_menu_t *m) {
  gfx_style_t hs = style(UI_R18, C_YELLOW, 0.0f);
  gfx_text(g, &hs, X0, 44, 22, 0, m->eq_head[0]);
  hs = style(UI_R22, C_YELLOW, 0.0f);
  hs.align = GFX_RIGHT;
  gfx_text(g, &hs, X1, 44, 22, 0, m->eq_head[1]);

  const int top = 78, zero = 126;
  dashed_hline(g, X0, X1, zero, 2, 5, C_LILAC);
  for (int i = 0; i < m->eq_bands; i++) {
    const int x = 23 + i * 19;
    const bool sel = m->cursor == i;
    gfx_rect(g, x, top, 1, 96, C_LILAC);
    const float y = (float)zero - (float)m->eq_half_db[i] * 2.0f;
    const float y0 = y < (float)zero ? y : (float)zero;
    if (y != (float)zero) {
      gfx_round_rect(g, (float)x - 1.0f, y0, 3.0f, fabsf(y - (float)zero), 1.5f,
                     C_LILAC);
    }
    if (sel) {
      gfx_round_rect(g, (float)x - 6.0f, y - 3.0f, 13.0f, 6.0f, 2.5f, C_YELLOW);
      gfx_triangle(g, (float)x - 4.0f, 184.0f, (float)x + 0.5f, 179.0f,
                   (float)x + 5.0f, 184.0f, C_YELLOW);
    } else {
      gfx_round_rect(g, (float)x - 4.0f, y - 1.5f, 9.0f, 3.0f, 1.5f, C_LILAC);
    }
  }
  static const char *const k_labels[8] = {"25", "63",   "160",  "400",
                                          "1K", "2.5K", "6.3K", "16K"};
  for (int j = 0; j < 8; j++) {
    label(g, UI_S10, C_DIM, 0.04f, GFX_CENTER, 23 + j * 38, 188, 12, 0,
          k_labels[j]);
  }
}

// A response curve over a box, 0 dB dashed through its middle.
static void draw_curve(gfx_t *g, const ui_menu_t *m, int top, int h,
                       float px_per_half_db, uint16_t zero_c) {
  const int zero = top + h / 2;
  dashed_hline(g, X0, X1, zero, 2, 6, zero_c);
  float pts[UI_CURVE * 2];
  int n = 0;
  for (int i = 0; i < UI_CURVE; i++) {
    float y = (float)zero - (float)m->curve[i] * px_per_half_db;
    y = y < (float)top ? (float)top
                       : (y > (float)(top + h) ? (float)(top + h) : y);
    pts[n * 2] = (float)(X0 + i * 2);
    pts[n * 2 + 1] = y;
    n++;
  }
  // gfx_polyline() takes a handful of points: draw it in short runs.
  for (int i = 0; i + 1 < n; i += 7) {
    const int count = n - i < 8 ? n - i : 8;
    gfx_polyline(g, &pts[i * 2], count, 1.5f, C_YELLOW);
  }
}

// The frequency axis under a curve.
static void curve_axis(gfx_t *g, int top) {
  static const char *const k_axis[4] = {"20 HZ", "200", "2K", "20K"};
  for (int j = 0; j < 4; j++) {
    label(g, UI_S10, C_DIM, 0.08f,
          j == 0 ? GFX_LEFT : (j == 3 ? GFX_RIGHT : GFX_CENTER),
          j == 3 ? X1 : X0 + j * 96, top, 12, 0, k_axis[j]);
  }
}

// Off: the flat response Pro's page would show, and what it means.
static void draw_eq_off(gfx_t *g, const ui_menu_t *m) {
  draw_curve(g, m, 44, 44, 22.0f / 24.0f, C_RULE);
  curve_axis(g, 94);
  text(g, UI_R28, C_WHITE, X0, 120, 32, COL_W, m->kb_text);
  gfx_style_t ns = style(UI_R16, C_LILAC, 0.0f);
  gfx_text_wrap(g, &ns, X0, 156, 20, COL_W, 2, m->note);
}

static void draw_eq_pro(gfx_t *g, const ui_menu_t *m) {
  if (m->has_curve) {
    draw_curve(g, m, 44, 44, 22.0f / 24.0f, C_RULE);
  }
  curve_axis(g, 94);
  // Row 0 is the channel; the filters follow, four at a time.
  const ui_row_t *ch = &m->rows[0];
  const bool ch_sel = m->cursor == 0;
  list_row(g, ch, 114, ch_sel);
  gfx_rect(g, X0, 140, COL_W, 1, C_RULE);
  for (int r = 1; r < m->row_count; r++) {
    const int top = 142 + (r - 1) * 20;
    const ui_row_t *row = &m->rows[r];
    const bool sel = m->cursor == r;
    const uint16_t lc = row->dimmed ? C_DIM : (sel ? C_YELLOW : C_WHITE);
    const uint16_t vc = row->dimmed ? C_DIM : (sel ? C_YELLOW : C_LILAC);
    if (sel) {
      gfx_round_rect(g, 8.0f, (float)top + 2.0f, 3.0f, 14.0f, 1.5f, C_YELLOW);
    }
    char num[4];
    snprintf(num, sizeof(num), "%d", row->number);
    text(g, UI_S13, lc, X0, top, 20, 16, num);
    text(g, UI_R16, lc, X0 + 18, top, 20, 110, row->label);
    gfx_style_t vs = style(UI_R15, vc, 0.0f);
    vs.align = GFX_RIGHT;
    gfx_text(g, &vs, VALUE_X, top, 20, 150, row->value);
    chevron(g, top, vc);
  }
}

static void draw_eq_filter(gfx_t *g, const ui_menu_t *m) {
  if (m->has_curve) {
    draw_curve(g, m, 44, 36, 18.0f / 24.0f, C_YELLOW);
  }
  for (int i = 0; i < m->row_count; i++) {
    const int top = 92 + i * 26;
    list_row(g, &m->rows[i], top, i == m->cursor);
    if (i + 1 < m->row_count) {
      gfx_rect(g, X0, top + 26, COL_W, 1, C_RULE);
    }
  }
}

// On/off and visibility, then the paired devices under their own heading.
static void draw_bluetooth(gfx_t *g, const ui_menu_t *m) {
  list_row(g, &m->rows[0], ROW_TOP, m->cursor == 0);
  gfx_rect(g, X0, ROW_TOP + 26, COL_W, 1, C_RULE);
  list_row(g, &m->rows[1], ROW_TOP + ROW_STEP, m->cursor == 1);
  label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, X0, 114, 12, 0, "PAIRED DEVICES");
  int top = 132;
  for (int i = 2; i < m->row_count; i++) {
    list_row(g, &m->rows[i], top, i == m->cursor);
    if (i + 1 < m->row_count) {
      gfx_rect(g, X0, top + 26, COL_W, 1, C_RULE);
    }
    top += ROW_STEP;
  }
  if (m->note[0]) {
    text(g, UI_R15, C_DIM, X0, 132, 20, COL_W, m->note);
  }
}

// One device: its name, how it is, then disconnect (while connected) and
// forget.
static void draw_bt_device(gfx_t *g, const ui_menu_t *m) {
  text(g, UI_R28, C_WHITE, X0, 48, 32, COL_W, m->kb_text);
  text(g, UI_R15, C_LILAC, X0, 82, 18, COL_W, m->kb_label);
  int top = 118;
  for (int i = 0; i < m->row_count; i++) {
    list_row(g, &m->rows[i], top, m->cursor == i);
    if (i + 1 < m->row_count) {
      gfx_rect(g, X0, top + 26, COL_W, 1, C_RULE);
    }
    top += ROW_STEP;
  }
  if (m->note[0]) {
    gfx_style_t ns = style(UI_R13, NOTE_TEXT, 0.0f);
    gfx_text_wrap(g, &ns, X0, top + 2, 16, COL_W, 2, m->note);
  }
}

// Are you sure: the question, what it means, and the two keys.
static void draw_confirm(gfx_t *g, const ui_menu_t *m) {
  text(g, UI_R28, C_WHITE, X0, 52, 32, COL_W, m->kb_text);
  text(g, UI_R16, C_LILAC, X0, 90, 20, COL_W, m->note);
  key_hint(g, 150, "A", m->kb_label, C_YELLOW);
  key_hint(g, 178, "B", "CANCEL", C_DIM);
}

// On/off, the PIN and the server side by side, then the two actions.
#define SS_COL2 (X0 + 150)

static void draw_sendspin(gfx_t *g, const ui_menu_t *m) {
  list_row(g, &m->rows[0], ROW_TOP, m->cursor == 0);
  gfx_rect(g, X0, ROW_TOP + 26, COL_W, 1, C_RULE);
  label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, X0, 86, 12, 0, "PAIRING PIN");
  label(g, UI_R24, C_YELLOW, 0.06f, GFX_LEFT, X0, 100, 26, SS_COL2 - X0 - 8,
        m->kb_text);
  label(g, UI_S11, C_DIM, 0.16f, GFX_LEFT, SS_COL2, 86, 12, 0, "SERVER");
  text(g, UI_R18, C_LILAC, SS_COL2, 103, 20, X1 - SS_COL2, m->kb_label);
  int top = 136;
  for (int i = 1; i < m->row_count; i++) {
    gfx_rect(g, X0, top - 6, COL_W, 1, C_RULE);
    list_row(g, &m->rows[i], top, m->cursor == i);
    top += ROW_STEP;
  }
  text(g, UI_R13, C_DIM, X0, top - 2, 16, COL_W, m->note);
}

static void draw_menu(gfx_t *g, const ui_state_t *st) {
  const ui_menu_t *m = &st->menu;
  status_bar(g, st, ICON_NONE, m->title);
  switch (m->kind) {
  case UI_PAGE_LIST:
    draw_menu_list(g, m);
    break;
  case UI_PAGE_INFO:
    draw_menu_info(g, m);
    break;
  case UI_PAGE_KEYBOARD:
    draw_menu_keyboard(g, m);
    break;
  case UI_PAGE_EQ_OFF:
    draw_eq_off(g, m);
    break;
  case UI_PAGE_EQ_BASIC:
    draw_eq_basic(g, m);
    break;
  case UI_PAGE_EQ_ADVANCED:
    draw_eq_advanced(g, m);
    break;
  case UI_PAGE_EQ_PRO:
    draw_eq_pro(g, m);
    break;
  case UI_PAGE_EQ_FILTER:
    draw_eq_filter(g, m);
    break;
  case UI_PAGE_SENDSPIN:
    draw_sendspin(g, m);
    break;
  case UI_PAGE_BLUETOOTH:
    draw_bluetooth(g, m);
    break;
  case UI_PAGE_BT_DEVICE:
    draw_bt_device(g, m);
    break;
  case UI_PAGE_CONFIRM:
    draw_confirm(g, m);
    break;
  default:
    break;
  }
  hints(g, m);
}

bool ui_damage(const ui_state_t *before, const ui_state_t *now, int *y0,
               int *y1) {
  ui_state_t a = *before;
  const ui_state_t *b = now;
  *y0 = H;
  *y1 = 0;
#define DAMAGE(lo, hi)             \
  do {                             \
    *y0 = (lo) < *y0 ? (lo) : *y0; \
    *y1 = (hi) > *y1 ? (hi) : *y1; \
  } while (0)
  // What changes on its own, each in its own rows; anything else redraws
  // the screen.
  if (a.position_s != b->position_s) {
    DAMAGE(180, 214); // progress bar and times
    a.position_s = b->position_s;
  }
  if (a.tick != b->tick) {
    DAMAGE(100, 106); // the connecting bar
    a.tick = b->tick;
  }
  if (a.wifi != b->wifi || a.wifi_bars != b->wifi_bars ||
      a.bluetooth != b->bluetooth || a.has_battery != b->has_battery ||
      a.battery_percent != b->battery_percent || a.charging != b->charging) {
    DAMAGE(0, 36); // status bar
    a.wifi = b->wifi;
    a.wifi_bars = b->wifi_bars;
    a.bluetooth = b->bluetooth;
    a.has_battery = b->has_battery;
    a.battery_percent = b->battery_percent;
    a.charging = b->charging;
  }
  if (a.show_volume && b->show_volume &&
      (a.volume_percent != b->volume_percent || a.muted != b->muted)) {
    DAMAGE(OVER_Y, H); // the volume overlay
    a.volume_percent = b->volume_percent;
    a.muted = b->muted;
  }
#undef DAMAGE
  // Both states are zeroed before they are filled in, so their padding
  // agrees; were it ever not to, the cost is one full redraw.
  // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison)
  if (memcmp(&a, b, sizeof(a)) != 0) {
    *y0 = 0;
    *y1 = H;
  }
  return *y1 > *y0;
}

void ui_draw(gfx_t *g, const ui_state_t *st) {
  gfx_fill(g, C_BG);
  switch (st->mode) {
  case UI_SETUP:
    draw_setup(g, st);
    break;
  case UI_CONNECTING:
    draw_connecting(g, st);
    break;
  case UI_READY:
    draw_ready(g, st);
    break;
  case UI_PAIRING:
    draw_pairing(g, st);
    break;
  case UI_PLAYING:
    draw_playing(g, st);
    break;
  case UI_MENU:
    draw_menu(g, st);
    break;
  }
  overlay(g, st);
}
