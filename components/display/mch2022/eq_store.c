// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "eq_store.h"

#include "sdkconfig.h"

#ifndef CONFIG_SOFTWARE_EQ
#error "The MCH2022 equaliser plays through the software EQ: CONFIG_SOFTWARE_EQ"
#endif

#include "audio_eq.h"

#include "esp_log.h"
#include "nvs.h"

#include <string.h>

static const char *TAG = "eq_store";

#define NVS_NS "eq"

// A Pro section as kept in NVS: what the menu can set, 16 bytes rather than
// the 48 of a tas58xx_bq_t.
typedef struct {
  uint8_t type, sub, reserved[2];
  float freq_hz, gain_db, q;
} packed_bq_t;

static struct {
  int mode;    // eq_mode_t
  int channel; // Pro: 0 both, 1 left, 2 right
  float simple[EQ_SIMPLE_BANDS];
  float advanced[EQ_ADVANCED_BANDS];
  tas58xx_bq_t pro[2][EQ_SLOTS];
  bool dirty;
} s;

static void pack(const tas58xx_bq_t *bq, packed_bq_t *p) {
  memset(p, 0, sizeof(*p));
  p->type = bq->type;
  p->sub = bq->sub;
  p->freq_hz = bq->freq_hz;
  p->gain_db = bq->gain_db;
  p->q = bq->q;
}

static void unpack(const packed_bq_t *p, tas58xx_bq_t *bq) {
  tas58xx_bq_init_bypass(bq);
  bq->type = p->type;
  bq->sub = p->sub;
  bq->freq_hz = p->freq_hz;
  bq->gain_db = p->gain_db;
  bq->q = p->q;
}

// Play the current mode: Simple and Advanced on both channels alike, Pro
// ganged unless a channel of its own is being tuned.
static void apply(void) {
  tas58xx_bq_t chain[EQ_SLOTS];
  esp_err_t err = ESP_OK;
  if (s.mode == EQ_MODE_PRO) {
    audio_eq_set_ganged(s.channel == 0);
    err = audio_eq_set_chain(0, s.pro[0]);
    if (err == ESP_OK && s.channel != 0) {
      err = audio_eq_set_chain(1, s.pro[1]);
    }
  } else {
    if (s.mode == EQ_MODE_ADVANCED) {
      eq_build_advanced(s.advanced, chain);
    } else {
      eq_build_simple(s.simple, chain);
    }
    audio_eq_set_ganged(true);
    err = audio_eq_set_chain(0, chain);
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Chain refused: %s", esp_err_to_name(err));
  }
}

void eq_store_init(void) {
  for (int c = 0; c < 2; c++) {
    for (int i = 0; i < EQ_SLOTS; i++) {
      tas58xx_bq_init_bypass(&s.pro[c][i]);
    }
  }
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
    return; // nothing saved: flat
  }
  uint8_t u8;
  if (nvs_get_u8(h, "mode", &u8) == ESP_OK && u8 <= EQ_MODE_PRO) {
    s.mode = u8;
  }
  if (nvs_get_u8(h, "channel", &u8) == ESP_OK && u8 <= 2) {
    s.channel = u8;
  }
  size_t len = sizeof(s.simple);
  nvs_get_blob(h, "simple", s.simple, &len);
  len = sizeof(s.advanced);
  nvs_get_blob(h, "advanced", s.advanced, &len);
  packed_bq_t packed[2][EQ_SLOTS];
  len = sizeof(packed);
  if (nvs_get_blob(h, "pro", packed, &len) == ESP_OK && len == sizeof(packed)) {
    for (int c = 0; c < 2; c++) {
      for (int i = 0; i < EQ_SLOTS; i++) {
        unpack(&packed[c][i], &s.pro[c][i]);
      }
    }
  }
  nvs_close(h);
  apply();
  ESP_LOGI(TAG, "Equaliser: %s",
           s.mode == EQ_MODE_PRO        ? "Pro"
           : s.mode == EQ_MODE_ADVANCED ? "Advanced"
                                        : "Simple");
}

int eq_store_mode(void) {
  return s.mode;
}

void eq_store_set_mode(int mode) {
  s.mode = mode;
  s.dirty = true;
  apply();
}

float eq_store_gain(int mode, int band) {
  return mode == EQ_MODE_SIMPLE ? s.simple[band] : s.advanced[band];
}

void eq_store_set_gain(int mode, int band, float db) {
  (mode == EQ_MODE_SIMPLE ? s.simple : s.advanced)[band] = db;
  s.dirty = true;
  apply();
}

int eq_store_channel(void) {
  return s.channel;
}

void eq_store_set_channel(int channel) {
  if (s.channel == 0 && channel != 0) {
    // Leaving both: the right channel starts as the left one plays.
    memcpy(s.pro[1], s.pro[0], sizeof(s.pro[1]));
  }
  s.channel = channel;
  s.dirty = true;
  apply();
}

// Both channels share the left chain; Right edits the right one.
void eq_store_section(int slot, tas58xx_bq_t *out) {
  *out = s.pro[s.channel == 2 ? 1 : 0][slot];
}

void eq_store_set_section(int slot, const tas58xx_bq_t *bq) {
  s.pro[s.channel == 2 ? 1 : 0][slot] = *bq;
  s.dirty = true;
  apply();
}

void eq_store_save(void) {
  if (!s.dirty) {
    return;
  }
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
    ESP_LOGW(TAG, "Cannot open NVS");
    return;
  }
  packed_bq_t packed[2][EQ_SLOTS];
  for (int c = 0; c < 2; c++) {
    for (int i = 0; i < EQ_SLOTS; i++) {
      pack(&s.pro[c][i], &packed[c][i]);
    }
  }
  nvs_set_u8(h, "mode", (uint8_t)s.mode);
  nvs_set_u8(h, "channel", (uint8_t)s.channel);
  nvs_set_blob(h, "simple", s.simple, sizeof(s.simple));
  nvs_set_blob(h, "advanced", s.advanced, sizeof(s.advanced));
  nvs_set_blob(h, "pro", packed, sizeof(packed));
  const esp_err_t err = nvs_commit(h);
  nvs_close(h);
  if (err == ESP_OK) {
    s.dirty = false;
  }
  ESP_LOGI(TAG, "Saved: %s", esp_err_to_name(err));
}
