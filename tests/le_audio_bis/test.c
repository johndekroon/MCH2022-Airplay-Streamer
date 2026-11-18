// Host tests for the Auracast receiver's pure code (components/le_audio_bis):
// BIS arithmetic, BASE parsing, SDU reassembly.
// Channel selection uses the sample data of Core Vol 6 Part C section 3, as
// Zephyr's lll_chan_sel_2_ut() lists it.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "base.h"
#include "bis.h"
#include "playout.h"
#include "sdu.h"

static int failures;

#define CHECK_EQ(what, got, want)                                             \
  do {                                                                        \
    unsigned long long g_ = (got), w_ = (want);                               \
    if (g_ != w_) {                                                           \
      printf("FAIL %s:%d %s: got %llu want %llu\n", __FILE__, __LINE__, what, \
             g_, w_);                                                         \
      failures++;                                                             \
    }                                                                         \
  } while (0)

static const uint8_t map1[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0x1F}; // 37 used
static const uint8_t map2[5] = {0x00, 0x06, 0xE0, 0x00, 0x1E}; // 9 used
static const uint16_t chan_id = 0x305F;

static void test_csa2(void) {
  CHECK_EQ("chan id", csa2_chan_id(0x8E89BED6), 0x305F);
  CHECK_EQ("map1 used", chm_count(map1), 37);
  CHECK_EQ("map2 used", chm_count(map2), 9);
  static const uint8_t want1[] = {25, 20, 6, 21};
  for (int c = 0; c < 4; c++) {
    CHECK_EQ("csa2 map1", csa2_channel(c, chan_id, map1, 37), want1[c]);
  }
  CHECK_EQ("csa2 map2 6", csa2_channel(6, chan_id, map2, 9), 23);
  CHECK_EQ("csa2 map2 7", csa2_channel(7, chan_id, map2, 9), 9);
  CHECK_EQ("csa2 map2 8", csa2_channel(8, chan_id, map2, 9), 34);
}

static void test_bis_subevents(void) {
  // Subevents 1..4 of event counters 0..3 (map1) and 6..8 (map2).
  static const uint8_t want1[4][4] = {
      {25, 1, 16, 36}, {20, 36, 12, 34}, {6, 18, 32, 21}, {21, 4, 22, 8}};
  for (int c = 0; c < 4; c++) {
    bis_chan_t s;
    CHECK_EQ("bis map1 se1", bis_chan_first(&s, c, chan_id, map1), want1[c][0]);
    for (int se = 1; se < 4; se++) {
      CHECK_EQ("bis map1 se", bis_chan_next(&s), want1[c][se]);
    }
  }
  static const uint8_t want2[3][4] = {
      {23, 35, 21, 36}, {9, 22, 36, 33}, {34, 9, 33, 10}};
  for (int c = 0; c < 3; c++) {
    bis_chan_t s;
    CHECK_EQ("bis map2 se1", bis_chan_first(&s, 6 + c, chan_id, map2),
             want2[c][0]);
    for (int se = 1; se < 4; se++) {
      CHECK_EQ("bis map2 se", bis_chan_next(&s), want2[c][se]);
    }
  }
  // The first subevent is plain CSA#2 of the event counter.
  for (int c = 0; c < 200; c++) {
    bis_chan_t s;
    CHECK_EQ("first == csa2", bis_chan_first(&s, c, chan_id, map2),
             csa2_channel(c, chan_id, map2, 9));
  }
}

// DW straight from the bit list in Vol 6 Part B 2.1.2, MSB first:
// D0 x6, D1, D6, D1, 0, D5, D4, 0, D3, D2, 0, then 16 zeros.
static uint32_t ref_aa(uint32_t seed, unsigned n) {
  unsigned d = (35 * n + 42) % 128;
  int bits[16];
  for (int i = 0; i < 6; i++) {
    bits[i] = d & 1;
  }
  bits[6] = (d >> 1) & 1;
  bits[7] = (d >> 6) & 1;
  bits[8] = (d >> 1) & 1;
  bits[9] = 0;
  bits[10] = (d >> 5) & 1;
  bits[11] = (d >> 4) & 1;
  bits[12] = 0;
  bits[13] = (d >> 3) & 1;
  bits[14] = (d >> 2) & 1;
  bits[15] = 0;
  uint32_t dw = 0;
  for (int i = 0; i < 16; i++) {
    dw |= (uint32_t)bits[i] << (31 - i);
  }
  return seed ^ dw;
}

static void test_access_address(void) {
  static const uint32_t seeds[] = {0x12345678, 0x8E89BED6, 0xA5A5A5A5, 0};
  for (size_t s = 0; s < sizeof(seeds) / sizeof(seeds[0]); s++) {
    for (unsigned n = 1; n <= 31; n++) {
      uint32_t aa = bis_access_address(seeds[s], (uint8_t)n);
      CHECK_EQ("bis aa", aa, ref_aa(seeds[s], n));
      CHECK_EQ("aa low 16 bits from seed", aa & 0xFFFF, seeds[s] & 0xFFFF);
    }
  }
  // Different BISes of one BIG never share an access address.
  for (unsigned a = 1; a <= 31; a++) {
    for (unsigned b = a + 1; b <= 31; b++) {
      if (bis_access_address(0x12345678, a) ==
          bis_access_address(0x12345678, b)) {
        printf("FAIL: BIS %u and %u share an access address\n", a, b);
        failures++;
      }
    }
  }
  CHECK_EQ("crc init", bis_crc_init(0xBEEF, 2), 0xBEEF02);
}

static void put_bits(uint8_t *p, unsigned bit, unsigned n, uint64_t v) {
  for (unsigned i = 0; i < n; i++) {
    unsigned b = bit + i;
    if ((v >> i) & 1) {
      p[b >> 3] |= 1 << (b & 7);
    }
  }
}

static void test_biginfo(void) {
  uint8_t p[BIGINFO_ENCRYPTED_LEN] = {0};
  put_bits(p, 0, 14, 1234);              // BIG_Offset
  put_bits(p, 14, 1, 1);                 // units: 300 us
  put_bits(p, 15, 12, 8);                // ISO_Interval 10 ms
  put_bits(p, 27, 5, 2);                 // Num_BIS
  put_bits(p, 32, 5, 4);                 // NSE
  put_bits(p, 37, 3, 1);                 // BN
  put_bits(p, 40, 20, 2500);             // Sub_Interval
  put_bits(p, 60, 4, 0);                 // PTO
  put_bits(p, 64, 20, 1250);             // BIS_Spacing
  put_bits(p, 84, 4, 2);                 // IRC
  p[11] = 100;                           // Max_PDU
  put_bits(p, 104, 32, 0x8E89BED6ULL);   // SeedAccessAddress
  put_bits(p, 136, 20, 10000);           // SDU_Interval
  put_bits(p, 156, 12, 100);             // Max_SDU
  put_bits(p, 168, 16, 0x1234);          // BaseCRCInit
  put_bits(p, 184, 37, 0x1FFFFFFFFFULL); // ChM
  put_bits(p, 221, 3, 1);                // PHY 2M
  put_bits(p, 224, 39, 0x123456789ULL);  // bisPayloadCount
  put_bits(p, 263, 1, 1);                // Framing
  for (int i = 0; i < 24; i++) {
    p[33 + i] = (uint8_t)(0xA0 + i);
  }

  biginfo_t bi;
  CHECK_EQ("parse clear", biginfo_parse(p, BIGINFO_CLEAR_LEN, &bi), 1);
  CHECK_EQ("offset", bi.offset, 1234);
  CHECK_EQ("units", bi.offset_units_us, 300);
  CHECK_EQ("iso interval", bi.iso_interval, 8);
  CHECK_EQ("num bis", bi.num_bis, 2);
  CHECK_EQ("nse", bi.nse, 4);
  CHECK_EQ("bn", bi.bn, 1);
  CHECK_EQ("sub interval", bi.sub_interval_us, 2500);
  CHECK_EQ("pto", bi.pto, 0);
  CHECK_EQ("bis spacing", bi.bis_spacing_us, 1250);
  CHECK_EQ("irc", bi.irc, 2);
  CHECK_EQ("max pdu", bi.max_pdu, 100);
  CHECK_EQ("seed aa", bi.seed_aa, 0x8E89BED6);
  CHECK_EQ("sdu interval", bi.sdu_interval_us, 10000);
  CHECK_EQ("max sdu", bi.max_sdu, 100);
  CHECK_EQ("base crc", bi.base_crc_init, 0x1234);
  CHECK_EQ("chm used", chm_count(bi.chm), 37);
  CHECK_EQ("phy", bi.phy, 1);
  CHECK_EQ("payload count", bi.payload_count, 0x123456789ULL);
  CHECK_EQ("framed", bi.framed, 1);
  CHECK_EQ("clear not encrypted", bi.encrypted, 0);

  CHECK_EQ("parse encrypted", biginfo_parse(p, BIGINFO_ENCRYPTED_LEN, &bi), 1);
  CHECK_EQ("encrypted", bi.encrypted, 1);
  CHECK_EQ("giv[0]", bi.giv[0], 0xA0);
  CHECK_EQ("gskd[15]", bi.gskd[15], 0xA0 + 23);
  CHECK_EQ("bad length", biginfo_parse(p, 34, &bi), 0);
}

// The BIGInfo the WHY2025 badge's C6 sent on air (WhyOS G3), with the BIS 1
// access address and CRC init NimBLE derived from it.
static void test_biginfo_on_air(void) {
  static const uint8_t p[BIGINFO_CLEAR_LEN] = {
      0x43, 0x00, 0x04, 0x08, 0x22, 0xd0, 0x07, 0x00, 0xa0, 0x0f, 0x20,
      0x64, 0x00, 0x5e, 0x34, 0xd7, 0x44, 0x10, 0x27, 0x40, 0x06, 0x42,
      0xc5, 0xff, 0xff, 0xff, 0xff, 0x3f, 0xf4, 0x01, 0x00, 0x00, 0x00};
  biginfo_t bi;
  CHECK_EQ("air parse", biginfo_parse(p, sizeof(p), &bi), 1);
  CHECK_EQ("air offset", bi.offset, 67);
  CHECK_EQ("air units", bi.offset_units_us, 30);
  CHECK_EQ("air iso interval", bi.iso_interval, 8);
  CHECK_EQ("air num bis", bi.num_bis, 1);
  CHECK_EQ("air nse", bi.nse, 2);
  CHECK_EQ("air bn", bi.bn, 1);
  CHECK_EQ("air sub interval", bi.sub_interval_us, 2000);
  CHECK_EQ("air bis spacing", bi.bis_spacing_us, 4000);
  CHECK_EQ("air irc", bi.irc, 2);
  CHECK_EQ("air max pdu", bi.max_pdu, 100);
  CHECK_EQ("air seed", bi.seed_aa, 0x44d7345e);
  CHECK_EQ("air sdu interval", bi.sdu_interval_us, 10000);
  CHECK_EQ("air max sdu", bi.max_sdu, 100);
  CHECK_EQ("air base crc", bi.base_crc_init, 0xc542);
  CHECK_EQ("air chm used", chm_count(bi.chm), 37);
  CHECK_EQ("air phy", bi.phy, 1);
  CHECK_EQ("air payload count", bi.payload_count, 500);
  CHECK_EQ("air framed", bi.framed, 0);
  CHECK_EQ("air bis1 aa", bis_access_address(bi.seed_aa, 1), 0xb9d1345e);
  CHECK_EQ("air bis1 crc", bis_crc_init(bi.base_crc_init, 1), 0xc54201);
}

static void test_header(void) {
  bis_hdr_t h;
  const uint8_t hdr[2] = {0x01 | (5 << 2) | (1 << 5), 40};
  bis_hdr_parse(hdr, &h);
  CHECK_EQ("llid", h.llid, 1);
  CHECK_EQ("cssn", h.cssn, 5);
  CHECK_EQ("cstf", h.cstf, 1);
  CHECK_EQ("len", h.len, 40);
}

// A BAP 1.0.1 BASE: one LC3 subgroup at 48 kHz / 10 ms / 100 octets, two
// BISes that each set their own channel allocation (FL, FR).
static void test_base(void) {
  static const uint8_t ad[] = {
      0x03, 0x02, 0x51, 0x18,       // unrelated AD before the service data
      0x2d, 0x16, 0x51, 0x18,       // service data, UUID 0x1851
      0x40, 0x9c, 0x00,             // presentation delay 40000 us
      0x01,                         // one subgroup
      0x02,                         // two BISes
      0x06, 0x00, 0x00, 0x00, 0x00, // LC3
      0x0a, 0x02, 0x01, 0x08, 0x02, 0x02, 0x01, 0x03, 0x04,
      0x64, 0x00, 0x04, 0x03, 0x02, 0x04, 0x00, // metadata: streaming context
      0x01, 0x06, 0x05, 0x03, 0x01, 0x00, 0x00, 0x00, // BIS 1: FL
      0x02, 0x06, 0x05, 0x03, 0x02, 0x00, 0x00, 0x00, // BIS 2: FR
  };
  base_t b;
  CHECK_EQ("base found", base_find(ad, sizeof(ad), &b), 1);
  CHECK_EQ("pd", b.presentation_delay_us, 40000);
  CHECK_EQ("num bis", b.num_bis, 2);
  CHECK_EQ("bis1 index", b.bis[0].index, 1);
  CHECK_EQ("bis1 rate", b.bis[0].sample_rate, 48000);
  CHECK_EQ("bis1 frame", b.bis[0].frame_us, 10000);
  CHECK_EQ("bis1 octets", b.bis[0].octets, 100);
  CHECK_EQ("bis1 alloc", b.bis[0].allocation, 1);
  CHECK_EQ("bis1 ch", b.bis[0].channels, 1);
  CHECK_EQ("bis1 blocks", b.bis[0].blocks, 1);
  CHECK_EQ("bis2 index", b.bis[1].index, 2);
  CHECK_EQ("bis2 alloc", b.bis[1].allocation, 2);

  // One BIS with both channels, 7.5 ms at 24 kHz, two blocks.
  static const uint8_t base2[] = {
      0x10, 0x27, 0x00, 0x01, 0x01, 0x06, 0x00, 0x00, 0x00, 0x00, 0x0d,
      0x02, 0x01, 0x05, 0x02, 0x02, 0x00, 0x03, 0x04, 0x3c, 0x00, 0x02,
      0x05, 0x02, 0x00, 0x01, 0x06, 0x05, 0x03, 0x03, 0x00, 0x00, 0x00};
  CHECK_EQ("base2 parse", base_parse(base2, sizeof(base2), &b), 1);
  CHECK_EQ("base2 rate", b.bis[0].sample_rate, 24000);
  CHECK_EQ("base2 frame", b.bis[0].frame_us, 7500);
  CHECK_EQ("base2 octets", b.bis[0].octets, 60);
  CHECK_EQ("base2 blocks", b.bis[0].blocks, 2);
  CHECK_EQ("base2 ch", b.bis[0].channels, 2);
  CHECK_EQ("base2 truncated", base_parse(base2, sizeof(base2) - 3, &b), 0);

  uint32_t id;
  static const uint8_t adv[] = {0x06, 0x16, 0x52, 0x18, 0x42, 0x59, 0x57, 0x07,
                                0x30, 'W',  'H',  'Y',  'B',  'I',  'S'};
  char name[33];
  CHECK_EQ("bcast id", base_broadcast_id(adv, sizeof(adv), &id), 1);
  CHECK_EQ("bcast id value", id, 0x575942);
  CHECK_EQ("name", base_broadcast_name(adv, sizeof(adv), name, sizeof(name)),
           1);
  CHECK_EQ("name value", strcmp(name, "WHYBIS"), 0);
}

typedef struct {
  int n;
  size_t len[16];
  uint8_t first[16];
  uint32_t lost[16];
} sdu_log_t;

static void sdu_logger(void *ctx, const uint8_t *sdu, size_t len,
                       uint32_t lost) {
  sdu_log_t *l = ctx;
  if (l->n < 16) {
    l->len[l->n] = len;
    l->first[l->n] = len ? sdu[0] : 0;
    l->lost[l->n] = lost;
  }
  l->n++;
}

static void test_sdu(void) {
  uint8_t pdu[100];
  for (int i = 0; i < 100; i++) {
    pdu[i] = (uint8_t)i;
  }
  // Unframed, one PDU per SDU: 10, 11, (12 lost), 13, padding 14, 15.
  sdu_asm_t a;
  sdu_log_t l = {0};
  sdu_asm_init(&a, false, 1, 0);
  sdu_asm_pdu(&a, 10, LLID_UNFRAMED_END, pdu, 100, sdu_logger, &l);
  sdu_asm_pdu(&a, 11, LLID_UNFRAMED_END, pdu + 1, 99, sdu_logger, &l);
  sdu_asm_pdu(&a, 13, LLID_UNFRAMED_END, pdu + 3, 97, sdu_logger, &l);
  sdu_asm_pdu(&a, 13, LLID_UNFRAMED_END, pdu + 3, 97, sdu_logger, &l);
  sdu_asm_pdu(&a, 14, LLID_UNFRAMED_CONT, pdu, 0, sdu_logger, &l);
  sdu_asm_pdu(&a, 15, LLID_UNFRAMED_END, pdu + 5, 95, sdu_logger, &l);
  CHECK_EQ("unframed sdus", l.n, 4);
  CHECK_EQ("unframed first lost", l.lost[0], 0);
  CHECK_EQ("unframed len", l.len[1], 99);
  CHECK_EQ("unframed gap", l.lost[2], 1);
  CHECK_EQ("unframed after padding", l.lost[3], 1);
  CHECK_EQ("unframed data", l.first[3], 5);
  // One PDU per SDU: a data PDU labelled as a start fragment is still a
  // whole SDU.
  sdu_asm_pdu(&a, 16, LLID_UNFRAMED_CONT, pdu + 6, 94, sdu_logger, &l);
  CHECK_EQ("mislabelled sdu", l.n, 5);
  CHECK_EQ("mislabelled len", l.len[4], 94);
  CHECK_EQ("mislabelled lost", l.lost[4], 0);

  // Unframed, two PDUs per SDU (start + end); losing a half drops the SDU.
  memset(&l, 0, sizeof(l));
  sdu_asm_init(&a, false, 2, 0);
  sdu_asm_pdu(&a, 20, LLID_UNFRAMED_CONT, pdu, 60, sdu_logger, &l);
  sdu_asm_pdu(&a, 21, LLID_UNFRAMED_END, pdu + 60, 40, sdu_logger, &l);
  sdu_asm_pdu(&a, 22, LLID_UNFRAMED_CONT, pdu, 60, sdu_logger, &l);
  sdu_asm_pdu(&a, 25, LLID_UNFRAMED_END, pdu + 60, 40, sdu_logger, &l);
  sdu_asm_pdu(&a, 26, LLID_UNFRAMED_CONT, pdu, 60, sdu_logger, &l);
  sdu_asm_pdu(&a, 27, LLID_UNFRAMED_END, pdu + 60, 40, sdu_logger, &l);
  CHECK_EQ("fragmented sdus", l.n, 2);
  CHECK_EQ("fragmented len", l.len[0], 100);
  CHECK_EQ("fragmented lost", l.lost[1], 2);

  // Framed: an SDU in two segments across PDUs, then one whole one.
  memset(&l, 0, sizeof(l));
  sdu_asm_init(&a, true, 1, 1000);
  uint8_t f1[] = {0x00, 3 + 4, 0x11, 0x22, 0x33, 'a', 'b', 'c', 'd'};
  uint8_t f2[] = {0x03, 2, 'e', 'f', 0x02, 3 + 1, 0, 0, 0, 'z'};
  sdu_asm_pdu(&a, 1, LLID_FRAMED, f1, sizeof(f1), sdu_logger, &l);
  sdu_asm_pdu(&a, 2, LLID_FRAMED, f2, sizeof(f2), sdu_logger, &l);
  CHECK_EQ("framed sdus", l.n, 2);
  CHECK_EQ("framed len", l.len[0], 6);
  CHECK_EQ("framed first", l.first[0], 'a');
  CHECK_EQ("framed second", l.first[1], 'z');
  // A lost PDU in between: the next SDU reports one lost.
  sdu_asm_pdu(&a, 4, LLID_FRAMED, f2 + 4, 6, sdu_logger, &l);
  CHECK_EQ("framed after gap", l.n, 3);
  CHECK_EQ("framed lost", l.lost[2], 1);
}

static void test_playout(void) {
  playout_t p;
  const int64_t iv = 10000, grace = 25000;
  playout_init(&p, iv, grace);
  // Steady arrivals with +-2 ms jitter: nothing concealed or dropped, and
  // nothing overdue in between.
  uint32_t overdue = 0, dropped = 0, gaps = 0;
  for (uint64_t k = 100; k < 600; k++) {
    int64_t t = (int64_t)k * iv + ((k * 7919) % 5) * 1000 - 2000;
    overdue += playout_overdue(&p, t - 1);
    int32_t g = playout_arrive(&p, k, t);
    if (g < 0) {
      dropped++;
    } else {
      gaps += g;
    }
  }
  CHECK_EQ("steady overdue", overdue, 0);
  CHECK_EQ("steady dropped", dropped, 0);
  CHECK_EQ("steady gaps", gaps, 0);

  // A run of ten missing SDUs (600..609): each is concealed once its time
  // plus the grace has passed, and 610 then plays on with no gap.
  overdue = 0;
  // (The anchor sits at the earliest arrivals, 2 ms early.)
  for (int64_t t = 600 * iv; t < 609 * iv + grace; t += 1000) {
    overdue += playout_overdue(&p, t);
  }
  CHECK_EQ("run concealed on time", overdue, 10);
  CHECK_EQ("run tail", playout_arrive(&p, 610, 610 * iv + 500), 0);
  CHECK_EQ("after run", playout_arrive(&p, 611, 611 * iv), 0);

  // Too late: 612 comes after its slot was concealed.
  CHECK_EQ("late overdue", playout_overdue(&p, 612 * iv + grace + 1), 1);
  CHECK_EQ("late dropped", playout_arrive(&p, 612, 612 * iv + grace + 2), -1);
  CHECK_EQ("next on time", playout_arrive(&p, 613, 613 * iv), 0);

  // A broadcaster 100 ppm slow, then 100 ppm fast, for 20 s each: the
  // anchor follows, nothing is concealed for being late.
  for (int ppm = 100; ppm >= -100; ppm -= 200) {
    playout_init(&p, iv, grace);
    overdue = dropped = 0;
    int64_t t = 0;
    for (uint64_t k = 0; k < 2000; k++) {
      t += iv + iv * ppm / 1000000;
      overdue += playout_overdue(&p, t - 1);
      if (playout_arrive(&p, k, t) < 0) {
        dropped++;
      }
    }
    CHECK_EQ("drift overdue", overdue, 0);
    CHECK_EQ("drift dropped", dropped, 0);
  }

  // A jump far ahead (resync): starts over instead of concealing seconds.
  CHECK_EQ("jump", playout_arrive(&p, 100000, 1000 * 1000000LL), 0);
  CHECK_EQ("after jump", playout_arrive(&p, 100001, 1000 * 1000000LL + iv), 0);
}

int main(void) {
  test_csa2();
  test_bis_subevents();
  test_access_address();
  test_biginfo();
  test_biginfo_on_air();
  test_header();
  test_base();
  test_sdu();
  test_playout();
  if (failures) {
    printf("%d failures\n", failures);
    return 1;
  }
  printf("le_audio_bis: all tests passed\n");
  return 0;
}
