// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "rtsp_crypto.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "esp_log.h"
#include "sodium.h"

static const char *TAG = "rtsp_crypto";

// Send all data. A blocking send only comes back short when its SO_SNDTIMEO
// ran out (the event channel sets one): the peer stopped reading, so give up
// rather than wait the whole timeout again for the rest, as lwIP and Linux
// would.
static int send_all(int socket, const uint8_t *data, size_t len) {
  ssize_t r = send(socket, data, len, 0);
  return r == (ssize_t)len ? 0 : -1;
}

int rtsp_crypto_read_block_with(int socket, const uint8_t *key,
                                uint64_t *nonce_counter, uint8_t *buffer,
                                size_t buffer_size) {
  // Read 2-byte length header (little-endian).  The socket has SO_RCVTIMEO
  // set for shutdown responsiveness; if it fires after a partial read we
  // must keep waiting rather than return — abandoning N consumed bytes here
  // permanently desyncs the encrypted stream framing and turns every later
  // recv into garbage interpreted as a fresh length prefix.  Cancellation
  // is handled by shutdown(SHUT_RDWR), which makes recv return a real error.
  uint8_t len_buf[2];
  size_t received = 0;
  while (received < 2) {
    ssize_t r = recv(socket, len_buf + received, 2 - received, 0);
    if (r > 0) {
      received += (size_t)r;
      continue;
    }
    if (r == 0) {
      return -1; // peer closed
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      continue;
    }
    return -1;
  }

  uint16_t block_len = (uint16_t)len_buf[0] | ((uint16_t)len_buf[1] << 8);

  if (block_len == 0 || block_len > RTSP_ENCRYPTED_BLOCK_MAX ||
      block_len > buffer_size) {
    ESP_LOGE(TAG, "Invalid encrypted block length: %d", block_len);
    return -1;
  }

  // Allocate temporary buffer for encrypted data
  size_t encrypted_len = block_len + 16; // +16 for Poly1305 tag
  uint8_t *encrypted = malloc(encrypted_len);
  if (!encrypted) {
    ESP_LOGE(TAG, "Failed to allocate encrypted buffer");
    return -1;
  }

  received = 0;
  while (received < encrypted_len) {
    ssize_t r = recv(socket, encrypted + received, encrypted_len - received, 0);
    if (r > 0) {
      received += (size_t)r;
      continue;
    }
    if (r == 0) {
      free(encrypted);
      return -1; // peer closed
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      continue;
    }
    free(encrypted);
    return -1;
  }

  // Decrypt using session keys
  uint8_t nonce[12] = {0};
  memcpy(nonce + 4, nonce_counter, 8);

  unsigned long long plaintext_len;
  if (crypto_aead_chacha20poly1305_ietf_decrypt(
          buffer, &plaintext_len, NULL, encrypted, encrypted_len, len_buf,
          sizeof(len_buf), nonce, key) != 0) {
    free(encrypted);
    ESP_LOGE(TAG, "Failed to decrypt frame");
    return -1;
  }
  free(encrypted);

  (*nonce_counter)++;

  return (int)plaintext_len;
}

int rtsp_crypto_read_block(int socket, rtsp_conn_t *conn, uint8_t *buffer,
                           size_t buffer_size) {
  if (!conn || !conn->hap_session || !conn->encrypted_mode) {
    // Expected during session teardown - not an error
    return -1;
  }
  return rtsp_crypto_read_block_with(socket, conn->hap_session->decrypt_key,
                                     &conn->hap_session->decrypt_nonce, buffer,
                                     buffer_size);
}

int rtsp_crypto_write_frame_with(int socket, const uint8_t *key,
                                 uint64_t *nonce_counter, const uint8_t *data,
                                 size_t data_len) {
  size_t offset = 0;
  while (offset < data_len) {
    uint16_t block_len = (data_len - offset) > RTSP_ENCRYPTED_BLOCK_MAX
                             ? RTSP_ENCRYPTED_BLOCK_MAX
                             : (uint16_t)(data_len - offset);

    uint8_t nonce[12] = {0};
    memcpy(nonce + 4, nonce_counter, 8);

    // Length prefix and ciphertext go out in one send: as two, the
    // ciphertext can sit behind Nagle until the peer acknowledges the prefix.
    size_t frame_len = 2 + block_len + 16; // +16 for Poly1305 tag
    uint8_t *frame = malloc(frame_len);
    if (!frame) {
      ESP_LOGE(TAG, "Failed to allocate encrypted buffer");
      return -1;
    }
    frame[0] = block_len & 0xFF;
    frame[1] = (block_len >> 8) & 0xFF;

    unsigned long long ct_len;
    crypto_aead_chacha20poly1305_ietf_encrypt(frame + 2, &ct_len, data + offset,
                                              block_len, frame, 2, NULL, nonce,
                                              key);

    if (ct_len != frame_len - 2) {
      ESP_LOGE(TAG, "Unexpected encrypted length: %llu", ct_len);
      free(frame);
      return -1;
    }

    if (send_all(socket, frame, frame_len) != 0) {
      ESP_LOGE(TAG, "Failed to send encrypted block");
      free(frame);
      return -1;
    }

    free(frame);
    (*nonce_counter)++;
    offset += block_len;
  }

  return 0;
}

int rtsp_crypto_write_frame(int socket, rtsp_conn_t *conn, const uint8_t *data,
                            size_t data_len) {
  if (!conn || !conn->hap_session || !conn->encrypted_mode) {
    // Expected during session teardown - not an error
    return -1;
  }
  return rtsp_crypto_write_frame_with(socket, conn->hap_session->encrypt_key,
                                      &conn->hap_session->encrypt_nonce, data,
                                      data_len);
}
