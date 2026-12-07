// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The badge's equaliser modes, as chains for the software EQ (audio_eq,
 * 15 sections per channel). One plays at a time:
 *  - Off: flat, the audio as it is;
 *  - Basic: bass shelf, mid peak, treble shelf;
 *  - Advanced: a 15-band graphic EQ on the ISO 2/3-octave centres;
 *  - Pro: the sections themselves.
 * Pure: no ESP-IDF, so tests/mch2022_ui builds it on the host.
 */
#pragma once

#include "biquad.h"

#include <stdint.h>

#define EQ_SLOTS          BQ_SLOTS
#define EQ_BASIC_BANDS    3
#define EQ_ADVANCED_BANDS 15
#define EQ_GAIN_MAX_DB    12.0f
#define EQ_CURVE_POINTS   145 ///< 20 Hz .. 20 kHz, every 2 px over 288
#define EQ_RATE_HZ        44100.0

// The values are what NVS holds, so a new mode goes at the end.
typedef enum {
  EQ_MODE_BASIC,
  EQ_MODE_ADVANCED,
  EQ_MODE_PRO,
  EQ_MODE_OFF,
  EQ_MODE_COUNT,
} eq_mode_t;

/** The mode after @p mode, as Select steps: Off, Basic, Advanced, Pro. */
int eq_mode_next(int mode);

/** "Off", "Basic", "Advanced", "Pro". */
const char *eq_mode_name(int mode);

extern const float eq_advanced_hz[EQ_ADVANCED_BANDS];
extern const char *const eq_basic_names[EQ_BASIC_BANDS];

/** The chain for Basic's bass, mid and treble gains (dB). */
void eq_build_basic(const float db[EQ_BASIC_BANDS], bq_t chain[EQ_SLOTS]);

/** The chain for Advanced's 15 band gains (dB). */
void eq_build_advanced(const float db[EQ_ADVANCED_BANDS], bq_t chain[EQ_SLOTS]);

/** The frequency of curve point @p i (0 .. EQ_CURVE_POINTS - 1). */
float eq_curve_hz(int i);

/**
 * The magnitude of @p count sections in dB at each curve point, in units of
 * half a dB, clamped to int8.
 */
void eq_response(const bq_t *sections, int count, int8_t out[EQ_CURVE_POINTS]);

/** "80 Hz", "2.5 kHz". */
void eq_format_hz(char *buf, int len, float hz);
