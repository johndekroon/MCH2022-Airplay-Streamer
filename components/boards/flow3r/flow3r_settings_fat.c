// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * Read-only access to the badge firmware's FAT partition.
 *
 * The flow3r firmware keeps a FAT filesystem behind wear levelling on the
 * "vfs" partition (mounted as /flash there). Only settings.json is read, with
 * FatFs directly rather than through the VFS, and the partition is released
 * again straight away: nothing here writes to it, so the badge firmware finds
 * its files untouched when it is flashed back.
 */

#include "flow3r_settings.h"

#include "diskio_impl.h"
#include "diskio_wl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "ff.h"
#include "wear_levelling.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char TAG[] = "flow3r_settings";

#define SETTINGS_FILE     "settings.json"
#define SETTINGS_MAX_SIZE (16 * 1024)

// Read the whole settings file from a mounted drive. Returns a heap string
// the caller frees, or NULL.
static char *read_settings_file(const char *drive) {
  char path[32];
  snprintf(path, sizeof(path), "%s/%s", drive, SETTINGS_FILE);

  // Zeroed: with CONFIG_FATFS_USE_DYN_BUFFERS f_open only allocates the
  // sector buffer when file.buf is NULL, and f_close frees it.
  FIL file = {0};
  FRESULT res = f_open(&file, path, FA_READ);
  if (res != FR_OK) {
    ESP_LOGI(TAG, "No %s on the flow3r partition (%d)", SETTINGS_FILE,
             (int)res);
    return NULL;
  }

  char *json = NULL;
  FSIZE_t size = f_size(&file);
  if (size == 0 || size > SETTINGS_MAX_SIZE) {
    ESP_LOGW(TAG, "%s has an unexpected size (%lu)", SETTINGS_FILE,
             (unsigned long)size);
  } else {
    json = heap_caps_malloc((size_t)size + 1, MALLOC_CAP_SPIRAM);
    UINT got = 0;
    if (json != NULL &&
        (f_read(&file, json, (UINT)size, &got) != FR_OK || got != size)) {
      ESP_LOGW(TAG, "Reading %s failed", SETTINGS_FILE);
      free(json);
      json = NULL;
    }
    if (json != NULL) {
      json[size] = '\0';
    }
  }
  f_close(&file);
  return json;
}

// Mount the FAT filesystem on a wear-levelled partition, read the settings
// and unmount. Returns a heap string the caller frees, or NULL.
static char *read_from_wl(wl_handle_t wl) {
  BYTE pdrv = 0xFF;
  if (ff_diskio_get_drive(&pdrv) != ESP_OK ||
      ff_diskio_register_wl_partition(pdrv, wl) != ESP_OK) {
    ESP_LOGW(TAG, "No FatFs drive available");
    return NULL;
  }

  char *json = NULL;
  FATFS *fs = calloc(1, sizeof(FATFS));
  char drive[3] = {(char)('0' + pdrv), ':', 0};
  if (fs != NULL) {
    FRESULT res = f_mount(fs, drive, 1);
    if (res == FR_OK) {
      json = read_settings_file(drive);
      f_mount(NULL, drive, 0);
    } else {
      ESP_LOGW(TAG, "f_mount failed (%d)", (int)res);
    }
    free(fs);
  }
  ff_diskio_clear_pdrv_wl(wl);
  return json;
}

bool flow3r_settings_read(flow3r_settings_t *out) {
  memset(out, 0, sizeof(*out));

  const esp_partition_t *part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "vfs");
  if (part == NULL) {
    ESP_LOGI(TAG, "No flow3r FAT partition");
    return false;
  }

  wl_handle_t wl = WL_INVALID_HANDLE;
  if (wl_mount(part, &wl) != ESP_OK) {
    ESP_LOGW(TAG, "Wear levelling mount failed");
    return false;
  }
  char *json = read_from_wl(wl);
  wl_unmount(wl);

  if (json == NULL) {
    return false;
  }
  bool ok = flow3r_settings_parse(json, out);
  if (!ok) {
    ESP_LOGW(TAG, "%s is not valid JSON", SETTINGS_FILE);
  }
  free(json);
  return ok;
}
