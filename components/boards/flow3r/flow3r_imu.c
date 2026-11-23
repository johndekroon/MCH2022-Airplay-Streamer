// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// BMI270 bring-up as Bosch's Sensor API does it (bmi2.c bmi2_sec_init and
// write_config_file): soft reset, power save off, the configuration file
// uploaded through INIT_DATA, then a wait for INTERNAL_STATUS to say it took.

#include "flow3r_imu.h"

#include "board_utils.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

static const char TAG[] = "flow3r_imu";

#define BMI270_ADDR     0x68
#define BMI270_SPEED_HZ 400000
#define BMI270_CHIP_ID  0x24

#define REG_CHIP_ID         0x00
#define REG_STATUS          0x03
#define REG_ACC_X_LSB       0x0C
#define REG_INTERNAL_STATUS 0x21
#define REG_ACC_CONF        0x40
#define REG_ACC_RANGE       0x41
#define REG_INIT_CTRL       0x59
#define REG_INIT_ADDR_0     0x5B
#define REG_INIT_DATA       0x5E
#define REG_PWR_CONF        0x7C
#define REG_PWR_CTRL        0x7D
#define REG_CMD             0x7E

#define CMD_SOFT_RESET  0xB6
#define STATUS_INIT_OK  0x01
#define STATUS_DRDY_ACC 0x80
#define PWR_CTRL_ACC_EN 0x04
// Performance mode, normal filter, 25 Hz.
#define ACC_CONF_25HZ 0xA6
#define ACC_RANGE_2G  0x00
// ±2 g in 16 bits.
#define LSB_PER_G 16384

#define UPLOAD_CHUNK 128

extern const uint8_t flow3r_bmi270_config[];
extern const size_t flow3r_bmi270_config_len;

static i2c_master_dev_handle_t s_dev;

static esp_err_t write_reg(uint8_t reg, uint8_t value) {
  return board_i2c_write(s_dev, reg, &value, 1);
}

static esp_err_t upload_config(void) {
  for (size_t i = 0; i < flow3r_bmi270_config_len; i += UPLOAD_CHUNK) {
    size_t n = flow3r_bmi270_config_len - i;
    if (n > UPLOAD_CHUNK) {
      n = UPLOAD_CHUNK;
    }
    // The address counts 16-bit words.
    uint8_t addr[2] = {(uint8_t)((i / 2) & 0x0F), (uint8_t)((i / 2) >> 4)};
    esp_err_t err = board_i2c_write(s_dev, REG_INIT_ADDR_0, addr, 2);
    if (err == ESP_OK) {
      err = board_i2c_write(s_dev, REG_INIT_DATA, flow3r_bmi270_config + i, n);
    }
    if (err != ESP_OK) {
      return err;
    }
  }
  return ESP_OK;
}

// The waits are a tick (10 ms) at least: pdMS_TO_TICKS() rounds a shorter
// one down to no wait at all, and the sensor NACKs a write that comes before
// its soft reset (2 ms) is over.
static esp_err_t bring_up(void) {
  // Whatever the badge firmware left running (the BMP581 relay) goes.
  (void)write_reg(REG_CMD, CMD_SOFT_RESET);
  vTaskDelay(pdMS_TO_TICKS(10));
  // Out of advanced power save, which needs 450 us between writes.
  esp_err_t err = write_reg(REG_PWR_CONF, 0x00);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "BMI270 power save: %s", esp_err_to_name(err));
    return err;
  }
  vTaskDelay(pdMS_TO_TICKS(10));
  err = write_reg(REG_INIT_CTRL, 0x00);
  if (err == ESP_OK) {
    err = upload_config();
  }
  if (err == ESP_OK) {
    err = write_reg(REG_INIT_CTRL, 0x01);
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "BMI270 configuration upload: %s", esp_err_to_name(err));
    return err;
  }
  uint8_t status = 0;
  for (int i = 0; i < 15 && (status & 0x0F) != STATUS_INIT_OK; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
    (void)board_i2c_read(s_dev, REG_INTERNAL_STATUS, &status, 1);
  }
  if ((status & 0x0F) != STATUS_INIT_OK) {
    ESP_LOGW(TAG, "BMI270 did not take its configuration (0x%02X)", status);
    return ESP_FAIL;
  }
  err = write_reg(REG_ACC_CONF, ACC_CONF_25HZ);
  if (err == ESP_OK) {
    err = write_reg(REG_ACC_RANGE, ACC_RANGE_2G);
  }
  if (err == ESP_OK) {
    err = write_reg(REG_PWR_CTRL, PWR_CTRL_ACC_EN);
  }
  return err;
}

esp_err_t flow3r_imu_init(i2c_master_bus_handle_t bus) {
  esp_err_t err =
      board_i2c_add_device(bus, BMI270_ADDR, BMI270_SPEED_HZ, &s_dev);
  if (err != ESP_OK) {
    return err;
  }
  uint8_t id = 0;
  err = board_i2c_read(s_dev, REG_CHIP_ID, &id, 1);
  if (err != ESP_OK || id != BMI270_CHIP_ID) {
    ESP_LOGW(TAG, "No BMI270 (%s, id 0x%02X)", esp_err_to_name(err), id);
    board_i2c_remove_device(s_dev);
    s_dev = NULL;
    return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
  }
  for (int attempt = 0; attempt < 3; attempt++) {
    err = bring_up();
    if (err == ESP_OK) {
      break;
    }
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "BMI270 unavailable: no wake on pickup");
    board_i2c_remove_device(s_dev);
    s_dev = NULL;
    return err;
  }
  // One reading in the log shows which way gravity points, as a check. The
  // first sample takes a while after the accelerometer is switched on.
  uint8_t status = 0;
  for (int i = 0; i < 20 && !(status & STATUS_DRDY_ACC); i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
    (void)board_i2c_read(s_dev, REG_STATUS, &status, 1);
  }
  int16_t mg[3] = {0};
  (void)flow3r_imu_read(mg);
  ESP_LOGI(TAG, "BMI270 accelerometer on: %d, %d, %d mg", mg[0], mg[1], mg[2]);
  return ESP_OK;
}

esp_err_t flow3r_imu_read(int16_t mg[3]) {
  if (s_dev == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  uint8_t raw[6];
  esp_err_t err = board_i2c_read(s_dev, REG_ACC_X_LSB, raw, sizeof(raw));
  if (err != ESP_OK) {
    return err;
  }
  for (int i = 0; i < 3; i++) {
    int16_t v = (int16_t)(raw[2 * i] | (raw[2 * i + 1] << 8));
    mg[i] = (int16_t)((int32_t)v * 1000 / LSB_PER_G);
  }
  return ESP_OK;
}
