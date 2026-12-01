// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_stream.h"
#include "plist.h"

/* No terminator. */
static const uint8_t BPLIST_MAGIC[8] = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};

static bool bplist_has_room(size_t pos, size_t need, size_t capacity) {
  return pos <= capacity && need <= capacity - pos;
}

static bool bplist_write_u64(uint8_t *out, size_t capacity, size_t *pos,
                             uint64_t value) {
  if (!bplist_has_room(*pos, 8, capacity)) {
    return false;
  }
  for (int i = 7; i >= 0; i--) {
    out[(*pos)++] = (uint8_t)(value >> (i * 8));
  }
  return true;
}

static bool bplist_write_length(uint8_t *out, size_t capacity, size_t *pos,
                                uint8_t marker_base, size_t length) {
  if (length < 15) {
    if (!bplist_has_room(*pos, 1, capacity)) {
      return false;
    }
    out[(*pos)++] = marker_base | (uint8_t)length;
    return true;
  }
  if (length <= UINT8_MAX) {
    if (!bplist_has_room(*pos, 3, capacity)) {
      return false;
    }
    out[(*pos)++] = marker_base | 0x0F;
    out[(*pos)++] = 0x10;
    out[(*pos)++] = (uint8_t)length;
    return true;
  }
  if (length > UINT16_MAX || !bplist_has_room(*pos, 4, capacity)) {
    return false;
  }
  out[(*pos)++] = marker_base | 0x0F;
  out[(*pos)++] = 0x11;
  out[(*pos)++] = (uint8_t)(length >> 8);
  out[(*pos)++] = (uint8_t)length;
  return true;
}

static bool bplist_write_ascii_string(uint8_t *out, size_t capacity,
                                      size_t *pos, const char *value) {
  size_t len = strlen(value);
  if (!bplist_write_length(out, capacity, pos, 0x50, len) ||
      !bplist_has_room(*pos, len, capacity)) {
    return false;
  }
  // Length-prefixed, no terminator.
  // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
  memcpy(out + *pos, value, len);
  *pos += len;
  return true;
}

// The analyzer follows string literals in here without their contents and
// reads past the NUL, which every multi-byte branch stops at first: a NUL is
// no continuation byte. Constant ASCII strings take the ASCII path anyway.
// NOLINTBEGIN(clang-analyzer-security.ArrayBound)
static bool bplist_utf8_next(const char **cursor, uint32_t *codepoint) {
  const uint8_t *s = (const uint8_t *)*cursor;
  uint32_t cp;
  size_t n;

  if (s[0] < 0x80) {
    cp = s[0];
    n = 1;
  } else if ((s[0] & 0xE0) == 0xC0) {
    if (s[1] == 0 || (s[1] & 0xC0) != 0x80) {
      return false;
    }
    cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
    if (cp < 0x80) {
      return false;
    }
    n = 2;
  } else if ((s[0] & 0xF0) == 0xE0) {
    if (s[1] == 0 || s[2] == 0 || (s[1] & 0xC0) != 0x80 ||
        (s[2] & 0xC0) != 0x80) {
      return false;
    }
    cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) |
         (uint32_t)(s[2] & 0x3F);
    if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    n = 3;
  } else if ((s[0] & 0xF8) == 0xF0) {
    if (s[1] == 0 || s[2] == 0 || s[3] == 0 || (s[1] & 0xC0) != 0x80 ||
        (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
      return false;
    }
    cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
         ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
    if (cp < 0x10000 || cp > 0x10FFFF) {
      return false;
    }
    n = 4;
  } else {
    return false;
  }

  *cursor += n;
  *codepoint = cp;
  return true;
}

static bool bplist_write_utf8_string(uint8_t *out, size_t capacity, size_t *pos,
                                     const char *value) {
  bool ascii_only = true;
  for (const uint8_t *p = (const uint8_t *)value; *p; p++) {
    if (*p & 0x80) {
      ascii_only = false;
      break;
    }
  }
  if (ascii_only) {
    return bplist_write_ascii_string(out, capacity, pos, value);
  }

  size_t utf16_units = 0;
  const char *p = value;
  while (*p) {
    uint32_t cp;
    if (!bplist_utf8_next(&p, &cp)) {
      return false;
    }
    utf16_units += (cp <= 0xFFFF) ? 1 : 2;
  }

  if (!bplist_write_length(out, capacity, pos, 0x60, utf16_units) ||
      !bplist_has_room(*pos, utf16_units * 2, capacity)) {
    return false;
  }

  p = value;
  while (*p) {
    uint32_t cp;
    if (!bplist_utf8_next(&p, &cp)) {
      return false;
    }

    if (cp <= 0xFFFF) {
      out[(*pos)++] = (uint8_t)(cp >> 8);
      out[(*pos)++] = (uint8_t)cp;
    } else {
      cp -= 0x10000;
      uint16_t high = (uint16_t)(0xD800 + (cp >> 10));
      uint16_t low = (uint16_t)(0xDC00 + (cp & 0x3FF));
      out[(*pos)++] = (uint8_t)(high >> 8);
      out[(*pos)++] = (uint8_t)high;
      out[(*pos)++] = (uint8_t)(low >> 8);
      out[(*pos)++] = (uint8_t)low;
    }
  }
  return true;
}
// NOLINTEND(clang-analyzer-security.ArrayBound)

static bool bplist_write_data(uint8_t *out, size_t capacity, size_t *pos,
                              const uint8_t *data, size_t len) {
  if (!bplist_write_length(out, capacity, pos, 0x40, len) ||
      !bplist_has_room(*pos, len, capacity)) {
    return false;
  }
  memcpy(out + *pos, data, len);
  *pos += len;
  return true;
}

static bool bplist_write_int(uint8_t *out, size_t capacity, size_t *pos,
                             uint64_t value) {
  uint8_t marker;
  size_t bytes;
  if (value <= UINT8_MAX) {
    marker = 0x10;
    bytes = 1;
  } else if (value <= UINT16_MAX) {
    marker = 0x11;
    bytes = 2;
  } else if (value <= UINT32_MAX) {
    marker = 0x12;
    bytes = 4;
  } else {
    marker = 0x13;
    bytes = 8;
  }

  if (!bplist_has_room(*pos, 1 + bytes, capacity)) {
    return false;
  }
  out[(*pos)++] = marker;
  for (int i = (int)bytes - 1; i >= 0; i--) {
    out[(*pos)++] = (uint8_t)(value >> (i * 8));
  }
  return true;
}

static bool bplist_write_refs(uint8_t *out, size_t capacity, size_t *pos,
                              const uint8_t *refs, size_t count) {
  if (!bplist_has_room(*pos, count, capacity)) {
    return false;
  }
  memcpy(out + *pos, refs, count);
  *pos += count;
  return true;
}

static bool bplist_write_array(uint8_t *out, size_t capacity, size_t *pos,
                               const uint8_t *refs, size_t count) {
  return bplist_write_length(out, capacity, pos, 0xA0, count) &&
         bplist_write_refs(out, capacity, pos, refs, count);
}

static bool bplist_write_dict(uint8_t *out, size_t capacity, size_t *pos,
                              const uint8_t *keys, const uint8_t *values,
                              size_t count) {
  return bplist_write_length(out, capacity, pos, 0xD0, count) &&
         bplist_write_refs(out, capacity, pos, keys, count) &&
         bplist_write_refs(out, capacity, pos, values, count);
}

static bool bplist_finish(uint8_t *out, size_t capacity, size_t *pos,
                          const size_t *offsets, size_t object_count,
                          size_t top_object) {
  size_t offset_table_offset = *pos;
  for (size_t i = 0; i < object_count; i++) {
    if (offsets[i] > UINT16_MAX || !bplist_has_room(*pos, 2, capacity)) {
      return false;
    }
    out[(*pos)++] = (uint8_t)(offsets[i] >> 8);
    out[(*pos)++] = (uint8_t)offsets[i];
  }

  if (!bplist_has_room(*pos, 32, capacity)) {
    return false;
  }
  memset(out + *pos, 0, 6);
  *pos += 6;
  out[(*pos)++] = 2; // offset size
  out[(*pos)++] = 1; // object ref size

  if (!bplist_write_u64(out, capacity, pos, object_count) ||
      !bplist_write_u64(out, capacity, pos, top_object) ||
      !bplist_write_u64(out, capacity, pos, offset_table_offset)) {
    return false;
  }
  return true;
}

size_t bplist_build_initial_setup(uint8_t *out, size_t capacity,
                                  uint16_t event_port) {
  if (capacity < 100) {
    return 0;
  }

  size_t pos = 0;
  memcpy(out + pos, BPLIST_MAGIC, sizeof(BPLIST_MAGIC));
  pos += 8;

  size_t offsets[10];
  size_t obj = 0;

  offsets[obj++] = pos;
  out[pos++] = 0x59;
  memcpy(out + pos, "eventPort", 9);
  pos += 9;

  offsets[obj++] = pos;
  out[pos++] = 0x5A;
  memcpy(out + pos, "timingPort", 10);
  pos += 10;

  offsets[obj++] = pos;
  out[pos++] = 0x11;
  out[pos++] = (event_port >> 8) & 0xFF;
  out[pos++] = event_port & 0xFF;

  offsets[obj++] = pos;
  out[pos++] = 0x10;
  out[pos++] = 0;

  offsets[obj++] = pos;
  out[pos++] = 0xD2;
  out[pos++] = 0;
  out[pos++] = 1;
  out[pos++] = 2;
  out[pos++] = 3;

  size_t offset_table_offset = pos;
  for (size_t i = 0; i < obj; i++) {
    if (offsets[i] > 0xFF) {
      return 0;
    }
    out[pos++] = (uint8_t)offsets[i];
  }

  memset(out + pos, 0, 6);
  pos += 6;
  out[pos++] = 1;
  out[pos++] = 1;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)obj;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = 4;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)offset_table_offset;

  return pos;
}

size_t bplist_build_stream_setup(uint8_t *out, size_t capacity,
                                 int64_t stream_type, uint16_t data_port,
                                 uint16_t control_port,
                                 uint32_t audio_buffer_size) {
  if (capacity < 200) {
    return 0;
  }

  size_t pos = 0;
  memcpy(out + pos, BPLIST_MAGIC, sizeof(BPLIST_MAGIC));
  pos += 8;

  size_t offsets[16];
  size_t obj = 0;

  offsets[obj++] = pos;
  out[pos++] = 0x57;
  memcpy(out + pos, "streams", 7);
  pos += 7;

  offsets[obj++] = pos;
  out[pos++] = 0x54;
  memcpy(out + pos, "type", 4);
  pos += 4;

  offsets[obj++] = pos;
  out[pos++] = 0x58;
  memcpy(out + pos, "dataPort", 8);
  pos += 8;

  offsets[obj++] = pos;
  out[pos++] = 0x5B;
  memcpy(out + pos, "controlPort", 11);
  pos += 11;

  offsets[obj++] = pos;
  out[pos++] = 0x5F;
  out[pos++] = 0x10;
  out[pos++] = 15;
  memcpy(out + pos, "audioBufferSize", 15);
  pos += 15;

  offsets[obj++] = pos;
  out[pos++] = 0x10;
  out[pos++] = (uint8_t)stream_type;

  offsets[obj++] = pos;
  out[pos++] = 0x11;
  out[pos++] = (data_port >> 8) & 0xFF;
  out[pos++] = data_port & 0xFF;

  offsets[obj++] = pos;
  out[pos++] = 0x11;
  out[pos++] = (control_port >> 8) & 0xFF;
  out[pos++] = control_port & 0xFF;

  offsets[obj++] = pos;
  out[pos++] = 0x12;
  out[pos++] = (audio_buffer_size >> 24) & 0xFF;
  out[pos++] = (audio_buffer_size >> 16) & 0xFF;
  out[pos++] = (audio_buffer_size >> 8) & 0xFF;
  out[pos++] = audio_buffer_size & 0xFF;

  offsets[obj++] = pos;
  if (audio_stream_uses_buffer((audio_stream_type_t)stream_type)) {
    out[pos++] = 0xD4;
    out[pos++] = 1;
    out[pos++] = 2;
    out[pos++] = 4;
    out[pos++] = 3;
    out[pos++] = 5;
    out[pos++] = 6;
    out[pos++] = 8;
    out[pos++] = 7;
  } else {
    out[pos++] = 0xD3;
    out[pos++] = 1;
    out[pos++] = 2;
    out[pos++] = 3;
    out[pos++] = 5;
    out[pos++] = 6;
    out[pos++] = 7;
  }

  offsets[obj++] = pos;
  out[pos++] = 0xA1;
  out[pos++] = 9;

  offsets[obj++] = pos;
  out[pos++] = 0xD1;
  out[pos++] = 0;
  out[pos++] = 10;

  size_t offset_table_offset = pos;
  for (size_t i = 0; i < obj; i++) {
    if (offsets[i] > 0xFF) {
      return 0;
    }
    out[pos++] = (uint8_t)offsets[i];
  }

  memset(out + pos, 0, 6);
  pos += 6;
  out[pos++] = 1;
  out[pos++] = 1;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)obj;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = 11;

  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)offset_table_offset;

  return pos;
}

size_t bplist_build_feedback_response(uint8_t *out, size_t capacity,
                                      int64_t stream_type, double sample_rate) {
  // Feedback response for buffered audio streams (type 103)
  // Format: { streams: [ { type: 103, sr: 44100.0 } ] }
  // This acts as a keepalive mechanism to prevent iPhone from
  // sending TEARDOWN during extended pause
  if (capacity < 100) {
    return 0;
  }

  size_t pos = 0;
  memcpy(out + pos, BPLIST_MAGIC, sizeof(BPLIST_MAGIC));
  pos += 8;

  size_t offsets[10];
  size_t obj = 0;

  // Object 0: "streams" key string
  offsets[obj++] = pos;
  out[pos++] = 0x57; // String, length 7
  memcpy(out + pos, "streams", 7);
  pos += 7;

  // Object 1: "type" key string
  offsets[obj++] = pos;
  out[pos++] = 0x54; // String, length 4
  memcpy(out + pos, "type", 4);
  pos += 4;

  // Object 2: "sr" key string (sample rate)
  offsets[obj++] = pos;
  out[pos++] = 0x52; // String, length 2
  memcpy(out + pos, "sr", 2);
  pos += 2;

  // Object 3: type value (103 for buffered audio)
  offsets[obj++] = pos;
  out[pos++] = 0x10; // Int, 1 byte
  out[pos++] = (uint8_t)stream_type;

  // Object 4: sample rate value as double
  // IEEE 754 double-precision big-endian
  offsets[obj++] = pos;
  out[pos++] = 0x23; // Real, 8 bytes (double)
  union {
    double d;
    uint8_t bytes[8];
  } sr;
  sr.d = sample_rate;
  // Convert to big-endian
  for (int i = 7; i >= 0; i--) {
    out[pos++] = sr.bytes[i];
  }

  // Object 5: stream dict { type: 3, sr: 4 }
  offsets[obj++] = pos;
  out[pos++] = 0xD2; // Dict, 2 key-value pairs
  out[pos++] = 1;    // Key: object 1 (type)
  out[pos++] = 2;    // Key: object 2 (sr)
  out[pos++] = 3;    // Value: object 3 (type value)
  out[pos++] = 4;    // Value: object 4 (sr value)

  // Object 6: streams array [ object 5 ]
  offsets[obj++] = pos;
  out[pos++] = 0xA1; // Array, 1 element
  out[pos++] = 5;    // Contains object 5 (stream dict)

  // Object 7: top-level dict { streams: 6 }
  offsets[obj++] = pos;
  out[pos++] = 0xD1; // Dict, 1 key-value pair
  out[pos++] = 0;    // Key: object 0 (streams)
  out[pos++] = 6;    // Value: object 6 (streams array)

  // Offset table
  size_t offset_table_offset = pos;
  for (size_t i = 0; i < obj; i++) {
    if (offsets[i] > 0xFF) {
      return 0;
    }
    out[pos++] = (uint8_t)offsets[i];
  }

  // Trailer: 6 unused bytes, then metadata
  memset(out + pos, 0, 6);
  pos += 6;
  out[pos++] = 1; // Offset size
  out[pos++] = 1; // Object ref size

  // Number of objects (8 bytes big-endian)
  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)obj;

  // Top object index (8 bytes big-endian)
  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = 7; // Top object is object 7

  // Offset table offset (8 bytes big-endian)
  for (int i = 0; i < 7; i++) {
    out[pos++] = 0;
  }
  out[pos++] = (uint8_t)offset_table_offset;

  return pos;
}

size_t bplist_build_info_response(uint8_t *out, size_t capacity,
                                  const char *device_id,
                                  const char *device_name,
                                  const uint8_t *public_key,
                                  size_t public_key_len, uint64_t features,
                                  int64_t protocol_version) {
  if (!out || !device_id || !device_name || !public_key ||
      public_key_len == 0 || capacity < 512) {
    return 0;
  }

  size_t pos = 0;
  size_t offsets[39];
  size_t obj = 0;

#define ADD_OFFSET()                                   \
  do {                                                 \
    if (obj >= sizeof(offsets) / sizeof(offsets[0])) { \
      return 0;                                        \
    }                                                  \
    offsets[obj++] = pos;                              \
  } while (0)

  if (!bplist_has_room(pos, 8, capacity)) {
    return 0;
  }
  memcpy(out + pos, BPLIST_MAGIC, sizeof(BPLIST_MAGIC));
  pos += 8;

  ADD_OFFSET(); // 0: "deviceid"
  if (!bplist_write_ascii_string(out, capacity, &pos, "deviceid")) {
    return 0;
  }
  ADD_OFFSET(); // 1: device id
  if (!bplist_write_ascii_string(out, capacity, &pos, device_id)) {
    return 0;
  }
  ADD_OFFSET(); // 2: "features"
  if (!bplist_write_ascii_string(out, capacity, &pos, "features")) {
    return 0;
  }
  ADD_OFFSET(); // 3: features
  if (!bplist_write_int(out, capacity, &pos, features)) {
    return 0;
  }
  ADD_OFFSET(); // 4: "model"
  if (!bplist_write_ascii_string(out, capacity, &pos, "model")) {
    return 0;
  }
  ADD_OFFSET(); // 5: model
  if (!bplist_write_ascii_string(out, capacity, &pos, "AudioAccessory5,1")) {
    return 0;
  }
  ADD_OFFSET(); // 6: "protovers"
  if (!bplist_write_ascii_string(out, capacity, &pos, "protovers")) {
    return 0;
  }
  ADD_OFFSET(); // 7: protocol version string
  if (!bplist_write_ascii_string(out, capacity, &pos, "1.1")) {
    return 0;
  }
  ADD_OFFSET(); // 8: "srcvers"
  if (!bplist_write_ascii_string(out, capacity, &pos, "srcvers")) {
    return 0;
  }
  ADD_OFFSET(); // 9: source version string
  if (!bplist_write_ascii_string(out, capacity, &pos, "377.40.00")) {
    return 0;
  }
  ADD_OFFSET(); // 10: "vv"
  if (!bplist_write_ascii_string(out, capacity, &pos, "vv")) {
    return 0;
  }
  ADD_OFFSET(); // 11: vv value
  if (!bplist_write_int(out, capacity, &pos, (uint64_t)protocol_version)) {
    return 0;
  }
  ADD_OFFSET(); // 12: "statusFlags"
  if (!bplist_write_ascii_string(out, capacity, &pos, "statusFlags")) {
    return 0;
  }
  ADD_OFFSET(); // 13: statusFlags value
  if (!bplist_write_int(out, capacity, &pos, 4)) {
    return 0;
  }
  ADD_OFFSET(); // 14: "pk"
  if (!bplist_write_ascii_string(out, capacity, &pos, "pk")) {
    return 0;
  }
  ADD_OFFSET(); // 15: public key
  if (!bplist_write_data(out, capacity, &pos, public_key, public_key_len)) {
    return 0;
  }
  ADD_OFFSET(); // 16: "pi"
  if (!bplist_write_ascii_string(out, capacity, &pos, "pi")) {
    return 0;
  }
  ADD_OFFSET(); // 17: pairing identifier
  if (!bplist_write_ascii_string(out, capacity, &pos,
                                 "00000000-0000-0000-0000-000000000000")) {
    return 0;
  }
  ADD_OFFSET(); // 18: "name"
  if (!bplist_write_ascii_string(out, capacity, &pos, "name")) {
    return 0;
  }
  ADD_OFFSET(); // 19: device name
  if (!bplist_write_utf8_string(out, capacity, &pos, device_name)) {
    return 0;
  }
  ADD_OFFSET(); // 20: "audioFormats"
  if (!bplist_write_ascii_string(out, capacity, &pos, "audioFormats")) {
    return 0;
  }
  ADD_OFFSET(); // 21: "type"
  if (!bplist_write_ascii_string(out, capacity, &pos, "type")) {
    return 0;
  }
  ADD_OFFSET(); // 22: "audioInputFormats"
  if (!bplist_write_ascii_string(out, capacity, &pos, "audioInputFormats")) {
    return 0;
  }
  ADD_OFFSET(); // 23: "audioOutputFormats"
  if (!bplist_write_ascii_string(out, capacity, &pos, "audioOutputFormats")) {
    return 0;
  }
  ADD_OFFSET(); // 24: stream type 96
  if (!bplist_write_int(out, capacity, &pos, 96)) {
    return 0;
  }
  ADD_OFFSET(); // 25: format mask
  if (!bplist_write_int(out, capacity, &pos, 0x01000000)) {
    return 0;
  }
  ADD_OFFSET(); // 26: audio format dict
  {
    const uint8_t keys[] = {21, 22, 23};
    const uint8_t values[] = {24, 25, 25};
    if (!bplist_write_dict(out, capacity, &pos, keys, values, 3)) {
      return 0;
    }
  }
  ADD_OFFSET(); // 27: audioFormats array
  {
    const uint8_t refs[] = {26};
    if (!bplist_write_array(out, capacity, &pos, refs, 1)) {
      return 0;
    }
  }
  ADD_OFFSET(); // 28: "audioLatencies"
  if (!bplist_write_ascii_string(out, capacity, &pos, "audioLatencies")) {
    return 0;
  }
  ADD_OFFSET(); // 29: "audioType"
  if (!bplist_write_ascii_string(out, capacity, &pos, "audioType")) {
    return 0;
  }
  ADD_OFFSET(); // 30: "inputLatencyMicros"
  if (!bplist_write_ascii_string(out, capacity, &pos, "inputLatencyMicros")) {
    return 0;
  }
  ADD_OFFSET(); // 31: "outputLatencyMicros"
  if (!bplist_write_ascii_string(out, capacity, &pos, "outputLatencyMicros")) {
    return 0;
  }
  ADD_OFFSET(); // 32: stream type 103
  if (!bplist_write_int(out, capacity, &pos, 103)) {
    return 0;
  }
  ADD_OFFSET(); // 33: audio type
  if (!bplist_write_int(out, capacity, &pos, 0x64)) {
    return 0;
  }
  ADD_OFFSET(); // 34: zero latency
  if (!bplist_write_int(out, capacity, &pos, 0)) {
    return 0;
  }
  ADD_OFFSET(); // 35: latency dict for realtime stream
  {
    const uint8_t keys[] = {21, 29, 30, 31};
    const uint8_t values[] = {24, 33, 34, 34};
    if (!bplist_write_dict(out, capacity, &pos, keys, values, 4)) {
      return 0;
    }
  }
  ADD_OFFSET(); // 36: latency dict for buffered stream
  {
    const uint8_t keys[] = {21, 29, 30, 31};
    const uint8_t values[] = {32, 33, 34, 34};
    if (!bplist_write_dict(out, capacity, &pos, keys, values, 4)) {
      return 0;
    }
  }
  ADD_OFFSET(); // 37: audioLatencies array
  {
    const uint8_t refs[] = {35, 36};
    if (!bplist_write_array(out, capacity, &pos, refs, 2)) {
      return 0;
    }
  }
  ADD_OFFSET(); // 38: top-level info dict
  {
    const uint8_t keys[] = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 28};
    const uint8_t values[] = {1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 27, 37};
    if (!bplist_write_dict(out, capacity, &pos, keys, values, 12)) {
      return 0;
    }
  }

#undef ADD_OFFSET

  if (obj != sizeof(offsets) / sizeof(offsets[0]) ||
      !bplist_finish(out, capacity, &pos, offsets, obj, 38)) {
    return 0;
  }

  return pos;
}

// An object table built front to back: every add returns the new object's
// reference, so containers are written after their members. Any write that
// does not fit clears `ok`; the builders check it once at the end.
#define BPLIST_WRITER_MAX_OBJECTS 32

typedef struct {
  uint8_t *out;
  size_t capacity;
  size_t pos;
  size_t offsets[BPLIST_WRITER_MAX_OBJECTS];
  size_t count;
  bool ok;
} bplist_writer_t;

static void bplist_writer_init(bplist_writer_t *w, uint8_t *out,
                               size_t capacity) {
  memset(w, 0, sizeof(*w));
  w->out = out;
  w->capacity = capacity;
  w->ok = out != NULL && capacity >= sizeof(BPLIST_MAGIC);
  if (w->ok) {
    memcpy(out, BPLIST_MAGIC, sizeof(BPLIST_MAGIC));
    w->pos = sizeof(BPLIST_MAGIC);
  }
}

static uint8_t bplist_writer_begin(bplist_writer_t *w) {
  if (w->count >= BPLIST_WRITER_MAX_OBJECTS) {
    w->ok = false;
    return 0;
  }
  w->offsets[w->count] = w->pos;
  return (uint8_t)w->count++;
}

static uint8_t bplist_add_string(bplist_writer_t *w, const char *value) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok =
      w->ok && bplist_write_utf8_string(w->out, w->capacity, &w->pos, value);
  return ref;
}

static uint8_t bplist_add_int(bplist_writer_t *w, uint64_t value) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok = w->ok && bplist_write_int(w->out, w->capacity, &w->pos, value);
  return ref;
}

static uint8_t bplist_add_true(bplist_writer_t *w) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok = w->ok && bplist_has_room(w->pos, 1, w->capacity);
  if (w->ok) {
    w->out[w->pos++] = 0x09;
  }
  return ref;
}

// A keyed archive's object reference (CF$UID), one byte wide.
static uint8_t bplist_add_uid(bplist_writer_t *w, uint8_t value) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok = w->ok && bplist_has_room(w->pos, 2, w->capacity);
  if (w->ok) {
    w->out[w->pos++] = 0x80;
    w->out[w->pos++] = value;
  }
  return ref;
}

static uint8_t bplist_add_data(bplist_writer_t *w, const uint8_t *data,
                               size_t len) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok = w->ok && bplist_write_data(w->out, w->capacity, &w->pos, data, len);
  return ref;
}

static uint8_t bplist_add_array(bplist_writer_t *w, const uint8_t *refs,
                                size_t count) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok =
      w->ok && bplist_write_array(w->out, w->capacity, &w->pos, refs, count);
  return ref;
}

static uint8_t bplist_add_dict(bplist_writer_t *w, const uint8_t *keys,
                               const uint8_t *values, size_t count) {
  uint8_t ref = bplist_writer_begin(w);
  w->ok = w->ok &&
          bplist_write_dict(w->out, w->capacity, &w->pos, keys, values, count);
  return ref;
}

static size_t bplist_writer_finish(bplist_writer_t *w, uint8_t top) {
  if (!w->ok ||
      !bplist_finish(w->out, w->capacity, &w->pos, w->offsets, w->count, top)) {
    return 0;
  }
  return w->pos;
}

// NSKeyedArchiver encoding of an NSMutableArray holding one string, as
// MediaRemote expects for kMRMediaRemoteOptionDestinationDeviceUIDs.
static size_t bplist_build_string_array_archive(uint8_t *out, size_t capacity,
                                                const char *value) {
  bplist_writer_t w;
  bplist_writer_init(&w, out, capacity);

  uint8_t version_key = bplist_add_string(&w, "$version");
  uint8_t version = bplist_add_int(&w, 100000);
  uint8_t archiver_key = bplist_add_string(&w, "$archiver");
  uint8_t archiver = bplist_add_string(&w, "NSKeyedArchiver");
  uint8_t top_key = bplist_add_string(&w, "$top");
  uint8_t root_key = bplist_add_string(&w, "root");
  uint8_t root_uid = bplist_add_uid(&w, 1);
  uint8_t top = bplist_add_dict(&w, &root_key, &root_uid, 1);

  // $objects: [$null, the array, the string, the array's class]
  uint8_t objects_key = bplist_add_string(&w, "$objects");
  uint8_t null_string = bplist_add_string(&w, "$null");
  uint8_t ns_objects_key = bplist_add_string(&w, "NS.objects");
  uint8_t element_uid = bplist_add_uid(&w, 2);
  uint8_t ns_objects = bplist_add_array(&w, &element_uid, 1);
  uint8_t class_key = bplist_add_string(&w, "$class");
  uint8_t class_uid = bplist_add_uid(&w, 3);
  const uint8_t array_keys[] = {ns_objects_key, class_key};
  const uint8_t array_values[] = {ns_objects, class_uid};
  uint8_t array = bplist_add_dict(&w, array_keys, array_values, 2);
  uint8_t element = bplist_add_string(&w, value);
  uint8_t classname_key = bplist_add_string(&w, "$classname");
  uint8_t mutable_array = bplist_add_string(&w, "NSMutableArray");
  uint8_t classes_key = bplist_add_string(&w, "$classes");
  const uint8_t class_names[] = {mutable_array,
                                 bplist_add_string(&w, "NSArray"),
                                 bplist_add_string(&w, "NSObject")};
  uint8_t classes = bplist_add_array(&w, class_names, 3);
  const uint8_t class_keys[] = {classname_key, classes_key};
  const uint8_t class_values[] = {mutable_array, classes};
  uint8_t class_def = bplist_add_dict(&w, class_keys, class_values, 2);
  const uint8_t object_refs[] = {null_string, array, element, class_def};
  uint8_t objects = bplist_add_array(&w, object_refs, 4);

  const uint8_t keys[] = {version_key, archiver_key, top_key, objects_key};
  const uint8_t values[] = {version, archiver, top, objects};
  return bplist_writer_finish(&w, bplist_add_dict(&w, keys, values, 4));
}

size_t bplist_build_media_remote_command(uint8_t *out, size_t capacity,
                                         unsigned int command,
                                         const char *command_id,
                                         const char *group_uuid) {
  if (!out || !command_id || !group_uuid) {
    return 0;
  }
  uint8_t archive[512];
  size_t archive_len =
      bplist_build_string_array_archive(archive, sizeof(archive), group_uuid);
  if (archive_len == 0) {
    return 0;
  }
  char command_string[12];
  snprintf(command_string, sizeof(command_string), "%u", command);

  bplist_writer_t w;
  bplist_writer_init(&w, out, capacity);

  uint8_t type_key = bplist_add_string(&w, "type");
  uint8_t type = bplist_add_string(&w, "sendMediaRemoteCommand");
  uint8_t command_key = bplist_add_string(&w, "modernMediaRemoteCommand");
  uint8_t command_value = bplist_add_string(&w, command_string);
  uint8_t params_key = bplist_add_string(&w, "params");

  const uint8_t param_keys[] = {
      bplist_add_string(&w, "kMRMediaRemoteOptionSendOptionsNumber"),
      bplist_add_string(&w, "kMRMediaRemoteOptionCommandID"),
      bplist_add_string(&w, "kMRMediaRemoteOptionIsRedirectingCommand"),
      bplist_add_string(&w, "kMRMediaRemoteOptionDestinationDeviceUIDs"),
  };
  const uint8_t param_values[] = {
      bplist_add_int(&w, 0),
      bplist_add_string(&w, command_id),
      bplist_add_true(&w),
      bplist_add_data(&w, archive, archive_len),
  };
  uint8_t params = bplist_add_dict(&w, param_keys, param_values, 4);

  const uint8_t keys[] = {type_key, command_key, params_key};
  const uint8_t values[] = {type, command_value, params};
  return bplist_writer_finish(&w, bplist_add_dict(&w, keys, values, 3));
}
