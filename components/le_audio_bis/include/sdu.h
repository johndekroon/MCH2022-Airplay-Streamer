#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reassembles the SDUs of one BIS from its PDUs (Core 5.4 Vol 6 Part G):
// unframed PDUs carry fragments (LLID 01 start or continuation, LLID 00 end
// or complete), framed PDUs (LLID 10) carry segments with their own header.
// Pure code: tests/le_audio_bis runs it on the host.

#define SDU_MAX 512

#define LLID_UNFRAMED_END  0
#define LLID_UNFRAMED_CONT 1
#define LLID_FRAMED        2

// Called with each complete SDU, and with how many SDUs went missing since
// the previous one (to be concealed before this one is played).
typedef void (*sdu_cb_t)(void *ctx, const uint8_t *sdu, size_t len,
                         uint32_t lost_before);

typedef struct {
  bool framed;
  uint32_t payloads_per_sdu;       // unframed: PDUs per SDU interval, >= 1
  uint32_t sdus_per_payload_x1000; // framed: SDU interval per PDU, x1000
  bool started;
  uint32_t next_payload; // payload number the next PDU should carry
  // SDU index after the last one delivered: for unframed BISes the payload
  // number / payloads_per_sdu, so the same for every BIS of the BIG; framed
  // ones count from their first SDU. Read it in the callback: the SDU there
  // is delivered_sdus - 1, the lost ones just before it.
  uint64_t delivered_sdus;
  uint8_t buf[SDU_MAX];
  size_t len;
  bool broken; // a fragment of the SDU being built went missing
  bool in_sdu;
  uint32_t framed_lost; // framed: SDUs lost to gaps, not yet reported
} sdu_asm_t;

// payloads_per_sdu: for unframed BISes, BN * SDU_interval / ISO_interval
// (1 for every BAP preset). For framed ones, sdus_per_payload_x1000 is
// 1000 * ISO_interval / (BN * SDU_interval), used to count SDUs lost in
// gaps.
void sdu_asm_init(sdu_asm_t *a, bool framed, uint32_t payloads_per_sdu,
                  uint32_t sdus_per_payload_x1000);

// Feeds one received PDU: its payload number (bisPayloadCount, low 32
// bits), LLID and payload.
void sdu_asm_pdu(sdu_asm_t *a, uint32_t payload, uint8_t llid, const uint8_t *p,
                 size_t len, sdu_cb_t cb, void *ctx);
