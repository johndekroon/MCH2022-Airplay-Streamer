#include "sdu.h"

#include <string.h>

void sdu_asm_init(sdu_asm_t *a, bool framed, uint32_t payloads_per_sdu,
                  uint32_t sdus_per_payload_x1000) {
  memset(a, 0, sizeof(*a));
  a->framed = framed;
  a->payloads_per_sdu = payloads_per_sdu ? payloads_per_sdu : 1;
  a->sdus_per_payload_x1000 =
      sdus_per_payload_x1000 ? sdus_per_payload_x1000 : 1000;
}

static void append(sdu_asm_t *a, const uint8_t *p, size_t len) {
  if (a->len + len > sizeof(a->buf)) {
    a->broken = true;
    return;
  }
  memcpy(a->buf + a->len, p, len);
  a->len += len;
}

static void unframed(sdu_asm_t *a, uint32_t payload, uint8_t llid,
                     const uint8_t *p, size_t len, sdu_cb_t cb, void *ctx) {
  uint64_t sdu = payload / a->payloads_per_sdu;
  bool first = payload % a->payloads_per_sdu == 0;
  if (first || !a->in_sdu) {
    // A new SDU interval: whatever was half built is lost.
    a->len = 0;
    a->in_sdu = true;
    a->broken = !first;
  }
  if (llid == LLID_UNFRAMED_CONT && len == 0) {
    return; // padding: nothing sent in this PDU
  }
  append(a, p, len);
  // With one PDU per SDU interval an SDU cannot continue in another PDU, so
  // a start fragment there is a whole SDU some transmitter mislabelled.
  if (llid != LLID_UNFRAMED_END && a->payloads_per_sdu > 1) {
    return;
  }
  a->in_sdu = false;
  if (a->broken || sdu < a->delivered_sdus) {
    return;
  }
  uint32_t lost = (uint32_t)(sdu - a->delivered_sdus);
  if (!a->started) {
    lost = 0;
  }
  a->started = true;
  a->delivered_sdus = sdu + 1;
  cb(ctx, a->buf, a->len, lost);
}

// Framed PDU: segments of [header byte 0: SC bit 0, CMPLT bit 1; byte 1:
// length], the first segment of an SDU (SC = 0) opening with a 3-byte
// Time_Offset that the length includes.
static void framed(sdu_asm_t *a, const uint8_t *p, size_t len, sdu_cb_t cb,
                   void *ctx) {
  size_t i = 0;
  while (i + 2 <= len) {
    bool cont = p[i] & 1;
    bool cmplt = p[i] & 2;
    size_t seg = p[i + 1];
    i += 2;
    if (i + seg > len) {
      a->in_sdu = false;
      return;
    }
    const uint8_t *d = &p[i];
    size_t dl = seg;
    i += seg;
    if (!cont) {
      if (dl < 3) {
        a->in_sdu = false;
        continue;
      }
      d += 3;
      dl -= 3;
      a->len = 0;
      a->broken = false;
      a->in_sdu = true;
    } else if (!a->in_sdu) {
      continue; // the start of this SDU was lost
    }
    append(a, d, dl);
    if (cmplt) {
      a->in_sdu = false;
      if (!a->broken) {
        uint32_t lost = a->framed_lost;
        a->framed_lost = 0;
        a->started = true;
        a->delivered_sdus += lost + 1;
        cb(ctx, a->buf, a->len, lost);
      }
    }
  }
}

void sdu_asm_pdu(sdu_asm_t *a, uint32_t payload, uint8_t llid, const uint8_t *p,
                 size_t len, sdu_cb_t cb, void *ctx) {
  if (a->started || a->in_sdu) {
    int32_t gap = (int32_t)(payload - a->next_payload);
    if (gap < 0) {
      return; // old or repeated
    }
    if (gap > 0) {
      a->broken = true;
      if (a->framed) {
        a->in_sdu = false;
        a->framed_lost +=
            (uint32_t)(((uint64_t)gap * a->sdus_per_payload_x1000 + 500) /
                       1000);
      }
    }
  }
  a->next_payload = payload + 1;
  if (a->framed) {
    if (llid == LLID_FRAMED) {
      framed(a, p, len, cb, ctx);
    }
  } else if (llid == LLID_UNFRAMED_END || llid == LLID_UNFRAMED_CONT) {
    unframed(a, payload, llid, p, len, cb, ctx);
  }
}
