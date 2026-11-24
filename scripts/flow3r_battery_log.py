#!/usr/bin/env python3
"""Log a flow3r's battery voltage over Wi-Fi and report how fast it drops.

Polls /api/status once a minute and appends a CSV row (UTC time, millivolts,
percent, charging, playback state). A drain rate is only meaningful on
battery: unplug the badge (USB powers it and charges the cell) and leave it
for an hour or more. With --report the file is read back and the slope of
every stretch off the charger is printed, in mV per hour, from a straight
line fitted through it.

    scripts/flow3r_battery_log.py 192.168.88.55 battery.csv
    scripts/flow3r_battery_log.py --report battery.csv
"""

import argparse
import csv
import datetime
import json
import sys
import time
import urllib.request


def poll(host):
    with urllib.request.urlopen(f"http://{host}/api/status", timeout=10) as r:
        st = json.load(r)
    bat = st.get("battery") or {}
    return [
        datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        bat.get("mv", ""),
        bat.get("percent", ""),
        int(bool(bat.get("charging"))),
        st.get("state", ""),
    ]


def log(host, path, period):
    with open(path, "a", newline="") as f:
        w = csv.writer(f)
        while True:
            try:
                row = poll(host)
            except Exception as e:  # the badge may be out of reach for a while
                print(f"poll failed: {e}", file=sys.stderr)
            else:
                w.writerow(row)
                f.flush()
                print(",".join(str(x) for x in row))
            time.sleep(period)


def report(path):
    stretches, cur = [], []
    with open(path) as f:
        for t, mv, _pct, charging, _state in csv.reader(f):
            if charging == "1" or mv in ("", "-1"):
                if cur:
                    stretches.append(cur)
                cur = []
                continue
            cur.append((datetime.datetime.fromisoformat(t).timestamp(), int(mv)))
    if cur:
        stretches.append(cur)
    for s in stretches:
        if len(s) < 10:
            continue
        n = len(s)
        mt = sum(t for t, _ in s) / n
        mv = sum(v for _, v in s) / n
        slope = sum((t - mt) * (v - mv) for t, v in s) / sum(
            (t - mt) ** 2 for t, _ in s
        )
        start = datetime.datetime.fromtimestamp(s[0][0], datetime.timezone.utc)
        hours = (s[-1][0] - s[0][0]) / 3600
        print(
            f"{start:%Y-%m-%d %H:%MZ} {hours:5.2f} h  {s[0][1]} -> {s[-1][1]} mV"
            f"  {slope * 3600:+.1f} mV/h"
        )


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("host", nargs="?")
    ap.add_argument("csv")
    ap.add_argument("--period", type=float, default=60)
    ap.add_argument("--report", action="store_true")
    args = ap.parse_args()
    if args.report:
        report(args.csv)
    elif args.host:
        log(args.host, args.csv, args.period)
    else:
        ap.error("a host is needed to log")


if __name__ == "__main__":
    main()
