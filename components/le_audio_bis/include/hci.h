#pragma once

#include <stddef.h>
#include <stdint.h>

// Minimal HCI over the controller's VHCI: one command at a time, LE meta
// events handed to a callback from the HCI task.

typedef void (*hci_le_meta_cb_t)(uint8_t subevent, const uint8_t *data,
                                 size_t len);

int hci_init(hci_le_meta_cb_t le_meta_cb);

// Sends a command and waits for its Command Complete/Status. Returns the
// status byte (0 = success), or -1 on timeout. The return parameters after
// the status byte of a Command Complete are copied to ret.
int hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *ret,
            size_t ret_max, size_t *ret_len);

// Events the controller handed over while our queue was full.
uint32_t hci_dropped(void);
// Commands that got no Command Complete/Status in time, and events waiting
// for the HCI task.
uint32_t hci_timeouts(void);
uint32_t hci_queued(void);

#define HCI_OP(ogf, ocf) ((uint16_t)(((ogf) << 10) | (ocf)))
