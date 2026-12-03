# Software EQ

The MS4344 DAC has no DSP of its own, so the ESP32 does the filtering. The EQ has two
channels of 15 biquad sections each, plus a level and a mute per output. It is always
built in. Two things edit it: the badge's **Equaliser** menu and the web UI's
**Equaliser** page (`/bq`). Both use the filter designs in `components/biquad`.

## What it applies to

Every source goes through it: AirPlay, Sendspin and [Bluetooth](bluetooth.md). Each takes
the same three steps on its way to I2S: the channel mode, then the EQ, then software
volume. The page's input routing is that same channel mode, so setting one sets the
other.

A flat chain with the levels at 0 dB leaves the audio bit for bit as it was.

## The Equaliser menu

**Settings › Audio › Equaliser** on the badge has three modes. Select steps from one to
the next.

- **Simple**: bass (shelf at 120 Hz), mid (peak at 1 kHz) and treble (shelf at 6 kHz),
  with *Reset to flat*.
- **Advanced**: a 15-band graphic EQ on the ISO 2/3-octave centres from 25 Hz to 16 kHz.
- **Pro**: the 15 sections themselves, with the response curve. Each section has a type
  (peaking, bass or treble shelf, low or high pass, band pass, notch, phase shift), slope,
  frequency, gain and Q, as the type allows. The sections apply to both channels, or to
  the left or right one on its own.

Gains move in half-dB steps, up to ±12 dB in Simple and Advanced and ±15 dB in Pro.
Simple and Advanced play on both channels alike. The mode and its settings are saved to
NVS when you leave the equaliser, and the badge plays them again after a restart.

## The web page

The `/bq` page edits the same chains: **Apply** to hear an edit, plus a 15-band graphic
EQ, a crossover builder and a fit to a measurement. Things to know:

- **One DAC, two outputs.** A is the left channel and B the right.
- **Only the menu saves the chains.** At start the badge plays what its Equaliser menu
  holds, so an edit made on the page lasts until the next restart, or until the menu
  changes the EQ. The page's **Commit to flash** fails on the badge: it writes to a
  filesystem the badge does not have.
- **Boosts play at full level.** Most music is mastered with some headroom, so a boost
  usually plays clean. A track mastered close to full scale can clip where the curves
  boost; the volume is applied before the output is rounded, so turning it down cures
  that. The page shows how far the curves boost at their highest point.
- **Edits are heard at once, without a mute.** Sections that stay in the chain keep
  running through an edit, and level changes fade over a few milliseconds. A section
  newly added to a playing chain can still tick as it starts.
- **Both rates are ready.** Corners are designed for 44.1 and 48 kHz whenever the tuning
  changes, so a source switching the clock between them costs nothing. Any other rate is
  designed when the clock gets there.

Levels, mutes and the per-output delay (up to 2 ms, in whole samples) are saved to NVS as
soon as they change.
