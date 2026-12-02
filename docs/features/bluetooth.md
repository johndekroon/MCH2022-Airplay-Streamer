# Bluetooth A2DP

ESP32-based boards can receive audio over **Bluetooth Classic A2DP**, letting any phone,
tablet or laptop stream music without an Apple device. The receiver appears as a standard
Bluetooth speaker with AVRCP metadata and volume control.

!!! warning "ESP32 only"

    Bluetooth Classic exists only on the original ESP32. The ESP32-S3, S2 and C5 have
    Bluetooth LE or nothing at all, so A2DP is not available there. The generic `esp32s3`
    build contains no Bluetooth support. The [flow3r badge](../boards/flow3r.md#auracast-bluetooth-le-audio-broadcasts)
    build uses the S3's Bluetooth LE radio to receive Auracast broadcasts instead; it
    cannot pair with a phone like an A2DP speaker.

The Bluedroid stack is used for A2DP. It is very tight on both RAM and flash, which is why
Bluetooth builds are separate environments rather than being enabled everywhere.

## How it works

- AirPlay and Bluetooth coexist in the firmware but are **mutually exclusive at runtime**
- When a Bluetooth device connects, AirPlay is suspended automatically
- When it disconnects, AirPlay resumes
- Bluetooth discoverability is disabled during an active AirPlay session, so a stray phone
  cannot interrupt playback
- AVRCP provides volume sync and track metadata (artist, title, album) for the display
- The phone's volume is applied on the DAC where it has a volume control, and otherwise
  in software, where the bottom of the phone's slider is silence
- Bluetooth volume is saved to NVS and restored on reconnect
- Audio goes through the same channel mode and [software EQ](software-eq.md) as AirPlay

The [coexistence state diagram](../reference/architecture.md#runtime-coexistence-rules)
shows how the two protocols hand off to each other.

## Pairing

The device advertises the same name as your AirPlay device name, which you set in the web
interface. Pairing uses a fixed PIN, `05032026` by default, configurable under
**Bluetooth Configuration** in `menuconfig`.

Secure Simple Pairing (SSP) can optionally be enabled for Bluetooth 2.1+ devices, which
uses numeric confirmation instead of a PIN. On its own it accepts every request. With
`CONFIG_BT_SSP_CONFIRM_ON_DEVICE` a request waits until the board answers it
(`bt_a2dp_sink_pairing_pending()` / `bt_a2dp_sink_pairing_reply()`), so a board with a
screen and a button can show the number and let the user confirm it.

## Codecs

By default the Bluedroid stack decodes SBC, the codec every A2DP device has. A board can
also offer **AAC** by setting `CONFIG_BT_A2DP_USE_EXTERNAL_CODEC`,
`CONFIG_BT_A2DP_CODEC_AAC_ENABLED` and `CONFIG_BT_A2DP_SEP_NUM_MAX=2`: the stack then hands
over the encoded frames, and `a2dp_sink.c` decodes both AAC and SBC with esp_audio_codec.
An iPhone sends AAC (256 kbit/s) when it is offered, which sounds clearly better than its
SBC. The decoder runs on its own task, whose stack costs about 6 KB of internal RAM.

## Build environments

| Environment | Board | Features |
| --- | --- | --- |
| `squeezeamp-bt` | SqueezeAMP | AirPlay + Bluetooth |
| `esparagus-audio-brick-bt` | Esparagus Audio Brick, ESP32 revision | AirPlay + Bluetooth + Ethernet |
| `esparagus-louder-bt` | Esparagus Louder | AirPlay + Bluetooth |
| `esp32wrover-dev` | Freenove ESP32-WROVER | AirPlay + Bluetooth, 4 MB flash |
| `smartamp` | SmartAmp | AirPlay + Bluetooth, 4 MB flash |

Bluetooth is enabled by layering `config/sdkconfig.defaults.bt` onto a board's defaults. To add it
to a [custom board](../boards/custom.md), include that file in your
`SDKCONFIG_DEFAULTS` chain.

Boards sold in both an ESP32 and an ESP32-S3 revision — the
[Esparagus Audio Brick](../boards/esparagus-audio-brick.md) and Louder — have a `-bt`
environment for the ESP32 one only. There is nothing to enable on the S3 revision.

## Buttons over Bluetooth

Unlike AirPlay, [hardware buttons](buttons.md) work fully over Bluetooth regardless of
protocol settings, because AVRCP passthrough carries play/pause and track-skip commands
natively.
