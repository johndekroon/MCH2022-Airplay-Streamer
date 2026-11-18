// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * Settings of the badge's own firmware that also make sense here, read from
 * /flash/settings.json on its FAT partition.
 */
typedef struct {
  char wifi_ssid[33];
  char wifi_psk[65];
  char hostname[33];
  bool swap_buttons;
} flow3r_settings_t;

/**
 * Parse the badge firmware's settings.json.
 *
 * Pure parsing, no I/O, so it can be tested on the host. Missing keys keep
 * their zero value.
 *
 * @return true if @p json was a JSON object
 */
bool flow3r_settings_parse(const char *json, flow3r_settings_t *out);

/**
 * Read settings.json from the badge's FAT partition ("vfs").
 *
 * The partition is mounted through wear levelling as the badge firmware
 * mounts it, read and unmounted again. Nothing is written to it.
 *
 * @return true if the file was found and parsed
 */
bool flow3r_settings_read(flow3r_settings_t *out);
