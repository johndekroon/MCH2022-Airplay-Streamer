// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_buttons.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SAMPLE_MS 10

static flow3r_buttons_t b;
static uint32_t now;
static flow3r_action_t seen[256];
static int seen_len;

static void reset(bool swapped, uint32_t start_ms) {
  flow3r_buttons_init(&b, swapped);
  now = start_ms;
  seen_len = 0;
}

// Sample both switches every SAMPLE_MS for @p ms, collecting actions.
static void hold(flow3r_pos_t left, flow3r_pos_t right, uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += SAMPLE_MS) {
    flow3r_action_t out[FLOW3R_BUTTONS_MAX_ACTIONS];
    int n = flow3r_buttons_update(&b, left, right, now, out);
    assert(n >= 0 && n <= FLOW3R_BUTTONS_MAX_ACTIONS);
    for (int i = 0; i < n; i++) {
      assert(seen_len < (int)(sizeof(seen) / sizeof(seen[0])));
      seen[seen_len++] = out[i];
    }
    now += SAMPLE_MS;
  }
}

static int count(flow3r_action_t action) {
  int n = 0;
  for (int i = 0; i < seen_len; i++) {
    n += seen[i] == action;
  }
  return n;
}

static void expect(const flow3r_action_t *want, int want_len) {
  bool ok = seen_len == want_len;
  for (int i = 0; ok && i < want_len; i++) {
    ok = seen[i] == want[i];
  }
  if (!ok) {
    fprintf(stderr, "got:");
    for (int i = 0; i < seen_len; i++) {
      fprintf(stderr, " [%s]", flow3r_action_name(seen[i]));
    }
    fprintf(stderr, "\nwant:");
    for (int i = 0; i < want_len; i++) {
      fprintf(stderr, " [%s]", flow3r_action_name(want[i]));
    }
    fprintf(stderr, "\n");
    assert(false);
  }
}

#define EXPECT(...)                                                            \
  do {                                                                         \
    const flow3r_action_t want_[] = {__VA_ARGS__};                             \
    expect(want_, (int)(sizeof(want_) / sizeof(want_[0])));                    \
  } while (0)

#define N FLOW3R_POS_NONE
#define L FLOW3R_POS_LEFT
#define M FLOW3R_POS_MID
#define R FLOW3R_POS_RIGHT

static void test_glitch_ignored(void) {
  reset(false, 1000);
  hold(N, N, 100);
  hold(L, R, SAMPLE_MS); // one sample only
  hold(N, N, 100);
  assert(seen_len == 0);
  printf("  single-sample glitches are ignored\n");
}

static void test_volume(void) {
  reset(false, 1000);
  hold(N, R, 100);
  hold(N, N, 50);
  hold(N, L, 100);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_VOLUME_UP, FLOW3R_ACTION_VOLUME_DOWN);

  // Held: one step, then after the delay one step every interval.
  reset(false, 1000);
  hold(N, R, FLOW3R_BUTTONS_REPEAT_DELAY_MS - 50);
  assert(count(FLOW3R_ACTION_VOLUME_UP) == 1);
  hold(N, R, 100); // crosses the repeat delay
  assert(count(FLOW3R_ACTION_VOLUME_UP) == 2);
  hold(N, R, 5 * FLOW3R_BUTTONS_REPEAT_MS);
  assert(count(FLOW3R_ACTION_VOLUME_UP) == 7);
  hold(N, N, 500);
  assert(count(FLOW3R_ACTION_VOLUME_UP) == 7 && seen_len == 7);
  printf("  OS button pushes step the volume and repeat while held\n");
}

static void test_mute_and_screen(void) {
  reset(false, 1000);
  hold(N, M, 300);
  assert(seen_len == 0); // acts on release
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_MUTE_TOGGLE);

  reset(false, 1000);
  hold(N, M, FLOW3R_BUTTONS_LONG_PRESS_MS + 100);
  EXPECT(FLOW3R_ACTION_SCREEN_TOGGLE);
  hold(N, M, 3000); // fires once
  hold(N, N, 50);  // and the release adds no mute
  EXPECT(FLOW3R_ACTION_SCREEN_TOGGLE);
  printf("  OS press mutes; holding it toggles the screen instead\n");
}

static void test_app_button(void) {
  reset(false, 1000);
  hold(R, N, 2000); // held: no repeat
  hold(N, N, 50);
  hold(L, N, 50);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_NEXT, FLOW3R_ACTION_PREV);

  reset(false, 1000);
  hold(M, N, 200);
  hold(N, N, 50);
  hold(M, N, FLOW3R_BUTTONS_LONG_PRESS_MS + 50);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_PLAY_PAUSE, FLOW3R_ACTION_INFO_TOGGLE);
  printf("  app button skips tracks, plays/pauses, opens the info page\n");
}

static void test_swapped(void) {
  reset(true, 1000);
  hold(R, N, 50); // left shoulder is now the OS button
  hold(N, N, 50);
  hold(N, L, 50); // right shoulder is now the app button
  hold(N, N, 50);
  hold(N, M, 100);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_VOLUME_UP, FLOW3R_ACTION_PREV,
         FLOW3R_ACTION_PLAY_PAUSE);
  printf("  \"Swap Buttons\" swaps the two roles\n");
}

static void test_both_at_once(void) {
  reset(false, 1000);
  hold(R, L, 50);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_NEXT, FLOW3R_ACTION_VOLUME_DOWN);
  printf("  both buttons work at the same time\n");
}

static void test_direct_transitions(void) {
  // Rocking from pressed straight to a side: the press still counts.
  reset(false, 1000);
  hold(M, N, 100);
  hold(L, N, 100);
  hold(N, N, 50);
  EXPECT(FLOW3R_ACTION_PLAY_PAUSE, FLOW3R_ACTION_PREV);
  printf("  moving between positions without a release is handled\n");
}

static void test_clock_wrap(void) {
  reset(false, UINT32_MAX - 300);
  hold(N, M, FLOW3R_BUTTONS_LONG_PRESS_MS + 100); // wraps mid-press
  EXPECT(FLOW3R_ACTION_SCREEN_TOGGLE);
  reset(false, UINT32_MAX - 100);
  hold(N, R, FLOW3R_BUTTONS_REPEAT_DELAY_MS + 50);
  assert(count(FLOW3R_ACTION_VOLUME_UP) == 2);
  printf("  the millisecond clock may wrap\n");
}

int main(void) {
  printf("flow3r button tests\n");
  test_glitch_ignored();
  test_volume();
  test_mute_and_screen();
  test_app_button();
  test_swapped();
  test_both_at_once();
  test_direct_transitions();
  test_clock_wrap();
  printf("flow3r button tests passed\n");
  return 0;
}
