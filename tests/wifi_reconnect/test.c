// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Drives the real main/network/wifi.c through the reconnects after a failed
// association: which AP it locks to next, and when it scans again.

#include <assert.h>
#include <stdarg.h>
#include <string.h>

#include "wifi.c"

// ---- the simulated driver

esp_event_base_t const WIFI_EVENT = "WIFI_EVENT";
esp_event_base_t const IP_EVENT = "IP_EVENT";

static const uint8_t AP_STRONG[6] = {0x1c, 0x61, 0xb4, 0xf6, 0x43, 0xae};
static const uint8_t AP_WEAK[6] = {0x1c, 0x61, 0xb4, 0xf6, 0x48, 0x82};

static wifi_ap_record_t s_aps[2];
static int s_ap_count;
static wifi_config_t s_sta;
static int s_connects;
static int s_scans;
static uint8_t s_connect_bssid[6];
static bool s_connect_locked;
static bool s_verbose;

static void set_aps(int count) {
  memset(s_aps, 0, sizeof(s_aps));
  memcpy(s_aps[0].bssid, AP_STRONG, 6);
  s_aps[0].rssi = -73;
  s_aps[0].primary = 1;
  memcpy(s_aps[1].bssid, AP_WEAK, 6);
  s_aps[1].rssi = -81;
  s_aps[1].primary = 11;
  s_ap_count = count;
}

const char *esp_err_to_name(esp_err_t err) {
  return err == ESP_OK ? "ESP_OK" : "error";
}

void mock_log(const char *tag, const char *format, ...) {
  if (!s_verbose) {
    return;
  }
  va_list args;
  va_start(args, format);
  printf("  %s: ", tag);
  vprintf(format, args);
  printf("\n");
  va_end(args);
}

EventGroupHandle_t xEventGroupCreate(void) {
  static int group;
  return &group;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits) {
  (void)group;
  return bits;
}
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits) {
  (void)group;
  return bits;
}
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits,
                                int clear, int all, TickType_t ticks) {
  (void)group;
  (void)clear;
  (void)all;
  (void)ticks;
  return bits;
}
// The scan-and-connect task runs to completion at once.
int xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                int prio, TaskHandle_t *handle) {
  (void)name;
  (void)stack;
  (void)prio;
  (void)handle;
  fn(arg);
  return pdPASS;
}
void vTaskDelete(TaskHandle_t task) {
  (void)task;
}
void vTaskDelay(TickType_t ticks) {
  (void)ticks;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args,
                           esp_timer_handle_t *out) {
  (void)args;
  static int timer;
  *out = &timer;
  return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t us) {
  (void)timer;
  (void)us;
  return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t timer) {
  (void)timer;
  return ESP_OK;
}

esp_err_t esp_event_loop_create_default(void) {
  return ESP_OK;
}
esp_err_t
esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                    esp_event_handler_t handler, void *arg,
                                    esp_event_handler_instance_t *instance) {
  (void)base;
  (void)id;
  (void)handler;
  (void)arg;
  (void)instance;
  return ESP_OK;
}

struct esp_netif_obj {
  int unused;
};
static struct esp_netif_obj s_netif;
esp_err_t esp_netif_init(void) {
  return ESP_OK;
}
esp_netif_t *esp_netif_create_default_wifi_sta(void) {
  return &s_netif;
}
esp_err_t esp_netif_set_hostname(esp_netif_t *netif, const char *hostname) {
  (void)netif;
  (void)hostname;
  return ESP_OK;
}
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *out) {
  (void)netif;
  memset(out, 0, sizeof(*out));
  return ESP_OK;
}

esp_err_t esp_wifi_init(const wifi_init_config_t *config) {
  (void)config;
  return ESP_OK;
}
esp_err_t esp_wifi_deinit(void) {
  return ESP_OK;
}
esp_err_t esp_wifi_start(void) {
  return ESP_OK;
}
esp_err_t esp_wifi_stop(void) {
  return ESP_OK;
}
esp_err_t esp_wifi_connect(void) {
  s_connects++;
  s_connect_locked = s_sta.sta.bssid_set;
  memcpy(s_connect_bssid, s_sta.sta.bssid, 6);
  return ESP_OK;
}
esp_err_t esp_wifi_disconnect(void) {
  return ESP_OK;
}
esp_err_t esp_wifi_set_ps(wifi_ps_type_t type) {
  (void)type;
  return ESP_OK;
}
esp_err_t esp_wifi_get_mode(wifi_mode_t *mode) {
  *mode = WIFI_MODE_STA;
  return ESP_OK;
}
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) {
  (void)mode;
  return ESP_OK;
}
esp_err_t esp_wifi_get_config(wifi_interface_t iface, wifi_config_t *conf) {
  assert(iface == WIFI_IF_STA);
  *conf = s_sta;
  return ESP_OK;
}
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *conf) {
  if (iface == WIFI_IF_STA) {
    s_sta = *conf;
  }
  return ESP_OK;
}
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block) {
  (void)config;
  assert(block);
  s_scans++;
  return ESP_OK;
}
esp_err_t esp_wifi_scan_stop(void) {
  return ESP_OK;
}
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number) {
  *number = (uint16_t)s_ap_count;
  return ESP_OK;
}
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *number,
                                       wifi_ap_record_t *records) {
  if (records) {
    memcpy(records, s_aps, sizeof(wifi_ap_record_t) * s_ap_count);
    *number = (uint16_t)s_ap_count;
  }
  return ESP_OK;
}
esp_err_t esp_wifi_clear_ap_list(void) {
  return ESP_OK;
}
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type) {
  (void)type;
  memset(mac, 0, 6);
  return ESP_OK;
}

esp_err_t settings_get_device_name(char *name, size_t len) {
  snprintf(name, len, "MCH2022 badge");
  return ESP_OK;
}
void settings_device_name_to_hostname(const char *name, char *out, size_t len) {
  snprintf(out, len, "%s", name);
}
esp_err_t settings_get_wifi_ssid(char *ssid, size_t len) {
  snprintf(ssid, len, "Francium");
  return ESP_OK;
}
esp_err_t settings_get_wifi_password(char *password, size_t len) {
  snprintf(password, len, "secret123");
  return ESP_OK;
}

esp_err_t settings_set_wifi_enabled(bool enabled) {
  (void)enabled;
  return ESP_OK;
}

bool settings_wifi_enabled(void) {
  return true;
}

// ---- helpers

static void boot(int aps) {
  s_wifi_initialized = false;
  s_sta_connected = false;
  s_bssid_set = false;
  s_rejected_set = false;
  s_unanswered = 0;
  memset(&s_sta, 0, sizeof(s_sta));
  set_aps(aps);
  wifi_init_sta();
  event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
  s_connects = 0;
  s_scans = 0;
}

static void disconnect(const uint8_t *bssid, uint16_t reason) {
  wifi_event_sta_disconnected_t ev = {.reason = reason};
  memcpy(ev.bssid, bssid, 6);
  event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &ev);
}

static void got_ip(void) {
  ip_event_got_ip_t ev = {.ip_info.ip.addr = 55};
  event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ev);
}

static void expect_connect(const char *what, const uint8_t *bssid, int scans) {
  if (s_connects != 1 || !s_connect_locked ||
      memcmp(s_connect_bssid, bssid, 6) != 0 || s_scans != scans) {
    printf("FAIL %s: %d connects, last to " MACSTR " (locked %d), %d scans; "
           "wanted " MACSTR " after %d scans\n",
           what, s_connects, MAC2STR(s_connect_bssid), s_connect_locked,
           s_scans, MAC2STR(bssid), scans);
    assert(0);
  }
  printf("ok   %s\n", what);
  s_connects = 0;
  s_scans = 0;
}

int main(int argc, char **argv) {
  s_verbose = argc > 1 && strcmp(argv[1], "-v") == 0;

  boot(2);
  assert(s_bssid_set && memcmp(s_sta.sta.bssid, AP_STRONG, 6) == 0);
  printf("ok   boot locks to the stronger AP\n");

  // The case from the badge: the strong AP's auth went unanswered once and
  // the badge ended up on the weak one at -81 dBm.
  disconnect(AP_STRONG, WIFI_REASON_AUTH_EXPIRE);
  expect_connect("an auth timeout retries the same AP", AP_STRONG, 0);

  // A second unanswered attempt in a row: give the other AP a go.
  disconnect(AP_STRONG, WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY);
  expect_connect("two timeouts in a row move to the other AP", AP_WEAK, 1);

  // An explicit refusal moves at once.
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_ASSOC_FAIL);
  expect_connect("an association refusal moves at once", AP_WEAK, 1);
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_AUTH_FAIL);
  expect_connect("an auth refusal moves at once", AP_WEAK, 1);
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_ASSOC_TOOMANY);
  expect_connect("a full AP moves at once", AP_WEAK, 1);

  // A connection in between starts the count again.
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_AUTH_EXPIRE);
  expect_connect("first timeout", AP_STRONG, 0);
  got_ip();
  disconnect(AP_STRONG, WIFI_REASON_AUTH_EXPIRE);
  expect_connect("a timeout after a connection retries the same AP", AP_STRONG,
                 0);

  // A refusal in between does not leave a half count behind.
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_AUTH_EXPIRE);
  expect_connect("timeout on the strong AP", AP_STRONG, 0);
  disconnect(AP_STRONG, WIFI_REASON_ASSOC_FAIL);
  expect_connect("then a refusal moves to the weak AP", AP_WEAK, 1);
  disconnect(AP_WEAK, WIFI_REASON_AUTH_EXPIRE);
  expect_connect("one timeout on the weak AP stays there", AP_WEAK, 0);

  // Other reasons (a lost beacon, a bad key) never pass an AP over.
  boot(2);
  disconnect(AP_STRONG, WIFI_REASON_BEACON_TIMEOUT);
  expect_connect("a beacon timeout retries the same AP", AP_STRONG, 0);
  disconnect(AP_STRONG, WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT);
  expect_connect("a handshake timeout retries the same AP", AP_STRONG, 0);

  // With a single AP there is nothing to move to.
  boot(1);
  disconnect(AP_STRONG, WIFI_REASON_ASSOC_FAIL);
  expect_connect("the only AP is tried again after a refusal", AP_STRONG, 1);

  // Bluetooth takes the station off the air: the disconnect that causes is no
  // lost network, so nothing reconnects, until Bluetooth lets go.
  boot(2);
  wifi_set_bt_streaming(true);
  disconnect(AP_STRONG, WIFI_REASON_ASSOC_LEAVE);
  assert(!s_wifi_initialized && s_connects == 0);
  printf("ok   Wi-Fi off for Bluetooth does not reconnect\n");
  wifi_set_bt_streaming(false);
  assert(s_wifi_initialized);
  printf("ok   and comes back after it\n");

  printf("all wifi reconnect tests passed\n");
  return 0;
}
