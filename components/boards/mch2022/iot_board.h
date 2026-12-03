// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "board_common.h"
#include "sdkconfig.h"

#define BOARD_NAME "MCH2022 badge"
#define BOARD_DESCRIPTION \
  "MCH2022 badge (ESP32, MS4344 DAC, RP2040 co-processor, ILI9341)"

// Pins: esp32-component-mch2022-bsp include/mch2022_badge.h.

// System I2C bus: RP2040 (0x17), BNO055 (0x28), BME680 (0x77), SAO/Qwiic.
// External pull-ups on the board.
#define MCH2022_I2C_PORT     0
#define MCH2022_I2C_SDA_GPIO 22
#define MCH2022_I2C_SCL_GPIO 21
#define MCH2022_I2C_HZ       400000

// BNO055 orientation sensor.
#define MCH2022_BNO055_ADDR 0x28

// RP2040 co-processor: interrupt line pulled low while it has news.
#define MCH2022_RP2040_ADDR     0x17
#define MCH2022_RP2040_INT_GPIO 34

// ILI9341 on VSPI. LCD_MODE high hands the panel to the FPGA's parallel bus;
// low gives it to the ESP32.
#define MCH2022_LCD_MODE_GPIO 26
// The FPGA's chip select on the same SPI bus.
#define MCH2022_FPGA_CS_GPIO 27

// I2S to the DAC (MCLK, BCLK, LRCK, DOUT).
#define BOARD_I2S_SCK_GPIO CONFIG_I2S_SCK_IO
#define BOARD_I2S_BCK_GPIO CONFIG_I2S_BCK_IO
#define BOARD_I2S_WS_GPIO  CONFIG_I2S_WS_IO
#define BOARD_I2S_DO_GPIO  CONFIG_I2S_DO_IO

/** Restart into the badge launcher (clears the app selection first). */
void mch2022_exit_to_launcher(void);
