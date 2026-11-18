#include "bis_crypt.h"

#include <string.h>

#define MIC_LEN 4

static void reverse16(const uint8_t in[16], uint8_t out[16]) {
  for (int i = 0; i < 16; i++) {
    out[i] = in[15 - i];
  }
}

static psa_key_id_t import_aes(const uint8_t key[16], psa_key_usage_t usage,
                               psa_algorithm_t alg) {
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attr, 128);
  psa_set_key_usage_flags(&attr, usage);
  psa_set_key_algorithm(&attr, alg);
  psa_key_id_t id = 0;
  if (psa_import_key(&attr, key, 16, &id) != PSA_SUCCESS) {
    return 0;
  }
  return id;
}

bool bis_crypt_cmac(const uint8_t key[16], const uint8_t *msg, size_t len,
                    uint8_t out[16]) {
  if (psa_crypto_init() != PSA_SUCCESS) {
    return false;
  }
  psa_key_id_t id = import_aes(key, PSA_KEY_USAGE_SIGN_MESSAGE, PSA_ALG_CMAC);
  if (!id) {
    return false;
  }
  size_t n = 0;
  psa_status_t st = psa_mac_compute(id, PSA_ALG_CMAC, msg, len, out, 16, &n);
  psa_destroy_key(id);
  return st == PSA_SUCCESS && n == 16;
}

bool bis_crypt_gsk(const uint8_t code[16], const uint8_t gskd[16],
                   uint8_t gsk[16]) {
  // SALT for h7 and the keyIDs, MSO first: "BIG1".."BIG3".
  static const uint8_t big1[16] = {0, 0, 0, 0, 0,   0,   0,   0,
                                   0, 0, 0, 0, 'B', 'I', 'G', '1'};
  static const uint8_t big2[4] = {'B', 'I', 'G', '2'};
  static const uint8_t big3[4] = {'B', 'I', 'G', '3'};
  uint8_t w[16], igltk[16], gltk[16], s[16], t[16];
  reverse16(code, w);
  reverse16(gskd, s);
  return bis_crypt_cmac(big1, w, 16, igltk) &&   // h7(BIG1, code)
         bis_crypt_cmac(igltk, big2, 4, gltk) && // h6(IGLTK, BIG2)
         bis_crypt_cmac(s, gltk, 16, t) &&       // h8: T = CMAC_GSKD(GLTK)
         bis_crypt_cmac(t, big3, 4, gsk);        //     GSK = CMAC_T(BIG3)
}

#define CCM_ALG PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, MIC_LEN)

bool bis_crypt_setup(bis_crypt_t *c, const uint8_t gsk[16],
                     const uint8_t giv[8], uint32_t bis_aa) {
  memset(c, 0, sizeof(*c));
  if (psa_crypto_init() != PSA_SUCCESS) {
    return false;
  }
  c->key = import_aes(gsk, PSA_KEY_USAGE_DECRYPT, CCM_ALG);
  memcpy(c->iv, giv, 8);
  for (int i = 0; i < 4; i++) {
    c->iv[i] ^= (uint8_t)(bis_aa >> (8 * i));
  }
  return c->key != 0;
}

void bis_crypt_free(bis_crypt_t *c) {
  if (c->key) {
    psa_destroy_key(c->key);
  }
  memset(c, 0, sizeof(*c));
}

int bis_crypt_decrypt(const bis_crypt_t *c, uint64_t payload_count, uint8_t hdr,
                      uint8_t *pdu, size_t len) {
  if (len < MIC_LEN || !c->key) {
    return -1;
  }
  // Nonce: the 39-bit counter LSO first with the direction bit (1 for a
  // BIS) on top of octet 4, then the IV.
  uint8_t nonce[13];
  for (int i = 0; i < 5; i++) {
    nonce[i] = (uint8_t)(payload_count >> (8 * i));
  }
  nonce[4] = (nonce[4] & 0x7F) | 0x80;
  memcpy(nonce + 5, c->iv, 8);
  // The header with CSSN and CSTF masked out.
  uint8_t aad = hdr & 0xC3;
  uint8_t plain[256];
  size_t out_len = 0;
  if (len - MIC_LEN > sizeof(plain)) {
    return -1;
  }
  psa_status_t st =
      psa_aead_decrypt(c->key, CCM_ALG, nonce, sizeof(nonce), &aad, 1, pdu, len,
                       plain, sizeof(plain), &out_len);
  if (st != PSA_SUCCESS) {
    return -1;
  }
  memcpy(pdu, plain, out_len);
  return (int)out_len;
}
