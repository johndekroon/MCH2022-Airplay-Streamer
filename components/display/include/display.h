// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>

/**
 * The badge's screen: now playing, cover art and the settings menu. It
 * follows the playback events by itself.
 */

/** Things the board tells the display about that it cannot see for itself. */
typedef enum {
  DISPLAY_HINT_SKIP_UNAVAILABLE, ///< a skip the sender cannot act on
  DISPLAY_HINT_ACTIVITY,         ///< a button was used, or the badge moved
} display_hint_t;

/** The badge's buttons, as the menus see them. */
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

/**
 * Initialize the display and register for playback events.
 *
 * @param bus  The board's SPI host, as (void*)(intptr_t)spi_host_device_t:
 *             the LCD shares it with the FPGA.
 */
void display_init(void *bus);

/** Pass a hint to the display. Safe from any task. */
void display_hint(display_hint_t hint);

/**
 * Offer a button press to the display. True if it took it (a menu is open,
 * or the press opened one), and the board then does nothing else with it.
 * @p repeat is 0 for a press and n for the nth repeat of a held button, so a
 * slider can speed up.
 */
bool display_input(display_input_t in, int repeat);
