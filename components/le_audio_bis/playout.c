#include "playout.h"

// A late arrival moves the anchor by 1/LATE_GAIN of its lateness: jitter
// barely moves it, a clock running slow for seconds does.
#define LATE_GAIN 32
// More than this many SDUs behind: the stream jumped (resync), start over.
#define MAX_GAP 50

void playout_init(playout_t *p, uint32_t interval_us, uint32_t grace_us) {
  p->interval_us = interval_us;
  p->grace_us = grace_us;
  playout_reset(p);
}

void playout_reset(playout_t *p) {
  p->started = false;
  p->next_idx = 0;
  p->anchor_us = 0;
}

static int64_t due_us(const playout_t *p, uint64_t idx) {
  return p->anchor_us + (int64_t)idx * p->interval_us + p->grace_us;
}

int32_t playout_arrive(playout_t *p, uint64_t idx, int64_t now_us) {
  if (!p->started || idx > p->next_idx + MAX_GAP ||
      idx + MAX_GAP < p->next_idx) {
    p->started = true;
    p->anchor_us = now_us - (int64_t)idx * p->interval_us;
    p->next_idx = idx + 1;
    return 0;
  }
  if (idx < p->next_idx) {
    return -1; // concealed already
  }
  // Follow the clock: an early arrival pulls the anchor in at once (the
  // earliest arrivals are the true timing), a late one only a little.
  int64_t expected = p->anchor_us + (int64_t)idx * p->interval_us;
  int64_t err = now_us - expected;
  p->anchor_us += err < 0 ? err : err / LATE_GAIN;
  int32_t gap = (int32_t)(idx - p->next_idx);
  p->next_idx = idx + 1;
  return gap;
}

uint32_t playout_overdue(playout_t *p, int64_t now_us) {
  if (!p->started) {
    return 0;
  }
  uint32_t n = 0;
  while (now_us > due_us(p, p->next_idx) && n < MAX_GAP) {
    p->next_idx++;
    n++;
  }
  return n;
}
