// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "wifi.h"
#include "settings.h"

static const char *TAG = "wifi";

// Event group to signal WiFi connection
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

// Quick retries before backing off
#define FAST_RETRIES 5
// An attempt that never reports back is tried again after this long
#define ATTEMPT_TIMEOUT_S 60
// lwIP DHCP hostnames are limited to 31 characters plus the trailing NUL.
#define DHCP_HOSTNAME_MAX_LEN 31

static int s_retry_num = 0;
static esp_netif_t *s_sta_netif = NULL;
static bool s_wifi_initialized = false;
static bool s_sta_connected = false;
static bool s_bssid_set = false;
// The last AP that turned the association down. The next scan passes it over
// while another AP carries the same network: a mesh node can refuse a client
// (load balancing, a minimum signal level) that its neighbour accepts.
static uint8_t s_rejected_bssid[6];
static bool s_rejected_set = false;
// An AP that did not answer is not one that refused: a frame lost to a weak
// signal or a busy channel looks the same. It only counts as a refusal after
// this many such attempts in a row.
#define UNANSWERED_LIMIT 2
static uint8_t s_unanswered_bssid[6];
static int s_unanswered = 0;
static esp_timer_handle_t s_retry_timer = NULL;

static void wifi_select_best_ap(const char *ssid);
static void scan_and_connect_task(void *arg);

void wifi_set_idle_power_save(bool idle) {
#ifdef CONFIG_WIFI_IDLE_POWER_SAVE
  static int s_ps = -1;
  wifi_ps_type_t ps = idle ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
  if ((int)ps == s_ps) {
    return;
  }
  esp_err_t err = esp_wifi_set_ps(ps);
  if (err == ESP_OK) {
    s_ps = (int)ps;
    ESP_LOGI(TAG, "Power save: %s", idle ? "modem sleep" : "off");
  } else {
    ESP_LOGW(TAG, "Power save: %s", esp_err_to_name(err));
  }
#else
  (void)idle;
#endif
}

void wifi_set_bt_streaming(bool streaming) {
  static bool s_off_for_bt;
  if (streaming && s_wifi_initialized) {
    ESP_LOGI(TAG, "Wi-Fi off while Bluetooth streams");
    wifi_stop();
    s_off_for_bt = true;
  } else if (!streaming && s_off_for_bt) {
    s_off_for_bt = false;
    // Unless it was switched off (or back on) in the meantime.
    if (!s_wifi_initialized && settings_wifi_enabled()) {
      ESP_LOGI(TAG, "Wi-Fi back on after Bluetooth");
      wifi_init_sta();
    }
  }
}

void wifi_set_hostname(const char *device_name) {
  if (!s_sta_netif || !device_name) {
    return;
  }
  char hostname[DHCP_HOSTNAME_MAX_LEN + 1];
  settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));
  esp_err_t err = esp_netif_set_hostname(s_sta_netif, hostname);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set hostname '%s': %s", hostname,
             esp_err_to_name(err));
  } else {
    ESP_LOGI(TAG, "Hostname set to: %s", hostname);
  }
}

// Retries run off the disconnect event, so an attempt that never produces one
// (a best-AP scan that timed out, a connect the driver turned down) would end
// them for good. The retry timer doubles as a watchdog on each attempt.
static void watch_attempt(void) {
  esp_timer_stop(s_retry_timer);
  esp_timer_start_once(s_retry_timer, (uint64_t)ATTEMPT_TIMEOUT_S * 1000000);
}

// Reconnect to the locked AP, or scan again when that AP refused us.
static void reconnect(void) {
  watch_attempt();
  if (s_rejected_set) {
    xTaskCreate(scan_and_connect_task, "wifi_scan", 4096, NULL, 3, NULL);
  } else {
    esp_wifi_connect();
  }
}

static void retry_timer_callback(void *arg) {
  if (!s_sta_connected) {
    ESP_LOGI(TAG, "Retry timer fired, reconnecting (attempt %d)...",
             s_retry_num + 1);
    reconnect();
  }
}

static void schedule_retry(void) {
  // Exponential backoff: 5s, 10s, 20s, 30s (max)
  int delay_s = 5;
  if (s_retry_num > FAST_RETRIES) {
    int backoff_count = s_retry_num - FAST_RETRIES;
    delay_s = 5 * (1 << (backoff_count > 3 ? 3 : backoff_count));
    if (delay_s > 30) {
      delay_s = 30;
    }
  }
  ESP_LOGI(TAG, "Scheduling retry in %d seconds", delay_s);
  esp_timer_stop(s_retry_timer);
  esp_timer_start_once(s_retry_timer, (uint64_t)delay_s * 1000000);
}

static bool reason_is_refusal(uint16_t reason) {
  switch (reason) {
  case WIFI_REASON_AUTH_FAIL:     // a non-zero status in the auth response
  case WIFI_REASON_ASSOC_FAIL:    // the same in the association response
  case WIFI_REASON_ASSOC_TOOMANY: // the AP is full
    return true;
  default:
    return false;
  }
}

static bool reason_is_unanswered(uint16_t reason) {
  // The auth or association request got no response in time (the second
  // also follows a comeback request the AP never honoured).
  return reason == WIFI_REASON_AUTH_EXPIRE ||
         reason == WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY;
}

// Decide whether the AP we were locked to should be passed over next time.
static void note_failed_attempt(const uint8_t *bssid, uint16_t reason) {
  if (reason_is_refusal(reason)) {
    s_unanswered = 0;
  } else if (reason_is_unanswered(reason)) {
    if (s_unanswered == 0 ||
        memcmp(s_unanswered_bssid, bssid, sizeof(s_unanswered_bssid)) != 0) {
      memcpy(s_unanswered_bssid, bssid, sizeof(s_unanswered_bssid));
      s_unanswered = 0;
    }
    if (++s_unanswered < UNANSWERED_LIMIT) {
      return;
    }
    s_unanswered = 0;
  } else {
    return;
  }
  memcpy(s_rejected_bssid, bssid, sizeof(s_rejected_bssid));
  s_rejected_set = true;
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    // Defer scan+connect to a separate task — the blocking scan uses too
    // much stack to run inside the sys_evt event loop (2–4 KB).
    watch_attempt();
    xTaskCreate(scan_and_connect_task, "wifi_scan", 4096, NULL, 3, NULL);
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    s_sta_connected = false;
    wifi_event_sta_disconnected_t *disconnected =
        (wifi_event_sta_disconnected_t *)event_data;
    ESP_LOGI(TAG, "Disconnected from AP, reason: %d", disconnected->reason);
    if (!s_wifi_initialized) {
      return; // switched off: wifi_stop()
    }

    if (s_bssid_set) {
      note_failed_attempt(disconnected->bssid, disconnected->reason);
    }

    s_retry_num++;

    if (s_retry_num < FAST_RETRIES) {
      // Fast retries — reconnect immediately
      ESP_LOGI(TAG, "Retrying connection (%d/%d)...", s_retry_num,
               FAST_RETRIES);
      reconnect();
    } else {
      if (s_retry_num == FAST_RETRIES) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        ESP_LOGW(TAG,
                 "WiFi connection failed after %d attempts, switching to "
                 "backoff retries",
                 FAST_RETRIES);
      }
      // Delayed retries with backoff
      schedule_retry();
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    s_retry_num = 0;
    s_unanswered = 0;
    s_sta_connected = true;
    esp_timer_stop(s_retry_timer);
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

// One-shot task: scan for best AP then connect — runs outside the event loop
// to avoid overflowing the sys_evt stack.
static void scan_and_connect_task(void *arg) {
  wifi_config_t cfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK &&
      cfg.sta.ssid[0] != '\0') {
    // A 32-character name fills the field and has no terminator there.
    char ssid[sizeof(cfg.sta.ssid) + 1] = {0};
    memcpy(ssid, cfg.sta.ssid, sizeof(cfg.sta.ssid));
    wifi_select_best_ap(ssid);
  }
  esp_err_t err = esp_wifi_connect();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Connect failed: %s", esp_err_to_name(err));
  }
  vTaskDelete(NULL);
}

// Scan for the best AP matching our SSID and set its BSSID in the STA config
static void wifi_select_best_ap(const char *ssid) {
  wifi_scan_config_t scan_config = {
      .ssid = (uint8_t *)ssid,
      .bssid = NULL,
      .channel = 0,
      .show_hidden = false,
      .scan_type = WIFI_SCAN_TYPE_ACTIVE,
      .scan_time = {.active = {.min = 0,
                               .max = 0}}, // 0, 0 needed for BT co-exist
  };

  esp_err_t err = esp_wifi_scan_start(&scan_config, true);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Best-AP scan failed: %s", esp_err_to_name(err));
    // A timed-out scan keeps running and blocks the connect.
    esp_wifi_scan_stop();
    return;
  }

  uint16_t ap_count = 0;
  esp_wifi_scan_get_ap_num(&ap_count);
  if (ap_count == 0) {
    ESP_LOGW(TAG, "Best-AP scan: no APs found for SSID %s", ssid);
    esp_wifi_scan_get_ap_records(&ap_count, NULL);
    return;
  }

  wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
  bool *skip = calloc(ap_count, sizeof(bool));
  if (!ap_list || !skip) {
    free(ap_list);
    free(skip);
    esp_wifi_scan_get_ap_records(&ap_count, NULL);
    return;
  }

  // The list can come back shorter than counted, even empty; then there is no
  // AP to lock to and the connect goes ahead unlocked.
  if (esp_wifi_scan_get_ap_records(&ap_count, ap_list) != ESP_OK ||
      ap_count == 0) {
    esp_wifi_clear_ap_list();
    free(ap_list);
    free(skip);
    return;
  }

  // Pass over the AP that refused us, unless it is the only one.
  int usable = 0;
  for (int i = 0; i < ap_count; i++) {
    skip[i] =
        s_rejected_set && memcmp(ap_list[i].bssid, s_rejected_bssid, 6) == 0;
    usable += skip[i] ? 0 : 1;
  }
  if (usable == 0) {
    memset(skip, 0, ap_count * sizeof(bool));
  } else if (usable < ap_count) {
    ESP_LOGI(TAG, "Skipping " MACSTR ", which refused the association",
             MAC2STR(s_rejected_bssid));
  }
  s_rejected_set = false;

  // Find AP with strongest signal
  int best_idx = -1;
  for (int i = 0; i < ap_count; i++) {
    if (!skip[i] &&
        (best_idx < 0 || ap_list[i].rssi > ap_list[best_idx].rssi)) {
      best_idx = i;
    }
  }

  if (best_idx < 0) {
    free(ap_list);
    free(skip);
    return;
  }

  ESP_LOGI(TAG, "Found %d APs for SSID '%s', best: " MACSTR " (rssi=%d, ch=%d)",
           ap_count, ssid, MAC2STR(ap_list[best_idx].bssid),
           ap_list[best_idx].rssi, ap_list[best_idx].primary);

  for (int i = 0; i < ap_count; i++) {
    if (i != best_idx) {
      ESP_LOGI(TAG, "  Other AP: " MACSTR " (rssi=%d, ch=%d)",
               MAC2STR(ap_list[i].bssid), ap_list[i].rssi, ap_list[i].primary);
    }
  }

  // Set BSSID in the STA config to lock to the best AP
  wifi_config_t sta_cfg;
  esp_wifi_get_config(WIFI_IF_STA, &sta_cfg);
  memcpy(sta_cfg.sta.bssid, ap_list[best_idx].bssid, 6);
  sta_cfg.sta.bssid_set = true;
  esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
  s_bssid_set = true;

  free(ap_list);
  free(skip);
}

static void wifi_init_base(void) {
  if (s_wifi_initialized) {
    return;
  }

  // The driver comes and goes (switched off, or for Bluetooth); what is
  // registered with the system stays, once.
  static bool s_registered;
  if (!s_registered) {
    s_registered = true;
    s_wifi_event_group = xEventGroupCreate();

    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
      ESP_ERROR_CHECK(ret);
    }

    // Create event loop if it doesn't exist
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
      ESP_ERROR_CHECK(ret);
    }

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &instance_got_ip));

    // Create one-shot retry timer (no background task needed)
    const esp_timer_create_args_t timer_args = {
        .callback = retry_timer_callback,
        .name = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_retry_timer));
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

  s_wifi_initialized = true;
}

void wifi_init_sta(void) {
  char ssid[33] = {0};
  char password[65] = {0};
  if (settings_get_wifi_ssid(ssid, sizeof(ssid)) != ESP_OK || ssid[0] == '\0') {
    ESP_LOGI(TAG, "No network: set one up in the badge launcher");
    return;
  }
  (void)settings_get_wifi_password(password, sizeof(password));

  wifi_init_base();
  if (!s_sta_netif) {
    s_sta_netif = esp_netif_create_default_wifi_sta();
    char dev_name[65];
    settings_get_device_name(dev_name, sizeof(dev_name));
    wifi_set_hostname(dev_name);
  }

  wifi_config_t sta_config = {0};
  // The driver takes a full field as it is, with no terminator: a
  // 32-character name and a 64-character key are both valid, and a copy that
  // kept room for a terminator cut the last character off each.
  memcpy(sta_config.sta.ssid, ssid, strnlen(ssid, sizeof(sta_config.sta.ssid)));
  memcpy(sta_config.sta.password, password,
         strnlen(password, sizeof(sta_config.sta.password)));
  sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

  s_retry_num = 0;

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_LOGI(TAG, "Connecting to WiFi: %s", ssid);
}

bool wifi_wait_connected(uint32_t timeout_ms) {
  if (!s_wifi_event_group) {
    return false;
  }

  TickType_t timeout_ticks =
      timeout_ms > 0 ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
  EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                         WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                         pdFALSE, pdFALSE, timeout_ticks);

  if (bits & WIFI_CONNECTED_BIT) {
    return true;
  }
  if (bits & WIFI_FAIL_BIT) {
    ESP_LOGE(TAG, "Failed to connect to WiFi");
  }
  return false;
}

void wifi_get_mac_str(char *mac_str, size_t len) {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(mac_str, len, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
}

bool wifi_is_connected(void) {
  return s_sta_connected;
}

esp_err_t wifi_get_ip_str(char *ip_str, size_t len) {
  if (!s_sta_netif || !ip_str || len == 0) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_netif_ip_info_t ip_info;
  esp_err_t err = esp_netif_get_ip_info(s_sta_netif, &ip_info);
  if (err == ESP_OK) {
    snprintf(ip_str, len, IPSTR, IP2STR(&ip_info.ip));
  }
  return err;
}

void wifi_stop(void) {
  if (s_wifi_initialized) {
    // First, so the disconnect this causes is not taken for a lost network.
    s_wifi_initialized = false;
    esp_timer_stop(s_retry_timer);
    esp_wifi_stop();
    esp_wifi_deinit();
    s_sta_connected = false;
    s_retry_num = 0;
    if (s_wifi_event_group) {
      xEventGroupClearBits(s_wifi_event_group,
                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    }
  }
}

void wifi_set_enabled(bool enabled) {
  settings_set_wifi_enabled(enabled);
  if (enabled && !s_wifi_initialized) {
    ESP_LOGI(TAG, "Wi-Fi on");
    wifi_init_sta();
  } else if (!enabled && s_wifi_initialized) {
    ESP_LOGI(TAG, "Wi-Fi off");
    wifi_stop();
  }
}
