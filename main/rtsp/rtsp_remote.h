// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "hap.h"

/**
 * Remote control of an AirPlay 2 sender over the event channel.
 *
 * AirPlay 2 senders (iOS, macOS) no longer offer DACP. Instead the receiver
 * posts MediaRemote commands to the sender on the encrypted event connection
 * the sender opens after SETUP, addressed to the group the sender named in
 * that SETUP. The protocol follows Shairport Sync 5.6 (remote/remote.c).
 */

// MediaRemote command numbers.
typedef enum {
  RTSP_REMOTE_PLAY = 0,
  RTSP_REMOTE_PAUSE = 1,
  RTSP_REMOTE_PLAY_PAUSE = 2,
  RTSP_REMOTE_STOP = 3,
  RTSP_REMOTE_NEXT = 4,
  RTSP_REMOTE_PREVIOUS = 5,
} rtsp_remote_command_t;

/**
 * Take the event channel keys and the sender's group for the session that
 * is being set up. Called from the session SETUP, before the sender connects.
 */
void rtsp_remote_prepare(const hap_session_t *session, const char *group_uuid);

/** The sender opened the event connection on this socket. */
void rtsp_remote_attach(int socket);

/** The event connection is gone. */
void rtsp_remote_detach(void);

/**
 * Read one message the sender wrote on the event connection (the replies to
 * our commands). Returns a negative value once the connection is closed.
 */
int rtsp_remote_receive(int socket);

/** True while commands can reach an AirPlay 2 sender. */
bool rtsp_remote_available(void);

/** Send a MediaRemote command to the sender. */
esp_err_t rtsp_remote_send(rtsp_remote_command_t command);
