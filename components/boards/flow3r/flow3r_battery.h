// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * Battery charge from the cell voltage, along the discharge curve the flow3r
 * firmware measured for the badge's 2 Ah battery (st3m/power.py, Joulescope
 * at 650 mW and 26 °C), thinned out and interpolated linearly.
 *
 * @param volts  cell voltage (twice the voltage on BAT_SENSE)
 * @return 0..100
 */
int flow3r_battery_percent(float volts);
