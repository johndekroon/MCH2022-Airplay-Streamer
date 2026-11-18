#!/usr/bin/env python3
"""Run the Auracast receiver's pure code: BIS arithmetic against the spec
sample data, BASE parsing and SDU reassembly.

Requires Python 3 and a C compiler; no ESP-IDF installation or hardware needed.
Run from any directory with: python3 tests/le_audio_bis/run.py
"""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
COMP = ROOT / "components/le_audio_bis"

with tempfile.TemporaryDirectory(prefix="le-audio-bis-tests-") as temporary:
    binary = Path(temporary) / "test"
    subprocess.run(
        shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(COMP / "include"),
            str(HERE / "test.c"),
            str(COMP / "bis.c"),
            str(COMP / "base.c"),
            str(COMP / "sdu.c"),
            str(COMP / "playout.c"),
            "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
