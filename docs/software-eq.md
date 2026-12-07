# Software EQ

The MS4344 DAC has no DSP of its own, so the ESP32 does the filtering. The EQ has two
channels of 15 biquad sections each, plus a level and a mute per output. It is always
built in, and the badge's **Equaliser** menu edits it, with the filter designs in
`components/biquad`.

## What it applies to

Every source goes through it: AirPlay, Sendspin and [Bluetooth](bluetooth.md). Each takes
the same three steps on its way to I2S: the channel mode, then the EQ, then software
volume. The channel mode is **Settings › Audio › Output channel**.

A flat chain with the levels at 0 dB leaves the audio bit for bit as it was.

## The Equaliser menu

**Settings › Audio › Equaliser** on the badge shows the mode that plays; A opens its page.
There are four modes, and Select steps from one to the next and round again:

- **Off**: the audio plays as it is. This is where a new badge starts.
- **Basic**: bass (a shelf at 120 Hz), mid (a peak at 1 kHz, Q 0.7) and treble (a shelf
  at 6 kHz), ±12 dB each, with *Reset to flat*.
- **Advanced**: a 15-band graphic EQ on the ISO 2/3-octave centres from 25 Hz to 16 kHz,
  ±12 dB each. Left and right pick a band, up and down set its gain.
- **Pro**: the 15 filter sections themselves; see below.

Gains move in half-dB steps; holding the joystick moves them faster. Basic and Advanced
play on both channels alike. The mode and its settings are saved to NVS when you leave the
equaliser, and the badge plays them again after a restart.

### One mode plays at a time

The modes do not stack. Each keeps its own settings, and only the mode that is selected
plays: switching with Select replaces the whole chain with that mode's. So a bass boost in
Basic and a bass cut in Advanced never meet; you hear the one whose page you left the
equaliser on, and the Equaliser row says which. The others stay as you set them, ready for
when you switch back, so Off is also a quick way to compare with and without.

## Pro

![The Pro page and its filter editor](images/eq-pro.png)

Pro edits the 15 sections the EQ is built from, one by one. It is for what the other modes
cannot do: a narrow cut at one resonance, a high pass under a small speaker, a different
tuning per channel.

**The page** shows the response of the whole chain, from 20 Hz to 20 kHz, with 0 dB
dashed; the curve shows ±12 dB and runs along the edge beyond that. Under it:

- **Channel**: *Both* (one chain for both channels), *Left* or *Right*; left and right
  change it. Moving away from *Both* starts the right channel as a copy of what both
  played, so the two can then part ways; *Left* and *Right* each show and edit their own
  chain. Back on *Both*, the left chain plays on both channels again; leaving *Both* once
  more copies it over the right one, so a separate right tuning does not survive a round
  trip through *Both*.
- **The filters**, numbered 1 to 15, four in view: each with its type and a summary
  (frequency, and gain or slope). Unused ones say *Off*. A opens one.

**The filter editor** shows the response of that one filter and its settings. Up and down
move between them, skipping those that do not apply to the type; left and right change the
value. B goes back to the list.

| Setting | For | Range |
| --- | --- | --- |
| **Type** | all | Off, Peaking, Bass shelf, Treble shelf, Low pass, High pass |
| **Slope** | low and high pass | Butterworth 1 (6 dB/octave); Butterworth 2, Bessel 2, Linkwitz-Riley 2 (12 dB/octave); Variable Q |
| **Frequency** | all but Off | 20 Hz to 20 kHz, in twelfths of an octave |
| **Gain** | peaking and shelves | ±15 dB in half-dB steps |
| **Q** | peaking, and a pass with Variable Q | 0.3 to 10 |

What the types do:

- **Peaking** lifts or cuts a band around the frequency. **Q** sets how wide: 0.7 spans
  about two octaves, 4 about a third of one. A narrow cut tames a single boomy note.
- **Bass shelf** and **Treble shelf** lift or cut everything below or above the frequency,
  like Basic's bass and treble.
- **Low pass** and **High pass** let through what is below or above the frequency and roll
  the rest off. The slope sets how: Butterworth 2 is the flattest up to the corner, Bessel 2
  rounds it off more gently, Linkwitz-Riley 2 is 6 dB down at the corner so a low and a high
  pass at the same frequency add up flat again, which is what a crossover needs. Variable Q
  makes the corner's shape adjustable: above 0.7 it bumps up before rolling off.

Picking a pass from Off or a peak starts it at a crossover's usual corner: a high pass at
80 Hz, a low pass at 8 kHz, both Linkwitz-Riley 2. A filter that was never used starts at
1 kHz.

The order of the filters makes no difference to the sound: sections in series add their
responses up, whatever the order.

## How it plays

- **Boosts play at full level.** Most music is mastered with some headroom, so a boost
  usually plays clean. A track mastered close to full scale can clip where the curves
  boost; the volume is applied before the output is rounded, so turning it down cures
  that.
- **Edits are heard at once, without a mute.** Sections that stay in the chain keep
  running through an edit, and level changes fade over a few milliseconds. A section
  newly added to a playing chain can still tick as it starts.
- **Both rates are ready.** Corners are designed for 44.1 and 48 kHz whenever the tuning
  changes, so a source switching the clock between them costs nothing. Any other rate is
  designed when the clock gets there.
