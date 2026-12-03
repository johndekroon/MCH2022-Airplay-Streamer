#!/usr/bin/env python3
"""Put together the files to upload to the badge.team Hatchery.

The Hatchery installs an ESP32 app from a file named main.bin; icon.png is
the launcher's 32x32 icon and the description becomes README.md. This copies
the three into a folder, after checking the binary is a release build of this
app. See docs/hatchery.md.

    python3 scripts/hatchery_bundle.py .pio/build/mch2022-bt/firmware.bin out/hatchery

--metadata also writes the metadata.json the launcher keeps next to an app
it installed, for trying the icon and name on a badge without the Hatchery.
"""

import argparse
import json
import os
import shutil
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HATCHERY = os.path.join(ROOT, "hatchery")

# esp_app_desc_t follows the image header (24 bytes) and the first segment's
# header (8 bytes).
APP_DESC = 24 + 8
APP_DESC_MAGIC = 0xABCD5432
PROJECT = "airplay2-receiver"
# The app slot in components/boards/partitions-mch2022.csv.
MAX_SIZE = 3200 * 1024


def read_app_desc(path):
    with open(path, "rb") as f:
        head = f.read(APP_DESC + 256)
    if len(head) < APP_DESC + 112 or head[0] != 0xE9:
        sys.exit(f"{path}: not an ESP32 app image")
    (magic,) = struct.unpack_from("<I", head, APP_DESC)
    if magic != APP_DESC_MAGIC:
        sys.exit(f"{path}: no app description")
    version = head[APP_DESC + 16:APP_DESC + 48].split(b"\0")[0].decode()
    project = head[APP_DESC + 48:APP_DESC + 80].split(b"\0")[0].decode()
    return version, project


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("firmware", help="the mch2022-bt build's firmware.bin")
    ap.add_argument("out", help="folder to write the upload into")
    ap.add_argument("--metadata", action="store_true",
                    help="also write metadata.json, for a local test")
    ap.add_argument("--allow-dirty", action="store_true",
                    help="accept a build from uncommitted changes")
    args = ap.parse_args()

    version, project = read_app_desc(args.firmware)
    size = os.path.getsize(args.firmware)
    if project != PROJECT:
        sys.exit(f"{args.firmware}: project {project!r}, not {PROJECT!r}")
    if version.endswith("-dirty") and not args.allow_dirty:
        sys.exit(f"{args.firmware}: version {version} was built from "
                 "uncommitted changes; commit and rebuild, or --allow-dirty")
    if size > MAX_SIZE:
        sys.exit(f"{args.firmware}: {size} bytes, more than the {MAX_SIZE} "
                 "an app may have")

    os.makedirs(args.out, exist_ok=True)
    shutil.copyfile(args.firmware, os.path.join(args.out, "main.bin"))
    shutil.copyfile(os.path.join(HATCHERY, "icon.png"),
                    os.path.join(args.out, "icon.png"))
    with open(os.path.join(HATCHERY, "README.md"), encoding="utf-8") as f:
        description = f.read()
    shutil.copyfile(os.path.join(HATCHERY, "README.md"),
                    os.path.join(args.out, "README.md"))

    if args.metadata:
        # The fields the launcher reads (main/metadata.c in
        # badgeteam/mch2022-firmware-esp32); the Hatchery writes the rest.
        meta = {
            "name": "AirPlay",
            "category": "utility",
            "slug": "airplay",
            "type": "esp32",
            "author": "johndekroon",
            "license": "GPL-3.0-or-later",
            "description": description,
            "version": 1,
        }
        with open(os.path.join(args.out, "metadata.json"), "w",
                  encoding="utf-8") as f:
            json.dump(meta, f, indent=2)

    print(f"{args.out}: main.bin ({size} bytes, {version}), icon.png, "
          f"README.md{', metadata.json' if args.metadata else ''}")


if __name__ == "__main__":
    main()
