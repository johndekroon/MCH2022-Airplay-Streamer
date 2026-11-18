// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "board_common.h"
#include "sdkconfig.h"

#define BOARD_NAME "flow3r badge"
#define BOARD_DESCRIPTION \
  "flow3r badge (ESP32-S3, MAX98091 codec, GC9A01 round display)"

// Main I2C bus: codec, port expanders, captouch controllers.
#define FLOW3R_I2C_SDA_GPIO 2
#define FLOW3R_I2C_SCL_GPIO 1

// MAX7321 port expanders. 0x6E switches the jacks between audio and
// badgelink; 0x6D carries most of the shoulder button contacts.
#define FLOW3R_PORTEXP_OUT_ADDR 0x6E
#define FLOW3R_PORTEXP_IN_ADDR  0x6D

// Output byte for 0x6E: badgelink off on both jacks (pins 3-6 low), so the
// jacks carry the codec's audio. This is the state the badge boots into.
#define FLOW3R_PORTEXP_OUT_AUDIO 0x87

// Port expander 0x6D pins (flow3r-hardware boards/bot, U7). Buttons and
// ~CHG are inputs (written 1 = released); LED power and the LCD reset are
// driven, the rest of the time released (high = on / running).
#define FLOW3R_LEFT_RIGHT_BIT  0 // SW1_R
#define FLOW3R_LED_POWER_BIT   1 // LED_POWER_EN, high powers the LED ring
#define FLOW3R_CHARGER_BIT     2 // CHARGER_STAT, BQ24074 ~CHG: low charging
#define FLOW3R_LCD_RESET_BIT   3 // LCD_RST, active low
#define FLOW3R_RIGHT_LEFT_BIT  4 // SW2_L
#define FLOW3R_RIGHT_RIGHT_BIT 5 // SW2_R
#define FLOW3R_LEFT_LEFT_BIT   7 // SW1_L

// Shoulder buttons (production "c23" badges). The pressed-down contacts are
// on GPIOs, the left/right contacts on port expander 0x6D; all active low.
#define FLOW3R_LEFT_MID_GPIO  0 // BOOTSEL, also the boot strapping pin
#define FLOW3R_RIGHT_MID_GPIO 3 // JTAGSEL, read by the bootloader for recovery

// Battery voltage through a 1M/1M divider on GPIO9 (ADC1 channel 8).
#define FLOW3R_BAT_SENSE_GPIO 9

// 40 WS2812 LEDs around the petals. The data chain starts at the right-hand
// side (3 o'clock) and runs clockwise, so the top LED is the 30th in the chain
// (flow3r's st3m_leds.c rotates by the same amount).
#define FLOW3R_LED_GPIO      14
#define FLOW3R_LED_COUNT     40
#define FLOW3R_LED_TOP_INDEX 29

// GC9A01 240x240 round display on SPI3.
#define BOARD_SPI_SCLK_GPIO 41
#define BOARD_SPI_MOSI_GPIO 42
#define BOARD_SPI_CS_GPIO   40
#define BOARD_SPI_DC_GPIO   38
#define BOARD_SPI_BL_GPIO   46

// I2S to the codec (MCLK, BCLK, LRCK, DOUT).
#define BOARD_I2S_SCK_GPIO CONFIG_I2S_SCK_IO
#define BOARD_I2S_BCK_GPIO CONFIG_I2S_BCK_IO
#define BOARD_I2S_WS_GPIO  CONFIG_I2S_WS_IO
#define BOARD_I2S_DO_GPIO  CONFIG_I2S_DO_IO

// Unused generic controls, kept for code shared across boards.
#define BOARD_LED_STATUS_GPIO CONFIG_LED_STATUS_GPIO
#define BOARD_LED_ERROR_GPIO  CONFIG_LED_ERROR_GPIO
#define BOARD_LED_RGB_GPIO    CONFIG_LED_RGB_GPIO
#define BOARD_JACK_GPIO       CONFIG_JACK_GPIO
#define BOARD_SPKFAULT_GPIO   CONFIG_SPKFAULT_GPIO
#define BOARD_MUTE_GPIO       CONFIG_MUTE_GPIO
#define BOARD_MUTE_GPIO_LEVEL CONFIG_MUTE_GPIO_LEVEL
#define BOARD_I2C_SDA_GPIO    FLOW3R_I2C_SDA_GPIO
#define BOARD_I2C_SCL_GPIO    FLOW3R_I2C_SCL_GPIO

/**
 * Settings imported from the badge's own firmware at boot (see
 * flow3r_settings.h). Valid after iot_board_init().
 */
bool flow3r_board_buttons_swapped(void);

/**
 * True while the badge is on USB power and charging its battery.
 */
bool flow3r_board_charging(void);
