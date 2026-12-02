// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * Bluetooth A2DP Sink - receive audio from phones/tablets via Bluetooth.
 *
 * Supports SBC codec (built-in Bluedroid decoder).
 * Only available on ESP32 (original) which supports Classic Bluetooth.
 *
 * When a Bluetooth device connects, AirPlay services are disabled.
 * When it disconnects, AirPlay services are re-enabled.
 */

/**
 * Callback invoked when A2DP connection state changes.
 * @param connected true on connect, false on disconnect
 */
typedef void (*bt_a2dp_state_cb_t)(bool connected);

/**
 * Initialize and start the Bluetooth A2DP Sink.
 *
 * Sets up BT controller, Bluedroid, GAP (discoverable/connectable),
 * A2DP sink profile with SBC decoder, and AVRCP controller + target.
 *
 * @param device_name Bluetooth device name visible to phones
 * @param state_cb    Callback for connection state changes (may be NULL)
 * @return ESP_OK on success
 */
esp_err_t bt_a2dp_sink_init(const char *device_name,
                            bt_a2dp_state_cb_t state_cb);

/** Drop the connected source, if any (when Bluetooth is switched off). */
void bt_a2dp_sink_disconnect(void);

/** A paired source, as the settings menu lists it. */
typedef struct {
  uint8_t addr[6];
  char name[32]; ///< as it paired, else its address
  bool connecting;
  bool connected;
} bt_a2dp_device_t;

/**
 * The paired sources, the connected one first: up to @p max into @p out,
 * returning how many. Kept from the last time the stack was up, so the list
 * survives a suspend.
 */
int bt_a2dp_sink_devices(bt_a2dp_device_t *out, int max);

/** Unpair a source (disconnecting it first). Needs the stack up. */
esp_err_t bt_a2dp_sink_forget(const uint8_t addr[6]);

/**
 * Whether phones can find the badge to pair (saved). Off, it stays
 * connectable for the ones already paired.
 */
void bt_a2dp_sink_set_visible(bool visible);

/** The name phones see, from now on (also after a suspend). */
void bt_a2dp_sink_set_name(const char *device_name);

/**
 * Check if a Bluetooth A2DP audio session is active.
 */
bool bt_a2dp_sink_is_connected(void);

/**
 * Enable or disable Bluetooth discoverability/connectability.
 * Saves the desired state — applied immediately if BT is running,
 * or deferred until the next bt_a2dp_sink_start().
 *
 * @param discoverable true to allow new BT connections, false to block them
 */
void bt_a2dp_sink_set_discoverable(bool discoverable);

/**
 * Suspend the Bluetooth radio: disables Bluedroid and the BT controller so the
 * WiFi/BT coexistence arbiter hands all radio airtime to WiFi.  Memory is
 * retained, so bt_a2dp_sink_resume() restores BT without a reboot.  Used to
 * free the radio for WiFi while AirPlay is the active source.
 * No-op if already suspended; refuses if a BT device is currently connected.
 */
esp_err_t bt_a2dp_sink_suspend(void);

/**
 * Resume the Bluetooth radio after bt_a2dp_sink_suspend(), restoring the
 * previously saved discoverable/connectable state.  No-op if not suspended.
 */
esp_err_t bt_a2dp_sink_resume(void);

/**
 * @return true while the BT radio is suspended (see bt_a2dp_sink_suspend()).
 */
bool bt_a2dp_sink_is_suspended(void);

/**
 * AVRCP passthrough commands for hardware button control.
 * These send commands to the connected BT source device.
 */
void bt_a2dp_send_playpause(void);
void bt_a2dp_send_next(void);
void bt_a2dp_send_prev(void);
void bt_a2dp_send_volume_up(void);
void bt_a2dp_send_volume_down(void);

/**
 * With CONFIG_BT_SSP_CONFIRM_ON_DEVICE, a phone's pairing request waits for
 * the user.  True while one does, with the six-digit number both sides show.
 */
bool bt_a2dp_sink_pairing_pending(uint32_t *number);

/** Accept or refuse the pending pairing; nothing if none is pending. */
void bt_a2dp_sink_pairing_reply(bool accept);
