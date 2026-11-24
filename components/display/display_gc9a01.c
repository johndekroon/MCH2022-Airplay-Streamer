// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file display_gc9a01.c
 * @brief GC9A01 240x240 round TFT (flow3r badge) with LVGL 9
 *
 * Hardware side of the round display: the panel (sent the same setup as the
 * flow3r firmware sends it), the PWM backlight and LVGL through
 * esp_lvgl_port. What is drawn lives in round_ui.c; this file collects the
 * state it shows (playback events, Wi-Fi, volume, battery) and acts on the
 * hints the board sends from its buttons.
 *
 * Screen power: the backlight goes off after CONFIG_DISPLAY_BLANK_TIMEOUT_MS
 * on the idle "Ready" screen and comes back on any button, connection or
 * volume change, and when the badge is picked up after lying still; holding
 * the OS button switches it off and on by hand.
 */

#include "display.h"
#include "board_common.h"
#include "playback_control.h"
#include "playback_events.h"
#include "round_ui.h"
#include "settings.h"
#include "wifi.h"

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "display_gc9a01";

#define LCD_SIZE           ROUND_UI_SIZE
#define LCD_HOST           SPI2_HOST
#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define DRAW_BUF_LINES     24

#define BL_TIMER     LEDC_TIMER_3
#define BL_CHANNEL   LEDC_CHANNEL_7
#define BL_FREQ_HZ   2000
#define BL_FADE_MS   250
#define BL_DUTY_BITS LEDC_TIMER_10_BIT

#define TASK_PERIOD_MS  50
#define NETWORK_POLL_MS 2000
#define HINT_QUEUE_LEN  8

// fonts/Montserrat-Medium.ttf, built in by scripts/gen_binary_c.py.
extern const uint8_t montserrat_ttf[];
extern const size_t montserrat_ttf_len;

// ============================================================================
// Panel: GC9A01 with the flow3r firmware's setup
// ============================================================================

#define GC9A01_SLPIN   0x10
#define GC9A01_SLPOUT  0x11
#define GC9A01_INVON   0x21
#define GC9A01_DISPOFF 0x28
#define GC9A01_DISPON  0x29
#define GC9A01_CASET   0x2A
#define GC9A01_RASET   0x2B
#define GC9A01_RAMWR   0x2C
#define GC9A01_MADCTL  0x36
#define GC9A01_COLMOD  0x3A

// MY | MX (the badge's panel is mounted turned by 180 degrees) | BGR.
#define GC9A01_MADCTL_FLOW3R 0xC8
// 16 bits per pixel over the MCU interface.
#define GC9A01_COLMOD_16BIT 0x05

typedef struct {
  uint8_t cmd;
  uint8_t data[12];
  uint8_t len;
} init_cmd_t;

// flow3r-firmware components/flow3r_bsp/flow3r_bsp_gc9a01.c, verbatim.
static const init_cmd_t s_init_cmds[] = {
    {0xEF, {0}, 0},
    {0xEB, {0x14}, 1},
    {0xFE, {0}, 0},
    {0xEF, {0}, 0},
    {0xEB, {0x14}, 1},
    {0x84, {0x40}, 1},
    {0x85, {0xFF}, 1},
    {0x86, {0xFF}, 1},
    {0x87, {0xFF}, 1},
    {0x88, {0x0A}, 1},
    {0x89, {0x21}, 1},
    {0x8A, {0x00}, 1},
    {0x8B, {0x80}, 1},
    {0x8C, {0x01}, 1},
    {0x8D, {0x01}, 1},
    {0x8E, {0xFF}, 1},
    {0x8F, {0xFF}, 1},
    {0xB6, {0x00, 0x20}, 2}, // scan direction S360 -> S1
    {0x90, {0x08, 0x08, 0x08, 0x08}, 4},
    {0xBD, {0x06}, 1},
    {0xBC, {0x00}, 1},
    {0xFF, {0x60, 0x01, 0x04}, 3},
    {0xC3, {0x13}, 1},
    {0xC4, {0x13}, 1},
    {0xC9, {0x22}, 1},
    {0xBE, {0x11}, 1},
    {0xE1, {0x10, 0x0E}, 2},
    {0xDF, {0x21, 0x0C, 0x02}, 3},
    {0xF0, {0x45, 0x09, 0x08, 0x08, 0x26, 0x2A}, 6},
    {0xF1, {0x43, 0x70, 0x72, 0x36, 0x37, 0x6F}, 6},
    {0xF2, {0x45, 0x09, 0x08, 0x08, 0x26, 0x2A}, 6},
    {0xF3, {0x43, 0x70, 0x72, 0x36, 0x37, 0x6F}, 6},
    {0xED, {0x1B, 0x0B}, 2},
    {0xAE, {0x77}, 1},
    {0xCD, {0x63}, 1},
    {0x70, {0x07, 0x07, 0x04, 0x0E, 0x0F, 0x09, 0x07, 0x08, 0x03}, 9},
    {0xE8, {0x34}, 1}, // 4 dot inversion
    {0x62,
     {0x18, 0x0D, 0x71, 0xED, 0x70, 0x70, 0x18, 0x0F, 0x71, 0xEF, 0x70, 0x70},
     12},
    {0x63,
     {0x18, 0x11, 0x71, 0xF1, 0x70, 0x70, 0x18, 0x13, 0x71, 0xF3, 0x70, 0x70},
     12},
    {0x64, {0x28, 0x29, 0xF1, 0x01, 0xF1, 0x00, 0x07}, 7},
    {0x66, {0x3C, 0x00, 0xCD, 0x67, 0x45, 0x45, 0x10, 0x00, 0x00, 0x00}, 10},
    {0x67, {0x00, 0x3C, 0x00, 0x00, 0x00, 0x01, 0x54, 0x10, 0x32, 0x98}, 10},
    {0x74, {0x10, 0x85, 0x80, 0x00, 0x00, 0x4E, 0x00}, 7},
    {0x98, {0x3E, 0x07}, 2},
    {0x35, {0}, 0}, // tearing effect line on
};

typedef struct {
  esp_lcd_panel_t base;
  esp_lcd_panel_io_handle_t io;
} gc9a01_panel_t;

static esp_err_t tx_param(gc9a01_panel_t *p, uint8_t cmd, const void *data,
                          size_t len) {
  return esp_lcd_panel_io_tx_param(p->io, cmd, data, len);
}

static esp_err_t panel_reset(esp_lcd_panel_t *panel) {
  // The reset line is on a port expander; the board pulses it before the
  // display starts.
  (void)panel;
  return ESP_OK;
}

static esp_err_t panel_init(esp_lcd_panel_t *panel) {
  gc9a01_panel_t *p = __containerof(panel, gc9a01_panel_t, base);
  for (size_t i = 0; i < sizeof(s_init_cmds) / sizeof(s_init_cmds[0]); i++) {
    ESP_RETURN_ON_ERROR(tx_param(p, s_init_cmds[i].cmd, s_init_cmds[i].data,
                                 s_init_cmds[i].len),
                        TAG, "init command 0x%02X", s_init_cmds[i].cmd);
  }
  uint8_t madctl = GC9A01_MADCTL_FLOW3R;
  uint8_t colmod = GC9A01_COLMOD_16BIT;
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_MADCTL, &madctl, 1), TAG, "MADCTL");
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_COLMOD, &colmod, 1), TAG, "COLMOD");
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_INVON, NULL, 0), TAG, "INVON");
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_SLPOUT, NULL, 0), TAG, "SLPOUT");
  vTaskDelay(pdMS_TO_TICKS(120));
  return ESP_OK;
}

static esp_err_t panel_del(esp_lcd_panel_t *panel) {
  free(__containerof(panel, gc9a01_panel_t, base));
  return ESP_OK;
}

static esp_err_t panel_draw_bitmap(esp_lcd_panel_t *panel, int x_start,
                                   int y_start, int x_end, int y_end,
                                   const void *color_data) {
  gc9a01_panel_t *p = __containerof(panel, gc9a01_panel_t, base);
  // End coordinates are exclusive here and inclusive on the panel.
  uint8_t col[4] = {(uint8_t)(x_start >> 8), (uint8_t)x_start,
                    (uint8_t)((x_end - 1) >> 8), (uint8_t)(x_end - 1)};
  uint8_t row[4] = {(uint8_t)(y_start >> 8), (uint8_t)y_start,
                    (uint8_t)((y_end - 1) >> 8), (uint8_t)(y_end - 1)};
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_CASET, col, 4), TAG, "CASET");
  ESP_RETURN_ON_ERROR(tx_param(p, GC9A01_RASET, row, 4), TAG, "RASET");
  size_t len = (size_t)(x_end - x_start) * (size_t)(y_end - y_start) * 2;
  return esp_lcd_panel_io_tx_color(p->io, GC9A01_RAMWR, color_data, len);
}

// Orientation is fixed by MADCTL; esp_lvgl_port may still ask.
static esp_err_t panel_mirror(esp_lcd_panel_t *panel, bool x, bool y) {
  (void)panel;
  return (x || y) ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t panel_swap_xy(esp_lcd_panel_t *panel, bool swap) {
  (void)panel;
  return swap ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t panel_set_gap(esp_lcd_panel_t *panel, int x, int y) {
  (void)panel;
  return (x || y) ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t panel_invert(esp_lcd_panel_t *panel, bool invert) {
  // The panel needs inversion on for correct colours; see panel_init().
  (void)panel;
  return invert ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t panel_on_off(esp_lcd_panel_t *panel, bool on) {
  gc9a01_panel_t *p = __containerof(panel, gc9a01_panel_t, base);
  return tx_param(p, on ? GC9A01_DISPON : GC9A01_DISPOFF, NULL, 0);
}

static esp_err_t panel_sleep(esp_lcd_panel_t *panel, bool sleep) {
  gc9a01_panel_t *p = __containerof(panel, gc9a01_panel_t, base);
  esp_err_t err = tx_param(p, sleep ? GC9A01_SLPIN : GC9A01_SLPOUT, NULL, 0);
  vTaskDelay(pdMS_TO_TICKS(sleep ? 5 : 120));
  return err;
}

static esp_err_t new_panel(esp_lcd_panel_io_handle_t io,
                           esp_lcd_panel_handle_t *out) {
  gc9a01_panel_t *p = calloc(1, sizeof(*p));
  ESP_RETURN_ON_FALSE(p, ESP_ERR_NO_MEM, TAG, "no memory for panel");
  p->io = io;
  p->base.reset = panel_reset;
  p->base.init = panel_init;
  p->base.del = panel_del;
  p->base.draw_bitmap = panel_draw_bitmap;
  p->base.mirror = panel_mirror;
  p->base.swap_xy = panel_swap_xy;
  p->base.set_gap = panel_set_gap;
  p->base.invert_color = panel_invert;
  p->base.disp_on_off = panel_on_off;
  p->base.disp_sleep = panel_sleep;
  *out = &p->base;
  return ESP_OK;
}

// ============================================================================
// Backlight
// ============================================================================

static uint32_t backlight_duty(int percent) {
  return (uint32_t)percent * ((1u << BL_DUTY_BITS) - 1) / 100;
}

static esp_err_t backlight_init(void) {
  const ledc_timer_config_t timer = {
      .speed_mode = LEDC_LOW_SPEED_MODE,
      .duty_resolution = BL_DUTY_BITS,
      .timer_num = BL_TIMER,
      .freq_hz = BL_FREQ_HZ,
      .clk_cfg = LEDC_AUTO_CLK,
  };
  ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
  const ledc_channel_config_t channel = {
      .gpio_num = CONFIG_DISPLAY_BL_GPIO,
      .speed_mode = LEDC_LOW_SPEED_MODE,
      .channel = BL_CHANNEL,
      .timer_sel = BL_TIMER,
      .duty = 0,
      .hpoint = 0,
  };
  ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel");
  // Fading is a nicety; without it the backlight just switches.
  (void)ledc_fade_func_install(0);
  return ESP_OK;
}

static esp_lcd_panel_handle_t s_panel;

static void backlight_set(bool on) {
  uint32_t duty = on ? backlight_duty(CONFIG_DISPLAY_BRIGHTNESS) : 0;
  if (ledc_set_fade_time_and_start(LEDC_LOW_SPEED_MODE, BL_CHANNEL, duty,
                                   BL_FADE_MS, LEDC_FADE_NO_WAIT) != ESP_OK) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, BL_CHANNEL, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, BL_CHANNEL);
  }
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
  bool changed;
} s_play;

static SemaphoreHandle_t s_play_mutex;
static QueueHandle_t s_hints;
static round_ui_t *s_ui;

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
    memset(&s_play, 0, sizeof(s_play));
    s_play.state =
        event == PLAYBACK_EVENT_CONNECTED ? PLAY_CONNECTED : PLAY_IDLE;
    break;
  case PLAYBACK_EVENT_PLAYING:
    s_play.state = PLAY_PLAYING;
    s_play.sync_us = now;
    break;
  case PLAYBACK_EVENT_PAUSED:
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
  s_play.changed = true;
  xSemaphoreGive(s_play_mutex);
}

// Read every NETWORK_POLL_MS rather than every frame: the name and the
// configured network come from NVS.
typedef struct {
  char device_name[65];
  char ip[16];
  char ssid[33];
  int rssi;
  bool connected;
  bool ap_active;
  bool configured;
} network_t;

static void read_network(network_t *net) {
  memset(net, 0, sizeof(*net));
  settings_get_device_name(net->device_name, sizeof(net->device_name));
  net->connected = wifi_is_connected();
  net->configured = settings_has_wifi_credentials();
  if (net->configured) {
    settings_get_wifi_ssid(net->ssid, sizeof(net->ssid));
  }
  if (net->connected) {
    wifi_get_ip_str(net->ip, sizeof(net->ip));
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      net->rssi = ap.rssi;
    }
  }
  wifi_mode_t mode;
  net->ap_active =
      esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA;
}

// ============================================================================
// Display task
// ============================================================================

static void fill_state(round_ui_state_t *st, const network_t *net) {
  memset(st, 0, sizeof(*st));
  snprintf(st->device_name, sizeof(st->device_name), "%s", net->device_name);
  snprintf(st->ap_ssid, sizeof(st->ap_ssid), "%s", CONFIG_DEFAULT_AP_SSID);
  st->ap_active = net->ap_active;
  snprintf(st->wifi_ssid, sizeof(st->wifi_ssid), "%s", net->ssid);
  snprintf(st->ip, sizeof(st->ip), "%s", net->ip);
  st->rssi = net->rssi;

  xSemaphoreTake(s_play_mutex, portMAX_DELAY);
  play_state_t state = s_play.state;
  snprintf(st->title, sizeof(st->title), "%s", s_play.title);
  snprintf(st->artist, sizeof(st->artist), "%s", s_play.artist);
  snprintf(st->album, sizeof(st->album), "%s", s_play.album);
  st->duration_s = s_play.duration_s;
  st->position_s = s_play.position_s;
  if (s_play.sync_us > 0) {
    st->position_s +=
        (uint32_t)((esp_timer_get_time() - s_play.sync_us) / 1000000);
  }
  s_play.changed = false;
  xSemaphoreGive(s_play_mutex);

  if (state != PLAY_IDLE) {
    st->mode = ROUND_UI_NOW_PLAYING;
  } else if (net->connected) {
    st->mode = ROUND_UI_READY;
  } else if (net->configured) {
    st->mode = ROUND_UI_CONNECTING;
  } else {
    st->mode = ROUND_UI_SETUP;
  }
  // Playing until paused: CONNECTED is the moment before the first audio.
  st->playing = state != PLAY_PAUSED;
  st->muted = playback_control_is_muted();
  st->volume_percent = playback_control_get_level_percent();
  st->headphones = board_headphones_active();
  st->has_battery = board_battery_read(&st->battery_percent, &st->charging);
  st->version = esp_app_get_description()->version;
}

static uint32_t now_ms(void) {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

static void display_task(void *arg) {
  (void)arg;
  network_t net;
  read_network(&net);
  uint32_t last_net_ms = now_ms();
  uint32_t last_activity_ms = now_ms();
  round_ui_mode_t last_mode = ROUND_UI_SETUP;
  bool user_off = false;
  bool blanked = false;
  bool lit = true;
  int last_volume = -1;
  bool last_muted = false;
  bool last_headphones = board_headphones_active();

  while (true) {
    uint32_t now = now_ms();
    if (now - last_net_ms >= NETWORK_POLL_MS) {
      read_network(&net);
      last_net_ms = now;
    }

    round_ui_state_t st;
    fill_state(&st, &net);
    bool wake = st.mode != last_mode;
    last_mode = st.mode;

    // Hints from the board's buttons.
    display_hint_t hint;
    while (xQueueReceive(s_hints, &hint, 0) == pdTRUE) {
      if (!lvgl_port_lock(100)) {
        continue;
      }
      switch (hint) {
      case DISPLAY_HINT_INFO_TOGGLE:
        round_ui_toggle_info(s_ui, now);
        wake = true;
        break;
      case DISPLAY_HINT_SCREEN_TOGGLE:
        user_off = !user_off;
        blanked = false;
        last_activity_ms = now;
        break;
      case DISPLAY_HINT_SKIP_UNAVAILABLE:
        round_ui_toast(s_ui, "Skip from your phone", now);
        wake = true;
        break;
      case DISPLAY_HINT_OUTPUT_CHANGED:
        break; // seen below through board_headphones_active()
      case DISPLAY_HINT_ACTIVITY:
        wake = true;
        break;
      }
      lvgl_port_unlock();
    }

    if (!lvgl_port_lock(100)) {
      vTaskDelay(pdMS_TO_TICKS(TASK_PERIOD_MS));
      continue;
    }
    // Volume or mute changed, from a button or from the sender's slider.
    if (last_volume >= 0 &&
        (st.volume_percent != last_volume || st.muted != last_muted)) {
      round_ui_show_volume(s_ui, st.volume_percent, st.muted, st.headphones,
                           now);
      wake = true;
    }
    last_volume = st.volume_percent;
    last_muted = st.muted;
    if (st.headphones != last_headphones) {
      round_ui_toast(s_ui, st.headphones ? "Headphones" : "Speaker", now);
      last_headphones = st.headphones;
      wake = true;
    }
    round_ui_update(s_ui, &st, now);
    lvgl_port_unlock();

    // Backlight: off by hand, or after a while on the idle screen.
    if (wake) {
      last_activity_ms = now;
      blanked = false;
    }
#if CONFIG_DISPLAY_BLANK_TIMEOUT_MS > 0
    if (!blanked && st.mode == ROUND_UI_READY && !round_ui_info_visible(s_ui) &&
        now - last_activity_ms >= CONFIG_DISPLAY_BLANK_TIMEOUT_MS) {
      blanked = true;
      ESP_LOGI(TAG, "Idle: screen off");
    }
#endif
    bool want_lit = !user_off && !blanked;
    if (want_lit != lit) {
      lit = want_lit;
      if (lit) {
        // Out of sleep (120 ms) before anything is drawn or lit.
        if (s_panel) {
          esp_lcd_panel_disp_sleep(s_panel, false);
        }
        // Redraw everything that changed while LVGL was paused.
        lvgl_port_resume();
        if (lvgl_port_lock(100)) {
          lv_obj_invalidate(lv_screen_active());
          lvgl_port_unlock();
        }
      } else {
        // Nobody sees it: stop LVGL's clock, so scrolling titles and the
        // progress ring stop costing CPU and SPI time on battery.
        lvgl_port_stop();
      }
      backlight_set(lit);
      if (!lit && s_panel) {
        // The panel's own driver keeps scanning a dark screen; asleep it
        // draws microamps. After the fade, so the picture does not vanish
        // under a still-lit backlight.
        vTaskDelay(pdMS_TO_TICKS(BL_FADE_MS));
        esp_lcd_panel_disp_sleep(s_panel, true);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(TASK_PERIOD_MS));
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
  s_hints = xQueueCreate(HINT_QUEUE_LEN, sizeof(display_hint_t));
  assert(s_play_mutex && s_hints);

  if (backlight_init() != ESP_OK) {
    ESP_LOGW(TAG, "No backlight control");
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
        .max_transfer_sz = LCD_SIZE * DRAW_BUF_LINES * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(host, &buscfg, SPI_DMA_CH_AUTO));
  }

  esp_lcd_panel_io_handle_t io = NULL;
  const esp_lcd_panel_io_spi_config_t io_cfg = {
      .dc_gpio_num = CONFIG_DISPLAY_SPI_DC,
      .cs_gpio_num = CONFIG_DISPLAY_SPI_CS,
      .pclk_hz = LCD_PIXEL_CLOCK_HZ,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
      .spi_mode = 0,
      .trans_queue_depth = 4,
  };
  ESP_ERROR_CHECK(
      esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)host, &io_cfg, &io));

  esp_lcd_panel_handle_t panel = NULL;
  ESP_ERROR_CHECK(new_panel(io, &panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
  s_panel = panel;

  // LVGL on core 0, away from the audio task on core 1.
  const lvgl_port_cfg_t lvgl_cfg = {
      .task_priority = 4,
      .task_stack = 8192, // Tiny TTF rasterises glyphs on this stack
      .task_affinity = 0,
      .task_max_sleep_ms = 500,
      .timer_period_ms = 5,
  };
  ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

  // Draw buffers in DMA-capable internal RAM: esp_lcd passes them straight
  // to the SPI driver (see display_st7789.c).
  const lvgl_port_display_cfg_t disp_cfg = {
      .io_handle = io,
      .panel_handle = panel,
      .buffer_size = LCD_SIZE * DRAW_BUF_LINES,
      .double_buffer = true,
      .hres = LCD_SIZE,
      .vres = LCD_SIZE,
      .monochrome = false,
      .flags =
          {
              .buff_dma = true,
              .buff_spiram = false,
              .swap_bytes = true,
          },
  };
  lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
  assert(disp != NULL);

  if (!lvgl_port_lock(1000)) {
    ESP_LOGE(TAG, "LVGL lock timeout during init");
    abort();
  }
  round_ui_fonts_t fonts;
  if (!round_ui_fonts_init(montserrat_ttf, montserrat_ttf_len, &fonts)) {
    ESP_LOGW(TAG, "TrueType fonts unavailable, using the built-in ones");
  }
  s_ui = round_ui_create(lv_display_get_screen_active(disp), &fonts);
  assert(s_ui != NULL);
  network_t net;
  read_network(&net);
  round_ui_state_t st;
  fill_state(&st, &net);
  round_ui_update(s_ui, &st, now_ms());
  lvgl_port_unlock();

  // Show the first frame, then light up.
  vTaskDelay(pdMS_TO_TICKS(60));
  ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
  backlight_set(true);

  playback_events_register(on_playback_event, NULL);
  xTaskCreatePinnedToCore(display_task, "display", 4096, NULL, 3, NULL, 0);
  ESP_LOGI(TAG, "GC9A01 round display ready");
}
