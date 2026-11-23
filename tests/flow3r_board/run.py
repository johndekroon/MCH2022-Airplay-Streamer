#!/usr/bin/env python3
"""Run the flow3r board's settings parser, battery curve, LED gauge and
pickup detector.

Needs cJSON from managed_components/ (fetched by any firmware build); without
it the settings tests are skipped. Requires Python 3 and a C compiler.
Run from any directory with: python3 tests/flow3r_board/run.py
"""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BOARD = ROOT / "components" / "boards" / "flow3r"
CJSON = ROOT / "managed_components" / "espressif__cjson" / "cJSON"

if not (CJSON / "cJSON.c").exists():
    print("SKIP: cJSON not found in managed_components/ "
          "(run any firmware build first)")
    sys.exit(0)

CC = shlex.split(os.environ.get("CC", "cc"))
SAN = ["-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]

with tempfile.TemporaryDirectory(prefix="flow3r-board-tests-") as temporary:
    binary = Path(temporary) / "test"
    cjson = Path(temporary) / "cJSON.o"
    # Third-party code: built without -Werror.
    subprocess.run(CC + SAN + ["-std=c11", "-w", "-c", str(CJSON / "cJSON.c"),
                               "-o", str(cjson)], check=True)
    subprocess.run(
        CC + SAN + [
            "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-I", str(BOARD), "-I", str(CJSON),
            str(HERE / "test.c"),
            str(BOARD / "flow3r_settings.c"),
            str(BOARD / "flow3r_battery.c"),
            str(BOARD / "flow3r_leds_pattern.c"),
            str(BOARD / "flow3r_motion.c"),
            str(cjson),
            "-lm", "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
