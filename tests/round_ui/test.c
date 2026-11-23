// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Renders the round UI with the real LVGL into a 240x240 framebuffer, writes
// a PNG per screen (with the panel's circle drawn in) and checks that nothing
// is drawn outside the circle the GC9A01 shows.

#include "lvgl.h"
#include "round_ui.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define W ROUND_UI_SIZE
#define H ROUND_UI_SIZE

static uint16_t s_fb[W * H];
static uint8_t s_draw_buf[W * H * 2];
static lv_display_t *s_disp;
static const char *s_out_dir;
static int s_failures;

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px) {
  const uint16_t *src = (const uint16_t *)px;
  int32_t w = lv_area_get_width(area);
  for (int32_t y = area->y1; y <= area->y2; y++) {
    memcpy(&s_fb[y * W + area->x1], &src[(y - area->y1) * w],
           (size_t)w * 2);
  }
  lv_display_flush_ready(disp);
}

// ---------------------------------------------------------------------------
// PNG output
// ---------------------------------------------------------------------------

static void put_chunk(FILE *f, const char *type, const uint8_t *data,
                      uint32_t len) {
  uint8_t be[4] = {len >> 24, len >> 16, len >> 8, len};
  fwrite(be, 1, 4, f);
  fwrite(type, 1, 4, f);
  if (len) {
    fwrite(data, 1, len, f);
  }
  uLong crc = crc32(0, (const Bytef *)type, 4);
  if (len) {
    crc = crc32(crc, data, len);
  }
  uint8_t c[4] = {crc >> 24, crc >> 16, crc >> 8, crc};
  fwrite(c, 1, 4, f);
}

static double dist_from_center(int x, int y) {
  double dx = x + 0.5 - W / 2.0;
  double dy = y + 0.5 - H / 2.0;
  return sqrt(dx * dx + dy * dy);
}

static void write_png(const char *name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.png", s_out_dir, name);
  size_t raw_len = (size_t)H * (1 + W * 3);
  uint8_t *raw = malloc(raw_len);
  for (int y = 0; y < H; y++) {
    uint8_t *row = raw + (size_t)y * (1 + W * 3);
    row[0] = 0; // no filter
    for (int x = 0; x < W; x++) {
      uint16_t p = s_fb[y * W + x];
      uint8_t r = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
      uint8_t g = (uint8_t)(((p >> 5) & 0x3F) * 255 / 63);
      uint8_t b = (uint8_t)((p & 0x1F) * 255 / 31);
      // Outside the panel's circle: draw the badge's bezel.
      if (dist_from_center(x, y) > W / 2.0) {
        r = 0xE8;
        g = 0x6A;
        b = 0xA8;
      }
      row[1 + x * 3] = r;
      row[2 + x * 3] = g;
      row[3 + x * 3] = b;
    }
  }
  uLongf z_len = compressBound(raw_len);
  uint8_t *z = malloc(z_len);
  assert(compress2(z, &z_len, raw, raw_len, 9) == Z_OK);

  FILE *f = fopen(path, "wb");
  assert(f != NULL);
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  fwrite(sig, 1, 8, f);
  uint8_t ihdr[13] = {0, 0, 0, W, 0, 0, 0, H, 8, 2, 0, 0, 0};
  put_chunk(f, "IHDR", ihdr, 13);
  put_chunk(f, "IDAT", z, (uint32_t)z_len);
  put_chunk(f, "IEND", NULL, 0);
  fclose(f);
  free(raw);
  free(z);
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

// Everything drawn must stay inside the visible circle.
static void check_inside_circle(const char *name) {
  int outside = 0;
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      if (s_fb[y * W + x] != 0 && dist_from_center(x, y) > W / 2.0 - 0.5) {
        outside++;
      }
    }
  }
  if (outside) {
    fprintf(stderr, "  FAIL %s: %d pixels outside the circle\n", name,
            outside);
    s_failures++;
  }
}

static int lit_pixels(void) {
  int lit = 0;
  for (int i = 0; i < W * H; i++) {
    lit += s_fb[i] != 0;
  }
  return lit;
}

static uint32_t s_now;

static void render(const char *name) {
  lv_tick_inc(10);
  s_now += 10;
  lv_obj_invalidate(lv_screen_active());
  lv_refr_now(s_disp);
  check_inside_circle(name);
  assert(lit_pixels() > 200); // something was drawn
  write_png(name);
  printf("  %s\n", name);
}

static round_ui_state_t base_state(void) {
  round_ui_state_t st;
  memset(&st, 0, sizeof(st));
  snprintf(st.device_name, sizeof(st.device_name), "flow3r");
  snprintf(st.ap_ssid, sizeof(st.ap_ssid), "flow3r-AirPlay");
  snprintf(st.wifi_ssid, sizeof(st.wifi_ssid), "Thuisnetwerk");
  snprintf(st.ip, sizeof(st.ip), "192.168.1.42");
  st.rssi = -58;
  st.volume_percent = 45;
  st.has_battery = true;
  st.battery_percent = 76;
  st.version = "1.4.0-flow3r";
  return st;
}

static void now_playing(round_ui_state_t *st, const char *title,
                        const char *artist, const char *album) {
  st->mode = ROUND_UI_NOW_PLAYING;
  st->playing = true;
  snprintf(st->title, sizeof(st->title), "%s", title);
  snprintf(st->artist, sizeof(st->artist), "%s", artist);
  snprintf(st->album, sizeof(st->album), "%s", album);
  st->duration_s = 245;
  st->position_s = 83;
}

static void test_pure_helpers(void) {
  char buf[16];
  round_ui_format_time(0, buf, sizeof(buf));
  assert(strcmp(buf, "0:00") == 0);
  round_ui_format_time(83, buf, sizeof(buf));
  assert(strcmp(buf, "1:23") == 0);
  round_ui_format_time(3725, buf, sizeof(buf));
  assert(strcmp(buf, "1:02:05") == 0);

  // The chord is widest through the centre and shrinks towards the edge.
  assert(round_ui_chord_width(110, 20) > round_ui_chord_width(40, 20));
  assert(round_ui_chord_width(110, 20) <= W - 2 * 6);
  assert(round_ui_chord_width(0, 10) == 0);
  for (int32_t y = 0; y < H - 20; y++) {
    int32_t w = round_ui_chord_width(y, 20);
    // Both top corners of the line box are inside the circle.
    if (w > 0) {
      double dx = w / 2.0;
      double dy1 = H / 2.0 - y;
      double dy2 = y + 20 - H / 2.0;
      assert(sqrt(dx * dx + dy1 * dy1) <= W / 2.0);
      assert(sqrt(dx * dx + dy2 * dy2) <= W / 2.0);
    }
  }
  printf("  helpers: time format, chord widths\n");
}

static void *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  assert(f != NULL);
  fseek(f, 0, SEEK_END);
  *len = (size_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  void *data = malloc(*len);
  assert(fread(data, 1, *len, f) == *len);
  fclose(f);
  return data;
}

int main(int argc, char **argv) {
  assert(argc == 3);
  s_out_dir = argv[2];

  printf("Round UI host tests\n");
  test_pure_helpers();

  lv_init();
  s_disp = lv_display_create(W, H);
  lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_buffers(s_disp, s_draw_buf, NULL, sizeof(s_draw_buf),
                         LV_DISPLAY_RENDER_MODE_FULL);
  lv_display_set_flush_cb(s_disp, flush_cb);

  size_t ttf_len = 0;
  void *ttf = read_file(argv[1], &ttf_len);
  round_ui_fonts_t fonts;
  assert(round_ui_fonts_init(ttf, ttf_len, &fonts));

  round_ui_t *ui = round_ui_create(lv_screen_active(), &fonts);
  assert(ui != NULL);

  round_ui_state_t st = base_state();
  st.mode = ROUND_UI_SETUP;
  round_ui_update(ui, &st, s_now);
  render("01_setup");

  st = base_state();
  st.mode = ROUND_UI_CONNECTING;
  st.ap_active = true;
  round_ui_update(ui, &st, s_now);
  render("02_connecting");

  st = base_state();
  st.mode = ROUND_UI_READY;
  round_ui_update(ui, &st, s_now);
  render("03_ready");

  st = base_state();
  now_playing(&st, "Café del Mar", "Energy 52", "Café del Mar Vol. 1");
  round_ui_update(ui, &st, s_now);
  render("04_playing");

  st = base_state();
  now_playing(&st, "Hoppípolla", "Sigur Rós", "Takk...");
  st.playing = false;
  st.headphones = true;
  st.charging = true;
  round_ui_update(ui, &st, s_now);
  render("05_paused_headphones_charging");

  st = base_state();
  now_playing(&st, "Группа крови", "Кино", "Группа крови");
  st.muted = true;
  round_ui_update(ui, &st, s_now);
  render("06_muted_cyrillic");

  st = base_state();
  now_playing(&st,
              "A Very Long Song Title That Cannot Possibly Fit On The Screen",
              "Somebody With An Equally Long Artist Name", "");
  st.duration_s = 0; // a live stream: no time, no progress
  round_ui_update(ui, &st, s_now);
  render("07_long_title_stream");

  st = base_state();
  now_playing(&st, "Café del Mar", "Energy 52", "Café del Mar Vol. 1");
  round_ui_update(ui, &st, s_now);
  round_ui_show_volume(ui, 45, false, false, s_now);
  render("08_volume");

  round_ui_show_volume(ui, 0, true, false, s_now);
  render("09_volume_muted");

  // The overlay goes away by itself.
  s_now += 2000;
  round_ui_update(ui, &st, s_now);
  round_ui_toast(ui, "Skip from your phone", s_now);
  render("10_toast");

  s_now += 3000;
  round_ui_update(ui, &st, s_now);
  round_ui_toggle_info(ui, s_now);
  assert(round_ui_info_visible(ui));
  round_ui_update(ui, &st, s_now);
  render("11_info");
  round_ui_toggle_info(ui, s_now);
  assert(!round_ui_info_visible(ui));

  // The information page closes by itself too.
  round_ui_toggle_info(ui, s_now);
  s_now += 25000;
  round_ui_update(ui, &st, s_now);
  assert(!round_ui_info_visible(ui));

  // Every overlay has closed: the screen is the plain now-playing page again.
  render("12_back_to_playing");

  st = base_state();
  st.mode = ROUND_UI_READY;
  st.battery_percent = 9;
  round_ui_update(ui, &st, s_now);
  render("13_ready_battery_low");

  st = base_state();
  now_playing(&st, "Café del Mar", "Energy 52", "Café del Mar Vol. 1");
  st.headphones = true;
  st.muted = true;
  st.volume_percent = 100;
  st.battery_percent = 100;
  round_ui_update(ui, &st, s_now);
  render("14_playing_widest_footer");

  st = base_state();
  now_playing(&st, "Café del Mar", "Energy 52", "Café del Mar Vol. 1");
  st.has_battery = false;
  round_ui_update(ui, &st, s_now);
  render("15_playing_no_battery");

  if (s_failures) {
    fprintf(stderr, "Round UI host tests FAILED (%d)\n", s_failures);
    return 1;
  }
  printf("Round UI host tests passed (screenshots in %s)\n", s_out_dir);
  return 0;
}
