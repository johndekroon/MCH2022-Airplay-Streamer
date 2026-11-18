#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base.h"
#include "bis_ctrl.h"
#include "esp_err.h"

// An Auracast (LE Audio broadcast) sink: finds Broadcast Audio
// Announcements, syncs to the chosen one's periodic train, reads its BASE
// and BIGInfo, receives its BISes through bis_ctrl and decodes the LC3 in
// them to 16-bit stereo PCM. Owns the BLE controller (bare VHCI, no host
// stack).

typedef enum {
  BIS_SINK_OFF,
  BIS_SINK_SCANNING,
  BIS_SINK_SYNCING, // periodic sync being set up
  BIS_SINK_WAITING, // synced, waiting for the BASE and BIGInfo
  BIS_SINK_STREAMING,
} bis_sink_state_t;

typedef struct {
  uint8_t addr[6]; // HCI (little-endian) order
  uint8_t addr_type;
  uint8_t sid;
  uint32_t broadcast_id;
  char name[33];
  int8_t rssi;
  int64_t last_seen_us;
} bis_sink_source_t;

// Decoded audio: interleaved stereo, frames per channel, at sample_rate.
typedef void (*bis_sink_pcm_cb_t)(void *ctx, const int16_t *pcm, size_t frames,
                                  uint32_t sample_rate);
typedef void (*bis_sink_state_cb_t)(void *ctx, bis_sink_state_t state);

typedef struct {
  bis_sink_pcm_cb_t pcm;
  bis_sink_state_cb_t state;
  void *ctx;
} bis_sink_config_t;

typedef struct {
  bis_sink_state_t state;
  bis_sink_source_t source; // the one being played or synced to
  base_t base;
  biginfo_t biginfo;
  bool have_biginfo;
  uint8_t num_bis; // BISes received
  uint32_t sdus;   // SDUs decoded
  uint32_t lost;   // SDUs concealed
  uint32_t empty;  // empty PDUs: the source had no SDU for that interval
  uint32_t late;   // SDUs that came after their slot had been concealed
  uint32_t restarts;
  uint32_t resyncs;
  uint32_t mic_failures; // encrypted PDUs that did not decrypt
  uint8_t last_hdr;      // header octet 0 of the last PDU
  uint32_t last_payload[BIS_CTRL_MAX_BIS]; // per BIS slot, for debugging
  uint64_t last_sdu[BIS_CTRL_MAX_BIS];
  // The last 16 PDUs taken: slot, payload number, and the SDU gap that the
  // assembler then reported (-1: none delivered).
  struct {
    uint8_t slot, hdr, len;
    uint32_t payload;
    int32_t lost;
  } trace[16];
  uint32_t trace_n;
  bool bad_code;  // the Broadcast_Code does not fit this broadcast
  bool need_code; // encrypted, and no Broadcast_Code set
  uint32_t decode_us_max, decode_us_avg;
  uint32_t hci_dropped, hci_timeouts, hci_queued, controller_resets;
  bis_ctrl_stats_t ctrl;
} bis_sink_status_t;

// Starts the controller and the sink task, idle.
esp_err_t bis_sink_init(const bis_sink_config_t *cfg);

// Plays a broadcast: broadcast_id < 0 takes the strongest one found;
// otherwise the one with that Broadcast_ID. The sink keeps at it (scans,
// syncs, recovers) until bis_sink_stop().
void bis_sink_play(int32_t broadcast_id);
void bis_sink_stop(void);

// Scans for a while without playing, to fill the source list.
void bis_sink_scan(void);

// Broadcasts seen while scanning, newest first. Returns how many.
int bis_sink_sources(bis_sink_source_t *out, int max);

void bis_sink_status(bis_sink_status_t *st);

// Broadcast_Code for encrypted broadcasts (1..16 bytes; len 0 clears it).
// Takes effect at the next start.
void bis_sink_set_code(const uint8_t *code, size_t len);
bool bis_sink_has_code(void);

// How much radio time the sink takes, for the next start: subevent copies
// per payload (0: two for one BIS, one for two BISes, where repetitions
// would starve Wi-Fi) and periodic train events skipped between those
// listened to.
void bis_sink_set_tuning(uint8_t copies, uint16_t pa_skip);

const char *bis_sink_state_name(bis_sink_state_t s);
