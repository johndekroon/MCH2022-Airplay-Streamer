// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mch2022_orientation.h"

#include <stdlib.h>
#include <string.h>

void mch2022_orientation_init(mch2022_orientation_t *o, int up) {
  o->upside_down = up < -MCH2022_ORIENTATION_THRESHOLD;
  o->against = 0;
}

bool mch2022_orientation_update(mch2022_orientation_t *o, int up) {
  const bool turned = o->upside_down ? up > MCH2022_ORIENTATION_THRESHOLD
                                     : up < -MCH2022_ORIENTATION_THRESHOLD;
  if (!turned) {
    o->against = 0;
    return false;
  }
  if (++o->against < MCH2022_ORIENTATION_READINGS) {
    return false;
  }
  o->upside_down = !o->upside_down;
  o->against = 0;
  return true;
}

void mch2022_motion_init(mch2022_motion_t *m, const int acc[3]) {
  memcpy(m->rest, acc, sizeof(m->rest));
}

bool mch2022_motion_update(mch2022_motion_t *m, const int acc[3]) {
  int moved = 0;
  for (int i = 0; i < 3; i++) {
    moved += abs(acc[i] - m->rest[i]);
  }
  if (moved <= MCH2022_MOTION_THRESHOLD) {
    return false;
  }
  memcpy(m->rest, acc, sizeof(m->rest));
  return true;
}
