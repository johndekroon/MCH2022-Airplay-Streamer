// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * The flow3r's ring of 40 LEDs.
 *
 * The ring stays dark, except for a short volume gauge after the volume or
 * mute changes from a button: the ring fills from the bottom up like a glass,
 * then fades out. Indices here are logical: LED 0 sits above the USB port
 * (the top of the badge) and the index runs clockwise.
 *
 * The ring has its own supply switch (LED_POWER_EN). It is only switched on
 * while the gauge shows: forty idle WS2812s draw some 30-40 mA, a good part
 * of what the badge needs for AirPlay over Wi-Fi.
 */

#include <stdbool.h>
#include <stdint.h>

#define FLOW3R_LEDS_COUNT 40

/**
 * Which LEDs a gauge at @p percent lights: out[i] is the brightness of LED i,
 * 0..255. Pure, for host tests.
 */
void flow3r_leds_level_pattern(int percent, uint8_t out[FLOW3R_LEDS_COUNT]);

typedef void (*flow3r_leds_power_fn)(bool on);

/**
 * Set up the LED driver with the ring unpowered, which also clears whatever
 * the previous firmware left showing.
 *
 * @param power  switches the ring's supply; called from the caller of
 *               flow3r_leds_show_volume() and flow3r_leds_tick()
 */
void flow3r_leds_init(flow3r_leds_power_fn power);

/**
 * Show the volume gauge; muted shows a dim red ring instead.
 */
void flow3r_leds_show_volume(int percent, bool muted);

/**
 * Advance the fade. Call every 10-50 ms.
 */
void flow3r_leds_tick(void);
