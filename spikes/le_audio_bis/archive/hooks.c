// Link-time hooks into the ESP32-S3 BLE controller (RivieraWaves-derived,
// built from libbtdm_app_flash.a because of CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY).
// The calls below cross object files inside the library, so -Wl,--wrap
// redirects them (main/CMakeLists.txt). Struct offsets and exchange-memory
// fields were read from the disassembly of ESP-IDF 6.1.0's library; nothing
// here is a public API.

#include "hooks.h"

#include "bis.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "hooks";

// Exchange memory: control structure of the DTM activity, as lld_test_start
// fills it in (EM offset 0x400). Field offsets in bytes:
#define EM_DTM_CS      0x400
#define CS_SYNCW_LO    12   // access address bits 0-15
#define CS_SYNCW_HI    14   // access address bits 16-31
#define CS_CRCINIT_LO  16   // CRC init bits 0-15
#define CS_CRCINIT_HI  18   // CRC init bits 16-23 (low byte)
#define CS_SIZE        0x5a // activity n's CS is at EM_DTM_CS + n * CS_SIZE
#define CS_HOPCNTL     22   // 15:14 hardware hopping (CSA#2 = 3), 5:0 channel
#define CS_FMT_RX_TEST 0x1D

// RWBLECNTL: lld_test_start sets bit 14 for a receiver test, the one global
// difference from a normal receive. DTM packets are not whitened, so this
// is taken to be whitening disable.
#define RWBLECNTL          ((volatile uint32_t *)0x60031000)
#define RWBLECNTL_WHIT_DSB (1u << 14)
// What lld_test_stop sets to end a receiver test's event that is running:
// in the RX test format the radio otherwise listens until told to stop.
#define RWBLECNTL_RFTEST_ABORT (1u << 26)

// Address of an exchange-memory offset.
extern void *r_emi_get_mem_addr_by_offset(uint16_t offset);

// lld_sync_start's parameters, as f_lld_sync_start_req_handler builds them.
typedef struct {
  const uint8_t *syncinfo; // struct sync_info, see hooks_syncinfo_t
  uint32_t base_cnt;       // reception time of that AUX_ADV_IND
  uint16_t fine_cnt;
  uint8_t phy;
  uint8_t skip_or_cte;
  uint16_t a;
  uint16_t b;
} lld_sync_params_t;

uint8_t __real_r_lld_sync_start_eco(uint8_t act_id, lld_sync_params_t *p);
uint8_t __real_r_lld_test_start(const uint8_t *params);
int __real_r_lld_rxdesc_check_hack(uint8_t act_id);
void __real_r_ke_msg_send(void *param);

extern void *lld_sync_env[];
extern uint8_t *p_lld_env;
extern const int16_t lld_exp_sync_pos_tab[];
extern void r_ke_msg_free(void *msg);
extern uint8_t r_lld_sync_stop(uint8_t act_id);

// RX descriptors: EM 0x1000 + 20 * index; the one being handled is
// p_lld_env[0xd8]. Fields as lld_sync/lld_scan read them.
#define EM_RXDESC   0x1000
#define RXDESC_SIZE 20
#define RX_STAT     2 // SYNC_ERR b0, RXTIME b1, LEN b2, CRC b3 ...
#define RX_PH       4 // type/LLID 3:0, length 15:8
#define RX_CHASS    6 // rate 15:14, channel 13:8, RSSI 7:0
#define RX_CLKN0    8
#define RX_CLKN1    10
#define RX_FINE     12 // fine count 9:0, activity 15:11
#define RX_AEHDR    16 // extended header length 5:0, field flags 14:8
#define RX_DATA     18 // EM offset of the data buffer
#define RX_ERR_MASK 0x000F
// Set by the hardware on a PDU type the sync's format does not expect (a
// DTM or BIS header): lld_sync's packet check drops any packet with a bit
// of 0x603d set, this one included, so the sync would never establish.
#define RX_TYPE_ERR 0x0020

// lld_sync environment (0x70 bytes): event counter of the current event.
#define SYNC_ENV_EVT_CNT 0x4a

// Kernel messages lld_sync sends up to llm, first parameter byte = act_id.
#define MSG_PER_ADV_REP_IND 0x204
#define MSG_SYNC_STOP_IND   0x205
#define REP_IND_BUF         0x10 // u16 EM offset of the attached rx buffer

extern void r_ble_util_buf_rx_free_in_isr(uint16_t em_offset);

// Current controller time: half-slots in the low word, half-microseconds
// (0..624) in the high word, the format lld_sync_start's reference takes.
extern uint64_t r_rwip_time_get(void);

static hooks_syncinfo_t s_syncinfo;
static hooks_override_t s_override;
static hooks_pseudo_t s_pseudo = {.act_id = HOOKS_PSEUDO_ACT};
static volatile hooks_pseudo_mode_t s_pseudo_arm;
static uint8_t s_pseudo_fmt; // CS format for the pseudo sync, 0 = keep
// BIS 1's channel selection, for programming each event's channel by hand
// when the pseudo sync runs in the RX test format (which does not hop).
static uint8_t s_bis_chm[5];
static uint16_t s_bis_chan_id;
static volatile bool s_evt_open;
static uint32_t s_evt_start_hs; // programmed start of the open event
static uint16_t s_evt_start_hus;
static esp_timer_handle_t s_abort_timer;
static hooks_acad_t s_acad;
static hooks_pkt_t s_pkts[HOOKS_PKT_LOG];
static volatile uint32_t s_pkt_n;
static uint16_t s_stock_cnt[8], s_stock_chass[8];
static volatile uint32_t s_stock_n;

static volatile uint16_t *em16(uint16_t offset) {
  return (volatile uint16_t *)r_emi_get_mem_addr_by_offset(offset);
}

uint8_t __wrap_r_lld_sync_start_eco(uint8_t act_id, lld_sync_params_t *p) {
  if (p && p->syncinfo && act_id != HOOKS_PSEUDO_ACT) {
    memcpy(s_syncinfo.raw, p->syncinfo, sizeof(s_syncinfo.raw));
    s_syncinfo.act_id = act_id;
    s_syncinfo.base_cnt = p->base_cnt;
    s_syncinfo.fine_cnt = p->fine_cnt;
    s_syncinfo.phy = p->phy;
    s_syncinfo.valid = true;
  }
  return __real_r_lld_sync_start_eco(act_id, p);
}

uint8_t __wrap_r_lld_test_start(const uint8_t *params) {
  uint8_t status = __real_r_lld_test_start(params);
  // params[0] == 0 is the receiver test (format 0x1D in the CS).
  if (status == 0 && params[0] == 0 && s_override.active) {
    *em16(EM_DTM_CS + CS_SYNCW_LO) = s_override.aa & 0xFFFF;
    *em16(EM_DTM_CS + CS_SYNCW_HI) = s_override.aa >> 16;
    *em16(EM_DTM_CS + CS_CRCINIT_LO) = s_override.crc_init & 0xFFFF;
    *em16(EM_DTM_CS + CS_CRCINIT_HI) = (s_override.crc_init >> 16) & 0xFF;
    if (s_override.whiten) {
      *RWBLECNTL &= ~RWBLECNTL_WHIT_DSB;
    } else {
      *RWBLECNTL |= RWBLECNTL_WHIT_DSB;
    }
    ESP_EARLY_LOGI(TAG, "rx test override: AA %08lx CRC %06lx whitening %s",
                   (unsigned long)s_override.aa,
                   (unsigned long)s_override.crc_init,
                   s_override.whiten ? "on" : "off");
  }
  return status;
}

static volatile uint16_t *rxdesc(uint8_t idx, int field) {
  return em16(EM_RXDESC + idx * RXDESC_SIZE + field);
}

// Reference time of a received packet, as lld_scan derives it for the
// AUX_ADV_IND whose SyncInfo starts a sync: CLKN in half-slots plus a fine
// count in half-microseconds, corrected for the PHY's sync position.
static void rx_ref_time(uint8_t idx, uint32_t *base, uint16_t *fine) {
  uint8_t rate = *rxdesc(idx, RX_CHASS) >> 14;
  uint32_t clkn =
      *rxdesc(idx, RX_CLKN0) | ((uint32_t)*rxdesc(idx, RX_CLKN1) << 16);
  int f =
      0x270 - 2 * lld_exp_sync_pos_tab[rate] - (*rxdesc(idx, RX_FINE) & 0x3FF);
  while (f < 0) {
    f += 625;
    clkn = (clkn - 1) & 0x0FFFFFFF;
  }
  *base = clkn;
  *fine = (uint16_t)f;
}

// ACAD of a received AUX_SYNC_IND: the extended header fields after the
// flags, minus the ones the flags announce.
static void capture_acad(uint8_t idx) {
  uint16_t ae = *rxdesc(idx, RX_AEHDR);
  uint8_t len = ae & 0x3F;
  if (len == 0) {
    return;
  }
  static const uint8_t field_len[7] = {6, 6, 1, 2, 3, 18, 1};
  uint8_t off = 0;
  for (int i = 0; i < 7; i++) {
    if (ae & (0x100 << i)) {
      off += field_len[i];
    }
  }
  if (len - 1 <= off) {
    return;
  }
  uint8_t n = len - 1 - off;
  if (n > sizeof(s_acad.data)) {
    n = sizeof(s_acad.data);
  }
  const volatile uint8_t *d =
      (const volatile uint8_t *)em16(*rxdesc(idx, RX_DATA) + off);
  for (int i = 0; i < n; i++) {
    s_acad.data[i] = d[i];
  }
  s_acad.len = n;
  s_acad.count++;
}

// The BIGInfo in the last ACAD, if there is one (AD type 0x2C).
static bool acad_biginfo(biginfo_t *bi) {
  for (int i = 0; i + 1 < s_acad.len;) {
    uint8_t l = s_acad.data[i];
    if (l == 0 || i + 1 + l > s_acad.len) {
      break;
    }
    if (s_acad.data[i + 1] == 0x2C) {
      return biginfo_parse(&s_acad.data[i + 2], l - 1, bi);
    }
    i += 1 + l;
  }
  return false;
}

// SyncInfo (the controller's 21-byte struct) for BIS 1 of a BIG: its first
// subevent behaves like a periodic train on the BIS access address, CRC init
// and channel map, hopping by CSA#2 on the BIS event counter.
static bool bis_syncinfo(uint8_t si[22], uint16_t *cnt_out) {
  biginfo_t bi;
  if (!acad_biginfo(&bi) || bi.encrypted || bi.bn == 0) {
    return false;
  }
  uint32_t aa = bis_access_address(bi.seed_aa, 1);
  uint32_t crc = bis_crc_init(bi.base_crc_init, 1);
  uint16_t cnt = (uint16_t)(bi.payload_count / bi.bn);
  memcpy(s_bis_chm, bi.chm, sizeof(s_bis_chm));
  s_bis_chan_id = csa2_chan_id(aa);
  si[0] = bi.offset & 0xFF;
  si[1] = bi.offset >> 8;
  si[2] = bi.offset_units_us == 300;
  si[3] = 0;
  si[4] = bi.iso_interval & 0xFF;
  si[5] = bi.iso_interval >> 8;
  memcpy(&si[6], bi.chm, 5);
  si[11] = s_syncinfo.raw[11]; // the BIG keeps the train's clock accuracy
  for (int i = 0; i < 4; i++) {
    si[12 + i] = aa >> (8 * i);
  }
  for (int i = 0; i < 3; i++) {
    si[16 + i] = crc >> (8 * i);
  }
  si[20] = cnt & 0xFF;
  si[21] = cnt >> 8;
  *cnt_out = cnt;
  return true;
}

// Starts the pseudo sync from the reference packet idx, which belongs to
// the stock sync of the train.
static void pseudo_start(uint8_t idx, uint8_t pa_act) {
  static uint8_t si[22];
  static lld_sync_params_t p;
  uint16_t cnt =
      *(uint16_t *)((uint8_t *)lld_sync_env[pa_act] + SYNC_ENV_EVT_CNT);
  memcpy(si, s_syncinfo.raw, sizeof(si));
  if (s_pseudo_arm == HOOKS_PSEUDO_BIS) {
    if (!bis_syncinfo(si, &cnt)) {
      return; // no usable BIGInfo in this packet; try the next one
    }
  } else {
    if (s_pseudo_arm == HOOKS_PSEUDO_TRAIN_WRONG_CNT) {
      cnt += 1; // one event off: CSA#2 should then miss the train
    }
    // Three events (30 ms at 10 ms) after the reference: 1000 x 30 us.
    si[0] = 1000 & 0xFF;
    si[1] = 1000 >> 8;
    si[2] = 0;
    si[3] = 0;
    cnt += 3;
    si[20] = cnt & 0xFF;
    si[21] = cnt >> 8;
  }
  memset(&p, 0, sizeof(p));
  p.syncinfo = si;
  rx_ref_time(idx, &p.base_cnt, &p.fine_cnt);
  p.phy = *rxdesc(idx, RX_CHASS) >> 14;
  p.a = 0;   // skip
  p.b = 500; // sync timeout, 10 ms units
  // lld_sync_start returns nothing (the eco wrapper passes on a stale
  // register): it worked if the activity now has an environment.
  __real_r_lld_sync_start_eco(HOOKS_PSEUDO_ACT, &p);
  s_pseudo.start_status = lld_sync_env[HOOKS_PSEUDO_ACT] ? 0 : 1;
  s_pseudo.start_cnt = cnt;
  s_pseudo.mode = s_pseudo_arm;
  // The sync's format (0x0A) does not store the payload of a PDU that is
  // not an AUX_SYNC_IND; the DTM receiver's (0x1D) does. lld_sync never
  // writes these bits again after lld_sync_start.
  if (s_pseudo.start_status == 0 && s_pseudo_fmt) {
    volatile uint16_t *cntl = em16(EM_DTM_CS + HOOKS_PSEUDO_ACT * CS_SIZE);
    *cntl = (*cntl & ~0x1F) | s_pseudo_fmt;
  }
  s_pseudo.aa =
      si[12] | (si[13] << 8) | (si[14] << 16) | ((uint32_t)si[15] << 24);
  s_pseudo.crc_init = si[16] | (si[17] << 8) | (si[18] << 16);
  s_pseudo.active = s_pseudo.start_status == 0;
  s_pseudo.started = true;
}

// A WHY badge test SDU: a u32 LE number, "WHYBIS" (the number is the BIG
// event counter) or "WHYSDU" (counted from the run's first SDU), then the
// bytes 10, 11, ... up to the end. The number must keep a fixed distance to
// the sync's event counter, and every byte must match.
static int32_t s_sdu_offset;
static bool s_sdu_offset_set;

static void check_sdu(const volatile uint8_t *d, uint8_t len) {
  uint16_t evt_cnt = *(uint16_t *)((uint8_t *)lld_sync_env[HOOKS_PSEUDO_ACT] +
                                   SYNC_ENV_EVT_CNT);
  uint32_t sdu_cnt = d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
  bool ok = len >= 10;
  for (int i = 0; ok && i < 6; i++) {
    ok = d[4 + i] == "WHYBIS"[i] || d[4 + i] == "WHYSDU"[i];
  }
  for (int i = 10; ok && i < len; i++) {
    ok = d[i] == i;
  }
  int32_t off = (int16_t)(evt_cnt - (uint16_t)sdu_cnt);
  if (ok && !s_sdu_offset_set) {
    s_sdu_offset = off;
    s_sdu_offset_set = true;
    s_pseudo.sdu_offset = off;
  }
  if (ok && off == s_sdu_offset) {
    s_pseudo.sdu_ok++;
  } else {
    s_pseudo.sdu_bad++;
    s_pseudo.bad_sdu_cnt = sdu_cnt;
    s_pseudo.bad_evt_cnt = evt_cnt;
  }
}

// Where the descriptor's timestamp puts a packet, against the anchor
// lld_sync predicted and the start of the event as programmed (half-us).
static hooks_ts_t s_ts_anchor, s_ts_start;

static int32_t hus_between(uint32_t a_hs, int32_t a_hus, uint32_t b_hs,
                           int32_t b_hus) {
  int32_t dhs = (int32_t)((b_hs - a_hs) << 4) >> 4;
  return dhs * 625 + (b_hus - a_hus);
}

static void ts_add(hooks_ts_t *t, int32_t v) {
  if (!t->n || v < t->min) {
    t->min = v;
  }
  if (!t->n || v > t->max) {
    t->max = v;
  }
  t->sum += v;
  t->last = v;
  t->n++;
}

static void ts_record(uint8_t idx) {
  uint32_t hs;
  uint16_t hus;
  rx_ref_time(idx, &hs, &hus);
  const uint8_t *env = lld_sync_env[HOOKS_PSEUDO_ACT];
  ts_add(&s_ts_anchor, hus_between(*(const uint32_t *)(env + 0x44),
                                   *(const int16_t *)(env + 0x48), hs, hus));
  ts_add(&s_ts_start, hus_between(s_evt_start_hs, s_evt_start_hus, hs, hus));
}

void hooks_ts(hooks_ts_t *anchor, hooks_ts_t *start) {
  *anchor = s_ts_anchor;
  *start = s_ts_start;
}

static volatile bool s_free_pending;
static volatile uint32_t s_free_seen;
static volatile uint16_t s_free_stat;
static void free_start(uint8_t idx);

int __wrap_r_lld_rxdesc_check_hack(uint8_t act_id) {
  int ready = __real_r_lld_rxdesc_check_hack(act_id);
  if (!ready) {
    return ready;
  }
  uint8_t idx = p_lld_env[0xd8];
  uint16_t stat = *rxdesc(idx, RX_STAT);
  if (s_free_pending && act_id != HOOKS_PSEUDO_ACT) {
    s_free_seen++;
    s_free_stat = stat;
  }
  if (s_free_pending && act_id != HOOKS_PSEUDO_ACT && !(stat & RX_ERR_MASK)) {
    free_start(idx);
    return ready;
  }
  if (act_id == HOOKS_PSEUDO_ACT && s_pseudo.active) {
    uint32_t n = s_pkt_n;
    hooks_pkt_t *k = &s_pkts[n % HOOKS_PKT_LOG];
    k->stat = stat;
    k->ph = *rxdesc(idx, RX_PH);
    k->chass = *rxdesc(idx, RX_CHASS);
    k->aehdr = *rxdesc(idx, RX_AEHDR);
    k->clkn = *rxdesc(idx, RX_CLKN0);
    const volatile uint8_t *d =
        (const volatile uint8_t *)em16(*rxdesc(idx, RX_DATA));
    for (int i = 0; i < (int)sizeof(k->data); i++) {
      k->data[i] = d[i];
    }
    s_pkt_n = n + 1;
    if (stat & RX_ERR_MASK) {
      s_pseudo.bad++;
    } else {
      s_pseudo.good++;
      if (s_pseudo.mode == HOOKS_PSEUDO_BIS) {
        check_sdu((const volatile uint8_t *)em16(*rxdesc(idx, RX_DATA)),
                  k->ph >> 8);
      }
    }
    // Anything but an AUX_SYNC_IND header trips an assert in lld_sync's
    // packet check; present it as an empty one (the data is logged above),
    // and as one of the right type, so a good packet keeps the sync alive.
    if ((k->ph & 0x0F) != 7) {
      *rxdesc(idx, RX_PH) = (1 << 8) | 7;
      *rxdesc(idx, RX_AEHDR) = 0;
      if (!(stat & RX_ERR_MASK)) {
        *rxdesc(idx, RX_STAT) = stat & ~RX_TYPE_ERR;
      }
    }
    if (s_pseudo_fmt == CS_FMT_RX_TEST && !(stat & RX_ERR_MASK) &&
        lld_sync_env[HOOKS_PSEUDO_ACT]) {
      ts_record(idx);
    }
    // One packet per event: end the receiver test's open-ended listening.
    if (s_pseudo_fmt == CS_FMT_RX_TEST && s_evt_open) {
      s_evt_open = false;
      *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
    }
  } else if (act_id == s_syncinfo.act_id && s_syncinfo.valid &&
             !(stat & RX_ERR_MASK) && lld_sync_env[act_id]) {
    uint32_t n = s_stock_n;
    s_stock_cnt[n % 8] =
        *(uint16_t *)((uint8_t *)lld_sync_env[act_id] + SYNC_ENV_EVT_CNT);
    s_stock_chass[n % 8] = *rxdesc(idx, RX_CHASS);
    s_stock_n = n + 1;
    capture_acad(idx);
    if (s_pseudo_arm != HOOKS_PSEUDO_OFF && !s_pseudo.started) {
      pseudo_start(idx, act_id);
      if (s_pseudo.started) {
        s_pseudo_arm = HOOKS_PSEUDO_OFF;
      }
    }
  }
  return ready;
}

// Reports and the stop indication of the pseudo sync go nowhere: llm never
// allocated that activity. A report that carries data owns the EM receive
// buffer (llm frees it after the HCI event), so it must be freed here too,
// or the pool runs dry after about ten packets.
void __wrap_r_ke_msg_send(void *param) {
  uint16_t id = *(uint16_t *)((uint8_t *)param - 8);
  if ((id == MSG_PER_ADV_REP_IND || id == MSG_SYNC_STOP_IND) &&
      *(uint8_t *)param == HOOKS_PSEUDO_ACT) {
    if (id == MSG_SYNC_STOP_IND) {
      s_pseudo.active = false;
      s_pseudo.stopped = true;
    } else {
      uint16_t buf = *(uint16_t *)((uint8_t *)param + REP_IND_BUF);
      if (buf) {
        r_ble_util_buf_rx_free_in_isr(buf);
      }
    }
    r_ke_msg_free((uint8_t *)param - 12);
    return;
  }
  __real_r_ke_msg_send(param);
}

void hooks_pseudo_arm(hooks_pseudo_mode_t mode) {
  s_sdu_offset_set = false;
  memset(&s_ts_anchor, 0, sizeof(s_ts_anchor));
  memset(&s_ts_start, 0, sizeof(s_ts_start));
  memset((void *)&s_pseudo, 0, sizeof(s_pseudo));
  s_pseudo.act_id = HOOKS_PSEUDO_ACT;
  s_pkt_n = 0;
  s_pseudo_arm = mode;
}

// No packet: end the event anyway, well before the next one is due.
static void abort_timeout(void *arg) {
  if (s_evt_open) {
    s_evt_open = false;
    *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
    s_pseudo.timeouts++;
  }
}

void hooks_pseudo_format(uint8_t fmt) {
  s_pseudo_fmt = fmt & 0x1F;
  if (!s_abort_timer) {
    const esp_timer_create_args_t a = {.callback = abort_timeout,
                                       .name = "bis_abort"};
    esp_timer_create(&a, &s_abort_timer);
  }
}

// sch_prog_push's parameters, as the evt_start callbacks fill them in.
typedef struct {
  void *frm_cbk;
  uint32_t time_hs;  // event start, half-slots
  uint32_t time_hus; // and half-microseconds into it (0..624)
  uint32_t duration;
  uint32_t act_id;
} sch_prog_params_t;

extern void r_lld_sync_frm_cbk(void);
void __real_r_sch_prog_push(sch_prog_params_t *p);

// Every event lld_sync programs passes here, just before the exchange
// table gets it. In the RX test format the pseudo sync's CS takes a fixed
// channel, so BIS 1's first subevent channel is set for each event, and a
// timer ends the event if no packet does.
void __wrap_r_sch_prog_push(sch_prog_params_t *p) {
  if (s_pseudo_fmt == CS_FMT_RX_TEST && s_pseudo.active &&
      p->frm_cbk == (void *)r_lld_sync_frm_cbk &&
      p->act_id == HOOKS_PSEUDO_ACT && lld_sync_env[HOOKS_PSEUDO_ACT]) {
    uint16_t cnt = *(uint16_t *)((uint8_t *)lld_sync_env[HOOKS_PSEUDO_ACT] +
                                 SYNC_ENV_EVT_CNT);
    bis_chan_t st;
    uint8_t ch = bis_chan_first(&st, cnt, s_bis_chan_id, s_bis_chm);
    *em16(EM_DTM_CS + HOOKS_PSEUDO_ACT * CS_SIZE + CS_HOPCNTL) = ch;
    *RWBLECNTL &= ~RWBLECNTL_RFTEST_ABORT;
    uint64_t now = r_rwip_time_get();
    int32_t dhs = (int32_t)((p->time_hs - (uint32_t)now) << 4) >> 4;
    int64_t dus =
        ((int64_t)dhs * 625 + (int32_t)p->time_hus - (int32_t)(now >> 32)) / 2;
    s_evt_start_hs = p->time_hs;
    s_evt_start_hus = p->time_hus;
    s_evt_open = true;
    if (s_abort_timer) {
      esp_timer_stop(s_abort_timer);
      esp_timer_start_once(s_abort_timer, (dus > 0 ? dus : 0) + 1500);
    }
  }
  __real_r_sch_prog_push(p);
}

void hooks_pseudo_stop(void) {
  if (s_pseudo.active) {
    r_lld_sync_stop(HOOKS_PSEUDO_ACT);
  }
}

// Data channel index of an RF channel (2402 + 2k MHz); 0xFF for the three
// advertising channels.
static uint8_t data_chan(uint8_t rf_ch) {
  if (rf_ch >= 1 && rf_ch <= 11) {
    return rf_ch - 1;
  }
  if (rf_ch >= 13 && rf_ch <= 38) {
    return rf_ch - 2;
  }
  return 0xFF;
}

static uint8_t s_free_si[22];
static lld_sync_params_t s_free_p;

static bool s_free_whiten;

// Starts the free pseudo sync from the received packet idx of another
// activity, in the controller's receive path like pseudo_start. Timed from
// a packet of the transmitter, the sync's windows land on its packets.
static void free_start(uint8_t idx) {
  s_free_pending = false;
  hooks_whitening_set(s_free_whiten);
  rx_ref_time(idx, &s_free_p.base_cnt, &s_free_p.fine_cnt);
  s_free_p.phy = *rxdesc(idx, RX_CHASS) >> 14;
  __real_r_lld_sync_start_eco(HOOKS_PSEUDO_ACT, &s_free_p);
  s_pseudo.start_status = lld_sync_env[HOOKS_PSEUDO_ACT] ? 0 : 1;
  s_pseudo.active = s_pseudo.start_status == 0;
  s_pseudo.started = true;
}

bool hooks_pseudo_free_arm(const hooks_free_t *f) {
  uint8_t ch = data_chan(f->rf_ch);
  if (ch == 0xFF) {
    return false;
  }
  hooks_pseudo_arm(HOOKS_PSEUDO_OFF);
  memset(s_free_si, 0, sizeof(s_free_si));
  s_free_si[0] = f->offset & 0xFF; // x 30 us after the reference packet
  s_free_si[1] = f->offset >> 8;
  s_free_si[4] = f->interval & 0xFF; // x 1.25 ms
  s_free_si[5] = f->interval >> 8;
  s_free_si[6 + ch / 8] = 1 << (ch % 8); // CSA#2 then always lands on ch
  s_free_si[11] = 0;                     // SCA 0: the widest window
  for (int i = 0; i < 4; i++) {
    s_free_si[12 + i] = f->aa >> (8 * i);
  }
  for (int i = 0; i < 3; i++) {
    s_free_si[16 + i] = f->crc_init >> (8 * i);
  }
  memset(&s_free_p, 0, sizeof(s_free_p));
  s_free_p.syncinfo = s_free_si;
  s_free_p.b = 500;
  s_pseudo.aa = f->aa;
  s_pseudo.crc_init = f->crc_init;
  s_free_whiten = f->whiten;
  s_free_seen = 0;
  s_free_pending = true;
  return true;
}

void hooks_pseudo_free_disarm(void) {
  s_free_pending = false;
}

uint32_t hooks_free_seen(uint16_t *last_stat) {
  *last_stat = s_free_stat;
  return s_free_seen;
}

void hooks_whitening_set(bool on) {
  if (on) {
    *RWBLECNTL &= ~RWBLECNTL_WHIT_DSB;
  } else {
    *RWBLECNTL |= RWBLECNTL_WHIT_DSB;
  }
}

void hooks_sync_env(uint8_t act, hooks_env_t *e) {
  const uint8_t *env = lld_sync_env[act];
  e->valid = env != NULL;
  if (env) {
    e->interval = *(const uint32_t *)(env + 0x40);
    e->anchor = *(const uint32_t *)(env + 0x44);
    e->fine = *(const int16_t *)(env + 0x48);
    e->counter = *(const uint16_t *)(env + 0x4a);
  }
}

uint32_t hooks_stock_chan(const uint16_t **cnt, const uint16_t **chass) {
  *cnt = s_stock_cnt;
  *chass = s_stock_chass;
  return s_stock_n;
}

const hooks_pseudo_t *hooks_pseudo(void) {
  return &s_pseudo;
}

const hooks_acad_t *hooks_acad(void) {
  return &s_acad;
}

uint32_t hooks_pkts(const hooks_pkt_t **log) {
  *log = s_pkts;
  return s_pkt_n;
}

const hooks_syncinfo_t *hooks_last_syncinfo(void) {
  return &s_syncinfo;
}

void hooks_set_override(const hooks_override_t *o) {
  s_override = *o;
}

void hooks_dump_dtm_cs(void) {
  printf("DTM CS @EM 0x%x:", EM_DTM_CS);
  for (int i = 0; i < 48; i += 2) {
    printf(" %04x", *em16(EM_DTM_CS + i));
  }
  printf("\nRWBLECNTL %08lx\n", (unsigned long)*RWBLECNTL);
}
