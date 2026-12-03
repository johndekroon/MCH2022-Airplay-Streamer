// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Just enough of ESP-IDF's Wi-Fi, event, timer and FreeRTOS APIs to compile
// main/network/wifi.c on the host. The driver is played by test.c.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef int esp_err_t;
#define ESP_OK                0
#define ESP_FAIL              -1
#define ESP_ERR_NO_MEM        0x101
#define ESP_ERR_INVALID_ARG   0x102
#define ESP_ERR_INVALID_STATE 0x103
const char *esp_err_to_name(esp_err_t err);
#define ESP_ERROR_CHECK(x) ((void)(x))

void mock_log(const char *tag, const char *format, ...);
#define ESP_LOGE mock_log
#define ESP_LOGW mock_log
#define ESP_LOGI mock_log
#define ESP_LOGD mock_log

#define MACSTR         "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC2STR(a)     (a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5]
#define IPSTR          "%d.%d.%d.%d"
#define IP2STR(ipaddr) 0, 0, 0, (int)((ipaddr)->addr & 0xff)

// ---- FreeRTOS

typedef uint32_t TickType_t;
typedef uint32_t EventBits_t;
typedef void *EventGroupHandle_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
#define pdFALSE           0
#define pdTRUE            1
#define pdPASS            1
#define portMAX_DELAY     0xFFFFFFFFu
#define BIT0              (1u << 0)
#define BIT1              (1u << 1)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms) / 10)
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits,
                                int clear, int all, TickType_t ticks);
int xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                int prio, TaskHandle_t *handle);
void vTaskDelete(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);

// ---- esp_timer

typedef void *esp_timer_handle_t;
typedef struct {
  void (*callback)(void *arg);
  void *arg;
  const char *name;
} esp_timer_create_args_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args,
                           esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t us);
esp_err_t esp_timer_stop(esp_timer_handle_t timer);

// ---- events

typedef const char *esp_event_base_t;
typedef void *esp_event_handler_instance_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base,
                                    int32_t id, void *data);
extern esp_event_base_t const WIFI_EVENT;
extern esp_event_base_t const IP_EVENT;
#define ESP_EVENT_ANY_ID -1
enum {
  WIFI_EVENT_STA_START = 2,
  WIFI_EVENT_STA_DISCONNECTED = 5,
  WIFI_EVENT_AP_START = 12,
};
enum { IP_EVENT_STA_GOT_IP = 0 };
esp_err_t esp_event_loop_create_default(void);
esp_err_t
esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                    esp_event_handler_t handler, void *arg,
                                    esp_event_handler_instance_t *instance);

// ---- netif

typedef struct {
  uint32_t addr;
} esp_ip4_addr_t;
typedef struct {
  esp_ip4_addr_t ip, netmask, gw;
} esp_netif_ip_info_t;
typedef struct {
  esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;
typedef struct esp_netif_obj esp_netif_t;
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_netif_t *esp_netif_create_default_wifi_ap(void);
esp_err_t esp_netif_set_hostname(esp_netif_t *netif, const char *hostname);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *out);

// ---- Wi-Fi

typedef enum {
  WIFI_MODE_NULL,
  WIFI_MODE_STA,
  WIFI_MODE_AP,
  WIFI_MODE_APSTA
} wifi_mode_t;
typedef enum { WIFI_IF_STA, WIFI_IF_AP } wifi_interface_t;
typedef enum { WIFI_PS_NONE, WIFI_PS_MIN_MODEM } wifi_ps_type_t;
typedef enum { WIFI_AUTH_OPEN, WIFI_AUTH_WPA2_PSK = 3 } wifi_auth_mode_t;
typedef enum { WIFI_SCAN_TYPE_ACTIVE, WIFI_SCAN_TYPE_PASSIVE } wifi_scan_type_t;

enum {
  WIFI_REASON_AUTH_EXPIRE = 2,
  WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY = 4,
  WIFI_REASON_ASSOC_TOOMANY = 5,
  WIFI_REASON_ASSOC_LEAVE = 8,
  WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15,
  WIFI_REASON_BEACON_TIMEOUT = 200,
  WIFI_REASON_NO_AP_FOUND = 201,
  WIFI_REASON_AUTH_FAIL = 202,
  WIFI_REASON_ASSOC_FAIL = 203,
};

typedef struct {
  uint8_t ssid[32];
  uint8_t password[64];
  bool bssid_set;
  uint8_t bssid[6];
  struct {
    wifi_auth_mode_t authmode;
  } threshold;
} wifi_sta_config_t;
typedef struct {
  uint8_t ssid[32];
  uint8_t password[64];
  uint8_t ssid_len;
  uint8_t channel;
  wifi_auth_mode_t authmode;
  uint8_t max_connection;
} wifi_ap_config_t;
typedef union {
  wifi_ap_config_t ap;
  wifi_sta_config_t sta;
} wifi_config_t;

typedef struct {
  uint8_t bssid[6];
  uint8_t ssid[33];
  uint8_t primary;
  int8_t rssi;
} wifi_ap_record_t;

typedef struct {
  uint8_t *ssid;
  uint8_t *bssid;
  uint8_t channel;
  bool show_hidden;
  wifi_scan_type_t scan_type;
  struct {
    struct {
      uint32_t min, max;
    } active;
  } scan_time;
} wifi_scan_config_t;

typedef struct {
  uint8_t ssid[32];
  uint8_t ssid_len;
  uint8_t bssid[6];
  uint16_t reason;
  int8_t rssi;
} wifi_event_sta_disconnected_t;

typedef struct {
  int unused;
} wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() {0}

esp_err_t esp_wifi_init(const wifi_init_config_t *config);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t type);
esp_err_t esp_wifi_get_mode(wifi_mode_t *mode);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_get_config(wifi_interface_t iface, wifi_config_t *conf);
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *conf);
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block);
esp_err_t esp_wifi_scan_stop(void);
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number);
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *number,
                                       wifi_ap_record_t *records);
esp_err_t esp_wifi_clear_ap_list(void);

typedef enum { ESP_MAC_WIFI_STA } esp_mac_type_t;
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type);

// ---- sdkconfig

#define CONFIG_DEFAULT_AP_SSID     "MCH2022-AirPlay"
#define CONFIG_DEFAULT_AP_PASSWORD ""

// ---- the firmware's settings

esp_err_t settings_get_device_name(char *name, size_t len);
void settings_device_name_to_hostname(const char *name, char *out, size_t len);
esp_err_t settings_get_wifi_ssid(char *ssid, size_t len);
esp_err_t settings_get_wifi_password(char *password, size_t len);
esp_err_t settings_set_wifi_enabled(bool enabled);
