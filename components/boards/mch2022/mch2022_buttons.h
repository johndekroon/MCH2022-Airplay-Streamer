// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * MCH2022 badge buttons, as the RP2040 reports them: two input bytes
 * (INPUT1: home, menu, start, A, B, -, -, select; INPUT2: joystick left,
 * press, down, up, right), a bit set while the button is held.
 *
 * Joystick up/down change the volume and repeat while held, left/right skip
 * (and repeat as *_HELD, which only a menu uses), pressing the joystick or A
 * plays/pauses, B mutes, Home leaves for the launcher; Menu, Select and Start
 * are for the display's menu. Pure logic, host-tested in tests/mch2022_buttons.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MCH2022_BUTTONS_REPEAT_DELAY_MS 500
#define MCH2022_BUTTONS_REPEAT_MS       150
#define MCH2022_BUTTONS_MAX_ACTIONS     8

// INPUT1 bits
#define MCH2022_IN1_HOME   (1u << 0)
#define MCH2022_IN1_MENU   (1u << 1)
#define MCH2022_IN1_START  (1u << 2)
#define MCH2022_IN1_A      (1u << 3)
#define MCH2022_IN1_B      (1u << 4)
#define MCH2022_IN1_SELECT (1u << 7)
// INPUT2 bits
#define MCH2022_IN2_LEFT  (1u << 0)
#define MCH2022_IN2_PRESS (1u << 1)
#define MCH2022_IN2_DOWN  (1u << 2)
#define MCH2022_IN2_UP    (1u << 3)
#define MCH2022_IN2_RIGHT (1u << 4)

typedef enum {
  MCH2022_ACTION_NONE = 0,
  MCH2022_ACTION_VOLUME_DOWN,
  MCH2022_ACTION_VOLUME_UP,
  MCH2022_ACTION_MUTE_TOGGLE,
  MCH2022_ACTION_PREV,
  MCH2022_ACTION_NEXT,
  MCH2022_ACTION_PLAY_PAUSE,
  MCH2022_ACTION_EXIT,
  MCH2022_ACTION_MENU,
  MCH2022_ACTION_SELECT,
  MCH2022_ACTION_START,
  MCH2022_ACTION_PREV_HELD, ///< left held: a menu steps on, playback ignores it
  MCH2022_ACTION_NEXT_HELD,
} mch2022_action_t;

typedef struct {
  uint8_t in1; // last reported state
  uint8_t in2;
  uint8_t held;            // the joystick direction that repeats (INPUT2 bit)
  uint16_t repeats;        // how often it has
  uint32_t next_repeat_ms; // when it acts again
} mch2022_buttons_t;

void mch2022_buttons_init(mch2022_buttons_t *buttons);

/**
 * Feed a new input state (or the same one again, for repeats). Writes the
 * resulting actions to out and returns how many. @p repeat, if given, gets
 * for each action 0 for a press or n for its nth repeat, so a menu can take
 * bigger steps the longer a direction is held.
 */
int mch2022_buttons_update(mch2022_buttons_t *buttons, uint8_t in1, uint8_t in2,
                           uint32_t now_ms,
                           mch2022_action_t out[MCH2022_BUTTONS_MAX_ACTIONS],
                           uint16_t repeat[MCH2022_BUTTONS_MAX_ACTIONS]);

/**
 * The joystick as seen from a badge held upside down: up is down and left is
 * right. INPUT2's other bits pass unchanged.
 */
uint8_t mch2022_buttons_turn_over(uint8_t in2);

/** Whether a joystick direction is held, so the caller keeps polling for
 *  repeats. */
bool mch2022_buttons_repeating(const mch2022_buttons_t *buttons);

/** Name for logs and the test hook ("volume up", ...). */
const char *mch2022_action_name(mch2022_action_t action);
