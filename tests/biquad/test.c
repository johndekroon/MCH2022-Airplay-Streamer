// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * Every filter shape against the properties that define it, at each rate a
 * chain is designed for: the filter the software EQ runs has to be the one
 * that was asked for, without overshoot it was not asked for.
 */

#include "biquad.h"

#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int s_failed;
static int s_checks;

#define CHECK(cond, ...)                          \
  do {                                            \
    s_checks++;                                   \
    if (!(cond)) {                                \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
      s_failed++;                                 \
    }                                             \
  } while (0)

/* -3 dB, -4.77 dB and -6 dB exactly, the corners of the fixed alignments. */
#define HALF_POWER_DB    (-10.0 * log10(2.0))
#define THIRD_POWER_DB   (-10.0 * log10(3.0))
#define QUARTER_POWER_DB (-20.0 * log10(2.0))

/* A zero of the response, which double precision leaves near -300 dB. */
#define ZERO_DB (-120.0)

/* The rates the I2S output runs at. */
static const double rates[] = {44100.0, 48000.0};
#define RATE_COUNT ((int)(sizeof(rates) / sizeof(rates[0])))

/* ---------------- evaluation ---------------- */

/* Response of one section in the part's form, {b0, b1, b2, -a1, -a2}. */
static double complex response(const double c[5], double f, double fs) {
  const double complex z1 = cexp(-I * 2.0 * M_PI * f / fs);
  return (c[0] + c[1] * z1 + c[2] * z1 * z1) /
         (1.0 - c[3] * z1 - c[4] * z1 * z1);
}

static double mag_db(const double c[5], double f, double fs) {
  return 20.0 * log10(cabs(response(c, f, fs)));
}

static double phase_deg(const double c[5], double f, double fs) {
  return carg(response(c, f, fs)) * 180.0 / M_PI;
}

/* Top of the band every sweep covers. */
static double sweep_top(double fs) {
  return fmin(20000.0, 0.45 * fs);
}

#define SWEEP_STEP pow(2.0, 1.0 / 48.0) /* 48 points per octave */

/* Corners every shape is checked at: the bass, then the midrange and treble
 * up to 20 kHz, where the bilinear transform squeezes a response hardest
 * against Nyquist. Each check skips those its rate cannot carry. */
static const double corners[] = {20.0,    100.0,   1000.0,  2000.0,
                                 3150.0,  5000.0,  8000.0,  10000.0,
                                 12500.0, 16000.0, 18000.0, 20000.0};
#define CORNER_COUNT ((int)(sizeof(corners) / sizeof(corners[0])))

/* Whether a corner fits under a rate's Nyquist with room for its skirt. */
static bool carries(double fs, double f) {
  return f <= 0.46 * fs;
}

/* Lowest and highest point of the response over [lo, hi]. */
static void extremes(const double c[5], double fs, double lo, double hi,
                     double *min_db, double *max_db) {
  *min_db = INFINITY;
  *max_db = -INFINITY;
  for (double f = lo; f <= hi * 1.0001; f *= SWEEP_STEP) {
    const double db = mag_db(c, f, fs);
    *min_db = fmin(*min_db, db);
    *max_db = fmax(*max_db, db);
  }
}

/* Where the response crosses @p level_db between @p lo and @p hi, found by
 * bisection in log frequency. The response must be monotonic there. */
static double crossing(const double c[5], double fs, double lo, double hi,
                       double level_db) {
  const bool rising = mag_db(c, lo, fs) < mag_db(c, hi, fs);
  for (int i = 0; i < 200; i++) {
    const double mid = sqrt(lo * hi);
    if ((mag_db(c, mid, fs) < level_db) == rising) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return sqrt(lo * hi);
}

/* Top of a single peak between @p lo and @p hi, by golden-section search in
 * log frequency, which a fixed sweep would step over on a narrow band. */
static double top_db(const double c[5], double fs, double lo, double hi) {
  const double r = (sqrt(5.0) - 1.0) / 2.0;
  double a = log(lo), b = log(hi);
  for (int i = 0; i < 200; i++) {
    const double x1 = b - r * (b - a), x2 = a + r * (b - a);
    if (mag_db(c, exp(x1), fs) < mag_db(c, exp(x2), fs)) {
      a = x1;
    } else {
      b = x2;
    }
  }
  return mag_db(c, exp((a + b) / 2.0), fs);
}

/* ---------------- designing ---------------- */

static bq_t shape(int type, int sub, double freq) {
  bq_t bq;
  bq_init_bypass(&bq);
  bq.type = (uint8_t)type;
  bq.sub = (uint8_t)sub;
  bq.freq_hz = (float)freq;
  return bq;
}

static bq_t peak(double freq, double q, double gain_db) {
  bq_t bq = shape(BQ_PEAKING_Q, 0, freq);
  bq.q = (float)q;
  bq.gain_db = (float)gain_db;
  return bq;
}

static bq_t shelf(int type, double freq, double gain_db) {
  bq_t bq = shape(type, 0, freq);
  bq.gain_db = (float)gain_db;
  return bq;
}

static bq_t pass(int type, int sub, double freq, double q,
                         double ripple_db) {
  bq_t bq = shape(type, sub, freq);
  bq.q = (float)q;
  bq.ripple_db = (float)ripple_db;
  return bq;
}

static bq_t banded(int type, double freq, double bw) {
  bq_t bq = shape(type, 0, freq);
  bq.bandwidth_hz = (float)bw;
  return bq;
}

/* ---------------- shapes ---------------- */

/*
 * A peak lifts its centre by exactly the gain, leaves DC and Nyquist alone,
 * and is as wide as its Q says between the points halfway in power between
 * flat and the peak. A cut is the exact mirror of the boost: the two in
 * series are unity at every frequency, magnitude and phase.
 */
static void check_peaking(double fs) {
  const double qs[] = {0.5, 2.0, 8.0};
  const double gains[] = {3.0, 6.0, 12.0, 20.0};
  int checked = 0;
  double worst_mirror = 0.0;

  for (int fi = 0; fi < CORNER_COUNT; fi++) {
    if (!carries(fs, corners[fi])) {
      continue;
    }
    for (int qi = 0; qi < 3; qi++) {
      for (int gi = 0; gi < 4; gi++) {
        const double f0 = corners[fi], q = qs[qi], g = gains[gi];
        double boost[5], cut[5];
        bq_t bq = peak(f0, q, g);
        bq_design(&bq, fs, boost);
        bq.gain_db = (float)-g;
        bq_design(&bq, fs, cut);

        CHECK(fabs(mag_db(boost, f0, fs) - g) < 0.001,
              "peak %g Hz Q%g %+g dB at %g: centre %+.4f dB", f0, q, g, fs,
              mag_db(boost, f0, fs));
        CHECK(fabs(mag_db(boost, 0.0, fs)) < 0.001 &&
                  fabs(mag_db(boost, fs / 2.0, fs)) < 0.001,
              "peak %g Hz Q%g %+g dB at %g: DC %+.4f, Nyquist %+.4f dB", f0, q,
              g, fs, mag_db(boost, 0.0, fs), mag_db(boost, fs / 2.0, fs));

        /* The model's bandwidth, 2 atan(pi f0 / (fs Q)) in radians, which
         * is f0 / Q until the centre nears Nyquist. */
        const double lin = pow(10.0, g / 20.0);
        const double edge_db = 10.0 * log10((1.0 + lin * lin) / 2.0);
        const double lower = crossing(boost, fs, 1e-3, f0, edge_db);
        const double upper = crossing(boost, fs, f0, fs / 2.0, edge_db);
        const double want = fs * atan(M_PI * f0 / (fs * q)) / M_PI;
        CHECK(fabs((upper - lower) / want - 1.0) < 1e-4,
              "peak %g Hz Q%g %+g dB at %g: %.2f Hz wide, model says %.2f", f0,
              q, g, fs, upper - lower, want);
        if (f0 <= fs / 40.0) {
          CHECK(fabs((upper - lower) * q / f0 - 1.0) < 0.01,
                "peak %g Hz Q%g at %g: %.2f Hz wide, f0/Q is %.2f", f0, q, fs,
                upper - lower, f0 / q);
        }

        for (double f = 10.0; f <= sweep_top(fs); f *= SWEEP_STEP) {
          const double complex both =
              response(boost, f, fs) * response(cut, f, fs);
          worst_mirror = fmax(worst_mirror, cabs(both - 1.0));
        }
        checked++;
      }
    }
  }
  /* A 20 Hz corner at 96 kHz puts the poles within 1e-3 of the unit circle,
   * which costs double precision a few digits. */
  CHECK(worst_mirror < 1e-8, "peak at %g: boost x cut strays %.3g from unity",
        fs, worst_mirror);

  /* The bandwidth form is the Q form with Q = f0 / bandwidth. */
  double by_q[5], by_bw[5];
  bq_t bq = peak(1000.0, 4.0, 6.0);
  bq_design(&bq, fs, by_q);
  bq = banded(BQ_PEAKING_BW, 1000.0, 250.0);
  bq.gain_db = 6.0f;
  bq_design(&bq, fs, by_bw);
  double diff = 0.0;
  for (int i = 0; i < 5; i++) {
    diff = fmax(diff, fabs(by_q[i] - by_bw[i]));
  }
  CHECK(diff < 1e-12, "peak at %g: 250 Hz bandwidth differs from Q4 by %.3g",
        fs, diff);

  printf("  peaking: %d designs, boost x cut within %.1g of unity\n", checked,
         worst_mirror);
}

/* Gain a PPC3 shelf has at its corner: halfway in dB up to 6 dB, and 3 dB
 * short of the plateau beyond. */
static double shelf_corner_db(double g) {
  if (fabs(g) <= 6.0) {
    return g / 2.0;
  }
  return g > 0.0 ? g + HALF_POWER_DB : g - HALF_POWER_DB;
}

/*
 * A shelf reaches its gain at one end and unity at the other, passes its
 * corner at the level above, and never goes outside the two.
 */
static void check_shelves(double fs) {
  const double gains[] = {-20.0, -15.0, -10.0, -6.0, -3.0,
                          3.0,   6.0,   10.0,  15.0, 20.0};
  double worst_overshoot = 0.0;
  int checked = 0;

  for (int t = 0; t < 2; t++) {
    const int type = t ? BQ_TREBLE_SHELF : BQ_BASS_SHELF;
    const char *name = t ? "treble shelf" : "bass shelf";
    for (int fi = 0; fi < CORNER_COUNT; fi++) {
      if (!carries(fs, corners[fi])) {
        continue;
      }
      for (int gi = 0; gi < 10; gi++) {
        const double f0 = corners[fi], g = gains[gi];
        double c[5];
        const bq_t bq = shelf(type, f0, g);
        bq_design(&bq, fs, c);

        const double low = mag_db(c, 0.0, fs);
        const double high = mag_db(c, fs / 2.0, fs);
        CHECK(fabs((t ? high : low) - g) < 0.001 &&
                  fabs(t ? low : high) < 0.001,
              "%s %g Hz %+g dB at %g: DC %+.4f, Nyquist %+.4f dB", name, f0, g,
              fs, low, high);
        CHECK(fabs(mag_db(c, f0, fs) - shelf_corner_db(g)) < 0.005,
              "%s %g Hz %+g dB at %g: corner %+.4f dB, expected %+.4f", name,
              f0, g, fs, mag_db(c, f0, fs), shelf_corner_db(g));

        double lo_db, hi_db;
        extremes(c, fs, 1.0, fs / 2.0, &lo_db, &hi_db);
        const double over = fmax(hi_db - fmax(g, 0.0), fmin(g, 0.0) - lo_db);
        worst_overshoot = fmax(worst_overshoot, over);
        CHECK(over < 0.001, "%s %g Hz %+g dB at %g: overshoots by %.4f dB",
              name, f0, g, fs, over);
        checked++;
      }
    }
  }
  printf("  shelves: %d designs, worst overshoot %+.4f dB\n", checked,
         worst_overshoot);
}

/*
 * Low and high pass: unity in the passband, a zero at the far end, the
 * alignment's level and phase at the corner, and no peaking for the
 * alignments that should have none. Chebyshev ripples between unity and
 * the ripple depth. An LR2 pair with the high pass inverted is all-pass,
 * which is what makes it a crossover; a first-order pair adds to exactly one.
 */
static void check_passes(double fs) {
  int checked = 0;

  for (int fi = 0; fi < CORNER_COUNT; fi++) {
    if (!carries(fs, corners[fi])) {
      continue;
    }
    const double f0 = corners[fi];
    const double lo_band = f0 / 1000.0;

    struct {
      int sub;
      double q, ripple, corner_db, corner_deg;
      bool flat; /* no peaking anywhere */
    } cases[] = {
        {BQ_SUB_BUTTERWORTH_1, 0, 0, HALF_POWER_DB, 45, true},
        {BQ_SUB_BUTTERWORTH_2, 0, 0, HALF_POWER_DB, 90, true},
        {BQ_SUB_BESSEL_2, 0, 0, THIRD_POWER_DB, 90, true},
        {BQ_SUB_LINKWITZ_RILEY_2, 0, 0, QUARTER_POWER_DB, 90, true},
        {BQ_SUB_VARIABLE_Q_2, 0.5, 0, 20.0 * log10(0.5), 90, true},
        {BQ_SUB_VARIABLE_Q_2, M_SQRT1_2, 0, HALF_POWER_DB, 90, true},
        {BQ_SUB_VARIABLE_Q_2, 2.0, 0, 20.0 * log10(2.0), 90, false},
        {BQ_SUB_VARIABLE_Q_2, 10.0, 0, 20.0, 90, false},
        {BQ_SUB_CHEBYSHEV_2, 0, 0.5, -0.5, NAN, false},
        {BQ_SUB_CHEBYSHEV_2, 0, 1.0, -1.0, NAN, false},
        {BQ_SUB_CHEBYSHEV_2, 0, 3.0, -3.0, NAN, false},
    };
    const int n = (int)(sizeof(cases) / sizeof(cases[0]));

    for (int k = 0; k < n; k++) {
      double lp[5], hp[5];
      bq_t bq = pass(BQ_LOWPASS, cases[k].sub, f0, cases[k].q,
                             cases[k].ripple);
      bq_design(&bq, fs, lp);
      bq.type = BQ_HIGHPASS;
      bq_design(&bq, fs, hp);
      const bool cheby = cases[k].sub == BQ_SUB_CHEBYSHEV_2;
      const double pass_db = cheby ? -cases[k].ripple : 0.0;

      CHECK(fabs(mag_db(lp, 0.0, fs) - pass_db) < 0.001 &&
                mag_db(lp, fs / 2.0, fs) < ZERO_DB,
            "low pass sub %d Q%g %g Hz at %g: DC %+.4f, Nyquist %+.1f dB",
            cases[k].sub, cases[k].q, f0, fs, mag_db(lp, 0.0, fs),
            mag_db(lp, fs / 2.0, fs));
      CHECK(fabs(mag_db(hp, fs / 2.0, fs) - pass_db) < 0.001 &&
                mag_db(hp, 0.0, fs) < ZERO_DB,
            "high pass sub %d Q%g %g Hz at %g: Nyquist %+.4f, DC %+.1f dB",
            cases[k].sub, cases[k].q, f0, fs, mag_db(hp, fs / 2.0, fs),
            mag_db(hp, 0.0, fs));

      CHECK(fabs(mag_db(lp, f0, fs) - cases[k].corner_db) < 0.001 &&
                fabs(mag_db(hp, f0, fs) - cases[k].corner_db) < 0.001,
            "sub %d Q%g %g Hz at %g: corner LP %+.4f HP %+.4f, expected %+.4f",
            cases[k].sub, cases[k].q, f0, fs, mag_db(lp, f0, fs),
            mag_db(hp, f0, fs), cases[k].corner_db);
      if (!isnan(cases[k].corner_deg)) {
        CHECK(fabs(phase_deg(lp, f0, fs) + cases[k].corner_deg) < 0.01 &&
                  fabs(phase_deg(hp, f0, fs) - cases[k].corner_deg) < 0.01,
              "sub %d %g Hz at %g: corner phase LP %+.3f HP %+.3f, expected "
              "-/+%g",
              cases[k].sub, f0, fs, phase_deg(lp, f0, fs),
              phase_deg(hp, f0, fs), cases[k].corner_deg);
      }

      double lo_db, hi_db;
      if (cases[k].flat) {
        extremes(lp, fs, 1.0, fs / 2.0, &lo_db, &hi_db);
        CHECK(hi_db < 0.001, "low pass sub %d Q%g %g Hz at %g peaks %+.4f dB",
              cases[k].sub, cases[k].q, f0, fs, hi_db);
        extremes(hp, fs, 1.0, fs / 2.0, &lo_db, &hi_db);
        CHECK(hi_db < 0.001, "high pass sub %d Q%g %g Hz at %g peaks %+.4f dB",
              cases[k].sub, cases[k].q, f0, fs, hi_db);
      } else if (cheby) {
        /* The ripple band runs up to the corner on a low pass, and from it
         * on a high pass. */
        const double r = cases[k].ripple;
        /* Near Nyquist the 0 dB point is too narrow in hertz for a sweep to
         * land on, so it is searched for. */
        extremes(lp, fs, lo_band, f0, &lo_db, &hi_db);
        hi_db = fmax(hi_db, top_db(lp, fs, lo_band, f0));
        CHECK(fabs(hi_db) < 0.01 && fabs(lo_db + r) < 0.01,
              "Chebyshev %g dB low pass %g Hz at %g: passband %+.4f..%+.4f", r,
              f0, fs, lo_db, hi_db);
        extremes(hp, fs, f0, fs / 2.0, &lo_db, &hi_db);
        hi_db = fmax(hi_db, top_db(hp, fs, f0, fs / 2.0));
        CHECK(fabs(hi_db) < 0.01 && fabs(lo_db + r) < 0.01,
              "Chebyshev %g dB high pass %g Hz at %g: passband %+.4f..%+.4f", r,
              f0, fs, lo_db, hi_db);
      }

      if (cases[k].sub == BQ_SUB_LINKWITZ_RILEY_2) {
        double worst_db = 0.0, worst_deg = 0.0;
        for (double f = 1.0; f <= sweep_top(fs); f *= SWEEP_STEP) {
          const double complex l = response(lp, f, fs);
          const double complex h = response(hp, f, fs);
          worst_db = fmax(worst_db, fabs(20.0 * log10(cabs(l - h))));
          worst_deg = fmax(worst_deg, 180.0 - fabs(carg(h / l) * 180.0 / M_PI));
        }
        CHECK(worst_db < 0.001 && worst_deg < 0.001,
              "LR2 %g Hz at %g: LP - HP strays %.4f dB, pair %.4f deg off 180",
              f0, fs, worst_db, worst_deg);
      }
      if (cases[k].sub == BQ_SUB_BUTTERWORTH_1) {
        double worst = 0.0;
        for (double f = 1.0; f <= sweep_top(fs); f *= SWEEP_STEP) {
          worst = fmax(worst,
                       cabs(response(lp, f, fs) + response(hp, f, fs) - 1.0));
        }
        CHECK(worst < 1e-12, "1st order %g Hz at %g: LP + HP strays %.3g", f0,
              fs, worst);
      }
      checked += 2;
    }
  }
  printf("  low and high pass: %d designs\n", checked);
}

/*
 * Band pass: rising to unity and no further, -3 dB at the band edges. Notch:
 * a zero at the centre, -3 dB edges the bandwidth apart. Phase shift: unity
 * everywhere, half a turn at the centre. Any shape inverted is its negative.
 */
static void check_banded(double fs) {
  const double widths[] = {20.0, 50.0, 180.0};
  int checked = 0;

  for (int fi = 0; fi < CORNER_COUNT; fi++) {
    for (int wi = 0; wi < 3; wi++) {
      const double f0 = corners[fi], bw = widths[wi] * f0 / 100.0;
      /* Both edges inside the band, as the design clamps them. */
      if (!carries(fs, f0 + bw / 2.0)) {
        continue;
      }
      double c[5];

      bq_t bq = banded(BQ_BANDPASS, f0, bw);
      bq_design(&bq, fs, c);
      const double fl = f0 - bw / 2.0, fu = f0 + bw / 2.0;
      CHECK(fabs(mag_db(c, fl, fs) - HALF_POWER_DB) < 0.001 &&
                fabs(mag_db(c, fu, fs) - HALF_POWER_DB) < 0.001,
            "band pass %g Hz %g wide at %g: edges %+.4f, %+.4f dB", f0, bw, fs,
            mag_db(c, fl, fs), mag_db(c, fu, fs));
      CHECK(mag_db(c, 0.0, fs) < ZERO_DB && mag_db(c, fs / 2.0, fs) < ZERO_DB,
            "band pass %g Hz at %g: DC %+.1f, Nyquist %+.1f dB", f0, fs,
            mag_db(c, 0.0, fs), mag_db(c, fs / 2.0, fs));
      double lo_db, hi_db;
      extremes(c, fs, 1.0, fs / 2.0, &lo_db, &hi_db);
      const double top = top_db(c, fs, fl, fu);
      CHECK(fabs(top) < 0.001 && hi_db < 0.001,
            "band pass %g Hz %g wide at %g: peaks at %+.4f dB", f0, bw, fs,
            fmax(top, hi_db));

      bq = banded(BQ_NOTCH, f0, bw);
      bq_design(&bq, fs, c);
      CHECK(mag_db(c, f0, fs) < ZERO_DB, "notch %g Hz at %g: centre %+.1f dB",
            f0, fs, mag_db(c, f0, fs));
      CHECK(fabs(mag_db(c, 0.0, fs)) < 0.001 &&
                fabs(mag_db(c, fs / 2.0, fs)) < 0.001,
            "notch %g Hz at %g: DC %+.4f, Nyquist %+.4f dB", f0, fs,
            mag_db(c, 0.0, fs), mag_db(c, fs / 2.0, fs));
      const double lower = crossing(c, fs, 1e-3, f0, HALF_POWER_DB);
      const double upper = crossing(c, fs, f0, fs / 2.0, HALF_POWER_DB);
      CHECK(fabs((upper - lower) / bw - 1.0) < 1e-4,
            "notch %g Hz %g wide at %g: -3 dB points %.2f Hz apart", f0, bw, fs,
            upper - lower);

      bq = banded(BQ_PHASE_SHIFT, f0, bw);
      bq_design(&bq, fs, c);
      extremes(c, fs, 1.0, fs / 2.0, &lo_db, &hi_db);
      CHECK(fabs(lo_db) < 1e-6 && fabs(hi_db) < 1e-6,
            "phase shift %g Hz at %g: magnitude %+.2g..%+.2g dB", f0, fs, lo_db,
            hi_db);
      CHECK(fabs(fabs(phase_deg(c, f0, fs)) - 180.0) < 0.001,
            "phase shift %g Hz at %g: %+.3f deg at the centre", f0, fs,
            phase_deg(c, f0, fs));
      checked += 3;
    }
  }

  /* Inverting negates the whole response, a bypassed slot included. */
  const bq_t shapes[] = {
      peak(1000.0, 2.0, 6.0),
      shelf(BQ_BASS_SHELF, 80.0, 10.0),
      pass(BQ_HIGHPASS, BQ_SUB_LINKWITZ_RILEY_2, 2800, 0, 0),
      shape(BQ_BYPASS, 0, 1000.0),
  };
  for (int i = 0; i < (int)(sizeof(shapes) / sizeof(shapes[0])); i++) {
    double plain[5], flipped[5];
    bq_t bq = shapes[i];
    bq_design(&bq, fs, plain);
    bq.invert = 1;
    bq_design(&bq, fs, flipped);
    const double complex sum =
        response(plain, 1234.0, fs) + response(flipped, 1234.0, fs);
    CHECK(cabs(sum) < 1e-12 && plain[3] == flipped[3] && plain[4] == flipped[4],
          "type %d at %g: inverting does not negate the response", bq.type, fs);
  }
  printf("  band pass, notch, phase shift: %d designs\n", checked);
}

/* ---------------- against their analog namesakes ---------------- */

static const char *type_name(int type);

/*
 * The analog filters the shapes are named after, in s normalised to the
 * corner. A peak's poles sit 1/Q wide, its zeros g/Q, and a cut is the
 * mirror of the boost. A shelf is RBJ's with S = 1, normalised to its
 * midpoint. The passes are the textbook alignments; Chebyshev follows the
 * PPC3 prototype. A notch and a phase shift are the classic pair on 1/Q.
 */
static double complex analog_peak(double complex s, double bw, double g_db) {
  const double g = pow(10.0, g_db / 20.0);
  return g >= 1.0 ? (s * s + g * bw * s + 1.0) / (s * s + bw * s + 1.0)
                  : (s * s + bw * s + 1.0) / (s * s + bw / g * s + 1.0);
}

static double complex analog_shelf(double complex s, double g_db, bool treble) {
  const double a = pow(10.0, g_db / 40.0), r = sqrt(2.0 * a);
  return treble ? a * (a * s * s + r * s + 1.0) / (s * s + r * s + a)
                : a * (s * s + r * s + a) / (a * s * s + r * s + 1.0);
}

static double complex analog_pass(double complex s, int sub, double q,
                                  double ripple, bool hp) {
  if (sub == BQ_SUB_BUTTERWORTH_1) {
    return hp ? s / (s + 1.0) : 1.0 / (s + 1.0);
  }
  if (sub == BQ_SUB_CHEBYSHEV_2) {
    const double eps = sqrt(pow(10.0, ripple / 10.0) - 1.0);
    const double al = asinh(1.0 / eps) / 2.0, sh = sinh(al), ch = cosh(al);
    const double a = -M_SQRT2 * sh, b = 0.5 * (sh * sh + ch * ch);
    const double c = b / sqrt(1.0 + eps * eps);
    return hp ? (c / b) * s * s / (s * s - (a / b) * s + 1.0 / b)
              : c / (s * s - a * s + b);
  }
  const double a1 = sub == BQ_SUB_BUTTERWORTH_2      ? M_SQRT2
                    : sub == BQ_SUB_BESSEL_2         ? sqrt(3.0)
                    : sub == BQ_SUB_LINKWITZ_RILEY_2 ? 2.0
                                                             : 1.0 / q;
  return (hp ? s * s : 1.0) / (s * s + a1 * s + 1.0);
}

static double complex analog_notch(double complex s, double bw, bool allpass) {
  return (s * s + (allpass ? -bw : 0.0) * s + 1.0) / (s * s + bw * s + 1.0);
}

/* The analog frequency, relative to the corner, that the bilinear transform
 * prewarped at @p f0 maps @p f to. */
static double warped(double f, double f0, double fs) {
  return tan(M_PI * f / fs) / tan(M_PI * f0 / fs);
}

/* Midpoint, relative to the corner, of the analog shelf whose level at the
 * corner is the PPC3 corner level, by bisection in log frequency. */
static double shelf_midpoint(double g, bool treble) {
  double lo = log(1e-3), hi = log(1e3);
  const double want = shelf_corner_db(g);
  const double at_lo = 20.0 * log10(cabs(analog_shelf(I / exp(lo), g, treble)));
  const bool rising = at_lo < want;
  for (int i = 0; i < 200; i++) {
    const double mid = (lo + hi) / 2.0;
    const double v = 20.0 * log10(cabs(analog_shelf(I / exp(mid), g, treble)));
    if ((v < want) == rising) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return exp((lo + hi) / 2.0);
}

/*
 * Every shape from 1 kHz up is its analog namesake through the bilinear
 * transform prewarped at its corner: magnitude and phase, at every
 * frequency, once the frequency is warped. That is exact, so it would show
 * any slip in a model that only matters near Nyquist. Without the warping,
 * how far each sits from the analog filter in plain hertz is reported: that
 * is the treble squeeze any filter at this rate has, not an error.
 */
static void check_analog(double fs) {
  double worst_exact = 0.0, plain_peak = 0.0, plain_shelf = 0.0;
  double plain_pass = 0.0;
  const char *worst_name = "";
  double worst_f0 = 0.0;
  int n = 0;

  for (double f0 = 1000.0; f0 <= 20000.0 * 1.001 && carries(fs, f0);
       f0 *= pow(2.0, 1.0 / 6.0)) {
    bq_t designs[64];
    int count = 0;
    const double qs[] = {0.5, 1.0, 2.0, 5.0, 10.0};
    const double gains[] = {-12.0, -6.0, 6.0, 12.0};
    for (int qi = 0; qi < 5; qi++) {
      for (int gi = 0; gi < 4; gi++) {
        designs[count++] = peak(f0, qs[qi], gains[gi]);
      }
    }
    for (int gi = 0; gi < 4; gi++) {
      designs[count++] = shelf(BQ_BASS_SHELF, f0, gains[gi]);
      designs[count++] = shelf(BQ_TREBLE_SHELF, f0, gains[gi]);
    }
    for (int sub = 0; sub < BQ_SUB_COUNT; sub++) {
      designs[count++] = pass(BQ_LOWPASS, sub, f0, 2.0, 1.0);
      designs[count++] = pass(BQ_HIGHPASS, sub, f0, 2.0, 1.0);
    }
    designs[count++] = banded(BQ_NOTCH, f0, f0 / 5.0);
    designs[count++] = banded(BQ_PHASE_SHIFT, f0, f0 / 5.0);

    for (int i = 0; i < count; i++) {
      const bq_t *bq = &designs[i];
      const double fc = bq->freq_hz, w0 = 2.0 * M_PI * fc / fs;
      double c[5];
      bq_design(bq, fs, c);

      /* Each shape's analog form at a frequency relative to its corner. */
      double scale = 1.0, bw = 0.0;
      bool is_shelf = false, is_pass = false;
      if (bq->type == BQ_PEAKING_Q) {
        bw = w0 / (bq->q * sin(w0));
      } else if (bq->type == BQ_BASS_SHELF ||
                 bq->type == BQ_TREBLE_SHELF) {
        is_shelf = true;
        scale =
            shelf_midpoint(bq->gain_db, bq->type == BQ_TREBLE_SHELF);
      } else if (bq->type == BQ_NOTCH ||
                 bq->type == BQ_PHASE_SHIFT) {
        bw = 2.0 * tan(M_PI * bq->bandwidth_hz / fs) / sin(w0);
      } else {
        is_pass = true;
      }
#define ANALOG_AT(x)                                                        \
  (bq->type == BQ_PEAKING_Q ? analog_peak(I * (x), bw, bq->gain_db) \
   : is_shelf ? analog_shelf(I * (x) / scale, bq->gain_db,                  \
                             bq->type == BQ_TREBLE_SHELF)           \
   : is_pass  ? analog_pass(I * (x), bq->sub, bq->q, bq->ripple_db,         \
                            bq->type == BQ_HIGHPASS)                \
              : analog_notch(I * (x), bw, bq->type == BQ_PHASE_SHIFT))

      double exact = 0.0, plain = 0.0;
      for (double f = 20.0; f <= sweep_top(fs); f *= SWEEP_STEP) {
        const double complex d = response(c, f, fs);
        const double complex warp = ANALOG_AT(warped(f, fc, fs));
        exact = fmax(exact, cabs(d - warp) / fmax(cabs(warp), 1e-3));
        const double complex same = ANALOG_AT(f / fc);
        if (!is_pass || 20.0 * log10(cabs(same)) > -6.0) {
          plain = fmax(plain,
                       fabs(20.0 * log10(cabs(d)) - 20.0 * log10(cabs(same))));
        }
      }
#undef ANALOG_AT
      CHECK(exact < 1e-6,
            "%s sub %d %g Hz Q%g %+g dB at %g: strays %.3g from "
            "its analog form",
            type_name(bq->type), bq->sub, fc, bq->q, bq->gain_db, fs, exact);
      if (exact > worst_exact) {
        worst_exact = exact;
        worst_name = type_name(bq->type);
        worst_f0 = fc;
      }
      if (bq->type == BQ_PEAKING_Q) {
        plain_peak = fmax(plain_peak, plain);
      } else if (is_shelf) {
        plain_shelf = fmax(plain_shelf, plain);
      } else if (is_pass) {
        plain_pass = fmax(plain_pass, plain);
      }
      n++;
    }
  }
  printf("  1-20 kHz vs analog: %d designs exact to %.1g once warped (%s "
         "%.0f Hz); in plain Hz, peaks %.2f dB, shelves %.2f dB, passes "
         "%.2f dB above -6 dB\n",
         n, worst_exact, worst_name, worst_f0, plain_peak, plain_shelf,
         plain_pass);
}

static const char *type_name(int type) {
  static const char *const names[BQ_TYPE_COUNT] = {
      "bypass",       "peak",        "peak (bw)", "bass shelf",
      "treble shelf", "low pass",    "high pass", "band pass",
      "notch",        "phase shift", "custom",
  };
  return type < BQ_TYPE_COUNT ? names[type] : "?";
}

int main(void) {
  for (int r = 0; r < RATE_COUNT; r++) {
    printf("%.0f Hz\n", rates[r]);
    check_peaking(rates[r]);
    check_shelves(rates[r]);
    check_passes(rates[r]);
    check_banded(rates[r]);
    check_analog(rates[r]);
  }

  if (s_failed) {
    printf("%d of %d check(s) failed\n", s_failed, s_checks);
    return 1;
  }
  printf("All %d biquad checks passed\n", s_checks);
  return 0;
}
