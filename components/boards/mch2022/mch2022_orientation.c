// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mch2022_orientation.h"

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
