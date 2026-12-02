// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef int esp_err_t;
#define ESP_OK              0
#define ESP_ERR_NO_MEM      0x101
#define ESP_ERR_INVALID_ARG 0x102

#define ESP_LOGW(tag, ...) ((void)(tag))

// One thread: the critical sections and the space semaphore have nothing to
// guard against.
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m)        ((void)(m))
#define portEXIT_CRITICAL(m)         ((void)(m))

typedef uint32_t TickType_t;
#define pdTRUE            1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
typedef int *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateBinary(void) {
  return calloc(1, sizeof(int));
}
static inline void vSemaphoreDelete(SemaphoreHandle_t s) {
  free(s);
}
static inline int xSemaphoreGive(SemaphoreHandle_t s) {
  *s = 1;
  return pdTRUE;
}
static inline int xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
  (void)ticks;
  int was = *s;
  *s = 0;
  return was;
}

// Only set_frame_samples() waiting out a reader yields; one thread never does.
static inline void vTaskDelay(TickType_t ticks) {
  (void)ticks;
}
