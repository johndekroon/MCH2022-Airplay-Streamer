// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"
#include "driver/i2c_master.h"
#include <stdbool.h>

typedef void *board_res_handle_t;

typedef enum {
  NULL_RESOURCE = 0,
  BOARD_SPI_DISP_ID, ///< SPI host used by the display
} board_res_id_t;

/**
 * @brief Initialize the badge hardware
 *
 * Called early during startup: the RP2040 co-processor (buttons, backlight,
 * battery) and the SPI bus the LCD shares with the FPGA.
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
 * @brief Read battery state.
 *
 * @param[out] percent  Battery charge 0..100 (may be NULL).
 * @param[out] charging True if the battery is currently charging (may be NULL).
 * @return true if the reading is valid.
 */
bool board_battery_read(int *percent, bool *charging);

/**
 * @brief The battery voltage the percentage was taken from, in millivolts.
 *
 * Finer than the percentage, so a drain rate can be measured over an hour.
 *
 * @return millivolts, or -1 when it cannot be read.
 */
int board_battery_millivolts(void);

/**
 * Restart this app. A plain esp_restart() would land in the launcher, which
 * boots apps one start at a time.
 */
void board_restart(void);

/**
 * Carry out a named input action as if a button had been pressed, for
 * testing on the device. Only reachable with CONFIG_BOARD_TEST_HOOKS.
 * @return true if the board knows the action and queued it.
 */
bool board_test_action(const char *name);

/**
 * Whether the badge is held upside down, so the display turns its picture
 * over. Only a half turn counts: flat or on its side keeps the last answer.
 */
bool board_display_upside_down(void);

/**
 * Set the display backlight, 0 (off) to 100 percent. The badge's is a
 * register of its RP2040 co-processor, out of the display driver's reach.
 */
void board_display_backlight(int percent);
