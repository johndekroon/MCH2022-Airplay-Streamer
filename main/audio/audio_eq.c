// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_eq.h"

#include "settings.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "audio_eq"

#define CFG_PATH    "/spiffs/eq/sw_eq.cfg"
#define CFG_TMP     "/spiffs/eq/sw_eq.tmp"
#define CFG_MAGIC   0x51455753u /* "SWEQ" */
#define CFG_VERSION 1u

/* The rates the output actually switches between (AirPlay and most Sendspin
 * sources), designed whenever the model changes so a clock change
 * only has to pick one up. Anything else, e.g. Bluetooth at 32 kHz, is
 * designed when the clock gets there. */
static const uint32_t k_cached_rates[] = {44100, 48000};
#define CACHED_RATES (sizeof(k_cached_rates) / sizeof(k_cached_rates[0]))

/* Input gain changes (trim, mute) glide rather than step, like the
 * software volume in audio_output.c: ~5 ms time constant, snapped to the
 * target once within -100 dB of it. */
#define GAIN_GLIDE 0.00390625f /* 1/256 per frame */
#define GAIN_SNAP  1e-5f

/* Filter state below this, in 16-bit LSB, can no longer move the rounded
 * output. On silent input it is cleared, and a chain whose state is all
 * clear is at rest: silence in is silence out, with nothing to compute. */
#define REST_LEVEL 1e-3f

/* Stored chains. The header lets a build with different limits refuse the
 * file rather than read it crooked. */
typedef struct {
  uint32_t magic;
  uint32_t version;
  uint8_t channels;
  uint8_t slots;
  uint8_t ganged;
  uint8_t pad;
  bq_t bq[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
} cfg_file_t;

/* Transfer function of one section: {b0, b1, b2, a1, a2} with a0 == 1. */
typedef struct {
  double b0, b1, b2, a1, a2;
} biquad_t;

/* One section as run on the audio path: a trapezoidal state-variable filter
 * (Simper, "SvfLinearTrapOptimised2"), converted from the designed biquad.
 * Same transfer function, but its state stays well scaled at low corner
 * frequencies, where a float32 direct-form biquad adds several LSB of
 * rounding noise. */
typedef struct {
  float a1, a2, a3; /* integrator coefficients */
  float m0, m1, m2; /* output mix of input, band-pass and low-pass */
} svf_t;

typedef struct {
  bool active; /* false: leave the buffer untouched */
  uint8_t stages[AUDIO_EQ_CHANNELS];
  /* The chain slot each stage came from, so a section keeps its state when
   * the ones around it come and go. */
  uint8_t slot[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
  float in_gain[AUDIO_EQ_CHANNELS]; /* trim x mute */
  svf_t svf[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
} eq_config_t;

typedef struct {
  uint32_t rate;
  eq_config_t cfg;
} eq_design_t;

/* Buffer indices of the triple buffer below, and the flag marking the middle
 * one as not yet picked up. */
#define TB_INDEX 0x3
#define TB_FRESH 0x4

/* Everything off the per-sample path, in PSRAM. */
typedef struct {
  bq_t chain[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
  eq_design_t cache[CACHED_RATES];
  /* Hand-over to the writer. The designer fills tb[s_tb_back] and swaps it
   * into the middle (s_tb_mid); the writer swaps its own buffer back for
   * it. Neither side ever waits on the other or touches a buffer the other
   * holds. */
  eq_config_t tb[3];
} eq_model_t;

/* Model, owned by whoever holds s_mutex (the display's menu, audio tasks on a
 * clock change). A clock change stops the I2S clock and then waits on it, so no
 * flash I/O happens under it: s_save_mutex orders the level writes instead. */
static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_save_mutex;
static eq_model_t *s_model;
static bool s_ganged = true;
/* audio_eq_mix_t: the routing the writer applies ahead of the filters. */
static _Atomic int s_mix = AUDIO_EQ_MIX_STEREO;
static float s_trim_db[AUDIO_EQ_CHANNELS];
static bool s_mute[AUDIO_EQ_CHANNELS];
static uint32_t s_rate = CONFIG_OUTPUT_SAMPLE_RATE_HZ;
static int s_tb_back = 0;

static _Atomic int s_tb_mid = 1;

/* Writer side, touched only by the task writing to I2S: the design it is
 * running (in internal RAM, as it is read every sample), the integrator
 * state per channel and stage, and where each input gain has glided to. */
static int s_tb_front = 2;
static bool s_primed;
static eq_config_t s_live;
static float s_ic1[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
static float s_ic2[AUDIO_EQ_CHANNELS][AUDIO_EQ_SLOTS];
static float s_gain[AUDIO_EQ_CHANNELS] = {1.0f, 1.0f};
static bool s_resting;

/* Set by audio_eq_reset() from any task; the writer clears its own state. */
static atomic_bool s_reset_req;

/* ---------- design ---------- */

static biquad_t design_biquad(const bq_t *bq, double fs) {
  double c[5];
  bq_design(bq, fs, c);
  /* The designer emits the denominator already negated, as the TAS wants. */
  biquad_t out = {c[0], c[1], c[2], -c[3], -c[4]};
  return out;
}

static bool biquad_is_unity(const biquad_t *b) {
  return fabs(b->b0 - 1.0) < 1e-9 && fabs(b->b1) < 1e-9 && fabs(b->b2) < 1e-9 &&
         fabs(b->a1) < 1e-9 && fabs(b->a2) < 1e-9;
}

/*
 * Rewrite a digital biquad as the SVF above. Undoing the bilinear transform
 * with p = (1 - z^-1) / (1 + z^-1) turns the denominator into
 *   (1 - a1 + a2) p^2 + 2 (1 - a2) p + (1 + a1 + a2)
 * which, matched against the SVF's g^2 (s^2 + k s + 1) with p = g s, gives
 * g and k; the numerator likewise yields the output mix. Both p^2 and p^0
 * terms are positive exactly when the poles are inside the unit circle, so
 * this fails only for unstable or marginal sections.
 */
static bool biquad_to_svf(const biquad_t *b, svf_t *out) {
  double c = 1.0 - b->a1 + b->a2;
  double d = 1.0 + b->a1 + b->a2;
  if (!(c > 0.0) || !(d > 0.0) || !(fabs(b->a2) < 1.0)) {
    return false;
  }
  double g = sqrt(d / c);
  double k = (2.0 - 2.0 * b->a2) / (c * g);
  double n2 = (b->b0 - b->b1 + b->b2) / c;
  double n1 = (2.0 * b->b0 - 2.0 * b->b2) / c;
  double n0 = (b->b0 + b->b1 + b->b2) / c;

  double a1 = 1.0 / (1.0 + g * (g + k));
  double a2 = g * a1;
  out->a1 = (float)a1;
  out->a2 = (float)a2;
  out->a3 = (float)(g * a2);
  out->m0 = (float)n2;
  out->m1 = (float)(n1 / g - n2 * k);
  out->m2 = (float)(n0 / (g * g) - n2);
  return true;
}

/* Design both channels of the current model at @p rate into @p cfg. Boosts
 * play at full level: the DAC has no volume of its own to give a cut back, so
 * a track that clips is turned down by the listener. Caller holds s_mutex. */
static void design(uint32_t rate, eq_config_t *cfg) {
  memset(cfg, 0, sizeof(*cfg));
  const double fs = (double)rate;
  bool any_filter = false;

  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    const bq_t *chain = s_model->chain[s_ganged ? 0 : ch];
    for (int i = 0; i < AUDIO_EQ_SLOTS; i++) {
      if (chain[i].type == BQ_BYPASS) {
        continue;
      }
      biquad_t b = design_biquad(&chain[i], fs);
      if (biquad_is_unity(&b)) {
        continue; /* e.g. a 0 dB peak: nothing to run */
      }
      int n = cfg->stages[ch];
      if (!biquad_to_svf(&b, &cfg->svf[ch][n])) {
        ESP_LOGW(TAG, "ch %d slot %d is unstable at %" PRIu32 " Hz, bypassed",
                 ch, i, rate);
        continue;
      }
      cfg->slot[ch][n] = (uint8_t)i;
      cfg->stages[ch] = (uint8_t)(n + 1);
      any_filter = true;
    }
  }

  bool unity_gain = true;
  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    float db = s_trim_db[ch];
    cfg->in_gain[ch] = s_mute[ch] ? 0.0f : powf(10.0f, db / 20.0f);
    if (s_mute[ch] || db != 0.0f) {
      unity_gain = false;
    }
  }
  cfg->active = any_filter || !unity_gain;
}

/* Hand the design for s_rate to the writer, from the cache when it holds
 * that rate. Caller holds s_mutex. */
static void publish(void) {
  eq_config_t *back = &s_model->tb[s_tb_back];
  const eq_design_t *hit = NULL;
  for (size_t i = 0; i < CACHED_RATES; i++) {
    if (s_model->cache[i].rate == s_rate) {
      hit = &s_model->cache[i];
    }
  }
  if (hit != NULL) {
    memcpy(back, &hit->cfg, sizeof(*back));
  } else {
    design(s_rate, back);
  }
  ESP_LOGD(TAG, "%" PRIu32 " Hz: %d + %d sections", s_rate, back->stages[0],
           back->stages[1]);

  /* Whatever was in the middle is ours now: either the writer has already
   * swapped it for the buffer it was running, or it never saw it. */
  s_tb_back = atomic_exchange(&s_tb_mid, s_tb_back | TB_FRESH) & TB_INDEX;
}

/* The model changed: redesign every cached rate, then publish. Caller holds
 * s_mutex. */
static void redesign(void) {
  for (size_t i = 0; i < CACHED_RATES; i++) {
    eq_design_t *d = &s_model->cache[i];
    d->rate = k_cached_rates[i];
    design(d->rate, &d->cfg);
  }
  publish();
}

/* ---------- persistence ---------- */

static void chains_default(void) {
  s_ganged = true;
  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    for (int i = 0; i < AUDIO_EQ_SLOTS; i++) {
      bq_init_bypass(&s_model->chain[ch][i]);
    }
  }
}

/* Read and check the committed chains, without the mutex; NULL when there
 * are none to use. The caller frees the result. */
static cfg_file_t *chains_read(void) {
  FILE *f = fopen(CFG_PATH, "rb");
  if (!f) {
    return NULL;
  }
  cfg_file_t *cfg = calloc(1, sizeof(*cfg));
  if (!cfg) {
    fclose(f);
    return NULL;
  }
  size_t n = fread(cfg, 1, sizeof(*cfg), f);
  fclose(f);

  bool ok = n == sizeof(*cfg) && cfg->magic == CFG_MAGIC &&
            cfg->version == CFG_VERSION && cfg->channels == AUDIO_EQ_CHANNELS &&
            cfg->slots == AUDIO_EQ_SLOTS;
  for (int ch = 0; ok && ch < AUDIO_EQ_CHANNELS; ch++) {
    for (int i = 0; ok && i < AUDIO_EQ_SLOTS; i++) {
      ok = bq_validate(&cfg->bq[ch][i], NULL);
    }
  }
  if (!ok) {
    ESP_LOGW(TAG, "ignoring %s (%u bytes)", CFG_PATH, (unsigned)n);
    free(cfg);
    return NULL;
  }
  return cfg;
}

/* Put chains from chains_read() into the model; under the mutex. */
static void chains_apply(const cfg_file_t *cfg) {
  memcpy(s_model->chain, cfg->bq, sizeof(s_model->chain));
  s_ganged = cfg->ganged != 0;
}

typedef struct {
  float gain[SETTINGS_AMP_OUTPUTS];
  uint8_t mute[SETTINGS_AMP_OUTPUTS];
} levels_t;

/* Copy the levels out under the mutex, to write once it is released. */
static void levels_snapshot(levels_t *out) {
  memset(out, 0, sizeof(*out));
  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    out->gain[ch] = s_trim_db[ch];
    out->mute[ch] = s_mute[ch];
  }
}

static void levels_save(const levels_t *levels) {
  settings_set_amp_gain(levels->gain);
  settings_set_amp_mute(levels->mute);
}

static void levels_load(void) {
  float gain[SETTINGS_AMP_OUTPUTS];
  uint8_t mute[SETTINGS_AMP_OUTPUTS];
  if (settings_get_amp_gain(gain) == ESP_OK) {
    for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
      s_trim_db[ch] =
          fminf(fmaxf(gain[ch], AUDIO_EQ_TRIM_MIN_DB), AUDIO_EQ_TRIM_MAX_DB);
    }
  }
  if (settings_get_amp_mute(mute) == ESP_OK) {
    for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
      s_mute[ch] = mute[ch] != 0;
    }
  }
}

/* ---------- public API ---------- */

static esp_err_t model_alloc(void) {
  s_model = heap_caps_calloc(1, sizeof(*s_model),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (s_model == NULL) {
    return ESP_ERR_NO_MEM;
  }
  s_mutex = xSemaphoreCreateMutex();
  s_save_mutex = xSemaphoreCreateMutex();
  if (s_mutex == NULL || s_save_mutex == NULL) {
    if (s_mutex != NULL) {
      vSemaphoreDelete(s_mutex);
      s_mutex = NULL;
    }
    if (s_save_mutex != NULL) {
      vSemaphoreDelete(s_save_mutex);
      s_save_mutex = NULL;
    }
    heap_caps_free(s_model);
    s_model = NULL;
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

esp_err_t audio_eq_init(void) {
  if (s_mutex != NULL) {
    return ESP_OK;
  }
  esp_err_t err = model_alloc();
  if (err != ESP_OK) {
    return err;
  }
  cfg_file_t *cfg = chains_read();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  chains_default();
  if (cfg) {
    chains_apply(cfg);
    ESP_LOGI(TAG, "loaded %s", CFG_PATH);
  }
  levels_load();
  redesign();
  xSemaphoreGive(s_mutex);
  free(cfg);
  return ESP_OK;
}

void audio_eq_set_rate(uint32_t sample_rate_hz) {
  if (s_mutex == NULL || sample_rate_hz == 0) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (sample_rate_hz != s_rate) {
    s_rate = sample_rate_hz;
    publish();
  }
  xSemaphoreGive(s_mutex);
}

uint32_t audio_eq_get_rate(void) {
  return s_rate;
}

static inline int16_t to_int16(float v) {
  if (v >= 32767.0f) {
    return 32767;
  }
  if (v <= -32768.0f) {
    return -32768;
  }
  /* Round to nearest without a libm call per sample: offset into positive
   * range, where truncation is floor. Exact for integer input, so a flat
   * chain at unity gain gives the samples back unchanged. */
  return (int16_t)((int32_t)(v + 32768.5f) - 32768);
}

/* Take over a new design without restarting the filters. A section that
 * carries on, retuned or not, keeps its state, which the SVF tolerates; only
 * one that was not running before starts from rest. */
static void adopt(const eq_config_t *next) {
  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    float ic1[AUDIO_EQ_SLOTS] = {0};
    float ic2[AUDIO_EQ_SLOTS] = {0};
    bool running[AUDIO_EQ_SLOTS] = {false};
    for (int n = 0; n < s_live.stages[ch]; n++) {
      const int slot = s_live.slot[ch][n];
      ic1[slot] = s_ic1[ch][n];
      ic2[slot] = s_ic2[ch][n];
      running[slot] = true;
    }
    for (int n = 0; n < next->stages[ch]; n++) {
      const int slot = next->slot[ch][n];
      s_ic1[ch][n] = running[slot] ? ic1[slot] : 0.0f;
      s_ic2[ch][n] = running[slot] ? ic2[slot] : 0.0f;
    }
  }
  memcpy(&s_live, next, sizeof(s_live));
  s_resting = false;
  if (!s_primed) {
    /* Nothing has played through the old gains yet. */
    for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
      s_gain[ch] = s_live.in_gain[ch];
    }
    s_primed = true;
  }
}

static bool is_silent(const int16_t *buf, size_t frames) {
  for (size_t i = 0; i < frames * 2; i++) {
    if (buf[i] != 0) {
      return false;
    }
  }
  return true;
}

/* One sample through a channel's sections. */
static inline __attribute__((always_inline)) float
filter(const svf_t *f, float *ic1, float *ic2, int stages, float x) {
  for (int s = 0; s < stages; s++) {
    float v3 = x - ic2[s];
    float v1 = f[s].a1 * ic1[s] + f[s].a2 * v3;
    float v2 = ic2[s] + f[s].a2 * ic1[s] + f[s].a3 * v3;
    ic1[s] = 2.0f * v1 - ic1[s];
    ic2[s] = 2.0f * v2 - ic2[s];
    x = f[s].m0 * x + f[s].m1 * v1 + f[s].m2 * v2;
  }
  return x;
}

static inline __attribute__((always_inline)) float glide(float gain,
                                                         float target) {
  if (gain != target) {
    gain += (target - gain) * GAIN_GLIDE;
    if (fabsf(target - gain) < GAIN_SNAP) {
      gain = target;
    }
  }
  return gain;
}

/* Decaying tails would otherwise sink into denormals, and in silence are
 * cleared as soon as they stop mattering. Returns whether the channel is at
 * rest. */
static bool settle(int ch, bool silent) {
  const float clear_below = silent ? REST_LEVEL : 1e-15f;
  bool resting = true;
  for (int s = 0; s < s_live.stages[ch]; s++) {
    if (fabsf(s_ic1[ch][s]) < clear_below) {
      s_ic1[ch][s] = 0.0f;
    }
    if (fabsf(s_ic2[ch][s]) < clear_below) {
      s_ic2[ch][s] = 0.0f;
    }
    resting = resting && s_ic1[ch][s] == 0.0f && s_ic2[ch][s] == 0.0f;
  }
  return resting;
}

/* Both entry points: filter @p in into @p out16, rounded and clipped (it may
 * be @p in itself), or with @p as_float into @p outf as computed. Inlined
 * into each, so the choice is made at compile time rather than per sample.
 * Returns false, having written nothing, when the input would come out
 * unchanged. */
static inline __attribute__((always_inline)) bool
run(const int16_t *in, int16_t *out16, float *outf, bool as_float,
    size_t frames) {
  if (atomic_load_explicit(&s_tb_mid, memory_order_relaxed) & TB_FRESH) {
    s_tb_front = atomic_exchange(&s_tb_mid, s_tb_front) & TB_INDEX;
    adopt(&s_model->tb[s_tb_front]);
  }
  if (atomic_load_explicit(&s_reset_req, memory_order_relaxed) &&
      atomic_exchange(&s_reset_req, false)) {
    memset(s_ic1, 0, sizeof(s_ic1));
    memset(s_ic2, 0, sizeof(s_ic2));
    s_resting = true;
  }
  const int mix = atomic_load_explicit(&s_mix, memory_order_relaxed);
  /* A routing has to be applied even with nothing to filter. */
  if (mix == AUDIO_EQ_MIX_STEREO && !s_live.active && s_gain[0] == 1.0f &&
      s_gain[1] == 1.0f) {
    return false; /* flat, and done gliding: bit-exact passthrough */
  }
  /* Sources keep writing silence while idle; once the tails have died away
   * there is nothing left to filter. Silence routes to silence. */
  const bool silent = is_silent(in, frames);
  if (silent && s_resting && s_gain[0] == s_live.in_gain[0] &&
      s_gain[1] == s_live.in_gain[1]) {
    return false;
  }
  bool resting = silent;

  if (mix != AUDIO_EQ_MIX_STEREO) {
    /* Both outputs take the same routed input, so it is formed once per
     * frame, before either output overwrites its half of the frame. */
    const float wl = mix == AUDIO_EQ_MIX_MONO   ? 0.5f
                     : mix == AUDIO_EQ_MIX_LEFT ? 1.0f
                                                : 0.0f;
    const float wr = mix == AUDIO_EQ_MIX_MONO    ? 0.5f
                     : mix == AUDIO_EQ_MIX_RIGHT ? 1.0f
                                                 : 0.0f;
    for (size_t i = 0; i < frames; i++) {
      const float src = (float)in[i * 2] * wl + (float)in[i * 2 + 1] * wr;
      for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
        s_gain[ch] = glide(s_gain[ch], s_live.in_gain[ch]);
        const float x = filter(s_live.svf[ch], s_ic1[ch], s_ic2[ch],
                               s_live.stages[ch], src * s_gain[ch]);
        if (as_float) {
          outf[i * 2 + ch] = x;
        } else {
          out16[i * 2 + ch] = to_int16(x);
        }
      }
    }
    for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
      resting = settle(ch, silent) && resting;
    }
    s_resting = resting;
    return true;
  }

  for (int ch = 0; ch < AUDIO_EQ_CHANNELS; ch++) {
    const int stages = s_live.stages[ch];
    const float target = s_live.in_gain[ch];
    const svf_t *f = s_live.svf[ch];
    float *ic1 = s_ic1[ch];
    float *ic2 = s_ic2[ch];
    float gain = s_gain[ch];

    for (size_t i = 0; i < frames; i++) {
      gain = glide(gain, target);
      const float x = filter(f, ic1, ic2, stages, (float)in[i * 2 + ch] * gain);
      if (as_float) {
        outf[i * 2 + ch] = x;
      } else {
        out16[i * 2 + ch] = to_int16(x);
      }
    }
    s_gain[ch] = gain;
    resting = settle(ch, silent) && resting;
  }
  s_resting = resting;
  return true;
}

void audio_eq_reset(void) {
  atomic_store(&s_reset_req, true);
}

void audio_eq_process(int16_t *buf, size_t frames) {
  (void)run(buf, buf, NULL, false, frames);
}

bool audio_eq_process_float(const int16_t *in, float *out, size_t frames) {
  return run(in, NULL, out, true, frames);
}

bool audio_eq_get_chain(int ch, bq_t out[AUDIO_EQ_SLOTS]) {
  if (s_mutex == NULL || !out || ch < 0 || ch >= AUDIO_EQ_CHANNELS) {
    return false;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  memcpy(out, s_model->chain[ch], sizeof(s_model->chain[ch]));
  xSemaphoreGive(s_mutex);
  return true;
}

esp_err_t audio_eq_set_chain(int ch, const bq_t in[AUDIO_EQ_SLOTS]) {
  if (s_mutex == NULL || !in || ch < 0 || ch >= AUDIO_EQ_CHANNELS) {
    return ESP_ERR_INVALID_ARG;
  }
  for (int i = 0; i < AUDIO_EQ_SLOTS; i++) {
    const char *why = NULL;
    if (!bq_validate(&in[i], &why)) {
      ESP_LOGW(TAG, "ch %d slot %d rejected: %s", ch, i, why ? why : "?");
      return ESP_ERR_INVALID_ARG;
    }
    /* Only raw coefficients can describe an unstable filter, and those do
     * not depend on the rate. */
    if (in[i].type == BQ_CUSTOM) {
      biquad_t b = design_biquad(&in[i], (double)s_rate);
      svf_t unused;
      if (!biquad_is_unity(&b) && !biquad_to_svf(&b, &unused)) {
        ESP_LOGW(TAG, "ch %d slot %d rejected: unstable", ch, i);
        return ESP_ERR_INVALID_ARG;
      }
    }
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  memcpy(s_model->chain[ch], in, sizeof(s_model->chain[ch]));
  redesign();
  xSemaphoreGive(s_mutex);
  return ESP_OK;
}

void audio_eq_set_ganged(bool ganged) {
  if (s_mutex == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (ganged != s_ganged) {
    s_ganged = ganged;
    redesign();
  }
  xSemaphoreGive(s_mutex);
}

void audio_eq_set_mix(audio_eq_mix_t mix) {
  if (mix < AUDIO_EQ_MIX_STEREO || mix > AUDIO_EQ_MIX_RIGHT) {
    mix = AUDIO_EQ_MIX_STEREO;
  }
  atomic_store_explicit(&s_mix, (int)mix, memory_order_relaxed);
}

bool audio_eq_get_ganged(void) {
  return s_ganged;
}

esp_err_t audio_eq_commit(void) {
  if (s_mutex == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  cfg_file_t *cfg = calloc(1, sizeof(*cfg));
  if (!cfg) {
    return ESP_ERR_NO_MEM;
  }
  cfg->magic = CFG_MAGIC;
  cfg->version = CFG_VERSION;
  cfg->channels = AUDIO_EQ_CHANNELS;
  cfg->slots = AUDIO_EQ_SLOTS;
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  cfg->ganged = s_ganged ? 1 : 0;
  memcpy(cfg->bq, s_model->chain, sizeof(cfg->bq));
  xSemaphoreGive(s_mutex);

  /* Written to one side and renamed, so a reset mid-write leaves the
   * previous tuning intact rather than a truncated file. */
  esp_err_t err = ESP_OK;
  FILE *f = fopen(CFG_TMP, "wb");
  if (!f) {
    ESP_LOGE(TAG, "cannot open %s for writing", CFG_TMP);
    err = ESP_FAIL;
  } else {
    size_t n = fwrite(cfg, 1, sizeof(*cfg), f);
    if (fclose(f) != 0 || n != sizeof(*cfg)) {
      ESP_LOGE(TAG, "short write to %s", CFG_TMP);
      remove(CFG_TMP);
      err = ESP_FAIL;
    } else {
      remove(CFG_PATH);
      if (rename(CFG_TMP, CFG_PATH) != 0) {
        ESP_LOGE(TAG, "cannot rename %s to %s", CFG_TMP, CFG_PATH);
        remove(CFG_TMP);
        err = ESP_FAIL;
      } else {
        ESP_LOGI(TAG, "committed to %s", CFG_PATH);
      }
    }
  }
  free(cfg);
  return err;
}

esp_err_t audio_eq_revert(void) {
  if (s_mutex == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  cfg_file_t *cfg = chains_read();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  chains_default();
  if (cfg) {
    chains_apply(cfg);
  }
  redesign();
  xSemaphoreGive(s_mutex);
  free(cfg);
  return ESP_OK;
}

void audio_eq_set_trim_db(int ch, float db) {
  if (s_mutex == NULL || ch < 0 || ch >= AUDIO_EQ_CHANNELS) {
    return;
  }
  db = fminf(fmaxf(db, AUDIO_EQ_TRIM_MIN_DB), AUDIO_EQ_TRIM_MAX_DB);
  levels_t levels;
  xSemaphoreTake(s_save_mutex, portMAX_DELAY);
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  bool changed = db != s_trim_db[ch];
  if (changed) {
    s_trim_db[ch] = db;
    redesign();
    levels_snapshot(&levels);
  }
  xSemaphoreGive(s_mutex);
  if (changed) {
    levels_save(&levels);
  }
  xSemaphoreGive(s_save_mutex);
}

float audio_eq_get_trim_db(int ch) {
  return (ch >= 0 && ch < AUDIO_EQ_CHANNELS) ? s_trim_db[ch] : 0.0f;
}

void audio_eq_set_mute(int ch, bool mute) {
  if (s_mutex == NULL || ch < 0 || ch >= AUDIO_EQ_CHANNELS) {
    return;
  }
  levels_t levels;
  xSemaphoreTake(s_save_mutex, portMAX_DELAY);
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  bool changed = mute != s_mute[ch];
  if (changed) {
    s_mute[ch] = mute;
    redesign();
    levels_snapshot(&levels);
  }
  xSemaphoreGive(s_mutex);
  if (changed) {
    levels_save(&levels);
  }
  xSemaphoreGive(s_save_mutex);
}

bool audio_eq_get_mute(int ch) {
  return ch >= 0 && ch < AUDIO_EQ_CHANNELS && s_mute[ch];
}
