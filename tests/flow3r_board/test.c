// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The flow3r board's pure pieces: reading the badge firmware's settings.json,
// the battery curve and the LED volume gauge.

#include "flow3r_battery.h"
#include "flow3r_leds.h"
#include "flow3r_settings.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_settings(void) {
  flow3r_settings_t s;

  // As the badge firmware writes it: dotted keys nested as objects.
  const char *json =
      "{\"system\": {\"wifi\": {\"ssid\": \"Thuisnetwerk\", "
      "\"psk\": \"geheim123\", \"enabled\": true}, "
      "\"hostname\": \"woonkamer\", \"swap_buttons\": true, "
      "\"audio\": {\"speaker_max_dB\": 14}}, \"other\": 1}";
  assert(flow3r_settings_parse(json, &s));
  assert(strcmp(s.wifi_ssid, "Thuisnetwerk") == 0);
  assert(strcmp(s.wifi_psk, "geheim123") == 0);
  assert(strcmp(s.hostname, "woonkamer") == 0);
  assert(s.swap_buttons);

  // A badge with nothing set up: defaults, no Wi-Fi.
  assert(flow3r_settings_parse("{\"system\": {\"wifi\": {\"ssid\": null, "
                               "\"psk\": null}}}",
                               &s));
  assert(s.wifi_ssid[0] == '\0' && s.wifi_psk[0] == '\0');
  assert(!s.swap_buttons && s.hostname[0] == '\0');

  // An open network has a name and no key.
  assert(flow3r_settings_parse(
      "{\"system\": {\"wifi\": {\"ssid\": \"Cafe\"}}}", &s));
  assert(strcmp(s.wifi_ssid, "Cafe") == 0 && s.wifi_psk[0] == '\0');

  // Values that do not fit are dropped, never cut short.
  char long_json[256];
  snprintf(long_json, sizeof(long_json),
           "{\"system\": {\"wifi\": {\"ssid\": \"%s\"}}}",
           "123456789012345678901234567890123"); // 33 characters
  assert(flow3r_settings_parse(long_json, &s));
  assert(s.wifi_ssid[0] == '\0');

  // Wrong types are ignored.
  assert(flow3r_settings_parse("{\"system\": {\"wifi\": {\"ssid\": 5}, "
                               "\"swap_buttons\": \"yes\"}}",
                               &s));
  assert(s.wifi_ssid[0] == '\0' && !s.swap_buttons);

  // Not JSON, or not an object.
  assert(!flow3r_settings_parse("not json", &s));
  assert(!flow3r_settings_parse("[1, 2]", &s));
  assert(!flow3r_settings_parse(NULL, &s));
  assert(!flow3r_settings_parse("", &s));
  printf("  settings.json: Wi-Fi, hostname, button swap; bad input ignored\n");
}

static void test_battery(void) {
  assert(flow3r_battery_percent(4.25f) == 100);
  assert(flow3r_battery_percent(4.12f) == 100);
  assert(flow3r_battery_percent(3.633f) == 50);
  assert(flow3r_battery_percent(3.510f) == 20);
  assert(flow3r_battery_percent(2.958f) == 0);
  assert(flow3r_battery_percent(2.5f) == 0);
  assert(flow3r_battery_percent(0.0f) == 0);
  // Between two points of the flow3r curve (3.888 V is 79-80 % there).
  int p = flow3r_battery_percent(3.888f);
  assert(p >= 79 && p <= 80);
  int prev = 0;
  for (float v = 2.9f; v <= 4.2f; v += 0.001f) {
    int now = flow3r_battery_percent(v);
    assert(now >= prev && now >= 0 && now <= 100);
    prev = now;
  }
  printf("  battery: flow3r discharge curve, monotonic, clamped\n");
}

static int lit(const uint8_t *leds) {
  int n = 0;
  for (int i = 0; i < FLOW3R_LEDS_COUNT; i++) {
    n += leds[i] > 0;
  }
  return n;
}

static void test_led_gauge(void) {
  uint8_t leds[FLOW3R_LEDS_COUNT];
  flow3r_leds_level_pattern(0, leds);
  assert(lit(leds) == 0);
  flow3r_leds_level_pattern(100, leds);
  assert(lit(leds) == FLOW3R_LEDS_COUNT);
  for (int i = 0; i < FLOW3R_LEDS_COUNT; i++) {
    assert(leds[i] == 255);
  }
  flow3r_leds_level_pattern(1, leds);
  assert(lit(leds) >= 1 && leds[20] == 255); // the bottom LED shows any level
  flow3r_leds_level_pattern(150, leds);
  assert(lit(leds) == FLOW3R_LEDS_COUNT);
  flow3r_leds_level_pattern(-5, leds);
  assert(lit(leds) == 0);

  int prev_lit = 0;
  unsigned prev_sum = 0;
  for (int pct = 0; pct <= 100; pct++) {
    flow3r_leds_level_pattern(pct, leds);
    unsigned sum = 0;
    for (int i = 0; i < FLOW3R_LEDS_COUNT; i++) {
      sum += leds[i];
      // Mirror image: the ring fills up both sides alike.
      if (i > 0 && i < 20) {
        assert(leds[i] == leds[40 - i]);
      }
    }
    // Filled from the bottom: an LED never outshines one below it.
    for (int i = 1; i <= 20; i++) {
      assert(leds[i] >= leds[i - 1]);
    }
    assert(lit(leds) >= prev_lit && sum >= prev_sum);
    prev_lit = lit(leds);
    prev_sum = sum;
  }
  flow3r_leds_level_pattern(50, leds);
  assert(lit(leds) >= 19 && lit(leds) <= 23);
  printf("  LED gauge: fills from the bottom, symmetric, 0 and 100 exact\n");
}

int main(void) {
  printf("flow3r board host tests\n");
  test_settings();
  test_battery();
  test_led_gauge();
  printf("flow3r board host tests passed\n");
  return 0;
}
