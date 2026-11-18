// Test console for components/le_audio_bis on the flow3r: the Auracast sink
// without the AirPlay firmware around it. Decoded audio is not played but
// measured, so a test tone can be checked from the log:
//
//   scan                 look for broadcasts (a few seconds), then list them
//   play [id]            play the strongest broadcast, or the one with id
//   stop
//   status               sink state, BIS statistics, decoder and tone figures
//   peek <addr> [words]  read memory
//
// The exploration that led here (DTM, the single pseudo sync) is in
// archive/.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bis_sink.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "spike";

// ---- tone measurement
// ---------------------------------------------------------

// Per second of decoded audio: level, zero crossings (frequency) and the
// share of the energy at 440 Hz (Goertzel), left channel.
typedef struct {
  uint32_t rate;
  uint64_t frames;
  double sum_sq[2];
  uint32_t crossings;
  int16_t prev;
  double g_s1, g_s2; // Goertzel state
  uint32_t g_n;
  int64_t first_us, last_us;
  // the last complete second
  double rms[2];
  double freq_hz;
  double g440_ratio;
  uint32_t seconds;
} tone_t;

static tone_t s_tone;
static portMUX_TYPE s_tone_lock = portMUX_INITIALIZER_UNLOCKED;

static void on_pcm(void *ctx, const int16_t *pcm, size_t frames,
                   uint32_t rate) {
  tone_t *t = &s_tone;
  int64_t now = esp_timer_get_time();
  if (!t->first_us) {
    t->first_us = now;
  }
  t->last_us = now;
  t->rate = rate;
  double coeff = 2.0 * cos(2.0 * M_PI * 440.0 / rate);
  for (size_t i = 0; i < frames; i++) {
    int16_t l = pcm[2 * i], r = pcm[2 * i + 1];
    t->sum_sq[0] += (double)l * l;
    t->sum_sq[1] += (double)r * r;
    if ((l >= 0) != (t->prev >= 0)) {
      t->crossings++;
    }
    t->prev = l;
    double s0 = l + coeff * t->g_s1 - t->g_s2;
    t->g_s2 = t->g_s1;
    t->g_s1 = s0;
    t->g_n++;
    t->frames++;
    if (t->g_n == rate) {
      double power =
          t->g_s1 * t->g_s1 + t->g_s2 * t->g_s2 - coeff * t->g_s1 * t->g_s2;
      double total = t->sum_sq[0] * rate / 2.0;
      portENTER_CRITICAL(&s_tone_lock);
      t->rms[0] = sqrt(t->sum_sq[0] / rate);
      t->rms[1] = sqrt(t->sum_sq[1] / rate);
      t->freq_hz = t->crossings / 2.0;
      t->g440_ratio = total > 0 ? power / total : 0;
      t->seconds++;
      portEXIT_CRITICAL(&s_tone_lock);
      t->sum_sq[0] = t->sum_sq[1] = 0;
      t->crossings = 0;
      t->g_s1 = t->g_s2 = 0;
      t->g_n = 0;
    }
  }
}

static void on_state(void *ctx, bis_sink_state_t st) {
  ESP_LOGI(TAG, "sink: %s", bis_sink_state_name(st));
}

// ---- commands
// -----------------------------------------------------------------

static void addr_str(const uint8_t *a, char *out) {
  sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", a[5], a[4], a[3], a[2], a[1],
          a[0]);
}

static int cmd_scan(int argc, char **argv) {
  bis_sink_scan();
  vTaskDelay(pdMS_TO_TICKS(argc > 1 ? atoi(argv[1]) * 1000 : 4000));
  bis_sink_source_t src[16];
  int n = bis_sink_sources(src, 16);
  printf("%d broadcasts:\n", n);
  for (int i = 0; i < n; i++) {
    char a[18];
    addr_str(src[i].addr, a);
    printf("  id 0x%06lx  %s type %u sid %u  rssi %d  \"%s\"\n",
           (unsigned long)src[i].broadcast_id, a, src[i].addr_type, src[i].sid,
           src[i].rssi, src[i].name);
  }
  bis_sink_stop();
  return 0;
}

static int cmd_play(int argc, char **argv) {
  memset(&s_tone, 0, sizeof(s_tone));
  bis_sink_play(argc > 1 ? (int32_t)strtol(argv[1], NULL, 0) : -1);
  return 0;
}

static int cmd_stop(int argc, char **argv) {
  bis_sink_stop();
  return 0;
}

static int cmd_code(int argc, char **argv) {
  const char *c = argc > 1 ? argv[1] : "";
  bis_sink_set_code((const uint8_t *)c, strlen(c));
  return 0;
}

static int cmd_status(int argc, char **argv) {
  bis_sink_status_t st;
  bis_sink_status(&st);
  printf("state %s  source \"%s\" id 0x%06lx rssi %d\n",
         bis_sink_state_name(st.state), st.source.name,
         (unsigned long)st.source.broadcast_id, st.source.rssi);
  if (st.have_biginfo) {
    const biginfo_t *b = &st.biginfo;
    printf("BIG: %u BIS, ISO %u x1.25ms, NSE %u BN %u IRC %u PTO %u, "
           "sub %lu us, spacing %lu us, max PDU %u, %s, phy %u%s\n",
           b->num_bis, b->iso_interval, b->nse, b->bn, b->irc, b->pto,
           (unsigned long)b->sub_interval_us, (unsigned long)b->bis_spacing_us,
           b->max_pdu, b->framed ? "framed" : "unframed", b->phy,
           b->encrypted ? ", encrypted" : "");
  }
  for (int i = 0; i < st.base.num_bis; i++) {
    const base_bis_t *b = &st.base.bis[i];
    printf("BASE BIS %u: %lu Hz %u us %u octets, %u ch (alloc 0x%lx), %u "
           "block(s)\n",
           b->index, (unsigned long)b->sample_rate, b->frame_us, b->octets,
           b->channels, (unsigned long)b->allocation, b->blocks);
  }
  printf("last PDU header 0x%02x; mic failures %lu%s%s\n", st.last_hdr,
         (unsigned long)st.mic_failures, st.need_code ? ", needs a code" : "",
         st.bad_code ? ", bad code" : "");
  printf("decoded %lu SDUs, concealed %lu; decode avg %lu us max %lu us; "
         "restarts %lu resyncs %lu\n",
         (unsigned long)st.sdus, (unsigned long)st.lost,
         (unsigned long)st.decode_us_avg, (unsigned long)st.decode_us_max,
         (unsigned long)st.restarts, (unsigned long)st.resyncs);
  const bis_ctrl_stats_t *c = &st.ctrl;
  printf("ctrl: starts %lu delivered %lu overflow %lu BIGInfos %lu chm "
         "updates %lu\n",
         (unsigned long)c->starts, (unsigned long)c->delivered,
         (unsigned long)c->overflow, (unsigned long)c->acad,
         (unsigned long)c->chm_updates);
  for (int i = 0; i < c->num_subs; i++) {
    const bis_sub_stats_t *s = &c->sub[i];
    printf("  BIS %u subevent %u (act %u) %s: good %lu bad %lu timeouts %lu "
           "dups %lu\n",
           s->bis, s->subevent, s->act, s->active ? "on" : "off",
           (unsigned long)s->good, (unsigned long)s->bad,
           (unsigned long)s->timeouts, (unsigned long)s->dups);
  }
  tone_t t;
  portENTER_CRITICAL(&s_tone_lock);
  t = s_tone;
  portEXIT_CRITICAL(&s_tone_lock);
  if (t.frames) {
    double secs = (t.last_us - t.first_us) / 1e6;
    printf("audio: %llu frames at %lu Hz over %.1f s (%.0f/s); last second: "
           "rms L %.0f R %.0f, %.1f Hz by zero crossings, %.0f%% at 440 Hz\n",
           (unsigned long long)t.frames, (unsigned long)t.rate, secs,
           secs > 0 ? t.frames / secs : 0, t.rms[0], t.rms[1], t.freq_hz,
           100 * t.g440_ratio);
  }
  return 0;
}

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

static void register_cmd(const char *name, const char *help,
                         esp_console_cmd_func_t fn) {
  const esp_console_cmd_t cmd = {.command = name, .help = help, .func = fn};
  ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

void app_main(void) {
  esp_err_t err = nvs_flash_init();
  if (err != ESP_OK) {
    // NVS belongs to the flow3r firmware; it only holds PHY calibration for
    // us, so a version clash is not worth erasing the badge's settings for.
    ESP_LOGW(TAG, "NVS unusable (%s), continuing without it",
             esp_err_to_name(err));
  }
  const bis_sink_config_t cfg = {.pcm = on_pcm, .state = on_state};
  ESP_ERROR_CHECK(bis_sink_init(&cfg));

  esp_console_repl_t *repl = NULL;
  esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  repl_cfg.prompt = "leaudio> ";
  repl_cfg.task_stack_size = 6144;
  esp_console_dev_usb_serial_jtag_config_t dev_cfg =
      ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(
      esp_console_new_repl_usb_serial_jtag(&dev_cfg, &repl_cfg, &repl));
  esp_console_register_help_command();
  register_cmd("scan", "[secs]: list broadcasts", cmd_scan);
  register_cmd("play", "[broadcast_id]: play the strongest or that one",
               cmd_play);
  register_cmd("stop", "stop playing", cmd_stop);
  register_cmd("code", "[text]: Broadcast_Code (none clears it)", cmd_code);
  register_cmd("status", "sink, BIS and audio figures", cmd_status);
  register_cmd("peek", "<addr hex> [words]: read memory", cmd_peek);
  ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
