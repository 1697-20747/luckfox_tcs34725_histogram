/* Unit tests for the parts that don't need hardware: lux/CCT, saturation,
 * normalisation and histogram binning. `make test` */
#include "hist.h"
#include "tcs34725.h"

#include <math.h>
#include <stdio.h>

static int fails;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)
#define NEAR(a, b, tol) CHECK(fabs((a) - (b)) <= (tol))

int main(void)
{
    /* DN40 by hand: C=1000 R=400 G=350 B=300, 100.8 ms, 4x.
     * IR = (400+350+300-1000)/2 = 25; R'=375 G'=325 B'=275
     * G'' = 0.136*375 + 325 - 0.444*275 = 253.9
     * CPL = 100.8*4/310 = 1.30065  -> lux = 195.21
     * CCT = 3810*275/375 + 1391 = 4185 K */
    tcs_sample s = {.c = 1000, .r = 400, .g = 350, .b = 300, .atime_ms = 100.8, .gain = 4};
    tcs_compute(&s);
    NEAR(s.ir, 25, 1e-9);
    NEAR(s.lux, 253.9 / (100.8 * 4 / 310.0), 1e-6);
    NEAR(s.cct, 3810.0 * 275 / 375 + 1391, 1e-6);
    NEAR(s.cn, 1000 / 403.2, 1e-9);
    CHECK(!s.saturated);

    /* normalised counts don't depend on the settings */
    tcs_sample s2 = {.c = 4000, .r = 1600, .g = 1400, .b = 1200, .atime_ms = 100.8, .gain = 16};
    tcs_compute(&s2);
    NEAR(s2.cn, s.cn, 1e-9);
    NEAR(s2.lux, s.lux, 1e-6);

    /* saturation: 42 cycles (100.8 ms) -> 1024*42 = 43008, ripple 75% -> 32256 */
    CHECK(tcs_saturation(100.8) == 43008 - 43008 / 4);
    CHECK(tcs_saturation(153.6) == 65535);     /* 64 cycles, >= 150 ms */
    CHECK(tcs_saturation(614.4) == 65535);
    tcs_sample sat = {.c = 40000, .r = 1, .g = 1, .b = 1, .atime_ms = 100.8, .gain = 1};
    tcs_compute(&sat);
    CHECK(sat.saturated);

    /* lux never negative (strong blue / IR scenes) */
    tcs_sample blue = {.c = 500, .r = 10, .g = 20, .b = 480, .atime_ms = 100.8, .gain = 1};
    tcs_compute(&blue);
    CHECK(blue.lux >= 0);

    CHECK(tcs_gain_index(60) == 3 && tcs_gain_index(2) == -1);

    /* histogram: 10 bins per decade from 0.01 lux */
    hist_t h;
    hist_reset(&h);
    CHECK(hist_add(&h, 0) == -1);
    CHECK(hist_add(&h, 0.005) == -1);
    CHECK(hist_add(&h, 0.01) == 0);
    CHECK(hist_add(&h, 1.0) == 20);
    CHECK(hist_add(&h, 10.0) == 30);
    CHECK(hist_add(&h, 9.99) == 29);
    CHECK(hist_add(&h, 2e6) == HIST_BINS);
    CHECK(h.n == 7 && h.under == 2 && h.over == 1);
    NEAR(hist_edge(20), 1.0, 1e-12);
    NEAR(hist_edge(HIST_BINS), 1e6, 1e-6);

    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("all tests passed\n");
    return 0;
}
