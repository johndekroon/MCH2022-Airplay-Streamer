// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "http_server.h"

#include "esp_http_server.h"
#include "esp_log.h"

#include "board_common.h"
#ifdef CONFIG_SENDSPIN_ENABLE
#include "sendspin.h"
#endif

static const char *TAG = "http_server";
static httpd_handle_t s_server = NULL;

#ifdef CONFIG_BOARD_TEST_HOOKS
// POST /api/test/action with the action's name as the body, e.g. "next".
static esp_err_t test_action_handler(httpd_req_t *req) {
  char name[32] = {0};
  int len = req->content_len < sizeof(name) - 1 ? (int)req->content_len
                                                : (int)sizeof(name) - 1;
  if (len <= 0 || httpd_req_recv(req, name, len) != len) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No action");
  }
  if (!board_test_action(name)) {
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Unknown action");
  }
  return httpd_resp_sendstr(req, "ok");
}
#endif

esp_err_t http_server_start(uint16_t port) {
  if (s_server) {
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = port;
  // The Sendspin server holds its WebSocket open for as long as the speaker
  // exists; one more slot lets it reconnect before the old one is reaped.
  config.max_open_sockets = 2;
  config.lru_purge_enable = true;
#ifdef CONFIG_BT_ENABLED
  config.send_wait_timeout = 10; // BT/Wi-Fi coexistence slows TCP drain
#endif
  config.max_uri_handlers = 2; // /sendspin, /api/test/action
  config.max_resp_headers = 8;
#ifdef CONFIG_SENDSPIN_OPUS
  // libopus keeps its CELT scratch on the stack: measured peak is 11.7 KB at
  // 48 kHz stereo, on top of what serving a request already needs.
  config.stack_size = 16384;
#else
  config.stack_size = 8192;
#endif

  esp_err_t err = httpd_start(&s_server, &config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start: %s", esp_err_to_name(err));
    return err;
  }

#ifdef CONFIG_BOARD_TEST_HOOKS
  httpd_uri_t test_action_uri = {.uri = "/api/test/action",
                                 .method = HTTP_POST,
                                 .handler = test_action_handler};
  httpd_register_uri_handler(s_server, &test_action_uri);
#endif
#ifdef CONFIG_SENDSPIN_ENABLE
  // Returns ESP_ERR_INVALID_STATE when sendspin_init() was skipped, which is
  // the disabled case rather than a failure.
  sendspin_register(s_server);
#endif

  ESP_LOGI(TAG, "Listening on port %d", port);
  return ESP_OK;
}

void http_server_stop(void) {
  if (s_server) {
    httpd_stop(s_server);
    s_server = NULL;
  }
}
