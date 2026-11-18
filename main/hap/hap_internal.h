// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hap.h"

/**
 * Derive the event channel keys from the secret the control keys come from.
 * The receiver writes with the "Write" key here, unlike the control channel:
 * the sender opens the event connection, so the roles are reversed.
 */
void hap_derive_event_keys(hap_session_t *session, const uint8_t *secret,
                           size_t secret_len);

int hap_hkdf_sha512(const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                    size_t ikm_len, const uint8_t *info, size_t info_len,
                    uint8_t *okm, size_t okm_len);
