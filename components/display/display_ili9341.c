// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file display_ili9341.c
 * @brief ILI9341 320x240 TFT (MCH2022 badge)
 *
 * LVGL does not fit the original ESP32 next to Wi-Fi, Bluetooth and AirPlay,
 * so mch2022/ui.c draws the screens with mch2022/gfx.c into an RGB565 frame
 * in PSRAM (150 KB). This file collects what they show, redraws when that
 * changes, and sends the frame to the panel in bands of 8 rows, only the
 * bands that changed, through two small DMA buffers in internal RAM; a clock
 * ticking costs one band rather than the screen.
 *
 * The backlight belongs to the board (board_display_backlight()); it goes
 * off after the "Screen off after" setting (CONFIG_DISPLAY_BLANK_TIMEOUT_MS
 * until changed in the menu) on the ready screen and comes
 * back on any button, connection or volume change, or when the badge moves.
 */

#include "display.h"
#include "board_common.h"
#include "ethernet.h"
#include "audio_output.h"
#include "cover.h"
#include "eq_store.h"
#include "mdns_airplay.h"
#include "menu.h"
#include "ui.h"
#include "playback_control.h"
#include "playback_events.h"
#include "settings.h"
#include "wifi.h"
#ifdef CONFIG_BT_A2DP_ENABLE
#include "a2dp_sink.h"
#include "bt_coex.h"
#endif
#ifdef CONFIG_SENDSPIN_ENABLE
#include "sendspin.h"
#endif

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "display_ili9341";

#define LCD_W              UI_W
#define LCD_H              UI_H
#define LCD_HOST           SPI3_HOST
#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define BAND_ROWS          8
#define BAND_COUNT         (LCD_H / BAND_ROWS)
// A band goes out in halves, so the two DMA buffers take 5 KB of internal
// RAM rather than 10: Bluetooth audio wants every bit of it.
#define SEND_ROWS  (BAND_ROWS / 2)
#define SEND_BYTES (LCD_W * SEND_ROWS * sizeof(uint16_t))

#define TASK_PERIOD_MS  200
#define NETWORK_POLL_MS 2000
#define TOAST_MS        2500
#define VOLUME_MS       2000 // the volume overlay after a change
#define HINT_QUEUE_LEN  8

// ILI9341 commands
#define CMD_SLPIN  0x10
#define CMD_SLPOUT 0x11
#define CMD_DISPON 0x29
#define CMD_CASET  0x2A
#define CMD_RASET  0x2B
#define CMD_RAMWR  0x2C
#define CMD_MADCTL 0x36

// MADCTL: row/column exchange for landscape, BGR panel; flipped turns it
// upside down (MX|MY), for a badge held that way (board_display_upside_down()).
#define MADCTL_LANDSCAPE 0x28
#define MADCTL_FLIPPED   0xE8

// ============================================================================
// Panel
// ============================================================================

// The launcher's ILI9341 setup (badgeteam spi-ili9341): command, length,
// parameters; a zero command ends the table.
// clang-format off
static const uint8_t k_init[] = {
    0xCF, 3,  0x00, 0xC1, 0x30,             // power control B
    0xED, 4,  0x64, 0x03, 0x12, 0x81,       // power on sequence
    0xE8, 3,  0x85, 0x00, 0x78,             // driver timing A
    0xCB, 5,  0x39, 0x2C, 0x00, 0x34, 0x02, // power control A
    0xF7, 1,  0x20,                         // pump ratio
    0xEA, 2,  0x00, 0x00,                   // driver timing B
    0xC0, 1,  0x23,                         // power control 1
    0xC1, 1,  0x10,                         // power control 2
    0xC5, 2,  0x3E, 0x28,                   // VCOM 1
    0xC7, 1,  0x86,                         // VCOM 2
    0x3A, 1,  0x55,                         // 16 bits per pixel
    0xB1, 2,  0x00, 0x18,                   // frame rate
    0xB6, 3,  0x08, 0x82, 0x27,             // display function
    0xF2, 1,  0x00,                         // 3-gamma off
    0x26, 1,  0x01,                         // gamma curve
    0xE0, 15, 0x0F, 0x31, 0x2B, 0x0C, 0x0E, // positive gamma
              0x08, 0x4E, 0xF1, 0x37, 0x07,
              0x10, 0x03, 0x0E, 0x09, 0x00,
    0xE1, 15, 0x00, 0x0E, 0x14, 0x03, 0x11, // negative gamma
              0x07, 0x31, 0xC1, 0x48, 0x08,
              0x0F, 0x0C, 0x31, 0x36, 0x0F,
    0x00,
};
// clang-format on

static esp_lcd_panel_io_handle_t s_io;
static uint16_t *s_band[2]; // DMA buffers, alternated so one fills while
                            // the other goes out
static int s_band_next;

static esp_err_t panel_cmd(uint8_t cmd, const void *data, size_t len) {
  return esp_lcd_panel_io_tx_param(s_io, cmd, data, len);
}

// Takes effect for what is written next: the panel's memory keeps the old
// picture until the frame is sent again.
static void panel_turn(bool upside_down) {
  uint8_t madctl = upside_down ? MADCTL_FLIPPED : MADCTL_LANDSCAPE;
  panel_cmd(CMD_MADCTL, &madctl, 1);
}

static esp_err_t panel_init(void) {
#if CONFIG_DISPLAY_SPI_RST >= 0
  gpio_set_direction(CONFIG_DISPLAY_SPI_RST, GPIO_MODE_OUTPUT);
  gpio_set_level(CONFIG_DISPLAY_SPI_RST, 0);
  vTaskDelay(pdMS_TO_TICKS(50));
  gpio_set_level(CONFIG_DISPLAY_SPI_RST, 1);
  vTaskDelay(pdMS_TO_TICKS(120));
#endif
  for (const uint8_t *p = k_init; *p != 0; p += 2 + p[1]) {
    esp_err_t err = panel_cmd(p[0], &p[2], p[1]);
    if (err != ESP_OK) {
      return err;
    }
  }
  panel_turn(board_display_upside_down());
  panel_cmd(CMD_SLPOUT, NULL, 0);
  vTaskDelay(pdMS_TO_TICKS(120));
  return ESP_OK;
}

static void panel_sleep(bool sleep) {
  panel_cmd(sleep ? CMD_SLPIN : CMD_SLPOUT, NULL, 0);
  // Out of sleep the panel needs 120 ms before the next command; into sleep
  // 5 ms.
  vTaskDelay(pdMS_TO_TICKS(sleep ? 5 : 120));
}

// ============================================================================
// Frame
// ============================================================================

// The fonts, as C arrays CMakeLists.txt writes with scripts/gen_binary_c.py.
#define FONT(name) extern const uint8_t mch2022_font_##name[]
FONT(r13);
FONT(r15);
FONT(r16);
FONT(r18);
FONT(r20);
FONT(r22);
FONT(r24);
FONT(r26);
FONT(r28);
FONT(r30);
FONT(r38);
FONT(s10);
FONT(s11);
FONT(s12);
FONT(s13);
FONT(m12);
FONT(l58);

static void load_fonts(void) {
  const uint8_t *const fonts[UI_FONT_COUNT] = {
      mch2022_font_r13, mch2022_font_r15, mch2022_font_r16, mch2022_font_r18,
      mch2022_font_r20, mch2022_font_r22, mch2022_font_r24, mch2022_font_r26,
      mch2022_font_r28, mch2022_font_r30, mch2022_font_r38, mch2022_font_s10,
      mch2022_font_s11, mch2022_font_s12, mch2022_font_s13, mch2022_font_m12,
      mch2022_font_l58,
  };
  for (int i = 0; i < UI_FONT_COUNT; i++) {
    ui_set_font((ui_font_t)i, fonts[i]);
  }
}

// The badge's TN panel shows the cool side of every colour: muted purples
// and greys came out bluish and dark next to the design. The frame keeps the
// design's colours (so tests/mch2022_ui's PNGs match it); on the way to the
// panel each channel goes through a table that lifts the mid tones a little
// and takes blue (and a touch of green) down, set by eye on a badge.
#define PANEL_GAMMA  0.92f
#define PANEL_GAIN_G 0.95f
#define PANEL_GAIN_B 0.62f

static uint8_t s_lut_r[32], s_lut_g[64], s_lut_b[32];

static uint8_t lut_entry(int i, int max, float gain) {
  float v = gain * powf((float)i / (float)max, PANEL_GAMMA);
  return (uint8_t)((float)max * (v > 1.0f ? 1.0f : v) + 0.5f);
}

static void build_lut(void) {
  for (int i = 0; i < 64; i++) {
    if (i < 32) {
      s_lut_r[i] = lut_entry(i, 31, 1.0f);
      s_lut_b[i] = lut_entry(i, 31, PANEL_GAIN_B);
    }
    s_lut_g[i] = lut_entry(i, 63, PANEL_GAIN_G);
  }
}

static inline uint16_t correct(uint16_t p) {
  return (uint16_t)((s_lut_r[p >> 11] << 11) | (s_lut_g[(p >> 5) & 0x3F] << 5) |
                    s_lut_b[p & 0x1F]);
}

static uint16_t *s_frame; // LCD_W x LCD_H RGB565 in PSRAM
static gfx_t s_gfx;
static uint32_t s_band_crc[BAND_COUNT];
static bool s_band_valid;

// Send the bands of rows [y0, y1) whose pixels changed.
static void flush(int y0_rows, int y1_rows) {
  const int first = y0_rows / BAND_ROWS;
  const int last = (y1_rows + BAND_ROWS - 1) / BAND_ROWS;
  for (int band = first; band < last; band++) {
    const int y0 = band * BAND_ROWS;
    const uint16_t *src = s_frame + (size_t)y0 * LCD_W;
    const uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)src,
                                          LCD_W * BAND_ROWS * sizeof(uint16_t));
    if (s_band_valid && crc == s_band_crc[band]) {
      continue;
    }
    s_band_crc[band] = crc;

    for (int half = 0; half < BAND_ROWS; half += SEND_ROWS) {
      // The buffer filled now went out two transfers ago, and the command
      // below waited for that one.
      uint16_t *px = s_band[s_band_next];
      const uint16_t *rows = src + (size_t)half * LCD_W;
      for (int i = 0; i < LCD_W * SEND_ROWS; i++) {
        // Colour-corrected, high byte first as the panel takes it.
        px[i] = __builtin_bswap16(correct(rows[i]));
      }
      const int top = y0 + half;
      const int bottom = top + SEND_ROWS - 1;
      const uint8_t caset[4] = {0, 0, (LCD_W - 1) >> 8, (LCD_W - 1) & 0xFF};
      const uint8_t raset[4] = {top >> 8, top & 0xFF, bottom >> 8,
                                bottom & 0xFF};
      panel_cmd(CMD_CASET, caset, sizeof(caset));
      panel_cmd(CMD_RASET, raset, sizeof(raset));
      esp_lcd_panel_io_tx_color(s_io, CMD_RAMWR, px, SEND_BYTES);
      s_band_next ^= 1;
    }
  }
  s_band_valid = true;
}

// ============================================================================
// State
// ============================================================================

typedef enum {
  PLAY_IDLE,
  PLAY_CONNECTED,
  PLAY_PLAYING,
  PLAY_PAUSED,
} play_state_t;

static struct {
  char title[METADATA_STRING_MAX];
  char artist[METADATA_STRING_MAX];
  char album[METADATA_STRING_MAX];
  uint32_t duration_s;
  uint32_t position_s;
  int64_t sync_us; // when position_s was true; 0 while not advancing
  play_state_t state;
  // Cover art: a JPEG waiting for the display task, and whether the cover
  // shown belongs to an earlier track.
  uint8_t *art;
  size_t art_len;
  bool cover_stale;
  int64_t art_us; // when the latest cover arrived
} s_play;

// The cover on screen, decoded by the display task.
static uint16_t *s_cover; // UI_COVER x UI_COVER RGB565 in PSRAM
static bool s_cover_valid;
static uint32_t s_cover_id;
static uint32_t s_cover_crc; // of the JPEG on screen: senders repeat it

// A Mac sends the cover just before the new title, so a cover that came in
// this long before a track change belongs to the new track.
#define COVER_LEAD_US 2000000LL

// Under s_play_mutex: drop the cover with the track it belonged to.
static void forget_cover_locked(void) {
  heap_caps_free(s_play.art);
  s_play.art = NULL;
  s_play.art_len = 0;
  s_play.cover_stale = true;
}

static SemaphoreHandle_t s_play_mutex;
static QueueHandle_t s_hints;

static void on_playback_event(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)user_data;
  int64_t now = esp_timer_get_time();
  xSemaphoreTake(s_play_mutex, portMAX_DELAY);
  switch (event) {
  case PLAYBACK_EVENT_CONNECTED:
  case PLAYBACK_EVENT_DISCONNECTED:
    forget_cover_locked();
    memset(&s_play, 0, offsetof(typeof(s_play), art));
    s_play.state =
        event == PLAYBACK_EVENT_CONNECTED ? PLAY_CONNECTED : PLAY_IDLE;
    break;
  case PLAYBACK_EVENT_PLAYING:
    // Unmuting says PLAYING of a stream that never stopped: keep its clock.
    if (s_play.state != PLAY_PLAYING || s_play.sync_us == 0) {
      s_play.sync_us = now;
    }
    s_play.state = PLAY_PLAYING;
    break;
  case PLAYBACK_EVENT_PAUSED:
    // Muting says PAUSED, but the stream plays on: the screen shows MUTED
    // instead, and the position keeps running.
    if (playback_control_is_muted()) {
      break;
    }
    if (s_play.sync_us > 0) {
      s_play.position_s += (uint32_t)((now - s_play.sync_us) / 1000000);
    }
    s_play.sync_us = 0;
    s_play.state = PLAY_PAUSED;
    break;
  case PLAYBACK_EVENT_METADATA:
    if (data) {
      const playback_metadata_t *m = &data->metadata;
      bool new_track = m->title[0] && strcmp(m->title, s_play.title) != 0;
      if (new_track && now - s_play.art_us > COVER_LEAD_US) {
        forget_cover_locked();
      }
      if (m->title[0]) {
        snprintf(s_play.title, sizeof(s_play.title), "%s", m->title);
      }
      if (m->artist[0] || new_track) {
        snprintf(s_play.artist, sizeof(s_play.artist), "%s", m->artist);
      }
      if (m->album[0] || new_track) {
        snprintf(s_play.album, sizeof(s_play.album), "%s", m->album);
      }
      if (m->duration_secs) {
        s_play.duration_s = m->duration_secs;
      }
      if (new_track || m->position_secs || s_play.position_s == 0) {
        s_play.position_s = m->position_secs;
        s_play.sync_us = s_play.state == PLAY_PLAYING ? now : 0;
      }
    }
    break;
  }
  xSemaphoreGive(s_play_mutex);
}

// The sender's cover art, on its task: copy the JPEG for the display task.
static void on_artwork(playback_source_t source, const uint8_t *data,
                       size_t len, const char *mime, void *user_data) {
  (void)source;
  (void)user_data;
  uint8_t *copy = NULL;
  if (len > 0 && mime && strstr(mime, "jpeg")) {
    copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (copy) {
      memcpy(copy, data, len);
    }
  }
  xSemaphoreTake(s_play_mutex, portMAX_DELAY);
  heap_caps_free(s_play.art);
  s_play.art = copy;
  s_play.art_len = copy ? len : 0;
  s_play.cover_stale = copy == NULL; // a PNG or a clear: no cover
  s_play.art_us = esp_timer_get_time();
  xSemaphoreGive(s_play_mutex);
}

// On the display task: take a waiting JPEG or a stale flag.
static void update_cover(void) {
  xSemaphoreTake(s_play_mutex, portMAX_DELAY);
  uint8_t *art = s_play.art;
  size_t len = s_play.art_len;
  bool stale = s_play.cover_stale;
  s_play.art = NULL;
  s_play.art_len = 0;
  s_play.cover_stale = false;
  xSemaphoreGive(s_play_mutex);
  if (stale && s_cover_valid) {
    s_cover_valid = false;
    s_cover_id++;
  }
  if (art) {
    const uint32_t crc = esp_rom_crc32_le(0, art, len);
    if (!s_cover_valid || crc != s_cover_crc) {
      s_cover_valid = s_cover && cover_decode(art, len, s_cover);
      s_cover_crc = crc;
      s_cover_id++;
    }
    heap_caps_free(art);
  }
}

// Read every NETWORK_POLL_MS rather than every frame: the name and the
// configured network come from NVS.
typedef struct {
  char device_name[65];
  char ip[16];
  char ssid[33];
  bool connected;
  bool ethernet; // connected over Ethernet (the emulator's open_eth)
  bool wifi_off; // switched off in the menu
  bool configured;
  int wifi_bars; // the signal, for the status bar's icon
} network_t;

static void read_network(network_t *net) {
  const int wifi_bars = net->wifi_bars;
  memset(net, 0, sizeof(*net));
  settings_get_device_name(net->device_name, sizeof(net->device_name));
  net->ethernet = ethernet_is_connected();
  net->connected = net->ethernet || wifi_is_connected();
  net->configured = settings_has_wifi_credentials();
  net->wifi_off = !settings_wifi_enabled() && !net->ethernet;
  if (net->configured) {
    settings_get_wifi_ssid(net->ssid, sizeof(net->ssid));
  }
  if (net->ethernet) {
    ethernet_get_ip_str(net->ip, sizeof(net->ip));
  } else if (net->connected) {
    wifi_get_ip_str(net->ip, sizeof(net->ip));
    wifi_ap_record_t ap;
    net->wifi_bars = esp_wifi_sta_get_ap_info(&ap) == ESP_OK
                         ? ui_wifi_bars(ap.rssi, wifi_bars)
                         : wifi_bars;
  }
}

static const char *source_name(playback_source_t source) {
  switch (source) {
  case PLAYBACK_SOURCE_AIRPLAY:
    return "AirPlay";
  case PLAYBACK_SOURCE_BLUETOOTH:
    return "Bluetooth";
  case PLAYBACK_SOURCE_SENDSPIN:
    return "Sendspin";
  default:
    return "";
  }
}

static bool menu_fill(ui_menu_t *view, uint32_t now);

static void fill_state(ui_state_t *st, const network_t *net) {
  memset(st, 0, sizeof(*st));
  xSemaphoreTake(s_play_mutex, portMAX_DELAY);
  play_state_t state = s_play.state;
  snprintf(st->title, sizeof(st->title), "%s", s_play.title);
  snprintf(st->artist, sizeof(st->artist), "%s", s_play.artist);
  snprintf(st->album, sizeof(st->album), "%s", s_play.album);
  st->duration_s = s_play.duration_s;
  st->cover = s_cover_valid ? s_cover : NULL;
  st->cover_id = s_cover_id;
  st->position_s = s_play.position_s;
  if (s_play.sync_us > 0) {
    st->position_s +=
        (uint32_t)((esp_timer_get_time() - s_play.sync_us) / 1000000);
  }
  xSemaphoreGive(s_play_mutex);

  bool pairing = false;
#ifdef CONFIG_BT_SSP_CONFIRM_ON_DEVICE
  pairing = bt_a2dp_sink_pairing_pending(&st->pair_number);
#endif
  if (pairing) {
    st->mode = UI_PAIRING;
  } else if (menu_fill(&st->menu, (uint32_t)(esp_timer_get_time() / 1000))) {
    st->mode = UI_MENU;
  } else if (state != PLAY_IDLE) {
    st->mode = UI_PLAYING;
  } else if (net->connected || net->wifi_off) {
    st->mode = UI_READY;
  } else if (net->configured) {
    st->mode = UI_CONNECTING;
  } else {
    st->mode = UI_SETUP;
  }
  // Playing until paused: CONNECTED is the moment before the first audio.
  st->paused = state == PLAY_PAUSED;
  st->source = source_name(playback_events_active_source());

  snprintf(st->device_name, sizeof(st->device_name), "%s", net->device_name);
  snprintf(st->ssid, sizeof(st->ssid), "%s", net->ssid);
  snprintf(st->ip, sizeof(st->ip), "%s", net->ip);
  st->ethernet = net->ethernet;
  st->wifi = net->connected && !net->ethernet;
  st->wifi_bars = net->wifi_bars;
#ifdef CONFIG_BT_A2DP_ENABLE
  st->bluetooth = settings_bt_enabled();
#endif
  st->wifi_off = net->wifi_off;
  st->muted = playback_control_is_muted();
  st->volume_percent = playback_control_get_level_percent();
  st->has_battery = board_battery_read(&st->battery_percent, &st->charging);
}

static ui_state_t s_drawn; // what the frame shows
// What it should show: display_init()'s first frame, then the task's.
static ui_state_t s_state;
static bool s_drawn_valid;

// Redraw what changed since the last frame: usually a few rows (the play
// position ticking), which keeps the frame in PSRAM from being rewritten
// and read back whole every second.
static void draw(const ui_state_t *st) {
  int y0 = 0;
  int y1 = LCD_H;
  if (s_drawn_valid && !ui_damage(&s_drawn, st, &y0, &y1)) {
    return;
  }
  gfx_clip(&s_gfx, 0, y0, LCD_W, y1);
  ui_draw(&s_gfx, st);
  gfx_unclip(&s_gfx);
  s_drawn = *st;
  s_drawn_valid = true;
  flush(y0, y1);
}

// ============================================================================
// Settings menu
// ============================================================================

#define MENU_IDLE_MS 60000 // an untouched menu closes
#define NVS_NS       "display"

static menu_t s_menu;
static SemaphoreHandle_t s_menu_mutex;
static uint32_t s_menu_input_ms;
static TaskHandle_t s_task;
static int s_brightness = CONFIG_DISPLAY_BRIGHTNESS;
static int s_blank_s = CONFIG_DISPLAY_BLANK_TIMEOUT_MS / 1000;
static bool s_lit = true; // the display task's: backlight follows the setting

static void nvs_save_u16(const char *key, uint16_t value) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_u16(h, key, value);
    nvs_commit(h);
    nvs_close(h);
  }
}

static void load_display_settings(void) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
    return;
  }
  uint16_t v;
  if (nvs_get_u16(h, "bright", &v) == ESP_OK && v >= 10 && v <= 100) {
    s_brightness = v;
  }
  if (nvs_get_u16(h, "blank", &v) == ESP_OK) {
    s_blank_s = v;
  }
  nvs_close(h);
}

static int env_get_channel(void) {
  return (int)audio_output_get_channel_mode();
}

static void env_set_channel(int mode) {
  audio_output_set_channel_mode((audio_channel_mode_t)mode);
}

static int env_get_brightness(void) {
  return s_brightness;
}

static void env_set_brightness(int percent) {
  s_brightness = percent;
  nvs_save_u16("bright", (uint16_t)percent);
  if (s_lit) {
    board_display_backlight(percent);
  }
}

static int env_get_blank_s(void) {
  return s_blank_s;
}

static void env_set_blank_s(int seconds) {
  s_blank_s = seconds;
  nvs_save_u16("blank", (uint16_t)seconds);
}

static void env_get_name(char *buf, size_t len) {
  if (settings_get_device_name(buf, len) != ESP_OK) {
    buf[0] = '\0';
  }
}

// The new name everywhere at once: host name, AirPlay (mDNS; /info reads
// the setting) and Bluetooth, so nothing waits for a restart.
static void env_set_name(const char *name) {
  if (settings_set_device_name(name) == ESP_OK) {
    wifi_set_hostname(name);
    ethernet_set_hostname(name);
    mdns_airplay_rename();
#ifdef CONFIG_BT_A2DP_ENABLE
    bt_a2dp_sink_set_name(name);
#endif
  }
}

static bool env_get_airplay_v1(void) {
  return settings_airplay_v1_configured();
}

static void env_set_airplay_v1(bool v1) {
  settings_set_airplay_v1(v1);
}

#ifdef CONFIG_BT_A2DP_ENABLE
static bool env_bt_enabled(void) {
  return settings_bt_enabled();
}

static void env_set_bt_enabled(bool on) {
  settings_set_bt_enabled(on);
  bt_coex_post(on ? BT_COEX_EVT_USER_ON : BT_COEX_EVT_USER_OFF);
}

static bool env_bt_visible(void) {
  return settings_bt_visible();
}

static void env_set_bt_visible(bool on) {
  bt_a2dp_sink_set_visible(on);
}

static bool env_bt_ready(void) {
  return settings_bt_enabled() && !bt_a2dp_sink_is_suspended();
}

static int env_bt_devices(menu_bt_device_t *out, int max) {
  bt_a2dp_device_t devs[MENU_BT_DEVICES];
  const int n =
      bt_a2dp_sink_devices(devs, max < MENU_BT_DEVICES ? max : MENU_BT_DEVICES);
  for (int i = 0; i < n; i++) {
    memcpy(out[i].addr, devs[i].addr, sizeof(out[i].addr));
    snprintf(out[i].name, sizeof(out[i].name), "%s", devs[i].name);
    out[i].connecting = devs[i].connecting;
    out[i].connected = devs[i].connected;
  }
  return n;
}

static void env_bt_disconnect(void) {
  bt_a2dp_sink_disconnect();
}

static void env_bt_forget(const uint8_t addr[6]) {
  bt_a2dp_sink_forget(addr);
}
#endif

static bool env_wifi_enabled(void) {
  return settings_wifi_enabled();
}

static void env_set_wifi_enabled(bool on) {
  wifi_set_enabled(on);
}

#ifdef CONFIG_SENDSPIN_ENABLE
static bool env_sendspin_enabled(void) {
  return settings_sendspin_enabled_configured();
}

static void env_set_sendspin_enabled(bool on) {
  settings_set_sendspin_enabled(on);
}

static void env_sendspin_info(char *pin, size_t pin_len, char *server,
                              size_t server_len) {
  if (!settings_sendspin_enabled()) {
    snprintf(pin, pin_len, "\xE2\x80\x94"); // —
    snprintf(server, server_len, "Not running");
    return;
  }
  // Grouped in fours, as the design shows it.
  const char *p = sendspin_pairing_pin();
  snprintf(pin, pin_len, "%.4s %.4s", p, strlen(p) > 4 ? p + 4 : "");
  const unsigned paired = sendspin_paired_count();
  if (sendspin_server_connected()) {
    snprintf(server, server_len, "Connected");
  } else if (paired > 0) {
    snprintf(server, server_len, "%u paired", paired);
  } else {
    snprintf(server, server_len, "None paired");
  }
}

static int env_sendspin_paired(bool *connected) {
  *connected = false;
  if (!settings_sendspin_enabled()) {
    return -1;
  }
  *connected = sendspin_server_connected();
  return (int)sendspin_paired_count();
}

static void env_sendspin_forget(void) {
  esp_err_t err = sendspin_forget_pairings();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Forgetting Sendspin servers: %s", esp_err_to_name(err));
  }
}

// mDNS announces the new identity only from the next start.
static bool s_sendspin_new_identity;

static void env_sendspin_new_identity(void) {
  esp_err_t err = sendspin_reset_identity();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "New Sendspin identity: %s", esp_err_to_name(err));
    return;
  }
  s_sendspin_new_identity = true;
}
#endif

static bool env_restart_pending(void) {
  bool pending = settings_airplay_v1_configured() != settings_airplay_v1();
#ifdef CONFIG_SENDSPIN_ENABLE
  pending =
      pending ||
      settings_sendspin_enabled_configured() != settings_sendspin_enabled() ||
      s_sendspin_new_identity;
#endif
  return pending;
}

static void env_restart(void) {
  ESP_LOGI(TAG, "Restart from the menu");
  board_restart();
}

static void format_bytes(char *buf, size_t len, size_t bytes) {
  if (bytes >= 1024 * 1024) {
    snprintf(buf, len, "%u.%u MB", (unsigned)(bytes >> 20),
             (unsigned)((bytes % (1024 * 1024)) * 10 / (1024 * 1024)));
  } else {
    snprintf(buf, len, "%u KB", (unsigned)(bytes >> 10));
  }
}

static int env_about(ui_row_t *rows, int max) {
  int n = 0;
#define ROW(l, ...)                                                \
  do {                                                             \
    if (n < max) {                                                 \
      snprintf(rows[n].label, sizeof(rows[n].label), "%s", l);     \
      snprintf(rows[n].value, sizeof(rows[n].value), __VA_ARGS__); \
      n++;                                                         \
    }                                                              \
  } while (0)
  ROW("Firmware", "%s", esp_app_get_description()->version);
  char ip[16] = "";
  if (ethernet_is_connected()) {
    ethernet_get_ip_str(ip, sizeof(ip));
  } else if (wifi_is_connected()) {
    wifi_get_ip_str(ip, sizeof(ip));
  }
  ROW("IP address", "%s", ip[0] ? ip : "\xE2\x80\x94"); // —
  wifi_ap_record_t ap;
  if (!ethernet_is_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    ROW("Wi-Fi", "%.32s \xC2\xB7 \xE2\x88\x92%d dBm", (const char *)ap.ssid,
        -ap.rssi); // · −
  } else {
    ROW("Network", "%s",
        ethernet_is_connected() ? "Ethernet" : "Not connected");
  }
  char mem[24];
  format_bytes(mem, sizeof(mem), heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
  ROW("Free memory", "%s", mem);
  const uint32_t min = (uint32_t)(esp_timer_get_time() / 60000000LL);
  if (min >= 60) {
    ROW("Uptime", "%u h %u min", (unsigned)(min / 60), (unsigned)(min % 60));
  } else {
    ROW("Uptime", "%u min", (unsigned)min);
  }
#undef ROW
  return n;
}

static const menu_env_t k_env = {
    .get_channel = env_get_channel,
    .set_channel = env_set_channel,
    .get_brightness = env_get_brightness,
    .set_brightness = env_set_brightness,
    .get_blank_s = env_get_blank_s,
    .set_blank_s = env_set_blank_s,
    .get_name = env_get_name,
    .set_name = env_set_name,
    .get_airplay_v1 = env_get_airplay_v1,
    .set_airplay_v1 = env_set_airplay_v1,
#ifdef CONFIG_BT_A2DP_ENABLE
    .bt_enabled = env_bt_enabled,
    .set_bt_enabled = env_set_bt_enabled,
    .bt_visible = env_bt_visible,
    .set_bt_visible = env_set_bt_visible,
    .bt_ready = env_bt_ready,
    .bt_devices = env_bt_devices,
    .bt_disconnect = env_bt_disconnect,
    .bt_forget = env_bt_forget,
#endif
    .wifi_enabled = env_wifi_enabled,
    .set_wifi_enabled = env_set_wifi_enabled,
#ifdef CONFIG_SENDSPIN_ENABLE
    .sendspin_enabled = env_sendspin_enabled,
    .set_sendspin_enabled = env_set_sendspin_enabled,
    .sendspin_info = env_sendspin_info,
    .sendspin_paired = env_sendspin_paired,
    .sendspin_forget = env_sendspin_forget,
    .sendspin_new_identity = env_sendspin_new_identity,
#endif
    .restart_pending = env_restart_pending,
    .restart = env_restart,
    .about = env_about,
    .eq_mode = eq_store_mode,
    .eq_set_mode = eq_store_set_mode,
    .eq_gain = eq_store_gain,
    .eq_set_gain = eq_store_set_gain,
    .eq_channel = eq_store_channel,
    .eq_set_channel = eq_store_set_channel,
    .eq_section = eq_store_section,
    .eq_set_section = eq_store_set_section,
    .eq_save = eq_store_save,
};

// On the board's button task.
bool display_input(display_input_t in, int repeat) {
  static const menu_input_t k_map[] = {
      [DISPLAY_IN_UP] = MENU_IN_UP,       [DISPLAY_IN_DOWN] = MENU_IN_DOWN,
      [DISPLAY_IN_LEFT] = MENU_IN_LEFT,   [DISPLAY_IN_RIGHT] = MENU_IN_RIGHT,
      [DISPLAY_IN_A] = MENU_IN_A,         [DISPLAY_IN_B] = MENU_IN_B,
      [DISPLAY_IN_MENU] = MENU_IN_MENU,   [DISPLAY_IN_SELECT] = MENU_IN_SELECT,
      [DISPLAY_IN_START] = MENU_IN_START,
  };
  if (!s_menu_mutex || (unsigned)in >= sizeof(k_map) / sizeof(k_map[0])) {
    return false;
  }
  xSemaphoreTake(s_menu_mutex, portMAX_DELAY);
  const bool taken = menu_input(&s_menu, k_map[in], repeat, &k_env);
  s_menu_input_ms = (uint32_t)(esp_timer_get_time() / 1000);
  xSemaphoreGive(s_menu_mutex);
  if (taken && s_task) {
    xTaskNotifyGive(s_task); // draw it now, not at the next tick
  }
  return taken;
}

// The menu as it stands, for the frame; closes one left alone.
static bool menu_fill(ui_menu_t *view, uint32_t now) {
  xSemaphoreTake(s_menu_mutex, portMAX_DELAY);
  // Signed: a button can land between taking `now` and this lock.
  if (s_menu.open && (int32_t)(now - s_menu_input_ms) > MENU_IDLE_MS) {
    menu_close(&s_menu, &k_env);
  }
  const bool open = s_menu.open;
  if (open) {
    menu_view(&s_menu, &k_env, view);
  }
  xSemaphoreGive(s_menu_mutex);
  return open;
}

// ============================================================================
// Display task
// ============================================================================

static uint32_t now_ms(void) {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

static void set_lit(bool lit) {
  if (lit) {
    panel_sleep(false);
    s_band_valid = false; // redraw and resend the whole screen on waking
    s_drawn_valid = false;
  } else {
    board_display_backlight(0);
    panel_sleep(true);
  }
}

static void display_task(void *arg) {
  (void)arg;
  network_t net = {0};
  read_network(&net);
  uint32_t last_net_ms = now_ms();
  uint32_t last_activity_ms = now_ms();
  uint32_t toast_until_ms = 0;
  uint32_t volume_until_ms = 0;
  uint32_t tick = 0;
  const char *toast = NULL;
  ui_mode_t last_mode = UI_SETUP;
  bool lit = true;
  bool backlight_on = false; // display_init() leaves it to the first frame
  bool upside_down = board_display_upside_down(); // as panel_init() set it
  int last_volume = -1;
  bool last_muted = false;

  while (true) {
    uint32_t now = now_ms();
    if (now - last_net_ms >= NETWORK_POLL_MS) {
      read_network(&net);
      last_net_ms = now;
    }

    update_cover();
    ui_state_t *const st = &s_state;
    fill_state(st, &net);
    bool wake = st->mode != last_mode;
    last_mode = st->mode;

    display_hint_t hint;
    while (xQueueReceive(s_hints, &hint, 0) == pdTRUE) {
      switch (hint) {
      case DISPLAY_HINT_SKIP_UNAVAILABLE:
        toast = "Skip from your phone";
        toast_until_ms = now + TOAST_MS;
        wake = true;
        break;
      case DISPLAY_HINT_ACTIVITY:
        wake = true;
        break;
      default:
        break;
      }
    }
    if (toast != NULL && (int32_t)(now - toast_until_ms) >= 0) {
      toast = NULL;
    }
    // Volume or mute changed, from a button or from the sender's slider.
    if (last_volume >= 0 &&
        (st->volume_percent != last_volume || st->muted != last_muted)) {
      wake = true;
      volume_until_ms = now + VOLUME_MS;
    }
    last_volume = st->volume_percent;
    last_muted = st->muted;

    // The badge turned over: the same frame, sent again the other way up.
    if (board_display_upside_down() != upside_down) {
      upside_down = !upside_down;
      panel_turn(upside_down);
      s_band_valid = false;
      s_drawn_valid = false;
      wake = true;
    }

    if (wake) {
      last_activity_ms = now;
    }
    const bool want_lit = s_blank_s == 0 || st->mode != UI_READY ||
                          now - last_activity_ms < (uint32_t)s_blank_s * 1000U;
    if (want_lit != lit) {
      ESP_LOGI(TAG, "Screen %s", want_lit ? "on" : "off (idle)");
      lit = want_lit;
      s_lit = lit;
      set_lit(lit);
    }
    if (lit) {
      st->toast = toast;
      // Muted stays on the now-playing screen: the music plays on unheard.
      st->show_volume = (st->muted && st->mode == UI_PLAYING) ||
                        (int32_t)(now - volume_until_ms) < 0;
      // Only the connecting screen moves on its own.
      st->tick = st->mode == UI_CONNECTING ? tick++ : 0;
      draw(st);
      // After the frame, so a woken screen does not flash the old one.
      if (!backlight_on) {
        board_display_backlight(s_brightness);
        backlight_on = true;
      }
    } else {
      backlight_on = false; // set_lit(false) turned it off
    }
    // A button for the menu wakes it early.
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TASK_PERIOD_MS));
  }
}

// ============================================================================
// Public API
// ============================================================================

void display_hint(display_hint_t hint) {
  if (s_hints) {
    xQueueSend(s_hints, &hint, 0);
  }
}

void display_init(void *bus) {
  s_play_mutex = xSemaphoreCreateMutex();
  s_menu_mutex = xSemaphoreCreateMutex();
  menu_init(&s_menu);
  load_display_settings();
  eq_store_init(); // after audio_eq_init(), which app_main ran earlier
  s_hints = xQueueCreate(HINT_QUEUE_LEN, sizeof(display_hint_t));
  s_frame = heap_caps_calloc((size_t)LCD_W * LCD_H, sizeof(uint16_t),
                             MALLOC_CAP_SPIRAM);
  for (int i = 0; i < 2; i++) {
    s_band[i] = heap_caps_malloc(SEND_BYTES, MALLOC_CAP_DMA);
  }
  if (!s_play_mutex || !s_menu_mutex || !s_hints || !s_frame || !s_band[0] ||
      !s_band[1]) {
    ESP_LOGE(TAG, "Out of memory: no display");
    return;
  }

  spi_host_device_t host =
      (bus != NULL) ? (spi_host_device_t)(intptr_t)bus : LCD_HOST;
  if (bus == NULL) {
    const spi_bus_config_t buscfg = {
        .mosi_io_num = CONFIG_DISPLAY_SPI_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = CONFIG_DISPLAY_SPI_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SEND_BYTES,
    };
    esp_err_t err = spi_bus_initialize(host, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "SPI bus: %s", esp_err_to_name(err));
      return;
    }
  }

  const esp_lcd_panel_io_spi_config_t io_cfg = {
      .dc_gpio_num = CONFIG_DISPLAY_SPI_DC,
      .cs_gpio_num = CONFIG_DISPLAY_SPI_CS,
      .pclk_hz = LCD_PIXEL_CLOCK_HZ,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
      .spi_mode = 0,
      .trans_queue_depth = 2,
  };
  esp_err_t err =
      esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)host, &io_cfg, &s_io);
  if (err == ESP_OK) {
    err = panel_init();
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Panel: %s", esp_err_to_name(err));
    return;
  }

  load_fonts();
  build_lut();
  gfx_init(&s_gfx, s_frame, LCD_W, LCD_H);

  // The first frame before the panel shows anything.
  network_t net = {0};
  read_network(&net);
  fill_state(&s_state, &net);
  draw(&s_state);
  panel_cmd(CMD_DISPON, NULL, 0);

  playback_events_register(on_playback_event, NULL);
  s_cover = heap_caps_malloc(UI_COVER * UI_COVER * sizeof(uint16_t),
                             MALLOC_CAP_SPIRAM);
  playback_events_set_artwork_handler(on_artwork, NULL);
  xTaskCreatePinnedToCore(display_task, "display", 4096, NULL, 3, &s_task, 0);
  ESP_LOGI(TAG, "ILI9341 display ready");
}
