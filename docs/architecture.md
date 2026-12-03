# Architecture

## Signal flow

Audio reaches the badge over Wi-Fi (AirPlay, Sendspin) or Bluetooth, but from the I2S bus
onward every source shares one path.

```mermaid
flowchart LR
    iOS["iPhone / Mac<br/><small>AirPlay</small>"]
    SS["Sendspin server<br/><small>e.g. Music Assistant</small>"]
    BT["Phone / Tablet<br/><small>Bluetooth A2DP</small>"]
    ESP["ESP32"]
    DAC["MS4344 DAC<br/>+ amplifier"]
    OUT["Speaker,<br/>headphone jack"]

    iOS -->|Wi-Fi| ESP
    SS -->|Wi-Fi| ESP
    BT -->|Bluetooth| ESP
    ESP -->|I2S| DAC
    DAC -->|Analog| OUT

    classDef src stroke:#5c6bc0,stroke-width:2px
    classDef out stroke:#26a69a,stroke-width:2px
    class iOS,SS,BT src
    class DAC,OUT out
```

In the emulator build (`mch2022-emu`) the network is QEMU's OpenCores Ethernet instead of
Wi-Fi, and there is no Bluetooth.

## Badge hardware

| Part | Connection |
| --- | --- |
| MS4344 DAC | I2S: MCLK GPIO 0, BCK GPIO 4, WS GPIO 12, data GPIO 13 |
| ILI9341 LCD | SPI: CLK GPIO 18, MOSI GPIO 23, CS GPIO 32, DC GPIO 33, reset GPIO 25 |
| RP2040 | I2C at 0x17 (SDA GPIO 22, SCL GPIO 21); interrupt on GPIO 34 when a button changes |
| iCE40 FPGA | Not used; its chip select (GPIO 27) is held high, and GPIO 26 gives the LCD to the ESP32 |

The RP2040 holds the buttons, the LCD backlight and the battery voltage as registers, in
the register map of the RP2040 firmware the badges run
([mch2022-firmware-rp2040](https://github.com/badgeteam/mch2022-firmware-rp2040)).

## Protocol stack

An AirPlay 2 session is three protocols running side by side. mDNS advertises the
speaker, RTSP carries control, and PTP keeps clocks aligned. Only after HomeKit pairing
completes does audio start flowing.

```mermaid
flowchart TD
    SRC["AirPlay 2 source<br/><small>iPhone, iPad, Mac, Apple TV</small>"]

    MDNS["mDNS<br/><small>discovery</small>"]
    RTSP["RTSP<br/><small>control</small>"]
    PTP["PTP<br/><small>timing</small>"]

    HAP["HAP pairing<br/><small>transient</small>"]

    ALAC["ALAC<br/><small>realtime, UDP</small>"]
    AAC["AAC<br/><small>buffered, TCP</small>"]

    BUF["Timeline<br/>+ scheduler"]
    OUT["I2S output"]

    SRC --> MDNS & RTSP & PTP
    MDNS & RTSP & PTP --> HAP
    HAP --> ALAC & AAC
    ALAC & AAC --> BUF
    BUF --> OUT

    classDef proto stroke:#ffb300,stroke-width:2px
    classDef codec stroke:#ab47bc,stroke-width:2px
    classDef stage stroke:#5c6bc0,stroke-width:2px
    class MDNS,RTSP,PTP proto
    class ALAC,AAC codec
    class BUF,OUT stage
```

AirPlay 1 uses NTP timing instead of PTP and no HomeKit pairing.

## Audio pipeline

Receiver (RTSP) → decode worker → RTP-addressed timeline → scheduler → `audio_output`
(I2S).

The scheduler anchors on the sender's clock (PTP for AirPlay 2, NTP for AirPlay 1),
prerolls, then closes a drift servo against the DMA play position. Two stream types run
through it, and the difference between them is the most important thing to understand
when debugging audio problems.

| Stream | Codec | Transport | Buffering | Timing threshold |
| --- | --- | --- | --- | --- |
| Buffered (AirPlay 2) | AAC | TCP | Deep jitter buffer | 25 ms |
| Realtime (AirPlay 1) | ALAC | UDP | Almost none | 50 ms |

Buffered streams tolerate a tight early/late threshold because the jitter buffer absorbs
network variation. Realtime streams have almost nothing to absorb with, so the same tight
threshold makes them drop out whenever the pipeline stalls, when metadata arrives for
instance. That is why the two have separate settings; see
[AirPlay tuning](airplay-tuning.md#early-and-late-timing-thresholds).

```mermaid
flowchart LR
    RX["Receiver<br/><small>RTSP session</small>"]
    DEC["Decoder<br/><small>ALAC / AAC</small>"]
    TIME{"Timing<br/>check"}
    BUF["Timeline"]
    OUT["audio_output<br/><small>I2S</small>"]
    HOLD["Hold<br/><small>output silence</small>"]
    DROP["Drop frame"]

    RX --> DEC --> TIME
    TIME -->|on time| BUF --> OUT
    TIME -->|too early| HOLD --> BUF
    TIME -->|too late| DROP

    classDef bad stroke:#e53935,stroke-width:2px
    class DROP bad
```

Every source takes the same three steps on its way to the I2S bus: the channel mode
(stereo, left, right or mono), the [software EQ](software-eq.md), and software volume,
since the MS4344 has no volume control of its own. AirPlay and Sendspin reach them
through the playback task, Bluetooth through `audio_output_write_pcm()`.

The playback task pulls through `audio_output_read_source()`, which reads from the AirPlay
receiver until something else is set as the source. That is how Sendspin renders from its
own timeline without touching the AirPlay path.

## I2S signals

| Signal | GPIO | Function |
| --- | --- | --- |
| MCLK | 0 | Master clock, which the MS4344 needs |
| BCK | 4 | Bit clock: 44100 × 16 × 2 = 1.41 MHz |
| WS | 12 | Word select, toggles at the sample rate |
| DATA | 13 | Serial audio data, 16-bit stereo, standard (Philips) I2S |

The clock follows the active source, so a 44.1 kHz and a 48 kHz source each play at their
own rate.

## Runtime coexistence rules

**One source plays at a time.** A Bluetooth connection stops the AirPlay services;
disconnecting starts them again. AirPlay outranks Sendspin: an AirPlay session takes the
output and pauses the Sendspin server's queue, and hands it back when it ends (see
[Sendspin](sendspin.md#coexistence)). While an AirPlay or Sendspin session is active the
badge is hidden from Bluetooth, so a stray phone cannot interrupt playback; once that
audio plays, `bt_coex.c` suspends the Bluetooth radio, and resumes it 15 s after the
session ends.

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle: Idle
    Idle: visible over Bluetooth
    Network: AirPlay or Sendspin session
    Network: Bluetooth hidden, radio suspended while playing
    Bluetooth: Bluetooth session
    Bluetooth: AirPlay stopped, Sendspin told unavailable

    Idle --> Network: session starts
    Network --> Idle: session ends
    Idle --> Bluetooth: phone connects
    Bluetooth --> Idle: phone disconnects
```

**The display task runs on core 0, the playback task on core 1.**

## Source layout

```text
main/
├── main.c                  # NVS, settings, board, display, Wi-Fi/Ethernet, starts the sources
├── settings.c              # NVS persistence
├── audio/
│   ├── audio_receiver.c    # RTSP session manager
│   ├── audio_stream_buffered.c # AirPlay 2 AAC, deep jitter buffer
│   ├── audio_stream_realtime.c # AirPlay 1 ALAC, low-latency UDP
│   ├── audio_decoder.c     # ALAC and AAC decoders
│   ├── audio_decode_worker.c # Decoder task fed from the receive path
│   ├── audio_timeline.c    # RTP-addressed PCM store
│   ├── audio_engine_v2.c   # Owns the epoch, timeline, clock map and scheduler
│   ├── audio_scheduler.c   # Anchor/preroll/play/pause/recover + drift servo
│   ├── audio_clock_map.c   # Sender time ↔ RTP (PTP for AirPlay 2, NTP for AirPlay 1)
│   ├── audio_resample.c    # Sample rate conversion
│   ├── audio_output.c      # I2S output: channel mode → EQ → volume
│   ├── audio_eq.c          # Software EQ
│   ├── audio_delay.c       # Per-output delay
│   └── a2dp_sink.c         # Bluetooth A2DP sink, AVRCP, cover art, paired devices
├── rtsp/                   # RTSP server, handlers, crypto, FairPlay, AirPlay 2 remote control
├── hap/                    # HomeKit pairing: SRP, Ed25519
├── plist/                  # Apple property list parsing
├── sendspin/               # Sendspin player: WebSocket, Noise, pairing, clock, player
├── network/                # Wi-Fi, Ethernet (emulator), mDNS, PTP, NTP, web server, DNS, logs
├── dacp_client.c           # DACP remote commands (AirPlay 1)
├── playback_control.c      # Buttons and menu → the active source; volume and mute
├── playback_events.c       # Per-source playback state, fanned out as an aggregate
└── bt_coex.c               # Suspends Bluetooth while AirPlay or Sendspin plays

components/
├── boards/                 # mch2022/: RP2040 buttons, backlight, battery, launcher Wi-Fi import, exit to launcher
├── display/                # display_ili9341.c; mch2022/: gfx.c, ui.c (screens), menu.c, eq*.c, cover.c, fonts/
├── biquad/                 # Biquad filter designs for the software EQ
└── audio-resampler/        # Sinc resampler

data/www/                   # Web UI, built into the firmware by scripts/gen_www_embedded.py
```

## Testing

The host tests in `tests/<name>/run.py` compile the real code with the host C compiler,
with small mocks where needed; `tests/mch2022_ui/run.py` renders the badge's screens to
PNGs. Everything else needs testing on a badge or in the emulator.
