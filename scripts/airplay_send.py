#!/usr/bin/env python3
"""Play a WAV file on an AirPlay receiver, as a test sender.

pyatv is the sender (pip install pyatv; it is also what Home Assistant uses).
It speaks AirPlay 2 with raw PCM (ct=1) and NTP timing rather than Apple's
ALAC and PTP, so it exercises the realtime stream without a phone or a Mac.
Its MRP tunnel is switched off: the receiver has no Media Remote channel.

    scripts/airplay_send.py 192.168.88.55 test.wav
    scripts/airplay_send.py 192.168.88.55 --make-pause-test test.wav

--make-pause-test writes a WAV of 6 s of a faint tone (-50 dBFS), 8 s of
digital silence and 6 s of tone, the shape a Mac's paused stream takes, and
then plays it. The volume is set to the bottom of the range unless --volume
says otherwise, so a test makes no sound.
"""

import argparse
import asyncio
import math
import struct
import sys
import wave


def make_pause_test(path):
    rate = 44100
    amp = int(32767 * 10 ** (-50 / 20))

    def tone(sec):
        return b"".join(
            struct.pack("<hh", v, v)
            for v in (
                int(amp * math.sin(2 * math.pi * 440 * i / rate))
                for i in range(int(rate * sec))
            )
        )

    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(tone(6) + b"\0" * (4 * rate * 8) + tone(6))


async def play(host, path, volume, version):
    import pyatv
    from pyatv.const import Protocol
    from pyatv.settings import AirPlayVersion, MrpTunnel
    from pyatv.storage.memory_storage import MemoryStorage

    loop = asyncio.get_running_loop()
    # The receiver can miss a query while Bluetooth has the radio (an
    # Auracast sync), so a miss is tried again.
    for _ in range(5):
        confs = await pyatv.scan(loop, hosts=[host], timeout=5)
        if confs:
            break
    else:
        sys.exit(f"no AirPlay receiver at {host}")
    conf = confs[0]
    storage = MemoryStorage()
    settings = await storage.get_settings(conf)
    settings.protocols.airplay.mrp_tunnel = MrpTunnel.Disable
    settings.protocols.raop.protocol_version = AirPlayVersion(version)
    atv = await pyatv.connect(conf, loop, protocol=Protocol.RAOP, storage=storage)
    try:
        await atv.audio.set_volume(volume)
        await atv.stream.stream_file(path)
    finally:
        atv.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("host")
    ap.add_argument("wav")
    ap.add_argument("--volume", type=float, default=0.0, help="0-100")
    ap.add_argument("--airplay", choices=["1", "2"], default="2")
    ap.add_argument("--make-pause-test", action="store_true")
    args = ap.parse_args()
    if args.make_pause_test:
        make_pause_test(args.wav)
    asyncio.run(play(args.host, args.wav, args.volume, args.airplay))


if __name__ == "__main__":
    main()
