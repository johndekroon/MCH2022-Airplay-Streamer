// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file audio_output_common.c
 * @brief The output's source switch and its playout clock, apart from the
 * I2S code in audio_output.c.
 */
#include "audio_output.h"

#include "audio_receiver.h"

// ~5 ms of scheduling + write delay between this call and the samples
// reaching the backend.  Mirrors PIPELINE_LATENCY_US in audio_timing.c.
#define OUTPUT_PIPELINE_LATENCY_US 5000

// Alternate renderer, or NULL for the AirPlay receiver.  Written by the
// arbitration path once the previous owner has been stopped and read once per
// refill by the playback task, so a plain pointer swap is enough: the worst
// interleaving costs one block of silence, not a torn read.
static audio_output_source_fn s_source = NULL;

void audio_output_set_source(audio_output_source_fn source) {
  s_source = source;
}

size_t audio_output_read_source(int16_t *buffer, size_t samples) {
  audio_output_source_fn source = s_source;
  if (source) {
    return source(buffer, samples);
  }
  return audio_receiver_read(buffer, samples);
}

// Prefer the LIVE queue depth over the modelled constant, for the same reason
// compute_early_us() in audio_timing.c does: the model assumes the DMA ring
// sits at its steady-state occupancy, so when the playback task is briefly
// starved this call returns an instant that is too early and the caller reads
// the stream as late.  That artifact is one-sided -- a delayed call can only
// ever measure late -- so it biases any averaging filter downstream.  The live
// depth moves with the delay and leaves the measured error where it was.
int64_t audio_output_get_next_playout_time_ns(int64_t now_us) {
  int64_t sampled_us = 0;
  uint32_t pipeline_us = 0;
  if (!audio_output_get_pipeline_us(&sampled_us, &pipeline_us)) {
    sampled_us = now_us;
    pipeline_us = audio_output_get_hardware_latency_us();
  }
  return (sampled_us + (int64_t)pipeline_us + OUTPUT_PIPELINE_LATENCY_US) *
         1000LL;
}
