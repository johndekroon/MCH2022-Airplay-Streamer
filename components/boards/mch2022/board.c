// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file board.c
 * @brief MCH2022 badge
 *
 * The firmware runs as an app from the badge launcher's AppFS. The DAC is a
 * plain I2S part (no control bus, software volume). Buttons, LCD backlight and
 * battery voltage are registers of the RP2040 co-processor on I2C, which pulls
 * GPIO34 low when a button changed. The register map is the one of the RP2040
 * firmware the badges run (badgeteam/mch2022-firmware-rp2040,
 * i2c_peripheral.c).
 */

#include "iot_board.h"
#include "display.h"

#include "mch2022_buttons.h"
#include "playback_control.h"
#include "settings.h"
#ifdef CONFIG_BT_SSP_CONFIRM_ON_DEVICE
#include "a2dp_sink.h"
#endif

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/rtc_cntl_reg.h"

#include <string.h>

static const char TAG[] = "MCH2022";

// RP2040 registers
#define RP2040_REG_FW_VER        0
#define RP2040_REG_LCD_BACKLIGHT 4
#define RP2040_REG_INPUT1 \
  6 // INPUT1, INPUT2, INTERRUPT1, INTERRUPT2:
    // reading INTERRUPT2 clears the interrupt
#define RP2040_REG_ADC_VBAT_LO 13
#define RP2040_REG_CHARGING    21

#define RP2040_I2C_TIMEOUT_MS 50
#define BUTTON_POLL_MS        50

static bool s_initialized;
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_rp2040;
static SemaphoreHandle_t s_input_wake;
static QueueHandle_t s_actions;

// ============================================================================
// RP2040
// ============================================================================

static esp_err_t rp2040_read(uint8_t reg, uint8_t *buf, size_t len) {
  return i2c_master_transmit_receive(s_rp2040, &reg, 1, buf, len,
                                     RP2040_I2C_TIMEOUT_MS);
}

static esp_err_t rp2040_write(uint8_t reg, uint8_t value) {
  uint8_t buf[2] = {reg, value};
  return i2c_master_transmit(s_rp2040, buf, sizeof(buf), RP2040_I2C_TIMEOUT_MS);
}

static esp_err_t rp2040_init(void) {
  i2c_master_bus_config_t bus_cfg = {
      .i2c_port = MCH2022_I2C_PORT,
      .sda_io_num = MCH2022_I2C_SDA_GPIO,
      .scl_io_num = MCH2022_I2C_SCL_GPIO,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
  };
  esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
  if (err != ESP_OK) {
    return err;
  }
  i2c_device_config_t dev_cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = MCH2022_RP2040_ADDR,
      .scl_speed_hz = MCH2022_I2C_HZ,
  };
  err = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_rp2040);
  if (err != ESP_OK) {
    return err;
  }
  uint8_t version = 0;
  err = rp2040_read(RP2040_REG_FW_VER, &version, 1);
  if (err == ESP_OK) {
    // 0xFF is the RP2040's bootloader, which has none of these registers.
    ESP_LOGI(TAG, "RP2040 firmware 0x%02x", version);
    if (version == 0xff) {
      err = ESP_ERR_INVALID_STATE;
    }
  }
  return err;
}

// ============================================================================
// Buttons
// ============================================================================

// playback_control only moves the volume while a source is active. With
// nothing connected the joystick sets the level the next stream starts at,
// in playback_control's own 3 dB steps.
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

// The launcher's bootloader boots the AppFS app STORE0 names, 0xA5000000 |
// its handle, and marks it 0xA6000000 | handle while it runs. A reset that
// finds the running mark boots the launcher instead, which takes it for a
// crash (badgeteam/mch2022-firmware-esp32, main/appfs_wrapper.c).
#define STORE0_BOOT    0xA5000000u
#define STORE0_RUNNING 0xA6000000u
#define STORE0_MARK    0xFF000000u

void mch2022_exit_to_launcher(void) {
  ESP_LOGI(TAG, "Back to the launcher");
  // Zero names the launcher itself.
  // NOLINTNEXTLINE(clang-analyzer-core.FixedAddressDereference): a register
  REG_WRITE(RTC_CNTL_STORE0_REG, 0);
  esp_restart();
}

void board_restart(void) {
  // NOLINTBEGIN(clang-analyzer-core.FixedAddressDereference): a register
  const uint32_t r = REG_READ(RTC_CNTL_STORE0_REG);
  if ((r & STORE0_MARK) == STORE0_RUNNING) {
    REG_WRITE(RTC_CNTL_STORE0_REG, STORE0_BOOT | (r & 0xFFu));
  }
  // NOLINTEND(clang-analyzer-core.FixedAddressDereference)
  esp_restart();
}

// While a phone waits to pair, A (or the joystick) pairs and B refuses; the
// screen shows the number to compare.  Returns whether it took the action.
static bool answer_pairing(mch2022_action_t action) {
#ifdef CONFIG_BT_SSP_CONFIRM_ON_DEVICE
  if (!bt_a2dp_sink_pairing_pending(NULL)) {
    return false;
  }
  if (action == MCH2022_ACTION_PLAY_PAUSE) {
    bt_a2dp_sink_pairing_reply(true);
    return true;
  }
  if (action == MCH2022_ACTION_MUTE_TOGGLE) {
    bt_a2dp_sink_pairing_reply(false);
    return true;
  }
#else
  (void)action;
#endif
  return false;
}

// While the display's menu is open it takes the buttons: the joystick moves,
// A chooses, B goes back. Menu opens it. Home always leaves.
static bool to_menu(mch2022_action_t action, uint16_t repeat) {
  static const struct {
    mch2022_action_t action;
    display_input_t in;
  } k_map[] = {
      {MCH2022_ACTION_VOLUME_UP, DISPLAY_IN_UP},
      {MCH2022_ACTION_VOLUME_DOWN, DISPLAY_IN_DOWN},
      {MCH2022_ACTION_PREV, DISPLAY_IN_LEFT},
      {MCH2022_ACTION_NEXT, DISPLAY_IN_RIGHT},
      {MCH2022_ACTION_PREV_HELD, DISPLAY_IN_LEFT},
      {MCH2022_ACTION_NEXT_HELD, DISPLAY_IN_RIGHT},
      {MCH2022_ACTION_PLAY_PAUSE, DISPLAY_IN_A},
      {MCH2022_ACTION_MUTE_TOGGLE, DISPLAY_IN_B},
      {MCH2022_ACTION_MENU, DISPLAY_IN_MENU},
      {MCH2022_ACTION_SELECT, DISPLAY_IN_SELECT},
      {MCH2022_ACTION_START, DISPLAY_IN_START},
  };
  for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
    if (k_map[i].action == action) {
      return display_input(k_map[i].in, repeat);
    }
  }
  return false;
}

// A button press as queued: what it does and, for a held joystick, which
// repeat it is (0 for the press).
typedef struct {
  mch2022_action_t action;
  uint16_t repeat;
} queued_action_t;

// Runs on its own task: DACP commands may wait on the network.
static void action_task(void *arg) {
  (void)arg;
  queued_action_t item;
  while (true) {
    if (xQueueReceive(s_actions, &item, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    const mch2022_action_t action = item.action;
    if (item.repeat == 0) {
      ESP_LOGI(TAG, "Button: %s", mch2022_action_name(action));
    }
    display_hint(DISPLAY_HINT_ACTIVITY);
    if (answer_pairing(action) || to_menu(action, item.repeat)) {
      continue;
    }
    switch (action) {
    case MCH2022_ACTION_VOLUME_UP:
      change_volume(true);
      break;
    case MCH2022_ACTION_VOLUME_DOWN:
      change_volume(false);
      break;
    case MCH2022_ACTION_MUTE_TOGGLE:
      playback_control_toggle_mute();
      break;
    case MCH2022_ACTION_PLAY_PAUSE:
      playback_control_play_pause();
      break;
    case MCH2022_ACTION_NEXT:
      if (playback_control_can_skip()) {
        playback_control_next();
      } else {
        display_hint(DISPLAY_HINT_SKIP_UNAVAILABLE);
      }
      break;
    case MCH2022_ACTION_PREV:
      if (playback_control_can_skip()) {
        playback_control_prev();
      } else {
        display_hint(DISPLAY_HINT_SKIP_UNAVAILABLE);
      }
      break;
    case MCH2022_ACTION_EXIT:
      mch2022_exit_to_launcher();
      break;
    case MCH2022_ACTION_MENU:
    case MCH2022_ACTION_SELECT:
    case MCH2022_ACTION_START:
    case MCH2022_ACTION_PREV_HELD: // skipping is once per press
    case MCH2022_ACTION_NEXT_HELD:
    case MCH2022_ACTION_NONE:
      break;
    }
  }
}

static void IRAM_ATTR rp2040_isr(void *arg) {
  (void)arg;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_input_wake, &woken);
  if (woken) {
    portYIELD_FROM_ISR();
  }
}

// Reads the inputs when the RP2040 signals a change, and keeps polling while
// a volume button is held so that it repeats.
static void input_task(void *arg) {
  (void)arg;
  mch2022_buttons_t buttons;
  mch2022_buttons_init(&buttons);
  // Buttons still held from the launcher (A started this app) are the
  // starting state, not presses.
  uint8_t start[2];
  if (rp2040_read(RP2040_REG_INPUT1, start, sizeof(start)) == ESP_OK) {
    buttons.in1 = start[0];
    buttons.in2 = start[1];
  }
  while (true) {
    TickType_t wait = mch2022_buttons_repeating(&buttons)
                          ? pdMS_TO_TICKS(BUTTON_POLL_MS)
                          : portMAX_DELAY;
    xSemaphoreTake(s_input_wake, wait);

    uint8_t regs[4]; // INPUT1, INPUT2, INTERRUPT1, INTERRUPT2
    if (rp2040_read(RP2040_REG_INPUT1, regs, sizeof(regs)) != ESP_OK) {
      vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
      continue;
    }
    mch2022_action_t actions[MCH2022_BUTTONS_MAX_ACTIONS];
    uint16_t repeats[MCH2022_BUTTONS_MAX_ACTIONS];
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    int n = mch2022_buttons_update(&buttons, regs[0], regs[1], now_ms, actions,
                                   repeats);
    for (int i = 0; i < n; i++) {
      const queued_action_t item = {actions[i], repeats[i]};
      xQueueSend(s_actions, &item, 0);
    }
  }
}

static esp_err_t start_input(void) {
  s_input_wake = xSemaphoreCreateBinary();
  s_actions = xQueueCreate(8, sizeof(queued_action_t));
  if (s_input_wake == NULL || s_actions == NULL) {
    return ESP_ERR_NO_MEM;
  }

  gpio_config_t io = {
      .pin_bit_mask = 1ULL << MCH2022_RP2040_INT_GPIO,
      .mode = GPIO_MODE_INPUT,
      .intr_type = GPIO_INTR_NEGEDGE,
  };
  esp_err_t err = gpio_config(&io);
  if (err != ESP_OK) {
    return err;
  }
  err = gpio_install_isr_service(0);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    return err;
  }
  err = gpio_isr_handler_add(MCH2022_RP2040_INT_GPIO, rp2040_isr, NULL);
  if (err != ESP_OK) {
    return err;
  }

  if (xTaskCreate(action_task, "mch2022_act", 4096, NULL, 5, NULL) != pdPASS ||
      xTaskCreate(input_task, "mch2022_in", 3072, NULL, 6, NULL) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  // Clear whatever the launcher left pending, so the line is released.
  xSemaphoreGive(s_input_wake);
  return ESP_OK;
}

#ifdef CONFIG_BOARD_TEST_HOOKS
bool board_test_action(const char *name) {
  if (s_actions == NULL || name == NULL) {
    return false;
  }
  for (mch2022_action_t a = MCH2022_ACTION_VOLUME_DOWN;
       a <= MCH2022_ACTION_NEXT_HELD; a++) {
    if (strcmp(name, mch2022_action_name(a)) == 0) {
      ESP_LOGI(TAG, "Test hook: %s", name);
      const queued_action_t item = {a, 0};
      return xQueueSend(s_actions, &item, 0) == pdTRUE;
    }
  }
  return false;
}
#endif

// ============================================================================
// Display backlight
// ============================================================================

void board_display_backlight(int percent) {
  if (s_rp2040 == NULL) {
    return;
  }
  if (percent < 0) {
    percent = 0;
  } else if (percent > 100) {
    percent = 100;
  }
  (void)rp2040_write(RP2040_REG_LCD_BACKLIGHT, (uint8_t)(percent * 255 / 100));
}

// ============================================================================
// Battery
// ============================================================================

// The RP2040 samples VBAT through a 100k/100k divider with its 12-bit ADC
// against 3.3 V, one channel every 250 ms.
int board_battery_millivolts(void) {
  if (s_rp2040 == NULL) {
    return -1;
  }
  uint8_t raw[2];
  if (rp2040_read(RP2040_REG_ADC_VBAT_LO, raw, sizeof(raw)) != ESP_OK) {
    return -1;
  }
  uint32_t adc = raw[0] | (raw[1] << 8);
  return (int)(adc * 3300 * 2 / 4096);
}

// Open-circuit voltage of a LiPo cell against charge, coarse but monotonic.
static int lipo_percent(int mv) {
  static const struct {
    int mv;
    int percent;
  } curve[] = {
      {3300, 0},  {3600, 5},  {3700, 20}, {3750, 35}, {3800, 50},
      {3870, 65}, {3950, 75}, {4050, 87}, {4150, 97}, {4200, 100},
  };
  const int n = sizeof(curve) / sizeof(curve[0]);
  if (mv <= curve[0].mv) {
    return 0;
  }
  for (int i = 1; i < n; i++) {
    if (mv <= curve[i].mv) {
      int span = curve[i].mv - curve[i - 1].mv;
      int part = curve[i].percent - curve[i - 1].percent;
      return curve[i - 1].percent + (mv - curve[i - 1].mv) * part / span;
    }
  }
  return 100;
}

bool board_battery_read(int *percent, bool *charging) {
  int mv = board_battery_millivolts();
  // Without a battery the charger holds the pin near 0 V or at its output.
  if (mv < 2500) {
    return false;
  }
  if (percent) {
    *percent = lipo_percent(mv);
  }
  if (charging) {
    uint8_t state = 0;
    *charging = rp2040_read(RP2040_REG_CHARGING, &state, 1) == ESP_OK && state;
  }
  return true;
}

// ============================================================================
// Settings from the launcher
// ============================================================================

// The launcher keeps its network in NVS namespace "system": wifi.ssid,
// wifi.password, and wifi.username for WPA2-Enterprise, which this firmware
// cannot join.
// wifi_auth_mode_t as the launcher (ESP-IDF 4.4) stores it in "wifi.authmode"
#define LAUNCHER_AUTH_WPA2_ENTERPRISE 5

static void import_launcher_wifi(void) {
  if (settings_has_wifi_credentials()) {
    return;
  }
  nvs_handle_t nvs;
  if (nvs_open("system", NVS_READONLY, &nvs) != ESP_OK) {
    return;
  }
  char ssid[33] = "";
  char password[65] = "";
  char username[65] = "";
  uint8_t authmode = 0;
  size_t len = sizeof(ssid);
  bool have_ssid = nvs_get_str(nvs, "wifi.ssid", ssid, &len) == ESP_OK;
  len = sizeof(password);
  (void)nvs_get_str(nvs, "wifi.password", password, &len);
  len = sizeof(username);
  (void)nvs_get_str(nvs, "wifi.username", username, &len);
  bool have_authmode = nvs_get_u8(nvs, "wifi.authmode", &authmode) == ESP_OK;
  nvs_close(nvs);

  if (!have_ssid || ssid[0] == '\0') {
    return;
  }
  // The launcher decides on the auth mode alone, and keeps the default
  // network's username after another network is set up, so the username only
  // counts when there is no auth mode.
  bool enterprise = have_authmode ? authmode == LAUNCHER_AUTH_WPA2_ENTERPRISE
                                  : username[0] != '\0';
  if (enterprise) {
    ESP_LOGW(TAG,
             "Launcher network \"%s\" uses WPA2-Enterprise; set up a "
             "network in the web UI",
             ssid);
    return;
  }
  if (settings_set_wifi_credentials(ssid, password) == ESP_OK) {
    ESP_LOGI(TAG, "Using the launcher's network \"%s\"", ssid);
  }
}

// ============================================================================
// Board API
// ============================================================================

const char *iot_board_get_info(void) {
  return BOARD_NAME;
}

bool iot_board_is_init(void) {
  return s_initialized;
}

board_res_handle_t iot_board_get_handle(int id) {
  (void)id;
  return NULL;
}

esp_err_t iot_board_init(void) {
  if (s_initialized) {
    return ESP_OK;
  }

  import_launcher_wifi();

  // The panel belongs to the ESP32, not the FPGA's parallel bus, and the
  // FPGA stays deselected on the SPI bus the panel shares with it.
  gpio_set_direction(MCH2022_LCD_MODE_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_level(MCH2022_LCD_MODE_GPIO, 0);
  gpio_set_direction(MCH2022_FPGA_CS_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_level(MCH2022_FPGA_CS_GPIO, 1);

  esp_err_t err = rp2040_init();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "RP2040 not reachable (%s): no buttons or battery",
             esp_err_to_name(err));
  } else {
    err = start_input();
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Button input not started: %s", esp_err_to_name(err));
    }
  }

  s_initialized = true;
  ESP_LOGI(TAG, "MCH2022 badge ready");
  return ESP_OK;
}

esp_err_t iot_board_deinit(void) {
  return ESP_OK;
}
