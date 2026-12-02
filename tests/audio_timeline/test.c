// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Drives the real audio_timeline.c through the reader's side of a lost packet:
// the hole is concealed, the retransmission turns up after that, and the ring
// comes round to the late block's slot.

#include "audio_timeline.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FRAME    352U
#define CAPACITY 16U
#define EPOCH    7U
#define BASE     4000000000U // wraps the 32-bit RTP clock during the run

static audio_timeline_t t;

static uint32_t rtp_of(uint32_t block) {
  return BASE + block * FRAME;
}

static bool push(uint32_t block) {
  audio_timeline_reservation_t r;
  int16_t *pcm = NULL;
  if (!audio_timeline_reserve(&t, EPOCH, rtp_of(block), &r, &pcm)) {
    return false;
  }
  if (r.duplicate) {
    return true;
  }
  for (size_t i = 0; i < FRAME * 2U; i++) {
    pcm[i] = (int16_t)(block + 1U);
  }
  return audio_timeline_commit(&t, &r);
}

// Reads one block's worth at `block`; returns the samples concealed and checks
// that what was played is that block's audio.
static size_t read_block(uint32_t block) {
  int16_t out[FRAME * 2U];
  size_t concealed = 0;
  size_t n = audio_timeline_read(&t, EPOCH, rtp_of(block), out, FRAME, 2, true,
                                 &concealed);
  assert(n == FRAME);
  if (concealed == 0U) {
    for (size_t i = 0; i < FRAME * 2U; i++) {
      assert(out[i] == (int16_t)(block + 1U));
    }
  }
  return concealed;
}

static void setup(void) {
  audio_timeline_deinit(&t);
  assert(audio_timeline_init(&t, CAPACITY, FRAME) == ESP_OK);
  // As the scheduler does when it starts playing from the first block.
  audio_timeline_set_playback_floor(&t, EPOCH, rtp_of(0));
}

// A retransmission that lands after its hole was concealed is turned away,
// so it cannot hold its slot against the frame due there a revolution later.
static void test_late_retransmit(void) {
  setup();
  const uint32_t lost = 3;
  for (uint32_t b = 0; b < 8; b++) {
    if (b != lost) {
      assert(push(b));
    }
  }
  for (uint32_t b = 0; b < lost; b++) {
    assert(read_block(b) == 0U);
  }
  assert(read_block(lost) == FRAME);

  assert(!push(lost));
  assert(audio_timeline_count(&t) == 4U); // blocks 4..7

  // Three revolutions: every frame that shares the late block's slot plays.
  for (uint32_t b = lost + 1; b < lost + 3 * CAPACITY; b++) {
    if (b >= 8) {
      assert(push(b));
    }
    assert(read_block(b) == 0U);
  }
  assert(audio_timeline_count(&t) == 0U);
  printf("  late retransmit after a conceal is refused: ok\n");
}

// A duplicate of a block already played is no longer stored a second time.
static void test_duplicate_of_played(void) {
  setup();
  assert(push(0));
  assert(push(1));
  assert(read_block(0) == 0U);
  assert(!push(0));
  assert(push(1)); // still buffered: an ordinary duplicate
  assert(audio_timeline_count(&t) == 1U);
  printf("  duplicate of a played block is refused: ok\n");
}

// A reader that reads only part of a block keeps it: the block's tail is still
// ahead of the floor.
static void test_partial_read(void) {
  setup();
  assert(push(0));
  int16_t out[FRAME * 2U];
  size_t concealed = 0;
  assert(audio_timeline_read(&t, EPOCH, rtp_of(0), out, FRAME / 2U, 2, true,
                             &concealed) == FRAME / 2U);
  assert(push(0)); // duplicate of a live block
  assert(audio_timeline_count(&t) == 1U);
  printf("  partly read block stays: ok\n");
}

// After a re-anchor the old read position says nothing about where playing
// resumes, so audio behind it is accepted again.
static void test_clear_floor(void) {
  setup();
  for (uint32_t b = 0; b < 4; b++) {
    assert(push(b));
    assert(read_block(b) == 0U);
  }
  assert(!push(1));
  audio_timeline_clear_playback_floor(&t);
  assert(push(1));
  printf("  cleared floor accepts earlier audio: ok\n");
}

// A floor from another epoch does not apply.
static void test_other_epoch(void) {
  setup();
  audio_timeline_set_playback_floor(&t, EPOCH + 1U, rtp_of(10));
  assert(push(2));
  printf("  floor of another epoch is ignored: ok\n");
}

int main(void) {
  test_late_retransmit();
  test_duplicate_of_played();
  test_partial_read();
  test_clear_floor();
  test_other_epoch();
  audio_timeline_deinit(&t);
  printf("audio timeline: all tests passed\n");
  return 0;
}
