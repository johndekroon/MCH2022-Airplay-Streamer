// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The MCH2022 badge's 320x240 screens in the badge's colours (purple,
 * yellow, Saira Condensed), drawn with gfx.c into an RGB565 frame. Pure
 * drawing, no ESP-IDF: tests/mch2022_ui renders every screen on the host.
 * display_ili9341.c collects the state and sends the frame.
 */
#pragma once

#include "gfx.h"

#include <stdbool.h>
#include <stdint.h>

#define UI_W        320
#define UI_H        240
#define UI_TEXT_MAX 64  // as METADATA_STRING_MAX
#define UI_COVER    120 ///< cover art is UI_COVER x UI_COVER RGB565

typedef enum {
  UI_SETUP,      ///< no network configured: set one in the launcher
  UI_CONNECTING, ///< trying the configured network
  UI_READY,      ///< connected, nothing playing
  UI_PAIRING,    ///< a phone waits for the user to confirm pairing
  UI_PLAYING,    ///< a source is connected
  UI_MENU,       ///< the settings menu (ui_state_t.menu)
} ui_mode_t;

// ---------------------------------------------------------------------------
// The menu as menu.c lays it out for drawing: what each row says, which one
// the cursor is on. Values, not pointers, so ui_damage() can compare them.
// ---------------------------------------------------------------------------

#define UI_MENU_ROWS  7
#define UI_MENU_HINTS 4

typedef enum {
  UI_ROW_LINK,   ///< opens a page: label, value, chevron
  UI_ROW_ADJUST, ///< left/right change the value: ◂ value ▸ when selected
  UI_ROW_TOGGLE, ///< A changes the value (On/Off)
  UI_ROW_RADIO,  ///< one of a choice: a ring, filled when chosen
  UI_ROW_INFO,   ///< About: a dim label and a white value, not selectable
} ui_row_kind_t;

typedef struct {
  char label[28];
  char value[48];
  uint8_t kind;   ///< ui_row_kind_t
  bool checked;   ///< UI_ROW_RADIO: the current choice
  bool dimmed;    ///< shown but unavailable
  uint8_t number; ///< shown in front of the label (EQ Pro), 0 for none
} ui_row_t;

typedef enum {
  UI_PAGE_LIST,        ///< rows of settings
  UI_PAGE_INFO,        ///< About
  UI_PAGE_KEYBOARD,    ///< the speaker name
  UI_PAGE_EQ_OFF,      ///< a flat curve, kb_text over the note
  UI_PAGE_EQ_BASIC,    ///< bass, mid, treble sliders and "Reset to flat"
  UI_PAGE_EQ_ADVANCED, ///< 15 vertical bands
  UI_PAGE_EQ_PRO,      ///< response curve, channel, the filter list
  UI_PAGE_EQ_FILTER,   ///< one filter's curve and settings
  UI_PAGE_SENDSPIN,    ///< on/off, PIN (kb_text), server (kb_label), actions
  UI_PAGE_BLUETOOTH,   ///< on/off, visible, then "PAIRED DEVICES" (rows 2-)
  UI_PAGE_BT_DEVICE,   ///< name (kb_text), state (kb_label), two actions
  UI_PAGE_CONFIRM,     ///< the question (kb_text), what it means (note), A
                       ///< does it (kb_label names it), B cancels
} ui_page_kind_t;

#define UI_EQ_BANDS 15
#define UI_CURVE    145 ///< response points, every 2 px over 288

typedef struct {
  uint8_t kind;   ///< ui_page_kind_t
  char title[40]; ///< status bar, e.g. "SETTINGS › AUDIO"
  ui_row_t rows[UI_MENU_ROWS];
  uint8_t row_count;
  int8_t cursor;                 ///< selected row, -1 for none
  char note[72];                 ///< a dim line under the rows
  char hints[UI_MENU_HINTS][20]; ///< bottom line, e.g. "A · OPEN"
  // Keyboard
  char kb_label[24]; ///< over the text, e.g. "SPEAKER NAME"
  char kb_text[65];
  uint8_t kb_row, kb_col; ///< selected key: rows 0-2 letters, 3 the keys
  bool kb_shift, kb_digits;
  // EQ
  uint8_t eq_bands;               ///< sliders shown: 3 or 15
  int8_t eq_half_db[UI_EQ_BANDS]; ///< their gains in half dB
  char eq_head[2][16];            ///< Advanced: the band's frequency and gain
  bool has_curve;
  int8_t curve[UI_CURVE]; ///< response in half dB
  uint8_t list_first;     ///< Pro: the first filter row shown
} ui_menu_t;

typedef struct {
  ui_mode_t mode;
  // Status bar
  bool wifi;      ///< connected over Wi-Fi
  int wifi_bars;  ///< its signal, 1 to 3 (ui_wifi_bars())
  bool bluetooth; ///< the firmware takes Bluetooth audio
  bool has_battery;
  int battery_percent;
  bool charging;
  // Network
  char device_name[65];
  char ssid[33]; ///< the configured network
  char ip[16];
  bool ethernet;
  bool wifi_off; ///< switched off in the menu: Bluetooth only
  // Pairing
  uint32_t pair_number;
  // Now playing
  const char *source; ///< "AirPlay", "Bluetooth", ...
  bool paused;
  char title[UI_TEXT_MAX];
  char artist[UI_TEXT_MAX];
  char album[UI_TEXT_MAX];
  uint32_t duration_s; ///< 0: unknown, no progress bar
  uint32_t position_s;
  const uint16_t *cover; ///< UI_COVER x UI_COVER RGB565, or NULL
  uint32_t cover_id;     ///< changes with the picture, for ui_damage()
  // Overlays over the bottom 64 rows, at most one at a time
  bool show_volume; ///< the volume changed a moment ago
  int volume_percent;
  bool muted;
  const char *toast; ///< a short message, over the volume
  // Animation
  uint32_t tick; ///< frames since start, for the connecting bar
  // Settings, when mode is UI_MENU
  ui_menu_t menu;
} ui_state_t;

/** Draw the screen for @p st into @p g (UI_W x UI_H), within its clip. */
void ui_draw(gfx_t *g, const ui_state_t *st);

/**
 * The Wi-Fi icon's bars, 1 to 3, for a signal of @p rssi dBm. @p bars is
 * what the icon shows now (0 at first): it only changes once the signal is
 * clearly past an edge, so one that hovers there does not flicker.
 */
int ui_wifi_bars(int rssi, int bars);

/**
 * The rows [y0, y1) that differ between the screens for @p before and
 * @p now: a few rows for what ticks on its own (play position, connecting
 * bar, status icons, volume), else the whole screen. False if nothing
 * changed. Both structs must have been zeroed before they were filled.
 */
bool ui_damage(const ui_state_t *before, const ui_state_t *now, int *y0,
               int *y1);

/** The fonts, set once before drawing (embedded on the badge, read from
 *  files by the host test). Order as ui_font_t. */
typedef enum {
  UI_R13,
  UI_R15,
  UI_R16,
  UI_R18,
  UI_R20,
  UI_R22,
  UI_R24,
  UI_R26,
  UI_R28,
  UI_R30,
  UI_R38,
  UI_S10,
  UI_S11,
  UI_S12,
  UI_S13,
  UI_M12,
  UI_L58,
  UI_FONT_COUNT,
} ui_font_t;

/** The keyboard's character at a letter row (0-2) and column (0-9). */
char ui_keyboard_char(const ui_menu_t *m, int row, int col);
/** The bottom-row key (0-4) under a letter column, and back. */
int ui_keyboard_bottom_col(int col_in_row);
int ui_keyboard_row_col(int bottom);

extern const char *const ui_font_names[UI_FONT_COUNT]; ///< "r13", ...
void ui_set_font(ui_font_t font, gfx_font_t *blob);
