// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "rtsp_remote.h"

#include <stdio.h>
#include <stdlib.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "plist.h"
#include "rtsp_crypto.h"

static const char *TAG = "rtsp_remote";

#define COMMAND_PLIST_MAX 1024
#define GROUP_UUID_MAX    64
#define UUID_STRING_LEN   37

// A send that cannot finish in this time gives the channel up: half a frame
// on the wire leaves the encrypted stream unusable anyway.
#define SEND_TIMEOUT_S 2
// One command at a time. Until the sender confirms the last one (or this much
// time passes), further presses are dropped rather than queued: queued play/
// pause toggles arrive together and cancel each other out.
#define REPLY_WAIT_US (3LL * 1000 * 1000)

static SemaphoreHandle_t s_lock = NULL;
static int s_socket = -1;
static bool s_keys_ready = false;
static uint8_t s_encrypt_key[HAP_CHACHA20_KEY_SIZE];
static uint8_t s_decrypt_key[HAP_CHACHA20_KEY_SIZE];
static uint64_t s_encrypt_nonce = 0;
static uint64_t s_decrypt_nonce = 0;
static char s_group_uuid[GROUP_UUID_MAX];
static bool s_awaiting_reply = false;
static int64_t s_sent_at_us = 0;

// Only the event port task reads, so the receive buffer can be static.
static uint8_t s_rx[RTSP_ENCRYPTED_BLOCK_MAX + 1];

static void random_uuid(char out[UUID_STRING_LEN]) {
  uint8_t b[16];
  esp_fill_random(b, sizeof(b));
  b[6] = (b[6] & 0x0F) | 0x40; // version 4
  b[8] = (b[8] & 0x3F) | 0x80; // RFC 4122 variant
  snprintf(out, UUID_STRING_LEN,
           "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-"
           "%02X%02X%02X%02X%02X%02X",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
           b[11], b[12], b[13], b[14], b[15]);
}

void rtsp_remote_prepare(const hap_session_t *session, const char *group_uuid) {
  if (s_lock == NULL) {
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
      return;
    }
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_keys_ready = session != NULL && session->session_established;
  if (s_keys_ready) {
    memcpy(s_encrypt_key, session->event_encrypt_key, sizeof(s_encrypt_key));
    memcpy(s_decrypt_key, session->event_decrypt_key, sizeof(s_decrypt_key));
  }
  snprintf(s_group_uuid, sizeof(s_group_uuid), "%s",
           group_uuid ? group_uuid : "");
  xSemaphoreGive(s_lock);
}

void rtsp_remote_attach(int socket) {
  if (s_lock == NULL) {
    return;
  }
  // Commands are tiny and must not wait for Nagle, and a sender that stops
  // reading must not hold the caller (a button task) in send() for good.
  int nodelay = 1;
  setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  struct timeval tv = {.tv_sec = SEND_TIMEOUT_S, .tv_usec = 0};
  setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_socket = socket;
  s_encrypt_nonce = 0;
  s_decrypt_nonce = 0;
  s_awaiting_reply = false;
  ESP_LOGI(TAG, "Event channel open (group %s, keys %s)",
           s_group_uuid[0] ? s_group_uuid : "missing",
           s_keys_ready ? "ready" : "missing");
  xSemaphoreGive(s_lock);
}

void rtsp_remote_detach(void) {
  if (s_lock == NULL) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_socket >= 0) {
    ESP_LOGI(TAG, "Event channel closed");
  }
  s_socket = -1;
  xSemaphoreGive(s_lock);
}

int rtsp_remote_receive(int socket) {
  if (s_lock == NULL || !s_keys_ready) {
    // Nothing to decrypt with: drain the connection, watch for its close.
    return (int)recv(socket, s_rx, sizeof(s_rx), 0) > 0 ? 0 : -1;
  }
  // The decrypt counter is only touched here, on the event port task.
  int len = rtsp_crypto_read_block_with(socket, s_decrypt_key, &s_decrypt_nonce,
                                        s_rx, sizeof(s_rx) - 1);
  if (len < 0) {
    return -1;
  }
  s_awaiting_reply = false;
  s_rx[len] = '\0';
  char *eol = strpbrk((char *)s_rx, "\r\n");
  if (eol) {
    *eol = '\0';
  }
  if (strncmp((char *)s_rx, "RTSP/1.0 2", 10) == 0) {
    ESP_LOGI(TAG, "Sender replied: %s", (char *)s_rx);
  } else {
    ESP_LOGW(TAG, "Sender replied: %s", (char *)s_rx);
  }
  return 0;
}

bool rtsp_remote_available(void) {
  return s_lock != NULL && s_socket >= 0 && s_keys_ready &&
         s_group_uuid[0] != '\0';
}

esp_err_t rtsp_remote_send(rtsp_remote_command_t command) {
  if (!rtsp_remote_available()) {
    return ESP_ERR_INVALID_STATE;
  }

  static const char header_fmt[] =
      "POST /command RTSP/1.0\r\n"
      "Content-Length: %u\r\n"
      "Content-Type: application/x-apple-binary-plist\r\n\r\n";
  const size_t header_max = sizeof(header_fmt) + 8;
  uint8_t *message = malloc(header_max + COMMAND_PLIST_MAX);
  if (message == NULL) {
    return ESP_ERR_NO_MEM;
  }

  char command_id[UUID_STRING_LEN];
  random_uuid(command_id);

  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_awaiting_reply && esp_timer_get_time() - s_sent_at_us < REPLY_WAIT_US) {
    xSemaphoreGive(s_lock);
    free(message);
    ESP_LOGW(TAG, "Sender has not answered the last command; dropping %d",
             (int)command);
    return ESP_ERR_NOT_FINISHED;
  }
  esp_err_t err = ESP_FAIL;
  size_t body_len = bplist_build_media_remote_command(
      message + header_max, COMMAND_PLIST_MAX, (unsigned int)command,
      command_id, s_group_uuid);
  if (body_len > 0 && s_socket >= 0) {
    int header_len = snprintf((char *)message, header_max, header_fmt,
                              (unsigned int)body_len);
    memmove(message + header_len, message + header_max, body_len);
    if (rtsp_crypto_write_frame_with(s_socket, s_encrypt_key, &s_encrypt_nonce,
                                     message,
                                     (size_t)header_len + body_len) == 0) {
      err = ESP_OK;
      s_awaiting_reply = true;
      s_sent_at_us = esp_timer_get_time();
    } else {
      // The event port task sees the shutdown, closes the socket and detaches.
      shutdown(s_socket, SHUT_RDWR);
    }
  }
  xSemaphoreGive(s_lock);
  free(message);

  if (err == ESP_OK) {
    ESP_LOGI(TAG, "Sent MediaRemote command %d to the sender", (int)command);
  } else {
    ESP_LOGW(TAG, "MediaRemote command %d not sent", (int)command);
  }
  return err;
}
