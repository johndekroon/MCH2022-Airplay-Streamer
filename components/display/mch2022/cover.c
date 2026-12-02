// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cover.h"

#include "gfx.h"
#include "ui.h"

#include "esp32/rom/tjpgd.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include <string.h>

static const char *TAG = "cover";

#define N         UI_COVER
#define WORK_SIZE 3100 // what TJpgDec needs with its 512-byte input buffer

typedef struct {
  const uint8_t *src;
  size_t len, pos;
  // The square cut from the decoded (scaled) image and where it starts.
  int side, off_x, off_y;
  // Per output pixel: summed channels and how many pixels went in.
  uint16_t *sum;  // N * N * 3
  uint8_t *count; // N * N
} job_t;

static UINT read_jpeg(JDEC *jd, BYTE *buf, UINT n) {
  job_t *job = jd->device;
  const size_t left = job->len - job->pos;
  if (n > left) {
    n = (UINT)left;
  }
  if (buf) {
    memcpy(buf, job->src + job->pos, n);
  }
  job->pos += n;
  return n;
}

// TJpgDec hands over the image in MCU blocks of RGB888, already scaled.
static UINT take_block(JDEC *jd, void *bitmap, JRECT *rect) {
  job_t *job = jd->device;
  const BYTE *px = bitmap;
  for (int y = rect->top; y <= rect->bottom; y++) {
    const int sy = y - job->off_y;
    for (int x = rect->left; x <= rect->right; x++, px += 3) {
      const int sx = x - job->off_x;
      if (sx < 0 || sy < 0 || sx >= job->side || sy >= job->side) {
        continue;
      }
      const int i = (sy * N / job->side) * N + sx * N / job->side;
      job->sum[i * 3] += px[0];
      job->sum[i * 3 + 1] += px[1];
      job->sum[i * 3 + 2] += px[2];
      job->count[i]++;
    }
  }
  return 1;
}

bool cover_decode(const uint8_t *jpeg, size_t len, uint16_t *out) {
  job_t job = {.src = jpeg, .len = len};
  void *work = heap_caps_malloc(WORK_SIZE, MALLOC_CAP_SPIRAM);
  job.sum = heap_caps_calloc(N * N * 3, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  job.count = heap_caps_calloc(N * N, 1, MALLOC_CAP_SPIRAM);
  bool ok = false;
  if (!work || !job.sum || !job.count) {
    ESP_LOGW(TAG, "Out of memory");
    goto done;
  }

  JDEC jd;
  JRESULT res = jd_prepare(&jd, read_jpeg, work, WORK_SIZE, &job);
  if (res != JDR_OK) {
    ESP_LOGW(TAG, "Not a JPEG it can read (%d)", (int)res);
    goto done;
  }
  // The largest ROM scale (1/1 .. 1/8) that still leaves at least N pixels
  // on the short side; the averaging does the rest.
  const int short_side = jd.width < jd.height ? (int)jd.width : (int)jd.height;
  int scale = 0;
  while (scale < 3 && (short_side >> (scale + 1)) >= N) {
    scale++;
  }
  const int w = (int)jd.width >> scale, h = (int)jd.height >> scale;
  job.side = w < h ? w : h;
  if (job.side < N / 2) {
    ESP_LOGW(TAG, "Too small: %ux%u", jd.width, jd.height);
    goto done;
  }
  job.off_x = (w - job.side) / 2;
  job.off_y = (h - job.side) / 2;
  res = jd_decomp(&jd, take_block, (BYTE)scale);
  if (res != JDR_OK) {
    ESP_LOGW(TAG, "Decode failed (%d)", (int)res);
    goto done;
  }

  for (int i = 0; i < N * N; i++) {
    const unsigned c = job.count[i] ? job.count[i] : 1U;
    const uint32_t rgb = ((uint32_t)(job.sum[i * 3] / c) << 16) |
                         ((uint32_t)(job.sum[i * 3 + 1] / c) << 8) |
                         (uint32_t)(job.sum[i * 3 + 2] / c);
    out[i] = GFX_RGB(rgb);
  }
  ESP_LOGI(TAG, "Cover %ux%u at 1/%d", jd.width, jd.height, 1 << scale);
  ok = true;

done:
  heap_caps_free(work);
  heap_caps_free(job.sum);
  heap_caps_free(job.count);
  return ok;
}
