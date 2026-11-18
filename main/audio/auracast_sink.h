#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bis_sink.h"
#include "esp_err.h"

// Auracast (LE Audio broadcast) as an output source. components/le_audio_bis
// receives and decodes the broadcast; this hands the PCM to the playback
// task through audio_output_set_source(), the way Sendspin does, so the
// AirPlay services stay up and an AirPlay session can always take the
// speaker back. Settings live in their own NVS namespace ("auracast").

// Reasons the output is not Auracast's to take; it plays while none holds.
typedef enum {
  AURACAST_BLOCK_AIRPLAY = 1 << 0,
  AURACAST_BLOCK_SENDSPIN = 1 << 1,
} auracast_block_t;

// Starts the controller (and playing, when enabled in the settings).
esp_err_t auracast_sink_init(void);

void auracast_sink_block(auracast_block_t why, bool blocked);

bool auracast_sink_enabled(void);
esp_err_t auracast_sink_set_enabled(bool enabled);

// Broadcast_ID to play, or -1 for the strongest one found.
int32_t auracast_sink_target(void);
esp_err_t auracast_sink_set_target(int32_t broadcast_id);

// Broadcast_Code for encrypted broadcasts: 1..16 bytes, or len 0 for none.
esp_err_t auracast_sink_set_code(const uint8_t *code, size_t len);
bool auracast_sink_has_code(void);

// True while the playback task is pulling from the broadcast.
bool auracast_sink_playing(void);

typedef struct {
  bool enabled;
  bool playing;
  uint32_t blocked; // auracast_block_t bits
  int32_t target;
  uint32_t buffered_ms;
  uint32_t underruns;
  uint32_t drift_drops, drift_repeats;
  uint32_t skips;            // jumps back to the target after a stall
  uint32_t rms, freq_hz;     // last second of decoded audio, left
  uint32_t rms_r, freq_r_hz; // and right
  bis_sink_status_t sink;
} auracast_sink_status_t;

void auracast_sink_status(auracast_sink_status_t *st);

// Starts a scan for the source list (bis_sink_sources()) when idle.
void auracast_sink_scan(void);
