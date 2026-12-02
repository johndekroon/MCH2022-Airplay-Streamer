// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Stub — display_init() provided as inline no-op in display.h
// when CONFIG_DISPLAY_ENABLED is not set.
// This file exists solely to give the component a non-INTERFACE CMake target.
#include "display.h"

typedef int display_stub_unused;

#ifdef CONFIG_DISPLAY_ENABLED
// Drivers that act on hints define their own display_hint().
__attribute__((weak)) void display_hint(display_hint_t hint) {
  (void)hint;
}

// And those with menus define display_input().
__attribute__((weak)) bool display_input(display_input_t in, int repeat) {
  (void)in;
  (void)repeat;
  return false;
}
#endif
