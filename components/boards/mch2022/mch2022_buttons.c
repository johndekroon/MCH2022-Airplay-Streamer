// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mch2022_buttons.h"

#include <stddef.h>

void mch2022_buttons_init(mch2022_buttons_t *buttons) {
  *buttons = (mch2022_buttons_t){0};
}

static bool time_reached(uint32_t now_ms, uint32_t when_ms) {
  return (int32_t)(now_ms - when_ms) >= 0;
}

#define DIRECTIONS \
  (MCH2022_IN2_UP | MCH2022_IN2_DOWN | MCH2022_IN2_LEFT | MCH2022_IN2_RIGHT)

static void emit(mch2022_action_t *out, uint16_t *repeat, int *count,
                 mch2022_action_t action, uint16_t n) {
  if (*count < MCH2022_BUTTONS_MAX_ACTIONS) {
    if (repeat) {
      repeat[*count] = n;
    }
    out[(*count)++] = action;
  }
}

// What a joystick direction does, pressed or held.
static mch2022_action_t direction_action(uint8_t dir, bool held) {
  switch (dir) {
  case MCH2022_IN2_UP:
    return MCH2022_ACTION_VOLUME_UP;
  case MCH2022_IN2_DOWN:
    return MCH2022_ACTION_VOLUME_DOWN;
  case MCH2022_IN2_LEFT:
    return held ? MCH2022_ACTION_PREV_HELD : MCH2022_ACTION_PREV;
  default:
    return held ? MCH2022_ACTION_NEXT_HELD : MCH2022_ACTION_NEXT;
  }
}

int mch2022_buttons_update(mch2022_buttons_t *buttons, uint8_t in1, uint8_t in2,
                           uint32_t now_ms,
                           mch2022_action_t out[MCH2022_BUTTONS_MAX_ACTIONS],
                           uint16_t repeat[MCH2022_BUTTONS_MAX_ACTIONS]) {
  const uint8_t down1 = in1 & ~buttons->in1;
  const uint8_t down2 = in2 & ~buttons->in2;
  int count = 0;

  buttons->in1 = in1;
  buttons->in2 = in2;

  if (down1 & MCH2022_IN1_HOME) {
    emit(out, repeat, &count, MCH2022_ACTION_EXIT, 0);
  }
  if ((down1 & MCH2022_IN1_A) || (down2 & MCH2022_IN2_PRESS)) {
    emit(out, repeat, &count, MCH2022_ACTION_PLAY_PAUSE, 0);
  }
  if (down1 & MCH2022_IN1_B) {
    emit(out, repeat, &count, MCH2022_ACTION_MUTE_TOGGLE, 0);
  }
  if (down1 & MCH2022_IN1_MENU) {
    emit(out, repeat, &count, MCH2022_ACTION_MENU, 0);
  }
  if (down1 & MCH2022_IN1_SELECT) {
    emit(out, repeat, &count, MCH2022_ACTION_SELECT, 0);
  }
  if (down1 & MCH2022_IN1_START) {
    emit(out, repeat, &count, MCH2022_ACTION_START, 0);
  }

  // The joystick: once on the press, then repeating while held. Up wins
  // over down if both, as left over right.
  static const uint8_t k_order[4] = {MCH2022_IN2_LEFT, MCH2022_IN2_RIGHT,
                                     MCH2022_IN2_UP, MCH2022_IN2_DOWN};
  bool pressed_vertical = false;
  bool pressed_horizontal = false;
  for (int i = 0; i < 4; i++) {
    const uint8_t dir = k_order[i];
    const bool vertical = dir == MCH2022_IN2_UP || dir == MCH2022_IN2_DOWN;
    bool *pressed = vertical ? &pressed_vertical : &pressed_horizontal;
    if ((down2 & dir) && !*pressed) {
      *pressed = true;
      emit(out, repeat, &count, direction_action(dir, false), 0);
      buttons->held = dir;
      buttons->repeats = 0;
      buttons->next_repeat_ms = now_ms + MCH2022_BUTTONS_REPEAT_DELAY_MS;
    }
  }
  if (!(in2 & buttons->held)) {
    buttons->held = 0;
  } else if (!(down2 & DIRECTIONS) &&
             time_reached(now_ms, buttons->next_repeat_ms)) {
    if (buttons->repeats < UINT16_MAX) {
      buttons->repeats++;
    }
    emit(out, repeat, &count, direction_action(buttons->held, true),
         buttons->repeats);
    buttons->next_repeat_ms = now_ms + MCH2022_BUTTONS_REPEAT_MS;
  }
  return count;
}

uint8_t mch2022_buttons_turn_over(uint8_t in2) {
  uint8_t out = in2 & (uint8_t)~DIRECTIONS;
  out |= (in2 & MCH2022_IN2_UP) ? MCH2022_IN2_DOWN : 0;
  out |= (in2 & MCH2022_IN2_DOWN) ? MCH2022_IN2_UP : 0;
  out |= (in2 & MCH2022_IN2_LEFT) ? MCH2022_IN2_RIGHT : 0;
  out |= (in2 & MCH2022_IN2_RIGHT) ? MCH2022_IN2_LEFT : 0;
  return out;
}

bool mch2022_buttons_repeating(const mch2022_buttons_t *buttons) {
  return (buttons->in2 & buttons->held) != 0;
}

const char *mch2022_action_name(mch2022_action_t action) {
  switch (action) {
  case MCH2022_ACTION_VOLUME_DOWN:
    return "volume down";
  case MCH2022_ACTION_VOLUME_UP:
    return "volume up";
  case MCH2022_ACTION_MUTE_TOGGLE:
    return "mute";
  case MCH2022_ACTION_PREV:
    return "previous";
  case MCH2022_ACTION_NEXT:
    return "next";
  case MCH2022_ACTION_PLAY_PAUSE:
    return "play/pause";
  case MCH2022_ACTION_EXIT:
    return "exit";
  case MCH2022_ACTION_MENU:
    return "menu";
  case MCH2022_ACTION_SELECT:
    return "select";
  case MCH2022_ACTION_START:
    return "start";
  case MCH2022_ACTION_PREV_HELD:
    return "previous (held)";
  case MCH2022_ACTION_NEXT_HELD:
    return "next (held)";
  case MCH2022_ACTION_NONE:
    break;
  }
  return "none";
}
