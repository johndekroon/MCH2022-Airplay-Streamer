// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * Now-playing UI for a 240x240 round display (flow3r badge).
 *
 * Pure LVGL: it knows nothing about AirPlay, Wi-Fi or the panel. The display
 * driver fills a round_ui_state_t and calls round_ui_update(); the same code
 * renders on the host for the screenshot tests in tests/round_ui.
 *
 * Every element stays inside the circle the panel shows: a text line is only
 * as wide as the chord at its height.
 */

#include "lvgl.h"

#include <stdbool.h>
#include <stdint.h>

#define ROUND_UI_SIZE 240

typedef enum {
  ROUND_UI_SETUP,       ///< no Wi-Fi configured: how to set it up
  ROUND_UI_CONNECTING,  ///< joining the configured network
  ROUND_UI_READY,       ///< on the network, nothing playing
  ROUND_UI_NOW_PLAYING, ///< a sender is connected
} round_ui_mode_t;

typedef struct {
  round_ui_mode_t mode;

  // Network
  char device_name[65];
  char ap_ssid[33]; ///< setup network, shown while it is up
  bool ap_active;
  char wifi_ssid[33]; ///< configured network
  char ip[16];
  int rssi; ///< dBm, 0 when unknown

  // Playback (ROUND_UI_NOW_PLAYING)
  bool playing; ///< false: paused
  char title[64];
  char artist[64];
  char album[64];
  uint32_t duration_s;
  uint32_t position_s;

  // Audio
  int volume_percent;
  bool muted;
  bool headphones;

  // Battery
  bool has_battery;
  int battery_percent;
  bool charging;

  const char *version;
} round_ui_state_t;

typedef struct {
  const lv_font_t *small; ///< ~14 px: status lines, times
  const lv_font_t *body;  ///< ~17 px: artist, secondary lines
  const lv_font_t *title; ///< ~22 px: track title, device name
  const lv_font_t *huge;  ///< ~48 px: digits and symbols only
} round_ui_fonts_t;

typedef struct round_ui round_ui_t;

/**
 * Fonts for the UI from a TrueType file in memory (Montserrat on the
 * badge), rendered by LVGL's Tiny TTF so accented and Cyrillic titles show
 * properly. Symbols, and anything else the TTF lacks, fall back to LVGL's
 * built-in Montserrat. Without Tiny TTF or TTF data, the built-in fonts are
 * used as they are.
 *
 * @return true if the TTF fonts were created
 */
bool round_ui_fonts_init(const void *ttf, size_t ttf_len,
                         round_ui_fonts_t *out);

/**
 * Build the UI on @p screen. Call with the LVGL lock held, as for every
 * function here.
 */
round_ui_t *round_ui_create(lv_obj_t *screen, const round_ui_fonts_t *fonts);

/**
 * Show @p state. Cheap when nothing changed: labels are only rewritten when
 * their text does, so scrolling titles keep scrolling.
 */
void round_ui_update(round_ui_t *ui, const round_ui_state_t *state,
                     uint32_t now_ms);

/**
 * Show the volume gauge over everything for a moment.
 */
void round_ui_show_volume(round_ui_t *ui, int percent, bool muted,
                          bool headphones, uint32_t now_ms);

/**
 * Show a short message near the bottom for a moment.
 */
void round_ui_toast(round_ui_t *ui, const char *text, uint32_t now_ms);

/**
 * Open or close the information page (name, network, version).
 */
void round_ui_toggle_info(round_ui_t *ui, uint32_t now_ms);

bool round_ui_info_visible(const round_ui_t *ui);

/**
 * "m:ss" (or "h:mm:ss"). Pure, for tests.
 */
void round_ui_format_time(uint32_t secs, char *out, size_t len);

/**
 * Widest a line may be at vertical position @p y (top) with height @p h so
 * it stays inside the circle, minus a margin. Pure, for tests.
 */
int32_t round_ui_chord_width(int32_t y, int32_t h);
