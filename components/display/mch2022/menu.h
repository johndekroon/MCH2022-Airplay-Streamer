// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The MCH2022 badge's settings menu: which page is open, where the cursor
 * is, what the buttons do there. Pure logic: the settings it reads and
 * changes come through a menu_env_t, so tests/mch2022_ui walks it on the
 * host. menu_view() lays the current page out for ui.c to draw.
 *
 * Menu opens Settings; the joystick moves (up/down) and adjusts
 * (left/right), A opens or chooses, B goes back a level, Menu closes,
 * Select opens About. On the keyboard A types, B deletes, Select is shift
 * and Start saves. In the equaliser Select steps Off, Basic, Advanced, Pro.
 */
#pragma once

#include "eq.h"
#include "ui.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
  MENU_IN_UP,
  MENU_IN_DOWN,
  MENU_IN_LEFT,
  MENU_IN_RIGHT,
  MENU_IN_A,
  MENU_IN_B,
  MENU_IN_MENU,
  MENU_IN_SELECT,
  MENU_IN_START,
} menu_input_t;

/** A paired Bluetooth source, for the Bluetooth page. */
typedef struct {
  uint8_t addr[6];
  char name[32];
  bool connecting;
  bool connected;
} menu_bt_device_t;

#define MENU_BT_DEVICES 8 ///< most paired devices listed

/** What the menu reads and changes, provided by the firmware (or a test). */
typedef struct {
  int (*get_channel)(void); ///< 0 stereo, 1 left, 2 right, 3 mono
  void (*set_channel)(int mode);
  int (*get_brightness)(void); ///< percent
  void (*set_brightness)(int percent);
  int (*get_blank_s)(void); ///< screen off after, seconds; 0 never
  void (*set_blank_s)(int seconds);
  void (*get_name)(char *buf, size_t len);
  void (*set_name)(const char *name);
  bool (*get_airplay_v1)(void);
  void (*set_airplay_v1)(bool v1);
  bool (*bt_enabled)(void); ///< NULL: no Bluetooth in this build
  void (*set_bt_enabled)(bool on);
  /** The Bluetooth page, with bt_enabled: visibility for pairing, whether
   *  the stack is up (it is suspended while AirPlay plays), and the paired
   *  devices to disconnect or forget. */
  bool (*bt_visible)(void);
  void (*set_bt_visible)(bool on);
  bool (*bt_ready)(void);
  int (*bt_devices)(menu_bt_device_t *out, int max);
  void (*bt_disconnect)(void);
  void (*bt_forget)(const uint8_t addr[6]);
  bool (*wifi_enabled)(void);
  void (*set_wifi_enabled)(bool on);
  /** Sendspin (NULL: not in this build): the setting, which applies on a
   *  restart, and the PIN and server state for its page. */
  bool (*sendspin_enabled)(void);
  void (*set_sendspin_enabled)(bool on);
  void (*sendspin_info)(char *pin, size_t pin_len, char *server,
                        size_t server_len);
  /** How many servers it is paired with, and whether one is connected; -1
   *  while it does not run this start (off, or switched on but not yet
   *  restarted), when neither action below can work. */
  int (*sendspin_paired)(bool *connected);
  void (*sendspin_forget)(void); ///< forget every paired server
  /** A new identity, so servers see a speaker they have never paired with;
   *  servers find it under that identity after a restart. */
  void (*sendspin_new_identity)(void);
  bool (*restart_pending)(void); ///< a change waits for a restart
  void (*restart)(void);
  /** About: up to UI_MENU_ROWS label/value pairs. */
  int (*about)(ui_row_t *rows, int max);
  // Equaliser (eq.h); the firmware turns these into audio_eq chains.
  int (*eq_mode)(void); ///< eq_mode_t
  void (*eq_set_mode)(int mode);
  float (*eq_gain)(int mode, int band); ///< Basic and Advanced, dB
  void (*eq_set_gain)(int mode, int band, float db);
  int (*eq_channel)(void); ///< Pro: 0 both, 1 left, 2 right
  void (*eq_set_channel)(int channel);
  void (*eq_section)(int slot, bq_t *out); ///< Pro, that channel's
  void (*eq_set_section)(int slot, const bq_t *bq);
  void (*eq_save)(void); ///< persist; called on leaving the equaliser
} menu_env_t;

typedef enum {
  MENU_ROOT,
  MENU_AUDIO,
  MENU_OUTPUT,
  MENU_DISPLAY,
  MENU_STREAMING,
  MENU_AIRPLAY,
  MENU_SENDSPIN,
  MENU_SS_FORGET,   ///< forget the paired servers? A forgets, B cancels
  MENU_SS_IDENTITY, ///< a new identity? A makes one, B cancels
  MENU_BLUETOOTH,
  MENU_BT_DEVICE,
  MENU_BT_FORGET,
  MENU_NAME,
  MENU_ABOUT,
  MENU_EQ_OFF,
  MENU_EQ_BASIC,
  MENU_EQ_ADVANCED,
  MENU_EQ_PRO,
  MENU_EQ_FILTER,
} menu_page_t;

typedef struct {
  bool open;
  menu_page_t page;
  int cursor;
  // Keyboard
  char text[65];
  int kb_row, kb_col;
  bool kb_shift, kb_digits;
  // Equaliser
  int eq_slot;    ///< the filter the editor shows
  int list_first; ///< Pro: the first filter row in view; Bluetooth: device
  // Bluetooth: the device its page and the forget question are about
  uint8_t bt_addr[6];
  char bt_name[32];
  int8_t curve[EQ_CURVE_POINTS]; ///< response for the page, updated on edits
} menu_t;

void menu_init(menu_t *m);

/** Close the menu (persisting what needs it), e.g. when left alone. */
void menu_close(menu_t *m, const menu_env_t *env);

/**
 * Feed a button. Returns whether the menu took it (always while open; only
 * MENU while closed, which opens it). @p repeat is 0 for a press and n for
 * the nth repeat of a held one: a press moves a value by its smallest step,
 * holding on moves it faster and faster.
 */
bool menu_input(menu_t *m, menu_input_t in, int repeat, const menu_env_t *env);

/** Lay out the open page for ui_draw(). */
void menu_view(const menu_t *m, const menu_env_t *env, ui_menu_t *v);
