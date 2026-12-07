// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"

#include <stdint.h>

/**
 * The HTTP server Sendspin's WebSocket hangs off (/sendspin), and in a build
 * with CONFIG_BOARD_TEST_HOOKS the button hook. There are no pages: the
 * settings live on the badge.
 */

/**
 * Start the server.
 * @param port HTTP server port (80)
 */
esp_err_t http_server_start(uint16_t port);

/** Stop the server. */
void http_server_stop(void);
