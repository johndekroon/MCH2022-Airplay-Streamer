#!/usr/bin/env python3
"""Flash the AirPlay firmware onto a flow3r badge without touching recovery.

The badge's flash belongs to its recovery bootloader (flow3r-firmware
recovery/partitions.csv): recovery image at 0x10000, the app at 0x90000 (8 MB)
and the badge's FAT filesystem at 0x890000. This script writes the app slot
and nothing else, so recovery mode and the files on the badge survive and the
flow3r firmware can be put back at any time.

Before writing it:
  * reads the badge's partition table and refuses unless it is the flow3r
    recovery layout and the image fits the app slot;
  * on the first run for a badge, saves a full 16 MB backup of its flash
    (backups/flow3r-<mac>-full.bin), from which --restore-app puts the
    original firmware back.

The badge must be in the ROM loader or running this firmware (which esptool
resets into the loader over USB). From the flow3r firmware: hold the left
shoulder button while switching the badge on.

    scripts/flow3r_flash.py --port /dev/cu.usbmodemXXXX firmware.bin
    scripts/flow3r_flash.py --port /dev/cu.usbmodemXXXX --restore-app
"""

import argparse
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BACKUPS = ROOT / "backups"

FLASH_SIZE = 16 * 1024 * 1024
PARTITION_TABLE = 0x8000
PARTITION_TABLE_LEN = 0xC00
APP_OFFSET = 0x90000
APP_SIZE = 0x800000
RECOVERY_OFFSET = 0x10000

# What the recovery bootloader expects (type, subtype, offset, min size).
APP_TYPE, FACTORY, OTA_0 = 0x00, 0x00, 0x10
REQUIRED = {
    "recovery": (APP_TYPE, FACTORY, RECOVERY_OFFSET),
    "app": (APP_TYPE, OTA_0, APP_OFFSET),
}


def find_esptool():
    """esptool as a command: the PlatformIO package, else the module."""
    core = os.environ.get("PLATFORMIO_CORE_DIR",
                          str(Path.home() / ".platformio"))
    script = Path(core) / "packages" / "tool-esptoolpy" / "esptool.py"
    if script.exists():
        return [sys.executable, str(script)]
    return [sys.executable, "-m", "esptool"]


def esptool(args, port, before="default_reset", after="no_reset",
            capture=False):
    cmd = find_esptool() + [
        "--chip", "esp32s3", "--port", port, "--baud", "921600",
        "--before", before, "--after", after,
    ] + args
    print("$ " + " ".join(cmd), flush=True)
    result = subprocess.run(cmd, check=False, text=True,
                            stdout=subprocess.PIPE if capture else None,
                            stderr=subprocess.STDOUT if capture else None)
    if result.returncode != 0:
        if capture:
            print(result.stdout)
        sys.exit(f"esptool failed ({result.returncode})")
    return result.stdout if capture else ""


def read_mac(port):
    out = esptool(["read_mac"], port, capture=True)
    for line in out.splitlines():
        if line.strip().startswith("MAC:"):
            return line.split("MAC:")[1].strip().lower()
    sys.exit("Could not read the badge's MAC address")


def parse_partitions(blob):
    """Decode an ESP-IDF partition table (32-byte entries, magic 0x50AA)."""
    parts = []
    for i in range(0, len(blob), 32):
        entry = blob[i:i + 32]
        magic, ptype, subtype, offset, size = struct.unpack("<HBBII",
                                                            entry[:12])
        if magic != 0x50AA:
            break
        label = entry[12:28].split(b"\0")[0].decode(errors="replace")
        parts.append((label, ptype, subtype, offset, size))
    return parts


def check_layout(parts, image_size):
    print("Partition table on the badge:")
    for label, ptype, subtype, offset, size in parts:
        print(f"  {label:<10} type {ptype:#04x}/{subtype:#04x} "
              f"at {offset:#09x}, {size // 1024} KB")
    problems = []
    for name, (ptype, subtype, offset) in REQUIRED.items():
        match = [p for p in parts
                 if p[1] == ptype and p[2] == subtype and p[3] == offset]
        if not match:
            problems.append(f"no {name} partition at {offset:#x}")
    app = [p for p in parts if p[3] == APP_OFFSET]
    if app and app[0][4] < image_size:
        problems.append(f"image ({image_size} bytes) is larger than the app "
                        f"slot ({app[0][4]} bytes)")
    return problems


def backup_path(mac):
    return BACKUPS / f"flow3r-{mac.replace(':', '')}-full.bin"


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument("image", nargs="?", help="firmware.bin to write")
    parser.add_argument("--port", required=True, help="the badge's serial port")
    parser.add_argument("--expect-mac",
                        help="refuse unless the badge has this MAC address")
    parser.add_argument("--restore-app", action="store_true",
                        help="write the app slot back from this badge's "
                             "backup (the flow3r firmware)")
    parser.add_argument("--no-backup", action="store_true",
                        help="skip the first-run full backup")
    opts = parser.parse_args()
    if not opts.image and not opts.restore_app:
        parser.error("give an image, or --restore-app")

    mac = read_mac(opts.port)
    print(f"Badge MAC {mac}")
    if opts.expect_mac and mac != opts.expect_mac.lower():
        sys.exit(f"Expected MAC {opts.expect_mac}, refusing")

    table = BACKUPS / f"partitions-{mac.replace(':', '')}.bin"
    BACKUPS.mkdir(exist_ok=True)
    esptool(["read_flash", hex(PARTITION_TABLE), hex(PARTITION_TABLE_LEN),
             str(table)], opts.port)
    parts = parse_partitions(table.read_bytes())

    backup = backup_path(mac)
    if opts.restore_app:
        if not backup.exists():
            sys.exit(f"No backup for this badge at {backup}")
        data = backup.read_bytes()
        if len(data) != FLASH_SIZE:
            sys.exit(f"{backup} is not a full 16 MB flash backup")
        image = BACKUPS / f"app-{mac.replace(':', '')}-from-backup.bin"
        image.write_bytes(data[APP_OFFSET:APP_OFFSET + APP_SIZE])
    else:
        image = Path(opts.image)

    image_size = image.stat().st_size
    problems = check_layout(parts, image_size)
    if problems:
        sys.exit("Not the flow3r recovery layout, nothing written:\n  " +
                 "\n  ".join(problems))
    if not opts.restore_app and image.read_bytes()[:1] != b"\xe9":
        sys.exit(f"{image} is not an ESP32 app image")

    if not backup.exists() and not opts.no_backup:
        print(f"First flash of this badge: saving its flash to {backup} "
              "(16 MB, a few minutes)")
        partial = backup.with_suffix(".partial")
        esptool(["read_flash", "0", hex(FLASH_SIZE), str(partial)], opts.port)
        if partial.stat().st_size != FLASH_SIZE:
            sys.exit("Backup came out short; nothing written")
        partial.rename(backup)

    # A watchdog reset boots the app; an RTS reset of a badge that was put in
    # the ROM loader with the shoulder button lands back in the loader.
    esptool(["write_flash", hex(APP_OFFSET), str(image)], opts.port,
            after="watchdog_reset")
    print("Done: the badge restarts into the new firmware. Hold the right "
          "shoulder button while switching it on for flow3r recovery mode.")


if __name__ == "__main__":
    main()
