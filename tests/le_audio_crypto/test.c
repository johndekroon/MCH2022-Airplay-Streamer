// Host tests for BIG encryption (components/le_audio_bis/bis_crypt.c):
// AES-CMAC against RFC 4493, h6 and h7 against the Core spec's sample data
// (Vol 3 Part H Appendix D), CCM with a 4-octet tag against NIST SP 800-38C
// example 1, and a full encrypt/decrypt of a BIS PDU.

#include <stdio.h>
#include <string.h>

#include "bis_crypt.h"

static int failures;

static void check_bytes(const char *what, const uint8_t *got,
                        const uint8_t *want, size_t n) {
  if (memcmp(got, want, n)) {
    printf("FAIL %s:\n  got ", what);
    for (size_t i = 0; i < n; i++) {
      printf("%02x", got[i]);
    }
    printf("\n  want ");
    for (size_t i = 0; i < n; i++) {
      printf("%02x", want[i]);
    }
    printf("\n");
    failures++;
  }
}

static void test_cmac(void) {
  static const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae,
                                  0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88,
                                  0x09, 0xcf, 0x4f, 0x3c};
  static const uint8_t m16[16] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40,
                                  0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11,
                                  0x73, 0x93, 0x17, 0x2a};
  static const uint8_t t0[16] = {0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59,
                                 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12,
                                 0x9b, 0x75, 0x67, 0x46};
  static const uint8_t t16[16] = {0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d,
                                  0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d,
                                  0xd0, 0x4a, 0x28, 0x7c};
  uint8_t out[16];
  bis_crypt_cmac(key, NULL, 0, out);
  check_bytes("cmac empty", out, t0, 16);
  bis_crypt_cmac(key, m16, 16, out);
  check_bytes("cmac 16", out, t16, 16);
}

// h6(W, keyID) = AES-CMAC_W(keyID); h7(SALT, W) = AES-CMAC_SALT(W). MSO first.
static void test_h6_h7(void) {
  static const uint8_t w[16] = {0xec, 0x02, 0x34, 0xa3, 0x57, 0xc8, 0xad, 0x05,
                                0x34, 0x10, 0x10, 0xa6, 0x0a, 0x39, 0x7d, 0x9b};
  static const uint8_t lebr[4] = {0x6c, 0x65, 0x62, 0x72};
  static const uint8_t h6[16] = {0x2d, 0x9a, 0xe1, 0x02, 0xe7, 0x6d,
                                 0xc9, 0x1c, 0xe8, 0xd3, 0xa9, 0xe2,
                                 0x80, 0xb1, 0x63, 0x99};
  static const uint8_t tmp1[16] = {0, 0, 0, 0, 0,    0,    0,    0,
                                   0, 0, 0, 0, 0x74, 0x6d, 0x70, 0x31};
  static const uint8_t h7[16] = {0xfb, 0x17, 0x35, 0x97, 0xc6, 0xa3,
                                 0xc0, 0xec, 0xd2, 0x99, 0x8c, 0x2a,
                                 0x75, 0xa5, 0x70, 0x11};
  uint8_t out[16];
  bis_crypt_cmac(w, lebr, 4, out);
  check_bytes("h6", out, h6, 16);
  bis_crypt_cmac(tmp1, w, 16, out);
  check_bytes("h7", out, h7, 16);
}

// The WHY badge's derivation (WhyOS NOTES.md): not independent, but it
// shows both sides read the byte orders the same way.
static void test_gsk(void) {
  uint8_t code[16] = {0};
  memcpy(code, "WHYBADGE-AURACST", 16);
  uint8_t gskd[16];
  for (int i = 0; i < 16; i++) {
    gskd[i] = (uint8_t)i;
  }
  static const uint8_t want[16] = {0x0f, 0x39, 0xbb, 0x58, 0x03, 0x81,
                                   0x0b, 0xc1, 0xe7, 0x2b, 0xd7, 0xbb,
                                   0xdc, 0x1d, 0x1d, 0x84};
  uint8_t gsk[16];
  bis_crypt_gsk(code, gskd, gsk);
  check_bytes("gsk", gsk, want, 16);
}

static psa_key_id_t key_for(const uint8_t key[16], psa_key_usage_t use,
                            psa_algorithm_t alg) {
  psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&a, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&a, 128);
  psa_set_key_usage_flags(&a, use);
  psa_set_key_algorithm(&a, alg);
  psa_key_id_t id = 0;
  psa_import_key(&a, key, 16, &id);
  return id;
}

#define CCM4 PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, 4)

static void test_ccm_nist(void) {
  static const uint8_t k[16] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f};
  static const uint8_t n[7] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16};
  static const uint8_t a[8] = {0, 1, 2, 3, 4, 5, 6, 7};
  static const uint8_t p[4] = {0x20, 0x21, 0x22, 0x23};
  static const uint8_t c[8] = {0x71, 0x62, 0x01, 0x5b, 0x4d, 0xac, 0x25, 0x5d};
  psa_key_id_t id = key_for(k, PSA_KEY_USAGE_ENCRYPT, CCM4);
  uint8_t out[8];
  size_t olen = 0;
  psa_aead_encrypt(id, CCM4, n, 7, a, 8, p, 4, out, 8, &olen);
  check_bytes("ccm nist", out, c, 8);
  psa_destroy_key(id);
}

// A BIS PDU encrypted the way bis_crypt_decrypt() expects it, then read
// back; a flipped bit must fail the MIC.
static void test_pdu_roundtrip(void) {
  uint8_t gsk[16];
  for (int i = 0; i < 16; i++) {
    gsk[i] = (uint8_t)(0xa0 + i);
  }
  const uint8_t giv[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint32_t aa = 0xb9d1345e;
  const uint64_t counter = 0x41234567aULL; // 39 bits
  const uint8_t hdr = 0x10;                // LLID 0, CSSN 4
  uint8_t nonce[13];
  for (int i = 0; i < 5; i++) {
    nonce[i] = (uint8_t)(counter >> (8 * i));
  }
  nonce[4] |= 0x80;
  for (int i = 0; i < 8; i++) {
    nonce[5 + i] = giv[i] ^ (i < 4 ? (uint8_t)(aa >> (8 * i)) : 0);
  }
  uint8_t aad = hdr & 0xC3, plain[100], pdu[104];
  for (int i = 0; i < 100; i++) {
    plain[i] = (uint8_t)(i * 7);
  }
  psa_key_id_t id = key_for(gsk, PSA_KEY_USAGE_ENCRYPT, CCM4);
  size_t n = 0;
  psa_aead_encrypt(id, CCM4, nonce, 13, &aad, 1, plain, 100, pdu, 104, &n);
  psa_destroy_key(id);

  bis_crypt_t c;
  bis_crypt_setup(&c, gsk, giv, aa);
  uint8_t copy[104];
  memcpy(copy, pdu, 104);
  int len = bis_crypt_decrypt(&c, counter, hdr, copy, 104);
  if (len != 100 || memcmp(copy, plain, 100)) {
    printf("FAIL pdu roundtrip (len %d)\n", len);
    failures++;
  }
  // CSSN/CSTF are not authenticated, LLID is.
  memcpy(copy, pdu, 104);
  if (bis_crypt_decrypt(&c, counter, hdr ^ 0x1c, copy, 104) != 100) {
    printf("FAIL pdu with other CSSN\n");
    failures++;
  }
  memcpy(copy, pdu, 104);
  if (bis_crypt_decrypt(&c, counter, hdr ^ 0x01, copy, 104) != -1) {
    printf("FAIL pdu with other LLID decrypted\n");
    failures++;
  }
  memcpy(copy, pdu, 104);
  copy[50] ^= 1;
  if (bis_crypt_decrypt(&c, counter, hdr, copy, 104) != -1) {
    printf("FAIL tampered pdu decrypted\n");
    failures++;
  }
  memcpy(copy, pdu, 104);
  if (bis_crypt_decrypt(&c, counter + 1, hdr, copy, 104) != -1) {
    printf("FAIL pdu with wrong counter decrypted\n");
    failures++;
  }
  bis_crypt_free(&c);
}

int main(void) {
  if (psa_crypto_init() != PSA_SUCCESS) {
    printf("psa_crypto_init failed\n");
    return 1;
  }
  test_cmac();
  test_h6_h7();
  test_gsk();
  test_ccm_nist();
  test_pdu_roundtrip();
  if (failures) {
    printf("%d failures\n", failures);
    return 1;
  }
  printf("le_audio_crypto: all tests passed\n");
  return 0;
}
