#include "base.h"

#include <string.h>

// Codec_Specific_Configuration LTV types (Assigned Numbers 6.12.5).
#define LTV_SAMPLING_FREQ  0x01
#define LTV_FRAME_DURATION 0x02
#define LTV_ALLOCATION     0x03
#define LTV_OCTETS         0x04
#define LTV_BLOCKS         0x05

static uint32_t sampling_freq(uint8_t code) {
  static const uint32_t hz[] = {0,     8000,   11025,  16000, 22050,
                                24000, 32000,  44100,  48000, 88200,
                                96000, 176400, 192000, 384000};
  return code < sizeof(hz) / sizeof(hz[0]) ? hz[code] : 0;
}

static uint8_t popcount32(uint32_t v) {
  uint8_t n = 0;
  for (; v; v &= v - 1) {
    n++;
  }
  return n;
}

// Applies a Codec_Specific_Configuration on top of what b already holds.
static bool apply_ltv(const uint8_t *p, size_t len, base_bis_t *b) {
  size_t i = 0;
  while (i < len) {
    uint8_t l = p[i];
    if (l == 0) {
      i++;
      continue;
    }
    if (i + 1 + l > len) {
      return false;
    }
    const uint8_t *v = &p[i + 2];
    size_t vl = l - 1;
    switch (p[i + 1]) {
    case LTV_SAMPLING_FREQ:
      if (vl >= 1) {
        b->sample_rate = sampling_freq(v[0]);
      }
      break;
    case LTV_FRAME_DURATION:
      if (vl >= 1) {
        b->frame_us = v[0] == 0 ? 7500 : 10000;
      }
      break;
    case LTV_ALLOCATION:
      if (vl >= 4) {
        b->allocation =
            v[0] | (v[1] << 8) | (v[2] << 16) | ((uint32_t)v[3] << 24);
      }
      break;
    case LTV_OCTETS:
      if (vl >= 2) {
        b->octets = v[0] | (v[1] << 8);
      }
      break;
    case LTV_BLOCKS:
      if (vl >= 1) {
        b->blocks = v[0];
      }
      break;
    default:
      break;
    }
    i += 1 + l;
  }
  return true;
}

bool base_parse(const uint8_t *p, size_t len, base_t *out) {
  memset(out, 0, sizeof(*out));
  size_t i = 0;
  if (len < 4) {
    return false;
  }
  out->presentation_delay_us = p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16);
  uint8_t subgroups = p[3];
  i = 4;
  for (uint8_t g = 0; g < subgroups; g++) {
    if (i + 7 > len) {
      return false;
    }
    uint8_t num_bis = p[i];
    bool lc3 = p[i + 1] == 0x06;
    uint8_t cc_len = p[i + 6];
    i += 7;
    if (i + cc_len + 1 > len) {
      return false;
    }
    base_bis_t level2 = {.frame_us = 10000, .blocks = 1};
    if (!apply_ltv(&p[i], cc_len, &level2)) {
      return false;
    }
    i += cc_len;
    uint8_t meta_len = p[i];
    i += 1 + meta_len;
    for (uint8_t k = 0; k < num_bis; k++) {
      if (i + 2 > len) {
        return false;
      }
      base_bis_t b = level2;
      b.index = p[i];
      uint8_t bl = p[i + 1];
      i += 2;
      if (i + bl > len || !apply_ltv(&p[i], bl, &b)) {
        return false;
      }
      i += bl;
      if (!lc3 || b.index == 0 || b.index > 31 ||
          out->num_bis >= BASE_MAX_BIS) {
        continue;
      }
      b.channels = popcount32(b.allocation);
      if (b.channels == 0) {
        b.channels = 1;
      }
      if (b.blocks == 0) {
        b.blocks = 1;
      }
      out->bis[out->num_bis++] = b;
    }
  }
  return out->num_bis > 0 && i <= len;
}

// Calls back with each AD structure's type and value.
static const uint8_t *find_ad(const uint8_t *ad, size_t len, uint8_t type,
                              uint16_t uuid, size_t *vlen) {
  size_t i = 0;
  while (i < len) {
    uint8_t l = ad[i];
    if (l == 0 || i + 1 + l > len) {
      return NULL;
    }
    const uint8_t *v = &ad[i + 2];
    size_t n = l - 1;
    if (ad[i + 1] == type) {
      if (type != 0x16) {
        *vlen = n;
        return v;
      }
      if (n >= 2 && (v[0] | (v[1] << 8)) == uuid) {
        *vlen = n - 2;
        return v + 2;
      }
    }
    i += 1 + l;
  }
  return NULL;
}

bool base_find(const uint8_t *ad, size_t len, base_t *out) {
  size_t n;
  const uint8_t *v = find_ad(ad, len, 0x16, 0x1851, &n);
  return v && base_parse(v, n, out);
}

bool base_broadcast_id(const uint8_t *ad, size_t len, uint32_t *id) {
  size_t n;
  const uint8_t *v = find_ad(ad, len, 0x16, 0x1852, &n);
  if (!v || n < 3) {
    return false;
  }
  *id = v[0] | (v[1] << 8) | ((uint32_t)v[2] << 16);
  return true;
}

bool base_broadcast_name(const uint8_t *ad, size_t len, char *name,
                         size_t name_size) {
  size_t n;
  const uint8_t *v = find_ad(ad, len, 0x30, 0, &n);
  if (!v || name_size == 0) {
    return false;
  }
  if (n > name_size - 1) {
    n = name_size - 1;
  }
  memcpy(name, v, n);
  name[n] = 0;
  return true;
}
