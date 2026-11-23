// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Tells "picked up" from the accelerometer: the badge lay still for a while
 * and then moved. Each sample is compared with a slowly following average,
 * so gravity (whichever way the badge lies) cancels out and both a jolt and
 * a turn show as a difference. A badge that is worn never lies still long
 * enough, so walking around with it does not keep waking the screen.
 */
typedef struct {
  int32_t mean[3]; ///< mg, scaled by FLOW3R_MOTION_MEAN_SCALE
  uint32_t still_ms;
  bool primed;
} flow3r_motion_t;

#define FLOW3R_MOTION_MEAN_SCALE 16

/// A sample this close to the average (mg on any axis) counts as still.
#define FLOW3R_MOTION_STILL_MG 40
/// How long the badge must lie still before a movement counts as a pickup.
#define FLOW3R_MOTION_STILL_MS 3000
/// A movement: this far from the average on any axis.
#define FLOW3R_MOTION_PICKUP_MG 120

void flow3r_motion_init(flow3r_motion_t *m);

/**
 * Feed one sample.
 *
 * @param mg     acceleration in mg on x, y, z
 * @param dt_ms  time since the previous sample
 * @return true once per pickup
 */
bool flow3r_motion_update(flow3r_motion_t *m, const int16_t mg[3],
                          uint32_t dt_ms);
