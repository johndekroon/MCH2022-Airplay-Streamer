// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// MAX98091 register map: the subset the flow3r badge uses. Addresses and bit
// positions follow the datasheet and the flow3r BSP
// (components/flow3r_bsp/flow3r_bsp_max98091_hwregs.h in flow3r-firmware).

#define MAX98091_I2C_ADDR 0x10

#define MAX98091_REG_SOFTWARE_RESET       0x00
#define MAX98091_REG_JACK_STATUS          0x02
#define MAX98091_REG_DAI_INTERFACE        0x06 // quick setup
#define MAX98091_REG_DAC_PATH             0x07 // quick setup
#define MAX98091_REG_LINE_TO_ADC          0x09 // quick setup
#define MAX98091_REG_LINE_INPUT_CONFIG    0x0D
#define MAX98091_REG_INPUT_MODE           0x0F
#define MAX98091_REG_MIC1_INPUT_LEVEL     0x10
#define MAX98091_REG_DIGITAL_MIC_ENABLE   0x13
#define MAX98091_REG_LEFT_ADC_MIXER       0x15
#define MAX98091_REG_RIGHT_ADC_MIXER      0x16
#define MAX98091_REG_SYSTEM_CLOCK         0x1B
#define MAX98091_REG_IO_CONFIGURATION     0x25
#define MAX98091_REG_FILTER_CONFIGURATION 0x26
#define MAX98091_REG_LEFT_HP_MIXER        0x29
#define MAX98091_REG_RIGHT_HP_MIXER       0x2A
#define MAX98091_REG_HP_CONTROL           0x2B
#define MAX98091_REG_LEFT_HP_VOLUME       0x2C
#define MAX98091_REG_RIGHT_HP_VOLUME      0x2D
#define MAX98091_REG_LEFT_SPK_MIXER       0x2E
#define MAX98091_REG_RIGHT_SPK_MIXER      0x2F
#define MAX98091_REG_LEFT_SPK_VOLUME      0x31
#define MAX98091_REG_RIGHT_SPK_VOLUME     0x32
#define MAX98091_REG_JACK_DETECT          0x3D
#define MAX98091_REG_INPUT_ENABLE         0x3E
#define MAX98091_REG_OUTPUT_ENABLE        0x3F
#define MAX98091_REG_DSP_FILTER_ENABLE    0x41
#define MAX98091_REG_BIAS_CONTROL         0x42
#define MAX98091_REG_DAC_CONTROL          0x43
#define MAX98091_REG_ADC_CONTROL          0x44
#define MAX98091_REG_DEVICE_SHUTDOWN      0x45
#define MAX98091_REG_EQ_FIRST             0x46 // 7 bands x 5 coeffs x 3 bytes
#define MAX98091_REG_EQ_LAST              0xAE
#define MAX98091_REG_REVISION_ID          0xFF

// Revision IDs a MAX98091 answers with (a MAX98090 reads 0x4x).
#define MAX98091_REVISION_MIN 0x50
#define MAX98091_REVISION_MAX 0x5F

// SOFTWARE_RESET
#define MAX98091_SWRESET (1 << 7)

// JACK_STATUS: both sense lines high means nothing is plugged in.
#define MAX98091_JKSNS (1 << 1)
#define MAX98091_LSNS  (1 << 2)

// Quick DAI interface: slave, left-justified (the format flow3r runs).
#define MAX98091_DAI_LJ_SLAVE (1 << 2)

// Quick DAC path: DAC to speaker.
#define MAX98091_DAC_PATH_DIG2SPK (1 << 5)

// SYSTEM_CLOCK: PSCLK = 1, PCLK = MCLK (MCLK must be 10-20 MHz).
#define MAX98091_PSCLK_DIV1 (1 << 4)

// FILTER_CONFIGURATION: music mode, AHPF and DHPF (DC blocking).
#define MAX98091_FILTER_MUSIC_DC_BLOCK \
  ((1 << 7) | (1 << 6) | (1 << 5) | (1 << 2))

// HP/SPK mixers: bit 0 is the left DAC, bit 1 the right DAC.
#define MAX98091_MIX_LEFT_DAC  (1 << 0)
#define MAX98091_MIX_RIGHT_DAC (1 << 1)

// HP_CONTROL: route the headphone mixers (not the DAC directly).
#define MAX98091_HP_MIXHP_LRSEL ((1 << 5) | (1 << 4))

// Volume registers: bit 7 mutes, the low bits are the gain step.
#define MAX98091_VOLUME_MUTE     (1 << 7)
#define MAX98091_SPK_VOLUME_MASK 0x3F
#define MAX98091_HP_VOLUME_MASK  0x1F

// OUTPUT_ENABLE: HP L/R, SPK L/R and both DACs.
#define MAX98091_OUTPUT_DACS 0x03
#define MAX98091_OUTPUT_ALL  0xF3

// DEVICE_SHUTDOWN: SHDN = 1 runs the device.
#define MAX98091_DEVICE_RUN (1 << 7)

// JACK_DETECT: JDETEN.
#define MAX98091_JDETEN (1 << 7)

// DSP_FILTER_ENABLE: bit 0 runs the 7-band playback EQ.
#define MAX98091_EQ_ENABLE (1 << 0)
