# Troubleshooting

Organised by symptom.

## Start here

```mermaid
flowchart TD
    Q1{"Does the app start<br/>from the launcher?"}
    Q2{"Is the badge on<br/>a network?"}
    Q3{"Does it show up<br/>in the AirPlay menu?"}
    Q4{"Do you hear audio?"}

    OK(["Working"])

    A1["Install or start-up problem"]
    A2["Wi-Fi setup"]
    A3["Network or mDNS problem"]
    A4["Volume or output"]

    Q1 -->|no| A1
    Q1 -->|yes| Q2
    Q2 -->|no| A2
    Q2 -->|yes| Q3
    Q3 -->|no| A3
    Q3 -->|yes| Q4
    Q4 -->|no| A4
    Q4 -->|yes| OK

    classDef bad stroke:#e53935,stroke-width:2px
    classDef good stroke:#26a69a,stroke-width:2px
    class A1,A2,A3,A4 bad
    class OK good
```

Work down that chain. Each stage depends on the one before it, so fixing the earliest
failure often resolves everything after it.

| Where it breaks | Section |
| --- | --- |
| Install or start-up problem | [The app does not start](#the-app-does-not-start) |
| Wi-Fi setup | [The badge does not join my Wi-Fi](#the-badge-does-not-join-my-wi-fi) |
| Network or mDNS problem | [The badge does not appear in AirPlay menus](#the-badge-does-not-appear-in-airplay-menus) |
| Volume or output | [Nothing at all, but the badge shows up](#nothing-at-all-but-the-badge-shows-up-in-airplay) |

## Install and start-up

### The app does not start

1. **Check the install.** `app_push.py` from
   [mch2022-tools](https://github.com/badgeteam/mch2022-tools) must find the badge over
   USB (VID/PID `16d0:0f9a`); on Linux that needs a udev rule giving access to it. See
   [Installing](mch2022.md#installing).
2. **Watch the log.** The app logs on the ESP32's UART, which the RP2040 bridges to the
   first USB serial port (`/dev/ttyACM0` on Linux), at 115200 baud. A crash at start shows
   there.
3. **Check what you pushed.** It must be the `firmware.bin` of a badge build
   (`.pio/build/mch2022-bt/firmware.bin`), not the bootloader or the partition table.

### The launcher is gone

Something flashed this build with `pio run -t upload` or `esptool.py`, which writes over
the launcher. Restore the launcher from the badge team's firmware, then install this app
with `app_push.py`.

## Wi-Fi

### The badge does not join my Wi-Fi

- **2.4 GHz only.** The ESP32 cannot see 5 GHz networks.
- **Set up in the launcher.** The app uses the launcher's network (**Settings › WiFi
  settings** there), read each time it starts.
- **No WPA2-Enterprise.** The app cannot join one, such as the event network; pick
  another in the launcher, for example a phone's hotspot.
- **Wi-Fi switched off.** With **Settings › Streaming › Wi-Fi** off the badge is a
  Bluetooth speaker only, and AirPlay and Sendspin do not start.
- When the network cannot be reached, the badge keeps retrying in the background.

## No sound

### Nothing at all, but the badge shows up in AirPlay

1. **Check the volume and mute.** The footer shows *Muted* or the level; B toggles mute.
   Both the sender's volume and the badge's own apply.
2. **Check the output channel.** With **Settings › Audio › Output channel** on left or
   right only, the badge plays one channel of the music.
3. **Check the equaliser.** A Pro chain with a low or high pass in the wrong place can
   take most of the sound away. **Settings › Audio › Equaliser** shows the curve.
4. **Is Bluetooth connected?** While a phone is connected over Bluetooth, AirPlay is
   stopped.

### Sound from an iPhone but not from a Windows sender

Windows AirPlay senders such as TuneBlade generally speak AirPlay 1 with a realtime ALAC
stream over UDP, which takes a different path through the firmware than AirPlay 2 from
iOS. If it connects but stays silent, try raising the realtime timing threshold; see
[below](#dropouts-crackling-or-stuttering).

Apple Music for Windows only works with the badge in AirPlay 1 mode; see
[Forcing AirPlay v1](airplay-tuning.md#forcing-airplay-v1).

## Playback quality

### Dropouts, crackling or stuttering

Start with the realtime timing threshold, especially on AirPlay 1 / ALAC streams where
there is almost no jitter buffer:

```ini
CONFIG_AIRPLAY_RT_TIMING_THRESHOLD_MS=100
```

The default is 50 ms. Raising it trades slightly looser sync for resilience when the
pipeline stalls. Full explanation in
[AirPlay tuning](airplay-tuning.md#early-and-late-timing-thresholds).

Other things that help:

- **Improve the Wi-Fi signal.** The receiver needs a consistent connection; a marginal
  signal produces exactly this symptom. The About page (Select on the first settings page)
  shows the signal strength.
- **Bluetooth drops out while Wi-Fi is on**: the two share the radio. Switch Wi-Fi off
  in Settings › Streaming if you only use Bluetooth, and look for `Buffer ran dry` in the
  console; see [Bluetooth](bluetooth.md).
- **Turn off cover art** if drop-outs come when a track changes; see
  [Cover art](airplay-tuning.md#cover-art).
- **Clipping on loud tracks** with an EQ boost: turn the volume down. See
  [Software EQ](software-eq.md#how-it-plays).

### Out of sync with a HomePod in multi-room

Multi-room sync relies on PTP timing and is sensitive to network jitter. Sync quality also
varies by sender: different iPhone models have shown different behaviour against the same
receiver. There is no configuration that fully resolves this today.

## Discovery

### The badge does not appear in AirPlay menus

1. **Same network.** The sender and receiver must be on the same subnet. Guest networks
   and client isolation break mDNS.
2. **Is Bluetooth connected?** A Bluetooth connection stops the AirPlay services until it
   ends.
3. **Flush the macOS mDNS cache** if the badge previously crashed. macOS caches AirPlay
   device state and becomes conservative about a device it has seen disappear repeatedly:
   ```bash
   sudo dscacheutil -flushcache
   ```
4. **Check mDNS is not blocked.** Some routers filter multicast between wireless clients.

### A phone cannot find the badge over Bluetooth

- Bluetooth must be on and **Visible for pairing** on, under
  **Settings › Streaming › Bluetooth**.
- The badge hides from Bluetooth while AirPlay or Sendspin is playing, and the radio
  comes back 15 s after that session ends.
- Use the `mch2022-bt` build; `mch2022` has no Bluetooth.

## Building

### Changes to sdkconfig defaults have no effect

A generated `sdkconfig.<env>` is cached in the project root and takes priority. Delete it
and rebuild:

```bash
rm sdkconfig.mch2022-bt
pio run -e mch2022-bt
```

### Wrong ESP-IDF version

The project requires ESP-IDF **v6.1 or newer**. PlatformIO installs the platform and
toolchain pinned in `platformio.ini` on the first build.

## Still stuck?

Collect the serial log at 115200 baud from the first USB serial port, the build
environment you used and the firmware version (on the About page: Select on the
first page of the menu). Serial output makes the difference between a guess and a diagnosis.
