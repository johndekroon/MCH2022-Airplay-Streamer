# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

AirPlay receiver app for the MCH2022 badge (ESP32-WROVER-E, 16 MB flash, 8 MB PSRAM, MS4344 I2S DAC, ILI9341 320x240 LCD, RP2040 co-processor for buttons, backlight and battery). AirPlay 1/2 (ALAC, AAC), Bluetooth A2DP sink (SBC, AAC, AVRCP cover art), Sendspin, a software EQ, its own UI and settings menu on the LCD, and a web UI. Based on rbouteiller/airplay-esp32, cut down to this one device.

**It is an AppFS app, never a flash image.** The badge launcher's bootloader starts it from AppFS. Install with mch2022-tools `app_push.py <bin> airplay "AirPlay receiver" 1 --run`; never `pio -t upload`/`idf.py flash`, which would overwrite the launcher, and never flash the bootloader or partition table the build makes. `components/boards/partitions-mch2022.csv` only tells the build how much room the app has. NVS is the launcher's too, so it is never erased; `CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED` is set because ESP-IDF's write guard aborts for an app that runs from AppFS. No OTA. The app returns to the launcher with a restart (`mch2022_exit_to_launcher()`); to restart into the app itself use `board_restart()`, because the launcher treats a plain `esp_restart()` of a running app as a crash and boots itself.

## Build

ESP-IDF >= 6.1. PlatformIO installs the pinned platform and toolchain.

```bash
pio run -e mch2022-bt              # the app (default env)
pio run -e mch2022-bt -t menuconfig
```

| Environment | Notes |
|---|---|
| `mch2022-bt` | The app: AirPlay, Bluetooth A2DP, Sendspin |
| `mch2022` | Same without Bluetooth |
| `mch2022-emu` | For the badge emulator (`emu/` in the workspace): QEMU's OpenCores Ethernet (`CONFIG_ETH_USE_OPENETH`) instead of Wi-Fi, no Bluetooth |

Sdkconfig defaults are layered via `cmake_extra_args` (left-to-right override): `config/sdkconfig.defaults` → `.bt` → `.mch2022` → `.emu`. **After changing a defaults file, delete the generated `sdkconfig.<env>`** or PlatformIO keeps the old config. Local variants: `config/sdkconfig.user.<name>` + `user_platformio.ini` (both gitignored), e.g. a build with `CONFIG_BOARD_TEST_HOOKS=y`, which adds `POST /api/test/action` (body: the action name, e.g. `next`) to press buttons over HTTP.

PlatformIO never runs build-time custom commands, so generated sources (`www_embedded.c` from `data/www`, the fonts as C arrays) are written at CMake configure time with `execute_process`.

## Architecture

```
main/
├── main.c                  # NVS, settings, board, display, Wi-Fi/Ethernet, starts the sources
├── settings.c              # NVS persistence (name, Wi-Fi, volumes, radios, EQ trims, ...)
├── audio/
│   ├── audio_receiver.c    # RTSP session manager — buffered (AAC) and realtime (ALAC) streams
│   ├── audio_decoder.c / audio_decode_worker.c
│   ├── audio_timeline.c    # RTP-addressed PCM store
│   ├── audio_engine_v2.c   # Owns the epoch, timeline, clock map and scheduler
│   ├── audio_scheduler.c   # Anchor/preroll/play/pause/recover + drift servo
│   ├── audio_clock_map.c   # Sender time ↔ RTP (PTP for AP2, NTP for AP1)
│   ├── audio_resample.c    # 44.1 → 48 kHz when that output rate is chosen
│   ├── audio_output.c      # I2S output: channel mode → software EQ → volume
│   ├── audio_eq.c          # Software EQ (/bq page, the menu's Equaliser)
│   ├── audio_delay.c       # Per-output delay
│   └── a2dp_sink.c         # Bluetooth A2DP sink, AVRCP, cover art, paired-device list
├── rtsp/ hap/ plist/       # AirPlay protocol, HomeKit pairing, property lists
├── sendspin/               # Sendspin player role (WebSocket on the web server, Noise)
├── network/                # wifi.c, ethernet.c (emulator only), mdns, ptp/ntp, web_server.c, dns_server.c, log_stream.c
├── dacp_client.c           # Remote control of the AirPlay sender
├── playback_control.c      # Buttons and menu → the active source; local volume and mute
├── playback_events.c       # Per-source playback state, fanned out as an aggregate
└── bt_coex.c               # Suspends Bluetooth and frees its DRAM while AirPlay plays

components/
├── boards/                 # board_common.h interface; mch2022/: RP2040 buttons, backlight, battery, BNO055 orientation, launcher Wi-Fi import, exit to launcher
├── display/                # display_ili9341.c (panel, state, redraws changed rows); mch2022/: gfx.c, ui.c (screens), menu.c, eq*.c, cover.c, fonts/
├── biquad/                 # Biquad designs (PPC3 formulas) for the software EQ
└── audio-resampler/        # Sinc resampler
```

## Key Conventions

- **PSRAM is not optional**: the jitter buffer, the AAC decoder's scratch, the timeline and the display frame live there.
- **Task stacks stay in internal RAM** (`main/spiram_task.h`): flash operations disable the cache, so a stack in SPIRAM trips `esp_task_stack_is_sane_cache_disabled()`. Large *local* buffers are the opposite problem: `CONFIG_ESP_MAIN_TASK_STACK_SIZE` is 3584 bytes, so anything of that order belongs in a `heap_caps_calloc(..., MALLOC_CAP_SPIRAM)` allocation.
- **Internal DRAM is the binding constraint** with Wi-Fi and the BT controller resident; `main.c` logs it per startup stage (`log_dram()`).
- **Display**: an RGB565 frame in PSRAM drawn by `mch2022/gfx.c` + `mch2022/ui.c` with Saira Condensed (`scripts/gen_mch2022_fonts.py`), only changed rows redrawn (`ui_damage()`). The panel's cool cast is corrected on the way out (`PANEL_GAMMA`/`PANEL_GAIN_*`), so the frame and host PNGs keep the design's colours. `CONFIG_ESP32_REV_MIN_3` drops the PSRAM cache workaround. The backlight is an RP2040 register (`board_display_backlight()`). Upside down (BNO055 accelerometer, `board_display_upside_down()`) the display task resends the frame with MADCTL turned 180° and the board swaps the joystick directions (`mch2022_buttons_turn_over()`); the frame itself is never rotated.
- **Web UI**: pages in `data/www` are built into the firmware (`scripts/gen_www_embedded.py`) and served through `STATIC_FILES` in `web_server.c`. Each loads `/shell.js` first, which draws the navigation, the status strip (polls `/api/status`), the restart banner and the log drawer, and gives pages `Shell.get/post` (one request at a time: the server has few sockets), `Shell.info()`, `Shell.tick()` and `Shell.refresh()`. A setting that needs a restart belongs in the `restart` list of `status_handler`.
- **Audio pipeline**: receiver → decode worker → RTP-addressed timeline → scheduler → `audio_output`. The scheduler anchors on the sender's clock (PTP for AirPlay 2, NTP for AirPlay 1), prerolls, then closes a drift servo against the DMA play position.
- **One processing path to I2S**: every source goes through `process_pcm()` in `audio_output.c` — channel mode, the software EQ, then software volume (the MS4344 has none). AirPlay and Sendspin get it from the playback task; Bluetooth calls `audio_output_write_pcm()`. The gain comes from `playback_control_output_volume_q15()`: AirPlay's session level, otherwise the local level and mute.
- **Output source indirection**: the playback task pulls through `audio_output_read_source()` (`audio_output_common.c`), which defaults to `audio_receiver_read` until something calls `audio_output_set_source()`. That is how Sendspin renders from its own engine without touching the AirPlay path.
- **Source priority**: Bluetooth suspends AirPlay while connected; AirPlay outranks Sendspin. `audio_receiver_set_format()`/`audio_receiver_end_session()` drive an edge-triggered activity callback into `main.c`, which calls `sendspin_set_output_available()`. The release is deliberately *not* on `audio_receiver_stop()`, which also runs for a stream-level TEARDOWN — a pause. A takeover also sends the Sendspin server a `pause` and the release a `play`, because a stopped queue never restarts itself.
- **Sendspin**: compiled in, but `settings_sendspin_enabled()` gates `sendspin_init()`, defaults to off and only takes effect on a restart, so it costs nothing until switched on. PCM and FLAC (no Opus on the ESP32: decoding starves the httpd task). It owns a *separate* `audio_engine_v2_t`; chunks are re-cut into fixed 512-frame blocks. A gap in delivery is not a reason to re-anchor — only a rewind rebuilds the map.
- **Sendspin has no cleartext mode.** Only `client/init`, `server/init` and `noise/handshake` travel in the open as text frames; everything after is a Noise transport message in a binary frame. `sendspin_noise.c` implements `Noise_KKpsk2_25519_ChaChaPoly_SHA256` on libsodium (server initiates). The prologue is the raw wire bytes of the two init messages. Without pairing the PSK is the spec's Sentinel value. In a PSK pattern every `e` token does `MixHash` then `MixKey`, and `MixKey`/`MixKeyAndHash` reset the nonce counter. Nothing may leave the client between `client/init` and the first `server/activate`.
- **Bluetooth**: bonds from `esp_bt_gap_get_bond_device_list`, names in NVS namespace `bt_names`. Hidden from pairing = connectable but not discoverable. Cover art over AVRCP: connect the cover-art OBEX channel on `REMOTE_FEATURES_EVT`, then re-request metadata — the handle is only sent once it is up. No outgoing connect: with one ACL the controller refuses to page, and with two an iPhone stalls the AVDTP open for ~20 s.

## Code Quality

**Formatting**: clang-format 22.1.4, LLVM style, 2-space indent, 80 columns (`scripts/format.sh`, `--check` in CI).

**Linting**: clang-tidy (`scripts/lint.sh`, needs an ESP-IDF environment; it lints the `mch2022-bt` and `mch2022-emu` configurations).

**Pre-commit hook**: `git config core.hooksPath .githooks` — formats staged C/H files, runs clang-tidy when `build/compile_commands.json` exists.

**CI** (`.github/workflows/ci.yml`): formatting and every host test, clang-tidy, then builds `mch2022-bt` and `mch2022-emu` with `idf.py` and uploads the app binaries.

**Host tests**: `for t in tests/*/run.py; do python3 "$t"; done`. Each compiles the real code with the host C compiler and small mocks: PTP filter, EQ, biquad shapes, resend tracker, binary plists, scheduler, timeline, per-output delay, Wi-Fi reconnect, the AirPlay 2 event channel (`rtsp_remote`, needs libsodium via pkg-config and local sockets), the badge's buttons and orientation, and its screens: `tests/mch2022_ui/run.py` renders every screen to PNGs in `tests/mch2022_ui/out/` with the real fonts, failing if anything is drawn in the side margins. `tests/bq_page/run.py` needs Node.js: it lifts the filter code out of `data/www/bq.html` and checks the page draws exactly what the firmware designs.

**Hatchery**: `hatchery/` holds the icon (`scripts/gen_hatchery_icon.py`) and the description; `scripts/hatchery_bundle.py` checks a `mch2022-bt` binary (this app, fits, not `-dirty`) and writes `main.bin`, `icon.png`, `README.md` for the upload form. CI uploads that folder as the `hatchery` artifact. See `docs/hatchery.md`.

**Testing on the badge**: `scripts/serial_log.py` keeps a timestamped console log (the ESP32 console is the first of the badge's two USB serial ports). `scripts/airplay_send.py <ip> --make-pause-test x.wav` plays a WAV through pyatv. A Mac pausing a realtime stream keeps sending digital silence, so 3 s of exact zeros count as a pause (`track_realtime_silence()` in `audio_stream.c`).
