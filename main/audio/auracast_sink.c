#include "auracast_sink.h"

#include <stdio.h>
#include <string.h>

#include "audio_output.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "playback_control.h"
#include "playback_events.h"
#include "wifi.h"

static const char *TAG = "auracast";

#define NVS_NS      "auracast"
#define NVS_ENABLED "on"
#define NVS_TARGET  "id"
#define NVS_CODE    "code"

// PCM between the decoder (sink task) and the playback task: 340 ms at
// 48 kHz. Playing starts once TARGET_MS is buffered; LOW_MS covers the
// 25 ms an SDU may be late before bis_sink conceals it. Audio arrives in
// bursts (a frame per SDU, concealed ones in a run), so the level is judged
// by its low point over each WINDOW_MS, just before a burst lands, and held
// near LOW_MS by dropping or repeating one frame per window. That follows
// the drift between the broadcaster's and the I2S clock up to ~80 ppm.
#define RING_FRAMES 16384
#define TARGET_MS   50
#define LOW_MS      40
#define BAND_MS     6
#define WINDOW_MS   250
// Far too much buffered (the output stalled while the decoder went on):
// drop back to LOW_MS at once rather than over minutes.
#define SKIP_MS 50

static int16_t *s_ring;                  // interleaved stereo
static volatile uint32_t s_head, s_tail; // frames, free running
static volatile uint32_t s_rate = 48000;

static volatile bool s_enabled;
static volatile int32_t s_target = -1;
static volatile uint32_t s_blocked;
static volatile bool s_claimed;
static bool s_primed;
static uint32_t s_win_frames, s_win_low; // the current window
static uint32_t s_underruns, s_drops, s_repeats, s_skips;
static char s_name[33];
// The decoded audio, measured per second per channel: level and the
// frequency its zero crossings give, so a test tone can be checked remotely.
static uint32_t s_meas_n, s_meas_zc[2];
static uint64_t s_meas_sq[2];
static int16_t s_meas_prev[2];
static volatile uint32_t s_rms[2], s_freq_hz[2];
static TaskHandle_t s_task;

// Square root, rounded down.
static uint32_t isqrt64(uint64_t v) {
  uint32_t r = 0;
  for (uint32_t bit = 1u << 15; bit; bit >>= 1) {
    if ((uint64_t)(r | bit) * (r | bit) <= v) {
      r |= bit;
    }
  }
  return r;
}

// ---- PCM ring
// -------------------------------------------------------------------

static uint32_t target_frames(void) {
  return s_rate * TARGET_MS / 1000;
}

// Decoder side (bis_sink's task).
static void on_pcm(void *ctx, const int16_t *pcm, size_t frames,
                   uint32_t rate) {
  if (rate != s_rate) {
    s_rate = rate;
  }
  for (size_t i = 0; i < frames; i++) {
    for (int c = 0; c < 2; c++) {
      int16_t v = pcm[2 * i + c];
      s_meas_sq[c] += (uint64_t)((int32_t)v * v);
      s_meas_zc[c] += (v >= 0) != (s_meas_prev[c] >= 0);
      s_meas_prev[c] = v;
    }
    if (++s_meas_n == rate) {
      for (int c = 0; c < 2; c++) {
        s_rms[c] = isqrt64(s_meas_sq[c] / rate);
        s_freq_hz[c] = s_meas_zc[c] / 2;
        s_meas_zc[c] = 0;
        s_meas_sq[c] = 0;
      }
      s_meas_n = 0;
    }
  }
  uint32_t head = s_head;
  if (!s_claimed) {
    // Nobody reads: keep just the newest target's worth, so playing starts
    // on fresh audio.
    uint32_t keep = target_frames();
    if (frames > keep) {
      keep = frames;
    }
    if (head - s_tail + frames > keep) {
      s_tail = head + frames - keep;
    }
  }
  for (size_t i = 0; i < frames; i++) {
    if (head - s_tail >= RING_FRAMES) {
      break; // full: the reader has stalled
    }
    uint32_t at = (head % RING_FRAMES) * 2;
    s_ring[at] = pcm[2 * i];
    s_ring[at + 1] = pcm[2 * i + 1];
    head++;
  }
  s_head = head;
}

// Playback task side (audio_output_source_fn).
static size_t ring_read(int16_t *buf, size_t frames) {
  uint32_t tail = s_tail;
  uint32_t fill = s_head - tail;
  uint32_t target = target_frames();
  if (!s_primed) {
    if (fill < target) {
      return 0;
    }
    s_primed = true;
    s_win_frames = 0;
    s_win_low = fill;
  }
  if (fill == 0) {
    s_primed = false;
    s_underruns++;
    return 0;
  }
  if (fill < s_win_low) {
    s_win_low = fill;
  }
  int adjust = 0;
  s_win_frames += frames;
  if (s_win_frames >= s_rate * WINDOW_MS / 1000) {
    uint32_t low = s_rate * LOW_MS / 1000, band = s_rate * BAND_MS / 1000;
    if (s_win_low > low + s_rate * SKIP_MS / 1000) {
      uint32_t excess = s_win_low - low;
      tail += excess;
      fill -= excess;
      s_skips++;
    } else if (s_win_low > low + band && fill > frames + 1) {
      adjust = 1; // the broadcaster runs fast: skip a frame
    } else if (s_win_low + band < low) {
      adjust = -1; // it runs slow: play one twice
    }
    s_win_frames = 0;
    s_win_low = fill;
  }
  size_t n = frames < fill ? frames : fill;
  size_t take = adjust < 0 && n > 1 ? n - 1 : n;
  for (size_t i = 0; i < take; i++) {
    uint32_t at = ((tail + i) % RING_FRAMES) * 2;
    buf[2 * i] = s_ring[at];
    buf[2 * i + 1] = s_ring[at + 1];
  }
  if (take < n) {
    buf[2 * take] = buf[2 * take - 2];
    buf[2 * take + 1] = buf[2 * take - 1];
    s_repeats++;
  }
  tail += take;
  if (adjust > 0) {
    tail++;
    s_drops++;
  }
  s_tail = tail;
  return n;
}

// ---- output ownership
// -------------------------------------------------------------

// Muted when a broadcast dropped out on its own: the mute outlives the
// source change that its release makes, and is put back on the next claim.
static bool s_keep_mute;

static void claim(void) {
  ESP_LOGI(TAG, "playing \"%s\" (%lu Hz)", s_name, (unsigned long)s_rate);
  s_primed = false;
  // From here on only the reader moves the tail.
  s_claimed = true;
  audio_output_set_source_rate((int)s_rate);
  audio_output_set_source(ring_read);
  audio_output_start();
  playback_events_emit(PLAYBACK_SOURCE_AURACAST, PLAYBACK_EVENT_CONNECTED,
                       NULL);
  playback_control_set_source(PLAYBACK_SOURCE_AURACAST);
  playback_event_data_t meta = {0};
  strncpy(meta.metadata.title, s_name[0] ? s_name : "Auracast",
          sizeof(meta.metadata.title) - 1);
  strncpy(meta.metadata.artist, "Auracast", sizeof(meta.metadata.artist) - 1);
  playback_events_emit(PLAYBACK_SOURCE_AURACAST, PLAYBACK_EVENT_METADATA,
                       &meta);
  playback_events_emit(PLAYBACK_SOURCE_AURACAST, PLAYBACK_EVENT_PLAYING, NULL);
  if (s_keep_mute) {
    s_keep_mute = false;
    playback_control_set_muted(true); // reports the pause itself
  }
}

static void release(void) {
  if (!s_claimed) {
    return;
  }
  ESP_LOGI(TAG, "output released");
  s_keep_mute = playback_control_is_muted() && s_enabled && !s_blocked;
  audio_output_set_source(NULL);
  audio_output_stop(); // joins the playback task: no read is in flight
  playback_events_emit(PLAYBACK_SOURCE_AURACAST, PLAYBACK_EVENT_DISCONNECTED,
                       NULL);
  playback_control_set_source(playback_events_active_source());
  // Last: an AirPlay takeover waits for this flag and then claims the
  // controls, which the fallback above would otherwise overwrite.
  s_claimed = false;
}

// ---- control task
// -------------------------------------------------------------------

static void control_task(void *arg) {
  bool running = false;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50) ? pdMS_TO_TICKS(50) : 1);
    bool want = s_enabled && !s_blocked;
    if (!want) {
      release();
      if (running) {
        bis_sink_stop();
        running = false;
      }
      continue;
    }
    if (!running) {
      bis_sink_play(s_target);
      running = true;
    }
    // Full priority only once Wi-Fi is connected: a scan or an association
    // needs the radio for longer stretches than the BIS events leave it.
    bis_ctrl_set_high_priority(wifi_is_connected());
    bis_sink_status_t st;
    bis_sink_status(&st);
    if (st.state == BIS_SINK_STREAMING) {
      snprintf(s_name, sizeof(s_name), "%s", st.source.name);
      if (!s_claimed && s_head - s_tail >= target_frames()) {
        claim();
      }
    } else {
      // Gone for a while (resyncing): let the output go, so nothing claims
      // to be playing.
      if (s_claimed && s_head == s_tail) {
        release();
      }
    }
  }
}

// ---- settings
// ---------------------------------------------------------------------------

static esp_err_t nvs_put(const char *key, int32_t v) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err == ESP_OK) {
    err = nvs_set_i32(h, key, v);
    if (err == ESP_OK) {
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  return err;
}

static void load_settings(void) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
    return;
  }
  int32_t v;
  if (nvs_get_i32(h, NVS_ENABLED, &v) == ESP_OK) {
    s_enabled = v != 0;
  }
  if (nvs_get_i32(h, NVS_TARGET, &v) == ESP_OK) {
    s_target = v;
  }
  uint8_t code[16];
  size_t len = sizeof(code);
  if (nvs_get_blob(h, NVS_CODE, code, &len) == ESP_OK && len) {
    bis_sink_set_code(code, len);
  }
  nvs_close(h);
}

esp_err_t auracast_sink_init(void) {
  s_ring = heap_caps_calloc(RING_FRAMES * 2, sizeof(int16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_ring) {
    return ESP_ERR_NO_MEM;
  }
  load_settings();
  const bis_sink_config_t cfg = {.pcm = on_pcm};
  esp_err_t err = bis_sink_init(&cfg);
  if (err != ESP_OK) {
    return err;
  }
  if (xTaskCreate(control_task, "auracast", 3072, NULL, 5, &s_task) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "ready, %s", s_enabled ? "enabled" : "disabled");
  return ESP_OK;
}

void auracast_sink_block(auracast_block_t why, bool blocked) {
  uint32_t b = s_blocked;
  s_blocked = blocked ? b | why : b & ~why;
  if (s_task) {
    xTaskNotifyGive(s_task);
  }
}

bool auracast_sink_enabled(void) {
  return s_enabled;
}

esp_err_t auracast_sink_set_enabled(bool enabled) {
  s_enabled = enabled;
  if (s_task) {
    xTaskNotifyGive(s_task);
  }
  return nvs_put(NVS_ENABLED, enabled);
}

int32_t auracast_sink_target(void) {
  return s_target;
}

esp_err_t auracast_sink_set_target(int32_t broadcast_id) {
  s_target = broadcast_id < 0 ? -1 : broadcast_id;
  if (s_enabled && !s_blocked) {
    bis_sink_play(s_target); // restarts on the new one
  }
  return nvs_put(NVS_TARGET, s_target);
}

esp_err_t auracast_sink_set_code(const uint8_t *code, size_t len) {
  if (len > 16) {
    return ESP_ERR_INVALID_ARG;
  }
  bis_sink_set_code(code, len);
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err == ESP_OK) {
    err =
        len ? nvs_set_blob(h, NVS_CODE, code, len) : nvs_erase_key(h, NVS_CODE);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
      err = ESP_OK;
    }
    if (err == ESP_OK) {
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  return err;
}

bool auracast_sink_has_code(void) {
  return bis_sink_has_code();
}

bool auracast_sink_playing(void) {
  return s_claimed;
}

void auracast_sink_status(auracast_sink_status_t *st) {
  memset(st, 0, sizeof(*st));
  st->enabled = s_enabled;
  st->playing = s_claimed;
  st->blocked = s_blocked;
  st->target = s_target;
  st->buffered_ms = (s_head - s_tail) * 1000 / (s_rate ? s_rate : 48000);
  st->underruns = s_underruns;
  st->drift_drops = s_drops;
  st->drift_repeats = s_repeats;
  st->skips = s_skips;
  st->rms = s_rms[0];
  st->freq_hz = s_freq_hz[0];
  st->rms_r = s_rms[1];
  st->freq_r_hz = s_freq_hz[1];
  bis_sink_status(&st->sink);
}

void auracast_sink_scan(void) {
  if (!s_claimed && (!s_enabled || s_blocked)) {
    bis_sink_scan();
  }
}
