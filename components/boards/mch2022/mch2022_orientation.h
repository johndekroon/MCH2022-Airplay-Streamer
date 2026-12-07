// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * Which way up the badge is held, from the accelerometer: upright or upside
 * down, nothing in between. The input is the acceleration along the screen's
 * up direction in the BNO055's unit, 0.01 m/s^2: about +981 held upright,
 * -981 upside down, near 0 flat on a table or on its side, which keep the
 * last answer. A turn has to last a few readings, so a shake does not flip
 * the screen. The same readings tell when the badge is moved, which wakes
 * the screen. Pure logic, host-tested in tests/mch2022_buttons.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

// About half of gravity: turned more than 120 degrees from the other way up.
#define MCH2022_ORIENTATION_THRESHOLD 500
// Readings in a row that agree on the turn.
#define MCH2022_ORIENTATION_READINGS 2

typedef struct {
  bool upside_down;
  uint8_t against; // readings in a row for the other way up
} mch2022_orientation_t;

/** Start from a first reading: upside down only if it clearly is. */
void mch2022_orientation_init(mch2022_orientation_t *o, int up);

/** Take a reading. Returns true when the badge has turned over. */
bool mch2022_orientation_update(mch2022_orientation_t *o, int up);

// How far the acceleration has to move from where it rested to count as the
// badge being moved: the sum over the three axes, in 0.01 m/s^2. About a
// tenth of a turn picked up from a table, well above the sensor's noise.
#define MCH2022_MOTION_THRESHOLD 150

typedef struct {
  int rest[3]; // the reading the badge last lay still at
} mch2022_motion_t;

/** Start from a first reading, X, Y and Z. */
void mch2022_motion_init(mch2022_motion_t *m, const int acc[3]);

/**
 * Take a reading. Returns true when it has moved away from where the badge
 * rested, which becomes the new rest. A slow turn adds up until it counts.
 */
bool mch2022_motion_update(mch2022_motion_t *m, const int acc[3]);
