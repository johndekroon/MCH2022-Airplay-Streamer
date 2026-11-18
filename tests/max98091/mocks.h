// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
#define ESP_OK                0
#define ESP_FAIL              -1
#define ESP_ERR_NO_MEM        0x101
#define ESP_ERR_INVALID_ARG   0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND     0x105
#define ESP_ERR_TIMEOUT       0x107
const char *esp_err_to_name(esp_err_t err);
void mock_log(const char *tag, const char *format, ...);
#define ESP_LOGE mock_log
#define ESP_LOGW mock_log
#define ESP_LOGI mock_log
#define ESP_LOGD mock_log
#define ESP_ERROR_CHECK(x)                                                     \
  do {                                                                         \
    esp_err_t check_result = (x);                                              \
    (void)check_result;                                                        \
  } while (0)

typedef void *i2c_master_bus_handle_t;
typedef void *i2c_master_dev_handle_t;
esp_err_t board_i2c_add_device(i2c_master_bus_handle_t bus, uint8_t address,
                               uint32_t speed, i2c_master_dev_handle_t *dev);
esp_err_t board_i2c_remove_device(i2c_master_dev_handle_t dev);
esp_err_t board_i2c_write(i2c_master_dev_handle_t dev, uint8_t reg,
                          const uint8_t *data, size_t size);
esp_err_t board_i2c_read(i2c_master_dev_handle_t dev, uint8_t reg,
                         uint8_t *data, size_t size);

typedef void *SemaphoreHandle_t;
typedef uint32_t TickType_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t timeout);
int xSemaphoreGive(SemaphoreHandle_t mutex);
void vTaskDelay(uint32_t ticks);
#define portMAX_DELAY      UINT32_MAX
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms)  (ms)

#ifndef CONFIG_MAX98091_SPEAKER_GAIN_DB
#define CONFIG_MAX98091_SPEAKER_GAIN_DB 14
#endif
#ifndef CONFIG_MAX98091_HEADPHONE_GAIN_DB
#define CONFIG_MAX98091_HEADPHONE_GAIN_DB 0
#endif

// The flow3r BSP's I2C layer, for compiling its codec driver as a reference.
esp_err_t flow3r_bsp_i2c_write_to_device(uint8_t address,
                                         const uint8_t *buffer,
                                         size_t write_size,
                                         TickType_t ticks_to_wait);
esp_err_t flow3r_bsp_i2c_write_read_device(uint8_t address,
                                           const uint8_t *write_buffer,
                                           size_t write_size,
                                           uint8_t *read_buffer,
                                           size_t read_size,
                                           TickType_t ticks_to_wait);
