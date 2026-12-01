#include "bis_sink.h"

#include <string.h>

#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hci.h"
#include "bis_crypt.h"
#include "lc3.h"
#include "playout.h"
#include "sdu.h"

static const char *TAG = "bis_sink";

#define OP_RESET                    HCI_OP(0x03, 0x003)
#define OP_SET_EVENT_MASK           HCI_OP(0x03, 0x001)
#define OP_LE_SET_EVENT_MASK        HCI_OP(0x08, 0x001)
#define OP_LE_SET_EXT_SCAN_PARAMS   HCI_OP(0x08, 0x041)
#define OP_LE_SET_EXT_SCAN_ENABLE   HCI_OP(0x08, 0x042)
#define OP_LE_PA_CREATE_SYNC        HCI_OP(0x08, 0x044)
#define OP_LE_PA_CREATE_SYNC_CANCEL HCI_OP(0x08, 0x045)
#define OP_LE_PA_TERMINATE_SYNC     HCI_OP(0x08, 0x046)

#define MAX_SOURCES   16
#define SOURCE_TTL_US (30 * 1000000LL)
// How long a scan collects before the strongest source is picked.
#define PICK_AFTER_US   (1500 * 1000LL)
#define SYNC_TIMEOUT_US (6 * 1000000LL)
#define WAIT_TIMEOUT_US (5 * 1000000LL)
// Streaming with no PDU for this long: restart the sub-syncs.
#define SILENCE_US (1000 * 1000LL)

#define MAX_CH      2
#define FRAME_MAX   480 // 10 ms at 48 kHz
#define BLOCKS_MAX  2
#define QUEUE_DEPTH 4

// ---- shared state -----------------------------------------------------------

static bis_sink_config_t s_cfg;
static TaskHandle_t s_task;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static volatile bis_sink_state_t s_state;
static volatile int32_t s_want_id = -2; // -2 = stopped, -1 = any
static volatile bool s_want_scan;
static volatile bool s_cmd;

static bis_sink_source_t s_sources[MAX_SOURCES];
static int s_num_sources;
static bool s_scanning;
static bool s_scan_dense;
static volatile int64_t s_last_adv_us; // last extended advertising report

// Periodic sync, from HCI events.
static volatile int s_sync_status = -1;
static volatile int s_sync_handle = -1;
static volatile bool s_sync_lost;
static base_t s_base;
static volatile bool s_have_base;

static bis_sink_status_t s_st;
// Radio budget (bis_sink_set_tuning): repetitions to listen to per BIS
// (0: 2 for one BIS, 1 for two), and periodic train events to skip.
static uint8_t s_copies;
static uint16_t s_pa_skip;
static uint8_t s_code[16];
static volatile bool s_have_code;
static volatile bool s_code_changed;

// ---- decoding ---------------------------------------------------------------

typedef struct {
  int16_t pcm[BLOCKS_MAX * FRAME_MAX * MAX_CH];
  uint64_t sdu;
  int samples; // per channel
} frame_t;

typedef struct {
  sdu_asm_t sdu;
  base_bis_t cfg;
  lc3_decoder_t dec[MAX_CH];
  void *dec_mem[MAX_CH];
  frame_t q[QUEUE_DEPTH]; // two-BIS stereo: frames waiting for the other
  bis_crypt_t crypt;      // encrypted BIGs only
  playout_t po;           // when each SDU is due, to conceal on time
  int q_n;
} slot_t;

static slot_t *s_slot;  // BIS_CTRL_MAX_BIS of them, ~32 KB: PSRAM if any
static frame_t *s_mono; // the frame of a one-BIS stream
static uint8_t s_num_slots;
static uint32_t s_rate;     // the stream's
static uint32_t s_out_rate; // decoded at: 48 kHz where LC3 can upsample
static int s_frame_samples; // per frame, at s_out_rate
static int16_t *s_out;      // interleaved stereo for the callback
static uint32_t s_payload32[BIS_CTRL_MAX_BIS];
static bool s_encrypted;
static uint64_t s_count_base; // bisPayloadCount at the start, for its top bits
static uint32_t s_mic_run;    // MIC failures in a row
static int64_t s_last_pdu_us;
static uint64_t s_decode_us_sum;

// BIGInfos counted when WAITING began: it acts on a newer one only, so a
// BIG that has ended or changed is not started from what it last said.
static uint32_t s_bi_mark;
// Starts in a row whose sub-syncs died within DEAD_START_US: a BIG that is
// announced but not on air where its BIGInfo says (a stray PDU can still
// land in one of them). Each waits longer, and never on the BIGInfo
// counter that the last one used (a source whose BIG has stopped can keep
// repeating it).
static uint32_t s_dead_starts;
static uint64_t s_dead_count;
static int64_t s_t_start;
#define DEAD_BACKOFF_MAX_US (5 * 1000000LL)
#define DEAD_START_US       (1000 * 1000LL)

static bool s_rescanned; // the scan was restarted once in this SCANNING

static void set_state(bis_sink_state_t st) {
  if (st == BIS_SINK_OFF) {
    s_dead_starts = 0;
  }
  if (st == BIS_SINK_SCANNING) {
    s_rescanned = false;
  }
  if (st == BIS_SINK_WAITING) {
    // Likewise the BASE: the next periodic report brings the current one.
    biginfo_t bi;
    bis_ctrl_biginfo(&bi, &s_bi_mark);
    s_have_base = false;
  }
  if (s_state == st) {
    return;
  }
  s_state = st;
  ESP_LOGI(TAG, "%s", bis_sink_state_name(st));
  if (s_cfg.state) {
    s_cfg.state(s_cfg.ctx, st);
  }
}

static void *alloc(size_t n) {
  void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(1, n, MALLOC_CAP_8BIT);
}

static void decoders_free(void) {
  for (int s = 0; s < BIS_CTRL_MAX_BIS; s++) {
    bis_crypt_free(&s_slot[s].crypt);
    for (int c = 0; c < MAX_CH; c++) {
      free(s_slot[s].dec_mem[c]);
      s_slot[s].dec_mem[c] = NULL;
      s_slot[s].dec[c] = NULL;
    }
  }
  s_num_slots = 0;
}

static bool decoders_setup(const base_bis_t *bis, int n, const biginfo_t *bi) {
  decoders_free();
  if (!s_out) {
    s_out = alloc(sizeof(int16_t) * 2 * BLOCKS_MAX * FRAME_MAX);
    if (!s_out) {
      return false;
    }
  }
  s_rate = bis[0].sample_rate;
  // liblc3 decodes to any LC3 rate at or above the stream's; the 8..48 kHz
  // family all go to 48 kHz so the output clock never has to move. 44.1 kHz
  // stays as it is: its spectrum does not map onto a 48 kHz frame.
  s_out_rate = s_rate == 44100 ? s_rate : 48000;
  s_frame_samples = lc3_frame_samples(bis[0].frame_us, (int)s_out_rate);
  if (s_frame_samples <= 0 || s_frame_samples > FRAME_MAX) {
    ESP_LOGE(TAG, "unsupported LC3 %lu Hz / %u us", (unsigned long)s_rate,
             bis[0].frame_us);
    return false;
  }
  for (int s = 0; s < n; s++) {
    slot_t *sl = &s_slot[s];
    memset(sl->q, 0, sizeof(sl->q));
    sl->q_n = 0;
    sl->cfg = bis[s];
    if (sl->cfg.channels > MAX_CH || sl->cfg.blocks > BLOCKS_MAX ||
        sl->cfg.sample_rate != s_rate || sl->cfg.frame_us != bis[0].frame_us) {
      ESP_LOGE(TAG, "unsupported BIS %u layout", sl->cfg.index);
      return false;
    }
    uint32_t pps = 1, spp = 1000;
    if (bi->framed) {
      spp = (uint32_t)((uint64_t)bi->iso_interval * 1250 * 1000 /
                       ((uint64_t)bi->bn * bi->sdu_interval_us));
    } else if (bi->sdu_interval_us) {
      pps = (uint32_t)((uint64_t)bi->bn * bi->sdu_interval_us /
                       ((uint64_t)bi->iso_interval * 1250));
    }
    sdu_asm_init(&sl->sdu, bi->framed, pps, spp);
    // An SDU later than this past its time is concealed instead; the
    // output's buffer covers it.
    uint32_t sdu_us = bi->sdu_interval_us
                          ? bi->sdu_interval_us
                          : (uint32_t)sl->cfg.frame_us * sl->cfg.blocks;
    playout_init(&sl->po, sdu_us, 25000);
    for (int c = 0; c < sl->cfg.channels; c++) {
      unsigned sz = lc3_decoder_size(sl->cfg.frame_us, (int)s_out_rate);
      sl->dec_mem[c] = alloc(sz);
      if (!sl->dec_mem[c]) {
        return false;
      }
      sl->dec[c] = lc3_setup_decoder(sl->cfg.frame_us, (int)s_rate,
                                     (int)s_out_rate, sl->dec_mem[c]);
    }
  }
  s_num_slots = n;
  return true;
}

// Decodes one SDU of a slot (NULL: conceal one) into f, planar per channel
// at stride MAX_CH.
static void decode_sdu(slot_t *sl, const uint8_t *sdu, size_t len, frame_t *f) {
  int64_t t0 = esp_timer_get_time();
  uint8_t ch = sl->cfg.channels;
  uint16_t oct = sl->cfg.octets;
  size_t need = (size_t)sl->cfg.blocks * ch * oct;
  if (sdu && (oct == 0 || len < need)) {
    sdu = NULL; // not what the BASE promised: conceal instead
  }
  for (int b = 0; b < sl->cfg.blocks; b++) {
    for (int c = 0; c < ch; c++) {
      const uint8_t *in = sdu ? sdu + ((size_t)b * ch + c) * oct : NULL;
      lc3_decode(sl->dec[c], in, in ? oct : 0, LC3_PCM_FORMAT_S16,
                 &f->pcm[(size_t)b * s_frame_samples * MAX_CH + c], MAX_CH);
    }
    if (ch == 1) {
      int16_t *p = &f->pcm[(size_t)b * s_frame_samples * MAX_CH];
      for (int i = 0; i < s_frame_samples; i++) {
        p[i * MAX_CH + 1] = p[i * MAX_CH];
      }
    }
  }
  f->samples = sl->cfg.blocks * s_frame_samples;
  uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
  if (us > s_st.decode_us_max) {
    s_st.decode_us_max = us;
  }
  s_decode_us_sum += us;
  s_st.sdus++;
  s_st.decode_us_avg = (uint32_t)(s_decode_us_sum / s_st.sdus);
}

static void emit(const int16_t *pcm, int samples) {
  if (s_cfg.pcm) {
    s_cfg.pcm(s_cfg.ctx, pcm, samples, s_out_rate);
  }
}

// Two BISes (left and right): pair up frames of the same SDU index; a side
// that falls QUEUE_DEPTH behind is filled from the other.
static void emit_pairs(void) {
  slot_t *l = &s_slot[0], *r = &s_slot[1];
  while (l->q_n && r->q_n) {
    frame_t *a = &l->q[0], *b = &r->q[0];
    if (a->sdu != b->sdu) {
      slot_t *older = a->sdu < b->sdu ? l : r;
      memmove(older->q, older->q + 1, sizeof(frame_t) * --older->q_n);
      continue;
    }
    for (int i = 0; i < a->samples; i++) {
      s_out[2 * i] = a->pcm[i * MAX_CH];
      s_out[2 * i + 1] = b->pcm[i * MAX_CH];
    }
    emit(s_out, a->samples);
    memmove(l->q, l->q + 1, sizeof(frame_t) * --l->q_n);
    memmove(r->q, r->q + 1, sizeof(frame_t) * --r->q_n);
  }
  for (int s = 0; s < 2; s++) {
    slot_t *sl = &s_slot[s];
    while (sl->q_n >= QUEUE_DEPTH) {
      frame_t *a = &sl->q[0];
      for (int i = 0; i < a->samples; i++) {
        s_out[2 * i] = s_out[2 * i + 1] = a->pcm[i * MAX_CH];
      }
      emit(s_out, a->samples);
      memmove(sl->q, sl->q + 1, sizeof(frame_t) * --sl->q_n);
    }
  }
}

// One frame of a slot: its SDU index orders the two halves of a two-BIS
// stereo pair (which arrive a BIS_Spacing apart and may start an event
// apart); NULL data conceals one.
static void on_frame(slot_t *sl, const uint8_t *sdu, size_t len, uint64_t idx) {
  if (s_num_slots == 1) {
    decode_sdu(sl, sdu, len, s_mono);
    emit(s_mono->pcm, s_mono->samples);
    return;
  }
  if (sl->q_n >= QUEUE_DEPTH) {
    memmove(sl->q, sl->q + 1, sizeof(frame_t) * --sl->q_n);
  }
  frame_t *f = &sl->q[sl->q_n++];
  decode_sdu(sl, sdu, len, f);
  f->sdu = idx;
  emit_pairs();
}

static void on_sdu(void *ctx, const uint8_t *sdu, size_t len,
                   uint32_t lost_before) {
  slot_t *sl = ctx;
  s_st.trace[(s_st.trace_n - 1) % 16].lost = (int32_t)lost_before;
  uint64_t idx = sl->sdu.delivered_sdus - 1;
  s_st.last_sdu[sl - s_slot] = idx;
  // Gaps are the playout's business: it may have concealed them already.
  int32_t gap = playout_arrive(&sl->po, idx, esp_timer_get_time());
  if (gap < 0) {
    s_st.late++; // its slot was concealed already
    return;
  }
  for (int32_t i = gap; i > 0; i--) {
    on_frame(sl, NULL, 0, idx - i);
    s_st.lost++;
  }
  on_frame(sl, sdu, len, idx);
}

static void process_pdus(void) {
  bis_pdu_t pdu;
  while (bis_ctrl_pop(&pdu)) {
    if (pdu.slot >= s_num_slots) {
      continue;
    }
    s_last_pdu_us = esp_timer_get_time();
    s_st.last_hdr = pdu.hdr;
    s_st.last_payload[pdu.slot] = pdu.payload;
    s_st.trace[s_st.trace_n % 16].slot = pdu.slot;
    s_st.trace[s_st.trace_n % 16].payload = pdu.payload;
    s_st.trace[s_st.trace_n % 16].hdr = pdu.hdr;
    s_st.trace[s_st.trace_n % 16].len = pdu.len;
    s_st.trace[s_st.trace_n % 16].lost = -1;
    s_st.trace_n++;
    if (pdu.hdr & 0x20) {
      continue; // CSTF: a control subevent PDU, not audio
    }
    if ((pdu.hdr & 3) == LLID_UNFRAMED_CONT && pdu.len == 0) {
      s_st.empty++; // concealed too, but not lost on the air
    }
    slot_t *sl = &s_slot[pdu.slot];
    if (s_encrypted && pdu.len) {
      // The ring has the low 32 bits of the 39-bit counter; the rest comes
      // from where the stream started.
      uint64_t count = (s_count_base & ~0xFFFFFFFFULL) | pdu.payload;
      if (count + 0x80000000ULL < s_count_base) {
        count += 0x100000000ULL;
      }
      int n = bis_crypt_decrypt(&sl->crypt, count, pdu.hdr, pdu.data, pdu.len);
      if (n < 0) {
        s_st.mic_failures++;
        if (++s_mic_run >= 100 && !s_st.bad_code) {
          s_st.bad_code = true;
          ESP_LOGW(TAG, "Broadcast_Code does not decrypt this broadcast");
        }
        continue; // concealed as a lost PDU
      }
      s_mic_run = 0;
      s_st.bad_code = false;
      pdu.len = (uint8_t)n;
    }
    sdu_asm_pdu(&sl->sdu, pdu.payload, pdu.hdr & 3, pdu.data, pdu.len, on_sdu,
                sl);
    s_payload32[pdu.slot] = pdu.payload;
  }
}

// ---- HCI
// ----------------------------------------------------------------------

static void source_seen(const uint8_t *e, const uint8_t *ad, size_t ad_len) {
  uint32_t id;
  if (!base_broadcast_id(ad, ad_len, &id)) {
    return;
  }
  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL(&s_lock);
  bis_sink_source_t *src = NULL;
  for (int i = 0; i < s_num_sources; i++) {
    if (!memcmp(s_sources[i].addr, e + 3, 6) && s_sources[i].sid == e[11]) {
      src = &s_sources[i];
      break;
    }
  }
  if (!src) {
    if (s_num_sources < MAX_SOURCES) {
      src = &s_sources[s_num_sources++];
    } else {
      src = &s_sources[0];
      for (int i = 1; i < MAX_SOURCES; i++) {
        if (s_sources[i].last_seen_us < src->last_seen_us) {
          src = &s_sources[i];
        }
      }
    }
    memset(src, 0, sizeof(*src));
    memcpy(src->addr, e + 3, 6);
    src->sid = e[11];
  }
  src->addr_type = e[2];
  src->broadcast_id = id;
  src->rssi = (int8_t)e[13];
  src->last_seen_us = now;
  char name[33];
  if (base_broadcast_name(ad, ad_len, name, sizeof(name))) {
    memcpy(src->name, name, sizeof(name));
  }
  portEXIT_CRITICAL(&s_lock);
}

static void on_ext_adv_report(const uint8_t *p, size_t len) {
  if (len < 1) {
    return;
  }
  s_last_adv_us = esp_timer_get_time();
  uint8_t n = p[0];
  size_t off = 1;
  for (int r = 0; r < n && off + 24 <= len; r++) {
    const uint8_t *e = p + off;
    uint8_t dlen = e[23];
    if (off + 24 + dlen > len) {
      break;
    }
    off += 24 + dlen;
    source_seen(e, e + 24, dlen);
  }
}

static uint8_t s_pa_buf[256];
static size_t s_pa_len;

static void on_le_meta(uint8_t sub, const uint8_t *p, size_t len) {
  switch (sub) {
  case 0x0D:
    on_ext_adv_report(p, len);
    break;
  case 0x0E: // Periodic Advertising Sync Established
    if (len >= 3) {
      if (p[0] == 0) {
        s_sync_handle = p[1] | (p[2] << 8);
      }
      s_sync_status = p[0];
    }
    break;
  case 0x0F: // Periodic Advertising Report
    if (len >= 7) {
      uint8_t status = p[5], dlen = p[6];
      if (7 + dlen > len) {
        break;
      }
      if (s_pa_len + dlen <= sizeof(s_pa_buf)) {
        memcpy(s_pa_buf + s_pa_len, p + 7, dlen);
        s_pa_len += dlen;
      }
      if (status == 1) {
        break; // more to come
      }
      base_t b;
      if (status == 0 && base_find(s_pa_buf, s_pa_len, &b)) {
        portENTER_CRITICAL(&s_lock);
        s_base = b;
        s_have_base = true;
        portEXIT_CRITICAL(&s_lock);
      }
      s_pa_len = 0;
    }
    break;
  case 0x10: // Periodic Advertising Sync Lost
    s_sync_lost = true;
    break;
  default:
    break;
  }
}

static void controller_reset(void) {
  hci_cmd(OP_RESET, NULL, 0, NULL, 0, NULL);
  uint8_t mask[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20};
  hci_cmd(OP_SET_EVENT_MASK, mask, 8, NULL, 0, NULL);
  uint8_t le_mask[8] = {0xFF, 0xFF, 0x0F, 0x00, 0, 0, 0, 0};
  hci_cmd(OP_LE_SET_EVENT_MASK, le_mask, 8, NULL, 0, NULL);
}

// Looking for a broadcast, the scan takes 30 ms of every 300: a source
// advertising every 100 ms is still heard about once a second, and the radio
// is free (or asleep, on a battery) the rest of the time. Catching a chosen
// train's AUX_ADV_IND while syncing needs the denser 30 ms of 60.
static void scan_set(bool on, bool dense) {
  if (on == s_scanning && (!on || dense == s_scan_dense)) {
    return;
  }
  uint8_t e[6] = {0, 0, 0, 0, 0, 0};
  if (on && s_scanning) {
    hci_cmd(OP_LE_SET_EXT_SCAN_ENABLE, e, sizeof(e), NULL, 0, NULL);
  }
  if (on) {
    // Own address public, accept all, 1M only; passive.
    uint16_t interval = dense ? 0x60 : 0x1E0;
    uint8_t p[] = {0x00,
                   0x00,
                   0x01,
                   0x00,
                   0x30,
                   0x00,
                   (uint8_t)interval,
                   (uint8_t)(interval >> 8)};
    hci_cmd(OP_LE_SET_EXT_SCAN_PARAMS, p, sizeof(p), NULL, 0, NULL);
  }
  e[0] = on;
  hci_cmd(OP_LE_SET_EXT_SCAN_ENABLE, e, sizeof(e), NULL, 0, NULL);
  s_scanning = on;
  s_scan_dense = dense;
}

static void scan_enable(bool on) {
  scan_set(on, false);
}

static bool pick_source(bis_sink_source_t *out) {
  int64_t now = esp_timer_get_time();
  bool found = false;
  portENTER_CRITICAL(&s_lock);
  for (int i = 0; i < s_num_sources; i++) {
    bis_sink_source_t *s = &s_sources[i];
    if (now - s->last_seen_us > 3 * 1000000LL) {
      continue;
    }
    if (s_want_id >= 0 && s->broadcast_id != (uint32_t)s_want_id) {
      continue;
    }
    if (!found || s->rssi > out->rssi) {
      *out = *s;
      found = true;
    }
  }
  portEXIT_CRITICAL(&s_lock);
  return found;
}

static bool sync_create(const bis_sink_source_t *src) {
  uint8_t p[14] = {0};
  p[1] = src->sid;
  p[2] = src->addr_type;
  memcpy(p + 3, src->addr, 6);
  // Only BIGInfo updates and the end of the BIG come from the train, so most
  // of its events can go to Wi-Fi.
  p[9] = s_pa_skip & 0xFF;
  p[10] = s_pa_skip >> 8;
  p[11] = 0xF4; // sync timeout 5 s (10 ms units)
  p[12] = 0x01;
  s_sync_status = -1;
  s_sync_handle = -1;
  s_sync_lost = false;
  s_have_base = false;
  s_pa_len = 0;
  return hci_cmd(OP_LE_PA_CREATE_SYNC, p, sizeof(p), NULL, 0, NULL) == 0;
}

static void sync_terminate(void) {
  if (s_sync_handle >= 0) {
    uint8_t h[2] = {s_sync_handle & 0xFF, s_sync_handle >> 8};
    hci_cmd(OP_LE_PA_TERMINATE_SYNC, h, 2, NULL, 0, NULL);
  } else if (s_state == BIS_SINK_SYNCING) {
    hci_cmd(OP_LE_PA_CREATE_SYNC_CANCEL, NULL, 0, NULL, 0, NULL);
  }
  s_sync_handle = -1;
}

// ---- the task
// -----------------------------------------------------------------

// Which BISes to take: one that carries left and right, or one left and
// one right, or else the first.
static int choose_bis(const base_t *b, base_bis_t *out) {
  const uint32_t left = 0x1, right = 0x2;
  for (int i = 0; i < b->num_bis; i++) {
    if ((b->bis[i].allocation & (left | right)) == (left | right)) {
      out[0] = b->bis[i];
      return 1;
    }
  }
  int l = -1, r = -1;
  for (int i = 0; i < b->num_bis; i++) {
    if (l < 0 && (b->bis[i].allocation & left)) {
      l = i;
    } else if (r < 0 && (b->bis[i].allocation & right)) {
      r = i;
    }
  }
  if (l >= 0 && r >= 0) {
    out[0] = b->bis[l];
    out[1] = b->bis[r];
    return 2;
  }
  out[0] = b->bis[0];
  return 1;
}

static void stop_all(void) {
  if (bis_ctrl_started() || s_state == BIS_SINK_STREAMING) {
    bis_ctrl_stop();
  }
  sync_terminate();
  scan_enable(false);
  decoders_free();
}

static bool start_streaming(void) {
  base_t b;
  portENTER_CRITICAL(&s_lock);
  b = s_base;
  portEXIT_CRITICAL(&s_lock);
  biginfo_t bi;
  uint32_t n;
  if (!bis_ctrl_biginfo(&bi, &n)) {
    return false;
  }
  base_bis_t pick[BIS_CTRL_MAX_BIS];
  int np = choose_bis(&b, pick);
  if (!decoders_setup(pick, np, &bi)) {
    return false;
  }
  uint8_t copies = s_copies ? s_copies : (np > 1 ? 1 : 2);
  bis_ctrl_cfg_t cfg = {
      .num_bis = np, .copies = copies, .encrypted = bi.encrypted};
  s_encrypted = bi.encrypted;
  s_count_base = bi.payload_count;
  s_mic_run = 0;
  if (bi.encrypted) {
    uint8_t gsk[16];
    if (!bis_crypt_gsk(s_code, bi.gskd, gsk)) {
      return false;
    }
    for (int i = 0; i < np; i++) {
      uint32_t aa = bis_access_address(bi.seed_aa, pick[i].index);
      if (!bis_crypt_setup(&s_slot[i].crypt, gsk, bi.giv, aa)) {
        return false;
      }
    }
  }
  for (int i = 0; i < np; i++) {
    cfg.bis[i] = pick[i].index;
  }
  s_st.base = b;
  s_st.num_bis = np;
  if (np > 1) {
    ESP_LOGI(TAG, "BIS %u+%u: LC3 %lu Hz %u us, %u octets", pick[0].index,
             pick[1].index, (unsigned long)pick[0].sample_rate,
             pick[0].frame_us, pick[0].octets);
  } else {
    ESP_LOGI(TAG, "BIS %u: LC3 %lu Hz %u us, %u octets x %u ch", pick[0].index,
             (unsigned long)pick[0].sample_rate, pick[0].frame_us,
             pick[0].octets, pick[0].channels);
  }
  s_last_pdu_us = esp_timer_get_time();
  return bis_ctrl_arm(&cfg);
}

// A controller that stops answering HCI commands: stop what we run in it
// and reset it; if even the reset gets no answer, only a restart helps.
static bool controller_check(uint32_t *seen_timeouts) {
  uint32_t t = hci_timeouts();
  bool stuck = !bis_ctrl_started() && bis_ctrl_take_stuck();
  if (!stuck && t - *seen_timeouts < 2) {
    return false;
  }
  if (stuck) {
    ESP_LOGW(TAG, "sub-syncs did not stop; resetting the controller");
  } else {
    ESP_LOGE(TAG, "controller not answering (%lu HCI timeouts); resetting it",
             (unsigned long)(t - *seen_timeouts));
  }
  if (bis_ctrl_started()) {
    bis_ctrl_stop();
  }
  controller_reset();
  s_scanning = false;
  s_sync_handle = -1;
  s_st.controller_resets++;
  if (hci_timeouts() - t >= 2) {
    ESP_LOGE(TAG, "controller reset got no answer: restarting");
    esp_restart();
  }
  *seen_timeouts = hci_timeouts();
  return true;
}

static void sink_task(void *arg) {
  int64_t t_state = 0;
  uint32_t seen_timeouts = hci_timeouts();
  int64_t t_check = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20) ? pdMS_TO_TICKS(20) : 1);
    int64_t now = esp_timer_get_time();
    if (now - t_check > 2000000) {
      t_check = now;
      if (controller_check(&seen_timeouts)) {
        decoders_free();
        if (s_want_id != -2 || s_want_scan) {
          scan_enable(true);
          set_state(BIS_SINK_SCANNING);
        } else {
          set_state(BIS_SINK_OFF);
        }
        t_state = now;
        continue;
      }
      // One timeout alone is forgiven, but remembered for one more check:
      // it takes two within ~4 s to count as a controller gone silent.
      uint32_t t = hci_timeouts();
      seen_timeouts = t != seen_timeouts ? t - 1 : t;
    }
    if (s_cmd) {
      s_cmd = false;
      stop_all();
      if (s_want_id == -2 && !s_want_scan) {
        set_state(BIS_SINK_OFF);
        continue;
      }
      scan_enable(true);
      set_state(BIS_SINK_SCANNING);
      t_state = now;
    }
    switch (s_state) {
    case BIS_SINK_OFF:
      break;
    case BIS_SINK_SCANNING: {
      // Nothing heard at all: the scan is not running whatever we think
      // (a command that timed out), so start it again, and reset the
      // controller if even that brings nothing.
      int64_t quiet = now - (s_last_adv_us > t_state ? s_last_adv_us : t_state);
      // A sparse scan hears fewer reports, so the quiet limits allow for it.
      if (quiet > 30000000) {
        ESP_LOGW(TAG, "scan hears nothing: resetting the controller");
        controller_reset();
        s_st.controller_resets++;
        s_scanning = false;
        scan_enable(true);
        t_state = now;
      } else if (quiet > 10000000 && s_scanning && !s_rescanned) {
        ESP_LOGW(TAG, "scan hears nothing: restarting it");
        s_scanning = false;
        scan_enable(true);
        s_rescanned = true;
      }
      if (s_want_id == -2) {
        break; // scan only
      }
      bis_sink_source_t src;
      if (now - t_state > PICK_AFTER_US && pick_source(&src)) {
        scan_enable(false);
        s_st.source = src;
        // The controller needs a scan running to catch the train's
        // AUX_ADV_IND; it is stopped again once synced.
        if (sync_create(&src)) {
          scan_set(true, true);
          set_state(BIS_SINK_SYNCING);
        }
        t_state = now;
      }
      break;
    }
    case BIS_SINK_SYNCING:
      if (s_sync_status == 0) {
        scan_enable(false);
        set_state(BIS_SINK_WAITING);
        t_state = now;
      } else if (s_sync_status > 0 || now - t_state > SYNC_TIMEOUT_US) {
        ESP_LOGW(TAG, "sync failed (%d)", s_sync_status);
        sync_terminate();
        set_state(BIS_SINK_SCANNING);
        t_state = now;
      }
      break;
    case BIS_SINK_WAITING: {
      biginfo_t bi;
      uint32_t n;
      if (s_sync_lost) {
        s_st.resyncs++;
        sync_terminate();
        scan_enable(true);
        set_state(BIS_SINK_SCANNING);
        t_state = now;
      } else if (s_have_base && bis_ctrl_biginfo(&bi, &n) && n != s_bi_mark) {
        if (s_dead_starts) {
          int64_t backoff = 100000LL << (s_dead_starts < 6 ? s_dead_starts : 6);
          if (backoff > DEAD_BACKOFF_MAX_US) {
            backoff = DEAD_BACKOFF_MAX_US;
          }
          if (now - t_state < backoff) {
            break;
          }
          if (bi.payload_count == s_dead_count) {
            s_bi_mark = n; // the same, stale BIGInfo: wait for another
            break;
          }
        }
        s_st.biginfo = bi;
        s_st.have_biginfo = true;
        s_st.need_code = bi.encrypted && !s_have_code;
        if (s_st.need_code) {
          // Stays synced to the train, so a code set later starts it.
          if (now - t_state > WAIT_TIMEOUT_US) {
            ESP_LOGW(TAG, "broadcast is encrypted; no Broadcast_Code");
            t_state = now;
          }
          s_bi_mark = n - 1; // keep looking at the latest
          break;
        }
        if (start_streaming()) {
          set_state(BIS_SINK_STREAMING);
          s_t_start = now;
          s_dead_count = bi.payload_count;
        }
        t_state = now;
      } else if (now - t_state > WAIT_TIMEOUT_US) {
        ESP_LOGW(TAG, "no BASE/BIGInfo (base %d)", s_have_base);
        sync_terminate();
        scan_enable(true);
        set_state(BIS_SINK_SCANNING);
        t_state = now;
      }
      break;
    }
    case BIS_SINK_STREAMING:
      // SDUs that have not come by their time are concealed now, so the
      // output keeps flowing through a run of empty or lost PDUs.
      for (int i = 0; i < s_num_slots; i++) {
        slot_t *sl = &s_slot[i];
        uint32_t n = playout_overdue(&sl->po, now);
        for (uint32_t k = n; k > 0; k--) {
          on_frame(sl, NULL, 0, sl->po.next_idx - k);
          s_st.lost++;
        }
      }
      if (s_code_changed && s_encrypted) {
        // Start over with the new key.
        s_code_changed = false;
        s_st.bad_code = false;
        bis_ctrl_stop();
        set_state(BIS_SINK_WAITING);
        t_state = now;
        break;
      }
      s_code_changed = false;
      process_pdus();
      if (now - s_t_start >= DEAD_START_US && bis_ctrl_healthy()) {
        s_dead_starts = 0; // it has held
      }
      if (s_sync_lost) {
        ESP_LOGW(TAG, "periodic sync lost");
        s_st.resyncs++;
        bis_ctrl_stop();
        sync_terminate();
        decoders_free();
        scan_enable(true);
        set_state(BIS_SINK_SCANNING);
        t_state = now;
      } else if (!bis_ctrl_started() && now - t_state > 3 * SILENCE_US) {
        // Armed, but no AUX_SYNC_IND has carried a BIGInfo since: the BIG
        // has gone while its train runs on.
        ESP_LOGW(TAG, "no BIGInfo on the train any more");
        s_st.restarts++;
        bis_ctrl_stop();
        set_state(BIS_SINK_WAITING);
        t_state = now;
      } else if (!bis_ctrl_healthy() ||
                 (bis_ctrl_started() && now - s_last_pdu_us > SILENCE_US)) {
        bool dead = now - s_t_start < DEAD_START_US;
        s_dead_starts = dead ? s_dead_starts + 1 : 0;
        if (!dead || s_dead_starts == 1 || s_dead_starts % 16 == 0) {
          ESP_LOGW(TAG, "restarting sub-syncs (%s)%s",
                   bis_ctrl_healthy() ? "silence" : "sync timeout",
                   dead ? ": died at once" : "");
        }
        s_st.restarts++;
        bis_ctrl_stop();
        set_state(BIS_SINK_WAITING);
        t_state = now;
      }
      break;
    }
  }
}

// ---- API
// ------------------------------------------------------------------------

esp_err_t bis_sink_init(const bis_sink_config_t *cfg) {
  s_cfg = *cfg;
  s_slot = alloc(sizeof(slot_t) * BIS_CTRL_MAX_BIS);
  s_mono = alloc(sizeof(frame_t));
  if (!s_slot || !s_mono) {
    return ESP_ERR_NO_MEM;
  }
  size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  esp_bt_controller_config_t bt = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  esp_err_t err = esp_bt_controller_init(&bt);
  if (err == ESP_OK) {
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "controller: %s", esp_err_to_name(err));
    return err;
  }
  if (hci_init(on_le_meta) != 0) {
    return ESP_FAIL;
  }
  controller_reset();
  ESP_LOGI(TAG, "controller + HCI: %u bytes of internal RAM",
           (unsigned)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
  if (xTaskCreatePinnedToCore(sink_task, "bis_sink", 6144, NULL, 12, &s_task,
                              1) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  bis_ctrl_init(s_task);
  return ESP_OK;
}

void bis_sink_play(int32_t broadcast_id) {
  s_want_id = broadcast_id < 0 ? -1 : broadcast_id;
  s_want_scan = false;
  s_cmd = true;
  xTaskNotifyGive(s_task);
}

void bis_sink_scan(void) {
  s_want_id = -2;
  s_want_scan = true;
  s_cmd = true;
  xTaskNotifyGive(s_task);
}

void bis_sink_stop(void) {
  s_want_id = -2;
  s_want_scan = false;
  s_cmd = true;
  xTaskNotifyGive(s_task);
}

int bis_sink_sources(bis_sink_source_t *out, int max) {
  int64_t now = esp_timer_get_time();
  int n = 0;
  portENTER_CRITICAL(&s_lock);
  for (int i = 0; i < s_num_sources && n < max; i++) {
    if (now - s_sources[i].last_seen_us < SOURCE_TTL_US) {
      out[n++] = s_sources[i];
    }
  }
  portEXIT_CRITICAL(&s_lock);
  return n;
}

void bis_sink_status(bis_sink_status_t *st) {
  bis_ctrl_stats(&s_st.ctrl);
  s_st.hci_dropped = hci_dropped();
  s_st.hci_timeouts = hci_timeouts();
  s_st.hci_queued = hci_queued();
  s_st.state = s_state;
  *st = s_st;
}

void bis_sink_set_code(const uint8_t *code, size_t len) {
  memset(s_code, 0, sizeof(s_code));
  if (len > sizeof(s_code)) {
    len = sizeof(s_code);
  }
  if (len) {
    memcpy(s_code, code, len);
  }
  s_have_code = len > 0;
  s_code_changed = true;
  if (s_task) {
    xTaskNotifyGive(s_task);
  }
}

void bis_sink_set_tuning(uint8_t copies, uint16_t pa_skip) {
  s_copies = copies;
  s_pa_skip = pa_skip;
}

bool bis_sink_has_code(void) {
  return s_have_code;
}

const char *bis_sink_state_name(bis_sink_state_t s) {
  switch (s) {
  case BIS_SINK_OFF:
    return "off";
  case BIS_SINK_SCANNING:
    return "scanning";
  case BIS_SINK_SYNCING:
    return "syncing";
  case BIS_SINK_WAITING:
    return "waiting";
  case BIS_SINK_STREAMING:
    return "streaming";
  }
  return "?";
}
