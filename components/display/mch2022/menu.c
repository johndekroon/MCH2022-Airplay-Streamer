// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "menu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEP   " \xE2\x80\xBA " // " › "
#define DOT   " \xC2\xB7 "     // " · "
#define SHIFT "\xE2\x87\xA7"   // ⇧

static const char *const k_channels[4] = {"Stereo", "Left only", "Right only",
                                          "Mono (L+R)"};
static const int k_blank_s[] = {30, 60, 120, 300, 600, 0};
static const char *const k_blank_names[] = {"30 s",  "1 min",  "2 min",
                                            "5 min", "10 min", "Never"};
#define BLANK_COUNT ((int)(sizeof(k_blank_s) / sizeof(k_blank_s[0])))

void menu_init(menu_t *m) {
  memset(m, 0, sizeof(*m));
}

// Steps a value moves per input: one for a press and its first repeats,
// then more the longer the button is held.
static int accel(int repeat) {
  return repeat < 3 ? 1 : (repeat < 8 ? 2 : (repeat < 15 ? 5 : 10));
}

static void go(menu_t *m, menu_page_t page, int cursor) {
  m->page = page;
  m->cursor = cursor;
}

static int blank_index(int seconds) {
  for (int i = 0; i < BLANK_COUNT; i++) {
    if (k_blank_s[i] == seconds) {
      return i;
    }
  }
  return 2; // 2 min
}

// Rows of the pages with a cursor, so input and view agree on them.
// The Streaming page's rows, in order; absent ones are skipped.
typedef enum {
  ST_AIRPLAY,
  ST_BLUETOOTH,
  ST_SENDSPIN,
  ST_NAME,
  ST_WIFI,
  ST_RESTART,
  ST_COUNT,
} streaming_row_t;

static int streaming_rows(const menu_env_t *env,
                          streaming_row_t out[ST_COUNT]) {
  int n = 0;
  out[n++] = ST_AIRPLAY;
  if (env->bt_enabled) {
    out[n++] = ST_BLUETOOTH;
  }
  if (env->sendspin_enabled) {
    out[n++] = ST_SENDSPIN;
  }
  out[n++] = ST_NAME;
  out[n++] = ST_WIFI;
  if (env->restart_pending()) {
    out[n++] = ST_RESTART;
  }
  return n;
}

static int streaming_index(const menu_env_t *env, streaming_row_t row) {
  streaming_row_t rows[ST_COUNT];
  const int n = streaming_rows(env, rows);
  for (int i = 0; i < n; i++) {
    if (rows[i] == row) {
      return i;
    }
  }
  return 0;
}

// Bluetooth and Wi-Fi cannot both be off: the last one on stays on.
static bool radio_locked(const menu_env_t *env, streaming_row_t row) {
  const bool bt = env->bt_enabled && env->bt_enabled();
  const bool wifi = env->wifi_enabled();
  return (row == ST_BLUETOOTH && bt && !wifi) ||
         (row == ST_WIFI && wifi && !bt);
}

// ---------------------------------------------------------------------------
// Bluetooth
// ---------------------------------------------------------------------------

#define BT_SHOWN 3 // device rows that fit under "PAIRED DEVICES"

static bool bt_on(const menu_env_t *env) {
  return env->bt_enabled && env->bt_enabled();
}

static int bt_list(const menu_env_t *env, menu_bt_device_t *devs) {
  const int n = env->bt_devices ? env->bt_devices(devs, MENU_BT_DEVICES) : 0;
  return n < 0 ? 0 : n > MENU_BT_DEVICES ? MENU_BT_DEVICES : n;
}

// The device the page is about, as it is now; -1 once it is gone.
static int bt_find(const menu_t *m, const menu_env_t *env,
                   menu_bt_device_t *out) {
  menu_bt_device_t devs[MENU_BT_DEVICES];
  const int n = bt_list(env, devs);
  for (int i = 0; i < n; i++) {
    if (memcmp(devs[i].addr, m->bt_addr, sizeof(m->bt_addr)) == 0) {
      *out = devs[i];
      return i;
    }
  }
  return -1;
}

// The device page's rows: Disconnect while connected, then Forget. There is
// no Connect: a phone connects itself in a second and picks AAC, where one
// the badge dials hangs for 20 s in the stack and ends up on SBC.
static bool bt_page_connected(const menu_t *m, const menu_env_t *env) {
  menu_bt_device_t dev;
  return bt_find(m, env, &dev) >= 0 && dev.connected;
}

// Keep the selected device in the window of BT_SHOWN.
static void bt_scroll(menu_t *m) {
  if (m->page != MENU_BLUETOOTH || m->cursor < 2) {
    return;
  }
  const int d = m->cursor - 2;
  if (d < m->list_first) {
    m->list_first = d;
  } else if (d >= m->list_first + BT_SHOWN) {
    m->list_first = d - BT_SHOWN + 1;
  }
}

static void bt_open_list(menu_t *m, int cursor) {
  m->list_first = 0;
  go(m, MENU_BLUETOOTH, cursor);
  bt_scroll(m);
}

// The Sendspin page's actions: forgetting needs servers to forget and none
// connected (a connected one is unpaired on the server, which clears both
// ends); either needs Sendspin running.
static bool ss_can_forget(const menu_env_t *env) {
  bool connected = false;
  return env->sendspin_paired(&connected) > 0 && !connected;
}

static bool ss_running(const menu_env_t *env) {
  bool connected = false;
  return env->sendspin_paired(&connected) >= 0;
}

static int row_count(const menu_t *m, const menu_env_t *env) {
  switch (m->page) {
  case MENU_ROOT:
    return 3;
  case MENU_AUDIO:
    return 2;
  case MENU_OUTPUT:
    return 4;
  case MENU_DISPLAY:
    return 2;
  case MENU_STREAMING: {
    streaming_row_t rows[ST_COUNT];
    return streaming_rows(env, rows);
  }
  case MENU_SENDSPIN:
    return 3; // on/off, forget servers, new identity
  case MENU_AIRPLAY:
    return 2;
  case MENU_BLUETOOTH: {
    menu_bt_device_t devs[MENU_BT_DEVICES];
    return 2 + bt_list(env, devs);
  }
  case MENU_BT_DEVICE:
    return bt_page_connected(m, env) ? 2 : 1;
  default:
    return 0;
  }
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

static void kb_open(menu_t *m, const menu_env_t *env) {
  env->get_name(m->text, sizeof(m->text));
  m->kb_row = 1;
  m->kb_col = 0;
  m->kb_shift = false;
  m->kb_digits = false;
}

static void kb_delete(menu_t *m) {
  size_t n = strlen(m->text);
  // Back over one whole UTF-8 character.
  while (n > 0 && ((unsigned char)m->text[n - 1] & 0xC0) == 0x80) {
    n--;
  }
  if (n > 0) {
    n--;
  }
  m->text[n] = '\0';
}

static void kb_append(menu_t *m, char c) {
  const size_t n = strlen(m->text);
  if (n + 1 < sizeof(m->text)) {
    m->text[n] = c;
    m->text[n + 1] = '\0';
  }
}

static void kb_save(menu_t *m, const menu_env_t *env) {
  if (m->text[0]) {
    env->set_name(m->text);
  }
  go(m, MENU_STREAMING, streaming_index(env, ST_NAME));
}

static void kb_view(const menu_t *m, ui_menu_t *v) {
  v->kb_row = (uint8_t)m->kb_row;
  v->kb_col = (uint8_t)m->kb_col;
  v->kb_shift = m->kb_shift;
  v->kb_digits = m->kb_digits;
}

static void kb_input(menu_t *m, menu_input_t in, const menu_env_t *env) {
  ui_menu_t v; // for ui_keyboard_char()
  memset(&v, 0, sizeof(v));
  kb_view(m, &v);
  switch (in) {
  case MENU_IN_UP:
    if (m->kb_row == 3) {
      m->kb_col = ui_keyboard_row_col(m->kb_col);
      m->kb_row = 2;
    } else if (m->kb_row > 0) {
      m->kb_row--;
    }
    break;
  case MENU_IN_DOWN:
    if (m->kb_row == 2) {
      m->kb_col = ui_keyboard_bottom_col(m->kb_col);
      m->kb_row = 3;
    } else if (m->kb_row < 2) {
      m->kb_row++;
    }
    break;
  case MENU_IN_LEFT:
    m->kb_col = m->kb_col > 0 ? m->kb_col - 1 : (m->kb_row == 3 ? 4 : 9);
    break;
  case MENU_IN_RIGHT:
    m->kb_col = m->kb_col < (m->kb_row == 3 ? 4 : 9) ? m->kb_col + 1 : 0;
    break;
  case MENU_IN_A:
    if (m->kb_row < 3) {
      kb_append(m, ui_keyboard_char(&v, m->kb_row, m->kb_col));
      m->kb_shift = false; // like a phone: one capital
    } else if (m->kb_col == 0) {
      m->kb_shift = !m->kb_shift;
    } else if (m->kb_col == 1) {
      m->kb_digits = !m->kb_digits;
    } else if (m->kb_col == 2) {
      kb_append(m, ' ');
    } else if (m->kb_col == 3) {
      kb_delete(m);
    } else {
      kb_save(m, env);
    }
    break;
  case MENU_IN_B:
    if (m->text[0]) {
      kb_delete(m);
    } else {
      // Nothing left to delete: leave.
      go(m, MENU_STREAMING, streaming_index(env, ST_NAME));
    }
    break;
  case MENU_IN_SELECT:
    m->kb_shift = !m->kb_shift;
    break;
  case MENU_IN_START:
    kb_save(m, env);
    break;
  default:
    break;
  }
}

// ---------------------------------------------------------------------------
// Equaliser
// ---------------------------------------------------------------------------

#define PRO_ROWS_SHOWN 4 // filters in view under the channel row

static const char *const k_eq_channels[3] = {"Both", "Left", "Right"};

// The filter types the editor offers, in order, and their names.
static const uint8_t k_types[] = {
    BQ_BYPASS,       BQ_PEAKING_Q, BQ_BASS_SHELF,
    BQ_TREBLE_SHELF, BQ_LOWPASS,   BQ_HIGHPASS,
};
#define TYPE_COUNT ((int)(sizeof(k_types) / sizeof(k_types[0])))

static const char *type_name(uint8_t type) {
  switch (type) {
  case BQ_BYPASS:
    return "Off";
  case BQ_PEAKING_Q:
  case BQ_PEAKING_BW:
    return "Peaking";
  case BQ_BASS_SHELF:
    return "Bass shelf";
  case BQ_TREBLE_SHELF:
    return "Treble shelf";
  case BQ_LOWPASS:
    return "Low pass";
  case BQ_HIGHPASS:
    return "High pass";
  case BQ_BANDPASS:
    return "Band pass";
  case BQ_NOTCH:
    return "Notch";
  case BQ_PHASE_SHIFT:
    return "Phase shift";
  default:
    return "Custom";
  }
}

// The slopes of a low or high pass, in order: short and long names.
static const uint8_t k_subs[] = {BQ_SUB_BUTTERWORTH_1, BQ_SUB_BUTTERWORTH_2,
                                 BQ_SUB_BESSEL_2, BQ_SUB_LINKWITZ_RILEY_2,
                                 BQ_SUB_VARIABLE_Q_2};
static const char *const k_sub_short[] = {"BW1", "BW2", "BS2", "LR2", "Q"};
static const char *const k_sub_long[] = {"Butterworth 1", "Butterworth 2",
                                         "Bessel 2", "Linkwitz-Riley 2",
                                         "Variable Q"};
#define SUB_COUNT ((int)(sizeof(k_subs) / sizeof(k_subs[0])))

static int index_of(const uint8_t *list, int n, uint8_t v) {
  for (int i = 0; i < n; i++) {
    if (list[i] == v) {
      return i;
    }
  }
  return -1;
}

static const float k_q_steps[] = {0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f,
                                  1.0f, 1.2f, 1.5f, 2.0f, 2.5f, 3.0f,
                                  4.0f, 5.0f, 6.0f, 8.0f, 10.0f};
#define Q_COUNT ((int)(sizeof(k_q_steps) / sizeof(k_q_steps[0])))

static bool is_pass(uint8_t type) {
  return type == BQ_LOWPASS || type == BQ_HIGHPASS;
}

static bool is_peak(uint8_t type) {
  return type == BQ_PEAKING_Q || type == BQ_PEAKING_BW;
}

// Which of the editor's rows (type, slope, frequency, gain, Q) apply.
static bool filter_row_live(const bq_t *bq, int row) {
  const uint8_t t = bq->type;
  switch (row) {
  case 0:
    return true;
  case 1:
    return is_pass(t);
  case 2:
    return t != BQ_BYPASS && t != BQ_CUSTOM;
  case 3:
    return is_peak(t) || t == BQ_BASS_SHELF || t == BQ_TREBLE_SHELF;
  case 4:
    return t == BQ_PEAKING_Q || (is_pass(t) && bq->sub == BQ_SUB_VARIABLE_Q_2);
  default:
    return false;
  }
}

static float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// Frequencies step a twelfth of an octave, rounded to three digits.
static float step_hz(float hz, int steps) {
  float f = hz * powf(2.0f, (float)steps / 12.0f);
  const float mag = powf(10.0f, floorf(log10f(f)) - 2.0f);
  f = roundf(f / mag) * mag;
  if (f == hz) {
    f = hz + (float)(steps > 0 ? 1 : -1) * mag;
  }
  return clampf(f, 20.0f, 20000.0f);
}

// Change one of the editor's rows; @p steps for frequency and gain, which
// speed up while held (types, slopes and Q step one at a time).
static void adjust_filter(bq_t *bq, int row, int dir, int steps) {
  switch (row) {
  case 0: {
    int i = index_of(k_types, TYPE_COUNT, bq->type);
    i = i < 0 ? 0 : i + dir;
    i = i < 0 ? 0 : (i >= TYPE_COUNT ? TYPE_COUNT - 1 : i);
    const uint8_t was = bq->type;
    bq->type = k_types[i];
    // Sensible starting points for a new shape.
    if (bq->freq_hz < 20.0f) {
      bq->freq_hz = 1000.0f;
    }
    if (is_pass(bq->type) && bq->type != was) {
      // A crossover's usual corners: a high pass under a satellite, a low
      // pass over a subwoofer.
      if (!is_pass(was)) {
        bq->sub = BQ_SUB_LINKWITZ_RILEY_2;
      }
      bq->freq_hz = bq->type == BQ_HIGHPASS ? 80.0f : 8000.0f;
    }
    if (bq->q < 0.3f) {
      bq->q = 1.0f;
    }
    if (bq->type == BQ_PEAKING_BW) {
      bq->type = BQ_PEAKING_Q;
    }
    break;
  }
  case 1: {
    int i = index_of(k_subs, SUB_COUNT, bq->sub);
    i = i < 0 ? 0 : i + dir;
    bq->sub = k_subs[i < 0 ? 0 : (i >= SUB_COUNT ? SUB_COUNT - 1 : i)];
    break;
  }
  case 2:
    bq->freq_hz = step_hz(bq->freq_hz, dir * steps);
    break;
  case 3:
    bq->gain_db =
        clampf(bq->gain_db + 0.5f * (float)(dir * steps), -15.0f, 15.0f);
    break;
  case 4: {
    int i = 0;
    while (i + 1 < Q_COUNT && k_q_steps[i] < bq->q - 0.01f) {
      i++;
    }
    i += dir;
    bq->q = k_q_steps[i < 0 ? 0 : (i >= Q_COUNT ? Q_COUNT - 1 : i)];
    break;
  }
  default:
    break;
  }
}

static void filter_summary(const bq_t *bq, char *buf, size_t len) {
  char hz[16];
  eq_format_hz(hz, sizeof(hz), bq->freq_hz);
  if (bq->type == BQ_BYPASS) {
    buf[0] = '\0';
  } else if (is_pass(bq->type)) {
    const int i = index_of(k_subs, SUB_COUNT, bq->sub);
    snprintf(buf, len, "%s" DOT "%s", hz, i >= 0 ? k_sub_short[i] : "");
  } else if (is_peak(bq->type) || bq->type == BQ_BASS_SHELF ||
             bq->type == BQ_TREBLE_SHELF) {
    const float g = bq->gain_db;
    snprintf(buf, len, "%s" DOT "%s%g dB", hz,
             g > 0.0f ? "+" : (g < 0.0f ? "\xE2\x88\x92" : ""),
             (double)fabsf(g));
  } else {
    snprintf(buf, len, "%s", hz);
  }
}

// The response the page shows: the edited filter, or the whole chain.
static void update_curve(menu_t *m, const menu_env_t *env) {
  bq_t chain[EQ_SLOTS];
  if (m->page == MENU_EQ_FILTER) {
    env->eq_section(m->eq_slot, &chain[0]);
    eq_response(chain, 1, m->curve);
  } else {
    for (int i = 0; i < EQ_SLOTS; i++) {
      env->eq_section(i, &chain[i]);
    }
    eq_response(chain, EQ_SLOTS, m->curve);
  }
}

static menu_page_t eq_page(int mode) {
  return mode == EQ_MODE_ADVANCED ? MENU_EQ_ADVANCED
         : mode == EQ_MODE_PRO    ? MENU_EQ_PRO
         : mode == EQ_MODE_BASIC  ? MENU_EQ_BASIC
                                  : MENU_EQ_OFF;
}

static void eq_open(menu_t *m, const menu_env_t *env, int mode) {
  m->page = eq_page(mode);
  m->cursor = 0;
  m->list_first = 0;
  if (m->page == MENU_EQ_PRO) {
    update_curve(m, env);
  }
}

static void eq_leave(menu_t *m, const menu_env_t *env) {
  env->eq_save();
  go(m, MENU_AUDIO, 0);
}

static void eq_input(menu_t *m, menu_input_t in, int repeat,
                     const menu_env_t *env) {
  const int mode = env->eq_mode();
  const float half_db = 0.5f * (float)accel(repeat);
  if (in == MENU_IN_SELECT && m->page != MENU_EQ_FILTER) {
    const int next = eq_mode_next(mode);
    env->eq_set_mode(next);
    eq_open(m, env, next);
    return;
  }
  switch (m->page) {
  case MENU_EQ_OFF:
    if (in == MENU_IN_B) {
      eq_leave(m, env);
    }
    break;
  case MENU_EQ_BASIC:
    if (in == MENU_IN_UP && m->cursor > 0) {
      m->cursor--;
    } else if (in == MENU_IN_DOWN && m->cursor < EQ_BASIC_BANDS) {
      m->cursor++;
    } else if ((in == MENU_IN_LEFT || in == MENU_IN_RIGHT) &&
               m->cursor < EQ_BASIC_BANDS) {
      const float db = env->eq_gain(EQ_MODE_BASIC, m->cursor) +
                       (in == MENU_IN_RIGHT ? half_db : -half_db);
      env->eq_set_gain(EQ_MODE_BASIC, m->cursor,
                       clampf(db, -EQ_GAIN_MAX_DB, EQ_GAIN_MAX_DB));
    } else if (in == MENU_IN_A && m->cursor == EQ_BASIC_BANDS) {
      for (int i = 0; i < EQ_BASIC_BANDS; i++) {
        env->eq_set_gain(EQ_MODE_BASIC, i, 0.0f);
      }
    } else if (in == MENU_IN_B) {
      eq_leave(m, env);
    }
    break;
  case MENU_EQ_ADVANCED:
    if (in == MENU_IN_LEFT && m->cursor > 0) {
      m->cursor--;
    } else if (in == MENU_IN_RIGHT && m->cursor + 1 < EQ_ADVANCED_BANDS) {
      m->cursor++;
    } else if (in == MENU_IN_UP || in == MENU_IN_DOWN) {
      const float db = env->eq_gain(EQ_MODE_ADVANCED, m->cursor) +
                       (in == MENU_IN_UP ? half_db : -half_db);
      env->eq_set_gain(EQ_MODE_ADVANCED, m->cursor,
                       clampf(db, -EQ_GAIN_MAX_DB, EQ_GAIN_MAX_DB));
    } else if (in == MENU_IN_B) {
      eq_leave(m, env);
    }
    break;
  case MENU_EQ_PRO:
    if (in == MENU_IN_UP && m->cursor > 0) {
      m->cursor--;
    } else if (in == MENU_IN_DOWN && m->cursor < EQ_SLOTS) {
      m->cursor++;
    } else if ((in == MENU_IN_LEFT || in == MENU_IN_RIGHT) && m->cursor == 0) {
      int ch = env->eq_channel() + (in == MENU_IN_RIGHT ? 1 : -1);
      env->eq_set_channel(ch < 0 ? 0 : (ch > 2 ? 2 : ch));
      update_curve(m, env);
    } else if (in == MENU_IN_A && m->cursor > 0) {
      m->eq_slot = m->cursor - 1;
      m->page = MENU_EQ_FILTER;
      m->cursor = 0;
      update_curve(m, env);
    } else if (in == MENU_IN_B) {
      eq_leave(m, env);
    }
    // Keep the selected filter in view.
    if (m->cursor > 0) {
      const int slot = m->cursor - 1;
      if (slot < m->list_first) {
        m->list_first = slot;
      } else if (slot >= m->list_first + PRO_ROWS_SHOWN) {
        m->list_first = slot - PRO_ROWS_SHOWN + 1;
      }
    }
    break;
  case MENU_EQ_FILTER: {
    bq_t bq;
    env->eq_section(m->eq_slot, &bq);
    if (in == MENU_IN_UP || in == MENU_IN_DOWN) {
      const int dir = in == MENU_IN_UP ? -1 : 1;
      for (int r = m->cursor + dir; r >= 0 && r < 5; r += dir) {
        if (filter_row_live(&bq, r)) {
          m->cursor = r; // skipping rows that do not apply
          break;
        }
      }
    } else if (in == MENU_IN_LEFT || in == MENU_IN_RIGHT) {
      adjust_filter(&bq, m->cursor, in == MENU_IN_RIGHT ? 1 : -1,
                    accel(repeat));
      env->eq_set_section(m->eq_slot, &bq);
      update_curve(m, env);
    } else if (in == MENU_IN_B) {
      m->page = MENU_EQ_PRO;
      m->cursor = m->eq_slot + 1;
      update_curve(m, env);
    }
    break;
  }
  default:
    break;
  }
}

static bool on_eq_page(const menu_t *m) {
  return m->page == MENU_EQ_OFF || m->page == MENU_EQ_BASIC ||
         m->page == MENU_EQ_ADVANCED || m->page == MENU_EQ_PRO ||
         m->page == MENU_EQ_FILTER;
}

void menu_close(menu_t *m, const menu_env_t *env) {
  if (m->open && on_eq_page(m)) {
    env->eq_save();
  }
  m->open = false;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

static void adjust(menu_t *m, const menu_env_t *env, int dir, int repeat) {
  if (m->page != MENU_DISPLAY) {
    return;
  }
  if (m->cursor == 0) {
    int b = env->get_brightness() + dir * accel(repeat);
    b = b < 5 ? 5 : (b > 100 ? 100 : b);
    env->set_brightness(b);
  } else {
    int i = blank_index(env->get_blank_s()) + dir;
    i = i < 0 ? 0 : (i >= BLANK_COUNT ? BLANK_COUNT - 1 : i);
    env->set_blank_s(k_blank_s[i]);
  }
}

static void choose(menu_t *m, const menu_env_t *env) {
  switch (m->page) {
  case MENU_ROOT:
    go(m,
       m->cursor == 0   ? MENU_AUDIO
       : m->cursor == 1 ? MENU_DISPLAY
                        : MENU_STREAMING,
       0);
    break;
  case MENU_AUDIO:
    if (m->cursor == 0) {
      eq_open(m, env, env->eq_mode());
    } else {
      go(m, MENU_OUTPUT, env->get_channel());
    }
    break;
  case MENU_OUTPUT:
    env->set_channel(m->cursor);
    break;
  case MENU_STREAMING: {
    streaming_row_t rows[ST_COUNT];
    const int n = streaming_rows(env, rows);
    const streaming_row_t row = rows[m->cursor < n ? m->cursor : 0];
    switch (row) {
    case ST_AIRPLAY:
      go(m, MENU_AIRPLAY, env->get_airplay_v1() ? 1 : 0);
      break;
    case ST_BLUETOOTH:
      bt_open_list(m, 0);
      break;
    case ST_SENDSPIN:
      go(m, MENU_SENDSPIN, 0);
      break;
    case ST_NAME:
      kb_open(m, env);
      go(m, MENU_NAME, 0);
      break;
    case ST_WIFI:
      if (!radio_locked(env, row)) {
        env->set_wifi_enabled(!env->wifi_enabled());
      }
      break;
    default:
      env->restart();
      break;
    }
    break;
  }
  case MENU_SENDSPIN:
    if (m->cursor == 0) {
      env->set_sendspin_enabled(!env->sendspin_enabled());
    } else if (m->cursor == 1 && ss_can_forget(env)) {
      go(m, MENU_SS_FORGET, 0);
    } else if (m->cursor == 2 && ss_running(env)) {
      go(m, MENU_SS_IDENTITY, 0);
    }
    break;
  case MENU_SS_FORGET:
    env->sendspin_forget();
    go(m, MENU_SENDSPIN, 1);
    break;
  case MENU_SS_IDENTITY:
    env->sendspin_new_identity();
    go(m, MENU_SENDSPIN, 2);
    break;
  case MENU_AIRPLAY:
    env->set_airplay_v1(m->cursor == 1);
    break;
  case MENU_BLUETOOTH:
    if (m->cursor == 0) {
      if (!radio_locked(env, ST_BLUETOOTH)) {
        env->set_bt_enabled(!env->bt_enabled());
      }
    } else if (!bt_on(env)) {
      break; // the rest waits for Bluetooth
    } else if (m->cursor == 1) {
      env->set_bt_visible(!env->bt_visible());
    } else {
      menu_bt_device_t devs[MENU_BT_DEVICES];
      const int n = bt_list(env, devs);
      const int d = m->cursor - 2;
      if (d >= 0 && d < n) {
        // bt_list() caps n at MENU_BT_DEVICES; the analyzer loses that.
        // NOLINTBEGIN(clang-analyzer-security.ArrayBound)
        memcpy(m->bt_addr, devs[d].addr, sizeof(m->bt_addr));
        snprintf(m->bt_name, sizeof(m->bt_name), "%s", devs[d].name);
        // NOLINTEND(clang-analyzer-security.ArrayBound)
        go(m, MENU_BT_DEVICE, 0);
      }
    }
    break;
  case MENU_BT_DEVICE: {
    menu_bt_device_t dev;
    if (bt_find(m, env, &dev) < 0) {
      bt_open_list(m, 0);
      break;
    }
    if (!env->bt_ready()) {
      break;
    }
    if (dev.connected && m->cursor == 0) {
      env->bt_disconnect();
    } else {
      go(m, MENU_BT_FORGET, 0);
    }
    break;
  }
  case MENU_BT_FORGET:
    env->bt_forget(m->bt_addr);
    bt_open_list(m, 2);
    break;
  default:
    break;
  }
}

static void back(menu_t *m, const menu_env_t *env) {
  switch (m->page) {
  case MENU_ROOT:
    m->open = false;
    break;
  case MENU_AUDIO:
    go(m, MENU_ROOT, 0);
    break;
  case MENU_DISPLAY:
    go(m, MENU_ROOT, 1);
    break;
  case MENU_STREAMING:
    go(m, MENU_ROOT, 2);
    break;
  case MENU_OUTPUT:
    go(m, MENU_AUDIO, 1);
    break;
  case MENU_AIRPLAY:
    go(m, MENU_STREAMING, streaming_index(env, ST_AIRPLAY));
    break;
  case MENU_SENDSPIN:
    go(m, MENU_STREAMING, streaming_index(env, ST_SENDSPIN));
    break;
  case MENU_SS_FORGET:
    go(m, MENU_SENDSPIN, 1);
    break;
  case MENU_SS_IDENTITY:
    go(m, MENU_SENDSPIN, 2);
    break;
  case MENU_BLUETOOTH:
    go(m, MENU_STREAMING, streaming_index(env, ST_BLUETOOTH));
    break;
  case MENU_BT_DEVICE: {
    menu_bt_device_t dev;
    const int i = bt_find(m, env, &dev);
    bt_open_list(m, i < 0 ? 0 : 2 + i);
    break;
  }
  case MENU_BT_FORGET:
    go(m, MENU_BT_DEVICE, bt_page_connected(m, env) ? 1 : 0);
    break;
  case MENU_ABOUT:
    go(m, MENU_ROOT, 0);
    break;
  default:
    break;
  }
}

bool menu_input(menu_t *m, menu_input_t in, int repeat, const menu_env_t *env) {
  if (!m->open) {
    if (in != MENU_IN_MENU) {
      return false;
    }
    m->open = true;
    go(m, MENU_ROOT, 0);
    return true;
  }
  if (in == MENU_IN_MENU) {
    menu_close(m, env);
    return true;
  }
  if (m->page == MENU_NAME) {
    kb_input(m, in, env);
    return true;
  }
  if (on_eq_page(m)) {
    eq_input(m, in, repeat, env);
    return true;
  }
  const int rows = row_count(m, env);
  if (rows > 0 && m->cursor >= rows) {
    m->cursor = rows - 1; // a device went away under the cursor
  }
  switch (in) {
  case MENU_IN_UP:
    if (m->cursor > 0) {
      m->cursor--;
    }
    break;
  case MENU_IN_DOWN:
    if (m->cursor + 1 < rows) {
      m->cursor++;
    }
    break;
  case MENU_IN_LEFT:
    adjust(m, env, -1, repeat);
    break;
  case MENU_IN_RIGHT:
    adjust(m, env, +1, repeat);
    break;
  case MENU_IN_A:
    choose(m, env);
    break;
  case MENU_IN_B:
    back(m, env);
    break;
  case MENU_IN_SELECT:
    if (m->page == MENU_ROOT) {
      go(m, MENU_ABOUT, -1);
    }
    break;
  default:
    break;
  }
  bt_scroll(m);
  return true;
}

// ---------------------------------------------------------------------------
// View
// ---------------------------------------------------------------------------

static ui_row_t *add_row(ui_menu_t *v, ui_row_kind_t kind, const char *label,
                         const char *value) {
  ui_row_t *r = &v->rows[v->row_count++];
  r->kind = (uint8_t)kind;
  // Cut to the row explicitly: a device name runs longer than a value.
  snprintf(r->label, sizeof(r->label), "%.*s", (int)sizeof(r->label) - 1,
           label);
  snprintf(r->value, sizeof(r->value), "%.*s", (int)sizeof(r->value) - 1,
           value ? value : "");
  return r;
}

static void set_hints(ui_menu_t *v, const char *a, const char *b, const char *c,
                      const char *d) {
  const char *h[UI_MENU_HINTS] = {a, b, c, d};
  for (int i = 0; i < UI_MENU_HINTS; i++) {
    snprintf(v->hints[i], sizeof(v->hints[i]), "%s", h[i] ? h[i] : "");
  }
}

void menu_view(const menu_t *m, const menu_env_t *env, ui_menu_t *v) {
  memset(v, 0, sizeof(*v));
  v->kind = UI_PAGE_LIST;
  v->cursor = (int8_t)m->cursor;
  char value[40];
  switch (m->page) {
  case MENU_ROOT:
    snprintf(v->title, sizeof(v->title), "SETTINGS");
    add_row(v, UI_ROW_LINK, "Audio", NULL);
    add_row(v, UI_ROW_LINK, "Display", NULL);
    add_row(v, UI_ROW_LINK, "Streaming", NULL);
    set_hints(v, "A" DOT "OPEN", "B" DOT "CLOSE", "SELECT" DOT "ABOUT", NULL);
    break;
  case MENU_AUDIO: {
    snprintf(v->title, sizeof(v->title), "SETTINGS" SEP "AUDIO");
    // The mode that plays; one band's setting would suggest it is all there
    // is.
    add_row(v, UI_ROW_LINK, "Equaliser", eq_mode_name(env->eq_mode()));
    add_row(v, UI_ROW_LINK, "Output channel",
            k_channels[env->get_channel() & 3]);
    set_hints(v, "A" DOT "OPEN", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_OUTPUT: {
    snprintf(v->title, sizeof(v->title), "AUDIO" SEP "OUTPUT");
    const int current = env->get_channel();
    for (int i = 0; i < 4; i++) {
      add_row(v, UI_ROW_RADIO, k_channels[i], NULL)->checked = i == current;
    }
    snprintf(v->note, sizeof(v->note),
             "Two badges can make a stereo pair: one left, one right.");
    set_hints(v, "A" DOT "CHOOSE", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_DISPLAY:
    snprintf(v->title, sizeof(v->title), "SETTINGS" SEP "DISPLAY");
    snprintf(value, sizeof(value), "%d%%", env->get_brightness());
    add_row(v, UI_ROW_ADJUST, "Brightness", value);
    add_row(v, UI_ROW_ADJUST, "Screen off after",
            k_blank_names[blank_index(env->get_blank_s())]);
    set_hints(v, "\xE2\x97\x82\xE2\x96\xB8" DOT "ADJUST", "B" DOT "BACK", NULL,
              NULL); // ◂▸
    break;
  case MENU_STREAMING: {
    snprintf(v->title, sizeof(v->title), "SETTINGS" SEP "STREAMING");
    streaming_row_t rows[ST_COUNT];
    const int n = streaming_rows(env, rows);
    char name[sizeof(m->text)];
    for (int i = 0; i < n; i++) {
      switch (rows[i]) {
      case ST_AIRPLAY:
        add_row(v, UI_ROW_LINK, "AirPlay", env->get_airplay_v1() ? "v1" : "v2");
        break;
      case ST_BLUETOOTH:
        add_row(v, UI_ROW_LINK, "Bluetooth", env->bt_enabled() ? "On" : "Off");
        break;
      case ST_SENDSPIN:
        add_row(v, UI_ROW_LINK, "Sendspin",
                env->sendspin_enabled() ? "On" : "Off");
        break;
      case ST_NAME:
        env->get_name(name, sizeof(name));
        add_row(v, UI_ROW_LINK, "Speaker name", name);
        break;
      case ST_WIFI:
        add_row(v, UI_ROW_TOGGLE, "Wi-Fi", env->wifi_enabled() ? "On" : "Off")
            ->dimmed = radio_locked(env, ST_WIFI);
        break;
      default:
        add_row(v, UI_ROW_LINK, "Restart now", NULL);
        break;
      }
    }
    if (env->restart_pending()) {
      snprintf(v->note, sizeof(v->note),
               "A change waits for a restart of the app.");
    } else if (!env->wifi_enabled()) {
      snprintf(v->note, sizeof(v->note),
               "AirPlay and Sendspin start once Wi-Fi is on.");
    }
    set_hints(v, "A" DOT "OPEN", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_BLUETOOTH: {
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "BLUETOOTH");
    v->kind = UI_PAGE_BLUETOOTH;
    const bool on = bt_on(env);
    add_row(v, UI_ROW_TOGGLE, "Bluetooth", on ? "On" : "Off")->dimmed =
        radio_locked(env, ST_BLUETOOTH);
    add_row(v, UI_ROW_TOGGLE, "Visible for pairing",
            env->bt_visible() ? "On" : "Off")
        ->dimmed = !on;
    menu_bt_device_t devs[MENU_BT_DEVICES];
    const int n = bt_list(env, devs);
    const int first = m->list_first > 0 ? m->list_first : 0;
    for (int i = first; i < n && i < first + BT_SHOWN; i++) {
      // The connected device says so where the others have a chevron.
      const char *state = devs[i].connected    ? "Connected"
                          : devs[i].connecting ? "Connecting\xE2\x80\xA6"
                                               : NULL;
      add_row(v, state ? UI_ROW_TOGGLE : UI_ROW_LINK, devs[i].name, state)
          ->dimmed = !on;
    }
    v->cursor =
        (int8_t)(m->cursor < 2 ? m->cursor : 2 + m->cursor - 2 - m->list_first);
    if (n == 0) {
      snprintf(v->note, sizeof(v->note), "No paired devices yet.");
    }
    set_hints(v, "A" DOT "OPEN", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_BT_DEVICE: {
    snprintf(v->title, sizeof(v->title), "BLUETOOTH" SEP "DEVICE");
    v->kind = UI_PAGE_BT_DEVICE;
    menu_bt_device_t dev = {0};
    const bool found = bt_find(m, env, &dev) >= 0;
    snprintf(v->kb_text, sizeof(v->kb_text), "%s",
             found ? dev.name : m->bt_name);
    snprintf(v->kb_label, sizeof(v->kb_label), "%s",
             !found           ? "Not paired"
             : dev.connected  ? "Connected"
             : dev.connecting ? "Connecting\xE2\x80\xA6"
                              : "Paired, not connected");
    const bool ready = found && env->bt_ready();
    if (dev.connected) {
      add_row(v, UI_ROW_TOGGLE, "Disconnect", NULL)->dimmed = !ready;
    }
    add_row(v, UI_ROW_TOGGLE, "Forget this device", NULL)->dimmed = !ready;
    if (!bt_on(env)) {
      snprintf(v->note, sizeof(v->note), "Bluetooth is off.");
    } else if (!env->bt_ready()) {
      snprintf(v->note, sizeof(v->note),
               "Bluetooth waits while AirPlay or Sendspin plays.");
    } else if (!dev.connected) {
      snprintf(v->note, sizeof(v->note),
               "Connect from the phone to play here.");
    }
    set_hints(v, "A" DOT "CHOOSE", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_BT_FORGET:
    snprintf(v->title, sizeof(v->title), "BLUETOOTH" SEP "DEVICE");
    v->kind = UI_PAGE_CONFIRM;
    snprintf(v->kb_text, sizeof(v->kb_text), "Forget %s?", m->bt_name);
    snprintf(v->kb_label, sizeof(v->kb_label), "FORGET");
    snprintf(v->note, sizeof(v->note), "It has to pair again to play here.");
    v->cursor = -1;
    break;
  case MENU_SENDSPIN: {
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "SENDSPIN");
    add_row(v, UI_ROW_TOGGLE, "Sendspin",
            env->sendspin_enabled() ? "On" : "Off");
    add_row(v, UI_ROW_TOGGLE, "Forget paired servers", NULL)->dimmed =
        !ss_can_forget(env);
    add_row(v, UI_ROW_TOGGLE, "New identity", NULL)->dimmed = !ss_running(env);
    v->kind = UI_PAGE_SENDSPIN;
    env->sendspin_info(v->kb_text, sizeof(v->kb_text), v->kb_label,
                       sizeof(v->kb_label));
    bool connected = false;
    const bool running = env->sendspin_paired(&connected) >= 0;
    snprintf(v->note, sizeof(v->note), "%s",
             m->cursor == 0 || !running ? "On/off takes effect after a restart."
             : m->cursor == 1 && connected
                 ? "Unpair a connected server on the server."
             : m->cursor == 1
                 ? "Unpair on the server too, if it is still there."
                 : "Servers see a new speaker; pair it again.");
    set_hints(v, "A" DOT "CHANGE", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_SS_FORGET:
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "SENDSPIN");
    v->kind = UI_PAGE_CONFIRM;
    snprintf(v->kb_text, sizeof(v->kb_text), "Forget all servers?");
    snprintf(v->kb_label, sizeof(v->kb_label), "FORGET");
    snprintf(v->note, sizeof(v->note), "Each has to pair again to play here.");
    v->cursor = -1;
    break;
  case MENU_SS_IDENTITY:
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "SENDSPIN");
    v->kind = UI_PAGE_CONFIRM;
    snprintf(v->kb_text, sizeof(v->kb_text), "A new identity?");
    snprintf(v->kb_label, sizeof(v->kb_label), "NEW IDENTITY");
    snprintf(v->note, sizeof(v->note), "Pairings go; a restart announces it.");
    v->cursor = -1;
    break;
  case MENU_AIRPLAY: {
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "AIRPLAY");
    const bool v1 = env->get_airplay_v1();
    add_row(v, UI_ROW_RADIO, "AirPlay 2", NULL)->checked = !v1;
    add_row(v, UI_ROW_RADIO, "AirPlay 1 (older senders)", NULL)->checked = v1;
    snprintf(v->note, sizeof(v->note), "Takes effect after a restart.");
    set_hints(v, "A" DOT "CHOOSE", "B" DOT "BACK", NULL, NULL);
    break;
  }
  case MENU_NAME:
    v->kind = UI_PAGE_KEYBOARD;
    v->cursor = -1;
    snprintf(v->title, sizeof(v->title), "STREAMING" SEP "NAME");
    snprintf(v->kb_label, sizeof(v->kb_label), "SPEAKER NAME");
    snprintf(v->kb_text, sizeof(v->kb_text), "%s", m->text);
    kb_view(m, v);
    set_hints(v, "A" DOT "TYPE", "B" DOT "DELETE", "SELECT" DOT SHIFT,
              "START" DOT "SAVE");
    break;
  case MENU_EQ_OFF:
    v->kind = UI_PAGE_EQ_OFF;
    snprintf(v->title, sizeof(v->title), "EQ" SEP "OFF");
    v->cursor = -1;
    v->has_curve = true; // flat: memset by menu_view
    snprintf(v->kb_text, sizeof(v->kb_text), "Equaliser off");
    snprintf(v->note, sizeof(v->note),
             "The audio plays as it is. Select steps to Basic, Advanced "
             "and Pro.");
    set_hints(v, "B" DOT "BACK", "SELECT" DOT "BASIC", NULL, NULL);
    break;
  case MENU_EQ_BASIC:
    v->kind = UI_PAGE_EQ_BASIC;
    snprintf(v->title, sizeof(v->title), "EQ" SEP "BASIC");
    v->eq_bands = EQ_BASIC_BANDS;
    for (int i = 0; i < EQ_BASIC_BANDS; i++) {
      add_row(v, UI_ROW_ADJUST, eq_basic_names[i], NULL);
      v->eq_half_db[i] = (int8_t)lroundf(env->eq_gain(EQ_MODE_BASIC, i) * 2.0f);
    }
    set_hints(v, "\xE2\x97\x82\xE2\x96\xB8" DOT "ADJUST", "B" DOT "BACK",
              "SELECT" DOT "ADVANCED", NULL);
    break;
  case MENU_EQ_ADVANCED: {
    v->kind = UI_PAGE_EQ_ADVANCED;
    snprintf(v->title, sizeof(v->title), "EQ" SEP "ADVANCED");
    v->eq_bands = EQ_ADVANCED_BANDS;
    for (int i = 0; i < EQ_ADVANCED_BANDS; i++) {
      v->eq_half_db[i] =
          (int8_t)lroundf(env->eq_gain(EQ_MODE_ADVANCED, i) * 2.0f);
    }
    eq_format_hz(v->eq_head[0], sizeof(v->eq_head[0]),
                 eq_advanced_hz[m->cursor]);
    const int h = v->eq_half_db[m->cursor];
    snprintf(v->eq_head[1], sizeof(v->eq_head[1]), "%s%d.%d dB",
             h > 0 ? "+" : (h < 0 ? "\xE2\x88\x92" : ""), abs(h) / 2,
             (abs(h) % 2) * 5);
    set_hints(v, "\xE2\x97\x82\xE2\x96\xB8" DOT "BAND",
              "\xE2\x96\xB4\xE2\x96\xBE" DOT "GAIN", "B" DOT "BACK",
              "SELECT" DOT "PRO");
    break;
  }
  case MENU_EQ_PRO: {
    v->kind = UI_PAGE_EQ_PRO;
    snprintf(v->title, sizeof(v->title), "EQ" SEP "PRO");
    v->has_curve = true;
    memcpy(v->curve, m->curve, sizeof(v->curve));
    add_row(v, UI_ROW_ADJUST, "Channel", k_eq_channels[env->eq_channel()]);
    v->list_first = (uint8_t)m->list_first;
    for (int r = 0; r < PRO_ROWS_SHOWN; r++) {
      const int slot = m->list_first + r;
      bq_t bq;
      env->eq_section(slot, &bq);
      char sum[40];
      filter_summary(&bq, sum, sizeof(sum));
      ui_row_t *row = add_row(v, UI_ROW_LINK, type_name(bq.type), sum);
      row->number = (uint8_t)(slot + 1);
      row->dimmed = bq.type == BQ_BYPASS;
    }
    v->cursor = (int8_t)(m->cursor == 0 ? 0 : m->cursor - m->list_first);
    set_hints(v, "A" DOT "EDIT", "B" DOT "BACK", "SELECT" DOT "OFF", NULL);
    break;
  }
  case MENU_EQ_FILTER: {
    v->kind = UI_PAGE_EQ_FILTER;
    snprintf(v->title, sizeof(v->title), "PRO" SEP "FILTER %d", m->eq_slot + 1);
    v->has_curve = true;
    memcpy(v->curve, m->curve, sizeof(v->curve));
    bq_t bq;
    env->eq_section(m->eq_slot, &bq);
    char val[40];
    add_row(v, UI_ROW_ADJUST, "Type", type_name(bq.type));
    const int sub_i = index_of(k_subs, SUB_COUNT, bq.sub);
    add_row(v, UI_ROW_ADJUST, "Slope",
            filter_row_live(&bq, 1) && sub_i >= 0 ? k_sub_long[sub_i]
                                                  : "\xE2\x80\x94");
    eq_format_hz(val, sizeof(val), bq.freq_hz);
    add_row(v, UI_ROW_ADJUST, "Frequency",
            filter_row_live(&bq, 2) ? val : "\xE2\x80\x94");
    snprintf(val, sizeof(val), "%s%g dB",
             bq.gain_db > 0.0f ? "+"
                               : (bq.gain_db < 0.0f ? "\xE2\x88\x92" : ""),
             (double)fabsf(bq.gain_db));
    add_row(v, UI_ROW_ADJUST, "Gain",
            filter_row_live(&bq, 3) ? val : "\xE2\x80\x94");
    snprintf(val, sizeof(val), "%g", (double)bq.q);
    add_row(v, UI_ROW_ADJUST, "Q",
            filter_row_live(&bq, 4) ? val : "\xE2\x80\x94");
    for (int r = 0; r < 5; r++) {
      v->rows[r].dimmed = !filter_row_live(&bq, r);
    }
    set_hints(v, "\xE2\x97\x82\xE2\x96\xB8" DOT "ADJUST", "B" DOT "BACK", NULL,
              NULL);
    break;
  }
  case MENU_ABOUT:
    v->kind = UI_PAGE_INFO;
    v->cursor = -1;
    snprintf(v->title, sizeof(v->title), "ABOUT");
    v->row_count = (uint8_t)env->about(v->rows, UI_MENU_ROWS);
    set_hints(v, "B" DOT "BACK", NULL, NULL, NULL);
    break;
  }
}
