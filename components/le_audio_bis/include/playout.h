#pragma once

#include <stdbool.h>
#include <stdint.h>

// When each SDU of a BIS is due, so a missing one is concealed on time
// rather than when the next one happens to arrive. A run of empty or lost
// PDUs would otherwise leave the output without audio for the whole run
// and then flood it. SDU index k is due at anchor + k * interval + grace;
// the anchor follows the arrivals (quickly when they come early, slowly when
// late) so it tracks the drift between the broadcaster's and our clock.
// Pure code: tests/le_audio_bis runs it on the host.

typedef struct {
  int64_t interval_us;
  int64_t grace_us;
  bool started;
  uint64_t next_idx; // the next SDU index to play
  int64_t anchor_us; // arrival time of SDU index 0, extrapolated
} playout_t;

void playout_init(playout_t *p, uint32_t interval_us, uint32_t grace_us);

// SDU idx has arrived at now. Returns how many SDUs before it must be
// concealed first (they never came), or -1 if it is too late: its slot has
// been concealed already and it is to be dropped.
int32_t playout_arrive(playout_t *p, uint64_t idx, int64_t now_us);

// Time has passed: how many SDUs are overdue and must be concealed now.
uint32_t playout_overdue(playout_t *p, int64_t now_us);

// Forget the timing (stream restarted).
void playout_reset(playout_t *p);
