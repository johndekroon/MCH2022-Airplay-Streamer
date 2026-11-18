#include "bis.h"

#include <string.h>

static uint32_t get_bits(const uint8_t *p, unsigned bit, unsigned n) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 8; i++) {
    v |= (uint64_t)p[i] << (8 * i);
  }
  return (uint32_t)((v >> bit) & ((1ULL << n) - 1));
}

static uint32_t le32(const uint8_t *p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool biginfo_parse(const uint8_t *p, size_t len, biginfo_t *out) {
  if (len != BIGINFO_CLEAR_LEN && len != BIGINFO_ENCRYPTED_LEN) {
    return false;
  }
  // Reads up to 8 bytes from each start offset; pad so the last fields
  // never read past the buffer.
  uint8_t b[BIGINFO_ENCRYPTED_LEN + 8] = {0};
  memcpy(b, p, len);
  memset(out, 0, sizeof(*out));

  out->offset = get_bits(b, 0, 14);
  out->offset_units_us = get_bits(b, 14, 1) ? 300 : 30;
  out->iso_interval = get_bits(b, 15, 12);
  out->num_bis = get_bits(b, 27, 5);
  out->nse = get_bits(b + 4, 0, 5);
  out->bn = get_bits(b + 4, 5, 3);
  out->sub_interval_us = get_bits(b + 4, 8, 20);
  out->pto = get_bits(b + 4, 28, 4);
  out->bis_spacing_us = get_bits(b + 8, 0, 20);
  out->irc = get_bits(b + 8, 20, 4);
  out->max_pdu = b[11];
  out->seed_aa = le32(b + 13);
  out->sdu_interval_us = get_bits(b + 17, 0, 20);
  out->max_sdu = get_bits(b + 17, 20, 12);
  out->base_crc_init = b[21] | (b[22] << 8);
  memcpy(out->chm, b + 23, 5);
  out->chm[4] &= 0x1F;
  out->phy = b[27] >> 5;
  uint64_t pc = 0;
  for (int i = 4; i >= 0; i--) {
    pc = (pc << 8) | b[28 + i];
  }
  out->payload_count = pc & ((1ULL << 39) - 1);
  out->framed = (pc >> 39) & 1;
  out->encrypted = len == BIGINFO_ENCRYPTED_LEN;
  if (out->encrypted) {
    memcpy(out->giv, b + 33, 8);
    memcpy(out->gskd, b + 41, 16);
  }
  return true;
}

uint32_t bis_access_address(uint32_t seed_aa, uint8_t bis) {
  // D = (35 n + 42) mod 128. DW, MSB first, is D0 x6, D1, D6, D1, 0, D5, D4,
  // 0, D3, D2, 0, then 16 zeros; AA = SeedAccessAddress XOR DW. Built the
  // way Zephyr's util_bis_aa_le32 does it.
  uint8_t d = (uint8_t)((35 * bis + 42) & 0x7F);
  uint8_t hi = (d & 1) ? 0xFC : 0x00;
  hi |= (d & 0x02) | ((d >> 6) & 0x01);
  uint8_t lo = ((d & 0x02) << 6) | (d & 0x30) | ((d & 0x0C) >> 1);
  return seed_aa ^ ((uint32_t)hi << 24) ^ ((uint32_t)lo << 16);
}

uint32_t bis_crc_init(uint16_t base_crc_init, uint8_t bis) {
  return ((uint32_t)base_crc_init << 8) | bis;
}

uint16_t csa2_chan_id(uint32_t aa) {
  return (uint16_t)((aa >> 16) ^ (aa & 0xFFFF));
}

uint8_t chm_count(const uint8_t chm[5]) {
  uint8_t n = 0;
  for (int i = 0; i < 37; i++) {
    n += (chm[i >> 3] >> (i & 7)) & 1;
  }
  return n;
}

static uint8_t rev8(uint8_t b) {
  b = (uint8_t)(((b * 0x0802UL & 0x22110UL) | (b * 0x8020UL & 0x88440UL)) *
                    0x10101UL >>
                16);
  return b;
}

static uint16_t perm(uint16_t i) {
  return (uint16_t)((rev8(i >> 8) << 8) | rev8(i & 0xFF));
}

static uint16_t mam(uint16_t a, uint16_t b) {
  return (uint16_t)(((uint32_t)a * 17U + b) & 0xFFFF);
}

static uint16_t prn_s(uint16_t counter, uint16_t chan_id) {
  uint16_t s = counter ^ chan_id;
  for (int i = 0; i < 3; i++) {
    s = mam(perm(s), chan_id);
  }
  return s;
}

// The channel at index idx of the used-channel list.
static uint8_t remap(const uint8_t chm[5], uint8_t idx) {
  for (uint8_t ch = 0; ch < 37; ch++) {
    if ((chm[ch >> 3] >> (ch & 7)) & 1) {
      if (idx == 0) {
        return ch;
      }
      idx--;
    }
  }
  return 0;
}

// The index of a used channel in the used-channel list.
static uint8_t remap_index(const uint8_t chm[5], uint8_t ch) {
  uint8_t idx = 0;
  for (uint8_t i = 0; i < ch; i++) {
    idx += (chm[i >> 3] >> (i & 7)) & 1;
  }
  return idx;
}

static bool used(const uint8_t chm[5], uint8_t ch) {
  return (chm[ch >> 3] >> (ch & 7)) & 1;
}

uint8_t csa2_channel(uint16_t counter, uint16_t chan_id, const uint8_t chm[5],
                     uint8_t n) {
  uint16_t e = prn_s(counter, chan_id) ^ chan_id;
  uint8_t ch = e % 37;
  if (!used(chm, ch)) {
    ch = remap(chm, (uint8_t)(((uint32_t)n * e) >> 16));
  }
  return ch;
}

uint8_t bis_chan_first(bis_chan_t *s, uint16_t event_counter, uint16_t chan_id,
                       const uint8_t chm[5]) {
  memcpy(s->chm, chm, 5);
  s->chan_id = chan_id;
  s->used = chm_count(chm);
  uint16_t ps = prn_s(event_counter, chan_id);
  uint16_t e = ps ^ chan_id;
  s->prn_lu = ps;
  uint8_t ch = e % 37;
  if (!used(chm, ch)) {
    s->remap_idx = (uint16_t)(((uint32_t)s->used * e) >> 16);
    ch = remap(chm, (uint8_t)s->remap_idx);
  } else {
    s->remap_idx = remap_index(chm, ch);
  }
  return ch;
}

static uint8_t sub_d(uint8_t n) {
  int x = n > 5 ? n - 5 : 0;
  int y = n > 10 ? (n - 10) >> 1 : 0;
  int d = x < 3 ? x : 3;
  int d2 = y < 11 ? y : 11;
  if (d2 > d) {
    d = d2;
  }
  return (uint8_t)(d > 1 ? d : 1);
}

uint8_t bis_chan_next(bis_chan_t *s) {
  s->prn_lu = mam(perm(s->prn_lu), s->chan_id);
  uint16_t se = s->prn_lu ^ s->chan_id;
  uint8_t d = sub_d(s->used);
  uint8_t x = (s->used + 1) > (d << 1) ? (uint8_t)(s->used + 1 - (d << 1)) : 0;
  s->remap_idx =
      (uint16_t)(((((uint32_t)se * x) >> 16) + d + s->remap_idx) % s->used);
  return remap(s->chm, (uint8_t)s->remap_idx);
}

void bis_hdr_parse(const uint8_t hdr[2], bis_hdr_t *out) {
  out->llid = hdr[0] & 0x03;
  out->cssn = (hdr[0] >> 2) & 0x07;
  out->cstf = (hdr[0] >> 5) & 0x01;
  out->len = hdr[1];
}
