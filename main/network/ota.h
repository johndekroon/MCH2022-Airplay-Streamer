// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"
#include "esp_http_server.h"
#include <stdbool.h>

/**
 * Whether this firmware can update itself: there is an otadata partition and
 * an app slot to write other than the running one. False on a flow3r badge,
 * whose recovery image owns the second slot; it is updated through recovery
 * mode instead.
 */
bool ota_supported(void);

/**
 * Perform OTA update from HTTP POST request containing raw firmware binary.
 * Does not restart - caller should send response then call esp_restart().
 *
 * @param req HTTP request with firmware in body
 * @return ESP_OK on success
 */
esp_err_t ota_start_from_http(httpd_req_t *req);
