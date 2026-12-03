# AirPlay tuning

Timing and metadata options live under **MCH2022 AirPlay receiver → AirPlay Protocol**
in `menuconfig` (`pio run -e mch2022-bt -t menuconfig`), or as lines in a
`config/sdkconfig.defaults.*` file. The defaults suit most setups; change these only if
you hear drop-outs.

## Cover art

The badge build receives cover art (`CONFIG_ENABLE_AIRPLAY_ARTWORK=y` in
`config/sdkconfig.defaults.mch2022`) and shows it on the now-playing screen. Track title,
artist, album and progress are always received.

With the option off, the receiver drops artwork type `1` from its advertised `md` TXT
record so senders do not send cover art at all, and ignores any that arrives anyway.
Pulling artwork over the RTSP connection can stall the audio pipeline, especially on
unbuffered AirPlay 1 / realtime streams, so turning it off is worth a try if you hear
drop-outs when a track changes.

## Early and late timing thresholds

The timing engine holds frames that arrive early, outputting silence until their scheduled
play time, and drops frames that arrive late. The threshold controls how much slack is
allowed before a frame is held or dropped.

Buffered AirPlay 2 streams (AAC) have a deep jitter buffer and can use a tight threshold.
Unbuffered realtime streams (ALAC over UDP) have almost no buffer, so a tight threshold
causes audible drop-outs whenever the pipeline stalls, when metadata arrives for example.

| Option | Default | Applies to |
| --- | --- | --- |
| `CONFIG_AIRPLAY_TIMING_THRESHOLD_MS` | 25 ms | Buffered streams (AAC) |
| `CONFIG_AIRPLAY_RT_TIMING_THRESHOLD_MS` | 50 ms | Unbuffered realtime streams (ALAC) |

The buffered threshold must stay well above the I2S DMA ring's own jitter (about ±3 ms)
plus PTP filter excursions. Steady-state accuracy comes from the drift servo, not from a
tight threshold, so lowering it does not improve sync; it only makes drop-outs more
likely.

If you still hear drop-outs on AirPlay 1 / realtime playback, increase
`CONFIG_AIRPLAY_RT_TIMING_THRESHOLD_MS`, at the cost of slightly looser sync.

## Forcing AirPlay v1

Classic AirPlay v1 makes the receiver advertise itself as a plain RAOP receiver. Reasons
to do this:

- **Apple Music for Windows.** It is a RAOP-only sender and refuses any device that
  advertises the `_airplay._tcp` service, reporting that the device "is not compatible
  with this version of AMPLibraryAgent". The device still appears in its picker and it
  still opens an RTSP connection: it sends `OPTIONS` with an `Apple-Challenge` and then
  walks away.
- **Other software that only speaks AirPlay 1.**
- **The sender's volume slider.** When the sender offers DACP, which iOS does in v1 mode,
  a volume change on the badge also moves the slider on the sender. Without DACP the
  badge's play/pause and skips still reach an AirPlay 2 sender over its event channel,
  but its volume buttons change the badge's level only.

The mode is saved in NVS, so no rebuild is needed. Pick it on the badge under
**Settings › Streaming › AirPlay**, or on the web UI's Speaker page under **AirPlay**,
then restart the app. The mDNS records and the RTSP listening port are both built at
startup, so the change only takes effect on the next start.

In v1 mode the receiver mirrors a classic RAOP advertisement: no `_airplay._tcp`
service, a shairport-sync-style `_raop._tcp` TXT record, `Server: AirTunes/105.1` on RTSP
responses, and RTSP on port 5000 instead of 7000.

It costs you AirPlay 2 features: HomeKit pairing, encrypted transport and multi-room sync.

There is no setting that keeps both senders happy. The deciding factor for Apple Music is
the presence of `_airplay._tcp` alone: a receiver publishing a fully classic `_raop._tcp`
TXT record on port 5000 is still refused while that service is up, and starts working the
moment it is withdrawn. iOS needs the same service to negotiate AirPlay 2, and a device
publishes one advertisement, so the mode is a real either/or.
