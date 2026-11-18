# flow3r reference codec driver

Unmodified copies of the flow3r badge's MAX98091 driver and the headers it
includes, from
[flow3r-firmware](https://git.flow3r.garden/flow3r/flow3r-firmware)
v1.3.0 (commit `f09f89736`), `components/flow3r_bsp/`. They are licensed
under the GNU Lesser General Public License v3.0 (see `COPYING.LESSER` in that
repository).

`tests/max98091/run.py` compiles `flow3r_bsp_max98091.c` against a recording
I2C mock and checks that `components/dac_max98091` leaves the codec in the
same state as the badge's own firmware does. Nothing here is linked into the
firmware.
