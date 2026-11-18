#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Broadcast Audio Source Endpoint (BASE) of a Basic Audio Announcement, as
// BAP 1.0.1 section 3.7.2.2 lays it out, and the AD structures around it.
// Pure code: tests/le_audio_bis runs it on the host.

#define BASE_MAX_BIS 4

typedef struct {
  uint8_t index;        // BIS_index, 1..31
  uint32_t sample_rate; // Hz
  uint16_t frame_us;    // 7500 or 10000
  uint32_t allocation;  // Audio_Channel_Allocation; 0 = mono, not located
  uint8_t channels;     // codec frames per block: bits in allocation, min 1
  uint16_t octets;      // per codec frame
  uint8_t blocks;       // Codec_Frame_Blocks_Per_SDU
} base_bis_t;

typedef struct {
  uint32_t presentation_delay_us;
  uint8_t num_bis;
  base_bis_t bis[BASE_MAX_BIS];
} base_t;

// Parses a BASE (the service data after UUID 0x1851). Only LC3 subgroups
// are taken; BIS-level configuration overrides the subgroup's. Returns
// false if the structure is malformed or carries no LC3 BIS.
bool base_parse(const uint8_t *p, size_t len, base_t *out);

// Finds the BASE in periodic advertising data (an AD of type 0x16 with
// UUID 0x1851) and parses it.
bool base_find(const uint8_t *ad, size_t len, base_t *out);

// Broadcast_ID (UUID 0x1852 service data) and Broadcast Name (AD 0x30) of
// an extended advertisement. Returns false for whichever is absent.
bool base_broadcast_id(const uint8_t *ad, size_t len, uint32_t *id);
bool base_broadcast_name(const uint8_t *ad, size_t len, char *name,
                         size_t name_size);
