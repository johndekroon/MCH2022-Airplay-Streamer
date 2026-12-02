// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The badge's equaliser modes, as chains for the software EQ (audio_eq,
 * the same 15 sections per channel the /bq page edits):
 *  - Simple: bass shelf, mid peak, treble shelf;
 *  - Advanced: a 15-band graphic EQ on the ISO 2/3-octave centres;
 *  - Pro: the sections themselves.
 * Pure: no ESP-IDF, so tests/mch2022_ui builds it on the host.
 */
#pragma once

#include "tas58xx_biquad.h"

#include <stdint.h>

#define EQ_SLOTS          TAS58XX_BQ_SLOTS
#define EQ_SIMPLE_BANDS   3
#define EQ_ADVANCED_BANDS 15
#define EQ_GAIN_MAX_DB    12.0f
#define EQ_CURVE_POINTS   145 ///< 20 Hz .. 20 kHz, every 2 px over 288
#define EQ_RATE_HZ        44100.0

typedef enum {
  EQ_MODE_SIMPLE,
  EQ_MODE_ADVANCED,
  EQ_MODE_PRO,
} eq_mode_t;

extern const float eq_advanced_hz[EQ_ADVANCED_BANDS];
extern const char *const eq_simple_names[EQ_SIMPLE_BANDS];

/** The chain for Simple's bass, mid and treble gains (dB). */
void eq_build_simple(const float db[EQ_SIMPLE_BANDS],
                     tas58xx_bq_t chain[EQ_SLOTS]);

/** The chain for Advanced's 15 band gains (dB). */
void eq_build_advanced(const float db[EQ_ADVANCED_BANDS],
                       tas58xx_bq_t chain[EQ_SLOTS]);

/** The frequency of curve point @p i (0 .. EQ_CURVE_POINTS - 1). */
float eq_curve_hz(int i);

/**
 * The magnitude of @p count sections in dB at each curve point, in units of
 * half a dB, clamped to int8.
 */
void eq_response(const tas58xx_bq_t *sections, int count,
                 int8_t out[EQ_CURVE_POINTS]);

/** "80 Hz", "2.5 kHz". */
void eq_format_hz(char *buf, int len, float hz);
