// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * Biquad filter models for the software EQ.
 *
 * The coefficient formulas are those used by TI PurePath Console 3, so a
 * filter dialled in here matches what PPC3 would have computed for the same
 * settings. Designs are evaluated at runtime against the live I2S sample
 * rate rather than baked at one rate.
 */

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

/** Biquad slots in each channel's EQ chain. */
#define BQ_SLOTS 15

/** Filter shapes, mirroring the PurePath Console 3 filter list. */
typedef enum {
  BQ_BYPASS = 0,   /**< all-pass: unity, the slot does nothing */
  BQ_PEAKING_Q,    /**< "Equalizer (Q Factor)" */
  BQ_PEAKING_BW,   /**< "Equalizer (Bandwidth)", bandwidth in Hz */
  BQ_BASS_SHELF,   /**< "Bass Shelf" */
  BQ_TREBLE_SHELF, /**< "Treble Shelf" */
  BQ_LOWPASS,      /**< "Low Pass-*", alignment in .sub */
  BQ_HIGHPASS,     /**< "High Pass-*", alignment in .sub */
  BQ_BANDPASS,     /**< "Band Pass", bandwidth in Hz */
  BQ_NOTCH,        /**< "Notch", bandwidth in Hz */
  BQ_PHASE_SHIFT,  /**< "Phase Shift", bandwidth in Hz */
  BQ_CUSTOM,       /**< raw coefficients in .coeff */
  BQ_TYPE_COUNT,
} bq_type_t;

/** Alignment of a low- or high-pass section. */
typedef enum {
  BQ_SUB_BUTTERWORTH_1 = 0, /**< 1st order, -6 dB/oct */
  BQ_SUB_BUTTERWORTH_2,     /**< Q = 1/sqrt(2) */
  BQ_SUB_BESSEL_2,          /**< Q = 1/sqrt(3) */
  BQ_SUB_LINKWITZ_RILEY_2,  /**< Q = 0.5, -6 dB at the corner */
  BQ_SUB_VARIABLE_Q_2,      /**< Q taken from the .q field */
  BQ_SUB_CHEBYSHEV_2,       /**< ripple taken from .ripple_db */
  BQ_SUB_COUNT,
} bq_sub_t;

/** One configurable biquad section. */
typedef struct {
  uint8_t type;       /**< bq_type_t */
  uint8_t sub;        /**< bq_sub_t, low/high pass only */
  uint8_t invert;     /**< flip polarity: negates the numerator */
  uint8_t reserved;   /**< keeps the struct 4-byte aligned on flash */
  float freq_hz;      /**< corner or centre frequency */
  float q;            /**< Q, where the shape uses one */
  float bandwidth_hz; /**< bandwidth, where the shape uses one */
  float gain_db;      /**< boost or cut, where the shape uses one */
  float ripple_db;    /**< Chebyshev passband ripple */
  float coeff[5];     /**< {b0, b1, b2, -a1, -a2} for CUSTOM */
} bq_t;

/** Limits accepted by bq_design(). */
#define BQ_GAIN_MIN_DB   (-20.0f)
#define BQ_GAIN_MAX_DB   (20.0f)
#define BQ_Q_MIN         (0.1f)
#define BQ_Q_MAX         (20.0f)
#define BQ_RIPPLE_MIN_DB (0.1f)
#define BQ_RIPPLE_MAX_DB (3.0f)

/** A slot that passes audio through untouched. */
void bq_init_bypass(bq_t *bq);

/**
 * Compute the five coefficients for @p bq at @p sample_rate_hz.
 *
 * @p out receives {b0, b1, b2, -a1, -a2}: the denominator terms are already
 * negated, as PPC3 emits them.
 * Out-of-range settings are clamped rather than rejected, so the result is
 * always a stable filter.
 */
void bq_design(const bq_t *bq, double sample_rate_hz, double out[5]);

/** True when @p bq is structurally valid; @p why is optional. */
bool bq_validate(const bq_t *bq, const char **why);
