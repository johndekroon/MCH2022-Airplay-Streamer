# flow3r badge

The [flow3r](https://flow3r.garden), the Chaos Communication Camp 2023 badge, is an
ESP32-S3 (16 MB flash, 8 MB PSRAM) with a Maxim MAX98091 codec driving two small speakers
and a headphone jack, a 240×240 round display, two three-way shoulder buttons and a ring of
40 LEDs. This build turns it into an AirPlay speaker that shows what is playing.

It installs **next to** the badge's own firmware: the flow3r recovery image and the files
on the badge stay where they are, and the flow3r firmware can be put back at any time.

| | |
| --- | --- |
| Build environment | `flow3r` |
| Audio | MAX98091 over I2S (left-justified, the codec's PLL follows 44.1/48 kHz) |
| Outputs | Speakers, or headphones when something is plugged into the left jack |
| Display | GC9A01 240×240 round, LVGL 9 |
| Bluetooth | — (the ESP32-S3 has no Bluetooth Classic) |
| Updates | Through flow3r recovery mode or USB; no OTA (see below) |

## What you see

![Ready](../assets/flow3r/ready.png){ width=180 }
![Playing](../assets/flow3r/playing.png){ width=180 }
![Volume](../assets/flow3r/volume.png){ width=180 }
![Wi-Fi setup](../assets/flow3r/setup.png){ width=180 }

- **Wi-Fi setup**: until the badge knows a network, it says which access point to join and
  where to go. While it connects, it shows the network it is trying.
- **Ready**: the badge's AirPlay name, its battery level and its IP address. After two
  minutes of nothing the screen goes dark; any button, a connection, a volume change or
  picking the badge up after it lay still for a few seconds lights it again. A screen
  switched off by hand stays off until you switch it on.
- **Now playing**: title, artist and album (accented and Cyrillic titles included), the
  time, and the track progress as a ring around the edge. Long titles scroll. The bottom
  line has the volume and the battery level (red at 15 % and below, a bolt while it
  charges); the information page (hold the app button) has it too, as does the status
  strip of the web UI.
- **Volume**: a gauge over everything when the volume or mute changes, from the badge or
  from the phone. The LED ring fills up to the same level, then fades out.

## Buttons

The shoulder buttons work as on the badge's own firmware: the right one is the "OS" button,
the left one the "app" button. If you swapped them in the flow3r settings, they are swapped
here too.

| | Push left | Push right | Press | Hold 1 s |
| --- | --- | --- | --- | --- |
| **Right** (OS) | volume down | volume up | mute | screen off/on |
| **Left** (app) | previous track | next track | play/pause | information page |

Volume steps repeat while held. The information page shows the network, signal strength,
IP address, output, battery and firmware version; hold the left button again to close it (it also
closes itself after 20 seconds).

!!! note "Skipping tracks from AirPlay 2"

    Play/pause and skipping reach the sender over DACP, which AirPlay 1 senders (and
    Music Assistant) offer. An iPhone or Mac streaming **AirPlay 2** does not: there,
    play/pause mutes the badge instead, and a skip shows *Skip from your phone*.

## Headphones and speakers

Plugging headphones into the **left** jack switches the sound from the speakers to the
headphones; unplugging switches back. The speakers get the flow3r firmware's own EQ (a
bass cut that keeps the small drivers clean, and softer treble); the headphones get none.

Full AirPlay volume corresponds to +14 dB on the speaker amplifier, the maximum the flow3r
firmware allows, and 0 dB on the headphone amplifier (`MAX98091_SPEAKER_GAIN_DB`,
`MAX98091_HEADPHONE_GAIN_DB` in menuconfig). Below that the volume is applied in software,
smoothly. While nothing plays, both outputs are muted, so the speakers do not hiss.

## Battery

While no sender is connected the badge saves what it can without dropping off the network:
Wi-Fi sleeps between the access point's beacons, the codec is switched off, the screen's
panel sleeps once the screen goes dark, and Auracast listens for broadcasts a tenth of the
time instead of half. A sender still finds it and connects as before; while anything plays,
everything is at full power.

`/api/status` reports the battery voltage (`battery.mv`). `scripts/flow3r_battery_log.py`
logs it once a minute; with `--report` it prints how fast it fell (mV per hour) over each
stretch off the charger, which is how one build's battery life compares with another's.

## Wi-Fi

On first boot the badge takes over the Wi-Fi network set up in the **flow3r settings**
(System → Settings → WiFi), if there is one. It reads `settings.json` from the badge's own
storage without changing it. Otherwise, join the `flow3r-AirPlay` network with a phone or
laptop and open <http://192.168.4.1> to pick a network, exactly as on any other board.

A hostname set in the flow3r settings (other than the default `flow3r`) becomes the AirPlay
name; otherwise the badge appears as **flow3r**. Both can be changed in the web UI.

## Auracast (Bluetooth LE Audio broadcasts)

The badge can also play an **Auracast** broadcast: LE Audio sent to anyone nearby, such as
a TV, a phone sharing its audio, or another flow3r or WHY2025 badge. Turn it on in the web
UI under **Speaker → Auracast** ("Play when idle"). It then plays the strongest broadcast it
finds, or the one picked from the list (**Find**), whenever nothing else is playing. AirPlay
and Sendspin always win: starting a session takes the speaker over at once, and ending it
hands it back to the broadcast. For an encrypted broadcast, enter its **Broadcast Code**.

What it handles: LC3 at 8–48 kHz with 7.5 or 10 ms frames, mono, one BIS with two
channels, or two BISes (left and right), unframed or framed, with or without encryption.
Play/pause mutes the broadcast; volume works as for AirPlay; the screen shows its name.

!!! warning "How it works, and why it may stop working"
    The ESP32-S3's Bluetooth controller has no LE Audio support. The receiver
    (`components/le_audio_bis`) hooks into the controller at link time and runs each BIS
    subevent as a periodic sync of its own, in a mode that keeps the payload, steering the
    channel and the event end by hand. It depends on the exact controller library of ESP-IDF
    6.1.0, and the build refuses any other (it checks the library's SHA-256). It is not a
    certified LE Audio implementation.

While a broadcast plays it and Wi-Fi share the radio: the broadcast's first transmissions
take precedence, so the web UI stays reachable but Wi-Fi throughput is lower. A known
problem: while a stereo broadcast plays, AirPlay senders may not find the badge (it does not
answer their mDNS queries).

## Installing

### From the flow3r firmware

1. Build: `pio run -e flow3r` (the image is `.pio/build/flow3r/firmware.bin`).
2. Put the badge in its ROM loader: switch it off, hold the **left** shoulder button and
   switch it on. The screen stays dark.
3. Flash:

    ```bash
    pio run -e flow3r -t upload --upload-port /dev/cu.usbmodemXXXX
    # or directly:
    python3 scripts/flow3r_flash.py --port /dev/cu.usbmodemXXXX .pio/build/flow3r/firmware.bin
    ```

The script checks that the badge has the flow3r recovery layout and that the image fits,
saves a full backup of the badge's flash the first time (`backups/flow3r-<mac>-full.bin`,
16 MB, a few minutes), and writes **only** the app slot at 0x90000. It never writes a
bootloader or partition table.

Once this firmware runs, later flashes do not need the button: esptool resets the badge
into the loader over USB by itself.

!!! danger "Do not use the plain ESP32-S3 instructions"

    `idf.py flash`, the browser installer or any other environment's upload write a
    bootloader and partition table, which removes the flow3r recovery image.

### Without a computer: flow3r recovery mode

The badge's recovery mode can install a firmware file from its own storage:

1. Copy `firmware.bin` to the badge (Disk Mode in the flow3r menu, or in recovery mode).
2. Switch the badge off, hold the **right** shoulder button and switch it on.
3. Choose *Update firmware* and pick the file.

This is also how to update the AirPlay firmware later: there is only one app slot (the
recovery image owns the other), so the web UI's over-the-air update is switched off on this
board.

## Going back to the flow3r firmware

Any of these:

- `python3 scripts/flow3r_flash.py --port /dev/cu.usbmodemXXXX --restore-app` writes the
  original firmware back from the backup made on the first flash.
- Recovery mode (right shoulder button at power-on) → *Update firmware* with a `flow3r.bin`
  from a [flow3r release](https://git.flow3r.garden/flow3r/flow3r-firmware/-/releases).

The flow3r firmware finds its files and settings as it left them.

## How it fits the badge

| Function | Where |
| --- | --- |
| I2C (codec 0x10, port expanders 0x6E/0x6D, BMI270 0x68) | SDA 2, SCL 1 |
| I2S to MAX98091 | MCLK 18, BCLK 10, LRCK 11, DOUT 12 |
| Display (SPI) | CLK 41, MOSI 42, CS 40, DC 38, backlight PWM 46 |
| Display reset, LED supply, charger status | port expander 0x6D |
| Jack switching (audio vs badgelink) | port expander 0x6E |
| Shoulder buttons | pressed: GPIO 0 and 3; sideways: port expander 0x6D |
| LED ring (40 × WS2812) | GPIO 14 |
| Battery voltage | GPIO 9 (1:2 divider) |

Partition layout (set by the flow3r recovery bootloader, unchanged by this firmware):

| Offset | Size | Contents |
| --- | --- | --- |
| 0x9000 | 24 KB | NVS (shared; the AirPlay settings live here) |
| 0x10000 | 512 KB | flow3r recovery |
| 0x90000 | 8 MB | app: the flow3r firmware, or this one |
| 0x890000 | 7.4 MB | the badge's FAT filesystem |

The web UI is built into the firmware (`CONFIG_WEB_UI_EMBEDDED`), since there is no SPIFFS
partition to hold it.

## Building and testing

```bash
pio run -e flow3r
python3 tests/max98091/run.py       # codec setup, checked against the flow3r driver
python3 tests/flow3r_buttons/run.py # shoulder button gestures
python3 tests/flow3r_board/run.py   # settings import, battery, LED gauge, pickup
python3 tests/flow3r_flash/run.py   # the flash script, on a simulated badge
python3 tests/round_ui/run.py       # renders every screen to tests/round_ui/out/
python3 tests/le_audio_bis/run.py   # Auracast: BIS arithmetic, BASE, SDU reassembly
MBEDTLS_PREFIX=... python3 tests/le_audio_crypto/run.py  # BIG encryption (needs Mbed TLS 4)
```

`spikes/le_audio_bis` is a test firmware for the Auracast receiver alone, with a serial
console (`scan`, `play`, `code`, `status`) that measures the decoded audio instead of playing
it.

The round UI test builds LVGL for the host and renders each screen to a PNG with the same
fonts as the badge, failing if anything is drawn outside the circle the panel shows.
