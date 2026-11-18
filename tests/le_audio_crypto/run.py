#!/usr/bin/env python3
"""Run the Auracast receiver's BIG encryption against published test vectors.

Needs a host build of Mbed TLS 4 (PSA crypto), the same library ESP-IDF 6.1
ships: point MBEDTLS_PREFIX at its install prefix (include/ and lib/).
Skips without one.
"""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
COMP = ROOT / "components/le_audio_bis"

prefix = os.environ.get("MBEDTLS_PREFIX")
if not prefix or not (Path(prefix) / "include/psa/crypto.h").exists():
    print("le_audio_crypto: skipped (set MBEDTLS_PREFIX to an Mbed TLS 4 "
          "install)")
    sys.exit(0)
lib = Path(prefix) / "lib"
libs = [str(p) for name in ("libtfpsacrypto.a", "libmbedcrypto.a")
        for p in [lib / name] if p.exists()]

with tempfile.TemporaryDirectory(prefix="le-audio-crypto-tests-") as tmp:
    binary = Path(tmp) / "test"
    subprocess.run(
        shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(COMP / "include"), "-I", str(Path(prefix) / "include"),
            str(HERE / "test.c"), str(COMP / "bis_crypt.c"),
            *libs, "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
