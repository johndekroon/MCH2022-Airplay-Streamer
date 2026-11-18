#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// SyncInfo of the last periodic sync the controller started.
typedef struct {
  bool valid;
  uint8_t act_id;
  // struct sync_info as the controller parses it: u16 offset, u8 units,
  // u8 adjust, u16 interval, u8 chm[5], u8 sca, u8 aa[4], u8 crcinit[3],
  // pad, u16 event counter (22 bytes).
  uint8_t raw[22];
  uint32_t base_cnt;
  uint16_t fine_cnt;
  uint8_t phy;
} hooks_syncinfo_t;

// Replaces the DTM receiver's access address, CRC init and whitening, so
// the stock receiver test listens for someone else's packets.
typedef struct {
  bool active;
  uint32_t aa;
  uint32_t crc_init;
  bool whiten;
} hooks_override_t;

// A second, self-started periodic sync on activity HOOKS_PSEUDO_ACT, which
// llm never allocated: started from inside the controller at the next good
// packet of the stock sync, with parameters we choose.
#define HOOKS_PSEUDO_ACT 5
#define HOOKS_PKT_LOG    16

typedef enum {
  HOOKS_PSEUDO_OFF,
  HOOKS_PSEUDO_TRAIN,           // the train itself, 3 events ahead
  HOOKS_PSEUDO_TRAIN_WRONG_CNT, // same, event counter off by one
  HOOKS_PSEUDO_BIS,             // BIS 1 of the BIG in the train's BIGInfo
} hooks_pseudo_mode_t;

typedef struct {
  uint8_t act_id;
  bool started, active, stopped;
  uint8_t start_status;
  uint16_t start_cnt;
  uint32_t aa, crc_init; // what the pseudo sync listens for
  volatile uint32_t good, bad;
  hooks_pseudo_mode_t mode;
  // BIS mode, WHY badge test SDUs (u32 LE number, "WHYBIS"/"WHYSDU", then
  // 10, 11, ...): good packets whose every byte matches and whose number
  // keeps the first one's distance (sdu_offset) to the event counter, those
  // that do not, and the last mismatch (SDU number vs event counter).
  volatile uint32_t sdu_ok, sdu_bad;
  int32_t sdu_offset;
  volatile uint32_t timeouts; // RX test format: events ended by the timer
  uint32_t bad_sdu_cnt;
  uint16_t bad_evt_cnt;
} hooks_pseudo_t;

typedef struct {
  uint16_t stat, ph, chass, aehdr, clkn;
  uint8_t data[12];
} hooks_pkt_t;

typedef struct {
  uint32_t count;
  uint8_t len;
  uint8_t data[64];
} hooks_acad_t;

// Timing state of a sync activity: anchor in half-slots + fine (half-us),
// interval in half-slots, event counter of that anchor.
typedef struct {
  bool valid;
  uint32_t interval, anchor;
  int16_t fine;
  uint16_t counter;
} hooks_env_t;

// A pseudo sync on one fixed RF channel, for transmitters that are not
// periodic advertisers, such as a DTM transmitter. Armed, it starts at the
// next good packet any other activity receives (the stock DTM receiver on
// the same channel), timed from that packet.
typedef struct {
  uint8_t rf_ch;     // 2402 + 2 * rf_ch MHz, not an advertising channel
  uint16_t offset;   // first event, x 30 us after the reference packet
  uint16_t interval; // x 1.25 ms
  uint32_t aa, crc_init;
  bool whiten;
} hooks_free_t;

bool hooks_pseudo_free_arm(const hooks_free_t *f);
void hooks_pseudo_free_disarm(void);
// Packets other activities received while armed, and the last one's status.
uint32_t hooks_free_seen(uint16_t *last_stat);
void hooks_whitening_set(bool on);

const hooks_syncinfo_t *hooks_last_syncinfo(void);
void hooks_sync_env(uint8_t act, hooks_env_t *e);
// Event counter and RXCHASS of the last 8 good packets of the stock sync.
uint32_t hooks_stock_chan(const uint16_t **cnt, const uint16_t **chass);
void hooks_pseudo_arm(hooks_pseudo_mode_t mode);
void hooks_pseudo_stop(void);
// CS format (bits 4:0 of CNTL) the next pseudo sync is switched to after
// it starts; 0 keeps lld_sync's.
void hooks_pseudo_format(uint8_t fmt);

// Spread of a time difference in half-microseconds.
typedef struct {
  uint32_t n;
  int32_t min, max, last;
  int64_t sum;
} hooks_ts_t;
// RX test format: packet time from the descriptor, minus lld_sync's
// predicted anchor and minus the programmed event start.
void hooks_ts(hooks_ts_t *anchor, hooks_ts_t *start);
const hooks_pseudo_t *hooks_pseudo(void);
const hooks_acad_t *hooks_acad(void);
uint32_t hooks_pkts(const hooks_pkt_t **log);
void hooks_set_override(const hooks_override_t *o);
void hooks_dump_dtm_cs(void);
