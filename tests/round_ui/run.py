#!/usr/bin/env python3
"""Render the flow3r round display UI on the host and check it.

Builds LVGL (from managed_components/, fetched by any ESP32-S3 firmware build)
with tests/round_ui/lv_conf.h, renders every screen of
components/display/round_ui.c into PNGs and fails if anything is drawn outside
the round panel's circle.

Requires Python 3, a C compiler and zlib. Run from any directory with:
    python3 tests/round_ui/run.py [output dir]
Screenshots go to tests/round_ui/out/ unless a directory is given.
"""

import concurrent.futures
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import sys


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LVGL = ROOT / "managed_components" / "lvgl__lvgl"
TTF = ROOT / "components" / "display" / "fonts" / "Montserrat-Medium.ttf"
CACHE = HERE / ".build"
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "out"

if not (LVGL / "lvgl.h").exists():
    print("SKIP: LVGL not found in managed_components/ "
          "(run any esp32s3 firmware build first)")
    sys.exit(0)

CC = shlex.split(os.environ.get("CC", "cc"))
FLAGS = [
    "-std=c11", "-O1", "-g", "-DLV_CONF_INCLUDE_SIMPLE",
    "-I", str(HERE), "-I", str(LVGL), "-I", str(LVGL / "include"),
]
conf_hash = hashlib.sha256(
    (HERE / "lv_conf.h").read_bytes() + " ".join(CC + FLAGS).encode()
).hexdigest()[:12]
objdir = CACHE / conf_hash
objdir.mkdir(parents=True, exist_ok=True)


def build(src):
    rel = src.relative_to(LVGL)
    obj = objdir / (str(rel).replace("/", "__") + ".o")
    if not obj.exists() or obj.stat().st_mtime < src.stat().st_mtime:
        subprocess.run(CC + FLAGS + ["-w", "-c", str(src), "-o", str(obj)],
                       check=True)
    return obj


sources = sorted(p for p in (LVGL / "src").rglob("*.c"))
with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as pool:
    objects = list(pool.map(build, sources))

binary = objdir / "round_ui_test"
subprocess.run(
    CC + FLAGS + [
        "-Wall", "-Wextra", "-Werror",
        "-I", str(ROOT / "components" / "display"),
        str(HERE / "test.c"),
        str(ROOT / "components" / "display" / "round_ui.c"),
    ] + [str(o) for o in objects] + ["-lz", "-lm", "-o", str(binary)],
    check=True,
)
OUT.mkdir(parents=True, exist_ok=True)
subprocess.run([str(binary), str(TTF), str(OUT)], check=True)
