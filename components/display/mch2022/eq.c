// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "eq.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// ISO 266 2/3-octave centres from 25 Hz to 16 kHz.
const float eq_advanced_hz[EQ_ADVANCED_BANDS] = {
    25.0f,   40.0f,   63.0f,   100.0f,  160.0f,  250.0f,   400.0f,  630.0f,
    1000.0f, 1600.0f, 2500.0f, 4000.0f, 6300.0f, 10000.0f, 16000.0f};

const char *const eq_basic_names[EQ_BASIC_BANDS] = {"Bass", "Mid", "Treble"};

int eq_mode_next(int mode) {
  switch (mode) {
  case EQ_MODE_OFF:
    return EQ_MODE_BASIC;
  case EQ_MODE_BASIC:
    return EQ_MODE_ADVANCED;
  case EQ_MODE_ADVANCED:
    return EQ_MODE_PRO;
  default:
    return EQ_MODE_OFF;
  }
}

const char *eq_mode_name(int mode) {
  switch (mode) {
  case EQ_MODE_BASIC:
    return "Basic";
  case EQ_MODE_ADVANCED:
    return "Advanced";
  case EQ_MODE_PRO:
    return "Pro";
  default:
    return "Off";
  }
}

// Q of a band two thirds of an octave wide.
#define ADVANCED_Q 2.15f

static void flat(bq_t chain[EQ_SLOTS]) {
  for (int i = 0; i < EQ_SLOTS; i++) {
    bq_init_bypass(&chain[i]);
  }
}

void eq_build_basic(const float db[EQ_BASIC_BANDS], bq_t chain[EQ_SLOTS]) {
  flat(chain);
  chain[0].type = BQ_BASS_SHELF;
  chain[0].freq_hz = 120.0f;
  chain[0].gain_db = db[0];
  chain[1].type = BQ_PEAKING_Q;
  chain[1].freq_hz = 1000.0f;
  chain[1].q = 0.7f;
  chain[1].gain_db = db[1];
  chain[2].type = BQ_TREBLE_SHELF;
  chain[2].freq_hz = 6000.0f;
  chain[2].gain_db = db[2];
  for (int i = 0; i < EQ_BASIC_BANDS; i++) {
    if (db[i] == 0.0f) {
      bq_init_bypass(&chain[i]); // flat costs nothing to run
    }
  }
}

void eq_build_advanced(const float db[EQ_ADVANCED_BANDS],
                       bq_t chain[EQ_SLOTS]) {
  flat(chain);
  for (int i = 0; i < EQ_ADVANCED_BANDS && i < EQ_SLOTS; i++) {
    if (db[i] != 0.0f) {
      chain[i].type = BQ_PEAKING_Q;
      chain[i].freq_hz = eq_advanced_hz[i];
      chain[i].q = ADVANCED_Q;
      chain[i].gain_db = db[i];
    }
  }
}

float eq_curve_hz(int i) {
  return 20.0f * powf(1000.0f, (float)i / (float)(EQ_CURVE_POINTS - 1));
}

void eq_response(const bq_t *sections, int count, int8_t out[EQ_CURVE_POINTS]) {
  // Design in double (low corners need it), evaluate in float: double is
  // software on the ESP32.
  float c[EQ_SLOTS][5];
  int n = 0;
  for (int s = 0; s < count && n < EQ_SLOTS; s++) {
    if (sections[s].type == BQ_BYPASS) {
      continue;
    }
    double d[5];
    bq_design(&sections[s], EQ_RATE_HZ, d);
    for (int k = 0; k < 5; k++) {
      c[n][k] = (float)d[k];
    }
    n++;
  }
  for (int i = 0; i < EQ_CURVE_POINTS; i++) {
    const float w = 2.0f * (float)M_PI * eq_curve_hz(i) / (float)EQ_RATE_HZ;
    const float c1 = cosf(w), s1 = sinf(w), c2 = cosf(2.0f * w),
                s2 = sinf(2.0f * w);
    float db = 0.0f;
    for (int s = 0; s < n; s++) {
      // H = (b0 + b1 z^-1 + b2 z^-2) / (1 - A1 z^-1 - A2 z^-2), with
      // z^-k = cos(kw) - j sin(kw) and A1, A2 the negated a1, a2.
      const float nr = c[s][0] + c[s][1] * c1 + c[s][2] * c2;
      const float ni = -(c[s][1] * s1 + c[s][2] * s2);
      const float dr = 1.0f - c[s][3] * c1 - c[s][4] * c2;
      const float di = c[s][3] * s1 + c[s][4] * s2;
      const float num = nr * nr + ni * ni, den = dr * dr + di * di;
      db += 10.0f * log10f((num > 1e-12f ? num : 1e-12f) /
                           (den > 1e-12f ? den : 1e-12f));
    }
    const float half = roundf(db * 2.0f);
    out[i] =
        (int8_t)(half > 127.0f ? 127.0f : (half < -127.0f ? -127.0f : half));
  }
}

void eq_format_hz(char *buf, int len, float hz) {
  if (hz >= 1000.0f) {
    const float k = hz / 1000.0f;
    if (k >= 10.0f || fabsf(k - roundf(k)) < 0.05f) {
      snprintf(buf, (size_t)len, "%.0f kHz", (double)k);
    } else {
      snprintf(buf, (size_t)len, "%.1f kHz", (double)k);
    }
  } else {
    snprintf(buf, (size_t)len, "%.0f Hz", (double)hz);
  }
}
