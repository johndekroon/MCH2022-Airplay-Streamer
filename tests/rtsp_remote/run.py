#!/usr/bin/env python3
"""Drive the AirPlay 2 event channel (remote control) on the host.

The real rtsp_remote.c, rtsp_crypto.c, hap_crypto.c and bplist_builder.c run
as the receiver; this script plays the sender (a Mac or iPhone) over a loopback
TCP connection. The sender side derives its keys and decrypts with its own
pure-Python HKDF-SHA512 and ChaCha20-Poly1305 (RFC 8439, checked against the
RFC's test vector below), so the C code is not checked against itself.

Requires Python 3, a C compiler and libsodium (pkg-config); no ESP-IDF
installation or hardware needed. Run with: python3 tests/rtsp_remote/run.py
"""

import hashlib
import hmac
import os
from pathlib import Path
import plistlib
import shlex
import socket
import struct
import subprocess
import sys
import tempfile
import uuid


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

ESP_OK = 0
ESP_ERR_NOT_FINISHED = 0x10C

# --- Reference crypto (RFC 8439, RFC 5869) -----------------------------------


def _rotl(v, c):
    return ((v << c) & 0xFFFFFFFF) | (v >> (32 - c))


def _chacha20_block(key, counter, nonce):
    state = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574]
    state += list(struct.unpack("<8I", key)) + [counter]
    state += list(struct.unpack("<3I", nonce))
    w = list(state)

    def qr(a, b, c, d):
        w[a] = (w[a] + w[b]) & 0xFFFFFFFF
        w[d] = _rotl(w[d] ^ w[a], 16)
        w[c] = (w[c] + w[d]) & 0xFFFFFFFF
        w[b] = _rotl(w[b] ^ w[c], 12)
        w[a] = (w[a] + w[b]) & 0xFFFFFFFF
        w[d] = _rotl(w[d] ^ w[a], 8)
        w[c] = (w[c] + w[d]) & 0xFFFFFFFF
        w[b] = _rotl(w[b] ^ w[c], 7)

    for _ in range(10):
        qr(0, 4, 8, 12), qr(1, 5, 9, 13), qr(2, 6, 10, 14), qr(3, 7, 11, 15)
        qr(0, 5, 10, 15), qr(1, 6, 11, 12), qr(2, 7, 8, 13), qr(3, 4, 9, 14)
    return struct.pack("<16I", *((a + b) & 0xFFFFFFFF for a, b in zip(w, state)))


def _chacha20_xor(key, counter, nonce, data):
    out = bytearray()
    for i in range(0, len(data), 64):
        block = _chacha20_block(key, counter + i // 64, nonce)
        out += bytes(a ^ b for a, b in zip(data[i:i + 64], block))
    return bytes(out)


def _poly1305(key, msg):
    r = int.from_bytes(key[:16], "little") & 0x0FFFFFFC0FFFFFFC0FFFFFFC0FFFFFFF
    s = int.from_bytes(key[16:], "little")
    p = (1 << 130) - 5
    acc = 0
    for i in range(0, len(msg), 16):
        acc = (acc + int.from_bytes(msg[i:i + 16] + b"\x01", "little")) * r % p
    return ((acc + s) & ((1 << 128) - 1)).to_bytes(16, "little")


def _pad16(b):
    return b"\x00" * (-len(b) % 16)


def _tag(key, nonce, aad, ct):
    otk = _chacha20_block(key, 0, nonce)[:32]
    mac = aad + _pad16(aad) + ct + _pad16(ct)
    mac += struct.pack("<QQ", len(aad), len(ct))
    return _poly1305(otk, mac)


def seal(key, nonce, plaintext, aad):
    ct = _chacha20_xor(key, 1, nonce, plaintext)
    return ct + _tag(key, nonce, aad, ct)


def open_(key, nonce, sealed, aad):
    ct, tag = sealed[:-16], sealed[-16:]
    if not hmac.compare_digest(tag, _tag(key, nonce, aad, ct)):
        raise ValueError("authentication failed")
    return _chacha20_xor(key, 1, nonce, ct)


def hkdf_sha512(salt, ikm, info, length=32):
    prk = hmac.new(salt, ikm, hashlib.sha512).digest()
    okm, t, i = b"", b"", 1
    while len(okm) < length:
        t = hmac.new(prk, t + info + bytes([i]), hashlib.sha512).digest()
        okm += t
        i += 1
    return okm[:length]


def check_reference():
    # RFC 8439 section 2.8.2.
    key = bytes(range(0x80, 0xA0))
    nonce = bytes.fromhex("070000004041424344454647")
    aad = bytes.fromhex("50515253c0c1c2c3c4c5c6c7")
    text = (b"Ladies and Gentlemen of the class of '99: If I could offer you "
            b"only one tip for the future, sunscreen would be it.")
    sealed = seal(key, nonce, text, aad)
    assert sealed[-16:].hex() == "1ae10b594f09e26a7e902ecbd0600691", sealed[-16:].hex()
    assert sealed[:16].hex() == "d31a8d34648e60db7b86afbc53ef7ec2"
    assert open_(key, nonce, sealed, aad) == text


def nonce_for(counter):
    return b"\x00" * 4 + struct.pack("<Q", counter)


# --- The sender's end of the event connection ---------------------------------


class Sender:
    def __init__(self, sock, secret):
        self.sock = sock
        # The receiver writes with the Write key, so the sender reads with it.
        self.read_key = hkdf_sha512(b"Events-Salt", secret, b"Events-Write-Encryption-Key")
        self.write_key = hkdf_sha512(b"Events-Salt", secret, b"Events-Read-Encryption-Key")
        self.read_nonce = 0
        self.write_nonce = 0

    def _exact(self, n):
        data = b""
        while len(data) < n:
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise EOFError
            data += chunk
        return data

    def read_message(self):
        header = self._exact(2)
        length = struct.unpack("<H", header)[0]
        sealed = self._exact(length + 16)
        plain = open_(self.read_key, nonce_for(self.read_nonce), sealed, header)
        self.read_nonce += 1
        return plain

    def write_message(self, plain, key=None):
        header = struct.pack("<H", len(plain))
        sealed = seal(key or self.write_key, nonce_for(self.write_nonce), plain, header)
        self.write_nonce += 1
        self.sock.sendall(header + sealed)


def parse_command(message, group):
    head, body = message.split(b"\r\n\r\n", 1)
    lines = head.decode().split("\r\n")
    assert lines[0] == "POST /command RTSP/1.0", lines[0]
    headers = dict(line.split(": ", 1) for line in lines[1:])
    assert headers["Content-Type"] == "application/x-apple-binary-plist"
    assert int(headers["Content-Length"]) == len(body), headers
    command = plistlib.loads(body)
    assert command["type"] == "sendMediaRemoteCommand"
    params = command["params"]
    uuid.UUID(params["kMRMediaRemoteOptionCommandID"])
    archive = plistlib.loads(params["kMRMediaRemoteOptionDestinationDeviceUIDs"])
    objects = archive["$objects"]
    root = objects[archive["$top"]["root"].data]
    assert [objects[u.data] for u in root["NS.objects"]] == [group]
    return int(command["modernMediaRemoteCommand"])


MOCKS = {
    "esp_err.h": """
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FINISHED 0x10C
""",
    "esp_log.h": """
#pragma once
#include <stdio.h>
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E %s: " fmt "\\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W %s: " fmt "\\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "I %s: " fmt "\\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) do { (void)(tag); } while (0)
""",
    "esp_random.h": """
#pragma once
#include <stdlib.h>
static inline void esp_fill_random(void *buf, size_t len) { arc4random_buf(buf, len); }
""",
    "esp_timer.h": """
#pragma once
#include <stdint.h>
extern int64_t mock_time_us;
static inline int64_t esp_timer_get_time(void) { return mock_time_us; }
""",
    "freertos/FreeRTOS.h": """
#pragma once
#define portMAX_DELAY 0xFFFFFFFFu
#define pdTRUE 1
""",
    "freertos/semphr.h": """
#pragma once
#include <pthread.h>
#include <stdlib.h>
typedef pthread_mutex_t *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) {
  SemaphoreHandle_t m = malloc(sizeof(*m));
  if (m) { pthread_mutex_init(m, NULL); }
  return m;
}
static inline int xSemaphoreTake(SemaphoreHandle_t m, unsigned t) {
  (void)t; return pthread_mutex_lock(m) == 0;
}
static inline int xSemaphoreGive(SemaphoreHandle_t m) { return pthread_mutex_unlock(m) == 0; }
""",
    "audio_stream.h": """
#pragma once
#include <stdbool.h>
typedef int audio_stream_type_t;
static inline bool audio_stream_uses_buffer(audio_stream_type_t type) { return type == 103; }
""",
}


def main():
    check_reference()
    try:
        sodium = subprocess.run(["pkg-config", "--cflags", "--libs", "libsodium"],
                                check=True, capture_output=True, text=True).stdout.split()
    except (OSError, subprocess.CalledProcessError):
        print("SKIP: libsodium not found (pkg-config libsodium)")
        return

    with tempfile.TemporaryDirectory(prefix="rtsp-remote-tests-") as temporary:
        build = Path(temporary)
        for name, text in MOCKS.items():
            (build / name).parent.mkdir(parents=True, exist_ok=True)
            (build / name).write_text(text)
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(build), "-I", str(ROOT / "main/hap"), "-I", str(ROOT / "main/rtsp"),
            "-I", str(ROOT / "main/plist"),
            str(HERE / "test.c"), str(ROOT / "main/rtsp/rtsp_remote.c"),
            str(ROOT / "main/rtsp/rtsp_crypto.c"), str(ROOT / "main/hap/hap_crypto.c"),
            str(ROOT / "main/plist/bplist_builder.c"),
            "-o", str(build / "test"),
        ] + sodium
        print("AirPlay 2 event channel host tests", flush=True)
        subprocess.run(command, check=True)

        secret = os.urandom(64)  # a transient pair-setup SRP session key
        group = str(uuid.uuid4()).upper()
        log = open(build / "receiver.log", "w+")
        receiver = subprocess.Popen(
            [str(build / "test"), secret.hex(), group], stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=log, text=True, bufsize=1)

        def ask(line):
            receiver.stdin.write(line + "\n")
            receiver.stdin.flush()
            return receiver.stdout.readline().split()

        port = int(receiver.stdout.readline().split()[1])
        sock = socket.create_connection(("127.0.0.1", port))
        sock.settimeout(5)
        sender = Sender(sock, secret)
        try:
            assert ask("nodelay") == ["nodelay", "1"], "TCP_NODELAY not set"
            assert ask("avail") == ["avail", "1"]

            # A command arrives whole, decrypts with the sender's keys and
            # carries the group from SETUP.
            assert ask("send 2")[1] == str(ESP_OK)
            assert parse_command(sender.read_message(), group) == 2
            print("  play/pause reaches the sender, sealed with the event keys")

            # Unanswered, the next press is dropped, not queued behind it.
            assert ask("send 4")[1] == str(ESP_ERR_NOT_FINISHED)
            sender.write_message(b"RTSP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n")
            assert ask("recv") == ["recv", "0"]
            assert ask("send 4")[1] == str(ESP_OK)
            assert parse_command(sender.read_message(), group) == 4
            print("  one command at a time; the sender's 200 OK frees the next")

            # A sender that never answers blocks commands for 3 s only.
            assert ask("send 5")[1] == str(ESP_ERR_NOT_FINISHED)
            assert ask("advance 2900") == ["ok"]
            assert ask("send 5")[1] == str(ESP_ERR_NOT_FINISHED)
            assert ask("advance 200") == ["ok"]
            assert ask("send 5")[1] == str(ESP_OK)
            assert parse_command(sender.read_message(), group) == 5
            print("  an unanswered command stops blocking after 3 s")

            # A reply that does not authenticate ends the channel.
            sender.write_message(b"RTSP/1.0 200 OK\r\n\r\n", key=b"\x00" * 32)
            assert ask("recv") == ["recv", "-1"]
            print("  a reply sealed with the wrong key is refused")

            # A sender that stops reading: every send gives up within the
            # send timeout and then shuts the connection, never hangs.
            sends = 0
            while True:
                assert ask("advance 4000") == ["ok"]
                _, err, took_ms = ask("send 2")
                assert int(took_ms) < 3000, f"send blocked {took_ms} ms"
                sends += 1
                if int(err) != ESP_OK:
                    break
                assert sends < 100000, "send never gave up"
            sock.settimeout(5)
            try:
                while sock.recv(65536):
                    pass
            except ConnectionResetError:
                pass
            print(f"  a stalled sender: send {sends} gave up after {took_ms} ms "
                  "and the connection was shut")

            assert ask("detach") == ["ok"]
            assert ask("avail") == ["avail", "0"]
        except BaseException:
            log.seek(0)
            print("Receiver log:\n" + log.read())
            raise
        finally:
            receiver.stdin.close()
            receiver.wait(timeout=10)
            sock.close()
        assert receiver.returncode == 0, receiver.returncode
        print("PASS: AirPlay 2 event channel")


if __name__ == "__main__":
    sys.exit(main())
