// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * flow3r shoulder buttons: debounce and gestures.
 *
 * Each shoulder button is a three-way switch (push left, push right, press
 * down). Following the badge's own firmware, one is the "app" button and the
 * other the "OS" button; by default the left one is the app button.
 *
 *   OS button  (right):  left / right  volume down / up, repeats while held
 *                        press         mute / unmute
 *                        hold 1 s      screen off / on
 *   App button (left):   left / right  previous / next track
 *                        press         play / pause
 *                        hold 1 s      information page (name, network)
 *
 * Pure logic with no hardware access, so it can be tested on the host: feed
 * it the sampled switch positions and a millisecond clock.
 */

#include <stdbool.h>
#include <stdint.h>

#define FLOW3R_BUTTONS_DEBOUNCE_SAMPLES 2
#define FLOW3R_BUTTONS_LONG_PRESS_MS    1000
#define FLOW3R_BUTTONS_REPEAT_DELAY_MS  600
#define FLOW3R_BUTTONS_REPEAT_MS        200
#define FLOW3R_BUTTONS_MAX_ACTIONS      4

typedef enum {
  FLOW3R_POS_NONE = 0,
  FLOW3R_POS_LEFT,
  FLOW3R_POS_MID,
  FLOW3R_POS_RIGHT,
} flow3r_pos_t;

typedef enum {
  FLOW3R_ACTION_NONE = 0,
  FLOW3R_ACTION_VOLUME_DOWN,
  FLOW3R_ACTION_VOLUME_UP,
  FLOW3R_ACTION_MUTE_TOGGLE,
  FLOW3R_ACTION_SCREEN_TOGGLE,
  FLOW3R_ACTION_PREV,
  FLOW3R_ACTION_NEXT,
  FLOW3R_ACTION_PLAY_PAUSE,
  FLOW3R_ACTION_INFO_TOGGLE,
} flow3r_action_t;

typedef struct {
  flow3r_pos_t stable;    // debounced position
  flow3r_pos_t candidate; // position being debounced
  uint8_t candidate_count;
  uint32_t pressed_at_ms;
  uint32_t next_repeat_ms;
  bool long_fired;
} flow3r_button_t;

typedef struct {
  flow3r_button_t app;
  flow3r_button_t os;
  bool swapped; // right shoulder is the app button
} flow3r_buttons_t;

/**
 * @param swapped  true to make the right shoulder the app button, as the
 *                 badge's "Swap Buttons" setting does
 */
void flow3r_buttons_init(flow3r_buttons_t *buttons, bool swapped);

/**
 * Feed one sample of both switches.
 *
 * @param left, right  raw positions of the left and right shoulder buttons
 * @param now_ms       monotonic time of the sample
 * @param out          receives the actions this sample triggers
 * @return number of actions written to @p out (at most
 *         FLOW3R_BUTTONS_MAX_ACTIONS)
 */
int flow3r_buttons_update(flow3r_buttons_t *buttons, flow3r_pos_t left,
                          flow3r_pos_t right, uint32_t now_ms,
                          flow3r_action_t *out);

/**
 * Human-readable action name, for logs.
 */
const char *flow3r_action_name(flow3r_action_t action);
