// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_output.h"
#include "audio_receiver.h"
#include "spiram_task.h"
#include "display.h"
#include "dns_server.h"
#include "ethernet.h"
#include "hap.h"
#include "mdns_airplay.h"
#include "nvs_flash.h"
#include "playback_control.h"
#include "playback_events.h"
#include "ptp_clock.h"
#include "rtsp_server.h"
#include "settings.h"
#include "web_server.h"
#include "log_stream.h"
#include "wifi.h"

#ifdef CONFIG_BT_A2DP_ENABLE
#include "a2dp_sink.h"
#include "bt_coex.h"
#endif

#include "audio_eq.h"

#ifdef CONFIG_SENDSPIN_ENABLE
#include "sendspin.h"
#endif

#include "iot_board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "main";

// AP mode IP address (192.168.4.1 in network byte order)
#define AP_IP_ADDR 0x0104A8C0

static bool s_airplay_started = false;
static bool s_airplay_infrastructure_ready = false;
static bool s_audio_output_ready = false;

/* Task stacks and ordinary malloc() need byte-addressable internal RAM.
 * MALLOC_CAP_INTERNAL on its own also counts the leftover IRAM that is added
 * to the heap, which is 32-bit access only, so it reports headroom no stack
 * can ever use. */
#define MAIN_DRAM_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

// DRAM is the binding constraint with Wi-Fi and the BT controller resident
// at once.  Logging it per startup stage attributes a shortage to
// the subsystem that caused it instead of to whoever allocates next.
static void log_dram(const char *stage) {
  ESP_LOGI(TAG, "DRAM after %-14s: %6lu free, %6lu largest, %6lu SPIRAM", stage,
           (unsigned long)heap_caps_get_free_size(MAIN_DRAM_CAPS),
           (unsigned long)heap_caps_get_largest_free_block(MAIN_DRAM_CAPS),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// audio_output_init() creates the I2S channel and must run exactly once.
static esp_err_t ensure_audio_output(void) {
  if (s_audio_output_ready) {
    return ESP_OK;
  }
  esp_err_t err = audio_output_init();
  if (err == ESP_OK) {
    s_audio_output_ready = true;
  }
  return err;
}

static void start_airplay_services(void) {
  if (s_airplay_started) {
    return;
  }

  ESP_LOGI(TAG, "Starting AirPlay services...");

  // One-time infrastructure init (PTP, HAP, audio receiver/output)
  if (!s_airplay_infrastructure_ready) {
    esp_err_t err = ptp_clock_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      ESP_LOGE(TAG, "Failed to init PTP clock: %s", esp_err_to_name(err));
      s_airplay_started = false;
      return;
    }

    ESP_ERROR_CHECK(hap_init());
    ESP_ERROR_CHECK(audio_receiver_init());
    ESP_ERROR_CHECK(ensure_audio_output());
    mdns_airplay_init();
    s_airplay_infrastructure_ready = true;
  }

  audio_output_start();

  ESP_ERROR_CHECK(rtsp_server_start());

  s_airplay_started = true;
  playback_control_set_source(PLAYBACK_SOURCE_AIRPLAY);
  ESP_LOGI(TAG, "AirPlay ready");
  log_dram("airplay");
}
#ifdef CONFIG_BT_A2DP_ENABLE
static void stop_airplay_services(void) {
  if (!s_airplay_started) {
    return;
  }

  ESP_LOGI(TAG, "Stopping AirPlay services...");

  rtsp_server_stop();
  audio_output_stop();

  s_airplay_started = false;
  playback_control_set_source(PLAYBACK_SOURCE_NONE);
  ESP_LOGI(TAG, "AirPlay stopped");
}
#endif

static void network_monitor_task(void *pvParameters) {
  (void)pvParameters;
  bool had_network = ethernet_is_connected() || wifi_is_connected();
  bool dns_running = !had_network;
  bool wifi_started = wifi_is_connected() || !ethernet_is_connected();
  bool had_eth = ethernet_is_connected();

  // Start captive portal DNS if no network yet
  if (dns_running) {
    dns_server_start(AP_IP_ADDR);
  }

  while (1) {
    vTaskDelay(pdMS_TO_TICKS(2000));

    bool eth_up = ethernet_is_connected();
    bool wifi_up = wifi_is_connected();
    bool has_network = eth_up || wifi_up;

    // Ethernet just came up — stop WiFi entirely
    if (eth_up && !had_eth && wifi_started) {
      ESP_LOGI(TAG, "Ethernet connected — stopping WiFi");
      wifi_stop();
      wifi_started = false;
      wifi_up = false;
    }

    // Ethernet dropped — bring up WiFi (AP + STA)
    if (!eth_up && had_eth) {
      ESP_LOGI(TAG, "Ethernet down — starting WiFi as fallback");
      wifi_init_apsta(NULL, NULL);
      wifi_started = true;
    }

    had_eth = eth_up;

    if (has_network == had_network) {
      continue;
    }

    if (has_network) {
      ESP_LOGI(TAG, "Network up (eth=%s, wifi=%s)", eth_up ? "yes" : "no",
               wifi_up ? "yes" : "no");
      // Starting AirPlay here would put its playback task back on I2S
      // underneath whoever is already driving it; each owner restarts the
      // services itself once it goes idle.
      bool output_owned = false;
#ifdef CONFIG_BT_A2DP_ENABLE
      output_owned = bt_a2dp_sink_is_connected();
#endif
      if (!output_owned) {
        start_airplay_services();
      }
      // On a reconnect the responder is already set up, and the mDNS
      // component re-enables it from the IP event. If that request was
      // dropped, the badge would stay off every sender's list.
      mdns_airplay_refresh();
      if (dns_running) {
        dns_server_stop();
        dns_running = false;
      }
    } else {
      if (!dns_running) {
        dns_server_start(AP_IP_ADDR);
        dns_running = true;
      }
    }

    had_network = has_network;
  }
}

#ifdef CONFIG_SENDSPIN_ENABLE
// Sendspin drives the same I2S channel as AirPlay through its own scheduler, so
// ownership swaps whole rather than mixing: the two run off different clocks --
// Apple's PTP domain and the Sendspin server's -- and one DMA ring cannot
// honour both.  AirPlay's services stay up throughout so a phone can always
// take the speaker back; see on_airplay_audio_active().  Called from the
// WebSocket handler when the server starts or ends a stream.
static void on_sendspin_activity(bool active) {
  if (active) {
    ESP_LOGI(TAG, "Sendspin stream started");
    playback_control_set_source(PLAYBACK_SOURCE_SENDSPIN);
    return;
  }

  ESP_LOGI(TAG, "Sendspin stream ended");
  playback_control_set_source(playback_events_active_source());
  if (s_airplay_started) {
    // The stream end stopped the playback task; AirPlay still wants it.
    audio_output_start();
  } else if (ethernet_is_connected() || wifi_is_connected()) {
    start_airplay_services();
  }
}

// AirPlay wins any contest for the output.  Telling Sendspin the output is
// gone ends the stream through the protocol, so the server knows to stop
// sending rather than being left to infer it from a dropped socket.
static void on_airplay_audio_active(bool active) {
  if (!active) {
#ifdef CONFIG_BT_A2DP_ENABLE
    if (bt_a2dp_sink_is_connected()) {
      // Bluetooth took the output and stopping the RTSP server is what ended
      // the AirPlay session, so this release is an echo of that takeover, not
      // the speaker going free.
      return;
    }
#endif
    ESP_LOGI(TAG, "AirPlay session ended — output released to Sendspin");
    sendspin_set_output_available(true);
    return;
  }

  ESP_LOGI(TAG, "AirPlay session — taking the output from Sendspin");
  // Register AirPlay as a source before Sendspin drops its own, so the
  // aggregate never falls to nothing in between: that would emit DISCONNECTED
  // and power-cycle the amplifier on every takeover.
  playback_events_emit(PLAYBACK_SOURCE_AIRPLAY, PLAYBACK_EVENT_CONNECTED, NULL);
  sendspin_set_output_available(false);
  // sendspin_player_stream_end() stops the playback task on its way out.
  audio_output_start();
  playback_control_set_source(PLAYBACK_SOURCE_AIRPLAY);
}
#endif

#ifdef CONFIG_SENDSPIN_ENABLE
// The receiver has one activity callback; everything that yields the output
// to AirPlay hears it from here.
static bool s_sendspin_running;

static void on_airplay_activity(bool active) {
#ifdef CONFIG_SENDSPIN_ENABLE
  if (s_sendspin_running) {
    on_airplay_audio_active(active);
  }
#endif
  // A session owns the controls whatever the source was left at. A Sendspin
  // stream that ended while AirPlay sat idle fell back to no source, and the
  // volume buttons then missed the session's level, which is the only one
  // that scales the samples.
  if (active && playback_control_get_source() != PLAYBACK_SOURCE_AIRPLAY) {
    playback_control_set_source(PLAYBACK_SOURCE_AIRPLAY);
  }
}
#endif

#ifdef CONFIG_BT_A2DP_ENABLE
static void on_bt_state_changed(bool connected) {
#ifdef CONFIG_SENDSPIN_ENABLE
  sendspin_set_output_available(!connected);
#endif
  if (connected) {
    ESP_LOGI(TAG, "BT connected — disabling AirPlay");
    stop_airplay_services();
    bt_coex_post(BT_COEX_EVT_BT_CONNECTED);
    playback_control_set_source(PLAYBACK_SOURCE_BLUETOOTH);
  } else {
    ESP_LOGI(TAG, "BT disconnected — re-enabling AirPlay");
    bt_coex_post(BT_COEX_EVT_BT_DISCONNECTED);
    playback_control_set_source(PLAYBACK_SOURCE_NONE);
    if (ethernet_is_connected() || wifi_is_connected()) {
      start_airplay_services();
    }
  }
}

// Bluetooth hides itself while anything else owns the output, so this reacts to
// the aggregate rather than to AirPlay alone: with Sendspin in the picture the
// edge that matters is often raised by it, and filtering on the source would
// leave the radio suspended and the device undiscoverable after it stopped.
static void on_playback_event(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)data;
  (void)user_data;
  if (bt_a2dp_sink_is_connected()) {
    return;
  }
  switch (event) {
  case PLAYBACK_EVENT_CONNECTED:
    ESP_LOGI(TAG, "Network audio session started — disabling BT");
    bt_a2dp_sink_set_discoverable(false);
    bt_coex_post(BT_COEX_EVT_AIRPLAY_CONNECTED);
    break;
  case PLAYBACK_EVENT_PLAYING:
    bt_coex_post(BT_COEX_EVT_AIRPLAY_PLAYING);
    break;
  case PLAYBACK_EVENT_PAUSED:
    // Session still active — BT stays suspended and hidden so the phone
    // reconnects to AirPlay rather than falling back to BT.
    ESP_LOGI(TAG, "Network audio paused — keeping BT suspended and hidden");
    bt_coex_post(BT_COEX_EVT_AIRPLAY_PAUSED);
    break;
  case PLAYBACK_EVENT_DISCONNECTED:
    ESP_LOGI(TAG, "Network audio ended — BT resumes after idle delay");
    bt_a2dp_sink_set_discoverable(true);
    bt_coex_post(BT_COEX_EVT_AIRPLAY_DISCONNECTED);
    break;
  default:
    break;
  }
}
#endif

#ifdef CONFIG_WIFI_IDLE_POWER_SAVE
// The radio sleeps between beacons only while no source is connected: a
// stream wants it awake, for its packets and the sender's clock.
static void on_playback_power(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)data;
  (void)user_data;
  if (event == PLAYBACK_EVENT_CONNECTED || event == PLAYBACK_EVENT_PLAYING) {
    wifi_set_idle_power_save(false);
  } else if (event == PLAYBACK_EVENT_DISCONNECTED) {
    wifi_set_idle_power_save(true);
  }
}
#endif

void app_main(void) {
  ESP_LOGW(TAG, "Boot: reset reason %d", (int)esp_reset_reason());

  // Initialize NVS
  esp_err_t ret = nvs_flash_init();
  ESP_ERROR_CHECK(ret);
  ESP_ERROR_CHECK(settings_init());
  // Ahead of the web server, which serves the tuning, and of the first
  // audio, which runs through it. Without it the audio passes through flat.
  esp_err_t eq_err = audio_eq_init();
  if (eq_err != ESP_OK) {
    ESP_LOGE(TAG, "Software EQ init failed: %s", esp_err_to_name(eq_err));
  }
  log_stream_init();
  ESP_ERROR_CHECK(playback_control_init());
  log_dram("log");

  // The RP2040 (buttons, backlight, battery) and the LCD's SPI bus
  ESP_LOGI(TAG, "Board: %s", iot_board_get_info());
  esp_err_t err = iot_board_init();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Board init failed: %s", esp_err_to_name(err));
  }

  // Pass the board-owned bus to the display so it reuses it rather than
  // creating a duplicate bus on the same pins.
  display_init(iot_board_get_handle(BOARD_SPI_DISP_ID));
  log_dram("board+display");

  // Try ethernet first
  bool eth_available = false;
  err = ethernet_init();
  if (err == ESP_OK) {
    // Wait for ethernet link + DHCP (up to 5s for link, then 10s more for DHCP)
    ESP_LOGI(TAG, "Waiting for ethernet...");
    for (int i = 0; i < 25 && !ethernet_is_link_up(); i++) {
      vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (ethernet_is_link_up() && !ethernet_is_connected()) {
      ESP_LOGI(TAG, "Ethernet link up, waiting for DHCP...");
      for (int i = 0; i < 50 && !ethernet_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
    eth_available = ethernet_is_connected();
    if (eth_available) {
      ESP_LOGI(TAG, "Ethernet connected");
    } else {
      ESP_LOGI(TAG, "Ethernet not connected (cable?), will use WiFi");
    }
  } else if (err != ESP_ERR_NOT_SUPPORTED) {
    ESP_LOGW(TAG, "Ethernet init failed: %s", esp_err_to_name(err));
  }
  log_dram("ethernet");

  // Start WiFi only if ethernet is not available, and the user has not
  // switched it off (Bluetooth only).
  if (!eth_available && !settings_wifi_enabled()) {
    ESP_LOGI(TAG, "WiFi switched off in settings");
  } else if (!eth_available) {
    wifi_init_apsta(NULL, NULL);

    // Wait for initial WiFi connection if credentials exist
    if (settings_has_wifi_credentials()) {
      if (!wifi_wait_connected(30000)) {
        ESP_LOGI(TAG, "Connect to '%s' -> http://192.168.4.1",
                 CONFIG_DEFAULT_AP_SSID);
      }
    } else {
      ESP_LOGI(TAG, "Connect to '%s' -> http://192.168.4.1",
               CONFIG_DEFAULT_AP_SSID);
    }
  } else {
    ESP_LOGI(TAG, "Ethernet connected — skipping WiFi");
  }
  log_dram("eth+wifi");

  // Start services that work on any interface
#ifdef CONFIG_SENDSPIN_ENABLE
  // Before the web server: it registers the /sendspin endpoint as it starts.
  if (settings_sendspin_enabled()) {
    esp_err_t sendspin_err = sendspin_init(on_sendspin_activity);
    if (sendspin_err != ESP_OK) {
      ESP_LOGE(TAG, "Sendspin init failed: %s", esp_err_to_name(sendspin_err));
    } else {
      s_sendspin_running = true;
    }
    log_dram("sendspin");
  } else {
    ESP_LOGI(TAG, "Sendspin disabled in settings");
  }
  audio_receiver_set_activity_callback(on_airplay_activity);
#endif
  web_server_start(80);
  task_create_spiram(network_monitor_task, "net_mon", 4096, NULL, 5, NULL,
                     NULL);
  log_dram("web server");

  if (eth_available || wifi_is_connected()) {
    start_airplay_services();
  }

#ifdef CONFIG_BT_A2DP_ENABLE
  // Initialize Bluetooth A2DP Sink
  {
    char bt_name[65];
    settings_get_device_name(bt_name, sizeof(bt_name));
    esp_err_t bt_err = bt_a2dp_sink_init(bt_name, on_bt_state_changed);
    if (bt_err != ESP_OK) {
      ESP_LOGE(TAG, "BT A2DP init failed: %s", esp_err_to_name(bt_err));
    } else {
      if (bt_coex_start() != ESP_OK) {
        ESP_LOGE(TAG, "BT coexistence task start failed");
      } else if (!settings_bt_enabled()) {
        ESP_LOGI(TAG, "Bluetooth switched off in settings");
        bt_coex_post(BT_COEX_EVT_USER_OFF);
      }
      playback_events_register(on_playback_event, NULL);
    }
  }
  log_dram("bluetooth");
#endif

#ifdef CONFIG_WIFI_IDLE_POWER_SAVE
  playback_events_register(on_playback_power, NULL);
  wifi_set_idle_power_save(!playback_events_any_connected());
#endif

  // Boot baseline: free internal DRAM once WiFi (and BT, where enabled) are
  // resident but before any stream is active.  Compare against the
  // "Buffered start" log to see the headroom available for WiFi/TCP buffers.
  log_dram("boot baseline");

  while (1) {
    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}
