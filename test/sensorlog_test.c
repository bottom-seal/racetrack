/*
 * sensorlog_test: host-side test of sensorlog's race (src/targets/sensorlog): the record check
 * catches a torn copy, and a model of one cycle, with the sample written at time t after the marker,
 * gives the predicted zones: naive OK < a, CORRUPT < a+b, LOST < a+b+c, then OK; fixed OK everywhere.
 * The model runs the main thread's steps in time order (pub = fill at a, word i copied at
 * a + b*i/15, swap at a+b+c) and the interrupt thread's write between them. Plain gcc: make test-host.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "record.h"

static int failures;

static void check(int ok, const char *what, double t)
{
    if (!ok) {
        printf("FAIL: %s (t = %.2f us)\n", what, t);
        failures++;
    }
}

/* One cycle with the sample's write at t us; fixed: a write during the publish waits for the swap. */
static enum rt_result cycle(double t, double a, double b, double c, int fixed)
{
    static uint32_t buf[2][SL_WORDS];
    uint32_t first[SL_WORDS], second[SL_WORDS];
    const uint32_t s = 7;
    memset(buf, 0, sizeof buf);
    int fill = 0, pub = -1, written = 0;
    if (fixed && t >= a && t < a + b + c)
        t = a + b + c;  /* blocked on the mutex until the swap */

    /* main: pub = fill at a, copy word i at a + b*i/15, swap at a+b+c; the write goes in before
     * the first step later than t */
    for (int step = 0; step < SL_WORDS + 2; step++) {
        double when = step == 0 ? a : step <= SL_WORDS ? a + b * (step - 1) / (SL_WORDS - 1) : a + b + c;
        if (!written && t < when) {
            sl_write(buf[fill], s);
            written = 1;
        }
        if (step == 0)
            pub = fill;
        else if (step <= SL_WORDS)
            first[step - 1] = buf[pub][step - 1];
        else
            fill = !pub;
    }
    if (!written)
        sl_write(buf[fill], s);
    memcpy(second, buf[fill], sizeof second);  /* the publish after the wake */
    return sl_verdict(first, second, s);
}

static enum rt_result predicted(double t, double a, double b, double c)
{
    if (t < a)
        return RT_OK;
    if (t < a + b)
        return RT_CORRUPT;
    if (t < a + b + c)
        return RT_LOST;
    return RT_OK;
}

int main(void)
{
    uint32_t w[SL_WORDS];
    sl_write(w, 42);
    check(sl_classify(w, 42) == SL_SAMPLE, "intact record", 0);
    check(sl_classify(w, 41) == SL_TORN, "another cycle's sample", 0);
    for (int i = 0; i < SL_WORDS - 1; i++) {  /* new from word i + 1 on, old (zero) before */
        uint32_t torn[SL_WORDS] = { 0 };
        memcpy(torn + i + 1, w + i + 1, sizeof(uint32_t) * (size_t)(SL_WORDS - 1 - i));
        check(sl_classify(torn, 42) == SL_TORN, "copy torn after a word", i);
    }
    memset(w, 0, sizeof w);
    check(sl_classify(w, 42) == SL_EMPTY, "empty record", 0);

    const double a = 5, b = 10, c = 5;  /* sensorlog's defaults */
    int zones[RT_RESULTS] = { 0 };
    for (double t = 0; t < 30; t += 0.05) {
        enum rt_result naive = cycle(t, a, b, c, 0);
        check(naive == predicted(t, a, b, c), "naive outcome as predicted", t);
        check(cycle(t, a, b, c, 1) == RT_OK, "fixed is always OK", t);
        zones[naive]++;
    }
    check(zones[RT_OK] && zones[RT_CORRUPT] && zones[RT_LOST], "naive has all three zones", 0);
    printf("sensorlog_test: naive zones (0-30 us, 50 ns steps): OK %d CORRUPT %d LOST %d; %s\n", zones[RT_OK],
           zones[RT_CORRUPT], zones[RT_LOST], failures ? "FAILED" : "all passed");
    return failures != 0;
}
