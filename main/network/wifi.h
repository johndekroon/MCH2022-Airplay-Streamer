// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"
#include "esp_wifi_types.h"
#include <stdbool.h>

/**
 * Start Wi-Fi as a station on the network in the settings (the launcher's,
 * imported at startup). Without one it does nothing.
 */
void wifi_init_sta(void);

/**
 * Block until WiFi is connected and has an IP address
 * @param timeout_ms Timeout in milliseconds (0 = wait forever)
 * @return true if connected, false if timeout
 */
bool wifi_wait_connected(uint32_t timeout_ms);

/**
 * Get the device MAC address as a string (XX:XX:XX:XX:XX:XX)
 */
void wifi_get_mac_str(char *mac_str, size_t len);

/**
 * Check if WiFi STA is connected
 */
bool wifi_is_connected(void);

/**
 * Get current IP address as string
 * @param ip_str Output buffer
 * @param len Buffer size
 * @return ESP_OK on success
 */
esp_err_t wifi_get_ip_str(char *ip_str, size_t len);

/**
 * Disconnect and stop WiFi
 */
void wifi_stop(void);

/**
 * Switch Wi-Fi on or off for good (saved in settings): off stops it, on
 * starts it again with the stored network. AirPlay follows the network.
 */
void wifi_set_enabled(bool enabled);

/**
 * Keep the radio awake (WIFI_PS_NONE) or let it sleep between beacons
 * (WIFI_PS_MIN_MODEM). Only acts with CONFIG_WIFI_IDLE_POWER_SAVE.
 */
void wifi_set_idle_power_save(bool idle);

/**
 * Take the station off the air while Bluetooth streams, and back on after.
 * Sharing the one radio, Wi-Fi gets it in fixed slices even when idle, and
 * the source's packets then come in clumps that the sink has to buffer for.
 * Nothing is lost: AirPlay is stopped during a Bluetooth connection anyway.
 */
void wifi_set_bt_streaming(bool streaming);

/**
 * Set the DHCP hostname from the given device name.
 * Sanitizes to a valid DNS label (lowercase, hyphens for spaces/symbols).
 * Takes effect on the next DHCP transaction.
 */
void wifi_set_hostname(const char *device_name);
