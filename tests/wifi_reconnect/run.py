#!/usr/bin/env python3
"""Run the real Wi-Fi reconnect logic (main/network/wifi.c) against a
simulated driver: which AP it retries after a failed association.

Requires Python 3 and a C compiler; no ESP-IDF installation or hardware needed.
Run from any directory with: python3 tests/wifi_reconnect/run.py [-v]
"""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

# Only ESP-IDF/platform dependencies are replaced; wifi.c is compiled straight
# from the repo.
SHIMS = (
    "esp_err.h", "esp_event.h", "esp_log.h", "esp_mac.h", "esp_netif.h",
    "esp_timer.h", "esp_wifi.h", "esp_wifi_types.h", "nvs_flash.h", "sdkconfig.h",
    "settings.h", "freertos/FreeRTOS.h", "freertos/task.h",
    "freertos/event_groups.h",
)

with tempfile.TemporaryDirectory(prefix="wifi-reconnect-tests-") as temporary:
    build = Path(temporary)
    for name in SHIMS:
        shim = build / name
        shim.parent.mkdir(parents=True, exist_ok=True)
        shim.write_text('#include "mocks.h"\n')

    command = shlex.split(os.environ.get("CC", "cc")) + [
        "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g",
        "-Wno-unused-function", "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-I", str(build), "-I", str(HERE),
        "-I", str(ROOT / "main/network"),
        str(HERE / "test.c"), "-o", str(build / "test"),
    ]
    subprocess.run(command, check=True)
    subprocess.run([str(build / "test")] + sys.argv[1:], check=True)
