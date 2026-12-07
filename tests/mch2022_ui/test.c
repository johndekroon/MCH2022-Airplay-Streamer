// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Renders every MCH2022 badge screen of components/display/mch2022/ui.c with
// the real fonts to a PNG and checks the layout: outside the full-width
// overlays nothing is drawn in the 16 px side margins (but a menu's cursor
// tick). Also walks the settings menu against settings held here.

#include "menu.h"
#include "ui.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define W UI_W
#define H UI_H
// The column's margin, less one pixel for anti-aliased edges and glyphs
// that start a pixel left of their origin.
#define MARGIN 15

static const char *s_out_dir;
static uint16_t s_px[W * H];
static gfx_t s_gfx;
static uint16_t s_cover[UI_COVER * UI_COVER];

// ---------------------------------------------------------------------------
// PNG output
// ---------------------------------------------------------------------------

static void put_chunk(FILE *f, const char *type, const uint8_t *data,
                      uint32_t len) {
  uint8_t be[4] = {len >> 24, len >> 16, len >> 8, len};
  fwrite(be, 1, 4, f);
  fwrite(type, 1, 4, f);
  if (len) {
    fwrite(data, 1, len, f);
  }
  uLong crc = crc32(0, (const Bytef *)type, 4);
  if (len) {
    crc = crc32(crc, data, len);
  }
  uint8_t c[4] = {crc >> 24, crc >> 16, crc >> 8, crc};
  fwrite(c, 1, 4, f);
}

static void write_png(const char *name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.png", s_out_dir, name);
  size_t raw_len = (size_t)H * (1 + W * 3);
  uint8_t *raw = malloc(raw_len);
  assert(raw != NULL);
  for (int y = 0; y < H; y++) {
    uint8_t *row = raw + (size_t)y * (1 + W * 3);
    row[0] = 0; // no filter
    for (int x = 0; x < W; x++) {
      uint16_t p = s_px[y * W + x];
      row[1 + x * 3] = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
      row[2 + x * 3] = (uint8_t)(((p >> 5) & 0x3F) * 255 / 63);
      row[3 + x * 3] = (uint8_t)((p & 0x1F) * 255 / 31);
    }
  }
  uLongf z_len = compressBound(raw_len);
  uint8_t *z = malloc(z_len);
  assert(z != NULL);
  assert(compress2(z, &z_len, raw, raw_len, 9) == Z_OK);

  FILE *f = fopen(path, "wb");
  assert(f != NULL);
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  fwrite(sig, 1, 8, f);
  uint8_t ihdr[13] = {0,        0, W >> 8, W & 0xFF, 0, 0, H >> 8,
                      H & 0xFF, 8, 2,      0,        0, 0};
  put_chunk(f, "IHDR", ihdr, 13);
  put_chunk(f, "IDAT", z, (uint32_t)z_len);
  put_chunk(f, "IEND", NULL, 0);
  fclose(f);
  free(raw);
  free(z);
}

// ---------------------------------------------------------------------------
// Fonts and checks
// ---------------------------------------------------------------------------

static uint8_t *load(const char *dir, const char *name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.bin", dir, name);
  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "missing font %s\n", path);
    exit(1);
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = malloc((size_t)n);
  assert(buf && fread(buf, 1, (size_t)n, f) == (size_t)n);
  fclose(f);
  assert(memcmp(buf, "MF01", 4) == 0);
  return buf;
}

static void check_margins(const char *name, const ui_state_t *st) {
  const uint16_t bg = s_px[0];
  const bool overlay = st->toast || st->show_volume;
  for (int y = 0; y < (overlay ? 176 : H); y++) {
    for (int x = 0; x < W; x++) {
      // A menu marks the selected row with a tick at x 8-10.
      const bool tick = st->mode == UI_MENU && x >= 7 && x < 12;
      if ((x < MARGIN || x >= W - MARGIN) && !tick && s_px[y * W + x] != bg) {
        fprintf(stderr, "%s: drawn in the margin at (%d, %d)\n", name, x, y);
        exit(1);
      }
    }
  }
}

static void render(const char *name, const ui_state_t *st) {
  ui_draw(&s_gfx, st);
  check_margins(name, st);
  write_png(name);
}

static ui_state_t base(ui_mode_t mode) {
  ui_state_t st;
  memset(&st, 0, sizeof(st));
  st.mode = mode;
  snprintf(st.device_name, sizeof(st.device_name), "MCH2022 badge");
  st.wifi = true;
  st.wifi_bars = 3;
  st.bluetooth = true;
  st.has_battery = true;
  st.battery_percent = 82;
  snprintf(st.ssid, sizeof(st.ssid), "MCH2022");
  snprintf(st.ip, sizeof(st.ip), "192.168.1.42");
  st.volume_percent = 45;
  return st;
}

static ui_state_t playing(const char *source) {
  ui_state_t st = base(UI_PLAYING);
  st.source = source;
  snprintf(st.title, sizeof(st.title), "Bohemian Rhapsody");
  snprintf(st.artist, sizeof(st.artist), "Queen");
  snprintf(st.album, sizeof(st.album), "A Night at the Opera");
  st.duration_s = 355;
  st.position_s = 127;
  return st;
}

// A stand-in for album art: a diagonal gradient with a sun.
static void make_cover(void) {
  for (int y = 0; y < UI_COVER; y++) {
    for (int x = 0; x < UI_COVER; x++) {
      int t = (x + y) * 255 / (2 * UI_COVER);
      int r = 0xe8 + (0x7a - 0xe8) * t / 255;
      int g = 0x74 + (0x1f - 0x74) * t / 255;
      int b = 0x3b + (0x3d - 0x3b) * t / 255;
      int dx = x - 78, dy = y - 44;
      if (dx * dx + dy * dy < 26 * 26) {
        r = 0xf6, g = 0xc4, b = 0x53;
      }
      s_cover[y * UI_COVER + x] = GFX_RGB((uint32_t)((r << 16) | (g << 8) | b));
    }
  }
}

// ---------------------------------------------------------------------------
// The settings menu, against settings held here
// ---------------------------------------------------------------------------

static int s_channel, s_brightness = 60, s_blank = 120;
static bool s_v1, s_restarted;
static char s_name[65] = "MCH2022 badge";

static int get_channel(void) {
  return s_channel;
}
static void set_channel(int mode) {
  s_channel = mode;
}
static int get_brightness(void) {
  return s_brightness;
}
static void set_brightness(int p) {
  s_brightness = p;
}
static int get_blank(void) {
  return s_blank;
}
static void set_blank(int s) {
  s_blank = s;
}
static void get_name(char *buf, size_t len) {
  snprintf(buf, len, "%s", s_name);
}
static void set_name(const char *name) {
  snprintf(s_name, sizeof(s_name), "%s", name);
}
static bool get_v1(void) {
  return s_v1;
}
static void set_v1(bool v1) {
  s_v1 = v1;
}
static bool s_sendspin;
static bool restart_pending(void) {
  return s_v1 || s_sendspin;
}
static void restart(void) {
  s_restarted = true;
}
static int about(ui_row_t *rows, int max) {
  static const char *const k[][2] = {
      {"Firmware", "1.9.0"},
      {"IP address", "192.168.1.42"},
      {"Wi-Fi", "MCH2022 \xC2\xB7 \xE2\x88\x92"
                "58 dBm"},
      {"Free memory", "1.2 MB"},
      {"Uptime", "3 h 12 min"},
  };
  int n = 0;
  for (; n < 5 && n < max; n++) {
    snprintf(rows[n].label, sizeof(rows[n].label), "%s", k[n][0]);
    snprintf(rows[n].value, sizeof(rows[n].value), "%s", k[n][1]);
  }
  return n;
}

static int s_eq_mode = EQ_MODE_OFF, s_eq_channel, s_eq_saves;
static float s_basic[EQ_BASIC_BANDS], s_advanced[EQ_ADVANCED_BANDS];
static bq_t s_chain[2][EQ_SLOTS];

static int eq_mode(void) {
  return s_eq_mode;
}
static void eq_set_mode(int mode) {
  s_eq_mode = mode;
}
static float eq_gain(int mode, int band) {
  return mode == EQ_MODE_BASIC ? s_basic[band] : s_advanced[band];
}
static void eq_set_gain(int mode, int band, float db) {
  (mode == EQ_MODE_BASIC ? s_basic : s_advanced)[band] = db;
}
static int eq_channel(void) {
  return s_eq_channel;
}
static void eq_set_channel(int ch) {
  s_eq_channel = ch;
}
static void eq_section(int slot, bq_t *out) {
  *out = s_chain[s_eq_channel == 2 ? 1 : 0][slot];
}
static void eq_set_section(int slot, const bq_t *bq) {
  s_chain[s_eq_channel == 2 ? 1 : 0][slot] = *bq;
}
static void eq_save(void) {
  s_eq_saves++;
}

static bool s_bt = true, s_wifi = true;
static bool bt_enabled(void) {
  return s_bt;
}
static void set_bt_enabled(bool on) {
  s_bt = on;
}

// Five paired devices, the first connected: more than the page shows.
static bool s_visible = true;
static menu_bt_device_t s_devs[5] = {
    {{1, 1, 1, 1, 1, 1}, "John\xE2\x80\x99s iPhone", false, true},
    {{2, 2, 2, 2, 2, 2}, "Pixel 8", false, false},
    {{3, 3, 3, 3, 3, 3}, "MacBook Pro", false, false},
    {{4, 4, 4, 4, 4, 4}, "Kitchen tablet", false, false},
    {{5, 5, 5, 5, 5, 5}, "A phone with a long name, too", false, false},
};
static int s_dev_count = 5;
static bool s_disconnected;
static bool bt_visible(void) {
  return s_visible;
}
static void set_bt_visible(bool on) {
  s_visible = on;
}
static bool bt_ready(void) {
  return s_bt;
}
static int bt_devices(menu_bt_device_t *out, int max) {
  const int n = s_dev_count < max ? s_dev_count : max;
  memcpy(out, s_devs, sizeof(s_devs[0]) * (size_t)n);
  return n;
}
static void bt_disconnect(void) {
  s_disconnected = true;
}
static void bt_forget(const uint8_t addr[6]) {
  for (int i = 0; i < s_dev_count; i++) {
    if (s_devs[i].addr[0] == addr[0]) {
      memmove(&s_devs[i], &s_devs[i + 1],
              sizeof(s_devs[0]) * (size_t)(s_dev_count - i - 1));
      s_dev_count--;
      return;
    }
  }
}
static bool wifi_enabled(void) {
  return s_wifi;
}
static void set_wifi_enabled(bool on) {
  s_wifi = on;
}
static bool sendspin_enabled(void) {
  return s_sendspin;
}
static void set_sendspin_enabled(bool on) {
  s_sendspin = on;
}
// -1: not running this start.
static int s_ss_paired = -1;
static bool s_ss_connected;
static int s_ss_forgets, s_ss_identities;
static void sendspin_info(char *pin, size_t pin_len, char *server,
                          size_t server_len) {
  snprintf(pin, pin_len, "%s", s_ss_paired < 0 ? "\xE2\x80\x94" : "2741 0583");
  if (s_ss_paired < 0) {
    snprintf(server, server_len, "Not running");
  } else if (s_ss_connected) {
    snprintf(server, server_len, "Connected");
  } else {
    snprintf(server, server_len, "%d paired", s_ss_paired);
  }
}
static int sendspin_paired(bool *connected) {
  *connected = s_ss_connected;
  return s_ss_paired;
}
static void sendspin_forget(void) {
  s_ss_forgets++;
  s_ss_paired = 0;
}
static void sendspin_new_identity(void) {
  s_ss_identities++;
  s_ss_paired = 0;
}

static const menu_env_t k_env = {
    .get_channel = get_channel,
    .set_channel = set_channel,
    .get_brightness = get_brightness,
    .set_brightness = set_brightness,
    .get_blank_s = get_blank,
    .set_blank_s = set_blank,
    .get_name = get_name,
    .set_name = set_name,
    .get_airplay_v1 = get_v1,
    .set_airplay_v1 = set_v1,
    .bt_enabled = bt_enabled,
    .set_bt_enabled = set_bt_enabled,
    .bt_visible = bt_visible,
    .set_bt_visible = set_bt_visible,
    .bt_ready = bt_ready,
    .bt_devices = bt_devices,
    .bt_disconnect = bt_disconnect,
    .bt_forget = bt_forget,
    .wifi_enabled = wifi_enabled,
    .set_wifi_enabled = set_wifi_enabled,
    .sendspin_enabled = sendspin_enabled,
    .set_sendspin_enabled = set_sendspin_enabled,
    .sendspin_info = sendspin_info,
    .sendspin_paired = sendspin_paired,
    .sendspin_forget = sendspin_forget,
    .sendspin_new_identity = sendspin_new_identity,
    .restart_pending = restart_pending,
    .restart = restart,
    .about = about,
    .eq_mode = eq_mode,
    .eq_set_mode = eq_set_mode,
    .eq_gain = eq_gain,
    .eq_set_gain = eq_set_gain,
    .eq_channel = eq_channel,
    .eq_set_channel = eq_set_channel,
    .eq_section = eq_section,
    .eq_set_section = eq_set_section,
    .eq_save = eq_save,
};

static menu_t s_menu;

static void press(menu_input_t in) {
  assert(menu_input(&s_menu, in, 0, &k_env));
}

// Put the cursor on row @p row of a list page.
static void row(int row) {
  for (int i = 0; i < 8; i++) {
    press(MENU_IN_UP);
  }
  for (int i = 0; i < row; i++) {
    press(MENU_IN_DOWN);
  }
  assert(s_menu.cursor == row);
}

// A press held for @p repeats repeats.
static void hold_button(menu_input_t in, int repeats) {
  for (int r = 0; r <= repeats; r++) {
    assert(menu_input(&s_menu, in, r, &k_env));
  }
}

static void render_menu(const char *name) {
  ui_state_t st = base(UI_MENU);
  menu_view(&s_menu, &k_env, &st.menu);
  render(name, &st);
}

static void test_eq(void) {
  for (int c = 0; c < 2; c++) {
    for (int i = 0; i < EQ_SLOTS; i++) {
      bq_init_bypass(&s_chain[c][i]);
    }
  }
  press(MENU_IN_A); // Audio
  // The Equaliser row says which mode plays.
  ui_menu_t view;
  menu_view(&s_menu, &k_env, &view);
  assert(strcmp(view.rows[0].value, "Off") == 0);
  render_menu("menu-audio-eq-off");
  press(MENU_IN_A); // Equaliser: Off
  assert(s_menu.page == MENU_EQ_OFF);
  render_menu("eq-off");
  press(MENU_IN_A); // nothing to change while off
  assert(s_menu.page == MENU_EQ_OFF && s_eq_mode == EQ_MODE_OFF);
  press(MENU_IN_SELECT); // Basic
  assert(s_eq_mode == EQ_MODE_BASIC && s_menu.page == MENU_EQ_BASIC);
  for (int i = 0; i < 6; i++) {
    press(MENU_IN_RIGHT); // bass +3, half a dB a press
  }
  press(MENU_IN_DOWN);
  press(MENU_IN_DOWN);
  for (int i = 0; i < 4; i++) {
    press(MENU_IN_LEFT); // treble -2
  }
  assert(s_basic[0] == 3.0f && s_basic[2] == -2.0f);
  press(MENU_IN_UP);
  press(MENU_IN_UP);
  render_menu("eq-basic");
  hold_button(MENU_IN_RIGHT, 12); // held: faster, and stops at +12
  assert(s_basic[0] == EQ_GAIN_MAX_DB);
  press(MENU_IN_DOWN);
  press(MENU_IN_DOWN);
  press(MENU_IN_DOWN);
  press(MENU_IN_A); // Reset to flat
  assert(s_basic[0] == 0.0f && s_basic[2] == 0.0f);

  press(MENU_IN_SELECT); // Advanced
  assert(s_eq_mode == EQ_MODE_ADVANCED && s_menu.page == MENU_EQ_ADVANCED);
  static const int k_shape[EQ_ADVANCED_BANDS] = {6,  6,  4, 2, -1, -3, -3, -4,
                                                 -3, -1, 1, 2, 4,  5,  4};
  for (int b = 0; b < EQ_ADVANCED_BANDS; b++) {
    const int n = k_shape[b] < 0 ? -k_shape[b] : k_shape[b];
    for (int k = 0; k < n; k++) {
      press(k_shape[b] > 0 ? MENU_IN_UP : MENU_IN_DOWN);
    }
    if (b + 1 < EQ_ADVANCED_BANDS) {
      press(MENU_IN_RIGHT);
    }
  }
  for (int b = 0; b < 11; b++) {
    press(MENU_IN_LEFT);
  }
  assert(s_menu.cursor == 3 && s_advanced[3] == 1.0f);
  render_menu("eq-advanced");

  press(MENU_IN_SELECT); // Pro
  assert(s_eq_mode == EQ_MODE_PRO && s_menu.page == MENU_EQ_PRO);
  press(MENU_IN_DOWN);
  press(MENU_IN_A); // filter 1
  assert(s_menu.page == MENU_EQ_FILTER && s_menu.eq_slot == 0);
  for (int i = 0; i < 5; i++) {
    press(MENU_IN_RIGHT); // Off, Peaking, ... High pass
  }
  assert(s_chain[0][0].type == BQ_HIGHPASS);
  press(MENU_IN_DOWN); // Slope applies to a high pass
  assert(s_menu.cursor == 1);
  press(MENU_IN_DOWN); // Frequency
  press(MENU_IN_DOWN); // Gain and Q do not apply: stays
  assert(s_menu.cursor == 2);
  render_menu("eq-filter");
  press(MENU_IN_B);
  // Filter 2: a peak, cut by 2 dB.
  press(MENU_IN_DOWN);
  press(MENU_IN_A);
  press(MENU_IN_RIGHT); // Peaking
  press(MENU_IN_DOWN);  // skips Slope to Frequency
  for (int i = 0; i < 7; i++) {
    press(MENU_IN_RIGHT);
  }
  press(MENU_IN_DOWN);
  for (int i = 0; i < 4; i++) {
    press(MENU_IN_LEFT);
  }
  assert(s_chain[0][1].gain_db == -2.0f);
  press(MENU_IN_B);
  for (int i = 0; i < 6; i++) {
    press(MENU_IN_DOWN); // scrolls the list
  }
  assert(s_menu.list_first > 0);
  for (int i = 0; i < 6; i++) {
    press(MENU_IN_UP);
  }
  render_menu("eq-pro");
  press(MENU_IN_B); // leaves: saved
  assert(s_menu.page == MENU_AUDIO && s_eq_saves == 1);
  menu_view(&s_menu, &k_env, &view);
  assert(strcmp(view.rows[0].value, "Pro") == 0);
  press(MENU_IN_A); // opens the mode in use
  assert(s_menu.page == MENU_EQ_PRO);
  press(MENU_IN_SELECT); // round to Off
  assert(s_eq_mode == EQ_MODE_OFF && s_menu.page == MENU_EQ_OFF);
  press(MENU_IN_SELECT); // and Basic again, its settings kept
  assert(s_eq_mode == EQ_MODE_BASIC && s_basic[0] == 0.0f);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_AUDIO && s_eq_saves == 2);
  press(MENU_IN_B);
  printf("mch2022 menu: equaliser ok\n");
}

static void test_menu(void) {
  menu_init(&s_menu);
  // Closed, only Menu opens it.
  assert(!menu_input(&s_menu, MENU_IN_A, 0, &k_env));
  press(MENU_IN_MENU);
  assert(s_menu.open && s_menu.page == MENU_ROOT);
  render_menu("menu-root");

  press(MENU_IN_A); // Audio
  render_menu("menu-audio");
  press(MENU_IN_DOWN);
  press(MENU_IN_A); // Output channel
  press(MENU_IN_DOWN);
  render_menu("menu-output");
  press(MENU_IN_A); // Left only
  assert(s_channel == 1);
  press(MENU_IN_B);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_ROOT && s_menu.cursor == 0);
  test_eq();

  press(MENU_IN_DOWN); // Display
  press(MENU_IN_A);
  press(MENU_IN_RIGHT); // the smallest step
  assert(s_brightness == 61);
  hold_button(MENU_IN_RIGHT, 14); // held: on to 100 in a couple of seconds
  assert(s_brightness == 100);
  press(MENU_IN_LEFT);
  hold_button(MENU_IN_LEFT, 5);
  assert(s_brightness == 100 - 1 - (1 + 1 + 1 + 2 + 2 + 2)); // 1, then x2
  press(MENU_IN_DOWN);
  press(MENU_IN_LEFT);
  assert(s_blank == 60);
  render_menu("menu-display");
  press(MENU_IN_B);

  // Streaming: AirPlay, Bluetooth, Sendspin, Speaker name, Wi-Fi.
  press(MENU_IN_DOWN);
  press(MENU_IN_A);
  render_menu("menu-streaming");
  row(0);
  press(MENU_IN_A); // AirPlay
  press(MENU_IN_DOWN);
  press(MENU_IN_A);
  assert(s_v1);
  render_menu("menu-airplay");
  press(MENU_IN_UP);
  press(MENU_IN_A); // back to AirPlay 2
  assert(!s_v1);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_STREAMING && s_menu.cursor == 0);

  // Bluetooth has a page of its own.
  row(1);
  press(MENU_IN_A);
  assert(s_menu.page == MENU_BLUETOOTH && s_menu.cursor == 0);
  render_menu("menu-bluetooth");
  press(MENU_IN_DOWN);
  press(MENU_IN_A);
  assert(!s_visible);
  press(MENU_IN_A);
  assert(s_visible);
  // Down the list: the window follows past the third device.
  for (int i = 0; i < 6; i++) {
    press(MENU_IN_DOWN);
  }
  assert(s_menu.cursor == 6 && s_menu.list_first == 2);
  render_menu("menu-bluetooth-scrolled");
  // The connected device: disconnect, or forget.
  row(2);
  assert(s_menu.list_first == 0);
  press(MENU_IN_A);
  assert(s_menu.page == MENU_BT_DEVICE);
  render_menu("menu-bt-device-connected");
  press(MENU_IN_A);
  assert(s_disconnected);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_BLUETOOTH && s_menu.cursor == 2);
  // One that is not: only forget, after the question.
  row(3);
  press(MENU_IN_A);
  render_menu("menu-bt-device");
  press(MENU_IN_DOWN); // a single row
  assert(s_menu.cursor == 0);
  press(MENU_IN_A);
  assert(s_menu.page == MENU_BT_FORGET);
  render_menu("menu-bt-forget");
  press(MENU_IN_B);
  assert(s_menu.page == MENU_BT_DEVICE && s_menu.cursor == 0);
  press(MENU_IN_A);
  press(MENU_IN_A);
  assert(s_dev_count == 4 && s_menu.page == MENU_BLUETOOTH);

  // Bluetooth off, then Wi-Fi cannot go: the last radio stays on.
  row(0);
  press(MENU_IN_A);
  assert(!s_bt);
  render_menu("menu-bluetooth-off");
  row(2);
  press(MENU_IN_A); // devices wait for Bluetooth
  assert(s_menu.page == MENU_BLUETOOTH);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_STREAMING && s_menu.cursor == 1);
  row(4);
  press(MENU_IN_A);
  assert(s_wifi);
  render_menu("menu-streaming-bt-off");
  row(1);
  press(MENU_IN_A);
  press(MENU_IN_A);
  assert(s_bt);
  press(MENU_IN_B);
  row(4);
  press(MENU_IN_A); // Wi-Fi off now Bluetooth is on
  assert(!s_wifi);
  render_menu("menu-streaming-wifi-off");
  row(1);
  press(MENU_IN_A);
  press(MENU_IN_A); // and now Bluetooth cannot go
  assert(s_bt);
  press(MENU_IN_B);
  row(4);
  press(MENU_IN_A);
  assert(s_wifi);

  row(2);
  press(MENU_IN_A); // Sendspin
  assert(s_menu.page == MENU_SENDSPIN);
  // Not running: its actions wait for it.
  row(1);
  press(MENU_IN_A);
  row(2);
  press(MENU_IN_A);
  assert(s_menu.page == MENU_SENDSPIN && s_ss_forgets + s_ss_identities == 0);
  row(0);
  press(MENU_IN_A);
  assert(s_sendspin);
  render_menu("menu-sendspin");
  // Running, a server connected: that one is unpaired on the server.
  s_ss_paired = 2;
  s_ss_connected = true;
  row(1);
  render_menu("menu-sendspin-connected");
  press(MENU_IN_A);
  assert(s_menu.page == MENU_SENDSPIN && s_ss_forgets == 0);
  // None connected: forget them, after the question.
  s_ss_connected = false;
  render_menu("menu-sendspin-running");
  press(MENU_IN_A);
  assert(s_menu.page == MENU_SS_FORGET);
  render_menu("menu-sendspin-forget");
  press(MENU_IN_B);
  assert(s_menu.page == MENU_SENDSPIN && s_menu.cursor == 1);
  assert(s_ss_forgets == 0);
  press(MENU_IN_A);
  press(MENU_IN_A);
  assert(s_ss_forgets == 1 && s_menu.page == MENU_SENDSPIN &&
         s_menu.cursor == 1);
  press(MENU_IN_A); // nothing left to forget
  assert(s_menu.page == MENU_SENDSPIN && s_ss_forgets == 1);
  // A new identity, also after the question.
  row(2);
  press(MENU_IN_A);
  assert(s_menu.page == MENU_SS_IDENTITY);
  render_menu("menu-sendspin-identity");
  press(MENU_IN_A);
  assert(s_ss_identities == 1 && s_menu.page == MENU_SENDSPIN &&
         s_menu.cursor == 2);
  s_ss_paired = -1;
  row(0);
  press(MENU_IN_B);
  assert(s_menu.page == MENU_STREAMING && s_menu.cursor == 2);
  render_menu("menu-streaming-restart");
  row(5);
  press(MENU_IN_A); // Restart now
  assert(s_restarted);
  row(2);
  press(MENU_IN_A);
  press(MENU_IN_A); // Sendspin off again
  press(MENU_IN_B);

  row(3); // Speaker name
  press(MENU_IN_A);
  assert(s_menu.page == MENU_NAME);
  for (int i = 0; i < 6; i++) {
    press(MENU_IN_B); // "MCH2022 badge" -> "MCH2022"
  }
  assert(strcmp(s_menu.text, "MCH2022") == 0);
  press(MENU_IN_SELECT); // shift
  press(MENU_IN_A);      // row 1, column 0: 'A'
  press(MENU_IN_A);      // 'a', shift was for one letter
  assert(strcmp(s_menu.text, "MCH2022Aa") == 0);
  press(MENU_IN_RIGHT);
  press(MENU_IN_RIGHT);
  press(MENU_IN_RIGHT);
  render_menu("menu-name");
  press(MENU_IN_DOWN); // to the keys row
  press(MENU_IN_DOWN);
  render_menu("menu-name-keys");
  press(MENU_IN_START);
  assert(strcmp(s_name, "MCH2022Aa") == 0);
  assert(s_menu.page == MENU_STREAMING && s_menu.cursor == 3);
  press(MENU_IN_B);

  press(MENU_IN_SELECT); // About
  assert(s_menu.page == MENU_ABOUT);
  render_menu("menu-about");
  press(MENU_IN_B);
  press(MENU_IN_B); // the root: closes
  assert(!s_menu.open);
  printf("mch2022 menu: navigation ok\n");
}

int main(int argc, char **argv) {
  assert(argc == 3);
  s_out_dir = argv[2];
  for (int i = 0; i < UI_FONT_COUNT; i++) {
    ui_set_font((ui_font_t)i, load(argv[1], ui_font_names[i]));
  }
  gfx_init(&s_gfx, s_px, W, H);
  make_cover();

  ui_state_t st = base(UI_SETUP);
  st.wifi = false;
  render("setup", &st);

  st = base(UI_CONNECTING);
  st.wifi = false;
  st.tick = 3;
  render("connecting", &st);

  st = base(UI_READY);
  render("ready", &st);

  // The Wi-Fi icon follows the signal; a change redraws the status bar only.
  for (int bars = 1; bars <= 2; bars++) {
    ui_state_t weaker = base(UI_READY);
    weaker.wifi_bars = bars;
    render(bars == 1 ? "ready-wifi-1" : "ready-wifi-2", &weaker);
    int y0 = 0;
    int y1 = 0;
    assert(ui_damage(&st, &weaker, &y0, &y1) && y0 == 0 && y1 == 36);
  }

  // Bars: three from -60 dBm, two from -70, changing only 2 dB past an edge.
  assert(ui_wifi_bars(-50, 0) == 3);
  assert(ui_wifi_bars(-65, 0) == 2);
  assert(ui_wifi_bars(-80, 0) == 1);
  assert(ui_wifi_bars(-59, 2) == 2); // just past the edge: stays
  assert(ui_wifi_bars(-58, 2) == 3);
  assert(ui_wifi_bars(-61, 3) == 3);
  assert(ui_wifi_bars(-63, 3) == 2);
  assert(ui_wifi_bars(-71, 2) == 2);
  assert(ui_wifi_bars(-73, 2) == 1);
  assert(ui_wifi_bars(-69, 1) == 1);
  assert(ui_wifi_bars(-68, 1) == 2);
  assert(ui_wifi_bars(-90, 3) == 1); // a big drop goes straight down

  st = base(UI_READY);
  st.ethernet = true;
  st.wifi = false;
  st.bluetooth = false;
  st.has_battery = false;
  snprintf(st.ip, sizeof(st.ip), "10.0.2.15");
  render("ready-ethernet", &st);

  st = base(UI_PAIRING);
  st.pair_number = 482913;
  render("pairing", &st);

  st = playing("Bluetooth");
  snprintf(st.title, sizeof(st.title), "Get Lucky");
  snprintf(st.artist, sizeof(st.artist), "Daft Punk");
  snprintf(st.album, sizeof(st.album), "Random Access Memories");
  st.duration_s = 369;
  st.position_s = 108;
  render("playing", &st);

  st = playing("AirPlay");
  st.cover = s_cover;
  render("playing-cover", &st);

  st = playing("AirPlay");
  st.cover = s_cover;
  st.show_volume = true;
  render("playing-cover-volume", &st);

  // Long names in UTF-8, wrapped and cut at a character; paused, with a
  // toast over the progress bar.
  st = playing("AirPlay");
  st.cover = s_cover;
  st.paused = true;
  snprintf(st.title, sizeof(st.title),
           "Één heel lange titel die nooit op één regel past");
  snprintf(st.artist, sizeof(st.artist),
           "Sigur Rós & het Koninklijk Concertgebouworkest");
  snprintf(st.album, sizeof(st.album), "Live in Amsterdam");
  st.duration_s = 384;
  st.position_s = 192;
  st.toast = "Skip from your phone";
  render("paused-toast", &st);

  st = playing("Bluetooth");
  st.title[0] = st.artist[0] = st.album[0] = '\0';
  st.duration_s = 0;
  st.muted = true;
  st.show_volume = true;
  render("bluetooth-muted", &st);

  st = playing("AirPlay");
  st.duration_s = 4000;
  st.position_s = 5000;
  st.battery_percent = 100;
  snprintf(st.device_name, sizeof(st.device_name),
           "A badge with a really very long AirPlay name");
  render("playing-hours", &st);

  st = base(UI_READY);
  st.wifi = false;
  st.wifi_off = true;
  render("ready-wifi-off", &st);

  st = base(UI_READY);
  st.battery_percent = 0;
  st.volume_percent = 100;
  st.show_volume = true;
  snprintf(st.device_name, sizeof(st.device_name), "Badge van Zoë");
  render("ready-volume", &st);

  test_menu();

  printf("mch2022 ui: all screens rendered to %s\n", s_out_dir);
  return 0;
}
