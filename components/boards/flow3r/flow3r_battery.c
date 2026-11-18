// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_battery.h"

#include <stddef.h>

typedef struct {
  float volts;
  int percent;
} curve_point_t;

// Highest voltage first. The cell is flat between 3.5 and 3.7 V, so most of
// the points sit there.
static const curve_point_t s_curve[] = {
    {4.120f, 100}, {4.061f, 95}, {4.001f, 90}, {3.945f, 85}, {3.890f, 80},
    {3.837f, 75},  {3.788f, 70}, {3.750f, 65}, {3.706f, 60}, {3.666f, 55},
    {3.633f, 50},  {3.605f, 45}, {3.588f, 40}, {3.569f, 35}, {3.552f, 30},
    {3.533f, 25},  {3.510f, 20}, {3.472f, 15}, {3.426f, 10}, {3.365f, 5},
    {3.324f, 3},   {3.223f, 1},  {2.958f, 0},
};

int flow3r_battery_percent(float volts) {
  const size_t n = sizeof(s_curve) / sizeof(s_curve[0]);
  if (volts >= s_curve[0].volts) {
    return 100;
  }
  for (size_t i = 1; i < n; i++) {
    if (volts >= s_curve[i].volts) {
      const curve_point_t *hi = &s_curve[i - 1];
      const curve_point_t *lo = &s_curve[i];
      float frac = (volts - lo->volts) / (hi->volts - lo->volts);
      return lo->percent +
             (int)(frac * (float)(hi->percent - lo->percent) + 0.5f);
    }
  }
  return 0;
}
