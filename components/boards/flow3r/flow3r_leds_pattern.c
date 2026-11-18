// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The volume gauge's shape, apart from the LED driver so the host tests can
// check it.

#include "flow3r_leds.h"

void flow3r_leds_level_pattern(int percent, uint8_t out[FLOW3R_LEDS_COUNT]) {
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  // Both sides fill up from the bottom LED (20) to the top one (0): 21
  // positions from bottom to top. A non-zero level always lights the bottom
  // LED; the edge of the level is drawn at partial brightness so small steps
  // are visible.
  const int half = FLOW3R_LEDS_COUNT / 2;
  int fill_x10 = percent * (half + 1) * 10 / 100; // tenths of an LED
  for (int i = 0; i < FLOW3R_LEDS_COUNT; i++) {
    int from_bottom = i <= half ? half - i : i - half; // 0..20
    int lit_x10 = fill_x10 - from_bottom * 10;
    if (percent == 0) {
      out[i] = 0;
    } else if (from_bottom == 0 || lit_x10 >= 10) {
      out[i] = 255;
    } else if (lit_x10 > 0) {
      out[i] = (uint8_t)(lit_x10 * 255 / 10);
    } else {
      out[i] = 0;
    }
  }
}
