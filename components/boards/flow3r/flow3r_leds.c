// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_leds.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iot_board.h"
#include "led_strip.h"

#include <string.h>

static const char TAG[] = "flow3r_leds";

#define GAUGE_HOLD_MS 1200
#define GAUGE_FADE_MS 600
// Kept low: the LEDs sit right beside the screen and are bright at night.
#define GAUGE_MAX_BRIGHTNESS 40

// WS2812s want their supply up before the first data bit.
#define POWER_UP_MS 2

static led_strip_handle_t s_strip = NULL;
static SemaphoreHandle_t s_mutex = NULL;
static flow3r_leds_power_fn s_power = NULL;
static bool s_powered = false;

static uint8_t s_level[FLOW3R_LEDS_COUNT];
static bool s_muted = false;
static bool s_showing = false;
static uint32_t s_shown_at_ms = 0;
static uint8_t s_last_scale = 0;

static void render(uint8_t scale) {
  for (int i = 0; i < FLOW3R_LEDS_COUNT; i++) {
    uint32_t v = (uint32_t)s_level[i] * scale / 255;
    uint32_t pixel = (i + FLOW3R_LED_TOP_INDEX) % FLOW3R_LEDS_COUNT;
    if (s_muted) {
      led_strip_set_pixel(s_strip, pixel, v, 0, 0);
    } else {
      // Warm white with a touch of the badge's pink.
      led_strip_set_pixel(s_strip, pixel, v, v * 3 / 4, v * 2 / 3);
    }
  }
  led_strip_refresh(s_strip);
}

static void set_power(bool on) {
  if (s_power && on != s_powered) {
    s_power(on);
    if (on) {
      vTaskDelay(pdMS_TO_TICKS(POWER_UP_MS));
    }
  }
  s_powered = on;
}

void flow3r_leds_init(flow3r_leds_power_fn power) {
  s_power = power;
  s_powered = true; // unknown: force the switch off
  set_power(false);
  s_mutex = xSemaphoreCreateMutex();
  led_strip_config_t strip_cfg = {
      .strip_gpio_num = FLOW3R_LED_GPIO,
      .max_leds = FLOW3R_LEDS_COUNT,
      .led_model = LED_MODEL_WS2812,
      .flags.invert_out = false,
  };
  led_strip_rmt_config_t rmt_cfg = {
      .clk_src = RMT_CLK_SRC_DEFAULT,
      .resolution_hz = 10 * 1000 * 1000,
      .flags.with_dma = false,
  };
  if (s_mutex == NULL ||
      led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip) != ESP_OK) {
    ESP_LOGE(TAG, "LED ring init failed");
    s_strip = NULL;
    return;
  }
  ESP_LOGI(TAG, "LED ring ready (unpowered until needed)");
}

void flow3r_leds_show_volume(int percent, bool muted) {
  if (s_strip == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (muted) {
    memset(s_level, 255, sizeof(s_level));
  } else {
    flow3r_leds_level_pattern(percent, s_level);
  }
  s_muted = muted;
  s_showing = true;
  s_shown_at_ms = (uint32_t)(esp_timer_get_time() / 1000);
  s_last_scale = GAUGE_MAX_BRIGHTNESS;
  set_power(true);
  render(s_last_scale);
  xSemaphoreGive(s_mutex);
}

void flow3r_leds_tick(void) {
  if (s_strip == NULL || !s_showing) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  uint32_t age = (uint32_t)(esp_timer_get_time() / 1000) - s_shown_at_ms;
  uint8_t scale = 0;
  if (age < GAUGE_HOLD_MS) {
    scale = GAUGE_MAX_BRIGHTNESS;
  } else if (age < GAUGE_HOLD_MS + GAUGE_FADE_MS) {
    scale = (uint8_t)(GAUGE_MAX_BRIGHTNESS *
                      (GAUGE_HOLD_MS + GAUGE_FADE_MS - age) / GAUGE_FADE_MS);
  }
  if (scale != s_last_scale) {
    s_last_scale = scale;
    if (scale == 0) {
      led_strip_clear(s_strip);
      set_power(false);
      s_showing = false;
    } else {
      render(scale);
    }
  }
  xSemaphoreGive(s_mutex);
}
