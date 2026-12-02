// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The badge's equaliser settings: each mode's own values (Simple's three
 * gains, Advanced's fifteen, Pro's sections per channel), kept in NVS and
 * played through the software EQ (audio_eq). The badge has no SPIFFS for
 * audio_eq to keep its chains in, so this is also what restores the EQ at
 * boot. Behind the settings menu's menu_env_t; see eq.h for the modes.
 */
#pragma once

#include "eq.h"

/** Load the settings and play the mode's chain. After audio_eq_init(). */
void eq_store_init(void);

int eq_store_mode(void);
void eq_store_set_mode(int mode);
float eq_store_gain(int mode, int band);
void eq_store_set_gain(int mode, int band, float db);
int eq_store_channel(void);
void eq_store_set_channel(int channel);
void eq_store_section(int slot, tas58xx_bq_t *out);
void eq_store_set_section(int slot, const tas58xx_bq_t *bq);
/** Write what changed to NVS. */
void eq_store_save(void);
