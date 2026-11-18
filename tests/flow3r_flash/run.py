#!/usr/bin/env python3
"""Check scripts/flow3r_flash.py against a simulated badge.

The script must write the app slot at 0x90000 and nothing else, only to a
badge with the flow3r recovery layout, and only after a full backup. esptool
is replaced by a fake that keeps a 16 MB flash image in memory.

Requires Python 3 only. Run from any directory with:
    python3 tests/flow3r_flash/run.py
"""

import importlib.util
from pathlib import Path
import struct
import sys
import tempfile

sys.dont_write_bytecode = True  # importing the script must not leave a cache

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

spec = importlib.util.spec_from_file_location(
    "flow3r_flash", ROOT / "scripts" / "flow3r_flash.py")
flash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(flash)

MB = 1024 * 1024


def table(entries):
    """Binary ESP-IDF partition table from (label, type, subtype, off, size)."""
    blob = b""
    for label, ptype, subtype, offset, size in entries:
        blob += struct.pack("<HBBII16sI", 0x50AA, ptype, subtype, offset, size,
                            label.encode(), 0)
    blob += b"\xeb\xeb" + b"\xff" * 14 + b"\x00" * 16  # MD5 entry
    return blob + b"\xff" * (0xC00 - len(blob))


# flow3r-firmware recovery/partitions.csv: what a badge carries.
RECOVERY = table([
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("phy_init", 1, 1, 0xF000, 0x1000),
    ("recovery", 0, 0x00, 0x10000, 0x80000),
    ("app", 0, 0x10, 0x90000, 0x800000),
    ("vfs", 1, 0x81, 0x890000, 0x770000),
])
# flow3r-firmware partitions.csv: a badge someone flashed fully from the main
# project, without recovery. Must be refused.
NO_RECOVERY = table([
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("phy_init", 1, 1, 0xF000, 0x1000),
    ("app", 0, 0x00, 0x90000, 0x800000),
    ("vfs", 1, 0x81, 0x890000, 0x770000),
])
# This project's 16 MB layout (an ordinary ESP32-S3 board).
AIRPLAY = table([
    ("nvs", 1, 2, 0x9000, 0x10000),
    ("otadata", 1, 0, 0x19000, 0x2000),
    ("phy_init", 1, 1, 0x1B000, 0x1000),
    ("nvs_key", 1, 4, 0x1C000, 0x1000),
    ("ota_0", 0, 0x10, 0x20000, 0x600000),
    ("ota_1", 0, 0x11, 0x620000, 0x600000),
    ("storage", 1, 0x82, 0xC20000, 0x3E0000),
])


class FakeBadge:
    def __init__(self, partition_table, mac="34:85:18:77:f5:a8"):
        self.flash = bytearray(b"\x5a" * (16 * MB))
        self.flash[0x8000:0x8000 + 0xC00] = partition_table
        self.flash[0x10000:0x10004] = b"RCVY"
        self.flash[0x90000:0x90004] = b"F3FW"
        self.mac = mac
        self.calls = []

    def esptool(self, args, port, before="default_reset", after="no_reset",
                capture=False):
        self.calls.append(args[0])
        if args[0] == "read_mac":
            return f"MAC: {self.mac}\n"
        if args[0] == "read_flash":
            offset, size, path = int(args[1], 16), int(args[2], 16), args[3]
            Path(path).write_bytes(self.flash[offset:offset + size])
            return ""
        if args[0] == "write_flash":
            offset, path = int(args[1], 16), args[2]
            data = Path(path).read_bytes()
            self.flash[offset:offset + len(data)] = data
            self.writes.append((offset, len(data)))
            return ""
        raise AssertionError(f"unexpected esptool {args}")

    writes = None


def run(badge, argv, backups):
    badge.writes = []
    flash.esptool = badge.esptool
    flash.BACKUPS = backups
    sys.argv = ["flow3r_flash.py", "--port", "/dev/fake"] + argv
    try:
        flash.main()
        return None
    except SystemExit as e:
        return str(e)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        image = tmp / "firmware.bin"
        image.write_bytes(b"\xe9" + b"\x01" * (3 * MB - 1))

        # Refused: not the recovery layout. Nothing written, no backup.
        for name, layout in (("no recovery", NO_RECOVERY),
                             ("plain ESP32-S3", AIRPLAY)):
            badge = FakeBadge(layout)
            err = run(badge, [str(image)], tmp / f"b-{name}")
            assert err and "Not the flow3r recovery layout" in err, err
            assert badge.writes == [] and "write_flash" not in badge.calls
            assert not list((tmp / f"b-{name}").glob("*-full.bin"))
        print("  refuses any layout but flow3r's recovery one")

        # Refused: image larger than the app slot.
        big = tmp / "big.bin"
        big.write_bytes(b"\xe9" + b"\0" * (9 * MB))
        badge = FakeBadge(RECOVERY)
        err = run(badge, [str(big)], tmp / "b-big")
        assert err and "larger than the app slot" in err and not badge.writes
        print("  refuses an image that does not fit the app slot")

        # Refused: not an app image.
        junk = tmp / "junk.bin"
        junk.write_bytes(b"\0" * 1000)
        badge = FakeBadge(RECOVERY)
        assert "not an ESP32 app image" in run(badge, [str(junk)],
                                               tmp / "b-junk")
        assert not badge.writes
        print("  refuses a file that is not an app image")

        # Refused: wrong badge.
        badge = FakeBadge(RECOVERY)
        err = run(badge, ["--expect-mac", "aa:bb:cc:dd:ee:ff", str(image)],
                  tmp / "b-mac")
        assert err and "Expected MAC" in err and not badge.writes
        print("  refuses a badge with another MAC when one is expected")

        # First flash: full backup first, then only the app slot.
        backups = tmp / "backups"
        badge = FakeBadge(RECOVERY)
        original = bytes(badge.flash)
        assert run(badge, [str(image)], backups) is None
        full = backups / "flow3r-348518 77f5a8-full.bin".replace(" ", "")
        assert full.exists() and full.read_bytes() == original
        assert badge.calls.index("write_flash") > badge.calls.index(
            "read_flash")
        assert badge.writes == [(0x90000, image.stat().st_size)]
        assert badge.flash[:0x90000] == original[:0x90000]  # boot, recovery
        assert badge.flash[0x890000:] == original[0x890000:]  # FAT
        assert badge.flash[0x90000:0x90000 + 3 * MB] == image.read_bytes()
        print("  backs up the whole flash, then writes the app slot alone")

        # Second flash: the backup is kept, not overwritten.
        backup_before = full.read_bytes()
        assert run(badge, [str(image)], backups) is None
        assert full.read_bytes() == backup_before
        assert badge.calls.count("read_flash") == 3  # 2 tables + 1 backup
        print("  keeps the first backup on later flashes")

        # Restore: the original app slot comes back from the backup.
        assert run(badge, ["--restore-app"], backups) is None
        assert badge.writes == [(0x90000, 0x800000)]
        assert bytes(badge.flash) == original
        print("  --restore-app puts the badge back exactly as it was")

        # Restore without a backup is refused.
        other = FakeBadge(RECOVERY, mac="34:85:18:00:00:01")
        assert "No backup" in run(other, ["--restore-app"], backups)
        assert not other.writes
        print("  --restore-app needs this badge's own backup")


print("flow3r flash script tests")
main()
print("flow3r flash script tests passed")
