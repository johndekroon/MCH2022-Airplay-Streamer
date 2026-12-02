#!/usr/bin/env python3
"""Render the MCH2022 badge screens on the host and check them.

Builds components/display/mch2022/{gfx,ui}.c with the host C compiler,
renders every screen into PNGs with the real fonts and checks the layout:
nothing drawn in the side margins outside the full-width overlays.

Requires Python 3, a C compiler and zlib. Run from any directory with:
    python3 tests/mch2022_ui/run.py [output dir]
Screenshots go to tests/mch2022_ui/out/ unless a directory is given.
"""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
UI = ROOT / "components" / "display" / "mch2022"
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "out"

CC = shlex.split(os.environ.get("CC", "cc"))
with tempfile.TemporaryDirectory(prefix="mch2022-ui-") as tmp:
    binary = Path(tmp) / "mch2022_ui_test"
    # tas58xx_biquad.h wants esp_err.h, which is all it takes from ESP-IDF.
    (Path(tmp) / "esp_err.h").write_text(
        "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n")
    result = subprocess.run(
        CC + [
            "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(UI), "-I", tmp,
            "-I", str(ROOT / "components" / "dac_tas58xx"),
            str(HERE / "test.c"), str(UI / "gfx.c"), str(UI / "ui.c"),
            str(UI / "menu.c"), str(UI / "eq.c"),
            str(ROOT / "components" / "dac_tas58xx" / "tas58xx_biquad.c"),
            "-lz", "-lm", "-o", str(binary),
        ],
    )
    if result.returncode != 0:
        sys.exit("FAIL: the UI test does not compile")
    OUT.mkdir(parents=True, exist_ok=True)
    sys.exit(subprocess.run(
        [str(binary), str(UI / "fonts"), str(OUT)]).returncode)
