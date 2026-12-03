# MCH2022 AirPlay Streamer

An AirPlay receiver app for the [MCH2022 badge](https://badge.team/docs/badges/mch2022/).
Play to the badge from an iPhone, iPad or Mac, from any phone over Bluetooth, or from a
[Sendspin](https://github.com/Sendspin) server such as Music Assistant. The badge
shows what is playing, with cover art, and has its own settings menu.

It is based on [airplay-esp32](https://github.com/rbouteiller/airplay-esp32) by Rémi
Bouteiller, cut down to this one device.

## Features

- **AirPlay 2 and AirPlay 1**, with ALAC and AAC, metadata, cover art and the sender's
  volume
- **Bluetooth A2DP** with SBC and AAC, AVRCP controls and cover art; pairing is confirmed
  on the badge
- **Sendspin** (experimental), off until switched on in the settings
- **Equaliser** in software, from the menu or the web page at `/bq`
- **Settings menu** on the badge: Wi-Fi and Bluetooth on or off, paired devices, speaker
  name, equaliser and more
- **Web UI** for the same settings, the network and the logs

The badge's MS4344 DAC drives the headphone jack and the speaker. The volume is applied in
software.

## Install

The app is a file in the badge launcher's AppFS, next to the other apps. Once it is in the
[Hatchery](https://mch2022.badge.team), install it from the launcher's **Hatchery** menu.

To install a build of your own, push it over USB with
[mch2022-tools](https://github.com/badgeteam/mch2022-tools). Never flash it: that would
overwrite the launcher.

```bash
pio run -e mch2022-bt
python3 mch2022-tools/app_push.py .pio/build/mch2022-bt/firmware.bin airplay "AirPlay receiver" 1 --run
```

On first start it takes over the Wi-Fi network the launcher uses. Without one it opens an
access point, `MCH2022-AirPlay`, with the setup page at http://192.168.4.1.

See [docs/mch2022.md](docs/mch2022.md) for the buttons, the menu and the details.

## Building

ESP-IDF 6.1 or newer. PlatformIO installs the pinned platform and toolchain.

| Environment | What it is |
| --- | --- |
| `mch2022-bt` | The app: AirPlay, Bluetooth and Sendspin (default) |
| `mch2022` | The same without Bluetooth |
| `mch2022-emu` | For the badge emulator: Ethernet instead of Wi-Fi, no Bluetooth |

The configuration is layered from `config/sdkconfig.defaults`, `.bt`, `.mch2022` and
`.emu`; see `platformio.ini`. After changing one of them, delete the generated
`sdkconfig.<env>` so PlatformIO picks the change up.

Host tests need Python 3 and a C compiler (and Node.js for the EQ page):

```bash
for t in tests/*/run.py; do python3 "$t"; done
```

Formatting and linting are described in [CONTRIBUTING.md](CONTRIBUTING.md).

## Documentation

| | |
| --- | --- |
| [docs/mch2022.md](docs/mch2022.md) | The badge: install, buttons, settings menu, web UI, emulator |
| [docs/bluetooth.md](docs/bluetooth.md) | Bluetooth A2DP |
| [docs/sendspin.md](docs/sendspin.md) | Sendspin |
| [docs/software-eq.md](docs/software-eq.md) | The equaliser |
| [docs/airplay-tuning.md](docs/airplay-tuning.md) | AirPlay timing options |
| [docs/architecture.md](docs/architecture.md) | How the firmware fits together |
| [docs/troubleshooting.md](docs/troubleshooting.md) | When something does not work |
| [docs/hatchery.md](docs/hatchery.md) | Publishing a release in the Hatchery |

## Acknowledgements

- [airplay-esp32](https://github.com/rbouteiller/airplay-esp32) — the receiver this app is
  built on
- [Shairport Sync](https://github.com/mikebrady/shairport-sync) — the reference AirPlay
  implementation
- [openairplay/airplay2-receiver](https://github.com/openairplay/airplay2-receiver) —
  Python AirPlay 2 implementation
- [Badge.team](https://badge.team) — the MCH2022 badge, its launcher and tools
- [Espressif](https://github.com/espressif) — ESP-IDF framework and codec libraries

## License

Copyright © 2026 Rémi Bouteiller and the airplay-esp32 contributors.

This program is free software: you can redistribute it and/or modify it under the terms of
the GNU General Public License as published by the Free Software Foundation, either
version 3 of the License, or (at your option) any later version. It is distributed in the
hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty
of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See [LICENSE](LICENSE) for the
full text.

[LICENSE-EXCEPTION](LICENSE-EXCEPTION) grants the additional permission needed to link
this firmware against Espressif's closed binary components — notably the `esp_audio_codec`
ALAC and AAC decoders, whose license restricts use to Espressif chips.
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) lists the licenses of everything else
that ends up in the firmware.

## Legal

This is an independent project based on protocol analysis. Not affiliated with Apple Inc.
Not guaranteed to work with future iOS or macOS versions. Provided as-is without warranty.
