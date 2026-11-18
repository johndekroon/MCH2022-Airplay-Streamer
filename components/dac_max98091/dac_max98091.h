// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "dac.h"

#include <stdbool.h>
#include <stdint.h>

/**
 * Maxim MAX98091 codec (flow3r badge).
 *
 * The codec runs as an I2S slave on the left-justified format and holds a
 * fixed analog gain per output; AirPlay's volume is applied in software, so
 * the volume hook only mutes. The speakers and the headphone jack are
 * exclusive: plugging headphones in mutes the speakers and drops the
 * speaker EQ, as the flow3r firmware does.
 */

extern const dac_ops_t dac_max98091_ops;

typedef enum {
  MAX98091_OUTPUT_SPEAKER = 0,
  MAX98091_OUTPUT_HEADPHONES,
} max98091_output_t;

/**
 * Read the jack sense lines and switch outputs when a plug has been seen in
 * the same state on two reads in a row. Call it periodically (every 100-250
 * ms) from a task, never an ISR.
 *
 * @return true if the active output changed on this call
 */
bool dac_max98091_poll_jack(void);

/**
 * The output audio currently goes to.
 */
max98091_output_t dac_max98091_get_output(void);

/**
 * Hardware gain step for a target level, rounded as the flow3r firmware
 * rounds it: the quietest step at or above @p db, clamped to the table.
 *
 * @return the register value (without the mute bit); @p actual_db receives
 *         the step's gain when not NULL
 */
uint8_t max98091_speaker_step(float db, float *actual_db);
uint8_t max98091_headphone_step(float db, float *actual_db);

/**
 * Encode one EQ coefficient the way the codec takes it: two's complement
 * Q4.20, most significant byte first.
 */
void max98091_eq_coefficient(float value, uint8_t out[3]);
