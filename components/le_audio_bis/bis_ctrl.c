// Link-time hooks into the ESP32-S3 BLE controller (RivieraWaves-derived,
// built from libbtdm_app_flash.a because of CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY).
// The calls below cross object files inside the library, so -Wl,--wrap
// (CMakeLists.txt) puts this file in front of them. Struct offsets and
// exchange-memory fields were read from the disassembly of ESP-IDF 6.1.0's
// library; none of it is a public API. README.md has what each is and why
// it is needed.

#include "bis_ctrl.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "bis_ctrl";

// ---- controller internals ------------------------------------------------

// Exchange memory: activity n's control structure (CS) is at
// EM 0x400 + n * 0x5a.
#define EM_CS          0x400
#define CS_SIZE        0x5a
#define CS_CNTL        0  // 4:0 format
#define CS_HOPCNTL     22 // 15:14 hardware hopping, 5:0 channel index
#define CS_FMT_MASK    0x1F
#define CS_FMT_RX_TEST 0x1D

// RWBLECNTL: bit 26 is what lld_test_stop sets to end a running RX test
// event; in that format the radio otherwise listens until told to stop.
#define RWBLECNTL              ((volatile uint32_t *)0x60031000)
#define RWBLECNTL_RFTEST_ABORT (1u << 26)

// RX descriptors: EM 0x1000 + 20 * index; the one being handled is
// p_lld_env[0xd8].
#define EM_RXDESC   0x1000
#define RXDESC_SIZE 20
#define RX_STAT     2 // SYNC_ERR b0, RXTIME b1, LEN b2, CRC b3
#define RX_PH       4 // header byte 0 in 7:0, length in 15:8
#define RX_CHASS    6 // rate 15:14, channel 13:8, RSSI 7:0
#define RX_CLKN0    8
#define RX_CLKN1    10
#define RX_FINE     12 // fine count 9:0
#define RX_AEHDR    16 // extended header length 5:0, field flags 14:8
#define RX_DATA     18 // EM offset of the data buffer
#define RX_ERR_MASK 0x000F
// Set on a PDU type the format does not expect; lld_sync's packet check
// drops anything with a bit of 0x603d set, this one included.
#define RX_TYPE_ERR 0x0020

// lld_sync environment (0x70 bytes): anchor in half-slots and its fine
// part in half-us, event counter.
#define SYNC_ENV_ANCHOR  0x44
#define SYNC_ENV_FINE    0x48
#define SYNC_ENV_EVT_CNT 0x4a

// Kernel messages lld_sync sends to llm; first parameter byte = act_id.
#define MSG_PER_ADV_REP_IND 0x204
#define MSG_SYNC_STOP_IND   0x205
#define REP_IND_BUF         0x10 // u16 EM offset of the attached rx buffer

// lld_sync_start's parameters, as f_lld_sync_start_req_handler builds them.
typedef struct {
  const uint8_t *syncinfo; // struct sync_info (22 bytes, see sync_info())
  uint32_t base_cnt;       // reference packet time: half-slots
  uint16_t fine_cnt;       // and half-us into it (0..624)
  uint8_t phy;             // rate: 0 = 1M, 1 = 2M, 2 = Coded
  uint8_t skip_or_cte;
  uint16_t skip;
  uint16_t sync_to; // 10 ms units
} lld_sync_params_t;

// sch_prog_push's parameters, as the evt_start callbacks fill them in.
typedef struct {
  void *frm_cbk;
  uint32_t time_hs;
  uint32_t time_hus;
  uint32_t duration;
  uint32_t act_id;
} sch_prog_params_t;

uint8_t __real_r_lld_sync_start_eco(uint8_t act_id, lld_sync_params_t *p);
int __real_r_lld_rxdesc_check_hack(uint8_t act_id);
void __real_r_ke_msg_send(void *param);
void __real_r_sch_prog_push(sch_prog_params_t *p);

extern void *r_emi_get_mem_addr_by_offset(uint16_t offset);
extern void *lld_sync_env[];
extern uint8_t *p_lld_env;
extern const int16_t lld_exp_sync_pos_tab[];
extern void r_ke_msg_free(void *msg);
extern uint8_t r_lld_sync_stop(uint8_t act_id);
extern void r_ble_util_buf_rx_free_in_isr(uint16_t em_offset);
extern void r_lld_sync_frm_cbk(uint32_t ts, uint32_t act, uint8_t type);
extern void r_lld_sync_evt_canceled_cbk(void *elt);
// The arbiter's element starts each lld_sync environment: its cancel
// callback is at this offset (lld_sync_start sets it).
#define SYNC_ENV_CANCELED_CBK 0x20
// Frame callback types (lld_sync_frm_cbk): 0/1 end of event (1: aborted),
// 2 packet received, 4 event skipped.
#define FRM_RX 2
// Controller time: half-slots in the low word, half-us in the high word.
extern uint64_t r_rwip_time_get(void);
// Coexistence priority (PTI) of a sync activity: high while it searches
// (env+0x65 set), low once it has packets, when Wi-Fi then wins most of
// the radio.
extern void r_lld_sync_scan_dynamic_pti_process(void *env, int event);
extern int r_bt_rf_coex_sync_scan_dynamic_pti_en_get(void);
#define SYNC_ENV_PTI_HIGH 0x65

// The sub-syncs use the highest activity numbers, which llm hands out
// last; scan and the host's periodic sync take the lowest.
#define SUB_ACT0 (CONFIG_BT_CTRL_BLE_MAX_ACT - BIS_CTRL_MAX_SUBS)
_Static_assert(CONFIG_BT_CTRL_BLE_MAX_ACT >= BIS_CTRL_MAX_SUBS + 2,
               "BT_CTRL_BLE_MAX_ACT too small for the BIS sub-syncs");

// ---- state ------------------------------------------------------------------

typedef struct {
  uint8_t act;
  uint8_t slot;     // index into s_cfg.bis
  uint8_t subevent; // k within the BIS event
  uint8_t payload;  // j: which of the event's BN payloads k carries
  uint32_t aa, crc;
  uint16_t chan_id;
  volatile bool active;
  volatile bool evt_open;
  volatile int64_t start_us;    // esp_timer time the open event starts
  volatile int64_t abort_at_us; // and ends by
  uint32_t evt_cnt;             // event counter, extended to 32 bits
  esp_timer_handle_t abort_timer;
  uint8_t si[22];
  lld_sync_params_t params;
  bis_sub_stats_t st;
} sub_t;

static TaskHandle_t s_consumer;
static bis_ctrl_cfg_t s_cfg;
static sub_t s_sub[BIS_CTRL_MAX_SUBS];
static uint8_t s_num_subs;
static volatile bool s_armed;
static volatile bool s_started;
static volatile bool s_unhealthy;
static bool s_stuck; // the last stop left a sub-sync running

static uint8_t s_pa_act = 0xFF; // the host's periodic sync
static uint8_t s_pa_sca;
static biginfo_t s_bi;
static volatile uint32_t s_bi_count;
static uint8_t s_chm[5]; // channel map the sub-syncs hop on
static uint8_t s_bn = 1;

// Last payload delivered per (BIS slot, payload index), to drop repeats.
static uint32_t s_last_payload[BIS_CTRL_MAX_BIS][8];
static bool s_have_payload[BIS_CTRL_MAX_BIS][8];

#define RING_N 32
static bis_pdu_t *s_ring; // RING_N entries, 8 KB: PSRAM where there is some
static volatile uint32_t s_ring_head, s_ring_tail;

static bis_ctrl_stats_t s_stats;
static volatile bool s_high_priority = true;
static volatile bool s_repeats_high;
// esp_timer's own task, which runs every timer that is not ours.
static TaskHandle_t s_esp_timer_task;

static volatile uint16_t *em16(uint16_t offset) {
  return (volatile uint16_t *)r_emi_get_mem_addr_by_offset(offset);
}

static volatile uint16_t *rxdesc(uint8_t idx, int field) {
  return em16(EM_RXDESC + idx * RXDESC_SIZE + field);
}

static sub_t *sub_of(uint8_t act) {
  if (act < SUB_ACT0 || act >= SUB_ACT0 + BIS_CTRL_MAX_SUBS) {
    return NULL;
  }
  sub_t *s = &s_sub[act - SUB_ACT0];
  return s->act == act ? s : NULL;
}

static int32_t hus_between(uint32_t a_hs, int32_t a_hus, uint32_t b_hs,
                           int32_t b_hus) {
  int32_t dhs = (int32_t)((b_hs - a_hs) << 4) >> 4;
  return dhs * 625 + (b_hus - a_hus);
}

// Reference time of a received packet as lld_scan derives it: CLKN plus a
// fine count, corrected for the PHY's sync position.
static void rx_ref_time(uint8_t idx, uint32_t *hs, uint16_t *hus) {
  uint8_t rate = *rxdesc(idx, RX_CHASS) >> 14;
  uint32_t clkn =
      *rxdesc(idx, RX_CLKN0) | ((uint32_t)*rxdesc(idx, RX_CLKN1) << 16);
  int f =
      0x270 - 2 * lld_exp_sync_pos_tab[rate] - (*rxdesc(idx, RX_FINE) & 0x3FF);
  while (f < 0) {
    f += 625;
    clkn = (clkn - 1) & 0x0FFFFFFF;
  }
  *hs = clkn;
  *hus = (uint16_t)f;
}

static void add_hus(uint32_t *hs, uint16_t *hus, uint32_t add) {
  uint32_t f = *hus + add;
  *hs = (*hs + f / 625) & 0x0FFFFFFF;
  *hus = f % 625;
}

// ---- BIGInfo from the train ---------------------------------------------

// ACAD of a received AUX_SYNC_IND: the extended header fields after the
// flags, minus the ones the flags announce. Returns the BIGInfo in it.
static bool acad_biginfo(uint8_t idx, biginfo_t *bi) {
  uint16_t ae = *rxdesc(idx, RX_AEHDR);
  uint8_t len = ae & 0x3F;
  if (len == 0) {
    return false;
  }
  static const uint8_t field_len[7] = {6, 6, 1, 2, 3, 18, 1};
  uint8_t off = 0;
  for (int i = 0; i < 7; i++) {
    if (ae & (0x100 << i)) {
      off += field_len[i];
    }
  }
  if (len - 1 <= off) {
    return false;
  }
  uint8_t n = len - 1 - off;
  uint8_t acad[64];
  if (n > sizeof(acad)) {
    n = sizeof(acad);
  }
  const volatile uint8_t *d =
      (const volatile uint8_t *)em16(*rxdesc(idx, RX_DATA) + off);
  for (int i = 0; i < n; i++) {
    acad[i] = d[i];
  }
  for (int i = 0; i + 1 < n;) {
    uint8_t l = acad[i];
    if (l == 0 || i + 1 + l > n) {
      break;
    }
    if (acad[i + 1] == 0x2C) {
      return biginfo_parse(&acad[i + 2], l - 1, bi);
    }
    i += 1 + l;
  }
  return false;
}

// ---- starting the sub-syncs ----------------------------------------------

// struct sync_info as lld_sync_start reads it: u16 offset, u8 units, u8
// adjust, u16 interval, u8 chm[5], u8 sca, u8 aa[4], u8 crcinit[3], pad,
// u16 event counter.
static void sync_info(uint8_t si[22], const biginfo_t *bi, uint32_t aa,
                      uint32_t crc, uint16_t cnt) {
  memset(si, 0, 22);
  si[0] = bi->offset & 0xFF;
  si[1] = bi->offset >> 8;
  si[2] = bi->offset_units_us == 300;
  si[4] = bi->iso_interval & 0xFF;
  si[5] = bi->iso_interval >> 8;
  memcpy(&si[6], bi->chm, 5);
  si[11] = s_pa_sca; // the BIG runs on the train's clock
  for (int i = 0; i < 4; i++) {
    si[12 + i] = aa >> (8 * i);
  }
  for (int i = 0; i < 3; i++) {
    si[16 + i] = crc >> (8 * i);
  }
  si[20] = cnt & 0xFF;
  si[21] = cnt >> 8;
}

// Plans the (BIS, subevent) pairs: every payload of the event once for
// each wanted BIS, then the first repetitions while activities last.
static void plan_subs(const biginfo_t *bi) {
  s_num_subs = 0;
  uint8_t copies = s_cfg.copies ? s_cfg.copies : 1;
  if (copies > bi->irc) {
    copies = bi->irc;
  }
  for (uint8_t g = 0; g < copies; g++) {
    for (uint8_t slot = 0; slot < s_cfg.num_bis; slot++) {
      for (uint8_t j = 0; j < bi->bn; j++) {
        uint8_t k = g * bi->bn + j;
        if (k >= bi->nse || s_num_subs >= BIS_CTRL_MAX_SUBS) {
          continue;
        }
        sub_t *s = &s_sub[s_num_subs];
        s->act = SUB_ACT0 + s_num_subs;
        s->slot = slot;
        s->subevent = k;
        s->payload = j;
        s_num_subs++;
      }
    }
  }
}

// Our sub-syncs' events end here. The abort that ended one (RWBLECNTL bit
// 26) must not outlive it: left set, it ends the next event too, and if
// that one is not in the RX test format the core stops on an FSM error
// (rwble.c assert).
// The end-of-event path reads the event's packets again, through our
// rxdesc hook, and programs the next event, through our push wrap, which
// opens it (evt_open). So the event is closed before that path, the hook
// sets no abort while it runs (s_in_eof), and the bit is cleared after it.
static volatile bool s_in_eof;

static void sub_frm_cbk(uint32_t ts, uint32_t act, uint8_t type) {
  sub_t *s = sub_of((uint8_t)act);
  bool end = s && type != FRM_RX;
  if (end) {
    s->evt_open = false;
    s_in_eof = true;
  }
  r_lld_sync_frm_cbk(ts, act, type);
  if (end) {
    s_in_eof = false;
    *RWBLECNTL &= ~RWBLECNTL_RFTEST_ABORT;
  }
}

// An event the arbiter dropped (for a higher-priority one) never runs.
static void sub_canceled(void *elt) {
  for (int i = 0; i < s_num_subs; i++) {
    if (lld_sync_env[s_sub[i].act] == elt) {
      s_sub[i].evt_open = false;
    }
  }
  r_lld_sync_evt_canceled_cbk(elt);
}

// Starts every planned sub-sync from the AUX_SYNC_IND idx: the BIG anchor
// is BIG_Offset after it, BIS n's subevent k (n - 1) * BIS_Spacing +
// k * Sub_Interval after that.
static void subs_start(uint8_t idx, const biginfo_t *bi) {
  uint32_t ref_hs;
  uint16_t ref_hus;
  rx_ref_time(idx, &ref_hs, &ref_hus);
  uint16_t cnt = (uint16_t)(bi->payload_count / bi->bn);
  s_bn = bi->bn;
  memcpy(s_chm, bi->chm, sizeof(s_chm));
  memset(s_have_payload, 0, sizeof(s_have_payload));
  plan_subs(bi);
  for (uint8_t i = 0; i < s_num_subs; i++) {
    sub_t *s = &s_sub[i];
    uint8_t bis = s_cfg.bis[s->slot];
    s->aa = bis_access_address(bi->seed_aa, bis);
    s->crc = bis_crc_init(bi->base_crc_init, bis);
    s->chan_id = csa2_chan_id(s->aa);
    s->evt_cnt = (uint32_t)(bi->payload_count / bi->bn);
    s->evt_open = false;
    memset(&s->st, 0, sizeof(s->st));
    s->st.bis = bis;
    s->st.subevent = s->subevent;
    s->st.act = s->act;
    sync_info(s->si, bi, s->aa, s->crc, cnt);
    uint32_t delay_us =
        (bis - 1) * bi->bis_spacing_us + s->subevent * bi->sub_interval_us;
    memset(&s->params, 0, sizeof(s->params));
    s->params.syncinfo = s->si;
    s->params.base_cnt = ref_hs;
    s->params.fine_cnt = ref_hus;
    add_hus(&s->params.base_cnt, &s->params.fine_cnt, 2 * delay_us);
    s->params.phy = bi->phy;
    s->params.sync_to = 500;
    if (lld_sync_env[s->act]) {
      // Still there from before (it never stopped): starting it again
      // would corrupt the controller's state.
      s_unhealthy = true;
      s_stats.busy_acts++;
      continue;
    }
    // lld_sync_start returns nothing (the eco wrapper passes on a stale
    // register): it worked if the activity now has an environment.
    __real_r_lld_sync_start_eco(s->act, &s->params);
    if (!lld_sync_env[s->act]) {
      s_unhealthy = true;
      continue;
    }
    // The sync's own format (0x0A) does not store the payload of a PDU
    // that is not an AUX_SYNC_IND; the RX test format does. lld_sync never
    // writes these bits again.
    volatile uint16_t *cntl = em16(EM_CS + s->act * CS_SIZE + CS_CNTL);
    *cntl = (*cntl & ~CS_FMT_MASK) | CS_FMT_RX_TEST;
    *(void **)((uint8_t *)lld_sync_env[s->act] + SYNC_ENV_CANCELED_CBK) =
        (void *)sub_canceled;
    s->active = true;
    s->st.active = true;
  }
  s_stats.starts++;
  s_stats.coex_dynamic_pti = r_bt_rf_coex_sync_scan_dynamic_pti_en_get();
  s_started = true;
}

// ---- the hooks -------------------------------------------------------------

uint8_t __wrap_r_lld_sync_start_eco(uint8_t act_id, lld_sync_params_t *p) {
  if (p && p->syncinfo && !sub_of(act_id) &&
      (act_id < SUB_ACT0 || act_id >= SUB_ACT0 + BIS_CTRL_MAX_SUBS)) {
    s_pa_act = act_id;
    s_pa_sca = p->syncinfo[11];
  }
  return __real_r_lld_sync_start_eco(act_id, p);
}

static void notify_consumer(void) {
  if (!s_consumer) {
    return;
  }
  if (xPortInIsrContext()) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_consumer, &woken);
    if (woken) {
      portYIELD_FROM_ISR();
    }
  } else {
    xTaskNotifyGive(s_consumer);
  }
}

static void deliver(sub_t *s, uint8_t idx) {
  uint16_t ph = *rxdesc(idx, RX_PH);
  uint32_t payload = s->evt_cnt * s_bn + s->payload;
  uint8_t slot = s->slot;
  uint8_t j = s->payload & 7;
  if (s_have_payload[slot][j] &&
      (int32_t)(payload - s_last_payload[slot][j]) <= 0) {
    s->st.dups++;
    return;
  }
  s_have_payload[slot][j] = true;
  s_last_payload[slot][j] = payload;
  uint32_t head = s_ring_head;
  if (head - s_ring_tail >= RING_N) {
    s_stats.overflow++;
    return;
  }
  bis_pdu_t *e = &s_ring[head % RING_N];
  e->payload = payload;
  e->slot = slot;
  e->hdr = ph & 0xFF;
  e->len = ph >> 8;
  const volatile uint8_t *d =
      (const volatile uint8_t *)em16(*rxdesc(idx, RX_DATA));
  for (int i = 0; i < e->len; i++) {
    e->data[i] = d[i];
  }
  s_ring_head = head + 1;
  s_stats.delivered++;
  notify_consumer();
}

int __wrap_r_lld_rxdesc_check_hack(uint8_t act_id) {
  int ready = __real_r_lld_rxdesc_check_hack(act_id);
  if (!ready) {
    return ready;
  }
  uint8_t idx = p_lld_env[0xd8];
  uint16_t stat = *rxdesc(idx, RX_STAT);
  sub_t *s = sub_of(act_id);
  if (s && s->active) {
    if (stat & RX_ERR_MASK) {
      s->st.bad++;
    } else {
      s->st.good++;
      deliver(s, idx);
    }
    // lld_sync asserts on anything but an AUX_SYNC_IND header: present
    // the packet as an empty one of the right type, so a good packet keeps
    // the sync alive.
    *rxdesc(idx, RX_PH) = (1 << 8) | 7;
    *rxdesc(idx, RX_AEHDR) = 0;
    if (!(stat & RX_ERR_MASK)) {
      *rxdesc(idx, RX_STAT) = stat & ~RX_TYPE_ERR;
    }
    // One packet per event: end the RX test format's open-ended listening.
    if (s->evt_open && !s_in_eof) {
      s->evt_open = false;
      *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
    }
  } else if (act_id == s_pa_act && !(stat & RX_ERR_MASK) &&
             lld_sync_env[act_id]) {
    biginfo_t bi;
    if (acad_biginfo(idx, &bi)) {
      if (s_started && memcmp(bi.chm, s_chm, sizeof(s_chm)) != 0) {
        memcpy(s_chm, bi.chm, sizeof(s_chm));
        s_stats.chm_updates++;
      }
      if (s_started && (bi.seed_aa != s_bi.seed_aa ||
                        bi.base_crc_init != s_bi.base_crc_init)) {
        s_unhealthy = true; // a new BIG: start over
      }
      // The same BIG restarted by its source (new anchor, the counter carried
      // on): its event counter no longer matches ours. Start over now rather
      // than after the sub-syncs' timeout.
      if (s_started && s_num_subs && s_sub[0].active) {
        int64_t d =
            (int64_t)(bi.payload_count / bi.bn) - (int64_t)s_sub[0].evt_cnt;
        if (d > 2 || d < -2) {
          s_unhealthy = true;
          s_stats.big_jumps++;
        }
      }
      s_bi = bi;
      s_bi_count++;
      s_stats.acad = s_bi_count;
      if (s_armed && bi.encrypted == s_cfg.encrypted && bi.bn > 0 &&
          bi.bn <= 8) {
        s_armed = false;
        subs_start(idx, &bi);
      }
    }
  }
  return ready;
}

// Reports and the stop indication of the sub-syncs go nowhere: llm never
// allocated those activities. A report that carries data owns its EM
// receive buffer, which must be freed here or the pool runs dry.
void __wrap_r_ke_msg_send(void *param) {
  uint16_t id = *(uint16_t *)((uint8_t *)param - 8);
  sub_t *s = (id == MSG_PER_ADV_REP_IND || id == MSG_SYNC_STOP_IND)
                 ? sub_of(*(uint8_t *)param)
                 : NULL;
  if (!s) {
    __real_r_ke_msg_send(param);
    return;
  }
  if (id == MSG_SYNC_STOP_IND) {
    s->active = false;
    s->st.active = false;
    s_unhealthy = true;
  } else {
    uint16_t buf = *(uint16_t *)((uint8_t *)param + REP_IND_BUF);
    if (buf) {
      r_ble_util_buf_rx_free_in_isr(buf);
    }
  }
  r_ke_msg_free((uint8_t *)param - 12);
}

// No packet: end the event anyway, before the next subevent is due.
// Runs in the timer interrupt (ESP_TIMER_ISR), from IRAM: a timer task can
// be held up by Wi-Fi for longer than the gap to the next event.
static void IRAM_ATTR abort_timeout(void *arg) {
  sub_t *s = arg;
  // Should it still run late, after the next event of the same sub-sync has
  // been programmed, it is that event's deadline, not yet due: ending it now
  // would cut its packet off.
  int64_t late = esp_timer_get_time() - s->abort_at_us;
  if (late > (int64_t)s->st.late_max_us) {
    s->st.late_max_us = (uint32_t)late;
  }
  if (s->evt_open && late >= 0) {
    s->evt_open = false;
    *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
    s->st.timeouts++;
  }
  // When an alarm interrupt finds a task timer due as well as ours, esp_timer
  // (IDF 6.1, timer_alarm_handler()) drops the task timer's alarm and, having
  // run an ISR timer, leaves its task asleep: every task timer then stops
  // until a new one is armed ahead of the rest. Wi-Fi's own timers are among
  // them (a beacon timeout never ended, the badge left the network for good),
  // and so is mDNS (it stopped answering queries). Waking the task makes it
  // run what is due and set its alarm again.
  if (s_esp_timer_task) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_esp_timer_task, &woken);
    if (woken) {
      esp_timer_isr_dispatch_need_yield();
    }
  }
}

// On-air time of a PDU in us: preamble, AA, header, payload, MIC, CRC.
static uint32_t airtime_us(uint8_t phy, uint8_t len) {
  uint32_t bytes = (phy == 1 ? 2 : 1) + 4 + 2 + len + 4 + 3;
  return phy == 1 ? bytes * 4 : bytes * 8;
}

// Every event lld_sync programs passes here just before the exchange
// table gets it: set the sub-sync's channel for this event's subevent
// (CSA#2 by hand, the RX test format does not hop) and a timer to end the
// event if no packet does.
void __wrap_r_sch_prog_push(sch_prog_params_t *p) {
  // Events are set up ahead of time, while others still run. One of ours
  // whose deadline has passed and is still open (the abort timer is late)
  // would run into the next and stop the core on a scheduling error
  // (rwble.c assert): end it now.
  int64_t now_us = esp_timer_get_time();
  for (int i = 0; i < s_num_subs; i++) {
    // 2 ms past its deadline: its timer has failed it, not just raced it.
    if (s_sub[i].evt_open && now_us >= s_sub[i].abort_at_us + 2000) {
      s_sub[i].evt_open = false;
      *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
      s_sub[i].st.preempted++;
    }
  }
  sub_t *s =
      p->frm_cbk == (void *)r_lld_sync_frm_cbk ? sub_of(p->act_id) : NULL;
  const uint8_t *env = s && s->active ? lld_sync_env[s->act] : NULL;
  if (env) {
    uint16_t c16 = *(const uint16_t *)(env + SYNC_ENV_EVT_CNT);
    s->evt_cnt += (int16_t)(c16 - (uint16_t)s->evt_cnt);
    bis_chan_t st;
    uint8_t ch = bis_chan_first(&st, c16, s->chan_id, s_chm);
    for (uint8_t k = 0; k < s->subevent; k++) {
      ch = bis_chan_next(&st);
    }
    *em16(EM_CS + s->act * CS_SIZE + CS_HOPCNTL) = ch;
    // Keep the searching priority: a BIS event that loses the radio to
    // Wi-Fi is an audio frame gone, unlike a missed periodic report.
    if (s_high_priority &&
        (s->subevent < s_bn || s_cfg.num_bis == 1 || s_repeats_high)) {
      // One BIS: all of it (two short events per interval leave Wi-Fi room).
      // Two: first transmissions only, the repetitions are a backup and
      // leave Wi-Fi its beacons.
      ((uint8_t *)env)[SYNC_ENV_PTI_HIGH] = 1;
      r_lld_sync_scan_dynamic_pti_process((void *)env, 0);
    }
    p->frm_cbk = (void *)sub_frm_cbk;
    // Abort a little after the packet would have ended: the predicted
    // anchor plus its widening margin plus its air time.
    uint64_t now = r_rwip_time_get();
    int32_t to_anchor = hus_between((uint32_t)now, (int32_t)(now >> 32),
                                    *(const uint32_t *)(env + SYNC_ENV_ANCHOR),
                                    *(const int16_t *)(env + SYNC_ENV_FINE));
    int32_t lead = hus_between(p->time_hs, (int32_t)p->time_hus,
                               *(const uint32_t *)(env + SYNC_ENV_ANCHOR),
                               *(const int16_t *)(env + SYNC_ENV_FINE));
    int64_t at_us = (to_anchor + (lead > 0 ? lead : 0)) / 2 +
                    airtime_us(s_bi.phy, s_bi.max_pdu) + 100;
    if (at_us < 0) {
      at_us = 0;
    }
    int64_t now_us = esp_timer_get_time();
    s->start_us = now_us + hus_between((uint32_t)now, (int32_t)(now >> 32),
                                       p->time_hs, (int32_t)p->time_hus) /
                               2;
    s->abort_at_us = now_us + at_us;
    s->evt_open = true;
    esp_timer_stop(s->abort_timer);
    esp_timer_start_once(s->abort_timer, at_us);
  }
  __real_r_sch_prog_push(p);
}

// ---- API
// ---------------------------------------------------------------------

void bis_ctrl_init(TaskHandle_t consumer) {
  s_consumer = consumer;
  if (!s_esp_timer_task) {
    s_esp_timer_task = xTaskGetHandle("esp_timer");
  }
  if (!s_ring) {
    s_ring = heap_caps_calloc(RING_N, sizeof(bis_pdu_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
      s_ring = heap_caps_calloc(RING_N, sizeof(bis_pdu_t), MALLOC_CAP_8BIT);
    }
    ESP_ERROR_CHECK(s_ring ? ESP_OK : ESP_ERR_NO_MEM);
  }
  for (int i = 0; i < BIS_CTRL_MAX_SUBS; i++) {
    if (!s_sub[i].abort_timer) {
      const esp_timer_create_args_t a = {.callback = abort_timeout,
                                         .arg = &s_sub[i],
                                         .dispatch_method = ESP_TIMER_ISR,
                                         .name = "bis_abort"};
      ESP_ERROR_CHECK(esp_timer_create(&a, &s_sub[i].abort_timer));
    }
  }
}

bool bis_ctrl_arm(const bis_ctrl_cfg_t *cfg) {
  if (cfg->num_bis == 0 || cfg->num_bis > BIS_CTRL_MAX_BIS) {
    return false;
  }
  for (int i = 0; i < cfg->num_bis; i++) {
    if (cfg->bis[i] == 0 || cfg->bis[i] > 31) {
      return false;
    }
  }
  s_cfg = *cfg;
  s_unhealthy = false;
  s_stuck = false;
  s_started = false;
  s_ring_tail = s_ring_head;
  s_armed = true;
  return true;
}

void bis_ctrl_stop(void) {
  s_armed = false;
  for (int i = 0; i < s_num_subs; i++) {
    if (s_sub[i].active) {
      r_lld_sync_stop(s_sub[i].act);
    }
  }
  for (int t = 0; t < 100; t++) {
    bool any = false;
    for (int i = 0; i < s_num_subs; i++) {
      any |= s_sub[i].active;
    }
    if (!any) {
      break;
    }
    // A stop waits for the running event to end, and in the RX test
    // format only an abort ends it. Only ever while one of ours runs: the
    // bit would end any other activity's event as well.
    int64_t now_us = esp_timer_get_time();
    for (int i = 0; i < s_num_subs; i++) {
      if (s_sub[i].evt_open && now_us >= s_sub[i].start_us) {
        *RWBLECNTL |= RWBLECNTL_RFTEST_ABORT;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1);
  }
  s_stuck = false;
  for (int i = 0; i < s_num_subs; i++) {
    esp_timer_stop(s_sub[i].abort_timer);
    s_sub[i].evt_open = false;
    if (s_sub[i].active) {
      ESP_LOGW(TAG, "sub-sync on act %u did not stop", s_sub[i].act);
      s_stuck = true;
    }
  }
  *RWBLECNTL &= ~RWBLECNTL_RFTEST_ABORT;
  s_started = false;
}

void bis_ctrl_set_high_priority(bool high) {
  s_high_priority = high;
}

void bis_ctrl_set_repeats_high(bool high) {
  s_repeats_high = high;
}

bool bis_ctrl_take_stuck(void) {
  bool stuck = s_stuck;
  s_stuck = false;
  return stuck;
}

bool bis_ctrl_healthy(void) {
  return !s_unhealthy;
}

bool bis_ctrl_started(void) {
  return s_started;
}

bool bis_ctrl_pop(bis_pdu_t *out) {
  uint32_t tail = s_ring_tail;
  if (tail == s_ring_head) {
    return false;
  }
  *out = s_ring[tail % RING_N];
  s_ring_tail = tail + 1;
  return true;
}

bool bis_ctrl_biginfo(biginfo_t *bi, uint32_t *count) {
  *count = s_bi_count;
  if (!s_bi_count) {
    return false;
  }
  *bi = s_bi;
  return true;
}

void bis_ctrl_stats(bis_ctrl_stats_t *st) {
  *st = s_stats;
  st->num_subs = s_num_subs;
  for (int i = 0; i < s_num_subs; i++) {
    st->sub[i] = s_sub[i].st;
  }
}
