# le_audio_bis: Auracast receive on a controller without ISO support

The ESP32-S3's Bluetooth controller (RivieraWaves RW-BLE 5.0, `libbtdm_app_flash.a`) has
no isochronous channels. This component receives BISes anyway, by running each wanted
(BIS, subevent) pair as a periodic sync of its own and bending that sync until it behaves
like a BIS receiver. Everything below was read from the disassembly of ESP-IDF 6.1.0's
library (Ghidra and `xtensa-esp32s3-elf-objdump`). None of it is a public API, which is
why `CMakeLists.txt` refuses any other library (SHA-256).

| File | What |
| --- | --- |
| `bis_ctrl.c` | The controller hooks: sub-syncs, channel per event, ending events, PDU ring |
| `bis_sink.c` | Scan, periodic sync, BASE and BIGInfo, sub-sync lifecycle, LC3 decode |
| `bis_crypt.c` | BIG encryption: GSK (h7/h6/h8) and CCM per PDU, on PSA crypto |
| `bis.c`, `base.c`, `sdu.c` | Pure code: BIS arithmetic, BASE, SDU reassembly (host-tested) |
| `hci.c` | A minimal HCI over VHCI |

## What it relies on

**Link-time hooks.** With `CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY` the controller links from
`libbtdm_app_flash.a`, so calls between its objects go through the linker. `-Wl,--wrap`
puts `bis_ctrl.c` in front of four of them:

- `r_lld_sync_start_eco`: records the host's own periodic sync (activity, clock accuracy).
- `r_lld_rxdesc_check_hack`: every received packet. It does three things:
  - takes the BIGInfo out of the train's ACAD;
  - starts the sub-syncs;
  - copies each BIS PDU into the ring.
- `r_ke_msg_send`: swallows the reports and stop indications of the sub-syncs. llm never
  allocated those activities. It also frees a report's EM receive buffer, or the pool runs
  dry after about ten packets.
- `r_sch_prog_push`: every event as it is set up. It does four things:
  - sets the channel of our events;
  - starts the timer that ends them;
  - keeps their coexistence priority high;
  - routes their end-of-event callback through us.

**Sub-syncs.** Activities `BT_CTRL_BLE_MAX_ACT - 4` up, which llm hands out last.
`lld_sync_start` gets a crafted `struct sync_info` (22 bytes):

- u16 offset, u8 units, u8 adjust, u16 interval, u8 chm[5], u8 sca;
- u8 aa[4], u8 crcinit[3], a pad byte, u16 event counter;
- reference time = the AUX_SYNC_IND + (n-1)·BIS_Spacing + k·Sub_Interval, in half-µs.

**Exchange memory.** Activity n's control structure (CS) is at EM `0x400 + n·0x5a`, mapped
with `r_emi_get_mem_addr_by_offset`. The fields used:

| CS field | Meaning |
| --- | --- |
| +0, bits 4:0 | Format. The sync format (0x0A) does not store the payload of a non-AUX PDU. The RX test format (0x1D) does, so the sub-syncs are switched to it. |
| +22 | HOPCNTL: bits 15:14 hardware hopping, 5:0 the channel. The RX test format does not hop, so the channel of each event is computed here (CSA#2, per subevent). |

RX descriptors are at EM `0x1000 + 20·i`; the current one is `p_lld_env[0xd8]`.

| Offset | Field |
| --- | --- |
| +2 | Status |
| +4 | Header and length |
| +6 | Rate, channel, RSSI |
| +8, +10 | CLKN |
| +12 | Fine count |
| +16 | Extended header |
| +18 | EM offset of the data |

**Ending events.** In the RX test format the radio listens until told to stop: RWBLECNTL
(`0x60031000`) bit 26, as `lld_test_stop` does. We set it in three cases:

- after a packet;
- from an ISR timer at the packet's deadline;
- when stopping, while one of our events runs.

The bit is cleared again in our end-of-event callback. **Left set, it ends the next event of
any activity, and a non-test-format event then stops the core on an FSM error**
(`BLE assert rwble.c 507`, error 0x00400020).

**Status bits.** The hardware flags a PDU type the format does not expect: status bit 5.
`lld_sync`'s packet check drops anything with a bit of `0x603d` set, so the sync would
never establish. The hook clears that bit for good packets. It also presents the header as
an empty AUX_SYNC_IND (type 7, length 1), since `lld_sync` asserts on any other type.

**Coexistence.** `lld_sync` lowers a sync's coexistence priority (PTI) once it receives
packets. With Wi-Fi up, the BIS then loses 5 of 6 events. Before each event, `env+0x65 = 1`
and `r_lld_sync_scan_dynamic_pti_process(env, 0)` put it back. This is not done:

- while Wi-Fi scans or associates, which then fails;
- for repetitions in a two-BIS stream, where it would cost Wi-Fi its beacons.

`lld_sync` environment fields used:

| Offset | Field |
| --- | --- |
| +0x20 | Cancel callback |
| +0x40 | Interval (half-slots) |
| +0x44, +0x48 | Anchor |
| +0x4a | Event counter |
| +0x65 | High-priority flag |

## Testing

- `tests/le_audio_bis`: BIS access address, CRC init, CSA#2 for BIS subevents (spec sample
  data), BIGInfo, BASE, SDU reassembly.
- `tests/le_audio_crypto`: AES-CMAC (RFC 4493), h6/h7 (Core spec samples), CCM with a
  4-octet tag (NIST SP 800-38C), and a whole BIS PDU.
- `spikes/le_audio_bis`: a console firmware that runs the sink without the AirPlay firmware
  and measures the decoded audio (level, frequency).
