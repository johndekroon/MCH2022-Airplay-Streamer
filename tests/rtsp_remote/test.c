// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/* The receiver's side of the AirPlay 2 event channel, on the host.
 *
 * Listens on a loopback port, takes one connection (the Python runner plays
 * the sender), and runs the real rtsp_remote.c on it. Commands arrive on
 * stdin, one per line; every answer is one line on stdout:
 *   send <n>      rtsp_remote_send(n)        -> "send <esp_err_t> <ms taken>"
 *   recv          rtsp_remote_receive()      -> "recv <result>"
 *   advance <ms>  move the mock clock        -> "ok"
 *   avail         rtsp_remote_available()    -> "avail <0|1>"
 *   nodelay       TCP_NODELAY on the socket  -> "nodelay <0|1>"
 *   detach        rtsp_remote_detach()       -> "ok"
 */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "hap.h"
#include "hap_internal.h"
#include "rtsp_remote.h"

int64_t mock_time_us = 1000000;

static size_t unhex(const char *hex, uint8_t *out, size_t cap) {
  size_t n = strlen(hex) / 2;
  if (n > cap) {
    exit(2);
  }
  for (size_t i = 0; i < n; i++) {
    unsigned int byte = 0;
    if (sscanf(hex + 2 * i, "%2x", &byte) != 1) {
      exit(2);
    }
    out[i] = (uint8_t)byte;
  }
  return n;
}

static int64_t now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    return 2;
  }
  setvbuf(stdout, NULL, _IOLBF, 0);

  int listener = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t addr_len = sizeof(addr);
  if (listener < 0 || bind(listener, (struct sockaddr *)&addr, addr_len) ||
      listen(listener, 1) ||
      getsockname(listener, (struct sockaddr *)&addr, &addr_len)) {
    return 1;
  }
  printf("port %u\n", ntohs(addr.sin_port));
  int fd = accept(listener, NULL, NULL);
  if (fd < 0) {
    return 1;
  }

  // The session as transient pair-setup leaves it.
  hap_session_t session = {0};
  uint8_t secret[64];
  size_t secret_len = unhex(argv[1], secret, sizeof(secret));
  hap_derive_event_keys(&session, secret, secret_len);
  session.session_established = true;
  rtsp_remote_prepare(&session, argv[2]);
  rtsp_remote_attach(fd);

  char line[64];
  while (fgets(line, sizeof(line), stdin)) {
    int value = 0;
    if (sscanf(line, "send %d", &value) == 1) {
      int64_t start = now_ms();
      esp_err_t err = rtsp_remote_send((rtsp_remote_command_t)value);
      printf("send %d %lld\n", err, (long long)(now_ms() - start));
    } else if (strncmp(line, "recv", 4) == 0) {
      printf("recv %d\n", rtsp_remote_receive(fd));
    } else if (sscanf(line, "advance %d", &value) == 1) {
      mock_time_us += (int64_t)value * 1000;
      printf("ok\n");
    } else if (strncmp(line, "avail", 5) == 0) {
      printf("avail %d\n", rtsp_remote_available() ? 1 : 0);
    } else if (strncmp(line, "nodelay", 7) == 0) {
      int on = 0;
      socklen_t len = sizeof(on);
      getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, &len);
      printf("nodelay %d\n", on ? 1 : 0);
    } else if (strncmp(line, "detach", 6) == 0) {
      rtsp_remote_detach();
      printf("ok\n");
    } else {
      printf("? %s", line);
    }
  }
  close(fd);
  close(listener);
  return 0;
}
