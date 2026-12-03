// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_server.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "cJSON.h"
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <math.h>
#include <sys/stat.h>
#include <dirent.h>

#include "esp_wifi.h"

#include "playback_control.h"
#include "board_common.h"
#include "mdns_airplay.h"
#include "settings.h"
#include "wifi.h"
#include "ethernet.h"
#include "www_embedded.h"
#include "log_stream.h"
#include "rtsp_server.h"
#include "playback_events.h"
#include "audio_delay.h"
#include "audio_output.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef CONFIG_SENDSPIN_ENABLE
#include "sendspin.h"
#endif

#include "audio_eq.h"

static const char *TAG = "web_server";
static httpd_handle_t s_server = NULL;

/* ------------------------------------------------------------------ */
/* Cross-site request guard                                            */
/* ------------------------------------------------------------------ */

/* The API has no login, so a page on any other site that a browser on the
 * LAN opens could otherwise use it: a cross-site POST of a plain-text body
 * needs no preflight, so it would reach the handler, which takes any body.
 * A browser marks such a request with an Origin that is not this device's.
 * The other route is DNS rebinding, where the other site points its own name
 * at this device and the browser treats the device as that site, so the
 * Origin matches; the Host then carries the other site's name. So the API
 * refuses a request whose Host is a name a public domain could hold, and one
 * whose Origin is not http://<Host>. A request with no Origin (curl, scripts,
 * Music Assistant) passes, so neither needs to change. */

// Suffixes home networks and their routers use; .fritz.box is AVM's, which
// AVM holds so that nobody else can.
static const char *const LOCAL_SUFFIXES[] = {
    ".local",    ".lan",         ".home",      ".home.arpa",
    ".internal", ".localdomain", ".fritz.box",
};

// Longer Host or Origin values are refused rather than truncated.
#define GUARD_HDR_MAX 128

static bool host_is_local(const char *host) {
  size_t len = strlen(host);
  if (host[0] == '[') {
    return true; // IPv6 literal
  }
  const char *colon = strrchr(host, ':');
  if (colon) {
    len = (size_t)(colon - host);
  }
  if (len > 0 && host[len - 1] == '.') {
    len--; // fully qualified form
  }
  if (len == 0) {
    return false;
  }

  bool has_dot = false;
  bool ipv4 = true;
  for (size_t i = 0; i < len; i++) {
    if (host[i] == '.') {
      has_dot = true;
    } else if (!isdigit((unsigned char)host[i])) {
      ipv4 = false;
    }
  }
  if (ipv4 || !has_dot) {
    return true; // address, or a single-label name
  }
  for (size_t i = 0; i < sizeof(LOCAL_SUFFIXES) / sizeof(LOCAL_SUFFIXES[0]);
       i++) {
    size_t n = strlen(LOCAL_SUFFIXES[i]);
    if (len > n && strncasecmp(host + len - n, LOCAL_SUFFIXES[i], n) == 0) {
      return true;
    }
  }
  return false;
}

bool web_request_trusted(httpd_req_t *req) {
  char host[GUARD_HDR_MAX] = "";
  char origin[GUARD_HDR_MAX] = "";

  size_t len = httpd_req_get_hdr_value_len(req, "Host");
  if (len > 0) {
    if (len >= sizeof(host) ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) !=
            ESP_OK ||
        !host_is_local(host)) {
      ESP_LOGW(TAG, "Refused %s: Host is not a local name", req->uri);
      return false;
    }
  }

  len = httpd_req_get_hdr_value_len(req, "Origin");
  if (len > 0) {
    static const char scheme[] = "http://";
    if (len >= sizeof(origin) ||
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) !=
            ESP_OK ||
        strncasecmp(origin, scheme, sizeof(scheme) - 1) != 0 ||
        strcasecmp(origin + sizeof(scheme) - 1, host) != 0) {
      ESP_LOGW(TAG, "Refused %s: Origin %s is another site", req->uri, origin);
      return false;
    }
  }
  return true;
}

typedef esp_err_t (*uri_handler_fn)(httpd_req_t *req);

// More than the server's max_uri_handlers can reach.
#define API_HANDLERS_MAX 96
static uri_handler_fn s_api_handlers[API_HANDLERS_MAX];
static size_t s_api_handler_count;

static esp_err_t api_guard(httpd_req_t *req) {
  if (!web_request_trusted(req)) {
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                        "Refused: only this device's own pages may use its "
                        "API. Open them by IP address or <name>.local.");
    // Close rather than drain what may be a whole firmware image.
    return ESP_FAIL;
  }
  const uri_handler_fn *handler = (const uri_handler_fn *)req->user_ctx;
  return (*handler)(req);
}

/* Registers a handler, routing everything under /api/ through the guard.
 * The real handler rides in user_ctx, which no handler here uses. */
static void register_uri(httpd_uri_t *uri) {
  if (strncmp(uri->uri, "/api/", 5) == 0) {
    if (s_api_handler_count == API_HANDLERS_MAX) {
      ESP_LOGE(TAG, "No guard slot for %s; not registered", uri->uri);
      return;
    }
    s_api_handlers[s_api_handler_count] = uri->handler;
    uri->user_ctx = (void *)&s_api_handlers[s_api_handler_count++];
    uri->handler = api_guard;
  }
  httpd_register_uri_handler(s_server, uri);
}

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

static esp_err_t serve_www_file(httpd_req_t *req, const char *name,
                                const char *content_type) {
  const uint8_t *data = NULL;
  size_t len = 0;
  if (!www_embedded_find(name, &data, &len)) {
    ESP_LOGE(TAG, "No page %s", name);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, content_type);
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  return httpd_resp_send(req, (const char *)data, (ssize_t)len);
}

/* The settings pages, the log viewer, and the stylesheet and script every
 * page shares, all built into the firmware from data/www. */
typedef struct {
  const char *uri;
  const char *name;
  const char *type;
} static_file_t;

static const static_file_t STATIC_FILES[] = {
    {"/", "index.html", "text/html"},
    // Playback and audio settings are on the main page now.
    {"/config", "index.html", "text/html"},
    {"/network", "network.html", "text/html"},
    // The speed test is part of the Network page now; keep old links working.
    {"/speedtest", "network.html", "text/html"},
    {"/logs", "logs.html", "text/html"},
    {"/app.css", "app.css", "text/css; charset=utf-8"},
    {"/shell.js", "shell.js", "text/javascript; charset=utf-8"},
};

static esp_err_t static_file_handler(httpd_req_t *req) {
  const static_file_t *file = req->user_ctx;
  return serve_www_file(req, file->name, file->type);
}

// API handlers
static esp_err_t favicon_handler(httpd_req_t *req) {
  httpd_resp_set_status(req, "204 No Content");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

// Tiny endpoint used by JS for RTT timing. Returns minimal body.
static esp_err_t speedtest_ping_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, "ok", 2);
  return ESP_OK;
}

// Streams `bytes` octets of filler data so the browser can measure DL speed.
// Capped to avoid pathological requests starving audio.
#define SPEEDTEST_MAX_BYTES ((size_t)16 * 1024 * 1024)
#define SPEEDTEST_CHUNK     2048

static esp_err_t speedtest_download_handler(httpd_req_t *req) {
  size_t bytes = (size_t)1024 * 1024;
  char qbuf[64];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
    char val[16];
    if (httpd_query_key_value(qbuf, "bytes", val, sizeof(val)) == ESP_OK) {
      long v = strtol(val, NULL, 10);
      if (v > 0) {
        bytes = (size_t)v;
      }
    }
  }
  if (bytes > SPEEDTEST_MAX_BYTES) {
    bytes = SPEEDTEST_MAX_BYTES;
  }

  // Reuse a single buffer of filler bytes. Static so we don't repeatedly
  // hammer the heap; content is irrelevant but non-zero to thwart any
  // compression along the way.
  static uint8_t filler[SPEEDTEST_CHUNK];
  static bool filler_init = false;
  if (!filler_init) {
    for (size_t i = 0; i < sizeof(filler); i++) {
      filler[i] = (uint8_t)(i * 37);
    }
    filler_init = true;
  }

  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  size_t remaining = bytes;
  while (remaining > 0) {
    ssize_t n =
        remaining < SPEEDTEST_CHUNK ? (ssize_t)remaining : SPEEDTEST_CHUNK;
    if (httpd_resp_send_chunk(req, (const char *)filler, n) != ESP_OK) {
      return ESP_FAIL;
    }
    remaining -= (size_t)n;
  }
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}

// Consumes a POST body and reports how many bytes were received.
static esp_err_t speedtest_upload_handler(httpd_req_t *req) {
  size_t total = req->content_len;
  size_t got = 0;
  uint8_t buf[SPEEDTEST_CHUNK];
  while (got < total) {
    size_t want = total - got;
    if (want > sizeof(buf)) {
      want = sizeof(buf);
    }
    int r = httpd_req_recv(req, (char *)buf, want);
    if (r <= 0) {
      if (r == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      return ESP_FAIL;
    }
    got += (size_t)r;
  }
  char reply[64];
  int n = snprintf(reply, sizeof(reply), "received=%u", (unsigned)got);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, reply, n);
  return ESP_OK;
}

// Captive portal detection handlers
// These endpoints are requested by various OS to detect captive portals
static esp_err_t captive_portal_redirect(httpd_req_t *req) {
  // Straight to the Wi-Fi setup: it is what the setup network is for
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/network");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

// Apple devices (iOS/macOS) check these
static esp_err_t captive_apple_handler(httpd_req_t *req) {
  // Apple expects specific response, redirect instead
  return captive_portal_redirect(req);
}

// Android checks this
static esp_err_t captive_android_handler(httpd_req_t *req) {
  // Android expects 204 for no captive portal, anything else triggers portal
  return captive_portal_redirect(req);
}

// Windows checks this
static esp_err_t captive_windows_handler(httpd_req_t *req) {
  return captive_portal_redirect(req);
}

static esp_err_t wifi_scan_handler(httpd_req_t *req) {
  wifi_ap_record_t *ap_list = NULL;
  uint16_t ap_count = 0;

  cJSON *json = cJSON_CreateObject();
  esp_err_t err = wifi_scan(&ap_list, &ap_count);

  if (err == ESP_OK && ap_list) {
    cJSON *networks = cJSON_CreateArray();
    for (uint16_t i = 0; i < ap_count; i++) {
      cJSON *net = cJSON_CreateObject();
      cJSON_AddStringToObject(net, "ssid", (char *)ap_list[i].ssid);
      cJSON_AddNumberToObject(net, "rssi", ap_list[i].rssi);
      cJSON_AddNumberToObject(net, "channel", ap_list[i].primary);
      cJSON_AddItemToArray(networks, net);
    }
    cJSON_AddItemToObject(json, "networks", networks);
    cJSON_AddBoolToObject(json, "success", true);
    free(ap_list);
  } else {
    cJSON_AddBoolToObject(json, "success", false);
    cJSON_AddStringToObject(json, "error", esp_err_to_name(err));
  }

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  return ESP_OK;
}

static esp_err_t wifi_config_handler(httpd_req_t *req) {
  char content[512];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *ssid_json = cJSON_GetObjectItem(json, "ssid");
  cJSON *password_json = cJSON_GetObjectItem(json, "password");

  cJSON *response = cJSON_CreateObject();
  bool restart = false;
  if (ssid_json && cJSON_IsString(ssid_json)) {
    const char *ssid = cJSON_GetStringValue(ssid_json);
    const char *password = password_json && cJSON_IsString(password_json)
                               ? cJSON_GetStringValue(password_json)
                               : "";

    esp_err_t err = settings_set_wifi_credentials(ssid, password);
    if (err == ESP_OK) {
      cJSON_AddBoolToObject(response, "success", true);
      restart = true;
    } else {
      cJSON_AddBoolToObject(response, "success", false);
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    }
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Invalid SSID");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);

  if (restart) {
    // Only after the reply has gone out: restarting first dropped the
    // connection, so the page reported "Load failed" for a save that worked.
    ESP_LOGI(TAG, "WiFi credentials saved. We are restarting...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    board_restart();
  }
  return ESP_OK;
}

static esp_err_t device_name_handler(httpd_req_t *req) {
  char content[256];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *name_json = cJSON_GetObjectItem(json, "name");
  cJSON *response = cJSON_CreateObject();

  if (name_json && cJSON_IsString(name_json)) {
    const char *name = cJSON_GetStringValue(name_json);
    esp_err_t err = settings_set_device_name(name);
    if (err == ESP_OK) {
      wifi_set_hostname(name);
      ethernet_set_hostname(name);
      cJSON_AddBoolToObject(response, "success", true);
    } else {
      cJSON_AddBoolToObject(response, "success", false);
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    }
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Invalid name");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);

  return ESP_OK;
}

/* Read a whole request body into a NUL-terminated heap buffer. httpd_req_recv()
 * can return a short read, so keep going until the declared length arrives. */
static char *recv_body(httpd_req_t *req, size_t max_len) {
  size_t len = req->content_len;
  if (len == 0 || len > max_len) {
    return NULL;
  }
  char *buf = malloc(len + 1);
  if (!buf) {
    return NULL;
  }
  size_t got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, buf + got, len - got);
    if (r <= 0) {
      free(buf);
      return NULL;
    }
    got += (size_t)r;
  }
  buf[len] = '\0';
  return buf;
}

/* True for a JSON number that is a whole value inside [lo, hi]. */
static bool json_int_in_range(const cJSON *v, int lo, int hi) {
  return cJSON_IsNumber(v) && v->valuedouble == (double)v->valueint &&
         v->valueint >= lo && v->valueint <= hi;
}

static esp_err_t channel_mode_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "mode", audio_output_get_channel_mode());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t channel_mode_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 128);
  if (!content) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "mode");
  if (json_int_in_range(val, AUDIO_CHANNEL_STEREO, AUDIO_CHANNEL_MONO)) {
    audio_output_set_channel_mode((audio_channel_mode_t)val->valueint);
    cJSON_AddBoolToObject(response, "success", true);
    cJSON_AddNumberToObject(response, "mode", audio_output_get_channel_mode());
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Expected {\"mode\": 0-3}");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

/* AirPlay dB scale, matching playback_control's clamp. */
#define VOLUME_UI_MIN_DB (-30.0f)
#define VOLUME_UI_MAX_DB 0.0f

static esp_err_t volume_get_handler(httpd_req_t *req) {
  float db = -15.0f;
  settings_get_volume(&db);
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "volume_db", db);
  cJSON_AddNumberToObject(json, "min", VOLUME_UI_MIN_DB);
  cJSON_AddNumberToObject(json, "max", VOLUME_UI_MAX_DB);
  cJSON_AddBoolToObject(json, "muted", playback_control_is_muted());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t volume_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 512);
  if (!content) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }
  cJSON *json = cJSON_Parse(content);
  free(content);
  cJSON *val = json ? cJSON_GetObjectItem(json, "volume_db") : NULL;
  if (!val || !cJSON_IsNumber(val)) {
    cJSON_Delete(json);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected volume_db");
    return ESP_FAIL;
  }
  float db = (float)val->valuedouble;
  bool persist = cJSON_IsTrue(cJSON_GetObjectItem(json, "persist"));
  cJSON_Delete(json);
  if (db < VOLUME_UI_MIN_DB) {
    db = VOLUME_UI_MIN_DB;
  }
  if (db > VOLUME_UI_MAX_DB) {
    db = VOLUME_UI_MAX_DB;
  }
  playback_control_set_volume_db(db);
  if (persist) {
    settings_persist_volume();
  }

  cJSON *response = cJSON_CreateObject();
  cJSON_AddBoolToObject(response, "success", true);
  cJSON_AddNumberToObject(response, "volume_db", db);
  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(response);
  return ESP_OK;
}

static esp_err_t airplay_mode_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "v1", settings_airplay_v1_configured());
  cJSON_AddNumberToObject(json, "port", airplay_rtsp_port());
  cJSON_AddBoolToObject(json, "restart_required",
                        settings_airplay_v1_configured() !=
                            settings_airplay_v1());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t airplay_mode_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 128);
  if (!content) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "v1");
  if (!val || !cJSON_IsBool(val)) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Expected {\"v1\": bool}");
  } else {
    const bool v1 = cJSON_IsTrue(val);
    esp_err_t err = settings_set_airplay_v1(v1);
    cJSON_AddBoolToObject(response, "success", err == ESP_OK);
    if (err != ESP_OK) {
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    } else {
      // The mDNS records and the RTSP listener are both built at startup.
      cJSON_AddBoolToObject(response, "restart_required",
                            v1 != settings_airplay_v1());
    }
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

static const char *reset_reason_str(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_POWERON:
    return "poweron";
  case ESP_RST_EXT:
    return "external";
  case ESP_RST_SW:
    return "software";
  case ESP_RST_PANIC:
    return "panic";
  case ESP_RST_INT_WDT:
    return "int_wdt";
  case ESP_RST_TASK_WDT:
    return "task_wdt";
  case ESP_RST_WDT:
    return "other_wdt";
  case ESP_RST_DEEPSLEEP:
    return "deepsleep";
  case ESP_RST_BROWNOUT:
    return "brownout";
  case ESP_RST_SDIO:
    return "sdio";
  default:
    return "unknown";
  }
}

static esp_err_t system_info_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON *info = cJSON_CreateObject();

  char ip_str[16] = {0};
  char mac_str[18] = {0};
  char device_name[65] = {0};
  bool wifi_connected = wifi_is_connected();
  bool eth_connected = ethernet_is_connected();

  // Show IP and MAC for the active interface
  if (eth_connected) {
    ethernet_get_ip_str(ip_str, sizeof(ip_str));
    ethernet_get_mac_str(mac_str, sizeof(mac_str));
  } else {
    wifi_get_ip_str(ip_str, sizeof(ip_str));
    wifi_get_mac_str(mac_str, sizeof(mac_str));
  }
  settings_get_device_name(device_name, sizeof(device_name));

  cJSON_AddStringToObject(info, "ip", ip_str);
  cJSON_AddStringToObject(info, "mac", mac_str);
  cJSON_AddStringToObject(info, "device_name", device_name);
  cJSON_AddBoolToObject(info, "wifi_connected", wifi_connected);
  cJSON_AddBoolToObject(info, "eth_connected", eth_connected);
#ifdef CONFIG_ETH_USE_OPENETH
  cJSON_AddBoolToObject(info, "eth_supported", true);
#else
  cJSON_AddBoolToObject(info, "eth_supported", false);
#endif
  cJSON_AddNumberToObject(info, "free_heap", esp_get_free_heap_size());
  /* free_heap counts PSRAM too, so it says nothing about the internal RAM
   * that tasks, DMA and the Bluetooth stack need. The minimum is the low-water
   * mark since boot, which is what shows whether a board has headroom. */
  cJSON_AddNumberToObject(info, "internal_free",
                          heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  cJSON_AddNumberToObject(info, "internal_min_free",
                          heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  cJSON_AddNumberToObject(
      info, "internal_largest",
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  mdns_airplay_diag_t md;
  mdns_airplay_diag(&md);
  cJSON *mj = cJSON_AddObjectToObject(info, "mdns");
  cJSON_AddNumberToObject(mj, "rx", md.queued[0]);
  cJSON_AddNumberToObject(mj, "rx_dropped", md.dropped[0]);
  cJSON_AddNumberToObject(mj, "tx", md.queued[1]);
  cJSON_AddNumberToObject(mj, "tx_dropped", md.dropped[1]);
  cJSON_AddNumberToObject(mj, "events", md.queued[2]);
  cJSON_AddNumberToObject(mj, "events_dropped", md.dropped[2]);
  cJSON_AddNumberToObject(mj, "other_dropped", md.other_dropped);
  cJSON_AddNumberToObject(mj, "task_state", md.task_state);
  cJSON_AddNumberToObject(mj, "stack_free", md.stack_free);
  cJSON_AddBoolToObject(mj, "sta_ready", md.sta_ready);
  cJSON_AddBoolToObject(mj, "sta_off", md.sta_off);
  cJSON *pcbs = cJSON_AddArrayToObject(mj, "pcb");
  for (int i = 0; i < 2; i++) {
    cJSON *pj = cJSON_CreateObject();
    cJSON_AddNumberToObject(pj, "state", md.pcb[i]);
    if (md.next_tx_ms[i] != INT32_MIN) {
      cJSON_AddNumberToObject(pj, "next_tx_ms", md.next_tx_ms[i]);
    }
    cJSON_AddItemToArray(pcbs, pj);
  }
  cJSON_AddNumberToObject(mj, "timer_ticks", md.timer_ticks);

  // WiFi link diagnostics (only meaningful when associated as STA)
  if (wifi_connected) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      char ssid_buf[33];
      size_t slen = strnlen((const char *)ap.ssid, sizeof(ap.ssid));
      if (slen > sizeof(ssid_buf) - 1) {
        slen = sizeof(ssid_buf) - 1;
      }
      memcpy(ssid_buf, ap.ssid, slen);
      ssid_buf[slen] = '\0';
      char bssid_buf[18];
      snprintf(bssid_buf, sizeof(bssid_buf), "%02x:%02x:%02x:%02x:%02x:%02x",
               ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4],
               ap.bssid[5]);
      const char *phy = "?";
      if (ap.phy_11n) {
        phy = "11n";
      } else if (ap.phy_11g) {
        phy = "11g";
      } else if (ap.phy_11b) {
        phy = "11b";
      } else if (ap.phy_lr) {
        phy = "LR";
      }
      cJSON_AddStringToObject(info, "wifi_ssid", ssid_buf);
      cJSON_AddStringToObject(info, "wifi_bssid", bssid_buf);
      cJSON_AddNumberToObject(info, "wifi_rssi", ap.rssi);
      cJSON_AddNumberToObject(info, "wifi_channel", ap.primary);
      cJSON_AddStringToObject(info, "wifi_phy", phy);
    }
  }
  const esp_app_desc_t *app_desc = esp_app_get_description();
  cJSON_AddStringToObject(info, "firmware_version", app_desc->version);
  cJSON_AddStringToObject(info, "reset_reason",
                          reset_reason_str(esp_reset_reason()));
  const int64_t uptime_s = esp_timer_get_time() / 1000000;
  cJSON_AddNumberToObject(info, "uptime_s", (double)uptime_s);
  cJSON_AddBoolToObject(info, "eq_supported", true);
#ifdef CONFIG_SENDSPIN_ENABLE
  cJSON_AddBoolToObject(info, "sendspin_supported", true);
  cJSON_AddBoolToObject(info, "sendspin_enabled",
                        settings_sendspin_enabled_configured());
  cJSON_AddBoolToObject(info, "sendspin_active", settings_sendspin_enabled());
  /* The two secrets a server needs to adopt this device: the PIN an operator
   * types into a pairing prompt, and the token a server enrols itself with.
   * Anyone who can read either can pair, so they ride on the same
   * authentication as the rest of this API.  Both read empty while Sendspin
   * is switched off, because no identity has been derived. */
  cJSON_AddStringToObject(info, "sendspin_pairing_token",
                          sendspin_pairing_token());
  cJSON_AddStringToObject(info, "sendspin_pairing_pin", sendspin_pairing_pin());
  cJSON_AddNumberToObject(info, "sendspin_paired", sendspin_paired_count());
#else
  cJSON_AddBoolToObject(info, "sendspin_supported", false);
#endif

  cJSON_AddItemToObject(json, "info", info);
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  return ESP_OK;
}

// The name the services were started with; a saved name differs until the
// next boot.
static char s_boot_name[65];

static const char *source_name(playback_source_t source) {
  switch (source) {
  case PLAYBACK_SOURCE_AIRPLAY:
    return "airplay";
  case PLAYBACK_SOURCE_BLUETOOTH:
    return "bluetooth";
  case PLAYBACK_SOURCE_SENDSPIN:
    return "sendspin";
  default:
    return "";
  }
}

/* Everything the status strip at the top of each page shows, in one request,
 * so a page polls one endpoint: the link, what is playing, the volume, and
 * the saved settings that wait for a restart. */
static esp_err_t status_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();

  char name[65] = {0};
  settings_get_device_name(name, sizeof(name));
  cJSON_AddStringToObject(json, "name", name);

  char ip_str[16] = {0};
  const char *link = "none";
  if (ethernet_is_connected()) {
    link = "ethernet";
    ethernet_get_ip_str(ip_str, sizeof(ip_str));
  } else if (wifi_is_connected()) {
    link = "wifi";
    wifi_get_ip_str(ip_str, sizeof(ip_str));
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      cJSON_AddNumberToObject(json, "rssi", ap.rssi);
    }
  }
  cJSON_AddStringToObject(json, "link", link);
  cJSON_AddStringToObject(json, "ip", ip_str);

  const playback_source_t source = playback_events_active_source();
  cJSON_AddStringToObject(json, "source", source_name(source));
  cJSON_AddStringToObject(json, "state",
                          source == PLAYBACK_SOURCE_NONE  ? "idle"
                          : playback_events_any_playing() ? "playing"
                                                          : "connected");
  playback_metadata_t meta;
  if (playback_events_get_metadata(&meta)) {
    cJSON_AddStringToObject(json, "title", meta.title);
    cJSON_AddStringToObject(json, "artist", meta.artist);
    cJSON_AddStringToObject(json, "album", meta.album);
  }

  float db = -15.0f;
  settings_get_volume(&db);
  cJSON_AddNumberToObject(json, "volume_db", db);
  cJSON_AddNumberToObject(json, "volume_min", VOLUME_UI_MIN_DB);
  cJSON_AddNumberToObject(json, "volume_max", VOLUME_UI_MAX_DB);
  cJSON_AddBoolToObject(json, "muted", playback_control_is_muted());

  int battery_percent = 0;
  bool charging = false;
  if (board_battery_read(&battery_percent, &charging)) {
    cJSON *battery = cJSON_AddObjectToObject(json, "battery");
    cJSON_AddNumberToObject(battery, "percent", battery_percent);
    cJSON_AddBoolToObject(battery, "charging", charging);
    cJSON_AddNumberToObject(battery, "mv", board_battery_millivolts());
  }

  cJSON *restart = cJSON_AddArrayToObject(json, "restart");
  if (s_boot_name[0] && strcmp(name, s_boot_name) != 0) {
    cJSON_AddItemToArray(restart, cJSON_CreateString("Device name"));
  }
  if (settings_airplay_v1_configured() != settings_airplay_v1()) {
    cJSON_AddItemToArray(restart, cJSON_CreateString("AirPlay mode"));
  }
#ifdef CONFIG_SENDSPIN_ENABLE
  if (settings_sendspin_enabled_configured() != settings_sendspin_enabled()) {
    cJSON_AddItemToArray(restart, cJSON_CreateString("Sendspin"));
  }
#endif
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_PrintUnformatted(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t system_restart_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  ESP_LOGI(TAG, "Restart requested via web interface");
  vTaskDelay(pdMS_TO_TICKS(500));
  board_restart();

  return ESP_OK;
}

#ifdef CONFIG_SENDSPIN_ENABLE
static esp_err_t sendspin_mode_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "enabled",
                        settings_sendspin_enabled_configured());
  cJSON_AddBoolToObject(json, "restart_required",
                        settings_sendspin_enabled_configured() !=
                            settings_sendspin_enabled());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t sendspin_mode_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 128);
  if (!content) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "enabled");
  if (!val || !cJSON_IsBool(val)) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Expected {\"enabled\": bool}");
  } else {
    const bool enabled = cJSON_IsTrue(val);
    esp_err_t err = settings_set_sendspin_enabled(enabled);
    cJSON_AddBoolToObject(response, "success", err == ESP_OK);
    if (err != ESP_OK) {
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    } else {
      cJSON_AddBoolToObject(response, "restart_required",
                            enabled != settings_sendspin_enabled());
    }
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

static esp_err_t sendspin_unpair_handler(httpd_req_t *req) {
  bool force = false;
  char qbuf[64];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
    char val[8];
    if (httpd_query_key_value(qbuf, "force", val, sizeof(val)) == ESP_OK) {
      force = strcmp(val, "1") == 0 || strcmp(val, "true") == 0;
    }
  }

  /* Forgetting only this side leaves the server offering a PSK the board can
   * no longer resolve, and that handshake fails silently at both ends.  While
   * a server is connected it can be unpaired from its own UI, which prunes
   * both records, so send the operator there rather than into the deadlock. */
  if (!force && sendspin_paired_count() > 0 && sendspin_server_connected()) {
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(
        req,
        "{\"success\":false,\"error\":\"a server is connected; unpair from the "
        "server so both sides forget, or repeat with ?force=1\"}");
    return ESP_OK;
  }

  const esp_err_t err = sendspin_forget_pairings();
  if (err == ESP_ERR_INVALID_STATE) {
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(
        req, "{\"success\":false,\"error\":\"Sendspin is not running\"}");
    return ESP_OK;
  }
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        esp_err_to_name(err));
    return ESP_FAIL;
  }

  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);
  cJSON_AddNumberToObject(json, "sendspin_paired", sendspin_paired_count());

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  ESP_LOGI(TAG, "Sendspin pairings cleared via web interface");
  return ESP_OK;
}

static esp_err_t sendspin_reset_identity_handler(httpd_req_t *req) {
  const esp_err_t err = sendspin_reset_identity();
  if (err == ESP_ERR_INVALID_STATE) {
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(
        req, "{\"success\":false,\"error\":\"Sendspin is not running\"}");
    return ESP_OK;
  }
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        esp_err_to_name(err));
    return ESP_FAIL;
  }

  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);
  cJSON_AddStringToObject(json, "sendspin_pairing_token",
                          sendspin_pairing_token());
  cJSON_AddNumberToObject(json, "sendspin_paired", sendspin_paired_count());

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  ESP_LOGI(TAG, "Sendspin identity reset via web interface");
  return ESP_OK;
}
#endif

/* ================================================================== */
/*  Biquad chains  (the software EQ)                                   */
/* ================================================================== */

/* ---------- Parametric biquad chains ---------- */

/* The /bq page drives the software EQ through these wrappers. The page and
 * its JSON allow more than one amplifier; the badge has one. */

#define EQB_CHANNELS    AUDIO_EQ_CHANNELS
#define EQB_SLOTS       AUDIO_EQ_SLOTS
#define EQB_GAIN_MIN_DB AUDIO_EQ_TRIM_MIN_DB
#define EQB_GAIN_MAX_DB AUDIO_EQ_TRIM_MAX_DB
#define EQB_MIX_COUNT   4
#define EQB_MIX_STEREO  0

/* The page's input routings, in its order, as output channel modes: the
 * software path already has that mixer, so both controls share it. */
static const audio_channel_mode_t eqb_mix_modes[EQB_MIX_COUNT] = {
    AUDIO_CHANNEL_STEREO,
    AUDIO_CHANNEL_MONO,
    AUDIO_CHANNEL_LEFT,
    AUDIO_CHANNEL_RIGHT,
};

static int eqb_devices(void) {
  return 1;
}
static const char *eqb_role(int dev) {
  (void)dev;
  return "stereo";
}
static bool eqb_pbtl(int dev) {
  (void)dev;
  return false;
}
static uint32_t eqb_rate(int dev) {
  (void)dev;
  return audio_eq_get_rate();
}
static bool eqb_get_ganged(int dev) {
  (void)dev;
  return audio_eq_get_ganged();
}
static void eqb_set_ganged(int dev, bool ganged) {
  (void)dev;
  audio_eq_set_ganged(ganged);
}
static bool eqb_get_chain(int dev, int ch, bq_t out[EQB_SLOTS]) {
  (void)dev;
  return audio_eq_get_chain(ch, out);
}
static esp_err_t eqb_set_chain(int dev, int ch, const bq_t in[EQB_SLOTS]) {
  (void)dev;
  return audio_eq_set_chain(ch, in);
}
static bool eqb_check(const bq_t *bq, const char **why) {
  return bq_validate(bq, why);
}
static esp_err_t eqb_commit(void) {
  return audio_eq_commit();
}
static esp_err_t eqb_revert(void) {
  return audio_eq_revert();
}
static float eqb_get_gain(int dev, int ch) {
  (void)dev;
  return audio_eq_get_trim_db(ch);
}
static void eqb_set_gain(int dev, int ch, float db) {
  (void)dev;
  audio_eq_set_trim_db(ch, db);
}
static bool eqb_get_mute(int dev, int ch) {
  (void)dev;
  return audio_eq_get_mute(ch);
}
static void eqb_set_mute(int dev, int ch, bool mute) {
  (void)dev;
  audio_eq_set_mute(ch, mute);
}
static int eqb_get_mix(int dev) {
  (void)dev;
  audio_channel_mode_t mode = audio_output_get_channel_mode();
  for (int m = 0; m < EQB_MIX_COUNT; m++) {
    if (eqb_mix_modes[m] == mode) {
      return m;
    }
  }
  return 0;
}
static void eqb_set_mix(int dev, int mix) {
  (void)dev;
  audio_output_set_channel_mode(eqb_mix_modes[mix]);
}
static bool eqb_can_route(int dev) {
  (void)dev;
  return true;
}

/* Enough for 15 filters worth of JSON with room for whitespace. */
#define BQ_POST_MAX 6144

static esp_err_t bq_page_handler(httpd_req_t *req) {
  return serve_www_file(req, "bq.html", "text/html");
}

static cJSON *bq_to_json(const bq_t *bq) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "type", bq->type);
  cJSON_AddNumberToObject(o, "sub", bq->sub);
  cJSON_AddNumberToObject(o, "freq", bq->freq_hz);
  cJSON_AddNumberToObject(o, "q", bq->q);
  cJSON_AddNumberToObject(o, "bw", bq->bandwidth_hz);
  cJSON_AddNumberToObject(o, "gain", bq->gain_db);
  cJSON_AddNumberToObject(o, "ripple", bq->ripple_db);
  cJSON_AddBoolToObject(o, "invert", bq->invert != 0);
  if (bq->type == BQ_CUSTOM) {
    cJSON *c = cJSON_AddArrayToObject(o, "coeff");
    for (int i = 0; i < 5; i++) {
      cJSON_AddItemToArray(c, cJSON_CreateNumber(bq->coeff[i]));
    }
  }
  return o;
}

/* Missing members keep their default, so the page can send a sparse filter.
 * The values themselves are checked by the driver, which owns the limits. */
static bool bq_from_json(const cJSON *o, bq_t *out) {
  if (!cJSON_IsObject(o)) {
    return false;
  }
  bq_init_bypass(out);

  const cJSON *v = cJSON_GetObjectItem(o, "type");
  if (!json_int_in_range(v, 0, BQ_TYPE_COUNT - 1)) {
    return false;
  }
  out->type = (uint8_t)v->valueint;

  v = cJSON_GetObjectItem(o, "sub");
  if (v) {
    if (!json_int_in_range(v, 0, BQ_SUB_COUNT - 1)) {
      return false;
    }
    out->sub = (uint8_t)v->valueint;
  }

  v = cJSON_GetObjectItem(o, "invert");
  if (v) {
    if (!cJSON_IsBool(v)) {
      return false;
    }
    out->invert = cJSON_IsTrue(v) ? 1 : 0;
  }

  static const struct {
    const char *key;
    size_t offset;
  } floats[] = {
      {"freq", offsetof(bq_t, freq_hz)},     {"q", offsetof(bq_t, q)},
      {"bw", offsetof(bq_t, bandwidth_hz)},  {"gain", offsetof(bq_t, gain_db)},
      {"ripple", offsetof(bq_t, ripple_db)},
  };
  for (size_t i = 0; i < sizeof(floats) / sizeof(floats[0]); i++) {
    v = cJSON_GetObjectItem(o, floats[i].key);
    if (!v) {
      continue;
    }
    if (!cJSON_IsNumber(v)) {
      return false;
    }
    *(float *)((char *)out + floats[i].offset) = (float)v->valuedouble;
  }

  const cJSON *c = cJSON_GetObjectItem(o, "coeff");
  if (c) {
    if (!cJSON_IsArray(c) || cJSON_GetArraySize(c) != 5) {
      return false;
    }
    for (int i = 0; i < 5; i++) {
      const cJSON *n = cJSON_GetArrayItem(c, i);
      if (!cJSON_IsNumber(n)) {
        return false;
      }
      out->coeff[i] = (float)n->valuedouble;
    }
  }
  return true;
}

static esp_err_t bq_get_handler(httpd_req_t *req) {
  const int devices = eqb_devices();

  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);
  cJSON_AddNumberToObject(json, "devices", devices);
  cJSON_AddNumberToObject(json, "channels", EQB_CHANNELS);
  cJSON_AddNumberToObject(json, "slots", EQB_SLOTS);
  /* Retain the primary rate for clients predating per-amplifier rates. */
  cJSON_AddNumberToObject(json, "rate", eqb_rate(0));
  cJSON_AddNumberToObject(json, "gain_min", EQB_GAIN_MIN_DB);
  cJSON_AddNumberToObject(json, "gain_max", EQB_GAIN_MAX_DB);
  /* Always 0: boosts play at full level. The page takes its presence as
   * the sign of the software EQ. */
  cJSON_AddNumberToObject(json, "preamp_db", 0);

  /* Per I2S slot, so the board's rather than one amplifier's. */
  cJSON *delay = cJSON_AddObjectToObject(json, "delay");
  cJSON_AddBoolToObject(delay, "supported", true);
  cJSON_AddNumberToObject(delay, "max_us", AUDIO_DELAY_MAX_US);
  cJSON *delay_us = cJSON_AddArrayToObject(delay, "us");
  for (int c = 0; c < AUDIO_DELAY_CHANNELS; c++) {
    cJSON_AddItemToArray(delay_us,
                         cJSON_CreateNumber(audio_output_get_delay_us(c)));
  }

  cJSON *amps = cJSON_AddArrayToObject(json, "amps");
  for (int d = 0; d < devices; d++) {
    cJSON *amp = cJSON_CreateObject();
    cJSON_AddNumberToObject(amp, "index", d);
    cJSON_AddNumberToObject(amp, "rate", eqb_rate(d));
    cJSON_AddStringToObject(amp, "role", eqb_role(d));
    cJSON_AddBoolToObject(amp, "ganged", eqb_get_ganged(d));
    cJSON_AddNumberToObject(amp, "mix", eqb_get_mix(d));
    cJSON_AddBoolToObject(amp, "pbtl", eqb_pbtl(d));
    cJSON_AddBoolToObject(amp, "mix_fixed", !eqb_can_route(d));

    cJSON *gains = cJSON_AddArrayToObject(amp, "gains");
    cJSON *mutes = cJSON_AddArrayToObject(amp, "mutes");
    for (int c = 0; c < EQB_CHANNELS; c++) {
      cJSON_AddItemToArray(gains, cJSON_CreateNumber(eqb_get_gain(d, c)));
      cJSON_AddItemToArray(mutes, cJSON_CreateBool(eqb_get_mute(d, c)));
    }

    cJSON *chans = cJSON_AddArrayToObject(amp, "channels");
    for (int c = 0; c < EQB_CHANNELS; c++) {
      bq_t chain[EQB_SLOTS];
      cJSON *slots = cJSON_CreateArray();
      if (eqb_get_chain(d, c, chain)) {
        for (int i = 0; i < EQB_SLOTS; i++) {
          cJSON_AddItemToArray(slots, bq_to_json(&chain[i]));
        }
      }
      cJSON_AddItemToArray(chans, slots);
    }
    cJSON_AddItemToArray(amps, amp);
  }

  /* Unformatted: the full set already runs to several kilobytes. */
  char *json_str = cJSON_PrintUnformatted(json);
  cJSON_Delete(json);
  if (!json_str) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  return ESP_OK;
}

static esp_err_t bq_post_handler(httpd_req_t *req) {
  char *body = recv_body(req, BQ_POST_MAX);
  if (!body) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large or empty");
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(body);
  free(body);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  /* A delay holds back an I2S slot, which is the board's, so like the
   * switch above it needs no 'dev' when sent alone. Saved at once, as the
   * levels are. */
  const cJSON *dly = cJSON_GetObjectItem(json, "delay_us");
  if (dly) {
    const cJSON *oc = cJSON_GetObjectItem(json, "out");
    if (!json_int_in_range(oc, 0, AUDIO_DELAY_CHANNELS - 1) ||
        !json_int_in_range(dly, 0, AUDIO_DELAY_MAX_US)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "Bad 'out' or 'delay_us'");
      return ESP_FAIL;
    }
    if (audio_output_set_delay_us(oc->valueint, (uint32_t)dly->valueint) !=
            ESP_OK &&
        dly->valueint != 0) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                          "Could not save the delay");
      return ESP_FAIL;
    }
    if (!cJSON_GetObjectItem(json, "dev")) {
      cJSON_Delete(json);
      httpd_resp_set_type(req, "application/json");
      httpd_resp_sendstr(req, "{\"success\":true}");
      return ESP_OK;
    }
  }

  const cJSON *v = cJSON_GetObjectItem(json, "dev");
  if (!json_int_in_range(v, 0, eqb_devices() - 1)) {
    cJSON_Delete(json);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'dev'");
    return ESP_FAIL;
  }
  const int dev = v->valueint;

  /* Ganging is applied first: a ganged write only carries the left chain and
   * the driver mirrors it when programming. */
  const cJSON *g = cJSON_GetObjectItem(json, "ganged");
  if (cJSON_IsBool(g)) {
    eqb_set_ganged(dev, cJSON_IsTrue(g));
  }

  /* Level and mute are per output rather than per chain, so they ride along
   * with the chain edits instead of needing an endpoint of their own. */
  const cJSON *gain = cJSON_GetObjectItem(json, "gain");
  const cJSON *mute = cJSON_GetObjectItem(json, "mute");
  if (gain || mute) {
    const cJSON *oc = cJSON_GetObjectItem(json, "out");
    if (!json_int_in_range(oc, 0, EQB_CHANNELS - 1)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'out'");
      return ESP_FAIL;
    }
    if (gain && !cJSON_IsNumber(gain)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'gain'");
      return ESP_FAIL;
    }
    if (mute && !cJSON_IsBool(mute)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'mute'");
      return ESP_FAIL;
    }
    if (gain) {
      eqb_set_gain(dev, oc->valueint, (float)gain->valuedouble);
    }
    if (mute) {
      eqb_set_mute(dev, oc->valueint, cJSON_IsTrue(mute));
    }
  }

  const cJSON *mix = cJSON_GetObjectItem(json, "mix");
  if (mix) {
    if (!json_int_in_range(mix, 0, EQB_MIX_COUNT - 1)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'mix'");
      return ESP_FAIL;
    }
    if (mix->valueint != EQB_MIX_STEREO && !eqb_can_route(dev)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "This amplifier cannot route its inputs");
      return ESP_FAIL;
    }
    eqb_set_mix(dev, mix->valueint);
  }

  const cJSON *filters = cJSON_GetObjectItem(json, "filters");
  if (filters) {
    v = cJSON_GetObjectItem(json, "ch");
    if (!json_int_in_range(v, 0, EQB_CHANNELS - 1)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad 'ch'");
      return ESP_FAIL;
    }
    const int ch = v->valueint;

    if (!cJSON_IsArray(filters) || cJSON_GetArraySize(filters) != EQB_SLOTS) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "'filters' must hold 15 entries");
      return ESP_FAIL;
    }

    bq_t chain[EQB_SLOTS];
    for (int i = 0; i < EQB_SLOTS; i++) {
      if (!bq_from_json(cJSON_GetArrayItem(filters, i), &chain[i])) {
        cJSON_Delete(json);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad filter entry");
        return ESP_FAIL;
      }
    }

    for (int i = 0; i < EQB_SLOTS; i++) {
      const char *why = NULL;
      if (!eqb_check(&chain[i], &why)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Filter %d: %s", i + 1,
                 why ? why : "rejected");
        cJSON_Delete(json);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
        return ESP_FAIL;
      }
    }

    if (eqb_set_chain(dev, ch, chain) != ESP_OK) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Filter rejected");
      return ESP_FAIL;
    }
  }

  cJSON_Delete(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"success\":true,\"preamp_db\":0}");
  return ESP_OK;
}

/* Chain edits stay in RAM until committed: a tuning can be auditioned and
 * walked away from by rebooting. */
static esp_err_t bq_commit_handler(httpd_req_t *req) {
  if (eqb_commit() != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"success\":true}");
  return ESP_OK;
}

static esp_err_t bq_revert_handler(httpd_req_t *req) {
  if (eqb_revert() != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Revert failed");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"success\":true}");
  return ESP_OK;
}

esp_err_t web_server_start(uint16_t port) {
  if (s_server) {
    ESP_LOGW(TAG, "Web server already running");
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = port;
#ifdef CONFIG_BT_ENABLED
  // Bluedroid (A2DP) leaves fewer lwIP sockets.
  config.max_open_sockets = 2;   // BT: tighter socket budget (LWIP 12)
  config.send_wait_timeout = 10; // BT/WiFi coexistence slows TCP drain
#else
  config.max_open_sockets = 3; // Limit to save lwIP socket slots for AirPlay
#endif
  config.lru_purge_enable = true; // Reclaim stale sockets when all are in use
  // Slots are allocated up front and httpd_register_uri_handler failures are
  // unchecked, so an undercount silently drops whatever registers last, which
  // is log_stream's /ws/logs. Keep these in step with the handlers below.
  config.max_uri_handlers = 43; // 37 here + /ws/logs, plus 5 spare
#ifdef CONFIG_BOARD_TEST_HOOKS
  config.max_uri_handlers += 1; // /api/test/action
#endif
#ifdef CONFIG_SENDSPIN_ENABLE
  config.max_uri_handlers += 5; // /sendspin + mode get/post + unpair + reset
  // The Sendspin server holds its WebSocket open for as long as the speaker
  // exists, so it permanently occupies a slot that the web UI would otherwise
  // reuse.  Without this, opening the config page evicts the audio session.
  config.max_open_sockets += 2;
#endif
  config.max_uri_handlers += 5; // biquad page + get/post/commit/revert
  config.max_resp_headers = 8;
#ifdef CONFIG_SENDSPIN_OPUS
  /* libopus keeps its CELT scratch on the stack: measured peak is 11.7 KB at
   * 48 kHz stereo, on top of what serving a request already needs. */
  config.stack_size = 16384;
#else
  config.stack_size = 8192;
#endif

  if (!s_boot_name[0]) {
    settings_get_device_name(s_boot_name, sizeof(s_boot_name));
  }

  esp_err_t err = httpd_start(&s_server, &config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start web server: %s", esp_err_to_name(err));
    return err;
  }

  // Register handlers (a restarted server registers them all again)
  s_api_handler_count = 0;
  for (size_t i = 0; i < sizeof(STATIC_FILES) / sizeof(STATIC_FILES[0]); i++) {
    httpd_uri_t file_uri = {.uri = STATIC_FILES[i].uri,
                            .method = HTTP_GET,
                            .handler = static_file_handler,
                            .user_ctx = (void *)&STATIC_FILES[i]};
    register_uri(&file_uri);
  }

  httpd_uri_t favicon_uri = {
      .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler};
  register_uri(&favicon_uri);

  httpd_uri_t speedtest_ping_uri = {.uri = "/api/speedtest/ping",
                                    .method = HTTP_GET,
                                    .handler = speedtest_ping_handler};
  register_uri(&speedtest_ping_uri);

  httpd_uri_t speedtest_dl_uri = {.uri = "/api/speedtest/download",
                                  .method = HTTP_GET,
                                  .handler = speedtest_download_handler};
  register_uri(&speedtest_dl_uri);

  httpd_uri_t speedtest_ul_uri = {.uri = "/api/speedtest/upload",
                                  .method = HTTP_POST,
                                  .handler = speedtest_upload_handler};
  register_uri(&speedtest_ul_uri);

  httpd_uri_t wifi_scan_uri = {.uri = "/api/wifi/scan",
                               .method = HTTP_GET,
                               .handler = wifi_scan_handler};
  register_uri(&wifi_scan_uri);

  httpd_uri_t wifi_config_uri = {.uri = "/api/wifi/config",
                                 .method = HTTP_POST,
                                 .handler = wifi_config_handler};
  register_uri(&wifi_config_uri);

  httpd_uri_t device_name_uri = {.uri = "/api/device/name",
                                 .method = HTTP_POST,
                                 .handler = device_name_handler};
  register_uri(&device_name_uri);

  httpd_uri_t channel_mode_get_uri = {.uri = "/api/audio/channel",
                                      .method = HTTP_GET,
                                      .handler = channel_mode_get_handler};
  register_uri(&channel_mode_get_uri);

  httpd_uri_t channel_mode_post_uri = {.uri = "/api/audio/channel",
                                       .method = HTTP_POST,
                                       .handler = channel_mode_post_handler};
  register_uri(&channel_mode_post_uri);

  httpd_uri_t volume_get_uri = {.uri = "/api/audio/volume",
                                .method = HTTP_GET,
                                .handler = volume_get_handler};
  register_uri(&volume_get_uri);

  httpd_uri_t volume_post_uri = {.uri = "/api/audio/volume",
                                 .method = HTTP_POST,
                                 .handler = volume_post_handler};
  register_uri(&volume_post_uri);

  httpd_uri_t airplay_mode_get_uri = {.uri = "/api/airplay/mode",
                                      .method = HTTP_GET,
                                      .handler = airplay_mode_get_handler};
  register_uri(&airplay_mode_get_uri);

  httpd_uri_t airplay_mode_post_uri = {.uri = "/api/airplay/mode",
                                       .method = HTTP_POST,
                                       .handler = airplay_mode_post_handler};
  register_uri(&airplay_mode_post_uri);

  httpd_uri_t status_uri = {
      .uri = "/api/status", .method = HTTP_GET, .handler = status_handler};
  register_uri(&status_uri);

  httpd_uri_t system_info_uri = {.uri = "/api/system/info",
                                 .method = HTTP_GET,
                                 .handler = system_info_handler};
  register_uri(&system_info_uri);

  httpd_uri_t system_restart_uri = {.uri = "/api/system/restart",
                                    .method = HTTP_POST,
                                    .handler = system_restart_handler};
  register_uri(&system_restart_uri);

#ifdef CONFIG_SENDSPIN_ENABLE
  httpd_uri_t sendspin_mode_get_uri = {.uri = "/api/sendspin/mode",
                                       .method = HTTP_GET,
                                       .handler = sendspin_mode_get_handler};
  register_uri(&sendspin_mode_get_uri);

  httpd_uri_t sendspin_mode_post_uri = {.uri = "/api/sendspin/mode",
                                        .method = HTTP_POST,
                                        .handler = sendspin_mode_post_handler};
  register_uri(&sendspin_mode_post_uri);

  httpd_uri_t sendspin_unpair_uri = {.uri = "/api/sendspin/unpair",
                                     .method = HTTP_POST,
                                     .handler = sendspin_unpair_handler};
  register_uri(&sendspin_unpair_uri);

  httpd_uri_t sendspin_reset_identity_uri = {
      .uri = "/api/sendspin/reset-identity",
      .method = HTTP_POST,
      .handler = sendspin_reset_identity_handler};
  register_uri(&sendspin_reset_identity_uri);
#endif

  // File management API

  // Captive portal detection endpoints
  // Apple iOS/macOS
  httpd_uri_t apple_captive1 = {.uri = "/hotspot-detect.html",
                                .method = HTTP_GET,
                                .handler = captive_apple_handler};
  register_uri(&apple_captive1);

  httpd_uri_t apple_captive2 = {.uri = "/library/test/success.html",
                                .method = HTTP_GET,
                                .handler = captive_apple_handler};
  register_uri(&apple_captive2);

  // Android
  httpd_uri_t android_captive = {.uri = "/generate_204",
                                 .method = HTTP_GET,
                                 .handler = captive_android_handler};
  register_uri(&android_captive);

  // Windows
  httpd_uri_t windows_captive = {.uri = "/connecttest.txt",
                                 .method = HTTP_GET,
                                 .handler = captive_windows_handler};
  register_uri(&windows_captive);
  windows_captive.uri = "/redirect";
  register_uri(&windows_captive);

  httpd_uri_t bq_page_uri = {
      .uri = "/bq", .method = HTTP_GET, .handler = bq_page_handler};
  register_uri(&bq_page_uri);

  httpd_uri_t bq_get_uri = {
      .uri = "/api/bq", .method = HTTP_GET, .handler = bq_get_handler};
  register_uri(&bq_get_uri);

  httpd_uri_t bq_post_uri = {
      .uri = "/api/bq", .method = HTTP_POST, .handler = bq_post_handler};
  register_uri(&bq_post_uri);

  httpd_uri_t bq_commit_uri = {.uri = "/api/bq/commit",
                               .method = HTTP_POST,
                               .handler = bq_commit_handler};
  register_uri(&bq_commit_uri);

  httpd_uri_t bq_revert_uri = {.uri = "/api/bq/revert",
                               .method = HTTP_POST,
                               .handler = bq_revert_handler};
  register_uri(&bq_revert_uri);

#ifdef CONFIG_BOARD_TEST_HOOKS
  httpd_uri_t test_action_uri = {.uri = "/api/test/action",
                                 .method = HTTP_POST,
                                 .handler = test_action_handler};
  register_uri(&test_action_uri);
#endif

  log_stream_register(s_server);
#ifdef CONFIG_SENDSPIN_ENABLE
  // Returns ESP_ERR_INVALID_STATE when sendspin_init() was skipped, which is
  // the disabled case rather than a failure.
  sendspin_register(s_server);
#endif

  ESP_LOGI(TAG, "Web server started on port %d with captive portal support",
           port);
  return ESP_OK;
}

void web_server_stop(void) {
  if (s_server) {
    httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "Web server stopped");
  }
}
