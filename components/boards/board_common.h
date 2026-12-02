// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"
#include "driver/i2c_master.h"
#include <stdbool.h>
#include "board_utils.h"

typedef void *board_res_handle_t;

typedef enum {
  NULL_RESOURCE = 0,
  BOARD_I2C_DAC_ID,   ///< I2C master bus used by the DAC
  BOARD_I2C_TOUCH_ID, ///< I2C master bus shared by touch controller
  BOARD_I2C_DISP_ID,  ///< I2C master bus used by the display
  BOARD_SPI_ETH_ID,   ///< SPI host used by the Ethernet controller
  BOARD_SPI_DISP_ID,  ///< SPI host used by the display
} board_res_id_t;

/**
 * @brief Initialize board-specific hardware
 *
 * This function is called early during startup to initialize any
 * board-specific peripherals such as DACs, GPIOs, power management, etc.
 *
 * @return ESP_OK on success, or an error code on failure
 */
esp_err_t iot_board_init(void);

/**
 * @brief Deinitialize board-specific hardware
 *
 * This function is called during shutdown to clean up board-specific
 * resources.
 *
 * @return ESP_OK on success, or an error code on failure
 */
esp_err_t iot_board_deinit(void);

/**
 * @brief Check if board is initialized
 *
 * @return true if board is initialized, false otherwise
 */
bool iot_board_is_init(void);

/**
 * @brief Get a handle to a board resource
 *
 * @param id Resource identifier (from board_res_id_t)
 * @return Handle to the resource, or NULL if not available
 */
board_res_handle_t iot_board_get_handle(int id);

/**
 * @brief Get board information string
 *
 * @return Board name string (never NULL)
 */
const char *iot_board_get_info(void);

/**
 * @brief Complete deferred initialization of board resources that require LVGL.
 *
 * Must be called after display_init() completes. If no deferred init is
 * pending, this is a no-op.
 */
void iot_board_init_lvgl_resources(void);

/**
 * @brief Power the board off.
 *
 * On boards with a software power latch (e.g. Waveshare ESP32-S3-Touch-LCD-1.54
 * with a battery), this releases the latch and cuts power. The default
 * implementation falls back to deep sleep on boards without a latch.
 */
void board_power_off(void);

/**
 * @brief Read battery state.
 *
 * @param[out] percent  Battery charge 0..100 (may be NULL).
 * @param[out] charging True if the battery is currently charging (may be NULL).
 * @return true if the board has a battery and the reading is valid, false
 *         otherwise (the default for boards without a battery monitor).
 */
bool board_battery_read(int *percent, bool *charging);

/**
 * @brief The battery voltage the percentage was taken from, in millivolts.
 *
 * Finer than the percentage, so a drain rate can be measured over an hour.
 *
 * @return millivolts, or -1 without a battery monitor (the default).
 */
int board_battery_millivolts(void);

/**
 * @brief Whether audio currently goes to headphones rather than speakers.
 *
 * @return true on boards that switch to a headphone jack and have something
 *         plugged in; false otherwise (the default).
 */
bool board_headphones_active(void);

/**
 * Carry out a named input action as if a button had been pressed, for
 * testing on the device. Only reachable with CONFIG_BOARD_TEST_HOOKS.
 * @return true if the board knows the action and queued it.
 */
bool board_test_action(const char *name);

/**
 * Set the display backlight, 0 (off) to 100 percent, for boards whose
 * backlight the display driver cannot reach itself (the MCH2022 badge's is a
 * register of its co-processor). Default: no-op.
 */
void board_display_backlight(int percent);
