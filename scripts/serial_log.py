#!/usr/bin/env python3
"""Append a board's serial console to a file, each line stamped in UTC.

Unlike `pio device monitor` it needs no terminal, so it can run in the
background for hours. It stops after --seconds, or when the port goes away
(a flash, or the board unplugged).

    scripts/serial_log.py --port /dev/cu.usbmodem1101 badge.log
"""

import argparse
import datetime
import time

import serial


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", required=True)
    ap.add_argument("--seconds", type=float, default=30000)
    ap.add_argument("log")
    args = ap.parse_args()
    end = time.time() + args.seconds
    with serial.Serial(args.port, 115200, timeout=0.5) as s, open(
        args.log, "a"
    ) as f:
        buf = b""
        while time.time() < end:
            # Whatever has arrived, at once: the stamps are only as good as this.
            buf += s.read(max(1, s.in_waiting))
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                ts = datetime.datetime.now(datetime.timezone.utc).strftime(
                    "%H:%M:%S.%f"
                )[:-3]
                f.write(f"{ts} {line.decode('utf-8', 'replace').rstrip()}\n")
                f.flush()


if __name__ == "__main__":
    main()
