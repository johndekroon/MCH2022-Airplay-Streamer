// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * Cover art for the MCH2022 badge: a JPEG from the sender, decoded with the
 * TJpgDec in the ESP32's ROM into a UI_COVER x UI_COVER RGB565 square (the
 * centre of the image, each pixel the average of the area it covers).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Decode @p jpeg into @p out (UI_COVER * UI_COVER pixels). False, with @p out
 * untouched, for an image it cannot read (PNG, progressive JPEG, too small,
 * out of memory).
 */
bool cover_decode(const uint8_t *jpeg, size_t len, uint16_t *out);
