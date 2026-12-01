// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow3r_settings.h"

#include "cJSON.h"

#include <string.h>

// settings.json nests every key by its dotted name, e.g. "system.wifi.ssid"
// is {"system": {"wifi": {"ssid": ...}}}.
static const cJSON *lookup(const cJSON *root, const char *const *path,
                           size_t depth) {
  const cJSON *node = root;
  for (size_t i = 0; i < depth && node; i++) {
    node = cJSON_IsObject(node)
               ? cJSON_GetObjectItemCaseSensitive(node, path[i])
               : NULL;
  }
  return node;
}

static void copy_string(const cJSON *root, const char *const *path,
                        size_t depth, char *out, size_t len) {
  const cJSON *node = lookup(root, path, depth);
  if (cJSON_IsString(node) && node->valuestring) {
    size_t n = strlen(node->valuestring);
    if (n < len) {
      memcpy(out, node->valuestring, n + 1);
    }
  }
}

bool flow3r_settings_parse(const char *json, flow3r_settings_t *out) {
  memset(out, 0, sizeof(*out));
  if (json == NULL) {
    return false;
  }
  cJSON *root = cJSON_Parse(json);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return false;
  }

  static const char *const ssid[] = {"system", "wifi", "ssid"};
  static const char *const psk[] = {"system", "wifi", "psk"};
  static const char *const hostname[] = {"system", "hostname"};
  static const char *const swap[] = {"system", "swap_buttons"};

  // A value that does not fit is dropped rather than cut short: a
  // truncated network name or key would never connect.
  copy_string(root, ssid, 3, out->wifi_ssid, sizeof(out->wifi_ssid));
  copy_string(root, psk, 3, out->wifi_psk, sizeof(out->wifi_psk));
  copy_string(root, hostname, 2, out->hostname, sizeof(out->hostname));
  out->swap_buttons = cJSON_IsTrue(lookup(root, swap, 2));

  cJSON_Delete(root);
  return true;
}
