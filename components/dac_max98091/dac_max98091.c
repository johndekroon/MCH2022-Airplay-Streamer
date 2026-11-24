// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file dac_max98091.c
 * @brief Maxim MAX98091 codec driver (flow3r badge)
 *
 * Implements dac_ops_t for the MAX98091 on the flow3r badge. The register
 * setup is the one the flow3r firmware runs (left-justified I2S slave, PCLK =
 * MCLK, DAC to the speaker and headphone mixers), so the codec sees exactly
 * what it does under the badge's own firmware.
 *
 * Volume: AirPlay's level is applied in software (CONFIG_DAC_CONTROLS_VOLUME
 * is off for this driver). The codec holds one fixed gain per output and the
 * volume hook only mutes, at the bottom of the AirPlay range. The outputs are
 * also muted while nothing plays, so the speaker amplifier's noise floor is
 * not audible in a quiet room.
 *
 * Outputs: headphones in the left jack mute the speakers, and the speaker EQ
 * (a bass cut that keeps the small drivers out of distortion, plus two
 * treble shelves) is only switched in while the speakers play.
 */

#include "dac_max98091.h"
#include "max98091_regs.h"

#include "board_utils.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <stddef.h>
#include <string.h>

static const char TAG[] = "MAX98091";

#define I2C_SPEED_HZ   400000
#define AIRPLAY_MIN_DB (-30.0f)

// Two identical jack readings in a row before switching outputs, so a plug
// half way in does not bounce the audio between the two.
#define JACK_STABLE_READS 2

typedef struct {
  uint8_t raw;
  float db;
} gain_step_t;

// Speaker amplifier gain steps, loudest first (datasheet table, as used by
// the flow3r firmware).
static const gain_step_t s_speaker_steps[] = {
    {0x3F, +14.0f}, {0x3E, +13.5f}, {0x3D, +13.0f}, {0x3C, +12.5f},
    {0x3B, +12.0f}, {0x3A, +11.5f}, {0x39, +11.0f}, {0x38, +10.5f},
    {0x37, +10.0f}, {0x36, +9.5f},  {0x35, +9.0f},  {0x34, +8.0f},
    {0x33, +7.0f},  {0x32, +6.0f},  {0x31, +5.0f},  {0x30, +4.0f},
    {0x2F, +3.0f},  {0x2E, +2.0f},  {0x2D, +1.0f},  {0x2C, +0.0f},
    {0x2B, -1.0f},  {0x2A, -2.0f},  {0x29, -3.0f},  {0x28, -4.0f},
    {0x27, -5.0f},  {0x26, -6.0f},  {0x25, -8.0f},  {0x24, -10.0f},
    {0x23, -12.0f}, {0x22, -14.0f}, {0x21, -17.0f}, {0x20, -20.0f},
    {0x1F, -23.0f}, {0x1E, -26.0f}, {0x1D, -29.0f}, {0x1C, -32.0f},
    {0x1B, -36.0f}, {0x1A, -40.0f}, {0x19, -44.0f}, {0x18, -48.0f},
};

// Headphone amplifier gain steps, loudest first. The flow3r table lists
// 0x06 twice; the -47 dB step is 0x05.
static const gain_step_t s_headphone_steps[] = {
    {0x1F, +3.0f},  {0x1E, +2.5f},  {0x1D, +2.0f},  {0x1C, +1.5f},
    {0x1B, +1.0f},  {0x1A, +0.0f},  {0x19, -1.0f},  {0x18, -2.0f},
    {0x17, -3.0f},  {0x16, -4.0f},  {0x15, -5.0f},  {0x14, -7.0f},
    {0x13, -9.0f},  {0x12, -11.0f}, {0x11, -13.0f}, {0x10, -15.0f},
    {0x0F, -17.0f}, {0x0E, -19.0f}, {0x0D, -22.0f}, {0x0C, -25.0f},
    {0x0B, -28.0f}, {0x0A, -31.0f}, {0x09, -34.0f}, {0x08, -37.0f},
    {0x07, -40.0f}, {0x06, -43.0f}, {0x05, -47.0f}, {0x04, -51.0f},
    {0x03, -55.0f}, {0x02, -59.0f}, {0x01, -63.0f}, {0x00, -67.0f},
};

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

typedef struct {
  bool active;
  float b0, b1, b2, a1, a2;
} eq_band_t;

// The flow3r speaker EQ, designed at 48 kHz. An inactive band passes the
// signal through unchanged (b0 = 1, everything else 0).
static const eq_band_t s_speaker_eq[7] = {
    // Soft bass cut below 250 Hz: the speakers cannot go lower, so the
    // energy only burns power and adds distortion at high volume.
    {true, 0.9772156736254444f, -1.9544313472508887f, 0.9772156736254444f,
     -1.953907993635898f, 0.9549547008658794f},
    {false, 0, 0, 0, 0, 0},
    // First-order high shelf at 1.4 kHz / -4.5 dB to mellow the top.
    {true, 0.6166445890142367f, -0.5128578910861306f, 0.0f,
     -0.8962133020718939f, 0.0f},
    // High shelf at 9 kHz / -9 dB against fizz.
    {true, 0.6263246182012638f, -0.12458371255457386f, 0.0f,
     -0.49825909435330995f, 0.0f},
    {false, 0, 0, 0, 0, 0},
    {false, 0, 0, 0, 0, 0},
    {false, 0, 0, 0, 0, 0},
};

typedef struct {
  uint8_t reg;
  uint8_t val;
} reg_val_t;

// Codec setup, written after the software reset. This is the flow3r
// firmware's sequence (flow3r_bsp_max98091_init() with line-in through,
// headset gain and input selection at their boot values), with the outputs
// muted before the device is brought out of shutdown.
static const reg_val_t s_init_seq[] = {
    {MAX98091_REG_DEVICE_SHUTDOWN, 0x00},
    {MAX98091_REG_SYSTEM_CLOCK, MAX98091_PSCLK_DIV1},
    {MAX98091_REG_FILTER_CONFIGURATION, MAX98091_FILTER_MUSIC_DC_BLOCK},
    {MAX98091_REG_DAI_INTERFACE, MAX98091_DAI_LJ_SLAVE},
    {MAX98091_REG_DAC_PATH, MAX98091_DAC_PATH_DIG2SPK},
    // Needed by the flow3r firmware for its ADC path; kept so the codec
    // state matches it.
    {MAX98091_REG_LINE_TO_ADC, 1 << 6},
    {MAX98091_REG_IO_CONFIGURATION, 0x03},  // SDOUT, SDIN
    {MAX98091_REG_BIAS_CONTROL, 0x01},      // bandgap bias
    {MAX98091_REG_DAC_CONTROL, 0x01},       // high performance
    {MAX98091_REG_INPUT_ENABLE, 0x1F},      // mic bias, line amps, ADCs
    {MAX98091_REG_LINE_INPUT_CONFIG, 0x0C}, // IN3 -> line A, IN4 -> line B
    {MAX98091_REG_ADC_CONTROL, 0x03},
    {MAX98091_REG_DIGITAL_MIC_ENABLE, 0x00},
    {MAX98091_REG_INPUT_MODE, 0x01}, // IN5/IN6 -> MIC1
    // DAC only into the speaker and headphone mixers (no line-in through).
    {MAX98091_REG_LEFT_SPK_MIXER, MAX98091_MIX_LEFT_DAC},
    {MAX98091_REG_RIGHT_SPK_MIXER, MAX98091_MIX_RIGHT_DAC},
    {MAX98091_REG_HP_CONTROL, MAX98091_HP_MIXHP_LRSEL},
    {MAX98091_REG_LEFT_HP_MIXER, MAX98091_MIX_LEFT_DAC},
    {MAX98091_REG_RIGHT_HP_MIXER, MAX98091_MIX_RIGHT_DAC},
    {MAX98091_REG_MIC1_INPUT_LEVEL, 0x34}, // headset mic at 0 dB
    {MAX98091_REG_DIGITAL_MIC_ENABLE, 0x30},
    {MAX98091_REG_LEFT_ADC_MIXER, 0x00},
    {MAX98091_REG_RIGHT_ADC_MIXER, 0x00},
    // Muted until the first PLAYING, so bringing the amplifiers up does not
    // pass a click or the noise floor to the speakers.
    {MAX98091_REG_LEFT_SPK_VOLUME, MAX98091_VOLUME_MUTE},
    {MAX98091_REG_RIGHT_SPK_VOLUME, MAX98091_VOLUME_MUTE},
    {MAX98091_REG_LEFT_HP_VOLUME, MAX98091_VOLUME_MUTE},
    {MAX98091_REG_RIGHT_HP_VOLUME, MAX98091_VOLUME_MUTE},
    {MAX98091_REG_OUTPUT_ENABLE, MAX98091_OUTPUT_DACS},
    {MAX98091_REG_DEVICE_SHUTDOWN, MAX98091_DEVICE_RUN},
    {MAX98091_REG_OUTPUT_ENABLE, MAX98091_OUTPUT_ALL},
    {MAX98091_REG_DSP_FILTER_ENABLE, 0x00},
    {MAX98091_REG_JACK_DETECT, MAX98091_JDETEN},
};

static i2c_master_dev_handle_t s_dev = NULL;
static SemaphoreHandle_t s_mutex = NULL;

static max98091_output_t s_output = MAX98091_OUTPUT_SPEAKER;
static max98091_output_t s_jack_candidate = MAX98091_OUTPUT_SPEAKER;
static int s_jack_reads = 0;

static bool s_powered = false;        // DAC_POWER_ON
static bool s_level_muted = false;    // volume at the bottom of the range
static bool s_clock_paused = false;   // between on_i2s_stopping and _started
static bool s_outputs_enabled = true; // dac_enable_speaker()
static bool s_shut_down = false;      // DAC_POWER_OFF: SHDN, a few uA

static uint8_t s_speaker_step = 0;
static uint8_t s_headphone_step = 0;

// Last values written to the volume registers; 0xFF = unknown, so the next
// apply always writes.
static uint8_t s_written_speaker = 0xFF;
static uint8_t s_written_headphone = 0xFF;

static uint8_t gain_step(const gain_step_t *steps, size_t count, float db,
                         float *actual_db) {
  // The table runs loudest first: walk up from the quietest step and take
  // the first one that reaches the target.
  for (size_t i = count; i-- > 0;) {
    if (steps[i].db >= db) {
      if (actual_db) {
        *actual_db = steps[i].db;
      }
      return steps[i].raw;
    }
  }
  if (actual_db) {
    *actual_db = steps[0].db;
  }
  return steps[0].raw;
}

uint8_t max98091_speaker_step(float db, float *actual_db) {
  return gain_step(s_speaker_steps, ARRAY_LEN(s_speaker_steps), db, actual_db);
}

uint8_t max98091_headphone_step(float db, float *actual_db) {
  return gain_step(s_headphone_steps, ARRAY_LEN(s_headphone_steps), db,
                   actual_db);
}

void max98091_eq_coefficient(float value, uint8_t out[3]) {
  // Truncated toward zero like the flow3r firmware, so both write the same
  // bytes for the same filter.
  int32_t fixed = (int32_t)(value * (float)(1 << 20));
  uint32_t bits = (uint32_t)fixed;
  out[0] = (uint8_t)((bits >> 16) & 0xFF);
  out[1] = (uint8_t)((bits >> 8) & 0xFF);
  out[2] = (uint8_t)(bits & 0xFF);
}

static esp_err_t reg_write(uint8_t reg, uint8_t val) {
  esp_err_t err = board_i2c_write(s_dev, reg, &val, 1);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "write 0x%02X=0x%02X failed: %s", reg, val,
             esp_err_to_name(err));
  }
  return err;
}

static esp_err_t reg_read(uint8_t reg, uint8_t *val) {
  return board_i2c_read(s_dev, reg, val, 1);
}

static esp_err_t write_eq_coefficients(void) {
  uint8_t reg = MAX98091_REG_EQ_FIRST;
  for (size_t band = 0; band < ARRAY_LEN(s_speaker_eq); band++) {
    const eq_band_t *eq = &s_speaker_eq[band];
    const float coeffs[5] = {
        eq->active ? eq->b0 : 1.0f, eq->active ? eq->b1 : 0.0f,
        eq->active ? eq->b2 : 0.0f, eq->active ? eq->a1 : 0.0f,
        eq->active ? eq->a2 : 0.0f,
    };
    for (size_t c = 0; c < 5; c++) {
      uint8_t bytes[3];
      max98091_eq_coefficient(coeffs[c], bytes);
      for (size_t b = 0; b < 3; b++) {
        esp_err_t err = reg_write(reg++, bytes[b]);
        if (err != ESP_OK) {
          return err;
        }
      }
    }
  }
  return ESP_OK;
}

// Push mute/gain state to the codec. Caller holds s_mutex.
static void apply_outputs_locked(void) {
  bool audible =
      s_powered && !s_level_muted && !s_clock_paused && s_outputs_enabled;
  bool speaker_on = audible && s_output == MAX98091_OUTPUT_SPEAKER;
  bool headphone_on = audible && s_output == MAX98091_OUTPUT_HEADPHONES;

  uint8_t speaker = s_speaker_step | (speaker_on ? 0 : MAX98091_VOLUME_MUTE);
  uint8_t headphone =
      s_headphone_step | (headphone_on ? 0 : MAX98091_VOLUME_MUTE);

  if (speaker != s_written_speaker) {
    bool ok = reg_write(MAX98091_REG_LEFT_SPK_VOLUME, speaker) == ESP_OK;
    ok = (reg_write(MAX98091_REG_RIGHT_SPK_VOLUME, speaker) == ESP_OK) && ok;
    s_written_speaker = ok ? speaker : 0xFF;
  }
  if (headphone != s_written_headphone) {
    bool ok = reg_write(MAX98091_REG_LEFT_HP_VOLUME, headphone) == ESP_OK;
    ok = (reg_write(MAX98091_REG_RIGHT_HP_VOLUME, headphone) == ESP_OK) && ok;
    s_written_headphone = ok ? headphone : 0xFF;
  }
}

// The EQ shapes the shared DAC path, so it only runs for the speakers.
// Caller holds s_mutex.
static void apply_eq_locked(void) {
  reg_write(MAX98091_REG_DSP_FILTER_ENABLE,
            s_output == MAX98091_OUTPUT_SPEAKER ? MAX98091_EQ_ENABLE : 0);
}

// Decode the jack sense lines. Returns false for a reading that means
// neither (a plug on its way in or out).
static bool read_jack(max98091_output_t *output) {
  uint8_t status = 0;
  if (reg_read(MAX98091_REG_JACK_STATUS, &status) != ESP_OK) {
    return false;
  }
  switch (status & (MAX98091_LSNS | MAX98091_JKSNS)) {
  case MAX98091_LSNS | MAX98091_JKSNS:
    *output = MAX98091_OUTPUT_SPEAKER; // nothing plugged in
    return true;
  case 0:              // headphones
  case MAX98091_JKSNS: // headset (headphones with a microphone)
    *output = MAX98091_OUTPUT_HEADPHONES;
    return true;
  default:
    return false;
  }
}

static esp_err_t max98091_init(void *i2c_bus) {
  if (i2c_bus == NULL) {
    ESP_LOGE(TAG, "No I2C bus");
    return ESP_ERR_INVALID_ARG;
  }
  if (s_mutex == NULL) {
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
      return ESP_ERR_NO_MEM;
    }
  }

  esp_err_t err = board_i2c_add_device((i2c_master_bus_handle_t)i2c_bus,
                                       MAX98091_I2C_ADDR, I2C_SPEED_HZ, &s_dev);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to add I2C device: %s", esp_err_to_name(err));
    return err;
  }

  uint8_t revision = 0;
  err = reg_read(MAX98091_REG_REVISION_ID, &revision);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "No codec at 0x%02X: %s", MAX98091_I2C_ADDR,
             esp_err_to_name(err));
    board_i2c_remove_device(s_dev);
    s_dev = NULL;
    return err;
  }
  if (revision < MAX98091_REVISION_MIN || revision > MAX98091_REVISION_MAX) {
    ESP_LOGW(TAG, "Unexpected revision 0x%02X (not a MAX98091?)", revision);
  } else {
    ESP_LOGI(TAG, "MAX98091 revision 0x%02X", revision);
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);

  // The reset leaves the outputs muted; start from the matching state.
  s_powered = false;
  s_level_muted = false;
  s_clock_paused = false;
  s_outputs_enabled = true;
  s_shut_down = false; // the init sequence ends running

  // The reset is not acknowledged reliably while it happens, so its result
  // is not checked.
  (void)reg_write(MAX98091_REG_SOFTWARE_RESET, MAX98091_SWRESET);
  vTaskDelay(pdMS_TO_TICKS(10));

  for (size_t i = 0; i < ARRAY_LEN(s_init_seq) && err == ESP_OK; i++) {
    err = reg_write(s_init_seq[i].reg, s_init_seq[i].val);
  }
  if (err == ESP_OK) {
    err = write_eq_coefficients();
  }
  if (err != ESP_OK) {
    board_i2c_remove_device(s_dev);
    s_dev = NULL;
    xSemaphoreGive(s_mutex);
    ESP_LOGE(TAG, "Codec setup failed: %s", esp_err_to_name(err));
    return err;
  }
  s_written_speaker = MAX98091_VOLUME_MUTE;
  s_written_headphone = MAX98091_VOLUME_MUTE;

  float speaker_db = 0.0f;
  float headphone_db = 0.0f;
  s_speaker_step = max98091_speaker_step((float)CONFIG_MAX98091_SPEAKER_GAIN_DB,
                                         &speaker_db);
  s_headphone_step = max98091_headphone_step(
      (float)CONFIG_MAX98091_HEADPHONE_GAIN_DB, &headphone_db);

  // Start on the speaker and let dac_max98091_poll_jack() decide: straight
  // after JDETEN is set the status reads "headphones" with nothing plugged
  // in. Both outputs stay muted until something plays, so the first polls
  // settle it before a sound is made.
  s_output = MAX98091_OUTPUT_SPEAKER;
  s_jack_candidate = s_output;
  s_jack_reads = 0;

  apply_eq_locked();
  apply_outputs_locked();
  xSemaphoreGive(s_mutex);

  ESP_LOGI(TAG, "Codec ready: speaker %+.1f dB, headphones %+.1f dB",
           speaker_db, headphone_db);
  return ESP_OK;
}

static esp_err_t max98091_deinit(void) {
  if (s_dev == NULL) {
    return ESP_OK;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_powered = false;
  apply_outputs_locked();
  esp_err_t err = board_i2c_remove_device(s_dev);
  s_dev = NULL;
  s_written_speaker = 0xFF;
  s_written_headphone = 0xFF;
  xSemaphoreGive(s_mutex);
  return err;
}

static void max98091_set_volume(float volume_db) {
  if (s_dev == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_level_muted = volume_db <= AIRPLAY_MIN_DB;
  apply_outputs_locked();
  xSemaphoreGive(s_mutex);
}

// With no session at all the whole codec is shut down: its amplifiers, DAC,
// ADCs and mic bias otherwise draw several mA off the battery for nothing.
// The registers keep their values, and the outputs are muted on either side
// of the switch, so it makes no click. STANDBY (paused) keeps it running for
// a quick resume.
static void max98091_set_power_mode(dac_power_mode_t mode) {
  if (s_dev == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  bool shut = mode == DAC_POWER_OFF;
  if (!shut && s_shut_down &&
      reg_write(MAX98091_REG_DEVICE_SHUTDOWN, MAX98091_DEVICE_RUN) == ESP_OK) {
    s_shut_down = false;
  }
  s_powered = mode == DAC_POWER_ON;
  apply_outputs_locked();
  if (shut && !s_shut_down &&
      reg_write(MAX98091_REG_DEVICE_SHUTDOWN, 0) == ESP_OK) {
    s_shut_down = true;
  }
  xSemaphoreGive(s_mutex);
}

static void max98091_on_i2s_stopping(void) {
  if (s_dev == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_clock_paused = true;
  apply_outputs_locked();
  xSemaphoreGive(s_mutex);
}

static void max98091_on_i2s_started(uint32_t sample_rate_hz) {
  if (s_dev == NULL) {
    return;
  }
  // The codec is an I2S slave with NI = 0, so its PLL locks to LRCLK at any
  // standard rate on its own.
  ESP_LOGI(TAG, "I2S running at %lu Hz", (unsigned long)sample_rate_hz);
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_clock_paused = false;
  apply_outputs_locked();
  xSemaphoreGive(s_mutex);
}

static void max98091_enable_speaker(bool enable) {
  if (s_dev == NULL) {
    return;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_outputs_enabled = enable;
  apply_outputs_locked();
  xSemaphoreGive(s_mutex);
}

bool dac_max98091_poll_jack(void) {
  if (s_dev == NULL) {
    return false;
  }
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  bool changed = false;
  max98091_output_t seen;
  if (read_jack(&seen)) {
    if (seen != s_jack_candidate) {
      s_jack_candidate = seen;
      s_jack_reads = 1;
    } else if (s_jack_reads < JACK_STABLE_READS) {
      s_jack_reads++;
    }
    if (s_jack_reads >= JACK_STABLE_READS && s_jack_candidate != s_output) {
      s_output = s_jack_candidate;
      // Mute the old output before the EQ changes under it.
      apply_outputs_locked();
      apply_eq_locked();
      changed = true;
      ESP_LOGI(TAG, "Output: %s",
               s_output == MAX98091_OUTPUT_SPEAKER ? "speaker" : "headphones");
    }
  }
  xSemaphoreGive(s_mutex);
  return changed;
}

max98091_output_t dac_max98091_get_output(void) {
  return s_output;
}

const dac_ops_t dac_max98091_ops = {
    .init = max98091_init,
    .deinit = max98091_deinit,
    .set_volume = max98091_set_volume,
    .set_power_mode = max98091_set_power_mode,
    .on_i2s_stopping = max98091_on_i2s_stopping,
    .on_i2s_started = max98091_on_i2s_started,
    .enable_speaker = max98091_enable_speaker,
    .enable_line_out = NULL,
};
