# Sendspin (experimental)

[Sendspin](https://github.com/Sendspin/sendspin-cpp) is an open multi-room audio protocol: a
server pushes timestamped audio chunks to every player over a WebSocket, and each player
schedules them against a shared clock. This firmware can act as a Sendspin **player**,
sharing the output path, EQ and volume control that AirPlay uses.

It is experimental. PCM and FLAC are decoded. The transport is encrypted, and the badge
can be paired so that it is authenticated too.

## What works

- Discovery: the badge advertises `_sendspin._tcp`
- The full `client/init` → `server/init` → Noise handshake → `server/hello` →
  `client/hello` → `server/activate` sequence
- An **encrypted** transport: Noise `KKpsk2` over Curve25519, ChaCha20-Poly1305 and
  SHA-256, keyed with the Sentinel PSK
- Continuous clock sync, so playback is aligned with the server rather than free-running
- The `player@v1` role: 16- and 24-bit PCM, mono or stereo, 8–192 kHz in, played out as
  44.1 or 48 kHz stereo
- **FLAC**, which is what a lossless server will reach for first and what cuts the
  bandwidth a 44.1 kHz stereo stream needs from about 1.4 Mbit/s to roughly half that
- Stream start, clear and end, including re-anchoring when the server jumps
- The `metadata@v1` role: title, artist, album and progress reach the badge's screen on
  the same event bus AirPlay and Bluetooth use
- Volume and mute: the server can set either, and the badge reports its own back, so a
  change made with the badge's buttons or the web UI shows up in the server's UI
- The `controller@v1` role: the badge's play/pause, next and previous buttons drive the
  server's queue, the way DACP does for AirPlay
- **Two pairing methods**: a **static PIN**, an eight-digit code the badge shows, and the
  **Pairing PSK** the specification requires of every client. Either way the two ends
  agree a long-term key and the connection becomes authenticated rather than merely
  encrypted. See [Pairing](#pairing)
- **In-band re-handshaking**: a server promoting a live connection onto a new key, which
  is what it does the moment pairing finishes, re-runs the Noise handshake inside the
  existing session rather than reconnecting

## What does not

- **The dynamic pairing code.** Only the static code is offered
- **Opus.** On the ESP32 it cannot be decoded in realtime; see [Opus](#opus)
- The artwork and visualizer roles

## How it works

The Sendspin endpoint lives on the existing web server, at `ws://<badge>/sendspin`. No
second HTTP server is started; the endpoint costs one URI handler and two sockets.

```mermaid
flowchart LR
    S[Sendspin server] -- WebSocket --> W[/sendspin endpoint/]
    W -- audio chunks --> D[FLAC decoder]
    D -- PCM --> T[Playout timeline]
    W -- client/time --> C[Clock estimator]
    C -- offset --> R[Render hook]
    T --> R
    R --> O[I2S / DAC]
```

Audio chunks carry a server timestamp. The clock estimator turns the four-timestamp
`client/time` exchange into a local-to-server offset, filtering out samples whose round
trip was slow and fitting a straight line through the rest so it tracks the two crystals
drifting apart. Chunks are decoded if the stream is compressed, then re-cut into fixed
512-frame blocks and filed in a playout timeline by their position on the server's clock.
On every I2S refill the render hook asks where the DAC will actually be when those samples
emerge, converts that to server time, and pulls the matching block.

That is the same machinery AirPlay uses. Sendspin supplies a different clock and a
different transport.

Sendspin gets its own timeline; it does not share AirPlay's. The two are never active at
the same time, but AirPlay's timeline is deliberately never torn down once created, so
sharing it would mean reaching into a buffer the playback task is reading from.

## Opus

Opus is off on the badge (`CONFIG_SENDSPIN_OPUS=n`, the default on the ESP32). It does
not work there: the decoder keeps about 26 KB of state, which on an ESP32 lands in PSRAM,
and a 20 ms stereo packet then takes around 7.7 ms to decode with peaks past realtime.
That starves the task decoding it, the task watchdog fires and the audio breaks up. FLAC
already halves the bandwidth, so little is lost.

## Encryption

Sendspin has no cleartext mode. Only three message types ever travel in the open
(`client/init`, `server/init` and `noise/handshake`); everything after them is a Noise
transport message in a binary WebSocket frame, whose first decrypted byte says what kind
of Sendspin message it holds.

The handshake is `Noise_KKpsk2_25519_ChaChaPoly_SHA256`. Both static keys are known in
advance: the server learns the badge's from the `client_id` in `client/init`, and the
badge learns the server's from the `server_id` in `server/init`. The prologue is the raw
bytes of those two messages, so anything that tampers with them fails the handshake. The
server is the Noise initiator; the badge is the responder.

That leaves the pre-shared key, and the pre-shared key is what decides whether the session
is *authenticated*. Before anyone pairs the badge it has no shared secret with any server,
so it uses the **Sentinel PSK**, a fixed value published in the protocol specification and
known to everybody:

```
psk    = SHA-256("sendspin-sentinel-psk-v1")
psk_id = base64url(SHA-256("sendspin-psk-id-v1" ‖ psk))
```

A Sentinel session is therefore **encrypted and tamper-evident, but not authenticated**:
nothing about it proves the server is the one you meant. That is why the specification only
lets a Sentinel-keyed session do pairing or, if the client asks for it, playback, and why
the badge sets `unpaired_access.enabled` to say that it does. Servers are expected to make
a human approve the device before sending it anything.

If the server names a PSK the badge has never held (usually a stale pairing record on the
server side), the badge logs a warning and answers with the Sentinel anyway. That is the
specification's Sentinel Fallback, and the handshake then either succeeds unpaired or fails
silently, depending on which key the server actually used.

## Pairing

Pairing replaces the Sentinel with a secret both sides hold, so the handshake starts proving
who is on the other end. The badge offers two of the specification's three methods and lets
the server pick: a **static PIN**, which is the one a user interface will normally reach
for, and the **Pairing PSK** every client is required to support.

### Static PIN

On first start the badge draws an eight-digit PIN and keeps it in NVS. Once Sendspin is
running, the badge shows it under **Settings › Streaming › Sendspin**, and the web UI's
Speaker page shows it as **Pairing PIN**. It is also in the boot log, and in
`/api/system/info` as `sendspin_pairing_pin`:

```bash
curl -s http://<badge>/api/system/info | grep pairing_pin
```

Type it into the server when it asks. The two then run a **CPace** PAKE, a balanced
password-authenticated key exchange over Curve25519, which turns those eight digits into
a strong shared key without ever putting them on the wire. An eavesdropper learns nothing,
and an impostor server gets exactly one guess per attempt. The badge wraps its fresh
long-term PSK under a key derived from the PAKE result before sending it, so the PIN, not
the Sentinel-keyed channel, is what protects the handover.

### Pairing PSK

The badge also generates a 32-byte **pairing PSK** from the hardware RNG on first start
and keeps it in NVS. That key plus the badge's public key make up its **pairing token**:

```
payload = client_key (32 bytes) ‖ pairing_psk (32 bytes)
token   = "SP:0" + base32(payload), padding stripped, every '2' rewritten as '9'
```

The result is 107 characters. Read it from the boot log, or from `/api/system/info` as
`sendspin_pairing_token`:

```bash
curl -s http://<badge>/api/system/info | grep pairing_token
```

Paste it into the server. In Music Assistant that is the Sendspin provider's pairing field.
The server then opens a connection keyed with the pairing PSK and activates the `pairing`
activity; the badge checks that this connection really is keyed with the pairing PSK,
generates a fresh 32-byte **long-term PSK**, sends it in `client/pair-finalize`, and stores
the record once the server acknowledges. Every later session with that server uses the
long-term key.

The PIN and the pairing token are credentials: anyone who can read either one can adopt
the badge. Neither is rotated automatically. The badge keeps records for up to four
servers; a fifth pairing evicts the oldest.

### Forgetting servers

There are only four slots, so a badge that has been paired with servers that no longer
exist will start evicting the ones that do. Clear them all with **Forget paired servers**
on the web UI's Speaker page, or:

```bash
curl -X POST http://<badge>/api/sendspin/unpair
```

The badge keeps its identity, its token and its PIN, so any server can pair again.

This only forgets the badge's half. A pairing record lives at both ends, and clearing one
side strands the other: the server keeps offering a PSK the badge can no longer resolve,
the handshake aborts, and neither end reports why. Music Assistant logs that abort at
debug level and then retries forever, so it looks like a badge that has stopped
answering. Unpairing from the **server's** UI is the route that prunes both records.
Prefer it whenever the server is reachable.

Because of that, the endpoint refuses with **409 Conflict** while a server is connected,
which is exactly when the server-side control is available to you. With nothing connected
the request goes through, since that is the case the endpoint exists for. To clear the
records anyway, when you know the server is gone for good:

```bash
curl -X POST 'http://<badge>/api/sendspin/unpair?force=1'
```

### Getting out of a stale pairing

If a server is already stuck in that loop, the badge can escape without anyone editing the
server's store: give it a new identity, with **New identity** on the Speaker page, or:

```bash
curl -X POST http://<badge>/api/sendspin/reset-identity
curl -X POST http://<badge>/api/system/restart
```

The badge's `client_id` is the public half of its Noise static key, and that is what a
server looks its records up by. A fresh key means the server finds nothing, falls back to
the Sentinel, and the handshake succeeds: the badge looks like one it has never seen. The
restart is what re-announces over mDNS; servers generally connect on discovery rather than
retrying a dead address.

The pairing token changes too, because it carries the public key. The PIN does not, and
neither does the pairing PSK, so the second half of the token stays the same. Existing
pairing records are dropped with the old identity, since nothing can reach them again.

The server is left holding a stale record and, usually, a dead player entry. Both are
harmless and both can be removed from the server's own UI once the badge is back.

### Music Assistant

Add the badge with an explicit port, `<ip>:80`: a bare address is assumed to be on
Sendspin's default port and will not connect. Then **approve** the device when Music
Assistant asks. Until you do, it activates the connection with an empty activity set and
no audio will flow. Choosing to pair prompts for the eight-digit PIN.

## Coexistence

Sendspin, AirPlay and [Bluetooth](bluetooth.md) play **one at a time**, since they share
one DMA ring and run off different clocks, but they are not equal. **AirPlay outranks
Sendspin**, so a phone can always take the speaker back:

- Starting an AirPlay session takes the output away from a Sendspin stream. The badge tells
  the server it is **unavailable** and pauses the server's queue, so it stops sending rather
  than being left to work it out from a stalled player
- When the AirPlay session ends, the badge reports itself available again and resumes what
  the server was playing. **Pausing** does not release it: the session is still yours until
  you disconnect or the phone goes away
- The AirPlay services stay running throughout. Only the playback task changes hands, so the
  speaker keeps answering to AirPlay even while Sendspin is streaming
- While a Bluetooth phone is connected, the badge reports itself **unavailable** to the
  Sendspin server, so it is skipped rather than dropped mid-song

The queue is paused rather than just dropped because a player that only reports
`available: false` leaves the server's queue *stopped*, and a stopped queue does not
restart itself when the player comes back. Music Assistant will sit idle indefinitely.
Pausing it through the `controller@v1` role leaves something to resume, which is what the
badge sends when it hands the output back.

## Turning it on

Sendspin is built into every badge build, but it starts **switched off**. Turn it on
under **Settings › Streaming › Sendspin** on the badge, or with the **Sendspin** control
in the Playback card of the web UI's Speaker page.

It **takes effect on the next restart**: the WebSocket endpoint, the mDNS record and the
playout timeline are all built once at startup. While it is off none of that is
allocated. The badge's Streaming page offers **Restart now** while the change waits.

Over HTTP:

```bash
curl -s http://<badge>/api/sendspin/mode
# {"enabled": false, "restart_required": false, "success": true}

curl -s -X POST http://<badge>/api/sendspin/mode \
  -H 'Content-Type: application/json' -d '{"enabled": true}'
# {"success": true, "restart_required": true}

curl -s -X POST http://<badge>/api/system/restart
```

`/api/system/info` reports `sendspin_supported` (compiled in), `sendspin_enabled` (the
saved setting) and `sendspin_active` (whether it is actually running this start). The
pairing PIN and token are only meaningful once it is active.

## Building

| Option | Default | Purpose |
| --- | --- | --- |
| `CONFIG_SENDSPIN_ENABLE` | `y` | Build the player role |
| `CONFIG_SENDSPIN_OPUS` | `n` | Offer Opus as well as FLAC and PCM; see [Opus](#opus) |
| `CONFIG_SENDSPIN_TIMELINE_BLOCKS` | `192` | Playout depth, in 512-frame blocks |
| `CONFIG_SENDSPIN_RX_BUFFER_SIZE` | `32768` | Largest message accepted from the server |
| `CONFIG_SENDSPIN_TIME_SYNC_INTERVAL_MS` | `2000` | Steady-state clock sync interval |

Once enabled at runtime, the defaults cost roughly **448 KB of PSRAM**: 384 KB for about
2.2 seconds of playout timeline, and 64 KB for the receive and reassembly buffers. A
compressed stream takes a further 64 KB of decoder scratch, allocated when the stream
starts and released when it ends.

## Identity

On first start the badge generates a Curve25519 key pair and stores the secret in NVS.
The public key, Base64url encoded, is the `client_id` the server sees, and it is stable
across restarts and app updates. The same key pair is the badge's Noise static key, so
erasing the `sendspin` NVS namespace gives the badge a new identity and invalidates any
pairing a server has recorded for it. The pairing PSK, the static PIN and the pairing
records live in the same namespace, so erasing it also changes the pairing token and the
PIN.

## Caveats

- Until the badge is paired the session is encrypted but **not authenticated**; see
  [Pairing](#pairing). Treat an unpaired badge the way you would treat any other device
  on a network you control
- The service is advertised on **port 80**, the web server's port, with the endpoint path in
  the TXT record. A server that ignores the SRV port and assumes Sendspin's default will not
  find it
- `send_ahead` on each chunk is ignored; the timestamp alone decides when audio plays
- If a chunk arrives after its slot has already been rendered it is dropped, which is
  audible as a gap rather than as drift
- A FLAC chunk's timestamp is not sample-exact. The reference server bills a chunk for one
  encoder block but sends whatever the encoder handed back, so once per stream, when the
  encoder's pipeline fills, a chunk carries two blocks. The badge tolerates 200 ms of
  drift on a compressed stream for that reason, and only re-anchors beyond it; on PCM,
  where the byte count does match the timestamp, the tolerance stays at 1 ms
