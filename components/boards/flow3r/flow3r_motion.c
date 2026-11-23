// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_motion.h"

#include <string.h>

// The average follows the samples by 1/8 per sample: about 0.4 s at the
// 20 Hz the board reads at.
#define MEAN_SHIFT 3

void flow3r_motion_init(flow3r_motion_t *m) {
  memset(m, 0, sizeof(*m));
}

bool flow3r_motion_update(flow3r_motion_t *m, const int16_t mg[3],
                          uint32_t dt_ms) {
  if (!m->primed) {
    for (int i = 0; i < 3; i++) {
      m->mean[i] = mg[i] * FLOW3R_MOTION_MEAN_SCALE;
    }
    m->primed = true;
    return false;
  }
  int32_t dev = 0;
  for (int i = 0; i < 3; i++) {
    int32_t scaled = mg[i] * FLOW3R_MOTION_MEAN_SCALE;
    int32_t d = scaled - m->mean[i];
    m->mean[i] += d / (1 << MEAN_SHIFT);
    if (d < 0) {
      d = -d;
    }
    if (d > dev) {
      dev = d;
    }
  }
  dev /= FLOW3R_MOTION_MEAN_SCALE;

  if (dev >= FLOW3R_MOTION_PICKUP_MG) {
    bool picked_up = m->still_ms >= FLOW3R_MOTION_STILL_MS;
    m->still_ms = 0;
    return picked_up;
  }
  if (dev <= FLOW3R_MOTION_STILL_MG) {
    if (m->still_ms < FLOW3R_MOTION_STILL_MS) {
      m->still_ms += dt_ms;
    }
  } else {
    // Neither still nor a pickup: a nudge restarts the wait.
    m->still_ms = 0;
  }
  return false;
}
