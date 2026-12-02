// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialize mDNS and advertise AirPlay 2 services
 *
 * This publishes:
 * - _airplay._tcp service (AirPlay 2)
 * - _raop._tcp service (Remote Audio Output Protocol)
 *
 * With all required TXT records for iOS to recognize the device
 */
void mdns_airplay_init(void);

/**
 * Bring the responder up again on the interfaces that have an address and
 * announce. For a reconnect: the mDNS component does this itself from the
 * IP event, but drops the request when its queue is full. Restarts probing
 * when the interface was already up, which is harmless.
 */
void mdns_airplay_refresh(void);

/**
 * Advertise the device name from settings now: the host name and the
 * _airplay and _raop instance names, so senders list the new name without
 * a restart.
 */
void mdns_airplay_rename(void);

typedef struct {
  uint32_t queued[3];  ///< accepted: received packets, sends, system events
  uint32_t dropped[3]; ///< the same, dropped on a full queue
  uint32_t other_dropped;
  int task_state;      ///< eTaskState of the "mdns" task, -1 when not found
  uint32_t stack_free; ///< its stack high-water mark, bytes
  bool sta_ready;      ///< the Wi-Fi interface has an IPv4 pcb
  bool sta_off;        ///< and its responder state is off
  // Per protocol (IPv4, IPv6) of the Wi-Fi interface: 0 off, 1 probing,
  // 2 probing with no probe running, 3 announcing or answering.
  int pcb[2];
  int32_t next_tx_ms[2]; ///< until its next scheduled send, INT32_MIN: none
  uint32_t timer_ticks;  ///< service timer runs, 10 a second when healthy
} mdns_airplay_diag_t;

/**
 * What the mDNS component is doing, for /api/system/info.
 */
void mdns_airplay_diag(mdns_airplay_diag_t *out);
