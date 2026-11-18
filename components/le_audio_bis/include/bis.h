#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Pure BIS arithmetic for the receiver: BIGInfo parsing, per-BIS access
// address and CRC init, and the channel selection of each subevent. No
// controller or radio code, so tests/le_audio_bis runs it on the host.
// References are to Bluetooth Core 5.4, Vol 6 Part B.

#define BIGINFO_CLEAR_LEN     33
#define BIGINFO_ENCRYPTED_LEN 57

typedef struct {
  uint16_t offset;          // BIG_Offset, in offset_units_us
  uint16_t offset_units_us; // 30 or 300
  uint16_t iso_interval;    // 1.25 ms units
  uint8_t num_bis;
  uint8_t nse;
  uint8_t bn;
  uint32_t sub_interval_us;
  uint8_t pto;
  uint32_t bis_spacing_us;
  uint8_t irc;
  uint8_t max_pdu;
  uint32_t seed_aa;
  uint32_t sdu_interval_us;
  uint16_t max_sdu;
  uint16_t base_crc_init;
  uint8_t chm[5];         // 37 channel bits, LSB first
  uint8_t phy;            // 0 = 1M, 1 = 2M, 2 = Coded
  uint64_t payload_count; // bisPayloadCount of the BIG event at offset
  bool framed;
  bool encrypted;
  uint8_t giv[8];
  uint8_t gskd[16];
} biginfo_t;

// Parses a BIGInfo (the payload of ACAD AD type 0x2C, 33 or 57 bytes).
// Returns false on a bad length.
bool biginfo_parse(const uint8_t *p, size_t len, biginfo_t *out);

// Access address of BIS n (1..31), section 2.1.2.
uint32_t bis_access_address(uint32_t seed_aa, uint8_t bis);

// 24-bit CRC init of BIS n: BaseCRCInit || n (section 3.1.1).
uint32_t bis_crc_init(uint16_t base_crc_init, uint8_t bis);

// Channel identifier of CSA#2 for an access address.
uint16_t csa2_chan_id(uint32_t aa);

// Number of used channels in a 37-bit map.
uint8_t chm_count(const uint8_t chm[5]);

// Channel selection algorithm #2 for a connection-style event.
uint8_t csa2_channel(uint16_t counter, uint16_t chan_id, const uint8_t chm[5],
                     uint8_t n);

// The first subevent of a BIS event (event counter = payload count / BN)
// and the ones after it. bis_chan_first sets up the state that
// bis_chan_next carries from subevent to subevent.
typedef struct {
  uint16_t chan_id;
  uint16_t prn_lu;
  uint16_t remap_idx;
  uint8_t used;
  uint8_t chm[5];
} bis_chan_t;

uint8_t bis_chan_first(bis_chan_t *s, uint16_t event_counter, uint16_t chan_id,
                       const uint8_t chm[5]);
uint8_t bis_chan_next(bis_chan_t *s);

// BIS Data PDU header (section 2.6): LLID 0 = unframed, a complete SDU or
// its last fragment; 1 = unframed, a start or continuation fragment;
// 2 = framed; 3 = BIG Control PDU.
typedef struct {
  uint8_t llid;
  uint8_t cssn;
  bool cstf;
  uint8_t len;
} bis_hdr_t;

void bis_hdr_parse(const uint8_t hdr[2], bis_hdr_t *out);
