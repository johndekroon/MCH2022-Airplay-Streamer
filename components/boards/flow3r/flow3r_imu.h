// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "driver/i2c_master.h"
#include "esp_err.h"

#include <stdint.h>

/**
 * The badge's BMI270, accelerometer only: ±2 g at 25 Hz. The gyroscope and
 * the BMP581 behind it stay off.
 */
esp_err_t flow3r_imu_init(i2c_master_bus_handle_t bus);

/** @param mg  x, y, z in mg */
esp_err_t flow3r_imu_read(int16_t mg[3]);
