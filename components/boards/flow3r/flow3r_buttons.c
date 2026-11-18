// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_buttons.h"

#include <stddef.h>

typedef enum {
  ROLE_APP,
  ROLE_OS,
} role_t;

void flow3r_buttons_init(flow3r_buttons_t *buttons, bool swapped) {
  *buttons = (flow3r_buttons_t){0};
  buttons->swapped = swapped;
}

static bool time_reached(uint32_t now_ms, uint32_t when_ms) {
  return (int32_t)(now_ms - when_ms) >= 0;
}

static void emit(flow3r_action_t *out, int *count, flow3r_action_t action) {
  if (*count < FLOW3R_BUTTONS_MAX_ACTIONS) {
    out[(*count)++] = action;
  }
}

// A side was pushed (left or right) and became stable.
static void on_push(role_t role, flow3r_button_t *button, flow3r_pos_t pos,
                    uint32_t now_ms, flow3r_action_t *out, int *count) {
  bool left = pos == FLOW3R_POS_LEFT;
  if (role == ROLE_OS) {
    emit(out, count,
         left ? FLOW3R_ACTION_VOLUME_DOWN : FLOW3R_ACTION_VOLUME_UP);
    button->next_repeat_ms = now_ms + FLOW3R_BUTTONS_REPEAT_DELAY_MS;
  } else {
    emit(out, count, left ? FLOW3R_ACTION_PREV : FLOW3R_ACTION_NEXT);
  }
}

static void update_button(role_t role, flow3r_button_t *button,
                          flow3r_pos_t raw, uint32_t now_ms,
                          flow3r_action_t *out, int *count) {
  // Debounce: a position counts once it is seen on enough samples in a row.
  if (raw != button->candidate) {
    button->candidate = raw;
    button->candidate_count = 1;
  } else if (button->candidate_count < FLOW3R_BUTTONS_DEBOUNCE_SAMPLES) {
    button->candidate_count++;
  }

  if (button->candidate_count >= FLOW3R_BUTTONS_DEBOUNCE_SAMPLES &&
      button->candidate != button->stable) {
    flow3r_pos_t old = button->stable;
    button->stable = button->candidate;

    // Leaving the pressed-down position: a short press acts on release, so
    // that a long press never also triggers it.
    if (old == FLOW3R_POS_MID && !button->long_fired) {
      emit(out, count,
           role == ROLE_OS ? FLOW3R_ACTION_MUTE_TOGGLE
                           : FLOW3R_ACTION_PLAY_PAUSE);
    }

    button->pressed_at_ms = now_ms;
    button->long_fired = false;
    if (button->stable == FLOW3R_POS_LEFT ||
        button->stable == FLOW3R_POS_RIGHT) {
      on_push(role, button, button->stable, now_ms, out, count);
    }
    return;
  }

  switch (button->stable) {
  case FLOW3R_POS_MID:
    if (!button->long_fired &&
        time_reached(now_ms,
                     button->pressed_at_ms + FLOW3R_BUTTONS_LONG_PRESS_MS)) {
      button->long_fired = true;
      emit(out, count,
           role == ROLE_OS ? FLOW3R_ACTION_SCREEN_TOGGLE
                           : FLOW3R_ACTION_INFO_TOGGLE);
    }
    break;
  case FLOW3R_POS_LEFT:
  case FLOW3R_POS_RIGHT:
    // Only the volume repeats; skipping tracks while held would race
    // through an album.
    if (role == ROLE_OS && time_reached(now_ms, button->next_repeat_ms)) {
      emit(out, count,
           button->stable == FLOW3R_POS_LEFT ? FLOW3R_ACTION_VOLUME_DOWN
                                             : FLOW3R_ACTION_VOLUME_UP);
      button->next_repeat_ms = now_ms + FLOW3R_BUTTONS_REPEAT_MS;
    }
    break;
  case FLOW3R_POS_NONE:
    break;
  }
}

int flow3r_buttons_update(flow3r_buttons_t *buttons, flow3r_pos_t left,
                          flow3r_pos_t right, uint32_t now_ms,
                          flow3r_action_t *out) {
  int count = 0;
  flow3r_pos_t app_raw = buttons->swapped ? right : left;
  flow3r_pos_t os_raw = buttons->swapped ? left : right;
  update_button(ROLE_APP, &buttons->app, app_raw, now_ms, out, &count);
  update_button(ROLE_OS, &buttons->os, os_raw, now_ms, out, &count);
  return count;
}

const char *flow3r_action_name(flow3r_action_t action) {
  switch (action) {
  case FLOW3R_ACTION_VOLUME_DOWN:
    return "volume down";
  case FLOW3R_ACTION_VOLUME_UP:
    return "volume up";
  case FLOW3R_ACTION_MUTE_TOGGLE:
    return "mute";
  case FLOW3R_ACTION_SCREEN_TOGGLE:
    return "screen";
  case FLOW3R_ACTION_PREV:
    return "previous";
  case FLOW3R_ACTION_NEXT:
    return "next";
  case FLOW3R_ACTION_PLAY_PAUSE:
    return "play/pause";
  case FLOW3R_ACTION_INFO_TOGGLE:
    return "info";
  case FLOW3R_ACTION_NONE:
    break;
  }
  return "none";
}
