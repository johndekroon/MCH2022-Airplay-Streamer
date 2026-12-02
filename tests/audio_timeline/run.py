#!/usr/bin/env python3
"""Run the RTP-addressed timeline on the host.

Requires Python 3 and a C compiler; no ESP-IDF installation or hardware needed.
Run from any directory with: python3 tests/audio_timeline/run.py
"""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

# Only ESP-IDF/platform dependencies are replaced; audio_timeline.c is the
# firmware's own.
SHIMS = (
    "esp_err.h", "esp_heap_caps.h", "esp_log.h", "freertos/FreeRTOS.h",
    "freertos/portmacro.h", "freertos/semphr.h", "freertos/task.h",
)

with tempfile.TemporaryDirectory(prefix="audio-timeline-tests-") as temporary:
    build = Path(temporary)
    for name in SHIMS:
        shim = build / name
        shim.parent.mkdir(parents=True, exist_ok=True)
        shim.write_text('#include "mocks.h"\n')

    command = shlex.split(os.environ.get("CC", "cc")) + [
        "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-I", str(build), "-I", str(HERE),
        "-I", str(ROOT / "main/audio"),
        str(HERE / "test.c"), str(ROOT / "main/audio/audio_timeline.c"),
        "-o", str(build / "test"),
    ]
    print("Audio timeline host tests", flush=True)
    subprocess.run(command, check=True)
    subprocess.run([str(build / "test")], check=True)
