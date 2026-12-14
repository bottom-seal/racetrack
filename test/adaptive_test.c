/*
 * adaptive_test: host-side unit test of the adaptive search (src/racetrack/adaptive.c) against a
 * simulated noisy race. Plain gcc, no QNX: `make test-host`.
 *
 * The simulated race: each shot draws every edge position from a normal distribution (the jitter of
 * the real system) and walks the classes left to right, so near an edge the outcome is mixed. The
 * true 50 % point of an edge is its mean, the true 10-90 % width 2 * 1.2816 * sigma.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "adaptive.h"

enum { OK, LOST, NOWAKE, CRASH };
static const char *const names[AD_CLASSES] = { "OK", "LOST", "NOWAKE", "CRASH" };

struct race {
    const char *title;
    int n_edges;
    double mu[4], sigma[4];
    int cls[5];
    long long start, stop;
    double tol_p50_ns, tol_width;  /* allowed |p50 error|; allowed width error as a fraction (or ns if sharp) */
};

static uint64_t rng = 1;

static double uniform01(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return ((rng >> 11) + 0.5) / 9007199254740992.0;
}

static double gauss(void)
{
    return sqrt(-2.0 * log(uniform01())) * cos(2.0 * M_PI * uniform01());
}

static int simulated_shot(void *arg, long long d)
{
    const struct race *race = arg;
    int c = race->cls[0];
    for (int i = 0; i < race->n_edges; i++) {
        if ((double)d < race->mu[i] + race->sigma[i] * gauss())
            break;
        c = race->cls[i + 1];
    }
    return c;
}

static int failures;

static void check(int ok, const char *what, int seed)
{
    if (!ok) {
        printf("  FAIL (seed %d): %s\n", seed, what);
        failures++;
    }
}

/* Runs one race with several seeds; prints the worst errors and the shot counts. */
static void run(const struct race *race, int seeds, int verbose)
{
    struct ad_params p;
    ad_defaults(&p);
    p.start_ns = race->start;
    p.stop_ns = race->stop;
    p.names = names;
    p.log = NULL;

    double worst_p50[4] = { 0 }, worst_w[4] = { 0 }, sq_p50[4] = { 0 }, sum_se[4] = { 0 };
    long min_shots = -1, max_shots = 0, sum_shots = 0;
    printf("%s\n", race->title);
    for (int seed = 1; seed <= seeds; seed++) {
        struct ad_result r;
        int failures_before = failures;
        rng = 0x9e3779b97f4a7c15ull * (uint64_t)seed;
        ad_search(&p, simulated_shot, (void *)race, &r);
        if (verbose && seed == 1)
            ad_print_summary(stdout, &p, &r);
        check(r.n_edges == race->n_edges, "number of edges", seed);
        check(r.n_zones == race->n_edges + 1, "number of zones", seed);
        for (int i = 0; i < r.n_edges && i < race->n_edges; i++) {
            const struct ad_edge *e = &r.edges[i];
            double true_w = 2 * 1.2816 * race->sigma[i];
            double err = fabs(e->p50_ns - race->mu[i]);
            double werr = fabs((double)(e->p10_ns - e->p90_ns) - true_w);
            int sharp = race->sigma[i] * 2 * 1.2816 < 2 * p.resolution_ns;
            check(e->left == race->cls[i] && e->right == race->cls[i + 1], "edge classes", seed);
            check(err <= race->tol_p50_ns, "50 % point", seed);
            check(sharp ? werr <= race->tol_width : werr <= race->tol_width * true_w, "10-90 % width", seed);
            if (err > worst_p50[i])
                worst_p50[i] = err;
            sq_p50[i] += err * err;
            sum_se[i] += e->se_ns;
            if ((sharp ? werr : werr / true_w) > worst_w[i])
                worst_w[i] = sharp ? werr : werr / true_w;
        }
        check(r.shots * 5 < ad_uniform_shots(&p), "shots < uniform / 5", seed);
        if (failures > failures_before)
            ad_print_summary(stdout, &p, &r);
        sum_shots += r.shots;
        if (min_shots < 0 || r.shots < min_shots)
            min_shots = r.shots;
        if (r.shots > max_shots)
            max_shots = r.shots;
    }
    for (int i = 0; i < race->n_edges; i++) {
        int sharp = race->sigma[i] * 2 * 1.2816 < 2 * p.resolution_ns;
        printf("  edge %d %s -> %s: truth 50 %% at %.0f ns, width %.0f ns\n"
               "    over %d seeds: 50 %% point off by rms %.0f ns, worst %.0f ns (tol %.0f), reported +- %.0f ns on average;"
               " width off by worst %.0f%s (tol %.0f%s)\n",
               i + 1, names[race->cls[i]], names[race->cls[i + 1]], race->mu[i], 2 * 1.2816 * race->sigma[i], seeds,
               sqrt(sq_p50[i] / seeds), worst_p50[i], race->tol_p50_ns, sum_se[i] / seeds,
               sharp ? worst_w[i] : 100 * worst_w[i], sharp ? " ns" : " %", sharp ? race->tol_width : 100 * race->tol_width,
               sharp ? " ns" : " %");
    }
    printf("  shots per search: min %ld avg %ld max %ld; uniform sweep at %lld ns x%d: %ld (%.1fx more)\n\n",
           min_shots, sum_shots / seeds, max_shots, p.resolution_ns, p.k, ad_uniform_shots(&p),
           (double)ad_uniform_shots(&p) * seeds / sum_shots);
}

int main(void)
{
    /* Shaped like the measured naive sweep with the PIO injector. */
    static const struct race pi_like = {
        "race 1: LOST < 8.5 us +-0.7, CRASH < 22.3 us +-0.5, OK after (0..30 us)",
        2, { 8500, 22300 }, { 700, 500 }, { LOST, CRASH, OK }, 0, 30000, 400, 0.75,
    };
    /* Sharp edges, and a NOWAKE zone narrower than the coarse step (found only by bisection). */
    static const struct race hidden = {
        "race 2: sharp edges (sigma 20 ns), LOST < 6.3 us, hidden NOWAKE < 7.5 us, OK after (0..30 us)",
        2, { 6300, 7500 }, { 20, 20 }, { LOST, NOWAKE, OK }, 0, 30000, 60, 120,
    };
    /* A single edge right next to the start of the range. */
    static const struct race near_start = {
        "race 3: CRASH < 1.2 us +-0.3, OK after (0..20 us)",
        1, { 1200 }, { 300 }, { CRASH, OK }, 0, 20000, 300, 0.9,
    };
    run(&pi_like, 200, 1);
    run(&hidden, 200, 1);
    run(&near_start, 200, 0);
    printf("%s (%d failed checks)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
