// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * Software parametric EQ: the MS4344 has no DSP. Backs the /bq page and the
 * badge's Equaliser menu: two channels of BQ_SLOTS sections, designed by
 * biquad.c, plus a level trim and mute per output. Edits apply live; the
 * chains persist on audio_eq_commit(), while trims and mutes persist as soon
 * as they change.
 *
 * Every source that writes to I2S runs through audio_eq_process(), so the
 * tuning applies to AirPlay, Sendspin and Bluetooth audio alike.
 *
 * Edits never restart the filters: sections that stay in the chain keep
 * their state, and level changes glide over a few milliseconds.
 */

#include "esp_err.h"
#include "biquad.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_EQ_CHANNELS    2
#define AUDIO_EQ_SLOTS       BQ_SLOTS
#define AUDIO_EQ_TRIM_MIN_DB (-40.0f)
#define AUDIO_EQ_TRIM_MAX_DB 0.0f

/**
 * Load the committed tuning. Call once settings are up. Boosts
 * play at full level: the output stage applies the volume before it rounds,
 * so a track that clips is cured by turning down.
 */
esp_err_t audio_eq_init(void);

/**
 * Follow a new I2S clock, so the corners stay put across 44.1 and 48 kHz
 * sources. Called by audio_output whenever it retunes, from whichever audio
 * task did so: both of those rates are designed ahead of time, whenever the
 * tuning changes, so switching between them costs only a copy. Any other
 * rate is designed here.
 */
void audio_eq_set_rate(uint32_t sample_rate_hz);
uint32_t audio_eq_get_rate(void);

/**
 * Filter an interleaved stereo buffer in place. Called only from whichever
 * task is currently writing to I2S. With every slot bypassed and the trims
 * at 0 dB the buffer is left untouched.
 */
void audio_eq_process(int16_t *buf, size_t frames);

/**
 * The same filtering, handed over before rounding, which is how the output
 * stage takes it: @p in is filtered into @p out on the int16 scale (32768.0
 * is full scale), neither rounded nor clipped, so the volume applied
 * afterwards loses nothing and decides what clips. Returns false, with
 * @p out untouched, wherever audio_eq_process() would leave its buffer as it
 * was: @p in is then the output as it stands.
 */
bool audio_eq_process_float(const int16_t *in, float *out, size_t frames);

/**
 * Start the next audio from rest. A source that stops mid-stream leaves its
 * filter tails in the sections, and the next source to write would play
 * them. Safe from any task: the writer clears its state before its next
 * block.
 */
void audio_eq_reset(void);

bool audio_eq_get_chain(int ch, bq_t out[AUDIO_EQ_SLOTS]);
/** Rejects the whole chain if any section is invalid or unstable. */
esp_err_t audio_eq_set_chain(int ch, const bq_t in[AUDIO_EQ_SLOTS]);

/** Ganged: the left chain drives both outputs. */
void audio_eq_set_ganged(bool ganged);
bool audio_eq_get_ganged(void);

/** Input routing applied ahead of the filters. */
typedef enum {
  AUDIO_EQ_MIX_STEREO = 0, /**< L to A, R to B */
  AUDIO_EQ_MIX_MONO,       /**< (L+R)/2 to both */
  AUDIO_EQ_MIX_LEFT,       /**< L to both */
  AUDIO_EQ_MIX_RIGHT,      /**< R to both */
} audio_eq_mix_t;
void audio_eq_set_mix(audio_eq_mix_t mix);

/** Persist the current chains and ganging. */
esp_err_t audio_eq_commit(void);
/** Drop uncommitted chain edits. */
esp_err_t audio_eq_revert(void);

/** Per-output level trim in dB, clamped to the AUDIO_EQ_TRIM range. */
void audio_eq_set_trim_db(int ch, float db);
float audio_eq_get_trim_db(int ch);
void audio_eq_set_mute(int ch, bool mute);
bool audio_eq_get_mute(int ch);
