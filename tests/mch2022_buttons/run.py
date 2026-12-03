#!/usr/bin/env python3
"""Run the MCH2022 badge button and orientation logic through scripted input.

Requires Python 3 and a C compiler; no ESP-IDF installation or hardware needed.
Run from any directory with: python3 tests/mch2022_buttons/run.py
"""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

with tempfile.TemporaryDirectory(prefix="mch2022-buttons-tests-") as temporary:
    binary = Path(temporary) / "test"
    subprocess.run(
        shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(ROOT / "components/boards/mch2022"),
            str(HERE / "test.c"),
            str(ROOT / "components/boards/mch2022/mch2022_buttons.c"),
            str(ROOT / "components/boards/mch2022/mch2022_orientation.c"),
            "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
