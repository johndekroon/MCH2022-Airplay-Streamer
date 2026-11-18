#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "psa/crypto.h"

// BIG encryption (Core 5.4 Vol 6 Part B 4.4.6.10 and Vol 3 Part H 2.2.10-11):
// the Group Session Key from the Broadcast_Code and the BIGInfo's GSKD, and
// AES-CCM per BIS PDU. Values travel least significant octet first, as on
// the air and over HCI; the h functions work on them most significant
// first, as the spec writes them.

// GSK = h8(h6(h7("BIG1", code), "BIG2"), GSKD, "BIG3"). code: 16 octets, LSO
// first (a text code: its first character in octet 0, zero padded); gskd:
// as in the BIGInfo. gsk: MSO first, the AES key as CCM takes it.
bool bis_crypt_gsk(const uint8_t code[16], const uint8_t gskd[16],
                   uint8_t gsk[16]);

// The h functions on MSO-first values, for the tests.
bool bis_crypt_cmac(const uint8_t key[16], const uint8_t *msg, size_t len,
                    uint8_t out[16]);

typedef struct {
  psa_key_id_t key;
  uint8_t iv[8]; // GIV with octets 0-3 XORed with the BIS access address
} bis_crypt_t;

bool bis_crypt_setup(bis_crypt_t *c, const uint8_t gsk[16],
                     const uint8_t giv[8], uint32_t bis_aa);
void bis_crypt_free(bis_crypt_t *c);

// Decrypts a BIS PDU payload in place. len includes the 4-octet MIC;
// returns the plaintext length, or -1 if the MIC does not match.
// payload_count is the PDU's 39-bit bisPayloadCount; hdr its header octet 0.
int bis_crypt_decrypt(const bis_crypt_t *c, uint64_t payload_count, uint8_t hdr,
                      uint8_t *pdu, size_t len);
