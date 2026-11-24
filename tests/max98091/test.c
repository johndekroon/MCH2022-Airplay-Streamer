// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mocks.h"
#include "dac.h"
#include "dac_max98091.h"
#include "max98091_regs.h"

#include "flow3r_bsp_max98091.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Mocks
// ---------------------------------------------------------------------------

typedef struct {
  uint8_t reg;
  uint8_t val;
} write_t;

#define LOG_MAX 1024

static int bus_token, device_token, mutex_token;
static bool device_live, locked;

// The codec under our driver.
static uint8_t regs[256];
static bool written[256];
static write_t log_[LOG_MAX];
static int log_len;
static int fail_write_at = -1; // index into log_ of a write that fails
static bool fail_revision;
static uint8_t revision = 0x51;
static uint8_t jack_status = MAX98091_LSNS | MAX98091_JKSNS;

// The codec under the flow3r firmware's driver.
static uint8_t ref_regs[256];
static write_t ref_log[LOG_MAX];
static int ref_len;

const char *esp_err_to_name(esp_err_t err) {
  (void)err;
  return "mock error";
}

void mock_log(const char *tag, const char *format, ...) {
  (void)tag;
  (void)format;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
  return &mutex_token;
}

int xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t timeout) {
  assert(mutex == &mutex_token && timeout == portMAX_DELAY);
  assert(!locked);
  locked = true;
  return 1;
}

int xSemaphoreGive(SemaphoreHandle_t mutex) {
  assert(mutex == &mutex_token && locked);
  locked = false;
  return 1;
}

void vTaskDelay(uint32_t ticks) {
  (void)ticks;
}

esp_err_t board_i2c_add_device(i2c_master_bus_handle_t bus, uint8_t address,
                               uint32_t speed, i2c_master_dev_handle_t *dev) {
  assert(bus == &bus_token && address == MAX98091_I2C_ADDR);
  assert(speed > 0 && speed <= 400000);
  assert(!device_live);
  device_live = true;
  *dev = &device_token;
  return ESP_OK;
}

esp_err_t board_i2c_remove_device(i2c_master_dev_handle_t dev) {
  assert(dev == &device_token && device_live);
  device_live = false;
  return ESP_OK;
}

esp_err_t board_i2c_write(i2c_master_dev_handle_t dev, uint8_t reg,
                          const uint8_t *data, size_t size) {
  assert(dev == &device_token && device_live && size == 1);
  assert(log_len < LOG_MAX);
  int index = log_len;
  log_[log_len++] = (write_t){reg, data[0]};
  if (index == fail_write_at) {
    return ESP_FAIL;
  }
  regs[reg] = data[0];
  written[reg] = true;
  return ESP_OK;
}

esp_err_t board_i2c_read(i2c_master_dev_handle_t dev, uint8_t reg,
                         uint8_t *data, size_t size) {
  assert(dev == &device_token && device_live && size == 1);
  if (reg == MAX98091_REG_REVISION_ID) {
    if (fail_revision) {
      return ESP_ERR_TIMEOUT;
    }
    data[0] = revision;
  } else if (reg == MAX98091_REG_JACK_STATUS) {
    data[0] = jack_status;
  } else {
    data[0] = regs[reg];
  }
  return ESP_OK;
}

const flow3r_i2c_addressdef flow3r_i2c_addresses = {
    .codec = MAX98091_I2C_ADDR,
    .touch_top = 0x2c,
    .touch_bottom = 0x2d,
    .portexp = {0x6e, 0x6d},
};

bool flow3r_bsp_spio_jacksense_right_get(void) {
  return false;
}

esp_err_t flow3r_bsp_i2c_write_to_device(uint8_t address, const uint8_t *buffer,
                                         size_t write_size,
                                         TickType_t ticks_to_wait) {
  (void)ticks_to_wait;
  assert(address == MAX98091_I2C_ADDR && write_size == 2);
  assert(ref_len < LOG_MAX);
  ref_log[ref_len++] = (write_t){buffer[0], buffer[1]};
  ref_regs[buffer[0]] = buffer[1];
  return ESP_OK;
}

esp_err_t
flow3r_bsp_i2c_write_read_device(uint8_t address, const uint8_t *write_buffer,
                                 size_t write_size, uint8_t *read_buffer,
                                 size_t read_size, TickType_t ticks_to_wait) {
  (void)ticks_to_wait;
  assert(address == MAX98091_I2C_ADDR && write_size == 1 && read_size == 1);
  read_buffer[0] = write_buffer[0] == MAX98091_REG_JACK_STATUS
                       ? (MAX98091_LSNS | MAX98091_JKSNS)
                       : ref_regs[write_buffer[0]];
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void reset_codec(void) {
  dac_deinit();
  memset(regs, 0, sizeof(regs));
  memset(written, 0, sizeof(written));
  log_len = 0;
  fail_write_at = -1;
  fail_revision = false;
  revision = 0x51;
  jack_status = MAX98091_LSNS | MAX98091_JKSNS;
  assert(!device_live && !locked);
}

static void init_codec(void) {
  reset_codec();
  dac_register(&dac_max98091_ops);
  assert(dac_init(&bus_token) == ESP_OK);
  assert(device_live && !locked);
}

static bool muted(uint8_t reg) {
  return (regs[reg] & MAX98091_VOLUME_MUTE) != 0;
}

static bool speaker_muted(void) {
  assert(muted(MAX98091_REG_LEFT_SPK_VOLUME) ==
         muted(MAX98091_REG_RIGHT_SPK_VOLUME));
  return muted(MAX98091_REG_LEFT_SPK_VOLUME);
}

static bool headphone_muted(void) {
  assert(muted(MAX98091_REG_LEFT_HP_VOLUME) ==
         muted(MAX98091_REG_RIGHT_HP_VOLUME));
  return muted(MAX98091_REG_LEFT_HP_VOLUME);
}

static uint8_t speaker_step(void) {
  return max98091_speaker_step((float)CONFIG_MAX98091_SPEAKER_GAIN_DB, NULL);
}

static uint8_t headphone_step(void) {
  return max98091_headphone_step((float)CONFIG_MAX98091_HEADPHONE_GAIN_DB,
                                 NULL);
}

static bool eq_on(void) {
  return regs[MAX98091_REG_DSP_FILTER_ENABLE] == MAX98091_EQ_ENABLE;
}

static void expect_coefficient(double value, const uint8_t *bytes) {
  int32_t fixed = (int32_t)(value * 1048576.0);
  uint32_t bits = (uint32_t)fixed & 0xFFFFFFu;
  uint32_t got = ((uint32_t)bytes[0] << 16) | ((uint32_t)bytes[1] << 8) |
                 (uint32_t)bytes[2];
  if (got != bits) {
    fprintf(stderr, "coefficient %f: got %06x, want %06x\n", value, got, bits);
    assert(false);
  }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

// Our init leaves the codec in the state the flow3r firmware leaves it in at
// boot: every register the reference writes holds the same value, in the
// same order, apart from the output gains (muted here until PLAYING).
static void test_matches_flow3r_firmware(void) {
  memset(ref_regs, 0, sizeof(ref_regs));
  ref_len = 0;
  flow3r_bsp_max98091_init();
  int ref_init_len = ref_len;
  // st3m then applies the startup volumes and the speaker EQ.
  flow3r_bsp_max98091_speaker_set_volume(false, 14.0f);
  flow3r_bsp_max98091_headphones_set_volume(true, 0.0f);
  flow3r_bsp_max98091_set_speaker_eq(true);

  init_codec();

  // Order: the reference init writes, without the reset (written first by
  // both) and its readback-only duplicates, appear in ours in sequence.
  int ours = 0;
  for (int i = 0; i < ref_init_len; i++) {
    write_t want = ref_log[i];
    while (ours < log_len &&
           (log_[ours].reg != want.reg || log_[ours].val != want.val)) {
      ours++;
    }
    if (ours == log_len) {
      fprintf(stderr,
              "reference write %d (0x%02x=0x%02x) missing or out of "
              "order\n",
              i, want.reg, want.val);
      assert(false);
    }
    ours++;
  }

  // Final state of every register the reference touched.
  for (int reg = 0; reg < 256; reg++) {
    bool ref_touched = false;
    for (int i = 0; i < ref_len; i++) {
      ref_touched = ref_touched || ref_log[i].reg == reg;
    }
    if (!ref_touched) {
      continue;
    }
    assert(written[reg]);
    switch (reg) {
    case MAX98091_REG_LEFT_SPK_VOLUME:
    case MAX98091_REG_RIGHT_SPK_VOLUME:
    case MAX98091_REG_LEFT_HP_VOLUME:
    case MAX98091_REG_RIGHT_HP_VOLUME:
      // Our configured gain step, muted until playback starts.
      assert(muted((uint8_t)reg));
      assert((regs[reg] & 0x3F) == (reg >= MAX98091_REG_LEFT_SPK_VOLUME
                                        ? speaker_step()
                                        : headphone_step()));
      continue;
    default:
      break;
    }
    if (reg >= MAX98091_REG_EQ_FIRST && reg <= MAX98091_REG_EQ_LAST) {
      continue; // checked below: the reference's encoding is host-dependent
    }
    if (regs[reg] != ref_regs[reg]) {
      fprintf(stderr, "reg 0x%02x: ours 0x%02x, flow3r 0x%02x\n", reg,
              regs[reg], ref_regs[reg]);
      assert(false);
    }
  }

  // The EQ coefficients: Q4.20 two's complement, truncated, matching the
  // flow3r design values. The reference converts negative floats to
  // uint32_t, which only wraps like this on the badge's toolchain, so its
  // bytes are compared where the value is non-negative.
  static const double eq[7][5] = {
      {0.9772156736254444, -1.9544313472508887, 0.9772156736254444,
       -1.953907993635898, 0.9549547008658794},
      {1, 0, 0, 0, 0},
      {0.6166445890142367, -0.5128578910861306, 0, -0.8962133020718939, 0},
      {0.6263246182012638, -0.12458371255457386, 0, -0.49825909435330995, 0},
      {1, 0, 0, 0, 0},
      {1, 0, 0, 0, 0},
      {1, 0, 0, 0, 0},
  };
  int reg = MAX98091_REG_EQ_FIRST;
  for (int band = 0; band < 7; band++) {
    for (int c = 0; c < 5; c++, reg += 3) {
      expect_coefficient(eq[band][c], &regs[reg]);
      if (eq[band][c] >= 0) {
        assert(memcmp(&regs[reg], &ref_regs[reg], 3) == 0);
      }
    }
  }
  assert(reg == MAX98091_REG_EQ_LAST + 1);
  assert(eq_on());
  printf("  matches the flow3r firmware's codec setup\n");
}

static void test_outputs_follow_playback(void) {
  init_codec();
  assert(speaker_muted() && headphone_muted());
  assert((regs[MAX98091_REG_LEFT_SPK_VOLUME] & 0x3F) == speaker_step());

  dac_set_power_mode(DAC_POWER_ON);
  assert(!speaker_muted() && headphone_muted());

  dac_set_volume(-30.0f); // bottom of AirPlay's range = mute
  assert(speaker_muted());
  dac_set_volume(-144.0f);
  assert(speaker_muted());
  dac_set_volume(-29.5f);
  assert(!speaker_muted());

  dac_on_i2s_stopping();
  assert(speaker_muted());
  dac_on_i2s_started(48000);
  assert(!speaker_muted());

  dac_set_power_mode(DAC_POWER_STANDBY);
  assert(speaker_muted());
  dac_set_power_mode(DAC_POWER_ON);
  assert(!speaker_muted());

  dac_enable_speaker(false);
  assert(speaker_muted());
  dac_enable_speaker(true);
  assert(!speaker_muted());

  assert(regs[MAX98091_REG_DEVICE_SHUTDOWN] == MAX98091_DEVICE_RUN);
  dac_set_power_mode(DAC_POWER_OFF);
  assert(speaker_muted() && headphone_muted());
  assert(regs[MAX98091_REG_DEVICE_SHUTDOWN] == 0);
  dac_set_power_mode(DAC_POWER_STANDBY);
  assert(regs[MAX98091_REG_DEVICE_SHUTDOWN] == MAX98091_DEVICE_RUN);
  assert(speaker_muted() && headphone_muted());
  dac_set_power_mode(DAC_POWER_OFF);
  dac_set_power_mode(DAC_POWER_ON);
  assert(regs[MAX98091_REG_DEVICE_SHUTDOWN] == MAX98091_DEVICE_RUN);
  assert(!speaker_muted());
  dac_set_power_mode(DAC_POWER_OFF);
  assert(!locked);
  printf("  outputs follow playback, volume floor and I2S clock; shut down "
         "with no session\n");
}

static void test_no_redundant_writes(void) {
  init_codec();
  dac_set_power_mode(DAC_POWER_ON);
  int before = log_len;
  dac_set_volume(-10.0f);
  dac_set_volume(-12.0f);
  dac_set_power_mode(DAC_POWER_ON);
  assert(log_len == before);
  printf("  volume changes above the floor cost no I2C traffic\n");
}

static void test_headphones(void) {
  init_codec();
  dac_set_power_mode(DAC_POWER_ON);
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_SPEAKER);

  // Plugged in: one reading is not enough.
  jack_status = 0;
  assert(!dac_max98091_poll_jack());
  assert(!speaker_muted() && eq_on());
  assert(dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES);
  assert(speaker_muted() && !headphone_muted());
  assert((regs[MAX98091_REG_LEFT_HP_VOLUME] & 0x1F) == headphone_step());
  assert(!eq_on());
  assert(!dac_max98091_poll_jack());

  // A reading that is neither (plug moving) changes nothing.
  jack_status = MAX98091_LSNS;
  assert(!dac_max98091_poll_jack() && !dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES);

  // A headset (with microphone) counts as headphones.
  jack_status = MAX98091_JKSNS;
  assert(!dac_max98091_poll_jack() && !dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES);

  // A single glitch back to "unplugged" is ignored.
  jack_status = MAX98091_LSNS | MAX98091_JKSNS;
  assert(!dac_max98091_poll_jack());
  jack_status = 0;
  assert(!dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES);

  // Unplugged for real.
  jack_status = MAX98091_LSNS | MAX98091_JKSNS;
  assert(!dac_max98091_poll_jack());
  assert(dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_SPEAKER);
  assert(!speaker_muted() && headphone_muted() && eq_on());

  // Headphones already in at boot.
  reset_codec();
  jack_status = 0;
  dac_register(&dac_max98091_ops);
  assert(dac_init(&bus_token) == ESP_OK);
  // The status is unreliable straight after init, so the polls decide.
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_SPEAKER);
  assert(speaker_muted() && headphone_muted());
  assert(!dac_max98091_poll_jack());
  assert(dac_max98091_poll_jack());
  assert(dac_max98091_get_output() == MAX98091_OUTPUT_HEADPHONES);
  assert(!eq_on());
  dac_set_power_mode(DAC_POWER_ON);
  assert(speaker_muted() && !headphone_muted());
  printf("  headphones take over from the speakers, debounced\n");
}

static void test_missing_codec(void) {
  reset_codec();
  fail_revision = true;
  dac_register(&dac_max98091_ops);
  assert(dac_init(&bus_token) != ESP_OK);
  assert(!device_live && log_len == 0);
  // Every hook is a no-op without a codec.
  dac_set_power_mode(DAC_POWER_ON);
  dac_set_volume(0.0f);
  assert(!dac_max98091_poll_jack());
  assert(log_len == 0 && !locked);

  reset_codec();
  dac_register(&dac_max98091_ops);
  assert(dac_init(NULL) == ESP_ERR_INVALID_ARG);

  // A failing setup write releases the device.
  reset_codec();
  fail_write_at = 5;
  dac_register(&dac_max98091_ops);
  assert(dac_init(&bus_token) == ESP_FAIL);
  assert(!device_live && !locked);
  printf("  a missing or failing codec is reported and left alone\n");
}

static void test_write_failure_is_retried(void) {
  init_codec();
  fail_write_at = log_len; // the next write
  dac_set_power_mode(DAC_POWER_ON);
  // The left speaker write failed, so the cached state is dropped ...
  int before = log_len;
  dac_set_power_mode(DAC_POWER_ON);
  // ... and the same state is written again on the next apply.
  assert(log_len == before + 2);
  assert(!speaker_muted());
  printf("  a failed volume write is retried on the next change\n");
}

static void test_gain_tables(void) {
  float db = 0;
  assert(max98091_speaker_step(14.0f, &db) == 0x3F && db == 14.0f);
  assert(max98091_speaker_step(20.0f, &db) == 0x3F && db == 14.0f);
  assert(max98091_speaker_step(13.2f, &db) == 0x3E && db == 13.5f);
  assert(max98091_speaker_step(0.0f, &db) == 0x2C && db == 0.0f);
  assert(max98091_speaker_step(-7.0f, &db) == 0x26 && db == -6.0f);
  assert(max98091_speaker_step(-60.0f, &db) == 0x18 && db == -48.0f);
  assert(max98091_headphone_step(3.0f, &db) == 0x1F && db == 3.0f);
  assert(max98091_headphone_step(0.0f, &db) == 0x1A && db == 0.0f);
  assert(max98091_headphone_step(-46.0f, &db) == 0x06 && db == -43.0f);
  assert(max98091_headphone_step(-47.0f, &db) == 0x05 && db == -47.0f);
  assert(max98091_headphone_step(-80.0f, &db) == 0x00 && db == -67.0f);

  // Both tables are strictly monotonic in register value and gain.
  float prev_db = 100.0f;
  int prev_raw = 0x40;
  for (float target = 14.0f; target >= -48.0f; target -= 0.25f) {
    float step_db = 0;
    int raw = max98091_speaker_step(target, &step_db);
    assert(step_db >= target);
    assert(raw <= prev_raw && step_db <= prev_db);
    assert((raw == prev_raw) == (step_db == prev_db));
    prev_raw = raw;
    prev_db = step_db;
  }
  prev_db = 100.0f;
  prev_raw = 0x20;
  for (float target = 3.0f; target >= -67.0f; target -= 0.25f) {
    float step_db = 0;
    int raw = max98091_headphone_step(target, &step_db);
    assert(step_db >= target);
    assert(raw <= prev_raw && step_db <= prev_db);
    assert((raw == prev_raw) == (step_db == prev_db));
    prev_raw = raw;
    prev_db = step_db;
  }
  printf("  gain tables round up and clamp like the flow3r firmware\n");
}

static void test_eq_encoding(void) {
  uint8_t b[3];
  max98091_eq_coefficient(1.0f, b);
  assert(b[0] == 0x10 && b[1] == 0x00 && b[2] == 0x00);
  max98091_eq_coefficient(-1.0f, b);
  assert(b[0] == 0xF0 && b[1] == 0x00 && b[2] == 0x00);
  max98091_eq_coefficient(0.5f, b);
  assert(b[0] == 0x08 && b[1] == 0x00 && b[2] == 0x00);
  max98091_eq_coefficient(-1.953907993635898f, b);
  expect_coefficient(-1.953907993635898, b);
  max98091_eq_coefficient(0.0f, b);
  assert(b[0] == 0 && b[1] == 0 && b[2] == 0);
  printf("  EQ coefficients encode as Q4.20 two's complement\n");
}

int main(void) {
  printf("MAX98091 host tests\n");
  test_matches_flow3r_firmware();
  test_outputs_follow_playback();
  test_no_redundant_writes();
  test_headphones();
  test_missing_codec();
  test_write_failure_is_retried();
  test_gain_tables();
  test_eq_encoding();
  printf("MAX98091 host tests passed\n");
  return 0;
}
