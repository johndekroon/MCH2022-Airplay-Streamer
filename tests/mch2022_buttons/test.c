// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mch2022_buttons.h"
#include "mch2022_orientation.h"

#include <assert.h>
#include <stdio.h>

// The RP2040 reports the buttons every 30 ms; the board polls every 50 ms
// while a volume button is held.
#define SAMPLE_MS 30

static mch2022_buttons_t b;
static uint32_t now;
static mch2022_action_t seen[256];
static uint16_t seen_repeat[256];
static int seen_len;

static void reset(void) {
  mch2022_buttons_init(&b);
  now = 1000;
  seen_len = 0;
}

static void hold(uint8_t in1, uint8_t in2, uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += SAMPLE_MS) {
    mch2022_action_t out[MCH2022_BUTTONS_MAX_ACTIONS];
    uint16_t rep[MCH2022_BUTTONS_MAX_ACTIONS];
    int n = mch2022_buttons_update(&b, in1, in2, now, out, rep);
    assert(n >= 0 && n <= MCH2022_BUTTONS_MAX_ACTIONS);
    for (int i = 0; i < n; i++) {
      seen_repeat[seen_len] = rep[i];
      seen[seen_len++] = out[i];
    }
    now += SAMPLE_MS;
  }
}

static int count(mch2022_action_t action) {
  int n = 0;
  for (int i = 0; i < seen_len; i++) {
    n += seen[i] == action;
  }
  return n;
}

int main(void) {
  // A press acts once, on the way down; holding it does not repeat.
  reset();
  hold(MCH2022_IN1_A, 0, 1000);
  hold(0, 0, 100);
  assert(seen_len == 1 && seen[0] == MCH2022_ACTION_PLAY_PAUSE);

  // Joystick press is play/pause too; B mutes; Home leaves.
  reset();
  hold(0, MCH2022_IN2_PRESS, 60);
  hold(MCH2022_IN1_B, 0, 60);
  hold(MCH2022_IN1_HOME, 0, 60);
  assert(seen_len == 3 && seen[0] == MCH2022_ACTION_PLAY_PAUSE &&
         seen[1] == MCH2022_ACTION_MUTE_TOGGLE &&
         seen[2] == MCH2022_ACTION_EXIT);

  // Left and right skip, once per press; held, they repeat as *_HELD,
  // numbered, which only a menu acts on.
  reset();
  hold(0, MCH2022_IN2_LEFT, 600);
  hold(0, 0, 60);
  hold(0, MCH2022_IN2_RIGHT, 1400);
  assert(count(MCH2022_ACTION_PREV) == 1 && count(MCH2022_ACTION_NEXT) == 1);
  assert(count(MCH2022_ACTION_PREV_HELD) >= 1 &&
         count(MCH2022_ACTION_NEXT_HELD) >= 5);
  for (int i = 0, n = 0; i < seen_len; i++) {
    if (seen[i] == MCH2022_ACTION_NEXT) {
      assert(seen_repeat[i] == 0);
    } else if (seen[i] == MCH2022_ACTION_NEXT_HELD) {
      assert(seen_repeat[i] == ++n); // 1, 2, 3, ...
    }
  }

  // A short volume press is one step.
  reset();
  hold(0, MCH2022_IN2_UP, 300);
  hold(0, 0, 60);
  assert(seen_len == 1 && seen[0] == MCH2022_ACTION_VOLUME_UP);

  // Held: one step, then a repeat every REPEAT_MS after REPEAT_DELAY_MS.
  reset();
  hold(0, MCH2022_IN2_DOWN, 1400);
  int expected =
      1 + (1400 - MCH2022_BUTTONS_REPEAT_DELAY_MS) / MCH2022_BUTTONS_REPEAT_MS;
  assert(count(MCH2022_ACTION_VOLUME_DOWN) >= expected - 1 &&
         count(MCH2022_ACTION_VOLUME_DOWN) <= expected + 1);
  assert(count(MCH2022_ACTION_VOLUME_UP) == 0);
  assert(mch2022_buttons_repeating(&b));
  hold(0, 0, 60);
  assert(!mch2022_buttons_repeating(&b));

  // A button already down when the state was seeded is not a press.
  reset();
  b.in1 = MCH2022_IN1_A;
  hold(MCH2022_IN1_A, 0, 300);
  assert(seen_len == 0);

  // Menu, Select and Start, once per press.
  reset();
  hold(MCH2022_IN1_MENU, 0, 300);
  hold(MCH2022_IN1_SELECT, 0, 60);
  hold(MCH2022_IN1_START, 0, 60);
  assert(seen_len == 3 && seen[0] == MCH2022_ACTION_MENU &&
         seen[1] == MCH2022_ACTION_SELECT && seen[2] == MCH2022_ACTION_START);

  // Two buttons in one report act both.
  reset();
  hold(MCH2022_IN1_B, MCH2022_IN2_RIGHT, 60);
  assert(count(MCH2022_ACTION_MUTE_TOGGLE) == 1 &&
         count(MCH2022_ACTION_NEXT) == 1);

  // Upside down the joystick turns with the screen; the press stays.
  assert(mch2022_buttons_turn_over(MCH2022_IN2_UP) == MCH2022_IN2_DOWN);
  assert(mch2022_buttons_turn_over(MCH2022_IN2_DOWN) == MCH2022_IN2_UP);
  assert(mch2022_buttons_turn_over(MCH2022_IN2_LEFT | MCH2022_IN2_PRESS) ==
         (MCH2022_IN2_RIGHT | MCH2022_IN2_PRESS));
  assert(mch2022_buttons_turn_over(MCH2022_IN2_RIGHT) == MCH2022_IN2_LEFT);
  for (int in2 = 0; in2 < 256; in2++) {
    assert(mch2022_buttons_turn_over(
               mch2022_buttons_turn_over((uint8_t)in2)) == in2);
  }

  // Orientation: the first reading counts at once, if clear.
  mch2022_orientation_t o;
  mch2022_orientation_init(&o, -950);
  assert(o.upside_down);
  mch2022_orientation_init(&o, 0); // flat: upright
  assert(!o.upside_down);

  // A turn takes READINGS readings in a row; a single one is a shake.
  mch2022_orientation_init(&o, 981);
  assert(!mch2022_orientation_update(&o, -981));
  assert(!mch2022_orientation_update(&o, 981));
  for (int i = 1; i < MCH2022_ORIENTATION_READINGS; i++) {
    assert(!mch2022_orientation_update(&o, -981));
  }
  assert(!o.upside_down);
  assert(mch2022_orientation_update(&o, -981));
  assert(o.upside_down);

  // Flat, on its side or only half turned: it stays as it was.
  const int unclear[] = {0, 300, -300, 499, -499, 0};
  for (size_t i = 0; i < sizeof(unclear) / sizeof(unclear[0]); i++) {
    assert(!mch2022_orientation_update(&o, unclear[i]));
  }
  assert(o.upside_down);
  for (int i = 1; i < MCH2022_ORIENTATION_READINGS; i++) {
    assert(!mch2022_orientation_update(&o, 700));
  }
  assert(mch2022_orientation_update(&o, 700));
  assert(!o.upside_down);

  // Motion: noise around where it rests is not a move.
  mch2022_motion_t m;
  const int lying[3] = {10, -20, 975};
  mch2022_motion_init(&m, lying);
  const int noise[][3] = {{14, -25, 970}, {5, -16, 981}, {60, -20, 975},
                          {-40, 30, 925}};
  for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); i++) {
    assert(!mch2022_motion_update(&m, noise[i]));
  }
  // Picked up: tilted, and that is the new rest.
  const int tilted[3] = {10, -200, 950};
  assert(mch2022_motion_update(&m, tilted));
  assert(!mch2022_motion_update(&m, tilted));
  // A slow turn, a little each reading, adds up.
  int slow[3] = {10, -200, 950};
  int moves = 0;
  for (int i = 0; i < 10; i++) {
    slow[1] += 40;
    moves += mch2022_motion_update(&m, slow);
  }
  assert(moves == 2); // at +160 and at +320
  // A tap sideways and back: one move each way.
  const int tap[3] = {300, 200, 950};
  assert(mch2022_motion_update(&m, tap));
  assert(mch2022_motion_update(&m, slow));

  printf("mch2022 buttons: all tests passed\n");
  return 0;
}
