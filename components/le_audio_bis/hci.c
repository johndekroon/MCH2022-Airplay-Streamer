#include "hci.h"

#include <string.h>

#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

static const char *TAG = "hci";

#define EVT_MAX       264
#define EVT_QUEUE_LEN 64

typedef struct {
  uint16_t len;
  uint8_t data[EVT_MAX];
} hci_pkt_t;

static QueueHandle_t s_rx_queue;
static SemaphoreHandle_t s_cmd_done;
static SemaphoreHandle_t s_cmd_lock;
static hci_le_meta_cb_t s_le_meta_cb;
static volatile uint32_t s_dropped;
static volatile uint32_t s_timeouts;

static uint16_t s_pending_op;
static int s_status;
static uint8_t s_ret[EVT_MAX];
static size_t s_ret_len;

static void controller_ready(void) {
}

// Runs in the controller's context: copy and get out.
static int controller_rx(uint8_t *data, uint16_t len) {
  static hci_pkt_t pkt;
  if (len > EVT_MAX) {
    len = EVT_MAX;
  }
  pkt.len = len;
  memcpy(pkt.data, data, len);
  if (xQueueSend(s_rx_queue, &pkt, 0) != pdTRUE) {
    s_dropped++;
  }
  return 0;
}

static const esp_vhci_host_callback_t s_vhci_cb = {
    .notify_host_send_available = controller_ready,
    .notify_host_recv = controller_rx,
};

static void complete(uint16_t op, int status, const uint8_t *ret, size_t len) {
  if (op != s_pending_op) {
    return;
  }
  s_status = status;
  s_ret_len = len < sizeof(s_ret) ? len : sizeof(s_ret);
  if (s_ret_len) {
    memcpy(s_ret, ret, s_ret_len);
  }
  s_pending_op = 0;
  xSemaphoreGive(s_cmd_done);
}

static void handle_event(const uint8_t *p, size_t len) {
  if (len < 3 || p[0] != 0x04) {
    return;
  }
  uint8_t code = p[1];
  const uint8_t *e = p + 3;
  size_t elen = p[2];
  if (elen > len - 3) {
    elen = len - 3;
  }
  switch (code) {
  case 0x0E: // Command Complete: num, opcode, status, return params
    if (elen >= 4) {
      complete(e[1] | (e[2] << 8), e[3], e + 4, elen - 4);
    } else if (elen == 3) {
      complete(e[1] | (e[2] << 8), 0, NULL, 0);
    }
    break;
  case 0x0F: // Command Status: status, num, opcode
    if (elen >= 4 && e[0] != 0) {
      complete(e[2] | (e[3] << 8), e[0], NULL, 0);
    } else if (elen >= 4) {
      complete(e[2] | (e[3] << 8), 0, NULL, 0);
    }
    break;
  case 0x3E:
    if (elen >= 1 && s_le_meta_cb) {
      s_le_meta_cb(e[0], e + 1, elen - 1);
    }
    break;
  default:
    ESP_LOGD(TAG, "event 0x%02x len %u", code, (unsigned)elen);
    break;
  }
}

static void rx_task(void *arg) {
  static hci_pkt_t pkt;
  for (;;) {
    if (xQueueReceive(s_rx_queue, &pkt, portMAX_DELAY) == pdTRUE) {
      handle_event(pkt.data, pkt.len);
    }
  }
}

int hci_init(hci_le_meta_cb_t le_meta_cb) {
  s_le_meta_cb = le_meta_cb;
  // 17 KB: PSRAM where there is some, internal RAM is scarce beside Wi-Fi.
  s_rx_queue = xQueueCreateWithCaps(EVT_QUEUE_LEN, sizeof(hci_pkt_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_rx_queue) {
    s_rx_queue = xQueueCreate(EVT_QUEUE_LEN, sizeof(hci_pkt_t));
  }
  s_cmd_done = xSemaphoreCreateBinary();
  s_cmd_lock = xSemaphoreCreateMutex();
  if (!s_rx_queue || !s_cmd_done || !s_cmd_lock) {
    return -1;
  }
  xTaskCreatePinnedToCore(rx_task, "hci_rx", 4096, NULL, 10, NULL, 1);
  return esp_vhci_host_register_callback(&s_vhci_cb) == ESP_OK ? 0 : -1;
}

int hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *ret,
            size_t ret_max, size_t *ret_len) {
  uint8_t buf[4 + 255];
  int status = -1;

  xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
  for (int i = 0; i < 100 && !esp_vhci_host_check_send_available(); i++) {
    vTaskDelay(1);
  }
  buf[0] = 0x01;
  buf[1] = opcode & 0xFF;
  buf[2] = opcode >> 8;
  buf[3] = plen;
  if (plen) {
    memcpy(buf + 4, params, plen);
  }
  xSemaphoreTake(s_cmd_done, 0);
  s_pending_op = opcode;
  esp_vhci_host_send_packet(buf, 4 + plen);
  if (xSemaphoreTake(s_cmd_done, pdMS_TO_TICKS(2000)) == pdTRUE) {
    status = s_status;
    if (ret && ret_max) {
      size_t n = s_ret_len < ret_max ? s_ret_len : ret_max;
      memcpy(ret, s_ret, n);
      if (ret_len) {
        *ret_len = n;
      }
    }
  } else {
    s_pending_op = 0;
    s_timeouts++;
    ESP_LOGW(TAG, "opcode 0x%04x timed out (%u events queued, %lu dropped)",
             opcode, (unsigned)uxQueueMessagesWaiting(s_rx_queue),
             (unsigned long)s_dropped);
  }
  xSemaphoreGive(s_cmd_lock);
  return status;
}

uint32_t hci_timeouts(void) {
  return s_timeouts;
}

uint32_t hci_queued(void) {
  return s_rx_queue ? uxQueueMessagesWaiting(s_rx_queue) : 0;
}

uint32_t hci_dropped(void) {
  return s_dropped;
}
