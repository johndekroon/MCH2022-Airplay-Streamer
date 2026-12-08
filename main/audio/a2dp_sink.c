// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * Bluetooth A2DP Sink implementation for ESP32.
 *
 * Uses the ESP-IDF Bluedroid stack to receive A2DP audio (SBC codec,
 * decoded internally to PCM) and play it through the shared I2S output.
 *
 * Architecture:
 *   BT stack → data callback → ringbuffer → I2S writer task → I2S DMA
 *
 * Integration with AirPlay:
 *   - On BT connect:    notify main → stop AirPlay services
 *   - On BT disconnect: notify main → restart AirPlay services
 *   - Display updates via playback_events (reuses the same event types)
 *   - AVRCP metadata → PLAYBACK_EVENT_METADATA for display
 */

#include "a2dp_sink.h"
#include "spiram_task.h"

#include "audio_output.h"
#include "playback_events.h"
#include "settings.h"

#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
#include "esp_aac_dec.h"
#include "esp_audio_dec.h"
#include "esp_sbc_dec.h"
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "bt_a2dp";

/* ========================================================================== */
/* Configuration                                                              */
/* ========================================================================== */

// PCM bytes for a span of 16-bit stereo at 44.1 kHz, whole frames.
#define PCM_MS(ms) ((size_t)(ms) * 44100U / 1000U * 4U)

// The PCM between the Bluetooth stack and I2S, in PSRAM. Wi-Fi shares the
// radio in time slices (a period of over 100 ms): while it has the radio, the
// source's packets wait and then come in a burst, 40-60 ms late at worst.
// Playback starts once RINGBUF_PREFETCH is buffered, and starts over from
// there when the buffer runs dry. It holds up to 186 ms, room for the burst
// after a stall.
#define RINGBUF_SIZE     ((size_t)32 * 1024)
#define RINGBUF_PREFETCH PCM_MS(60)
// Nothing else takes back what a burst leaves in the buffer: the source runs
// ahead from then on, and every stall adds to the delay. So the writer watches
// the lowest level over LEVEL_WINDOW_MS, which is the margin a stall had to
// eat into, and plays any surplus over LEVEL_FLOOR away. It cuts TRIM_FRAMES
// at a time with a crossfade over as many, at most once per TRIM_SPACING_MS
// of audio, so 6% faster at most and with no click.
#define LEVEL_WINDOW_MS 2000
#define LEVEL_FLOOR     PCM_MS(30)
#define TRIM_FRAMES     128
#define TRIM_SPACING_MS 50
// The delay reported to the phone, so it can keep video in sync: the buffer
// at its usual level and the I2S DMA (46 ms). In 0.1 ms.
#define SINK_DELAY_TENTH_MS 1100

// 1 logs the buffer levels each second while streaming, and when a click
// follows silence, when it will sound (for an end-to-end delay measurement).
#ifndef A2DP_STATS
#define A2DP_STATS 0
#endif

#define BT_TASK_STACK 4096
#define BT_TASK_PRIO  (configMAX_PRIORITIES - 3)
#define BT_TASK_QLEN  10

#define I2S_TASK_STACK 2560
#define I2S_TASK_PRIO  7

#define I2S_TASK_CORE 1

/* ========================================================================== */
/* BT App Task Types                                                          */
/* ========================================================================== */

typedef void (*bt_app_cb_t)(uint16_t event, void *param);

typedef struct {
  uint16_t sig;
  uint16_t event;
  bt_app_cb_t cb;
  void *param;
} bt_app_msg_t;

enum { BT_APP_SIG_WORK_DISPATCH = 0 };
enum { BT_APP_EVT_STACK_UP = 0 };

/* ========================================================================== */
/* Ringbuffer mode                                                            */
/* ========================================================================== */

typedef enum {
  RINGBUF_MODE_PREFETCHING,
  RINGBUF_MODE_PROCESSING,
  RINGBUF_MODE_DROPPING,
} ringbuf_mode_t;

/* ========================================================================== */
/* State                                                                      */
/* ========================================================================== */

static bt_a2dp_state_cb_t s_state_cb = NULL;
static volatile bool s_connected = false;
static volatile bool s_audio_started = false;
static volatile bool s_avrc_playing = false; /* AVRCP play state (instant) */
static volatile bool s_i2s_task_running = false;
static bool s_bt_discoverable = true;
// Radio suspended (controller+bluedroid disabled) to free WiFi airtime while
// AirPlay is streaming.  Reversible without a reboot: memory is retained.
static bool s_bt_suspended = false;
// Advertised BT device name, saved so it can be re-applied after a resume.
static char s_device_name[64] = {0};
static esp_bd_addr_t s_peer;       // the connected source, for a disconnect
static bool s_user_visible = true; // settings_bt_visible(): found by phones

/* A numeric-comparison request waiting for the user (CONFIRM_ON_DEVICE).
 * Set from the BTC task, answered from the board's button task. */
static portMUX_TYPE s_pair_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_pair_pending = false;
static esp_bd_addr_t s_pair_bda;
static uint32_t s_pair_number = 0;

static uint8_t s_avrc_volume = 64; /* 0-127, AVRCP absolute volume */
// The same volume as a software gain, for DACs that cannot attenuate
// themselves (audio_output_write_pcm ignores it on those that can). Set on
// the BT app task, read by the I2S writer.
static _Atomic int32_t s_volume_q15 = 32768;
static volatile bool s_vol_ntf_pending =
    false; /* phone registered for volume change */

static RingbufHandle_t s_ringbuf = NULL;
static SemaphoreHandle_t s_i2s_sem = NULL;
static volatile ringbuf_mode_t s_ringbuf_mode = RINGBUF_MODE_PREFETCHING;
static uint32_t s_underruns; // the writer's: the buffer ran dry mid-stream

static TaskHandle_t s_bt_task_handle = NULL;
static TaskHandle_t s_i2s_task_handle = NULL;
static QueueHandle_t s_bt_task_queue = NULL;

static uint32_t s_sample_rate = 44100;
// The codec's rate, for the writer to set: the codec is configured before
// AirPlay has let go of I2S, and I2S must not be retuned under its writer.
static volatile bool s_rate_pending;

/* ========================================================================== */
/* BT App Task — context-switch from BT stack to app task                     */
/* ========================================================================== */

static bool bt_app_send_msg(bt_app_msg_t *msg) {
  if (s_bt_task_queue == NULL) {
    return false;
  }
  return xQueueSend(s_bt_task_queue, msg, pdMS_TO_TICKS(10)) == pdTRUE;
}

static bool bt_app_work_dispatch(bt_app_cb_t cb, uint16_t event, void *param,
                                 int param_len) {
  bt_app_msg_t msg = {
      .sig = BT_APP_SIG_WORK_DISPATCH,
      .event = event,
      .cb = cb,
      .param = NULL,
  };
  if (param_len > 0 && param != NULL) {
    msg.param = malloc((size_t)param_len);
    if (!msg.param) {
      return false;
    }
    memcpy(msg.param, param, (size_t)param_len);
  }
  if (!bt_app_send_msg(&msg)) {
    free(msg.param);
    return false;
  }
  return true;
}

static void bt_app_task(void *arg) {
  bt_app_msg_t msg;
  while (true) {
    if (xQueueReceive(s_bt_task_queue, &msg, portMAX_DELAY) == pdTRUE) {
      if (msg.sig == BT_APP_SIG_WORK_DISPATCH && msg.cb) {
        msg.cb(msg.event, msg.param);
      }
      free(msg.param);
    }
  }
}

/* ========================================================================== */
/* I2S Writer Task — reads ringbuffer, writes to I2S                          */
/* ========================================================================== */

// Copies up to @p bytes out of the ring, across its wrap. Waits only for the
// first piece.
static size_t ring_take(uint8_t *dst, size_t bytes, TickType_t wait) {
  size_t got = 0;
  while (got < bytes) {
    size_t n = 0;
    void *p =
        xRingbufferReceiveUpTo(s_ringbuf, &n, got == 0 ? wait : 0, bytes - got);
    if (p == NULL) {
      break;
    }
    memcpy(dst + got, p, n);
    vRingbufferReturnItem(s_ringbuf, p);
    got += n;
  }
  return got;
}

// Cuts TRIM_FRAMES out of 2 * TRIM_FRAMES stereo frames: the result fades
// from the first half into the second, so both of its ends join on.
static void trim_crossfade(int16_t *pcm) {
  const int16_t *b = pcm + 2 * TRIM_FRAMES;
  for (int i = 0; i < TRIM_FRAMES; i++) {
    for (int c = 0; c < 2; c++) {
      const int32_t a = pcm[2 * i + c];
      pcm[2 * i + c] =
          (int16_t)((a * (TRIM_FRAMES - i) + b[2 * i + c] * i) / TRIM_FRAMES);
    }
  }
}

#if A2DP_STATS
static _Atomic uint32_t s_stat_pkts;
static int s_stat_peak;       // the loudest sample this second
static uint32_t s_stat_quiet; // the longest quiet stretch, in frames
static unsigned dec_queue_depth(void);

// A click after silence: logs when it will sound, as esp_timer time, and the
// time of the log line itself, which the console logger stamps on arrival.
// AAC smears a click's start into a pre-echo of up to a frame, so the click
// is where it first reaches 8192 within 30 ms of leaving silence.
static void click_scan(const int16_t *pcm, size_t frames) {
  static uint32_t quiet, armed;
  for (size_t i = 0; i < frames; i++) {
    const int l = abs(pcm[2 * i]), r = abs(pcm[2 * i + 1]);
    const int amp = l > r ? l : r;
    if (amp >= 1024 && quiet >= 44100U / 2U) {
      armed = 44100U * 30U / 1000U;
    }
    if (armed > 0U) {
      armed--;
      if (amp >= 8192) {
        armed = 0;
        // Behind a full I2S DMA (8 x 256 frames, less half the one playing).
        const int64_t now = esp_timer_get_time();
        const int64_t ahead = (int64_t)(7 * 256 + 128 + i);
        ESP_LOGI(TAG, "click p=%" PRId64 " n=%" PRId64,
                 now + ahead * 1000000 / (int64_t)s_sample_rate, now);
      }
    }
    quiet = amp < 1024 ? quiet + 1U : 0U;
    s_stat_peak = amp > s_stat_peak ? amp : s_stat_peak;
    s_stat_quiet = quiet > s_stat_quiet ? quiet : s_stat_quiet;
  }
}
#endif

static void bt_i2s_writer_task(void *arg) {
  // Wait for ringbuffer to reach prefetch level
  xSemaphoreTake(s_i2s_sem, portMAX_DELAY);

  static const int16_t silence[256] = {0};
  static int16_t pcm[4 * TRIM_FRAMES];
  size_t window = 0, low = SIZE_MAX, trim = 0, since_trim = 0;
#if A2DP_STATS
  size_t second = 0, high = 0, trimmed = 0, sec_low = SIZE_MAX;
#endif

  while (s_i2s_task_running) {
    // Here I2S is ours alone: AirPlay stopped before this task started.
    if (s_rate_pending) {
      s_rate_pending = false;
      audio_output_set_sample_rate(s_sample_rate);
    }
    // Through the same processing as AirPlay: channel mode, software EQ and
    // software volume.
    int32_t volume_q15 = atomic_load(&s_volume_q15);
    size_t got = 0;
    if (s_ringbuf_mode != RINGBUF_MODE_PREFETCHING) {
      const bool cut =
          trim >= PCM_MS(1) && since_trim >= PCM_MS(TRIM_SPACING_MS);
      const size_t want = cut ? sizeof(pcm) : sizeof(pcm) / 2;
      got = ring_take((uint8_t *)pcm, want, pdMS_TO_TICKS(20));
      if (got == want && cut) {
        trim_crossfade(pcm);
        got /= 2;
        trim = trim > got ? trim - got : 0;
        // Every level seen so far in the window is that much lower now.
        low = low > got ? low - got : 0;
        since_trim = 0;
#if A2DP_STATS
        trimmed += got;
#endif
      }
    }
    if (got > 0) {
      const size_t level = RINGBUF_SIZE - xRingbufferGetCurFreeSize(s_ringbuf);
      low = level < low ? level : low;
      window += got;
      since_trim += got;
      if (window >= PCM_MS(LEVEL_WINDOW_MS)) {
        trim = low > LEVEL_FLOOR ? (low - LEVEL_FLOOR) & ~(size_t)3 : 0;
        window = 0;
        low = SIZE_MAX;
      }
#if A2DP_STATS
      click_scan(pcm, got / 4U);
      high = level > high ? level : high;
      sec_low = level < sec_low ? level : sec_low;
      second += got;
      if (second >= PCM_MS(1000)) {
        ESP_LOGI(TAG,
                 "level %u-%u ms, trimmed %u ms, pkts %" PRIu32
                 ", decq %u, dry %" PRIu32 ", peak %d, quiet %" PRIu32 " ms",
                 (unsigned)(sec_low / PCM_MS(1)), (unsigned)(high / PCM_MS(1)),
                 (unsigned)(trimmed / PCM_MS(1)),
                 atomic_exchange(&s_stat_pkts, 0), dec_queue_depth(),
                 s_underruns, s_stat_peak, s_stat_quiet * 1000U / 44100U);
        s_stat_peak = 0;
        s_stat_quiet = 0;
        second = 0;
        high = 0;
        sec_low = SIZE_MAX;
        trimmed = 0;
      }
#endif
      audio_output_write_pcm(pcm, got, volume_q15, portMAX_DELAY);
      continue;
    }
    // A new fill starts a new window.
    window = 0;
    low = SIZE_MAX;
    trim = 0;
    if (s_ringbuf_mode == RINGBUF_MODE_PROCESSING) {
      // Ran dry, mid-stream or at a pause: fill up again before playing on,
      // rather than play each packet as it trickles in.
      s_ringbuf_mode = RINGBUF_MODE_PREFETCHING;
      if (s_audio_started) {
        s_underruns++;
        ESP_LOGW(TAG, "Buffer ran dry (%" PRIu32 " this connection), refilling",
                 s_underruns);
      }
    }
    // Silence keeps I2S fed meanwhile, at the pace I2S takes it. (A short
    // timeout is no good: i2s_channel_write() takes milliseconds, and one tick
    // in milliseconds rounds back down to no wait at all, so the loop spun on
    // a full DMA and starved IDLE1 into the task watchdog in a long stall.)
    const esp_err_t err = audio_output_write_pcm(silence, sizeof(silence),
                                                 volume_q15, portMAX_DELAY);
    if (err != ESP_OK) {
      // A refusing channel returns at once: back off rather than spin.
      ESP_LOGW(TAG, "I2S write failed: %s", esp_err_to_name(err));
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }

  s_i2s_task_handle = NULL;
  vTaskDelete(NULL);
}

static void i2s_task_start(void) {
  if (s_i2s_task_handle != NULL) {
    return;
  }

  s_ringbuf_mode = RINGBUF_MODE_PREFETCHING;
  s_underruns = 0;

  if (s_ringbuf == NULL) {
    s_ringbuf = xRingbufferCreateWithCaps(RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF,
                                          MALLOC_CAP_SPIRAM);
  }
  if (s_i2s_sem == NULL) {
    s_i2s_sem = xSemaphoreCreateBinary();
  }

  s_i2s_task_running = true;
  xTaskCreatePinnedToCore(bt_i2s_writer_task, "bt_i2s", I2S_TASK_STACK, NULL,
                          I2S_TASK_PRIO, &s_i2s_task_handle, I2S_TASK_CORE);
}

static void i2s_task_stop(void) {
  s_i2s_task_running = false;

  // Unblock the writer if it's waiting on the semaphore
  if (s_i2s_sem) {
    xSemaphoreGive(s_i2s_sem);
  }

  // Wait for the task to exit
  int timeout = 20;
  while (s_i2s_task_handle != NULL && timeout-- > 0) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }

  // Flush and free the ringbuffer so heap is returned before AirPlay restarts
  if (s_ringbuf) {
    void *data;
    size_t size;
    while ((data = xRingbufferReceive(s_ringbuf, &size, 0)) != NULL) {
      vRingbufferReturnItem(s_ringbuf, data);
    }
    vRingbufferDeleteWithCaps(s_ringbuf);
    s_ringbuf = NULL;
  }

  if (s_i2s_sem) {
    vSemaphoreDelete(s_i2s_sem);
    s_i2s_sem = NULL;
  }

  // Reset sample rate to AirPlay default
  audio_output_set_sample_rate(44100);
  audio_output_flush();
}

/* ========================================================================== */
/* A2DP data callback — BT stack context → ringbuffer                         */
/* ========================================================================== */

static void bt_a2dp_data_cb(const uint8_t *data, uint32_t len) {
  // Snapshot the ringbuf handle so it can't be freed between the NULL
  // check and the API calls (i2s_task_stop sets s_ringbuf = NULL).
  RingbufHandle_t rb = s_ringbuf;
  if (rb == NULL || len == 0) {
    return;
  }

  size_t free_size = xRingbufferGetCurFreeSize(rb);

  switch (s_ringbuf_mode) {
  case RINGBUF_MODE_PREFETCHING:
    xRingbufferSend(rb, data, len, 0);
    if ((RINGBUF_SIZE - free_size + len) >= RINGBUF_PREFETCH) {
      s_ringbuf_mode = RINGBUF_MODE_PROCESSING;
      xSemaphoreGive(s_i2s_sem);
    }
    break;

  case RINGBUF_MODE_PROCESSING:
    if (free_size < (size_t)len) {
      s_ringbuf_mode = RINGBUF_MODE_DROPPING;
      ESP_LOGW(TAG, "Ringbuf full, dropping");
    } else {
      xRingbufferSend(rb, data, len, 0);
    }
    break;

  case RINGBUF_MODE_DROPPING:
    // Back in once it is down to the prefetch level.
    if (free_size >= RINGBUF_SIZE - RINGBUF_PREFETCH) {
      s_ringbuf_mode = RINGBUF_MODE_PROCESSING;
      xRingbufferSend(rb, data, len, 0);
    }
    break;
  }
}

#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
/* ========================================================================== */
/* External codec — the stack hands over SBC or AAC frames, decoded here      */
/* ========================================================================== */

// Offering AAC is what makes an iPhone send it instead of SBC.  The frames
// arrive without their RTP/LATM framing; a task decodes them with
// esp_audio_codec and feeds the PCM to the ringbuffer like the internal codec.
#define DEC_QUEUE_LEN  24
#define DEC_TASK_STACK 6144
#define DEC_TASK_PRIO  (I2S_TASK_PRIO + 1)
#define DEC_OUT_BYTES  8192 // a HE-AAC frame: 2048 samples x 2 ch x 16 bit

static QueueHandle_t s_dec_queue = NULL;
static SemaphoreHandle_t s_dec_lock = NULL;
static esp_audio_dec_handle_t s_dec = NULL;
static int s_dec_channels = 2;
static uint32_t s_dec_errors = 0;
static uint32_t s_dec_drops = 0;

static uint32_t mcc_sample_rate(const esp_a2d_mcc_t *mcc) {
  if (mcc->type == ESP_A2D_MCT_M24) {
    const esp_a2d_cie_m24_t *m24 = &mcc->cie.m24_info;
    if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) {
      return 48000;
    }
    if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) {
      return 44100;
    }
    if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) {
      return 32000;
    }
    return 44100;
  }
  const uint8_t sf = mcc->cie.sbc_info.samp_freq;
  if (sf & ESP_A2D_SBC_CIE_SF_48K) {
    return 48000;
  }
  if (sf & ESP_A2D_SBC_CIE_SF_32K) {
    return 32000;
  }
  if (sf & ESP_A2D_SBC_CIE_SF_16K) {
    return 16000;
  }
  return 44100;
}

static int mcc_channels(const esp_a2d_mcc_t *mcc) {
  if (mcc->type == ESP_A2D_MCT_M24) {
    return (mcc->cie.m24_info.ch & ESP_A2D_M24_CIE_CH_2) ? 2 : 1;
  }
  return (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
}

static void dec_close_locked(void) {
  if (s_dec != NULL) {
    esp_audio_dec_close(s_dec);
    s_dec = NULL;
  }
}

// Called on ESP_A2D_AUDIO_CFG_EVT: the phone picked a codec.
static void dec_configure(const esp_a2d_mcc_t *mcc) {
  xSemaphoreTake(s_dec_lock, portMAX_DELAY);
  dec_close_locked();
  s_dec_channels = mcc_channels(mcc);
  esp_audio_err_t err = ESP_AUDIO_ERR_FAIL;
  if (mcc->type == ESP_A2D_MCT_M24) {
    const esp_a2d_cie_m24_t *m24 = &mcc->cie.m24_info;
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac.sample_rate = (int32_t)mcc_sample_rate(mcc);
    aac.channel = (uint8_t)s_dec_channels;
    aac.bits_per_sample = ESP_AUDIO_BIT16;
    aac.no_adts_header = true;
    aac.aac_plus_enable =
        (m24->obj_type & (ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC |
                          ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC_V2)) != 0;
    esp_audio_dec_cfg_t cfg = {
        .type = ESP_AUDIO_TYPE_AAC, .cfg = &aac, .cfg_sz = sizeof(aac)};
    err = esp_audio_dec_open(&cfg, &s_dec);
    ESP_LOGI(TAG,
             "AAC: obj=0x%02x %" PRIu32 " Hz %d ch vbr=%d bitrate=%" PRIu32,
             m24->obj_type, mcc_sample_rate(mcc), s_dec_channels, m24->vbr,
             ((uint32_t)m24->br1 << 16) | ((uint32_t)m24->br2 << 8) | m24->br3);
  } else if (mcc->type == ESP_A2D_MCT_SBC) {
    const esp_a2d_cie_sbc_t *sbc = &mcc->cie.sbc_info;
    esp_sbc_dec_cfg_t sbc_cfg = ESP_SBC_DEC_CONFIG_DEFAULT();
    sbc_cfg.ch_num = (uint8_t)s_dec_channels;
    esp_audio_dec_cfg_t cfg = {
        .type = ESP_AUDIO_TYPE_SBC, .cfg = &sbc_cfg, .cfg_sz = sizeof(sbc_cfg)};
    err = esp_audio_dec_open(&cfg, &s_dec);
    ESP_LOGI(TAG,
             "SBC: %" PRIu32 " Hz (sf=0x%x) mode=0x%x blocks=0x%x "
             "subbands=0x%x alloc=0x%x bitpool %u-%u",
             mcc_sample_rate(mcc), sbc->samp_freq, sbc->ch_mode, sbc->block_len,
             sbc->num_subbands, sbc->alloc_mthd, sbc->min_bitpool,
             sbc->max_bitpool);
  }
  if (err != ESP_AUDIO_ERR_OK) {
    ESP_LOGE(TAG, "Decoder open failed for codec %d: %d", mcc->type, err);
    s_dec = NULL;
  }
  xSemaphoreGive(s_dec_lock);
}

static void dec_drain_queue(void) {
  esp_a2d_audio_buff_t *buf = NULL;
  while (s_dec_queue != NULL &&
         xQueueReceive(s_dec_queue, (void *)&buf, 0) == pdTRUE) {
    esp_a2d_audio_buff_free(buf);
  }
}

// Mono frames become stereo in place, back to front: the ringbuffer and
// everything after it carry interleaved stereo only.
static size_t widen_mono(uint8_t *pcm, size_t bytes) {
  int16_t *s = (int16_t *)pcm;
  const size_t n = bytes / sizeof(int16_t);
  for (size_t i = n; i-- > 0;) {
    s[2 * i] = s[i];
    s[2 * i + 1] = s[i];
  }
  return bytes * 2U;
}

static void bt_dec_task(void *arg) {
  (void)arg;
  uint8_t *out = heap_caps_malloc(DEC_OUT_BYTES * 2U, MALLOC_CAP_SPIRAM);
  if (out == NULL) {
    out = malloc(DEC_OUT_BYTES * 2U);
  }
  if (out == NULL) {
    ESP_LOGE(TAG, "Decoder output buffer allocation failed");
    vTaskDelete(NULL);
    return;
  }
  while (true) {
    esp_a2d_audio_buff_t *buf = NULL;
    if (xQueueReceive(s_dec_queue, (void *)&buf, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    xSemaphoreTake(s_dec_lock, portMAX_DELAY);
    esp_audio_dec_in_raw_t in = {.buffer = buf->data, .len = buf->data_len};
    while (s_dec != NULL && in.len > 0) {
      esp_audio_dec_out_frame_t frame = {.buffer = out, .len = DEC_OUT_BYTES};
      esp_audio_err_t err = esp_audio_dec_process(s_dec, &in, &frame);
      if (err != ESP_AUDIO_ERR_OK) {
        if (s_dec_errors++ % 100U == 0U) {
          ESP_LOGW(TAG, "Decode failed: %d (%" PRIu32 " so far)", err,
                   s_dec_errors);
        }
        break;
      }
      size_t bytes = frame.decoded_size;
      if (s_dec_channels == 1) {
        bytes = widen_mono(out, bytes);
      }
      if (bytes > 0U) {
        bt_a2dp_data_cb(out, (uint32_t)bytes);
      }
      if (in.consumed == 0U) {
        break;
      }
      in.buffer += in.consumed;
      in.len -= in.consumed;
    }
    xSemaphoreGive(s_dec_lock);
    esp_a2d_audio_buff_free(buf);
  }
}

// BT stack context: hand the frames over without blocking.
static void bt_a2dp_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl,
                                  esp_a2d_audio_buff_t *buf) {
  (void)conn_hdl;
  if (buf == NULL) {
    return;
  }
#if A2DP_STATS
  atomic_fetch_add(&s_stat_pkts, 1U);
#endif
  if (s_dec_queue == NULL || buf->data_len == 0U ||
      xQueueSend(s_dec_queue, (const void *)&buf, 0) != pdTRUE) {
    if (s_dec_drops++ % 100U == 0U) {
      ESP_LOGW(TAG, "Decoder queue full, dropping (%" PRIu32 " so far)",
               s_dec_drops);
    }
    esp_a2d_audio_buff_free(buf);
  }
}

#if A2DP_STATS
static unsigned dec_queue_depth(void) {
  return s_dec_queue != NULL ? (unsigned)uxQueueMessagesWaiting(s_dec_queue)
                             : 0U;
}
#endif

static esp_err_t dec_init(void) {
  esp_aac_dec_register();
  esp_sbc_dec_register();
  s_dec_lock = xSemaphoreCreateMutex();
  s_dec_queue = xQueueCreate(DEC_QUEUE_LEN, sizeof(esp_a2d_audio_buff_t *));
  if (s_dec_lock == NULL || s_dec_queue == NULL) {
    return ESP_ERR_NO_MEM;
  }
  // Internal stack: the decoder is too busy for one in PSRAM.
  if (xTaskCreatePinnedToCore(bt_dec_task, "bt_dec", DEC_TASK_STACK, NULL,
                              DEC_TASK_PRIO, NULL, I2S_TASK_CORE) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

// What this sink takes: AAC first, so a phone that has it uses it, then SBC.
static void register_stream_endpoints(void) {
  esp_a2d_mcc_t aac = {0};
  aac.type = ESP_A2D_MCT_M24;
  aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
  aac.cie.m24_info.obj_type =
      ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC | ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
  aac.cie.m24_info.samp_freq1 =
      ESP_A2D_M24_CIE_SF1_32K | ESP_A2D_M24_CIE_SF1_44K;
  aac.cie.m24_info.samp_freq2 = ESP_A2D_M24_CIE_SF2_48K;
  aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 | ESP_A2D_M24_CIE_CH_2;
  aac.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_SUPPORT;
  // Any bit rate (all bits set: the 23-bit field's maximum).
  aac.cie.m24_info.br1 = 0x7F & ESP_A2D_M24_CIE_BR1_MSK;
  aac.cie.m24_info.br2 = 0xFF & ESP_A2D_M24_CIE_BR2_MSK;
  aac.cie.m24_info.br3 = 0xFF & ESP_A2D_M24_CIE_BR3_MSK;
  esp_err_t err = esp_a2d_sink_register_stream_endpoint(0, &aac);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "AAC endpoint: %s", esp_err_to_name(err));
  }

  esp_a2d_mcc_t sbc = {0};
  sbc.type = ESP_A2D_MCT_SBC;
  sbc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_16K | ESP_A2D_SBC_CIE_SF_32K |
                               ESP_A2D_SBC_CIE_SF_44K | ESP_A2D_SBC_CIE_SF_48K;
  sbc.cie.sbc_info.ch_mode =
      ESP_A2D_SBC_CIE_CH_MODE_MONO | ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
      ESP_A2D_SBC_CIE_CH_MODE_STEREO | ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
  sbc.cie.sbc_info.block_len =
      ESP_A2D_SBC_CIE_BLOCK_LEN_4 | ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
      ESP_A2D_SBC_CIE_BLOCK_LEN_12 | ESP_A2D_SBC_CIE_BLOCK_LEN_16;
  sbc.cie.sbc_info.num_subbands =
      ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
  sbc.cie.sbc_info.alloc_mthd =
      ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
  sbc.cie.sbc_info.min_bitpool = 2;
  sbc.cie.sbc_info.max_bitpool =
      250; // let the source pick (SBC XQ goes past 53)
  err = esp_a2d_sink_register_stream_endpoint(1, &sbc);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "SBC endpoint: %s", esp_err_to_name(err));
  }
  err = esp_a2d_sink_register_audio_data_callback(bt_a2dp_audio_data_cb);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Audio data callback: %s", esp_err_to_name(err));
  }
}
#endif // CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
#if A2DP_STATS && !defined(CONFIG_BT_A2DP_USE_EXTERNAL_CODEC)
static unsigned dec_queue_depth(void) {
  return 0U;
}
#endif

/* ========================================================================== */
/* Paired devices                                                             */
/* ========================================================================== */

// The bonds live in Bluedroid's own storage, which is unreachable while the
// stack is suspended, and it keeps no names: so the list is copied whenever
// it may have changed, and each name is kept in NVS as the device paired
// (or, for an older bond, as it was read once connected).
#define BT_DEV_MAX  8
#define BT_NAMES_NS "bt_names"

static bt_a2dp_device_t s_devices[BT_DEV_MAX];
static int s_device_count;
static esp_bd_addr_t s_connecting; // set while an A2DP connection is coming up
static bool s_connecting_valid;
static portMUX_TYPE s_dev_lock = portMUX_INITIALIZER_UNLOCKED;

static void name_key(const uint8_t addr[6], char key[13]) {
  snprintf(key, 13, "%02x%02x%02x%02x%02x%02x", addr[0], addr[1], addr[2],
           addr[3], addr[4], addr[5]);
}

static void name_store(const uint8_t addr[6], const char *name) {
  if (!name || !name[0]) {
    return;
  }
  nvs_handle_t h;
  if (nvs_open(BT_NAMES_NS, NVS_READWRITE, &h) != ESP_OK) {
    return;
  }
  char key[13];
  name_key(addr, key);
  if (nvs_set_str(h, key, name) == ESP_OK) {
    nvs_commit(h);
  }
  nvs_close(h);
}

static void name_erase(const uint8_t addr[6]) {
  nvs_handle_t h;
  if (nvs_open(BT_NAMES_NS, NVS_READWRITE, &h) != ESP_OK) {
    return;
  }
  char key[13];
  name_key(addr, key);
  if (nvs_erase_key(h, key) == ESP_OK) {
    nvs_commit(h);
  }
  nvs_close(h);
}

static bool name_known(const uint8_t addr[6]) {
  nvs_handle_t h;
  if (nvs_open(BT_NAMES_NS, NVS_READONLY, &h) != ESP_OK) {
    return false;
  }
  char key[13];
  name_key(addr, key);
  size_t len = 0;
  const bool known = nvs_get_str(h, key, NULL, &len) == ESP_OK;
  nvs_close(h);
  return known;
}

// Re-read the bonds. Only while the stack is up: otherwise the last list
// stands.
static void devices_refresh(void) {
  if (s_bt_suspended ||
      esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED) {
    return;
  }
  esp_bd_addr_t bonds[BT_DEV_MAX];
  int count = BT_DEV_MAX;
  if (esp_bt_gap_get_bond_device_num() <= 0 ||
      esp_bt_gap_get_bond_device_list(&count, bonds) != ESP_OK) {
    count = 0;
  }
  bt_a2dp_device_t devs[BT_DEV_MAX];
  nvs_handle_t h;
  const bool names = nvs_open(BT_NAMES_NS, NVS_READONLY, &h) == ESP_OK;
  int n = 0;
  for (int pass = 0; pass < 2; pass++) { // the connected one first
    for (int i = 0; i < count; i++) {
      const bool connected =
          s_connected && memcmp(bonds[i], s_peer, sizeof(s_peer)) == 0;
      if (connected != (pass == 0)) {
        continue;
      }
      bt_a2dp_device_t *d = &devs[n++];
      memset(d, 0, sizeof(*d));
      memcpy(d->addr, bonds[i], sizeof(d->addr));
      d->connected = connected;
      d->connecting = s_connecting_valid &&
                      memcmp(bonds[i], s_connecting, sizeof(s_connecting)) == 0;
      char key[13];
      name_key(d->addr, key);
      size_t len = sizeof(d->name);
      if (!names || nvs_get_str(h, key, d->name, &len) != ESP_OK) {
        snprintf(d->name, sizeof(d->name), "%02X:%02X:%02X:%02X:%02X:%02X",
                 d->addr[0], d->addr[1], d->addr[2], d->addr[3], d->addr[4],
                 d->addr[5]);
      }
    }
  }
  if (names) {
    nvs_close(h);
  }
  portENTER_CRITICAL(&s_dev_lock);
  memcpy(s_devices, devs, sizeof(devs[0]) * (size_t)n);
  s_device_count = n;
  portEXIT_CRITICAL(&s_dev_lock);
}

/* ========================================================================== */
/* A2DP event handler (runs in app task context) */
/* ========================================================================== */

static void bt_a2dp_evt_handler(uint16_t event, void *param) {
  esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

  switch (event) {
  case ESP_A2D_CONNECTION_STATE_EVT: {
    esp_a2d_connection_state_t state = a2d->conn_stat.state;
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
      memcpy(s_peer, a2d->conn_stat.remote_bda, sizeof(s_peer));
    }
    s_connecting_valid = state == ESP_A2D_CONNECTION_STATE_CONNECTING;
    if (s_connecting_valid) {
      memcpy(s_connecting, a2d->conn_stat.remote_bda, sizeof(s_connecting));
    }

    if (state == ESP_A2D_CONNECTION_STATE_CONNECTING) {
      ESP_LOGI(TAG, "A2DP connecting...");
    } else if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
      ESP_LOGI(TAG, "A2DP connected");
      s_connected = true;

      // Notify main app to disable AirPlay (stops playback task + RTSP)
      if (s_state_cb) {
        s_state_cb(true);
      }

      // Start BT playback
      i2s_task_start();

      // Display: show connected state
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_CONNECTED,
                           NULL);

      // Don't accept more connections while connected
      esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTING) {
      ESP_LOGI(TAG, "A2DP disconnecting...");
    } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
      ESP_LOGI(TAG, "A2DP disconnected");
      s_connected = false;
      s_audio_started = false;
      s_avrc_playing = false;

#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
      // Before the ringbuffer goes: the decoder writes into it.
      dec_drain_queue();
      xSemaphoreTake(s_dec_lock, portMAX_DELAY);
      dec_close_locked();
      xSemaphoreGive(s_dec_lock);
#endif

      // Stop BT playback
      i2s_task_stop();

      // Display: show disconnected state
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH,
                           PLAYBACK_EVENT_DISCONNECTED, NULL);

      // Notify main app to re-enable AirPlay (restarts playback + RTSP)
      if (s_state_cb) {
        s_state_cb(false);
      }

      // Discoverable state is managed by main via set_discoverable()

      // Persist the last-used volume to NVS once at disconnect
      settings_persist_bt_volume();
    }
    devices_refresh();
    // A bond from before names were kept: ask the phone while it is here.
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED && !name_known(s_peer)) {
      esp_bt_gap_read_remote_name(s_peer);
    }
    break;
  }

  case ESP_A2D_AUDIO_STATE_EVT: {
    esp_a2d_audio_state_t state = a2d->audio_stat.state;
    if (state == ESP_A2D_AUDIO_STATE_STARTED) {
      ESP_LOGI(TAG, "Audio stream started");
      s_audio_started = true;
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PLAYING,
                           NULL);
    } else {
      ESP_LOGI(TAG, "Audio stream stopped/suspended");
      s_audio_started = false;
#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
      dec_drain_queue();
#endif
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PAUSED,
                           NULL);
    }
    break;
  }

  case ESP_A2D_AUDIO_CFG_EVT: {
    ESP_LOGI(TAG, "Audio codec configured, type=%d", a2d->audio_cfg.mcc.type);
#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
    s_sample_rate = mcc_sample_rate(&a2d->audio_cfg.mcc);
    dec_configure(&a2d->audio_cfg.mcc);
    s_rate_pending = true;
#else
    if (a2d->audio_cfg.mcc.type == ESP_A2D_MCT_SBC) {
      // Use the new struct-based CIE accessors
      uint8_t sf = a2d->audio_cfg.mcc.cie.sbc_info.samp_freq;
      if (sf & ESP_A2D_SBC_CIE_SF_48K) {
        s_sample_rate = 48000;
      } else if (sf & ESP_A2D_SBC_CIE_SF_44K) {
        s_sample_rate = 44100;
      } else if (sf & ESP_A2D_SBC_CIE_SF_32K) {
        s_sample_rate = 32000;
      } else if (sf & ESP_A2D_SBC_CIE_SF_16K) {
        s_sample_rate = 16000;
      }
      ESP_LOGI(TAG, "SBC sample rate: %" PRIu32 " Hz", s_sample_rate);
      s_rate_pending = true;
    }
#endif
    break;
  }

#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
  case ESP_A2D_SEP_REG_STATE_EVT:
    if (a2d->a2d_sep_reg_stat.reg_state == ESP_A2D_SEP_REG_SUCCESS) {
      ESP_LOGI(TAG, "Stream endpoint %d registered",
               a2d->a2d_sep_reg_stat.seid);
    } else {
      ESP_LOGE(TAG, "Stream endpoint %d not registered: %d",
               a2d->a2d_sep_reg_stat.seid, a2d->a2d_sep_reg_stat.reg_state);
    }
    break;
#endif

  case ESP_A2D_PROF_STATE_EVT:
    ESP_LOGI(TAG, "A2DP profile %s",
             a2d->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS
                 ? "inited"
                 : "deinited");
    if (a2d->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
      register_stream_endpoints();
#endif
      esp_err_t err = esp_a2d_sink_set_delay_value(SINK_DELAY_TENTH_MS);
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "Delay report: %s", esp_err_to_name(err));
      }
    }
    break;

  case ESP_A2D_SNK_SET_DELAY_VALUE_EVT:
    ESP_LOGI(TAG, "Delay report: %u.%u ms%s",
             a2d->a2d_set_delay_value_stat.delay_value / 10U,
             a2d->a2d_set_delay_value_stat.delay_value % 10U,
             a2d->a2d_set_delay_value_stat.set_state == ESP_A2D_SET_SUCCESS
                 ? ""
                 : " refused");
    break;

  default:
    break;
  }
}

/* A2DP callback (BT stack context) → dispatch to app task */
static void bt_a2dp_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
  bt_app_work_dispatch(bt_a2dp_evt_handler, (uint16_t)event, param,
                       sizeof(esp_a2d_cb_param_t));
}

/* ========================================================================== */
/* AVRCP Controller — get metadata from source device                         */
/* ========================================================================== */

// Cover art (AVRCP 1.6): an OBEX connection to the phone's image server,
// opened when its target says it has one. Each track's metadata names an
// image handle; its linked thumbnail, a 200x200 JPEG, arrives in pieces and
// goes to the display whole, as AirPlay's artwork does. Only in builds that
// show artwork.
#if defined(CONFIG_BT_AVRCP_CT_COVER_ART_ENABLED) && \
    defined(CONFIG_ENABLE_AIRPLAY_ARTWORK)
#define BT_COVER_ART 1
#define CA_MAX_BYTES (96 * 1024) // a thumbnail is ~10-30 KB

static bool s_ca_connected;
static char s_ca_handle[ESP_AVRC_CA_IMAGE_HANDLE_LEN + 1];  // the track's
static char s_ca_fetched[ESP_AVRC_CA_IMAGE_HANDLE_LEN + 1]; // last asked for
static uint8_t *s_ca_buf;
static size_t s_ca_len;
static bool s_ca_overflow;

static void ca_fetch(void) {
  if (!s_ca_connected || !s_ca_handle[0] ||
      strcmp(s_ca_handle, s_ca_fetched) == 0) {
    return;
  }
  memcpy(s_ca_fetched, s_ca_handle, sizeof(s_ca_fetched));
  s_ca_len = 0;
  s_ca_overflow = false;
  if (esp_avrc_ct_cover_art_get_linked_thumbnail((uint8_t *)s_ca_handle) !=
      ESP_OK) {
    s_ca_fetched[0] = '\0';
  }
}

static void ca_data(const esp_avrc_ct_cb_param_t *rc) {
  const uint8_t *data = rc->cover_art_data.p_data;
  const size_t len = rc->cover_art_data.data_len;
  if (rc->cover_art_data.status != ESP_BT_STATUS_SUCCESS) {
    ESP_LOGW(TAG, "Cover art: transfer failed (%d)", rc->cover_art_data.status);
    s_ca_len = 0;
    return;
  }
  if (!s_ca_buf) {
    s_ca_buf = heap_caps_malloc(CA_MAX_BYTES, MALLOC_CAP_SPIRAM);
  }
  if (data && len > 0 && s_ca_buf && !s_ca_overflow) {
    if (s_ca_len + len <= CA_MAX_BYTES) {
      memcpy(s_ca_buf + s_ca_len, data, len);
      s_ca_len += len;
    } else {
      s_ca_overflow = true;
    }
  }
  if (rc->cover_art_data.final) {
    if (s_ca_len > 0 && !s_ca_overflow) {
      ESP_LOGI(TAG, "Cover art: %u bytes", (unsigned)s_ca_len);
      playback_events_artwork(PLAYBACK_SOURCE_BLUETOOTH, s_ca_buf, s_ca_len,
                              "image/jpeg");
    }
    s_ca_len = 0;
  }
}
#endif

#ifdef BT_COVER_ART
#define METADATA_ATTRS                                                         \
  (ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM | \
   ESP_AVRC_MD_ATTR_GENRE | ESP_AVRC_MD_ATTR_COVER_ART)
#else
#define METADATA_ATTRS                                                         \
  (ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM | \
   ESP_AVRC_MD_ATTR_GENRE)
#endif

static void bt_avrc_ct_evt_handler(uint16_t event, void *param) {
  esp_avrc_ct_cb_param_t *rc = (esp_avrc_ct_cb_param_t *)param;
  static playback_event_data_t meta_data;

  switch (event) {
  case ESP_AVRC_CT_CONNECTION_STATE_EVT:
    ESP_LOGI(TAG, "AVRC CT %s",
             rc->conn_stat.connected ? "connected" : "disconnected");
#ifdef BT_COVER_ART
    if (!rc->conn_stat.connected) {
      s_ca_connected = false;
      s_ca_handle[0] = s_ca_fetched[0] = '\0';
    }
#endif
    if (rc->conn_stat.connected) {
      // Request track metadata
      esp_avrc_ct_send_metadata_cmd(0, METADATA_ATTRS);
      // Request current play status (duration + position + play state)
      esp_avrc_ct_send_get_play_status_cmd(0);
      // Register for notifications: track change, play status, position
      esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_TRACK_CHANGE,
                                                 0);
      esp_avrc_ct_send_register_notification_cmd(
          2, ESP_AVRC_RN_PLAY_STATUS_CHANGE, 0);
      esp_avrc_ct_send_register_notification_cmd(3,
                                                 ESP_AVRC_RN_PLAY_POS_CHANGED,
                                                 10); // report every 10 seconds
    }
    break;

  case ESP_AVRC_CT_METADATA_RSP_EVT: {
    // Metadata response — one attribute per event.
    // attr_text was deep-copied in bt_avrc_ct_cb and must be freed here.
    uint8_t attr_id = rc->meta_rsp.attr_id;
    uint8_t *text = rc->meta_rsp.attr_text;
    int len = rc->meta_rsp.attr_length;

    if (text == NULL || len == 0) {
      free(text);
      break;
    }

#ifdef BT_COVER_ART
    if (attr_id == ESP_AVRC_MD_ATTR_COVER_ART) {
      snprintf(s_ca_handle, sizeof(s_ca_handle), "%.*s", len, (char *)text);
      ca_fetch();
      free(text);
      break;
    }
#endif

    // Build metadata event for display
    char *dst = NULL;
    size_t dst_size = 0;

    switch (attr_id) {
    case ESP_AVRC_MD_ATTR_TITLE:
      dst = meta_data.metadata.title;
      dst_size = sizeof(meta_data.metadata.title);
      break;
    case ESP_AVRC_MD_ATTR_ARTIST:
      dst = meta_data.metadata.artist;
      dst_size = sizeof(meta_data.metadata.artist);
      break;
    case ESP_AVRC_MD_ATTR_ALBUM:
      dst = meta_data.metadata.album;
      dst_size = sizeof(meta_data.metadata.album);
      break;
    case ESP_AVRC_MD_ATTR_GENRE:
      dst = meta_data.metadata.genre;
      dst_size = sizeof(meta_data.metadata.genre);
      break;
    default:
      break;
    }

    if (dst) {
      size_t copy_len = (size_t)len < dst_size - 1 ? (size_t)len : dst_size - 1;
      memcpy(dst, text, copy_len);
      dst[copy_len] = '\0';
      ESP_LOGI(TAG, "Metadata attr %d: %s", attr_id, dst);

      // Emit metadata event after each attribute update
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_METADATA,
                           &meta_data);
    }
    free(text);
    break;
  }

  case ESP_AVRC_CT_PLAY_STATUS_RSP_EVT: {
    uint32_t duration_ms = rc->play_status_rsp.song_length;
    uint32_t position_ms = rc->play_status_rsp.song_position;
    esp_avrc_playback_stat_t status = rc->play_status_rsp.play_status;

    ESP_LOGI(TAG, "Play status: state=%d pos=%lums dur=%lums", status,
             (unsigned long)position_ms, (unsigned long)duration_ms);

    // Update duration and position in metadata for display
    // 0xFFFFFFFF means "not available" per AVRCP spec
    if (duration_ms != 0xFFFFFFFF) {
      meta_data.metadata.duration_secs = duration_ms / 1000;
    }
    if (position_ms != 0xFFFFFFFF) {
      meta_data.metadata.position_secs = position_ms / 1000;
    }
    playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_METADATA,
                         &meta_data);

    // Emit play state from AVRCP (faster than A2D audio state)
    if (status == ESP_AVRC_PLAYBACK_PLAYING) {
      s_avrc_playing = true;
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PLAYING,
                           NULL);
    } else if (status == ESP_AVRC_PLAYBACK_PAUSED ||
               status == ESP_AVRC_PLAYBACK_STOPPED) {
      s_avrc_playing = false;
      playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PAUSED,
                           NULL);
    }
    break;
  }

  case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
    if (rc->change_ntf.event_id == ESP_AVRC_RN_TRACK_CHANGE) {
      ESP_LOGI(TAG, "Track changed");
      // Clear old metadata so stale fields don't persist
      memset(&meta_data, 0, sizeof(meta_data));
#ifdef BT_COVER_ART
      s_ca_handle[0] = '\0';
#endif

      // Request new metadata and play status
      esp_avrc_ct_send_metadata_cmd(0, METADATA_ATTRS);
      esp_avrc_ct_send_get_play_status_cmd(0);
      // Re-register for track change
      esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_TRACK_CHANGE,
                                                 0);
    } else if (rc->change_ntf.event_id == ESP_AVRC_RN_PLAY_STATUS_CHANGE) {
      esp_avrc_playback_stat_t status = rc->change_ntf.event_parameter.playback;
      ESP_LOGI(TAG, "Play status changed: %d", status);

      // Refresh position/duration from source
      esp_avrc_ct_send_get_play_status_cmd(0);

      if (status == ESP_AVRC_PLAYBACK_PLAYING) {
        s_avrc_playing = true;
        playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PLAYING,
                             NULL);
      } else if (status == ESP_AVRC_PLAYBACK_PAUSED ||
                 status == ESP_AVRC_PLAYBACK_STOPPED) {
        s_avrc_playing = false;
        playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_PAUSED,
                             NULL);
      }
      // Re-register
      esp_avrc_ct_send_register_notification_cmd(
          2, ESP_AVRC_RN_PLAY_STATUS_CHANGE, 0);
    } else if (rc->change_ntf.event_id == ESP_AVRC_RN_PLAY_POS_CHANGED) {
      uint32_t pos_ms = rc->change_ntf.event_parameter.play_pos;
      ESP_LOGD(TAG, "Play position: %lums", (unsigned long)pos_ms);

      if (pos_ms != 0xFFFFFFFF) {
        meta_data.metadata.position_secs = pos_ms / 1000;
        playback_events_emit(PLAYBACK_SOURCE_BLUETOOTH, PLAYBACK_EVENT_METADATA,
                             &meta_data);
      }
      // Re-register
      esp_avrc_ct_send_register_notification_cmd(
          3, ESP_AVRC_RN_PLAY_POS_CHANGED, 10);
    }
    break;

#ifdef BT_COVER_ART
  case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
    if ((rc->rmt_feats.tg_feat_flag & ESP_AVRC_FEAT_FLAG_TG_COVER_ART) &&
        !s_ca_connected) {
      esp_avrc_ct_cover_art_connect(ESP_AVRC_CA_MTU_MAX);
    }
    break;

  case ESP_AVRC_CT_COVER_ART_STATE_EVT:
    s_ca_connected = rc->cover_art_state.state == ESP_AVRC_COVER_ART_CONNECTED;
    ESP_LOGI(TAG, "Cover art %s",
             s_ca_connected ? "connected" : "disconnected");
    if (s_ca_connected) {
      // The target names image handles only once this connection is up:
      // ask again for the track's.
      esp_avrc_ct_send_metadata_cmd(4, METADATA_ATTRS);
      ca_fetch();
    } else {
      s_ca_fetched[0] = '\0';
    }
    break;

  case ESP_AVRC_CT_COVER_ART_DATA_EVT:
    ca_data(rc);
    free(rc->cover_art_data.p_data);
    break;
#endif

  default:
    break;
  }
}

static void bt_avrc_ct_cb(esp_avrc_ct_cb_event_t event,
                          esp_avrc_ct_cb_param_t *param) {
  esp_avrc_ct_cb_param_t local = *param;

  // Deep-copy attr_text for metadata responses — the BT stack frees the
  // original buffer when this callback returns, so the shallow copy made
  // by bt_app_work_dispatch would leave a dangling pointer that the
  // handler later free()s, corrupting the heap.
  //
  // Always overwrite local.meta_rsp.attr_text so the stack-owned pointer
  // never escapes this function: on success it points at our malloc'd
  // copy, on failure (zero-length, malloc returns NULL, or any non-
  // metadata event that happens to alias the union) it is NULL.  The
  // handler does free(text) unconditionally, and free(NULL) is a no-op.
  if (event == ESP_AVRC_CT_METADATA_RSP_EVT) {
    uint8_t *copy = NULL;
    if (param->meta_rsp.attr_text && param->meta_rsp.attr_length > 0) {
      copy = malloc((size_t)param->meta_rsp.attr_length + 1);
      if (copy) {
        memcpy(copy, param->meta_rsp.attr_text,
               (size_t)param->meta_rsp.attr_length);
        copy[param->meta_rsp.attr_length] = '\0';
      }
    }
    local.meta_rsp.attr_text = copy;
  }
#ifdef BT_COVER_ART
  // The same for a piece of cover art.
  if (event == ESP_AVRC_CT_COVER_ART_DATA_EVT) {
    uint8_t *copy = NULL;
    if (param->cover_art_data.p_data && param->cover_art_data.data_len > 0) {
      copy = malloc(param->cover_art_data.data_len);
      if (copy) {
        memcpy(copy, param->cover_art_data.p_data,
               param->cover_art_data.data_len);
      }
    }
    local.cover_art_data.p_data = copy;
    if (!copy) {
      local.cover_art_data.data_len = 0;
    }
  }
#endif

  // Not dispatched: the copy is still ours.
  if (!bt_app_work_dispatch(bt_avrc_ct_evt_handler, (uint16_t)event, &local,
                            sizeof(esp_avrc_ct_cb_param_t))) {
    if (event == ESP_AVRC_CT_METADATA_RSP_EVT) {
      free(local.meta_rsp.attr_text);
    }
#ifdef BT_COVER_ART
    if (event == ESP_AVRC_CT_COVER_ART_DATA_EVT) {
      free(local.cover_art_data.p_data);
    }
#endif
  }
}

/* ========================================================================== */
/* AVRCP Target — handle volume commands from source device                   */
/* ========================================================================== */

// Apply an AVRCP volume (0-127, mapped to -30..0 dB) to the software gain,
// and return it in dB. The bottom of the phone's slider is silence in
// software rather than just -30 dB.
static float bt_apply_volume(uint8_t volume) {
  float volume_db = ((float)volume / 127.0f) * 30.0f - 30.0f;
  atomic_store(
      &s_volume_q15,
      volume == 0 ? 0 : (int32_t)(32768.0f * powf(10.0f, volume_db / 20.0f)));
  return volume_db;
}

static void bt_avrc_tg_evt_handler(uint16_t event, void *param) {
  esp_avrc_tg_cb_param_t *tg = (esp_avrc_tg_cb_param_t *)param;

  switch (event) {
  case ESP_AVRC_TG_CONNECTION_STATE_EVT:
    ESP_LOGI(TAG, "AVRC TG %s",
             tg->conn_stat.connected ? "connected" : "disconnected");
    break;

  case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
    uint8_t volume = tg->set_abs_vol.volume; // 0-127
    s_avrc_volume = volume;
    ESP_LOGD(TAG, "Set absolute volume: %d/127", volume);

    // dac_set_volume does I2C — safe here because bt_app_task dispatches
    // sequentially, but keep it lightweight
    bt_apply_volume(volume);
    break;
  }

  case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
    if (tg->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
      // Respond with current volume (interim response)
      esp_avrc_rn_param_t rn_param;
      rn_param.volume = s_avrc_volume;
      esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE,
                              ESP_AVRC_RN_RSP_INTERIM, &rn_param);
      s_vol_ntf_pending = true;
    }
    break;

  default:
    break;
  }
}

static void bt_avrc_tg_cb(esp_avrc_tg_cb_event_t event,
                          esp_avrc_tg_cb_param_t *param) {
  bt_app_work_dispatch(bt_avrc_tg_evt_handler, (uint16_t)event, param,
                       sizeof(esp_avrc_tg_cb_param_t));
}

/* ========================================================================== */
/* GAP callback                                                               */
/* ========================================================================== */

static void bt_gap_cb(esp_bt_gap_cb_event_t event,
                      esp_bt_gap_cb_param_t *param) {
  switch (event) {
  case ESP_BT_GAP_AUTH_CMPL_EVT:
    // Paired, refused or timed out: nothing left to confirm.
    portENTER_CRITICAL(&s_pair_lock);
    s_pair_pending = false;
    portEXIT_CRITICAL(&s_pair_lock);
    if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
      ESP_LOGI(TAG, "Auth success: %s", param->auth_cmpl.device_name);
      name_store(param->auth_cmpl.bda,
                 (const char *)param->auth_cmpl.device_name);
      devices_refresh();
    } else {
      ESP_LOGW(TAG, "Auth failed: status=%d", param->auth_cmpl.stat);
    }
    break;

  case ESP_BT_GAP_CFM_REQ_EVT:
#ifdef CONFIG_BT_SSP_CONFIRM_ON_DEVICE
    portENTER_CRITICAL(&s_pair_lock);
    memcpy(s_pair_bda, param->cfm_req.bda, sizeof(s_pair_bda));
    s_pair_number = param->cfm_req.num_val;
    s_pair_pending = true;
    portEXIT_CRITICAL(&s_pair_lock);
    ESP_LOGI(TAG, "SSP confirm request (num=%06" PRIu32 "), asking the user",
             param->cfm_req.num_val);
#else
    ESP_LOGI(TAG, "SSP confirm request (num=%" PRIu32 "), auto-accepting",
             param->cfm_req.num_val);
    esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
#endif
    break;

  case ESP_BT_GAP_PIN_REQ_EVT:
    ESP_LOGI(TAG, "Legacy PIN request");
    break;

  case ESP_BT_GAP_KEY_NOTIF_EVT:
    ESP_LOGI(TAG, "SSP passkey notify: %" PRIu32, param->key_notif.passkey);
    break;

  case ESP_BT_GAP_KEY_REQ_EVT:
    ESP_LOGI(TAG, "SSP passkey request");
    break;

  case ESP_BT_GAP_MODE_CHG_EVT:
    ESP_LOGD(TAG, "GAP mode changed to %d", param->mode_chg.mode);
    break;

  case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
    if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
      name_store(param->read_rmt_name.bda,
                 (const char *)param->read_rmt_name.rmt_name);
      devices_refresh();
    }
    break;

  case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
    devices_refresh();
    break;

  default:
    break;
  }
}

/* ========================================================================== */
/* Stack-up handler — called when Bluedroid is (re-)enabled                   */
/* ========================================================================== */

// Register the GAP/AVRC/A2DP profiles.  Shared by the initial stack-up path
// and bt_a2dp_sink_resume(), so a suspend/resume cycle re-registers the L2CAP
// PSMs cleanly instead of relying on them surviving esp_bluedroid_disable().
static void bt_register_profiles(void) {
  // GAP
  esp_bt_gap_register_callback(bt_gap_cb);

  // (Re-)apply the advertised device name.  Required after a resume because
  // the name does not survive esp_bluedroid_disable().
  if (s_device_name[0] != '\0') {
    esp_bt_gap_set_device_name(s_device_name);
  }

#ifdef CONFIG_BT_SSP_ENABLED
  // Secure Simple Pairing — numeric comparison for BT 2.1+ devices
  esp_bt_sp_param_t param_type = ESP_BT_SP_IOCAP_MODE;
  esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
  esp_bt_gap_set_security_param(param_type, &iocap, sizeof(uint8_t));
#endif

  // Legacy Pairing — fixed PIN from Kconfig
  esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_FIXED;
  esp_bt_pin_code_t pin_code;
  const char *pin_str = CONFIG_BT_PIN_CODE;
  uint8_t pin_len = strlen(pin_str);
  if (pin_len > ESP_BT_PIN_CODE_LEN) {
    pin_len = ESP_BT_PIN_CODE_LEN;
  }
  // Length-delimited, not a C string.
  // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
  memcpy(pin_code, pin_str, pin_len);
  esp_bt_gap_set_pin(pin_type, pin_len, pin_code);
  ESP_LOGI(TAG, "BT PIN set (%d digits)", pin_len);

  // AVRC Controller (to get metadata from source)
  esp_avrc_ct_register_callback(bt_avrc_ct_cb);
  esp_avrc_ct_init();

  // AVRC Target (to receive volume commands)
  esp_avrc_tg_register_callback(bt_avrc_tg_cb);
  esp_avrc_tg_init();
  esp_avrc_rn_evt_cap_mask_t evt_set = {0};
  evt_set.bits = (1 << ESP_AVRC_RN_VOLUME_CHANGE);
  esp_avrc_tg_set_rn_evt_cap(&evt_set);

  // A2DP Sink
  esp_a2d_register_callback(bt_a2dp_cb);
#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
  // The stream endpoints follow once the profile reports itself up
  // (ESP_A2D_PROF_STATE_EVT): until then registering them is refused.
  esp_a2d_sink_init();
#else
  esp_a2d_sink_register_data_callback(bt_a2dp_data_cb);
  esp_a2d_sink_init();
#endif
}

// Deregister the profiles before suspending so their L2CAP PSMs (0x0019 AVDTP,
// 0x0017 AVCTP) are torn down cleanly rather than during bluedroid disable.
// Order matters: Bluedroid requires AVRC (TG then CT) to be deinited *before*
// A2DP, otherwise it logs "AVRC should deinit in advance of A2DP".
static void bt_deinit_profiles(void) {
  esp_avrc_tg_deinit();
  esp_avrc_ct_deinit();
  esp_a2d_sink_deinit();
}

// Apply the saved connectable/discoverable preference.  Assumes bluedroid is
// enabled and the profiles are registered.
static void bt_apply_scan_mode(void) {
  if (!s_bt_discoverable) {
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  } else if (s_user_visible) {
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
  } else {
    // Hidden from new phones, open to paired ones.
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  }
}

// Push the saved BT volume to the DAC (falls back to 64 / -15 dB if none
// stored).  Applied on stack-up and on resume, so the first A2DP playback
// after a suspend/resume cycle starts at the correct level instead of whatever
// AirPlay last set, without waiting for an AVRCP volume update.
static void bt_restore_saved_volume(void) {
  uint8_t saved_vol;
  if (settings_get_bt_volume(&saved_vol) == ESP_OK) {
    s_avrc_volume = saved_vol;
  }
  float volume_db = bt_apply_volume(s_avrc_volume);
  ESP_LOGI(TAG, "BT volume restored: %d/127 (%.1f dB)", s_avrc_volume,
           volume_db);
}

static void bt_stack_evt_handler(uint16_t event, void *param) {
  (void)param;

  if (event != BT_APP_EVT_STACK_UP) {
    return;
  }

  ESP_LOGI(TAG, "BT stack up, initializing profiles");

  bt_register_profiles();

  // Apply saved discoverable state
  bt_apply_scan_mode();
  devices_refresh();

  // Restore saved BT volume (falls back to 64 / -15 dB if none stored)
  bt_restore_saved_volume();

  ESP_LOGI(TAG, "BT A2DP sink ready, waiting for connections");
}

/* ========================================================================== */
/* Public API                                                                 */
/* ========================================================================== */

// Controller + Bluedroid bring-up.  Shared by first init and by resume, which
// has to rebuild both because suspend deinitialises them to hand their task
// stacks back to the internal-DRAM heap.  Unwinds itself on failure so the
// caller never has to reason about a half-built stack.
static esp_err_t bt_stack_up(void) {
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  esp_err_t err = esp_bt_controller_init(&bt_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "BT controller init failed: %s", esp_err_to_name(err));
    return err;
  }

  err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "BT controller enable failed: %s", esp_err_to_name(err));
    esp_bt_controller_deinit();
    return err;
  }

  esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
#ifndef CONFIG_BT_SSP_ENABLED
  bluedroid_cfg.ssp_en = false; // Disable SSP to force legacy PIN pairing
#endif
  err = esp_bluedroid_init_with_cfg(&bluedroid_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Bluedroid init failed: %s", esp_err_to_name(err));
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    return err;
  }

  err = esp_bluedroid_enable();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Bluedroid enable failed: %s", esp_err_to_name(err));
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    return err;
  }
  return ESP_OK;
}

esp_err_t bt_a2dp_sink_init(const char *device_name,
                            bt_a2dp_state_cb_t state_cb) {
  s_state_cb = state_cb;
  s_user_visible = settings_bt_visible();

  ESP_LOGI(TAG, "Initializing Bluetooth A2DP Sink: %s", device_name);

  // Release BLE memory — we only need Classic BT.  Irreversible, so it stays
  // out of bt_stack_up() and is never repeated on resume.
  ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

  esp_err_t err = bt_stack_up();
  if (err != ESP_OK) {
    return err;
  }

  // Save the device name so it can be re-applied after a suspend/resume; the
  // stack-up profile registration (bt_register_profiles) applies it.
  snprintf(s_device_name, sizeof(s_device_name), "%s", device_name);
  esp_bt_gap_set_device_name(device_name);

#ifdef CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
  err = dec_init();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start the A2DP decoder");
    return err;
  }
#endif

  // Create the BT app task and event queue
  s_bt_task_queue = xQueueCreate(BT_TASK_QLEN, sizeof(bt_app_msg_t));
  if (s_bt_task_queue == NULL) {
    ESP_LOGE(TAG, "Failed to create BT task queue");
    return ESP_ERR_NO_MEM;
  }

  BaseType_t ret =
      task_create_spiram(bt_app_task, "bt_app", BT_TASK_STACK, NULL,
                         BT_TASK_PRIO, &s_bt_task_handle, NULL);
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create BT app task");
    return ESP_ERR_NO_MEM;
  }

  // Dispatch stack-up event to app task
  bt_app_work_dispatch(bt_stack_evt_handler, BT_APP_EVT_STACK_UP, NULL, 0);

  return ESP_OK;
}

bool bt_a2dp_sink_is_connected(void) {
  return s_connected;
}

void bt_a2dp_sink_set_discoverable(bool discoverable) {
  s_bt_discoverable = discoverable;
  if (s_connected || s_bt_suspended) {
    // Suspended: only the saved preference is updated; the scan mode is
    // re-applied by bt_a2dp_sink_resume().
    return;
  }
  ESP_LOGI(TAG, "BT discoverable %s", discoverable ? "enabled" : "disabled");
  bt_apply_scan_mode();
}

bool bt_a2dp_sink_is_suspended(void) {
  return s_bt_suspended;
}

// Longest we will wait for the stack teardown to be reflected in the heap, and
// how often we re-check.  Two consecutive identical readings end the wait.
#define BT_REAP_TIMEOUT_MS 500
#define BT_REAP_POLL_MS    10

/* The deinit calls return before the memory is actually usable again: a task
 * that deletes itself, or one pinned to the other core, has its stack and TCB
 * freed by that core's idle task, and those blocks are what turn ~40 KB of
 * free DRAM into an 11 KB largest block.  Callers suspend precisely to get a
 * contiguous stack out of it, so wait for the reap to settle instead of
 * handing back a heap that is still coming apart. */
static void bt_wait_for_heap_reclaim(void) {
  const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  size_t previous = 0;
  for (int waited = 0; waited < BT_REAP_TIMEOUT_MS; waited += BT_REAP_POLL_MS) {
    vTaskDelay(pdMS_TO_TICKS(BT_REAP_POLL_MS));
    size_t largest = heap_caps_get_largest_free_block(caps);
    if (largest == previous) {
      break;
    }
    previous = largest;
  }
  ESP_LOGI(TAG, "BT released: %u DRAM free, %u largest",
           (unsigned)heap_caps_get_free_size(caps),
           (unsigned)heap_caps_get_largest_free_block(caps));
}

static esp_err_t bt_suspend_locked(void) {
  if (s_bt_suspended) {
    return ESP_OK;
  }
  if (s_connected) {
    // A phone is actively streaming over BT — don't pull the radio out from
    // under it.  (Shouldn't happen while AirPlay is the active source.)
    ESP_LOGW(TAG, "Not suspending BT: A2DP device connected");
    return ESP_ERR_INVALID_STATE;
  }

  ESP_LOGI(TAG, "Suspending Bluetooth radio (freeing airtime for WiFi)");
  // Stop accepting connections before tearing the radio down.
  esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

  // Deregister profiles first so their L2CAP PSMs are removed cleanly (avoids
  // the "PSM not found for deregistration" warnings during bluedroid disable).
  bt_deinit_profiles();

  // Re-check after tearing down the A2DP/AVRC profiles: a device may have
  // completed its connection during the scan-mode/deinit window (between the
  // initial s_connected check and here).  Now that the profiles are gone no
  // new connection can complete, so if one did, abort the suspend and restore
  // the profiles rather than disabling the radio out from under a live link.
  if (s_connected) {
    ESP_LOGW(TAG, "BT connected mid-suspend — aborting, restoring profiles");
    bt_register_profiles();
    bt_apply_scan_mode();
    return ESP_ERR_INVALID_STATE;
  }

  esp_err_t err = esp_bluedroid_disable();
  if (err != ESP_OK) {
    // Bluedroid is still enabled; re-register the profiles we just tore down
    // so BT stays functional rather than being left half-dismantled.
    ESP_LOGE(TAG, "bluedroid disable failed: %s — restoring profiles",
             esp_err_to_name(err));
    bt_register_profiles();
    bt_apply_scan_mode();
    return err;
  }
  err = esp_bt_controller_disable();
  if (err != ESP_OK) {
    // Roll bluedroid back up and re-register the profiles so BT is restored to
    // a working, non-suspended state instead of being bricked until reboot.
    ESP_LOGE(TAG, "controller disable failed: %s — rolling back",
             esp_err_to_name(err));
    if (esp_bluedroid_enable() == ESP_OK) {
      bt_register_profiles();
      bt_apply_scan_mode();
    } else {
      ESP_LOGE(TAG, "bluedroid re-enable failed during rollback — "
                    "BT unavailable until reboot");
    }
    return err;
  }

  // Disabling only parks the radio.  The Bluedroid BTU/BTC and controller task
  // stacks are internal DRAM and are returned only by deinit — which is the
  // whole point of suspending, since AirPlay's receive and decode tasks need
  // that DRAM and cannot allocate it from SPIRAM.
  esp_bluedroid_deinit();
  esp_bt_controller_deinit();

  s_bt_suspended = true;
  bt_wait_for_heap_reclaim();
  return ESP_OK;
}

static esp_err_t bt_resume_locked(void) {
  if (!s_bt_suspended) {
    return ESP_OK;
  }

  ESP_LOGI(TAG, "Resuming Bluetooth radio");
  esp_err_t err = bt_stack_up();
  if (err != ESP_OK) {
    return err;
  }

  s_bt_suspended = false;
  // Re-register the profiles torn down in suspend, restore the connectable/
  // discoverable state, and re-apply the saved BT volume to the DAC (AirPlay
  // may have changed it) so post-resume A2DP starts at the right level.
  bt_register_profiles();
  bt_apply_scan_mode();
  devices_refresh();
  bt_restore_saved_volume();
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Suspend/resume mutate the Bluedroid stack (profile deinit/init, controller
// enable/disable).  They must not run directly on the caller's (coex) task
// because bt_app_task keeps dispatching A2DP/AVRC handlers — tearing the stack
// down or rebuilding it under an in-flight callback races them.  Instead run
// the operation on bt_app_task itself (the same serialised queue that stack-up
// uses) and block the caller until it finishes, returning its result.
// ---------------------------------------------------------------------------
typedef struct {
  esp_err_t (*fn)(void);
  esp_err_t result;
  SemaphoreHandle_t done;
} bt_sync_op_t;

// Only ever one op is in flight: bt_run_on_app_task blocks until it completes,
// and its sole caller (the coex task) issues them serially.
static bt_sync_op_t *s_pending_op;

static void bt_sync_op_runner(uint16_t event, void *param) {
  (void)event;
  (void)param;
  bt_sync_op_t *op = s_pending_op;
  op->result = op->fn();
  xSemaphoreGive(op->done);
}

static esp_err_t bt_run_on_app_task(esp_err_t (*fn)(void)) {
  if (!s_bt_task_queue) {
    return ESP_ERR_INVALID_STATE;
  }
  // If somehow invoked from bt_app_task itself, run inline — dispatching to our
  // own queue and then blocking on it would dead-lock.
  if (xTaskGetCurrentTaskHandle() == s_bt_task_handle) {
    return fn();
  }

  bt_sync_op_t op = {.fn = fn, .result = ESP_FAIL, .done = NULL};
  op.done = xSemaphoreCreateBinary();
  if (!op.done) {
    return ESP_ERR_NO_MEM;
  }
  s_pending_op = &op;
  if (!bt_app_work_dispatch(bt_sync_op_runner, 0, NULL, 0)) {
    vSemaphoreDelete(op.done);
    return ESP_FAIL;
  }
  xSemaphoreTake(op.done, portMAX_DELAY);
  vSemaphoreDelete(op.done);
  return op.result;
}

esp_err_t bt_a2dp_sink_suspend(void) {
  return bt_run_on_app_task(bt_suspend_locked);
}

esp_err_t bt_a2dp_sink_resume(void) {
  return bt_run_on_app_task(bt_resume_locked);
}

// ============================================================================
// AVRCP passthrough commands for hardware button control
// ============================================================================

static void send_passthrough(uint8_t key_code) {
  if (!s_connected) {
    return;
  }
  esp_avrc_ct_send_passthrough_cmd(0, key_code, ESP_AVRC_PT_CMD_STATE_PRESSED);
  vTaskDelay(pdMS_TO_TICKS(50));
  esp_avrc_ct_send_passthrough_cmd(0, key_code, ESP_AVRC_PT_CMD_STATE_RELEASED);
}

void bt_a2dp_sink_disconnect(void) {
  if (s_connected) {
    esp_a2d_sink_disconnect(s_peer);
  }
}

int bt_a2dp_sink_devices(bt_a2dp_device_t *out, int max) {
  portENTER_CRITICAL(&s_dev_lock);
  const int n = s_device_count < max ? s_device_count : max;
  memcpy(out, s_devices, sizeof(out[0]) * (size_t)n);
  portEXIT_CRITICAL(&s_dev_lock);
  return n;
}

esp_err_t bt_a2dp_sink_forget(const uint8_t addr[6]) {
  if (s_bt_suspended) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_bd_addr_t bda;
  memcpy(bda, addr, sizeof(bda));
  if (s_connected && memcmp(bda, s_peer, sizeof(bda)) == 0) {
    esp_a2d_sink_disconnect(bda);
  }
  name_erase(bda);
  ESP_LOGI(TAG, "Forgetting %02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1],
           bda[2], bda[3], bda[4], bda[5]);
  return esp_bt_gap_remove_bond_device(bda);
}

void bt_a2dp_sink_set_visible(bool visible) {
  s_user_visible = visible;
  settings_set_bt_visible(visible);
  if (!s_connected && !s_bt_suspended) {
    bt_apply_scan_mode();
  }
}

void bt_a2dp_sink_set_name(const char *device_name) {
  snprintf(s_device_name, sizeof(s_device_name), "%s", device_name);
  // While suspended the stack is down; bt_register_profiles() applies the
  // name when it comes back.
  if (!s_bt_suspended &&
      esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
    esp_bt_gap_set_device_name(s_device_name);
  }
}

bool bt_a2dp_sink_pairing_pending(uint32_t *number) {
  portENTER_CRITICAL(&s_pair_lock);
  const bool pending = s_pair_pending;
  if (pending && number) {
    *number = s_pair_number;
  }
  portEXIT_CRITICAL(&s_pair_lock);
  return pending;
}

void bt_a2dp_sink_pairing_reply(bool accept) {
  esp_bd_addr_t bda;
  portENTER_CRITICAL(&s_pair_lock);
  const bool pending = s_pair_pending;
  s_pair_pending = false;
  memcpy(bda, s_pair_bda, sizeof(bda));
  portEXIT_CRITICAL(&s_pair_lock);
  if (!pending) {
    return;
  }
  ESP_LOGI(TAG, "Pairing %s by the user", accept ? "accepted" : "refused");
  esp_bt_gap_ssp_confirm_reply(bda, accept);
}

void bt_a2dp_send_playpause(void) {
  if (s_avrc_playing) {
    send_passthrough(ESP_AVRC_PT_CMD_PAUSE);
    ESP_LOGI(TAG, "AVRCP: pause");
  } else {
    send_passthrough(ESP_AVRC_PT_CMD_PLAY);
    ESP_LOGI(TAG, "AVRCP: play");
  }
}

void bt_a2dp_send_next(void) {
  send_passthrough(ESP_AVRC_PT_CMD_FORWARD);
  ESP_LOGI(TAG, "AVRCP: next");
}

void bt_a2dp_send_prev(void) {
  send_passthrough(ESP_AVRC_PT_CMD_BACKWARD);
  ESP_LOGI(TAG, "AVRCP: prev");
}

/**
 * Notify the source (phone) that local volume changed via AVRCP TG.
 * Only sends if the phone previously registered for the notification.
 */
static void notify_volume_changed(void) {
  if (s_vol_ntf_pending) {
    esp_avrc_rn_param_t rn_param;
    rn_param.volume = s_avrc_volume;
    esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED,
                            &rn_param);
    s_vol_ntf_pending = false;
  }
}

void bt_a2dp_send_volume_up(void) {
  // Adjust local AVRCP volume by ~10 units (≈3 dB equivalent)
  uint8_t new_vol = s_avrc_volume;
  if (new_vol <= 117) {
    new_vol += 10;
  } else {
    new_vol = 127;
  }
  s_avrc_volume = new_vol;
  bt_apply_volume(new_vol);
  notify_volume_changed();
  ESP_LOGI(TAG, "AVRCP: volume up -> %d/127", new_vol);
}

void bt_a2dp_send_volume_down(void) {
  uint8_t new_vol = s_avrc_volume;
  if (new_vol >= 10) {
    new_vol -= 10;
  } else {
    new_vol = 0;
  }
  s_avrc_volume = new_vol;
  bt_apply_volume(new_vol);
  notify_volume_changed();
  ESP_LOGI(TAG, "AVRCP: volume down -> %d/127", new_vol);
}
