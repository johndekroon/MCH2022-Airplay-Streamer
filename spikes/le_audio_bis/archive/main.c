// LE Audio feasibility spike for the flow3r. A serial console drives the
// bare controller over HCI:
//
//   info                          controller version and LE features
//   rxtest <rf_ch> <phy> <secs>   DTM receiver test, packets per second
//   scan <secs>                   extended scan, lists periodic advertisers
//   sync <addr> <type> <sid> <s>  periodic sync, reports per second
//
// Stage A of the plan is rxtest against the WHY badge's DTM transmitter;
// scan/sync check the stock periodic sync that the BIS receiver builds on.

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bis.h"
#include "hci.h"
#include "hooks.h"
#include "nvs_flash.h"

static const char *TAG = "spike";

#define OP_RESET                    HCI_OP(0x03, 0x003)
#define OP_SET_EVENT_MASK           HCI_OP(0x03, 0x001)
#define OP_READ_LOCAL_VERSION       HCI_OP(0x04, 0x001)
#define OP_LE_SET_EVENT_MASK        HCI_OP(0x08, 0x001)
#define OP_LE_READ_FEATURES         HCI_OP(0x08, 0x003)
#define OP_LE_TEST_END              HCI_OP(0x08, 0x01F)
#define OP_LE_RX_TEST_V2            HCI_OP(0x08, 0x033)
#define OP_LE_SET_EXT_SCAN_PARAMS   HCI_OP(0x08, 0x041)
#define OP_LE_SET_EXT_SCAN_ENABLE   HCI_OP(0x08, 0x042)
#define OP_LE_PA_CREATE_SYNC        HCI_OP(0x08, 0x044)
#define OP_LE_PA_CREATE_SYNC_CANCEL HCI_OP(0x08, 0x045)
#define OP_LE_PA_TERMINATE_SYNC     HCI_OP(0x08, 0x046)

// ---- scan results --------------------------------------------------------

#define MAX_ADV 32

typedef struct {
  uint8_t addr[6]; // HCI (little-endian) order
  uint8_t addr_type;
  uint8_t sid;
  uint8_t sec_phy;
  uint16_t per_int; // 1.25 ms units, 0 = no periodic advertising
  int8_t rssi;
  int32_t broadcast_id; // -1 = no Broadcast Audio Announcement
  char name[33];
  uint32_t count;
} adv_t;

static adv_t s_adv[MAX_ADV];
static int s_adv_n;
static volatile uint32_t s_adv_reports;
static volatile bool s_scanning;

// ---- periodic sync state --------------------------------------------------

static volatile int s_sync_handle = -1;
static volatile int s_sync_status = -1;
static volatile bool s_sync_lost;
static volatile uint32_t s_pa_reports, s_pa_incomplete, s_pa_truncated;
static volatile int32_t s_pa_rssi_sum;
static uint8_t s_pa_last[64];
static volatile uint8_t s_pa_last_len;
static volatile bool s_pa_changed;

static void addr_str(const uint8_t *a, char *out) {
  sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", a[5], a[4], a[3], a[2], a[1],
          a[0]);
}

static void parse_ad(adv_t *adv, const uint8_t *d, size_t len) {
  size_t i = 0;
  while (i + 1 < len) {
    uint8_t l = d[i];
    if (l == 0 || i + 1 + l > len) {
      break;
    }
    uint8_t type = d[i + 1];
    const uint8_t *v = d + i + 2;
    size_t vl = l - 1;
    if (type == 0x16 && vl >= 5 && v[0] == 0x52 && v[1] == 0x18) {
      adv->broadcast_id = v[2] | (v[3] << 8) | (v[4] << 16);
    } else if ((type == 0x09 || type == 0x08 || type == 0x30) && vl) {
      size_t n = vl < 32 ? vl : 32;
      memcpy(adv->name, v, n);
      adv->name[n] = 0;
    }
    i += 1 + l;
  }
}

static void on_ext_adv_report(const uint8_t *p, size_t len) {
  if (len < 1) {
    return;
  }
  uint8_t n = p[0];
  size_t off = 1;
  for (int r = 0; r < n && off + 24 <= len; r++) {
    const uint8_t *e = p + off;
    uint8_t dlen = e[23];
    if (off + 24 + dlen > len) {
      break;
    }
    off += 24 + dlen;
    if (!s_scanning) {
      continue;
    }
    s_adv_reports++;
    uint16_t per_int = e[14] | (e[15] << 8);
    adv_t tmp = {.broadcast_id = -1};
    parse_ad(&tmp, e + 24, dlen);
    if (per_int == 0 && tmp.broadcast_id < 0) {
      continue;
    }
    adv_t *a = NULL;
    for (int i = 0; i < s_adv_n; i++) {
      if (!memcmp(s_adv[i].addr, e + 3, 6) && s_adv[i].sid == e[11]) {
        a = &s_adv[i];
        break;
      }
    }
    if (!a) {
      if (s_adv_n >= MAX_ADV) {
        continue;
      }
      a = &s_adv[s_adv_n++];
      *a = tmp;
      memcpy(a->addr, e + 3, 6);
      a->addr_type = e[2];
      a->sid = e[11];
    }
    if (tmp.broadcast_id >= 0) {
      a->broadcast_id = tmp.broadcast_id;
    }
    if (tmp.name[0]) {
      memcpy(a->name, tmp.name, sizeof(a->name));
    }
    a->sec_phy = e[10];
    a->rssi = (int8_t)e[13];
    if (per_int) {
      a->per_int = per_int;
    }
    a->count++;
  }
}

static void on_le_meta(uint8_t sub, const uint8_t *p, size_t len) {
  switch (sub) {
  case 0x0D:
    on_ext_adv_report(p, len);
    break;
  case 0x0E: // Periodic Advertising Sync Established
    if (len >= 15) {
      char a[18];
      addr_str(p + 5, a);
      s_sync_status = p[0];
      if (p[0] == 0) {
        s_sync_handle = p[1] | (p[2] << 8);
      }
      ESP_LOGI(TAG,
               "sync established: status 0x%02x handle %d sid %u addr %s "
               "phy %u interval %u x1.25ms",
               p[0], p[1] | (p[2] << 8), p[3], a, p[11], p[12] | (p[13] << 8));
    }
    break;
  case 0x0F: // Periodic Advertising Report
    if (len >= 7) {
      uint8_t status = p[5], dlen = p[6];
      s_pa_reports++;
      s_pa_rssi_sum += (int8_t)p[3];
      if (status == 1) {
        s_pa_incomplete++;
      } else if (status == 2) {
        s_pa_truncated++;
      }
      if (dlen && 7 + dlen <= len) {
        uint8_t n = dlen < sizeof(s_pa_last) ? dlen : sizeof(s_pa_last);
        if (n != s_pa_last_len || memcmp(s_pa_last, p + 7, n)) {
          memcpy(s_pa_last, p + 7, n);
          s_pa_last_len = n;
          s_pa_changed = true;
        }
      }
    }
    break;
  case 0x10: // Periodic Advertising Sync Lost
    s_sync_lost = true;
    ESP_LOGW(TAG, "sync lost");
    break;
  default:
    break;
  }
}

// The controller refuses DTM (Command Disallowed) once a scan has run, even
// after the scan is disabled, until an HCI Reset. So every command starts
// from a reset, which also clears the event masks.
static void controller_reset(void) {
  hci_cmd(OP_RESET, NULL, 0, NULL, 0, NULL);
  // LE Meta (bit 61) on top of the defaults; all LE subevents up to 0x14.
  uint8_t mask[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20};
  hci_cmd(OP_SET_EVENT_MASK, mask, 8, NULL, 0, NULL);
  uint8_t le_mask[8] = {0xFF, 0xFF, 0x0F, 0x00, 0, 0, 0, 0};
  hci_cmd(OP_LE_SET_EVENT_MASK, le_mask, 8, NULL, 0, NULL);
}

// ---- commands -------------------------------------------------------------

static int cmd_info(int argc, char **argv) {
  uint8_t r[16];
  size_t n = 0;
  if (hci_cmd(OP_READ_LOCAL_VERSION, NULL, 0, r, sizeof(r), &n) == 0 &&
      n >= 8) {
    printf("HCI version %u rev 0x%04x, LMP %u, manufacturer 0x%04x, "
           "subversion 0x%04x\n",
           r[0], r[1] | (r[2] << 8), r[3], r[4] | (r[5] << 8),
           r[6] | (r[7] << 8));
  }
  if (hci_cmd(OP_LE_READ_FEATURES, NULL, 0, r, sizeof(r), &n) == 0 && n >= 8) {
    uint64_t f = 0;
    for (int i = 7; i >= 0; i--) {
      f = (f << 8) | r[i];
    }
    printf("LE features 0x%016llx\n", (unsigned long long)f);
    static const struct {
      int bit;
      const char *name;
    } bits[] = {
        {8, "2M PHY"},
        {11, "Coded PHY"},
        {12, "Extended advertising"},
        {13, "Periodic advertising"},
        {14, "CSA#2"},
        {28, "CIS central"},
        {29, "CIS peripheral"},
        {30, "Isochronous broadcaster"},
        {31, "Synchronized receiver"},
        {32, "ISO channels (host support)"},
    };
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
      printf("  %-28s %s\n", bits[i].name,
             (f >> bits[i].bit) & 1 ? "yes" : "no");
    }
  }
  printf("HCI events dropped: %lu\n", (unsigned long)hci_dropped());
  return 0;
}

static int cmd_rxtest(int argc, char **argv) {
  if (argc < 4) {
    printf("usage: rxtest <rf_channel 0-39> <phy 1|2> <seconds>\n");
    return 1;
  }
  uint8_t p[3] = {(uint8_t)atoi(argv[1]), (uint8_t)atoi(argv[2]), 0};
  int secs = atoi(argv[3]);
  uint32_t total = 0;
  controller_reset();
  printf("rxtest: RF channel %u (%u MHz), PHY %u, %d s\n", p[0],
         2402 + 2 * p[0], p[1], secs);
  for (int s = 0; s < secs; s++) {
    int st = hci_cmd(OP_LE_RX_TEST_V2, p, sizeof(p), NULL, 0, NULL);
    if (st != 0) {
      printf("LE Receiver Test v2 failed: %d\n", st);
      return 1;
    }
    int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(1000));
    uint8_t r[4];
    size_t n = 0;
    st = hci_cmd(OP_LE_TEST_END, NULL, 0, r, sizeof(r), &n);
    int64_t dt = esp_timer_get_time() - t0;
    if (st != 0 || n < 2) {
      printf("LE Test End failed: %d\n", st);
      return 1;
    }
    uint16_t pk = r[0] | (r[1] << 8);
    total += pk;
    printf("t=%lld ms  packets %u  (%.0f/s)\n",
           (long long)(esp_timer_get_time() / 1000), pk, pk * 1e6 / (double)dt);
  }
  printf("rxtest total %lu packets in %d s\n", (unsigned long)total, secs);
  return 0;
}

static int scan_enable(bool on) {
  uint8_t p[6] = {on, 0, 0, 0, 0, 0};
  return hci_cmd(OP_LE_SET_EXT_SCAN_ENABLE, p, sizeof(p), NULL, 0, NULL);
}

static int scan_params(void) {
  // Own address public, accept all, 1M and Coded; passive, 30 ms of 30 ms.
  uint8_t p[] = {0x00, 0x00, 0x05, 0x00, 0x30, 0x00, 0x30,
                 0x00, 0x00, 0x30, 0x00, 0x30, 0x00};
  return hci_cmd(OP_LE_SET_EXT_SCAN_PARAMS, p, sizeof(p), NULL, 0, NULL);
}

static int cmd_scan(int argc, char **argv) {
  int secs = argc > 1 ? atoi(argv[1]) : 10;
  controller_reset();
  s_adv_n = 0;
  s_adv_reports = 0;
  s_scanning = true;
  if (scan_params() != 0 || scan_enable(true) != 0) {
    printf("scan start failed\n");
    s_scanning = false;
    return 1;
  }
  vTaskDelay(pdMS_TO_TICKS(secs * 1000));
  scan_enable(false);
  s_scanning = false;
  printf("%lu advertising reports, %d periodic/broadcast advertisers:\n",
         (unsigned long)s_adv_reports, s_adv_n);
  for (int i = 0; i < s_adv_n; i++) {
    adv_t *a = &s_adv[i];
    char as[18];
    addr_str(a->addr, as);
    printf("  %s type %u sid %u  sec_phy %u  PA %u x1.25ms  rssi %d  "
           "seen %lu",
           as, a->addr_type, a->sid, a->sec_phy, a->per_int, a->rssi,
           (unsigned long)a->count);
    if (a->broadcast_id >= 0) {
      printf("  broadcast_id 0x%06lx", (unsigned long)a->broadcast_id);
    }
    if (a->name[0]) {
      printf("  \"%s\"", a->name);
    }
    printf("\n");
  }
  return 0;
}

static bool parse_addr(const char *s, uint8_t *out) {
  unsigned b[6];
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4],
             &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    out[i] = (uint8_t)b[5 - i];
  }
  return true;
}

static void print_hex(const uint8_t *d, size_t n) {
  for (size_t i = 0; i < n; i++) {
    printf("%02x", d[i]);
  }
}

// Creates a periodic sync to <addr> <type> <sid> and waits for it; scanning
// is off again afterwards. Returns 0 once established.
static int sync_open(char **argv) {
  uint8_t p[14] = {0};
  p[0] = 0;                      // options: use the given advertiser
  p[1] = (uint8_t)atoi(argv[3]); // SID
  p[2] = (uint8_t)atoi(argv[2]);
  if (!parse_addr(argv[1], p + 3)) {
    printf("bad address\n");
    return 1;
  }
  p[11] = 0xF4; // sync timeout 5 s (10 ms units)
  p[12] = 0x01;

  controller_reset();
  s_sync_handle = -1;
  s_sync_status = -1;
  s_sync_lost = false;
  s_pa_reports = s_pa_incomplete = s_pa_truncated = 0;
  s_pa_rssi_sum = 0;
  s_pa_last_len = 0;
  int st = hci_cmd(OP_LE_PA_CREATE_SYNC, p, 14, NULL, 0, NULL);
  if (st != 0) {
    printf("create sync failed: 0x%02x\n", st);
    return 1;
  }
  if (scan_params() != 0 || scan_enable(true) != 0) {
    printf("scan start failed\n");
  }
  for (int i = 0; i < 100 && s_sync_status < 0; i++) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  scan_enable(false);
  if (s_sync_status != 0) {
    printf("no sync (status %d)\n", s_sync_status);
    hci_cmd(OP_LE_PA_CREATE_SYNC_CANCEL, NULL, 0, NULL, 0, NULL);
    return 1;
  }
  return 0;
}

static void sync_close(void) {
  if (s_sync_handle >= 0) {
    uint8_t h[2] = {s_sync_handle & 0xFF, s_sync_handle >> 8};
    hci_cmd(OP_LE_PA_TERMINATE_SYNC, h, 2, NULL, 0, NULL);
    s_sync_handle = -1;
  }
}

static int cmd_sync(int argc, char **argv) {
  if (argc < 5) {
    printf("usage: sync <aa:bb:cc:dd:ee:ff> <addr_type> <sid> <seconds>\n");
    return 1;
  }
  int secs = atoi(argv[4]);
  if (sync_open(argv) != 0) {
    return 1;
  }
  uint32_t total = 0;
  for (int s = 0; s < secs && !s_sync_lost; s++) {
    s_pa_reports = s_pa_incomplete = s_pa_truncated = 0;
    s_pa_rssi_sum = 0;
    vTaskDelay(pdMS_TO_TICKS(1000));
    uint32_t n = s_pa_reports;
    total += n;
    printf("t=%lld ms  reports %lu (incomplete %lu, truncated %lu)  "
           "rssi %ld\n",
           (long long)(esp_timer_get_time() / 1000), (unsigned long)n,
           (unsigned long)s_pa_incomplete, (unsigned long)s_pa_truncated,
           n ? (long)(s_pa_rssi_sum / (int32_t)n) : 0L);
    if (s_pa_changed) {
      s_pa_changed = false;
      printf("  data: ");
      print_hex(s_pa_last, s_pa_last_len);
      printf("\n");
    }
  }
  sync_close();
  printf("sync total %lu reports, dropped events %lu\n", (unsigned long)total,
         (unsigned long)hci_dropped());
  return 0;
}

static int cmd_raw(int argc, char **argv) {
  if (argc < 3) {
    printf("usage: raw <ogf hex> <ocf hex> [params hex]\n");
    return 1;
  }
  uint16_t op = HCI_OP(strtol(argv[1], NULL, 16), strtol(argv[2], NULL, 16));
  uint8_t p[255];
  uint8_t n = 0;
  const char *h = argc > 3 ? argv[3] : "";
  while (h[0] && h[1] && n < sizeof(p)) {
    char b[3] = {h[0], h[1], 0};
    p[n++] = (uint8_t)strtol(b, NULL, 16);
    h += 2;
  }
  uint8_t r[64];
  size_t rl = 0;
  int st = hci_cmd(op, p, n, r, sizeof(r), &rl);
  printf("opcode 0x%04x status %d ret ", op, st);
  print_hex(r, rl);
  printf("\n");
  return 0;
}

static int cmd_syncinfo(int argc, char **argv) {
  const hooks_syncinfo_t *si = hooks_last_syncinfo();
  if (!si->valid) {
    printf("no periodic sync started yet\n");
    return 1;
  }
  const uint8_t *r = si->raw;
  uint16_t off = r[0] | (r[1] << 8);
  uint16_t interval = r[4] | (r[5] << 8);
  uint8_t chm[5] = {r[6], r[7], r[8], r[9], (uint8_t)(r[10] & 0x1F)};
  uint32_t aa = r[12] | (r[13] << 8) | (r[14] << 16) | ((uint32_t)r[15] << 24);
  uint32_t crc = r[16] | (r[17] << 8) | (r[18] << 16);
  uint16_t evt = r[20] | (r[21] << 8);
  printf("act %u phy %u base_cnt %lu fine %u\n  raw ", si->act_id, si->phy,
         (unsigned long)si->base_cnt, si->fine_cnt);
  print_hex(r, sizeof(si->raw));
  printf("\n  offset %u x %s (adjust %u), interval %u x1.25ms, chm "
         "%02x%02x%02x%02x%02x (%u used), SCA %u\n  AA %08lx CRCInit %06lx "
         "event counter %u (CSA#2 chan id 0x%04x)\n",
         off, r[2] ? "300us" : "30us", r[3], interval, chm[4], chm[3], chm[2],
         chm[1], chm[0], chm_count(chm), r[11], (unsigned long)aa,
         (unsigned long)crc, evt, csa2_chan_id(aa));
  return 0;
}

static int cmd_override(int argc, char **argv) {
  hooks_override_t o = {0};
  if (argc == 2 && !strcmp(argv[1], "sync")) {
    const hooks_syncinfo_t *si = hooks_last_syncinfo();
    if (!si->valid) {
      printf("no periodic sync started yet\n");
      return 1;
    }
    const uint8_t *r = si->raw;
    o.aa = r[12] | (r[13] << 8) | (r[14] << 16) | ((uint32_t)r[15] << 24);
    o.crc_init = r[16] | (r[17] << 8) | (r[18] << 16);
    o.whiten = true;
    o.active = true;
  } else if (argc == 4) {
    o.aa = strtoul(argv[1], NULL, 16);
    o.crc_init = strtoul(argv[2], NULL, 16);
    o.whiten = atoi(argv[3]) != 0;
    o.active = true;
  } else if (!(argc == 2 && !strcmp(argv[1], "off"))) {
    printf("usage: override <aa> <crc> <whiten 0|1> | override sync | "
           "override off\n");
    return 1;
  }
  hooks_set_override(&o);
  printf("rxtest override %s: AA %08lx CRC %06lx whitening %s\n",
         o.active ? "on" : "off", (unsigned long)o.aa,
         (unsigned long)o.crc_init, o.whiten ? "on" : "off");
  return 0;
}

static void print_pkts(void) {
  const hooks_pkt_t *log;
  uint32_t n = hooks_pkts(&log);
  uint32_t first = n > HOOKS_PKT_LOG ? n - HOOKS_PKT_LOG : 0;
  for (uint32_t i = first; i < n; i++) {
    const hooks_pkt_t *k = &log[i % HOOKS_PKT_LOG];
    printf("  #%lu stat %04x ph %04x (type/llid %u len %u) ch %u rssi %d "
           "ae %04x clkn %04x data ",
           (unsigned long)i, k->stat, k->ph, k->ph & 0x0F, k->ph >> 8,
           (k->chass >> 8) & 0x3F, (int8_t)(k->chass & 0xFF), k->aehdr,
           k->clkn);
    print_hex(k->data, sizeof(k->data));
    printf("\n");
  }
}

// Syncs to a periodic train the normal way, lets the hook start a second,
// self-made sync on the same train three events ahead, drops the first and
// counts what the second receives. "wrong" offsets its event counter by one,
// which should make CSA#2 miss every packet.
static int cmd_pseudotest(int argc, char **argv) {
  if (argc < 5) {
    printf("usage: pseudotest <addr> <type> <sid> <secs> [wrong|bis]\n");
    return 1;
  }
  int secs = atoi(argv[4]);
  const char *mode = argc > 5 ? argv[5] : "";
  hooks_pseudo_mode_t m = !strcmp(mode, "wrong") ? HOOKS_PSEUDO_TRAIN_WRONG_CNT
                          : !strcmp(mode, "bis") ? HOOKS_PSEUDO_BIS
                                                 : HOOKS_PSEUDO_TRAIN;
  if (sync_open(argv) != 0) {
    return 1;
  }
  bool keep = false;
  uint8_t fmt = 0;
  for (int i = 6; i < argc; i++) {
    if (!strcmp(argv[i], "keep")) {
      keep = true;
    } else if (!strncmp(argv[i], "fmt=", 4)) {
      fmt = strtoul(argv[i] + 4, NULL, 16);
    }
  }
  hooks_pseudo_format(fmt);
  vTaskDelay(pdMS_TO_TICKS(500));
  hooks_pseudo_arm(m);
  const hooks_pseudo_t *ps = hooks_pseudo();
  for (int i = 0; i < 150 && !ps->started; i++) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  if (keep) {
    // Both syncs side by side: anchors at the same counter must coincide.
    for (int i = 0; i < 5; i++) {
      hooks_env_t a, b;
      hooks_sync_env(hooks_last_syncinfo()->act_id, &a);
      hooks_sync_env(HOOKS_PSEUDO_ACT, &b);
      if (a.valid && b.valid) {
        int32_t dc = (int16_t)(b.counter - a.counter);
        int64_t da = (int64_t)(int32_t)((b.anchor - a.anchor) << 4) / 16 -
                     (int64_t)dc * a.interval;
        int64_t err_hus = da * 625 + (b.fine - a.fine);
        printf("stock: cnt %u anchor %lu+%d  pseudo: cnt %u anchor %lu+%d  "
               "-> pseudo late by %lld half-us at equal counter\n",
               a.counter, (unsigned long)a.anchor, a.fine, b.counter,
               (unsigned long)b.anchor, b.fine, (long long)err_hus);
      } else {
        printf("env valid: stock %d pseudo %d\n", a.valid, b.valid);
      }
      vTaskDelay(pdMS_TO_TICKS(300));
    }
  }
  {
    const uint16_t *c, *ch;
    uint32_t n = hooks_stock_chan(&c, &ch);
    printf("stock sync, last good packets (counter:channel):");
    for (uint32_t i = n > 8 ? n - 8 : 0; i < n; i++) {
      printf(" %u:%u", c[i % 8], (ch[i % 8] >> 8) & 0x3F);
    }
    printf("\n");
  }
  sync_close();
  if (!ps->started) {
    printf("pseudo sync never started\n");
    return 1;
  }
  printf("pseudo sync on act %u: start status %u, first event counter %u, "
         "AA %08lx CRCInit %06lx\n",
         ps->act_id, ps->start_status, ps->start_cnt, (unsigned long)ps->aa,
         (unsigned long)ps->crc_init);
  uint32_t prev_good = 0, prev_bad = 0;
  for (int s = 0; s < secs && ps->active; s++) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    uint32_t g = ps->good, b = ps->bad;
    printf("t=%lld ms  pseudo good %lu bad %lu\n",
           (long long)(esp_timer_get_time() / 1000),
           (unsigned long)(g - prev_good), (unsigned long)(b - prev_bad));
    prev_good = g;
    prev_bad = b;
  }
  if (ps->stopped) {
    printf("pseudo sync stopped by the controller (sync timeout)\n");
  }
  hooks_pseudo_stop();
  vTaskDelay(pdMS_TO_TICKS(100));
  if (fmt) {
    printf("CS format 0x%02x; events ended by the timer: %lu\n", fmt,
           (unsigned long)ps->timeouts);
    hooks_ts_t ta, ts;
    hooks_ts(&ta, &ts);
    const hooks_ts_t *t[2] = {&ta, &ts};
    const char *what[2] = {"predicted anchor", "event start"};
    for (int i = 0; i < 2; i++) {
      if (t[i]->n) {
        printf("descriptor time - %s: n %lu min %ld max %ld mean %lld "
               "last %ld half-us\n",
               what[i], (unsigned long)t[i]->n, (long)t[i]->min,
               (long)t[i]->max, (long long)(t[i]->sum / t[i]->n),
               (long)t[i]->last);
      }
    }
  }
  if (m == HOOKS_PSEUDO_BIS) {
    printf("BIS SDUs: %lu byte-exact at event counter - %ld, %lu not",
           (unsigned long)ps->sdu_ok, (long)ps->sdu_offset,
           (unsigned long)ps->sdu_bad);
    if (ps->sdu_bad) {
      printf(" (last: SDU counter %lu at event %u)",
             (unsigned long)ps->bad_sdu_cnt, ps->bad_evt_cnt);
    }
    printf("\n");
  }
  printf("pseudo total good %lu bad %lu; last packets:\n",
         (unsigned long)ps->good, (unsigned long)ps->bad);
  print_pkts();
  return 0;
}

// A pseudo sync on a DTM transmitter: DTM packets carry a 2-bit payload
// type where a BIS PDU has its LLID, so this shows whether the sync's
// receiver takes a header that is not an AUX_SYNC_IND. The stock receiver
// test hears one packet on the same channel, the pseudo sync starts timed
// from it and the test is ended. DTM sends every 625 us, so an offset of
// 375 x 30 us and an interval of 16 x 625 us land on packets every time.
static int cmd_pseudodtm(int argc, char **argv) {
  if (argc < 4) {
    printf("usage: pseudodtm <rf_ch> <phy 1|2> <secs> [aa crc]\n");
    return 1;
  }
  hooks_free_t f = {
      .rf_ch = atoi(argv[1]),
      .offset = 375,
      .interval = 8,
      .aa = 0x71764129,
      .crc_init = 0x555555,
      .whiten = false,
  };
  uint8_t rx[3] = {f.rf_ch, (uint8_t)atoi(argv[2]), 0};
  int secs = atoi(argv[3]);
  if (argc > 5) {
    f.aa = strtoul(argv[4], NULL, 16);
    f.crc_init = strtoul(argv[5], NULL, 16);
  }
  controller_reset();
  if (!hooks_pseudo_free_arm(&f)) {
    printf("RF channel %u is an advertising channel\n", f.rf_ch);
    return 1;
  }
  const hooks_pseudo_t *ps = hooks_pseudo();
  int st = hci_cmd(OP_LE_RX_TEST_V2, rx, sizeof(rx), NULL, 0, NULL);
  if (st != 0) {
    printf("LE Receiver Test v2 failed: %d\n", st);
    hooks_pseudo_free_disarm();
    return 1;
  }
  // The tick is 10 ms here: shorter delays round to no wait at all.
  for (int i = 0; i < 100 && !ps->started; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  hooks_pseudo_free_disarm();
  uint16_t last_stat;
  uint32_t seen = hooks_free_seen(&last_stat);
  uint8_t r[4];
  size_t rn = 0;
  st = hci_cmd(OP_LE_TEST_END, NULL, 0, r, sizeof(r), &rn);
  printf("DTM receiver: %lu descriptors while armed (last stat %04x), "
         "test end status %d, %u packets\n",
         (unsigned long)seen, last_stat, st, rn >= 2 ? r[0] | (r[1] << 8) : 0);
  // lld_test leaves whitening as it likes; the pseudo sync needs ours.
  hooks_whitening_set(f.whiten);
  if (!ps->started || ps->start_status != 0) {
    printf("pseudo sync %s (no DTM packet heard in 1 s?)\n",
           ps->started ? "failed to start" : "never started");
    hooks_whitening_set(true);
    return 1;
  }
  printf("pseudo sync on act %u from a DTM packet: AA %08lx CRCInit %06lx, "
         "RF %u, whitening %s\n",
         ps->act_id, (unsigned long)ps->aa, (unsigned long)ps->crc_init,
         f.rf_ch, f.whiten ? "on" : "off");
  uint32_t prev_good = 0, prev_bad = 0;
  for (int s = 0; s < secs && ps->active; s++) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    uint32_t g = ps->good, b = ps->bad;
    printf("t=%lld ms  pseudo good %lu bad %lu\n",
           (long long)(esp_timer_get_time() / 1000),
           (unsigned long)(g - prev_good), (unsigned long)(b - prev_bad));
    prev_good = g;
    prev_bad = b;
  }
  if (ps->stopped) {
    printf("pseudo sync stopped by the controller (sync timeout)\n");
  }
  hooks_pseudo_stop();
  vTaskDelay(pdMS_TO_TICKS(100));
  hooks_whitening_set(true);
  printf("pseudo total good %lu bad %lu; last packets:\n",
         (unsigned long)ps->good, (unsigned long)ps->bad);
  print_pkts();
  return 0;
}

// Reads 32-bit words: BLE core registers (0x60031000...) and the like.
static int cmd_peek(int argc, char **argv) {
  if (argc < 2) {
    printf("usage: peek <addr hex> [words]\n");
    return 1;
  }
  uint32_t a = strtoul(argv[1], NULL, 16) & ~3u;
  int n = argc > 2 ? atoi(argv[2]) : 1;
  for (int i = 0; i < n; i++, a += 4) {
    if (i % 4 == 0) {
      printf("%s%08lx:", i ? "\n" : "", (unsigned long)a);
    }
    printf(" %08lx", (unsigned long)*(volatile uint32_t *)a);
  }
  printf("\n");
  return 0;
}

static int cmd_acad(int argc, char **argv) {
  const hooks_acad_t *a = hooks_acad();
  printf("ACAD seen %lu times, last %u bytes: ", (unsigned long)a->count,
         a->len);
  print_hex(a->data, a->len);
  printf("\n");
  return 0;
}

static int cmd_cs(int argc, char **argv) {
  hooks_dump_dtm_cs();
  return 0;
}

// ---- setup ----------------------------------------------------------------

static void controller_start(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    // NVS belongs to the flow3r firmware; it only holds PHY calibration for
    // us, so a version clash is not worth erasing the badge's settings for.
    ESP_LOGW(TAG, "NVS unusable (%s), continuing without it",
             esp_err_to_name(err));
  }
  esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));
  ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
  ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
  if (hci_init(on_le_meta) != 0) {
    ESP_LOGE(TAG, "HCI init failed");
    return;
  }
  controller_reset();
}

static void register_cmd(const char *name, const char *help,
                         esp_console_cmd_func_t fn) {
  const esp_console_cmd_t cmd = {.command = name, .help = help, .func = fn};
  ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

void app_main(void) {
  controller_start();

  esp_console_repl_t *repl = NULL;
  esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  repl_cfg.prompt = "leaudio> ";
  repl_cfg.task_stack_size = 6144;
  esp_console_dev_usb_serial_jtag_config_t dev_cfg =
      ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(
      esp_console_new_repl_usb_serial_jtag(&dev_cfg, &repl_cfg, &repl));
  esp_console_register_help_command();
  register_cmd("info", "controller version and LE features", cmd_info);
  register_cmd("rxtest", "<rf_ch> <phy> <secs>: DTM receiver test", cmd_rxtest);
  register_cmd("scan", "<secs>: list periodic advertisers", cmd_scan);
  register_cmd("raw", "<ogf> <ocf> [hex]: send any HCI command", cmd_raw);
  register_cmd("syncinfo", "SyncInfo of the last periodic sync", cmd_syncinfo);
  register_cmd("override", "<aa> <crc> <whiten> | sync | off: rxtest AA/CRC",
               cmd_override);
  register_cmd("cs", "dump the DTM control structure", cmd_cs);
  register_cmd("pseudotest",
               "<addr> <type> <sid> <secs> [wrong|bis]: self-started sync",
               cmd_pseudotest);
  register_cmd("acad", "last ACAD seen on the stock sync", cmd_acad);
  register_cmd("peek", "<addr hex> [words]: read memory", cmd_peek);
  register_cmd("pseudodtm",
               "<rf_ch> <phy 1|2> <secs> [aa crc]: pseudo sync on DTM",
               cmd_pseudodtm);
  register_cmd("sync", "<addr> <type> <sid> <secs>: periodic sync", cmd_sync);
  ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
