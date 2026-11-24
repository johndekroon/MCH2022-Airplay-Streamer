// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file board.c
 * @brief flow3r badge
 *
 * ESP32-S3 badge with a MAX98091 codec (two small speakers and a headphone
 * jack), a GC9A01 240x240 round display, two three-way shoulder buttons and
 * a ring of 40 LEDs.
 *
 * Runs from the badge's app slot next to the flow3r recovery image; see
 * docs/boards/flow3r.md for the partition layout and how to go back.
 */

#include "iot_board.h"

#include "dac.h"
#include "dac_max98091.h"
#include "display.h"
#include "flow3r_battery.h"
#include "flow3r_buttons.h"
#include "flow3r_imu.h"
#include "flow3r_leds.h"
#include "flow3r_motion.h"
#include "flow3r_settings.h"
#include "playback_control.h"
#include "playback_events.h"
#include "settings.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <string.h>

static const char TAG[] = "flow3r";

#define I2C_SPEED_HZ        400000
#define I2C_TIMEOUT_MS      20
#define INPUT_PERIOD_MS     10
#define JACK_POLL_MS        200
#define ACTION_QUEUE_LEN    8
#define PORTEXP_ALL_RELEASE 0xFF
#define BATTERY_PERIOD_MS   10000
#define BATTERY_ADC_CHANNEL ADC_CHANNEL_8 // GPIO9
#define MOTION_PERIOD_MS    50

static bool s_initialized = false;
static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_portexp_out = NULL;
static i2c_master_dev_handle_t s_portexp_in = NULL;
static QueueHandle_t s_actions = NULL;
static bool s_swap_buttons = false;
static volatile bool s_charging = false;

// What 0x6D is told: everything released except the LED supply, which
// starts off. Touched by the input task and the LED code, so it is only
// changed with atomic operations.
static volatile uint8_t s_portexp_in_drive =
    PORTEXP_ALL_RELEASE & (uint8_t)~(1u << FLOW3R_LED_POWER_BIT);

static bool s_has_battery = false;
static volatile int s_battery_percent = -1;
static volatile int s_battery_mv = -1;
static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_adc_cali = NULL;
static bool s_has_imu = false;

// ============================================================================
// Port expanders
// ============================================================================

// A MAX7321 has no registers: a write sets the open-drain outputs (1 =
// released, so the pin can be read as an input), a read returns the pins.
static esp_err_t portexp_exchange(i2c_master_dev_handle_t dev, uint8_t out,
                                  uint8_t *in) {
  return i2c_master_transmit_receive(dev, &out, 1, in, 1, I2C_TIMEOUT_MS);
}

static esp_err_t portexp_init(void) {
  esp_err_t err = board_i2c_add_device(s_i2c_bus, FLOW3R_PORTEXP_OUT_ADDR,
                                       I2C_SPEED_HZ, &s_portexp_out);
  if (err == ESP_OK) {
    err = board_i2c_add_device(s_i2c_bus, FLOW3R_PORTEXP_IN_ADDR, I2C_SPEED_HZ,
                               &s_portexp_in);
  }
  if (err != ESP_OK) {
    return err;
  }
  // The jacks must carry audio rather than badgelink, which is how the
  // badge firmware leaves them at boot.
  uint8_t pins = 0;
  err = portexp_exchange(s_portexp_out, FLOW3R_PORTEXP_OUT_AUDIO, &pins);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Port expander 0x%02X not answering: %s",
             FLOW3R_PORTEXP_OUT_ADDR, esp_err_to_name(err));
    return err;
  }
  err = portexp_exchange(s_portexp_in, s_portexp_in_drive, &pins);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Port expander 0x%02X not answering: %s",
             FLOW3R_PORTEXP_IN_ADDR, esp_err_to_name(err));
  }
  return err;
}

static void portexp_in_set(int bit, bool high) {
  if (high) {
    __atomic_or_fetch(&s_portexp_in_drive, (uint8_t)(1u << bit),
                      __ATOMIC_RELAXED);
  } else {
    __atomic_and_fetch(&s_portexp_in_drive, (uint8_t)~(1u << bit),
                       __ATOMIC_RELAXED);
  }
  uint8_t pins;
  (void)portexp_exchange(s_portexp_in, s_portexp_in_drive, &pins);
}

static void led_power(bool on) {
  portexp_in_set(FLOW3R_LED_POWER_BIT, on);
}

// The panel's reset is on the port expander. A pulse puts it in a known
// state however the previous firmware left it; the display driver sends its
// setup after this.
static void lcd_reset(void) {
  portexp_in_set(FLOW3R_LCD_RESET_BIT, false);
  vTaskDelay(pdMS_TO_TICKS(10));
  portexp_in_set(FLOW3R_LCD_RESET_BIT, true);
  vTaskDelay(pdMS_TO_TICKS(120));
}

// ============================================================================
// Shoulder buttons
// ============================================================================

// Mirrors the badge firmware: pressed down wins over a side.
static flow3r_pos_t decode(bool mid, bool left, bool right) {
  if (mid) {
    return FLOW3R_POS_MID;
  }
  if (left) {
    return FLOW3R_POS_LEFT;
  }
  if (right) {
    return FLOW3R_POS_RIGHT;
  }
  return FLOW3R_POS_NONE;
}

static void read_buttons(flow3r_pos_t *left, flow3r_pos_t *right) {
  uint8_t pins = PORTEXP_ALL_RELEASE; // released if the read fails
  if (portexp_exchange(s_portexp_in, s_portexp_in_drive, &pins) != ESP_OK) {
    pins = PORTEXP_ALL_RELEASE;
  }
  s_charging = !((pins >> FLOW3R_CHARGER_BIT) & 1);
  // All contacts are active low.
  *left = decode(gpio_get_level(FLOW3R_LEFT_MID_GPIO) == 0,
                 !((pins >> FLOW3R_LEFT_LEFT_BIT) & 1),
                 !((pins >> FLOW3R_LEFT_RIGHT_BIT) & 1));
  *right = decode(gpio_get_level(FLOW3R_RIGHT_MID_GPIO) == 0,
                  !((pins >> FLOW3R_RIGHT_LEFT_BIT) & 1),
                  !((pins >> FLOW3R_RIGHT_RIGHT_BIT) & 1));
}

// playback_control only moves the volume while a source is active. With
// nothing connected the buttons set the level the next stream starts at, in
// playback_control's own 3 dB steps.
#define IDLE_VOLUME_STEP_DB 3.0f

static void change_volume(bool up) {
  if (playback_control_get_source() == PLAYBACK_SOURCE_NONE) {
    float db = 0.0f;
    (void)settings_get_volume(&db);
    playback_control_set_volume_db(up ? db + IDLE_VOLUME_STEP_DB
                                      : db - IDLE_VOLUME_STEP_DB);
  } else if (up) {
    playback_control_volume_up();
  } else {
    playback_control_volume_down();
  }
}

static void show_volume(void) {
  flow3r_leds_show_volume(playback_control_get_level_percent(),
                          playback_control_is_muted());
}

// Runs on its own task: DACP commands may wait on the network.
static void action_task(void *arg) {
  (void)arg;
  flow3r_action_t action;
  while (true) {
    if (xQueueReceive(s_actions, &action, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    ESP_LOGI(TAG, "Button: %s", flow3r_action_name(action));
    display_hint(DISPLAY_HINT_ACTIVITY);
    switch (action) {
    case FLOW3R_ACTION_VOLUME_UP:
      change_volume(true);
      show_volume();
      break;
    case FLOW3R_ACTION_VOLUME_DOWN:
      change_volume(false);
      show_volume();
      break;
    case FLOW3R_ACTION_MUTE_TOGGLE:
      playback_control_toggle_mute();
      show_volume();
      break;
    case FLOW3R_ACTION_PLAY_PAUSE:
      playback_control_play_pause();
      break;
    case FLOW3R_ACTION_NEXT:
    case FLOW3R_ACTION_PREV:
      // Say so when the sender can't be reached, instead of doing nothing.
      if (!playback_control_can_skip()) {
        display_hint(DISPLAY_HINT_SKIP_UNAVAILABLE);
      } else if (action == FLOW3R_ACTION_NEXT) {
        playback_control_next();
      } else {
        playback_control_prev();
      }
      break;
    case FLOW3R_ACTION_INFO_TOGGLE:
      display_hint(DISPLAY_HINT_INFO_TOGGLE);
      break;
    case FLOW3R_ACTION_SCREEN_TOGGLE:
      display_hint(DISPLAY_HINT_SCREEN_TOGGLE);
      break;
    case FLOW3R_ACTION_NONE:
      break;
    }
  }
}

// ============================================================================
// Battery
// ============================================================================

// Without a battery the divider pulls BAT_SENSE to ground, which a digital
// read tells apart reliably (the 1M divider is too weak for the ADC alone);
// the flow3r firmware checks the same way.
static bool detect_battery(void) {
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << FLOW3R_BAT_SENSE_GPIO,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&cfg);
  int high = 0;
  for (int i = 0; i < 10; i++) {
    vTaskDelay(pdMS_TO_TICKS(2));
    high += gpio_get_level(FLOW3R_BAT_SENSE_GPIO);
  }
  return high > 9;
}

static void battery_init(void) {
  s_has_battery = detect_battery();
  if (!s_has_battery) {
    ESP_LOGI(TAG, "No battery");
    return;
  }
  adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = ADC_UNIT_1};
  adc_oneshot_chan_cfg_t chan_cfg = {
      .bitwidth = ADC_BITWIDTH_DEFAULT,
      .atten = ADC_ATTEN_DB_12,
  };
  adc_cali_curve_fitting_config_t cali_cfg = {
      .unit_id = ADC_UNIT_1,
      .chan = BATTERY_ADC_CHANNEL,
      .atten = ADC_ATTEN_DB_12,
      .bitwidth = ADC_BITWIDTH_DEFAULT,
  };
  if (adc_oneshot_new_unit(&unit_cfg, &s_adc) != ESP_OK ||
      adc_oneshot_config_channel(s_adc, BATTERY_ADC_CHANNEL, &chan_cfg) !=
          ESP_OK ||
      adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc_cali) != ESP_OK) {
    ESP_LOGW(TAG, "Battery ADC unavailable");
    s_has_battery = false;
  }
}

// Median of five readings, as the flow3r firmware takes it.
static void battery_sample(void) {
  if (!s_has_battery) {
    return;
  }
  int mv[5];
  for (int i = 0; i < 5; i++) {
    int raw = 0;
    mv[i] = 0;
    if (adc_oneshot_read(s_adc, BATTERY_ADC_CHANNEL, &raw) == ESP_OK) {
      adc_cali_raw_to_voltage(s_adc_cali, raw, &mv[i]);
    }
  }
  for (int i = 1; i < 5; i++) {
    for (int j = i; j > 0 && mv[j - 1] > mv[j]; j--) {
      int t = mv[j];
      mv[j] = mv[j - 1];
      mv[j - 1] = t;
    }
  }
  s_battery_mv = mv[2] * 2;
  float volts = (float)s_battery_mv / 1000.0f;
  s_battery_percent = flow3r_battery_percent(volts);
}

// ============================================================================
// Motion
// ============================================================================

// Picking the badge up wakes the screen if it went dark on its own; one that
// was switched off by hand stays off.
static void motion_sample(flow3r_motion_t *motion) {
  int16_t mg[3];
  if (flow3r_imu_read(mg) != ESP_OK) {
    return;
  }
  if (flow3r_motion_update(motion, mg, MOTION_PERIOD_MS)) {
    ESP_LOGI(TAG, "Picked up");
    display_hint(DISPLAY_HINT_ACTIVITY);
  }
}

static void input_task(void *arg) {
  (void)arg;
  flow3r_buttons_t buttons;
  flow3r_buttons_init(&buttons, s_swap_buttons);
  TickType_t last_wake = xTaskGetTickCount();
  uint32_t since_jack_ms = 0;
  uint32_t since_battery_ms = 0;
  uint32_t since_motion_ms = 0;
  flow3r_motion_t motion;
  flow3r_motion_init(&motion);
  battery_sample();

  while (true) {
    vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(INPUT_PERIOD_MS));
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    flow3r_pos_t left;
    flow3r_pos_t right;
    read_buttons(&left, &right);
    flow3r_action_t actions[FLOW3R_BUTTONS_MAX_ACTIONS];
    int n = flow3r_buttons_update(&buttons, left, right, now_ms, actions);
    for (int i = 0; i < n; i++) {
      if (xQueueSend(s_actions, &actions[i], 0) != pdTRUE) {
        ESP_LOGW(TAG, "Button queue full, dropped %s",
                 flow3r_action_name(actions[i]));
      }
    }

    since_jack_ms += INPUT_PERIOD_MS;
    if (since_jack_ms >= JACK_POLL_MS) {
      since_jack_ms = 0;
      if (dac_max98091_poll_jack()) {
        display_hint(DISPLAY_HINT_OUTPUT_CHANGED);
      }
    }
    since_battery_ms += INPUT_PERIOD_MS;
    if (since_battery_ms >= BATTERY_PERIOD_MS) {
      since_battery_ms = 0;
      battery_sample();
    }
    since_motion_ms += INPUT_PERIOD_MS;
    if (s_has_imu && since_motion_ms >= MOTION_PERIOD_MS) {
      since_motion_ms = 0;
      motion_sample(&motion);
    }
    flow3r_leds_tick();
  }
}

static esp_err_t buttons_gpio_init(void) {
  // The pressed-down contacts: GPIO0 has an external pull-up (it is a
  // strapping pin), GPIO3 relies on the internal one.
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << FLOW3R_LEFT_MID_GPIO,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  esp_err_t err = gpio_config(&cfg);
  if (err == ESP_OK) {
    cfg.pin_bit_mask = 1ULL << FLOW3R_RIGHT_MID_GPIO;
    cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    err = gpio_config(&cfg);
  }
  return err;
}

static esp_err_t start_input(void) {
  s_actions = xQueueCreate(ACTION_QUEUE_LEN, sizeof(flow3r_action_t));
  if (s_actions == NULL) {
    return ESP_ERR_NO_MEM;
  }
  if (xTaskCreatePinnedToCore(action_task, "f3_action", 4096, NULL, 5, NULL,
                              0) != pdPASS ||
      xTaskCreatePinnedToCore(input_task, "f3_input", 3072, NULL, 6, NULL, 0) !=
          pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

// ============================================================================
// Settings from the badge firmware
// ============================================================================

static void import_badge_settings(void) {
#ifdef CONFIG_FLOW3R_IMPORT_SETTINGS
  flow3r_settings_t badge;
  if (!flow3r_settings_read(&badge)) {
    return;
  }
  s_swap_buttons = badge.swap_buttons;

  // Wi-Fi: only when none is set up here yet, so a network chosen in the web
  // UI is never overridden by the badge's.
  if (badge.wifi_ssid[0] == '\0') {
    ESP_LOGI(TAG, "No Wi-Fi network set up on the badge");
  } else if (!settings_has_wifi_credentials()) {
    if (settings_set_wifi_credentials(badge.wifi_ssid, badge.wifi_psk) ==
        ESP_OK) {
      ESP_LOGI(TAG, "Using the badge's Wi-Fi network \"%s\"", badge.wifi_ssid);
    }
  }

  // Name: a hostname the owner changed on the badge, if the name here is
  // still the default.
  char name[65];
  settings_get_device_name(name, sizeof(name));
  if (badge.hostname[0] && strcmp(badge.hostname, "flow3r") != 0 &&
      strcmp(name, SETTINGS_DEFAULT_DEVICE_NAME) == 0) {
    if (settings_set_device_name(badge.hostname) == ESP_OK) {
      ESP_LOGI(TAG, "Using the badge's name \"%s\"", badge.hostname);
    }
  }
#endif
}

#ifdef CONFIG_BOARD_TEST_HOOKS
bool board_test_action(const char *name) {
  if (s_actions == NULL || name == NULL) {
    return false;
  }
  for (flow3r_action_t a = FLOW3R_ACTION_VOLUME_DOWN;
       a <= FLOW3R_ACTION_INFO_TOGGLE; a++) {
    if (strcmp(name, flow3r_action_name(a)) == 0) {
      ESP_LOGI(TAG, "Test hook: %s", name);
      return xQueueSend(s_actions, &a, 0) == pdTRUE;
    }
  }
  return false;
}
#endif

// ============================================================================
// Playback events
// ============================================================================

// The codec mutes its outputs unless something plays, so the speaker
// amplifier's hiss is not heard while idle.
static void on_playback_event(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)data;
  (void)user_data;
  switch (event) {
  case PLAYBACK_EVENT_PLAYING:
    dac_set_power_mode(DAC_POWER_ON);
    break;
  case PLAYBACK_EVENT_CONNECTED:
  case PLAYBACK_EVENT_PAUSED:
    dac_set_power_mode(DAC_POWER_STANDBY);
    break;
  case PLAYBACK_EVENT_DISCONNECTED:
    dac_set_power_mode(DAC_POWER_OFF);
    break;
  case PLAYBACK_EVENT_METADATA:
    break;
  }
}

// ============================================================================
// Board API
// ============================================================================

esp_err_t iot_board_init(void) {
  if (s_initialized) {
    return ESP_OK;
  }

  import_badge_settings();
  battery_init();

  i2c_master_bus_config_t i2c_cfg = {
      .i2c_port = 0,
      .sda_io_num = FLOW3R_I2C_SDA_GPIO,
      .scl_io_num = FLOW3R_I2C_SCL_GPIO,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true,
  };
  esp_err_t err = i2c_new_master_bus(&i2c_cfg, &s_i2c_bus);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
    return err;
  }

  // Also switches the LED ring's supply off, which darkens whatever the
  // previous firmware left on it.
  esp_err_t io_err = portexp_init();
  if (io_err != ESP_OK) {
    ESP_LOGE(TAG, "Port expanders unavailable: buttons and jack switching "
                  "will not work");
  } else {
    lcd_reset();
  }
  s_has_imu = flow3r_imu_init(s_i2c_bus) == ESP_OK;
  flow3r_leds_init(io_err == ESP_OK ? led_power : NULL);

  dac_register(&dac_max98091_ops);
  err = dac_init(s_i2c_bus);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Codec init failed: %s", esp_err_to_name(err));
  } else {
    float vol_db;
    if (settings_get_volume(&vol_db) == ESP_OK) {
      dac_set_volume(vol_db);
    }
    // Shut down until the first session connects.
    dac_set_power_mode(DAC_POWER_OFF);
    playback_events_register(on_playback_event, NULL);
  }

  if (io_err == ESP_OK && buttons_gpio_init() == ESP_OK) {
    if (start_input() != ESP_OK) {
      ESP_LOGE(TAG, "Button tasks could not be started");
    }
  }

  s_initialized = true;
  ESP_LOGI(TAG, "flow3r badge ready (buttons %s)",
           s_swap_buttons ? "swapped" : "app left, volume right");
  return ESP_OK;
}

esp_err_t iot_board_deinit(void) {
  dac_deinit();
  s_initialized = false;
  return ESP_OK;
}

bool iot_board_is_init(void) {
  return s_initialized;
}

board_res_handle_t iot_board_get_handle(int id) {
  switch (id) {
  case BOARD_I2C_DAC_ID:
    return (board_res_handle_t)s_i2c_bus;
  default:
    return NULL;
  }
}

const char *iot_board_get_info(void) {
  return BOARD_NAME;
}

bool flow3r_board_buttons_swapped(void) {
  return s_swap_buttons;
}

bool flow3r_board_charging(void) {
  return s_charging;
}

bool board_headphones_active(void) {
  return dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES;
}

int board_battery_millivolts(void) {
  return s_has_battery && s_battery_percent >= 0 ? s_battery_mv : -1;
}

bool board_battery_read(int *percent, bool *charging) {
  if (!s_has_battery || s_battery_percent < 0) {
    return false;
  }
  if (percent) {
    *percent = s_battery_percent;
  }
  if (charging) {
    *charging = s_charging;
  }
  return true;
}
