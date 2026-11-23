#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bis.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// BIS reception inside the ESP32-S3 BLE controller, which has no ISO
// support of its own. The host keeps an ordinary periodic sync on the
// broadcast's train; its AUX_SYNC_INDs carry the BIGInfo. From one of
// them, each wanted (BIS, subevent) pair gets a periodic sync of its own on
// a controller activity llm never allocated, timed to that subevent and
// run in the RX test CS format (the only one that stores a payload that is
// not an AUX_SYNC_IND). The channel of each event is set by hand, since
// that format does not hop, and the event is ended after its packet.
// Everything here depends on ESP-IDF 6.1's libbtdm_app_flash.a; see
// bis_ctrl.c.

#define BIS_CTRL_MAX_BIS  2
#define BIS_CTRL_MAX_SUBS 4

typedef struct {
  uint8_t bis[BIS_CTRL_MAX_BIS]; // BIS numbers (BIS_index), 1..31
  uint8_t num_bis;
  // Subevents to listen to per payload: 1 takes the first transmission
  // only, 2 also the first repetition (needs IRC >= 2). Pairs beyond
  // BIS_CTRL_MAX_SUBS are dropped, repetitions first.
  uint8_t copies;
  bool encrypted; // the BIG is expected to be (the caller has the code)
} bis_ctrl_cfg_t;

typedef struct {
  uint32_t payload; // bisPayloadCount, low 32 bits
  uint8_t slot;     // index into bis_ctrl_cfg_t.bis
  uint8_t hdr;      // PDU header byte 0: LLID 1:0, CSSN 4:2, CSTF 5
  uint8_t len;
  uint8_t data[251];
} bis_pdu_t;

typedef struct {
  uint8_t bis, subevent, act;
  bool active;
  uint32_t good, bad, timeouts, dups;
  uint32_t late_max_us; // worst delay of the abort timer's callback
  uint32_t preempted;   // events ended because the next one was due
} bis_sub_stats_t;

typedef struct {
  uint8_t num_subs;
  bis_sub_stats_t sub[BIS_CTRL_MAX_SUBS];
  uint32_t starts;    // times the sub-syncs were started
  uint32_t delivered; // PDUs handed to the ring
  uint32_t overflow;  // PDUs dropped, ring full
  uint32_t acad;      // BIGInfos seen on the train
  uint32_t chm_updates;
  bool coex_dynamic_pti; // the controller adjusts sync priorities
  uint32_t busy_acts;    // sub-syncs not started: activity still in use
  uint32_t big_jumps;    // BIGInfo counter left ours: BIG restarted
} bis_ctrl_stats_t;

// Once, before the controller starts: the task notified per PDU.
void bis_ctrl_init(TaskHandle_t consumer);

// Starts the sub-syncs at the next AUX_SYNC_IND with a BIGInfo on the
// host's periodic sync. Returns false if the configuration is unusable.
bool bis_ctrl_arm(const bis_ctrl_cfg_t *cfg);

// Stops every sub-sync (and an armed start). Task context.
void bis_ctrl_stop(void);

// The last stop left a sub-sync running. The controller then soon stops
// answering commands, so it is to be reset (which ends them all). Reports
// it once.
bool bis_ctrl_take_stuck(void);

// True while armed or while all sub-syncs run; false once one has been
// stopped by the controller (sync timeout), which calls for a restart.
bool bis_ctrl_healthy(void);

// Whether the BIS events keep the controller's highest coexistence priority
// (default). Without it Wi-Fi takes most of them; with it, Wi-Fi cannot
// scan or associate while two BISes run, so it is for a connected Wi-Fi.
void bis_ctrl_set_high_priority(bool high);
// Experiment: with two BISes, give the repetitions that priority too (off by
// default; one BIS always has it). Applies from the next event, not saved.
void bis_ctrl_set_repeats_high(bool high);
bool bis_ctrl_started(void);

// Next received PDU, oldest first; false if none.
bool bis_ctrl_pop(bis_pdu_t *out);

// The last BIGInfo seen on the train, and how many have been seen.
bool bis_ctrl_biginfo(biginfo_t *bi, uint32_t *count);

void bis_ctrl_stats(bis_ctrl_stats_t *s);
