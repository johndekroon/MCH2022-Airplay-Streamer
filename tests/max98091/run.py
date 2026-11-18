#!/usr/bin/env python3
"""Run the MAX98091 codec driver against a recording I2C mock.

Also compiles the flow3r badge firmware's own codec driver (vendored in
flow3r_ref/) and checks that both leave the codec in the same state.

Requires Python 3 and a C compiler; no ESP-IDF installation or hardware needed.
Run from any directory with: python3 tests/max98091/run.py
"""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

SHIMS = (
    "esp_err.h", "esp_log.h", "sdkconfig.h", "board_utils.h",
    "driver/i2c_master.h", "freertos/FreeRTOS.h", "freertos/semphr.h",
    "freertos/task.h",
)

with tempfile.TemporaryDirectory(prefix="max98091-tests-") as temporary:
    build = Path(temporary)
    for name in SHIMS:
        shim = build / name
        shim.parent.mkdir(parents=True, exist_ok=True)
        shim.write_text('#include "mocks.h"\n')

    cc = shlex.split(os.environ.get("CC", "cc"))
    common = [
        "-std=c11", "-g", "-fsanitize=address,undefined",
        "-fno-omit-frame-pointer",
        "-I", str(build), "-I", str(HERE),
        "-I", str(ROOT / "components/dac/include"),
        "-I", str(ROOT / "components/dac_max98091"),
        "-I", str(HERE / "flow3r_ref"),
    ]

    # The reference converts negative floats to uint32_t, which is undefined
    # behaviour on the host; it is compiled on its own, without that check
    # and without -Werror, since it is not our code.
    reference = build / "flow3r_ref.o"
    subprocess.run(
        cc + common + [
            "-w", "-fno-sanitize=float-cast-overflow", "-c",
            str(HERE / "flow3r_ref/flow3r_bsp_max98091.c"),
            "-o", str(reference),
        ],
        check=True,
    )

    for gains in ((14, 0), (8, -6)):
        print(f"MAX98091 build: speaker {gains[0]:+d} dB, "
              f"headphones {gains[1]:+d} dB", flush=True)
        subprocess.run(
            cc + common + [
                "-Wall", "-Wextra", "-Werror",
                f"-DCONFIG_MAX98091_SPEAKER_GAIN_DB={gains[0]}",
                f"-DCONFIG_MAX98091_HEADPHONE_GAIN_DB={gains[1]}",
                str(HERE / "test.c"),
                str(ROOT / "components/dac/dac.c"),
                str(ROOT / "components/dac_max98091/dac_max98091.c"),
                str(reference),
                "-lm", "-o", str(build / "test"),
            ],
            check=True,
        )
        subprocess.run([str(build / "test")], check=True)
