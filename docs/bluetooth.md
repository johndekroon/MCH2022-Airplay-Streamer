# Bluetooth A2DP

The `mch2022-bt` build receives audio over **Bluetooth Classic A2DP**, so any phone,
tablet or laptop can play to the badge without an Apple device. The badge appears as a
standard Bluetooth speaker with AVRCP metadata, cover art and volume control.

The Bluedroid stack is used for A2DP. It is tight on both RAM and flash; the settings in
`config/sdkconfig.defaults.bt` keep it to one connection and move what they can to PSRAM.
The `mch2022` and `mch2022-emu` builds leave Bluetooth out.

## How it works

- AirPlay and Bluetooth are in the same firmware but **one plays at a time**.
- When a Bluetooth device connects, the AirPlay services stop; when it disconnects, they
  start again.
- While an AirPlay or Sendspin session is active, the badge is hidden from Bluetooth, so a
  stray phone cannot interrupt playback. Once that audio plays, the Bluetooth radio is
  suspended so Wi-Fi has the air to itself; it comes back 15 s after the session ends.
- AVRCP provides track metadata (title, artist, album) and, from a phone that offers it,
  cover art for the display.
- The phone's volume is applied in software, mapped onto −30 to 0 dB; the bottom of the
  phone's slider is silence. It is saved to NVS when the phone disconnects.
- Audio goes through the same channel mode and [software EQ](software-eq.md) as AirPlay.
- Wi-Fi and Bluetooth share one radio. Even idle, Wi-Fi gets it in fixed slices, and the
  phone's packets then arrive in clumps. So Wi-Fi goes off while a Bluetooth device is
  connected (AirPlay is stopped then anyway) and back on after it disconnects.
- The badge starts playing once 60 ms is buffered. If the buffer runs dry it fills up
  again first, and the console logs `Buffer ran dry`. A burst after a stall would leave
  the buffer fuller from then on, so the badge watches its lowest level over every 2 s
  and plays any surplus over 30 ms away, 3 ms at a time with a crossfade. It reports
  110 ms of delay to the phone, which keeps video in sync.
- `A2DP_STATS` (top of `a2dp_sink.c`) logs the buffer each second, and when a click after
  silence will sound, for measuring the delay end to end.

The [coexistence diagram](architecture.md#runtime-coexistence-rules) shows how the
sources hand off to each other.

## Pairing

The badge uses the speaker name, set in the settings menu, as its
Bluetooth name. A new name applies at once.

Pairing uses Secure Simple Pairing with numeric comparison
(`CONFIG_BT_SSP_ENABLED`, `CONFIG_BT_SSP_CONFIRM_ON_DEVICE`). When a phone pairs, the
badge shows the six-digit number the phone shows. A (or pressing the joystick) pairs, B
refuses. A device too old for SSP gets the fixed legacy PIN, `05032026` by default
(`CONFIG_BT_PIN_CODE`).

## Settings

The **Streaming › Bluetooth** page of the badge's settings menu has:

- **Bluetooth** on or off. Switched off, a connected phone is dropped and the radio stays
  suspended. Bluetooth and Wi-Fi cannot both be off.
- **Visible for pairing**. Off, new phones cannot find the badge; paired ones can still
  connect. The setting is saved.
- **Paired devices**, the connected one first. Each can be disconnected or forgotten. A
  forgotten device has to pair again to play.

There is no Connect. A phone connects itself in a second and picks AAC, while a
connection the badge dials waits 20 s in ESP-IDF's stack and ends up on SBC.

The names of paired devices are kept in NVS as they pair. A device whose name the badge
has not stored shows its address until it connects.

## Codecs

The badge offers **AAC** as well as SBC (`CONFIG_BT_A2DP_USE_EXTERNAL_CODEC`,
`CONFIG_BT_A2DP_CODEC_AAC_ENABLED`, `CONFIG_BT_A2DP_SEP_NUM_MAX=2`): the stack hands over
the encoded frames, and `a2dp_sink.c` decodes both AAC and SBC with esp_audio_codec. An
iPhone sends AAC (256 kbit/s) when it is offered, which sounds clearly better than its
SBC. The decoder runs on its own task, whose stack costs about 6 KB of internal RAM.

## Buttons

Play/pause, previous, next and the volume go to the phone as AVRCP passthrough commands,
so the badge's buttons work the same with any Bluetooth source.
