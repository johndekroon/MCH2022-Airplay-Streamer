// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "round_ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define CENTER      (ROUND_UI_SIZE / 2)
#define EDGE_MARGIN 6 // kept clear inside the circle

#define VOLUME_SHOW_MS 1500
#define TOAST_SHOW_MS  2200
#define INFO_SHOW_MS   20000

// Colours: black panel, white text, the badge's pink as the accent.
#define COLOR_TEXT    lv_color_hex(0xFFFFFF)
#define COLOR_SUBTLE  lv_color_hex(0xB4B4B4)
#define COLOR_DIM     lv_color_hex(0x7A7A7A)
#define COLOR_ACCENT  lv_color_hex(0xFF5CA8)
#define COLOR_TRACK   lv_color_hex(0x262626)
#define COLOR_PAUSED  lv_color_hex(0xFFB020)
#define COLOR_MUTED   lv_color_hex(0xFF4A4A)
#define COLOR_OVERLAY lv_color_hex(0x000000)
#define COLOR_TOAST   lv_color_hex(0x2C2C2C)

// At or below this the battery level shows in red.
#define BATTERY_LOW_PERCENT 15

// A page is a full-screen layer of labels; the text of each label is
// remembered so it is only set (which restarts its scrolling) on change.
#define LINE_TEXT_MAX 96
#define INFO_TEXT_MAX 256

typedef struct {
  lv_obj_t *obj;
  char text[LINE_TEXT_MAX];
} line_t;

typedef struct {
  lv_obj_t *page;
  line_t icon, title, line1, line2, line3, line4;
} message_page_t;

struct round_ui {
  round_ui_fonts_t fonts;
  lv_obj_t *screen;

  message_page_t message; // setup, connecting, ready

  lv_obj_t *playing;
  lv_obj_t *progress;
  line_t status, title, artist, album, time, footer;
  int32_t progress_value;

  lv_obj_t *info;
  line_t info_title, info_hint;
  lv_obj_t *info_body;
  char info_text[INFO_TEXT_MAX];
  bool info_open;
  uint32_t info_opened_ms;

  lv_obj_t *volume;
  lv_obj_t *volume_arc;
  line_t volume_value, volume_caption;
  bool volume_open;
  uint32_t volume_opened_ms;

  lv_obj_t *toast;
  line_t toast_text;
  bool toast_open;
  uint32_t toast_opened_ms;

  round_ui_mode_t shown_mode;
  bool first_update;
};

// ============================================================================
// Geometry
// ============================================================================

int32_t round_ui_chord_width(int32_t y, int32_t h) {
  // The line's worst row is the one furthest from the centre.
  int32_t top = CENTER - y;
  int32_t bottom = (y + h) - CENTER;
  int32_t d = top > bottom ? top : bottom;
  if (d < 0) {
    d = 0;
  }
  int32_t r = CENTER - EDGE_MARGIN;
  if (d >= r) {
    return 0;
  }
  int32_t half = (int32_t)sqrtf((float)(r * r - d * d));
  return 2 * half;
}

void round_ui_format_time(uint32_t secs, char *out, size_t len) {
  if (secs >= 3600) {
    snprintf(out, len, "%lu:%02lu:%02lu", (unsigned long)(secs / 3600),
             (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60));
  } else {
    snprintf(out, len, "%lu:%02lu", (unsigned long)(secs / 60),
             (unsigned long)(secs % 60));
  }
}

// ============================================================================
// Building blocks
// ============================================================================

static lv_obj_t *layer(lv_obj_t *parent) {
  lv_obj_t *obj = lv_obj_create(parent);
  lv_obj_remove_style_all(obj);
  lv_obj_set_size(obj, ROUND_UI_SIZE, ROUND_UI_SIZE);
  lv_obj_set_pos(obj, 0, 0);
  lv_obj_set_scrollable(obj, false);
  lv_obj_set_clickable(obj, false);
  return obj;
}

// A centred line at height y, as wide as the circle allows there. Long text
// scrolls (marquee) instead of being cut off.
static void line_init(line_t *line, lv_obj_t *parent, const lv_font_t *font,
                      lv_color_t color, int32_t y) {
  int32_t h = lv_font_get_line_height(font);
  line->obj = lv_label_create(parent);
  line->text[0] = '\0';
  lv_obj_set_style_text_font(line->obj, font, 0);
  lv_obj_set_style_text_color(line->obj, color, 0);
  lv_obj_set_style_text_align(line->obj, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_width(line->obj, round_ui_chord_width(y, h));
  lv_label_set_long_mode(line->obj, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
  lv_label_set_text(line->obj, "");
  lv_obj_align(line->obj, LV_ALIGN_TOP_MID, 0, y);
}

static void line_set(line_t *line, const char *text) {
  if (text == NULL) {
    text = "";
  }
  if (strncmp(line->text, text, sizeof(line->text)) == 0) {
    return;
  }
  snprintf(line->text, sizeof(line->text), "%s", text);
  lv_label_set_text(line->obj, line->text);
}

static void line_color(line_t *line, lv_color_t color) {
  lv_obj_set_style_text_color(line->obj, color, 0);
}

static void show(lv_obj_t *obj, bool visible) {
  lv_obj_set_hidden(obj, !visible);
}

static lv_obj_t *ring(lv_obj_t *parent, int32_t diameter, int32_t width,
                      lv_color_t track, lv_color_t indicator) {
  lv_obj_t *arc = lv_arc_create(parent);
  lv_obj_set_size(arc, diameter, diameter);
  lv_obj_center(arc);
  lv_arc_set_rotation(arc, 270); // start at 12 o'clock
  lv_arc_set_bg_angles(arc, 0, 360);
  lv_arc_set_range(arc, 0, 1000);
  lv_arc_set_value(arc, 0);
  lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
  lv_obj_set_clickable(arc, false);
  lv_obj_set_style_arc_width(arc, width, LV_PART_MAIN);
  lv_obj_set_style_arc_width(arc, width, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(arc, track, LV_PART_MAIN);
  lv_obj_set_style_arc_color(arc, indicator, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
  lv_obj_set_style_pad_all(arc, 0, LV_PART_MAIN);
  return arc;
}

// ============================================================================
// Fonts
// ============================================================================

#define FONT_SMALL_PX 14
#define FONT_BODY_PX  17
#define FONT_TITLE_PX 22

bool round_ui_fonts_init(const void *ttf, size_t ttf_len,
                         round_ui_fonts_t *out) {
  out->small = &lv_font_montserrat_14;
  out->body = &lv_font_montserrat_16;
  out->title = &lv_font_montserrat_22;
  out->huge = &lv_font_montserrat_48;
#if LV_USE_TINY_TTF
  if (ttf == NULL || ttf_len == 0) {
    return false;
  }
  lv_font_t *small = lv_tiny_ttf_create_data(ttf, ttf_len, FONT_SMALL_PX);
  lv_font_t *body = lv_tiny_ttf_create_data(ttf, ttf_len, FONT_BODY_PX);
  lv_font_t *title = lv_tiny_ttf_create_data(ttf, ttf_len, FONT_TITLE_PX);
  if (small == NULL || body == NULL || title == NULL) {
    if (small) {
      lv_tiny_ttf_destroy(small);
    }
    if (body) {
      lv_tiny_ttf_destroy(body);
    }
    if (title) {
      lv_tiny_ttf_destroy(title);
    }
    return false;
  }
  small->fallback = &lv_font_montserrat_14;
  body->fallback = &lv_font_montserrat_16;
  title->fallback = &lv_font_montserrat_22;
  out->small = small;
  out->body = body;
  out->title = title;
  return true;
#else
  (void)ttf;
  (void)ttf_len;
  return false;
#endif
}

// ============================================================================
// Creation
// ============================================================================

static void create_message_page(round_ui_t *ui) {
  message_page_t *m = &ui->message;
  const round_ui_fonts_t *f = &ui->fonts;
  m->page = layer(ui->screen);
  line_init(&m->icon, m->page, f->huge, COLOR_ACCENT, 30);
  line_init(&m->title, m->page, f->title, COLOR_TEXT, 88);
  line_init(&m->line1, m->page, f->small, COLOR_SUBTLE, 124);
  line_init(&m->line2, m->page, f->body, COLOR_TEXT, 142);
  line_init(&m->line3, m->page, f->small, COLOR_SUBTLE, 170);
  line_init(&m->line4, m->page, f->body, COLOR_ACCENT, 188);
}

static void create_playing_page(round_ui_t *ui) {
  const round_ui_fonts_t *f = &ui->fonts;
  ui->playing = layer(ui->screen);
  ui->progress =
      ring(ui->playing, ROUND_UI_SIZE - 4, 5, COLOR_TRACK, COLOR_ACCENT);
  ui->progress_value = -1;
  line_init(&ui->status, ui->playing, f->small, COLOR_SUBTLE, 34);
  line_init(&ui->title, ui->playing, f->title, COLOR_TEXT, 68);
  line_init(&ui->artist, ui->playing, f->body, COLOR_SUBTLE, 102);
  line_init(&ui->album, ui->playing, f->small, COLOR_DIM, 128);
  line_init(&ui->time, ui->playing, f->small, COLOR_SUBTLE, 160);
  line_init(&ui->footer, ui->playing, f->small, COLOR_DIM, 188);
}

static void create_info_page(round_ui_t *ui) {
  const round_ui_fonts_t *f = &ui->fonts;
  ui->info = layer(ui->screen);
  lv_obj_set_style_bg_color(ui->info, COLOR_OVERLAY, 0);
  lv_obj_set_style_bg_opa(ui->info, LV_OPA_COVER, 0);
  ring(ui->info, ROUND_UI_SIZE - 4, 3, COLOR_ACCENT, COLOR_ACCENT);
  line_init(&ui->info_title, ui->info, f->title, COLOR_TEXT, 38);
  // Several lines in one label: wrapped, not scrolled, and narrow enough to
  // stay inside the circle from its first to its last line.
  ui->info_body = lv_label_create(ui->info);
  ui->info_text[0] = '\0';
  lv_obj_set_style_text_font(ui->info_body, f->small, 0);
  lv_obj_set_style_text_color(ui->info_body, COLOR_SUBTLE, 0);
  lv_obj_set_style_text_align(ui->info_body, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_line_space(ui->info_body, 3, 0);
  lv_obj_set_width(ui->info_body, round_ui_chord_width(72, 110));
  lv_label_set_long_mode(ui->info_body, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_set_height(ui->info_body, 110);
  lv_obj_align(ui->info_body, LV_ALIGN_TOP_MID, 0, 72);
  line_init(&ui->info_hint, ui->info, f->small, COLOR_DIM, 192);
  show(ui->info, false);
}

static void create_volume_overlay(round_ui_t *ui) {
  const round_ui_fonts_t *f = &ui->fonts;
  ui->volume = layer(ui->screen);
  lv_obj_set_style_bg_color(ui->volume, COLOR_OVERLAY, 0);
  lv_obj_set_style_bg_opa(ui->volume, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(ui->volume, LV_RADIUS_CIRCLE, 0);
  ui->volume_arc = ring(ui->volume, 196, 12, COLOR_TRACK, COLOR_ACCENT);
  lv_arc_set_range(ui->volume_arc, 0, 100);
  line_init(&ui->volume_value, ui->volume, f->huge, COLOR_TEXT, 84);
  line_init(&ui->volume_caption, ui->volume, f->small, COLOR_SUBTLE, 144);
  show(ui->volume, false);
}

static void create_toast(round_ui_t *ui) {
  ui->toast = lv_obj_create(ui->screen);
  lv_obj_remove_style_all(ui->toast);
  lv_obj_set_size(ui->toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(ui->toast, COLOR_TOAST, 0);
  lv_obj_set_style_bg_opa(ui->toast, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(ui->toast, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_pad_hor(ui->toast, 14, 0);
  lv_obj_set_style_pad_ver(ui->toast, 7, 0);
  lv_obj_set_scrollable(ui->toast, false);
  lv_obj_align(ui->toast, LV_ALIGN_TOP_MID, 0, 148);

  ui->toast_text.obj = lv_label_create(ui->toast);
  ui->toast_text.text[0] = '\0';
  lv_obj_set_style_text_font(ui->toast_text.obj, ui->fonts.small, 0);
  lv_obj_set_style_text_color(ui->toast_text.obj, COLOR_TEXT, 0);
  // Keeps a long message from running past the circle.
  lv_obj_set_style_max_width(ui->toast_text.obj,
                             round_ui_chord_width(148, 34) - 28, 0);
  lv_label_set_long_mode(ui->toast_text.obj, LV_LABEL_LONG_MODE_DOTS);
  show(ui->toast, false);
}

round_ui_t *round_ui_create(lv_obj_t *screen, const round_ui_fonts_t *fonts) {
  round_ui_t *ui = lv_malloc_zeroed(sizeof(*ui));
  if (ui == NULL) {
    return NULL;
  }
  ui->fonts = *fonts;
  ui->screen = screen;
  ui->first_update = true;

  lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
  lv_obj_set_scrollable(screen, false);

  create_message_page(ui);
  create_playing_page(ui);
  create_info_page(ui);
  create_volume_overlay(ui);
  create_toast(ui);
  show(ui->playing, false);
  return ui;
}

// ============================================================================
// Pages
// ============================================================================

static const char *battery_symbol(const round_ui_state_t *st) {
  if (st->charging) {
    return LV_SYMBOL_CHARGE;
  }
  if (st->battery_percent >= 90) {
    return LV_SYMBOL_BATTERY_FULL;
  }
  if (st->battery_percent >= 60) {
    return LV_SYMBOL_BATTERY_3;
  }
  if (st->battery_percent >= 35) {
    return LV_SYMBOL_BATTERY_2;
  }
  if (st->battery_percent > BATTERY_LOW_PERCENT) {
    return LV_SYMBOL_BATTERY_1;
  }
  return LV_SYMBOL_BATTERY_EMPTY;
}

static bool battery_low(const round_ui_state_t *st) {
  return st->has_battery && !st->charging &&
         st->battery_percent <= BATTERY_LOW_PERCENT;
}

static void fill_message_page(round_ui_t *ui, const round_ui_state_t *st) {
  message_page_t *m = &ui->message;
  char buf[LINE_TEXT_MAX];

  switch (st->mode) {
  case ROUND_UI_SETUP:
    line_set(&m->icon, LV_SYMBOL_WIFI);
    line_set(&m->title, "Wi-Fi setup");
    line_set(&m->line1, "Join the network");
    line_set(&m->line2, st->ap_ssid);
    line_set(&m->line3, "then open");
    line_set(&m->line4, "192.168.4.1");
    break;

  case ROUND_UI_CONNECTING:
    line_set(&m->icon, LV_SYMBOL_WIFI);
    line_set(&m->title, "Connecting");
    line_set(&m->line1, "to");
    line_set(&m->line2, st->wifi_ssid);
    if (st->ap_active && st->ap_ssid[0]) {
      line_set(&m->line3, "To change it, join");
      line_set(&m->line4, st->ap_ssid);
    } else {
      line_set(&m->line3, "");
      line_set(&m->line4, "");
    }
    break;

  case ROUND_UI_READY:
  default:
    line_set(&m->icon, LV_SYMBOL_AUDIO);
    line_set(&m->title, st->device_name);
    line_set(&m->line1, "");
    line_set(&m->line2, "Ready for AirPlay");
    if (st->has_battery) {
      snprintf(buf, sizeof(buf), "%s %d%%", battery_symbol(st),
               st->battery_percent);
      line_set(&m->line3, buf);
    } else {
      line_set(&m->line3, "");
    }
    snprintf(buf, sizeof(buf), "%s", st->ip);
    line_set(&m->line4, buf);
    break;
  }
  line_color(&m->line4, st->mode == ROUND_UI_READY ? COLOR_DIM : COLOR_ACCENT);
  line_color(&m->line3, st->mode == ROUND_UI_READY && battery_low(st)
                            ? COLOR_MUTED
                            : COLOR_SUBTLE);
}

static void fill_playing_page(round_ui_t *ui, const round_ui_state_t *st) {
  char buf[LINE_TEXT_MAX];

  if (st->muted) {
    line_set(&ui->status, LV_SYMBOL_MUTE "  Muted");
    line_color(&ui->status, COLOR_MUTED);
  } else if (!st->playing) {
    line_set(&ui->status, LV_SYMBOL_PAUSE "  Paused");
    line_color(&ui->status, COLOR_PAUSED);
  } else {
    line_set(&ui->status, LV_SYMBOL_PLAY "  AirPlay");
    line_color(&ui->status, COLOR_SUBTLE);
  }

  line_set(&ui->title, st->title[0] ? st->title : st->device_name);
  line_set(&ui->artist, st->artist);
  line_set(&ui->album, st->album);

  int32_t progress = 0;
  if (st->duration_s > 0) {
    uint32_t pos = st->position_s;
    if (pos > st->duration_s) {
      pos = st->duration_s;
    }
    char elapsed[16];
    char total[16];
    round_ui_format_time(pos, elapsed, sizeof(elapsed));
    round_ui_format_time(st->duration_s, total, sizeof(total));
    snprintf(buf, sizeof(buf), "%s / %s", elapsed, total);
    line_set(&ui->time, buf);
    progress = (int32_t)((uint64_t)pos * 1000 / st->duration_s);
  } else {
    line_set(&ui->time, "");
  }
  if (progress != ui->progress_value) {
    ui->progress_value = progress;
    lv_arc_set_value(ui->progress, progress);
  }

  const char *icon = st->muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MAX;
  // The level shows while muted too: it is what unmuting brings back.
  int n = snprintf(buf, sizeof(buf), "%s %d%%%s", icon, st->volume_percent,
                   st->headphones ? "  " LV_SYMBOL_AUDIO : "");
  if (st->has_battery && n > 0 && (size_t)n < sizeof(buf)) {
    snprintf(buf + n, sizeof(buf) - (size_t)n, "   %s %d%%", battery_symbol(st),
             st->battery_percent);
  }
  line_set(&ui->footer, buf);
  line_color(&ui->footer, battery_low(st) ? COLOR_MUTED : COLOR_DIM);
}

static void fill_info_page(round_ui_t *ui, const round_ui_state_t *st) {
  char body[INFO_TEXT_MAX];
  char signal[24] = "";
  if (st->rssi != 0) {
    snprintf(signal, sizeof(signal), " (%d dBm)", st->rssi);
  }
  int n = snprintf(body, sizeof(body), "%s%s\n%s\n%s",
                   st->wifi_ssid[0] ? st->wifi_ssid : "No Wi-Fi", signal,
                   st->ip[0] ? st->ip : "No IP address",
                   st->headphones ? "Output: headphones" : "Output: speaker");
  if (st->has_battery && n > 0 && (size_t)n < sizeof(body)) {
    n += snprintf(body + n, sizeof(body) - (size_t)n, "\nBattery %d%%%s",
                  st->battery_percent, st->charging ? ", charging" : "");
  }
  if (st->version && n > 0 && (size_t)n < sizeof(body)) {
    snprintf(body + n, sizeof(body) - (size_t)n, "\nFirmware %s", st->version);
  }
  line_set(&ui->info_title, st->device_name);
  if (strcmp(ui->info_text, body) != 0) {
    memcpy(ui->info_text, body, sizeof(ui->info_text));
    lv_label_set_text(ui->info_body, ui->info_text);
  }
  line_set(&ui->info_hint, "Hold again to close");
}

// ============================================================================
// Public API
// ============================================================================

static bool expired(uint32_t now_ms, uint32_t since_ms, uint32_t span_ms) {
  return (uint32_t)(now_ms - since_ms) >= span_ms;
}

void round_ui_update(round_ui_t *ui, const round_ui_state_t *st,
                     uint32_t now_ms) {
  bool playing_page = st->mode == ROUND_UI_NOW_PLAYING;
  if (ui->first_update || st->mode != ui->shown_mode) {
    show(ui->playing, playing_page);
    show(ui->message.page, !playing_page);
    ui->shown_mode = st->mode;
    ui->first_update = false;
  }
  if (playing_page) {
    fill_playing_page(ui, st);
  } else {
    fill_message_page(ui, st);
  }

  if (ui->info_open) {
    fill_info_page(ui, st);
    if (expired(now_ms, ui->info_opened_ms, INFO_SHOW_MS)) {
      ui->info_open = false;
      show(ui->info, false);
    }
  }
  if (ui->volume_open &&
      expired(now_ms, ui->volume_opened_ms, VOLUME_SHOW_MS)) {
    ui->volume_open = false;
    show(ui->volume, false);
  }
  if (ui->toast_open && expired(now_ms, ui->toast_opened_ms, TOAST_SHOW_MS)) {
    ui->toast_open = false;
    show(ui->toast, false);
  }
}

void round_ui_show_volume(round_ui_t *ui, int percent, bool muted,
                          bool headphones, uint32_t now_ms) {
  char buf[16];
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  if (muted) {
    line_set(&ui->volume_value, LV_SYMBOL_MUTE);
    line_set(&ui->volume_caption, "Muted");
    line_color(&ui->volume_caption, COLOR_MUTED);
    lv_arc_set_value(ui->volume_arc, 0);
  } else {
    snprintf(buf, sizeof(buf), "%d", percent);
    line_set(&ui->volume_value, buf);
    line_set(&ui->volume_caption, headphones ? "Headphone volume" : "Volume");
    line_color(&ui->volume_caption, COLOR_SUBTLE);
    lv_arc_set_value(ui->volume_arc, percent);
  }
  ui->volume_open = true;
  ui->volume_opened_ms = now_ms;
  show(ui->volume, true);
  lv_obj_move_foreground(ui->volume);
  lv_obj_move_foreground(ui->toast);
}

void round_ui_toast(round_ui_t *ui, const char *text, uint32_t now_ms) {
  line_set(&ui->toast_text, text);
  ui->toast_open = true;
  ui->toast_opened_ms = now_ms;
  show(ui->toast, true);
  lv_obj_move_foreground(ui->toast);
}

void round_ui_toggle_info(round_ui_t *ui, uint32_t now_ms) {
  ui->info_open = !ui->info_open;
  ui->info_opened_ms = now_ms;
  show(ui->info, ui->info_open);
  if (ui->info_open) {
    lv_obj_move_foreground(ui->info);
    lv_obj_move_foreground(ui->volume);
    lv_obj_move_foreground(ui->toast);
  }
}

bool round_ui_info_visible(const round_ui_t *ui) {
  return ui->info_open;
}
