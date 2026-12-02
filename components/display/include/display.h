// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sdkconfig.h"

#include <stdbool.h>

/**
 * OLED display module - Shows track metadata, playback position &
 * progress bar. Registers as an RTSP event observer to receive metadata
 * updates automatically.
 *
 * When CONFIG_DISPLAY_ENABLED is not set, display_init() is an inline no-op
 * and no display code is compiled or linked.
 */

/**
 * Things a board tells the display about that it cannot see for itself.
 * A driver ignores the hints it has no use for.
 */
typedef enum {
  DISPLAY_HINT_INFO_TOGGLE,      ///< show/hide the information page
  DISPLAY_HINT_SCREEN_TOGGLE,    ///< switch the screen off/on
  DISPLAY_HINT_SKIP_UNAVAILABLE, ///< a skip the sender cannot act on
  DISPLAY_HINT_OUTPUT_CHANGED,   ///< speaker/headphones switched
  DISPLAY_HINT_ACTIVITY,         ///< a button was used
} display_hint_t;

/** The buttons a board offers a display that has menus of its own. */
typedef enum {
  DISPLAY_IN_UP,
  DISPLAY_IN_DOWN,
  DISPLAY_IN_LEFT,
  DISPLAY_IN_RIGHT,
  DISPLAY_IN_A,      ///< open, choose
  DISPLAY_IN_B,      ///< back
  DISPLAY_IN_MENU,   ///< open or close the menu
  DISPLAY_IN_SELECT, ///< a second function, e.g. About
  DISPLAY_IN_START,  ///< e.g. save
} display_input_t;

#ifdef CONFIG_DISPLAY_ENABLED

/**
 * Initialize the OLED display and register for RTSP events.
 *
 * @param bus  Pre-initialised bus handle to share with the board:
 *             - I2C mode: pass an i2c_master_bus_handle_t
 *             - SPI mode: pass (void*)(intptr_t)spi_host_device_t
 *             Pass NULL to let the display component initialise its own bus
 *             (uses the GPIO pins from Kconfig).
 */
void display_init(void *bus);

/**
 * Pass a hint to the display. Safe from any task; a no-op for drivers that
 * do not use hints.
 */
void display_hint(display_hint_t hint);

/**
 * Offer a button press to the display. True if it took it (a menu is open,
 * or the press opened one), and the board then does nothing else with it.
 * False for drivers without menus. @p repeat is 0 for a press and n for the
 * nth repeat of a held button, so a slider can speed up.
 */
bool display_input(display_input_t in, int repeat);

#else

static inline void display_init(void *bus) {
  (void)bus;
}

static inline void display_hint(display_hint_t hint) {
  (void)hint;
}

static inline bool display_input(display_input_t in, int repeat) {
  (void)in;
  (void)repeat;
  return false;
}

#endif
