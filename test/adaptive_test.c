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

/* Time model of one shot on the Pi, per class (ms): OK ~ the cluster's cycle plus host overhead;
 * LOST = the cluster's wake timeout (20 ms default, 1 ms with -W 1000); CRASH = crash detection plus
 * respawn and reconnect (restart measured 5-11 ms, avg 9.4 ms). */
struct timed {
    const struct race *race;
    const double *cost_ms;
    double ms;
};

static int timed_shot(void *arg, long long d)
{
    struct timed *t = arg;
    int c = simulated_shot((void *)t->race, d);
    t->ms += t->cost_ms[c];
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

/* Fisher information about mu of one shot at z = (x - mu) / sigma, times sigma^2. */
static double info(double z)
{
    double ph = 0.5 * erfc(-z / sqrt(2)), d = exp(-z * z / 2) / sqrt(2 * M_PI);
    return ph <= 0 || ph >= 1 ? 0 : d * d / (ph * (1 - ph));
}

/* The best any design can do for one edge with known sigma: placing every shot at the z with the
 * most information per ms. Left class below mu costs cl, right class cr. Prints the time and shots
 * for a standard error of se_ns. */
static void floor_edge(const char *what, double sigma, double cl, double cr, double se_ns)
{
    double best = 0, bz = 0;
    for (double z = -4; z <= 4; z += 0.01) {
        double pl = 1 - 0.5 * erfc(-z / sqrt(2));
        double per_ms = info(z) / (pl * cl + (1 - pl) * cr);
        if (per_ms > best) {
            best = per_ms;
            bz = z;
        }
    }
    double pl = 1 - 0.5 * erfc(-bz / sqrt(2));
    double ms = sigma * sigma / (se_ns * se_ns * best), shots = sigma * sigma / (se_ns * se_ns * info(bz));
    double shots0 = M_PI / 2 * sigma * sigma / (se_ns * se_ns);
    printf("  %-34s sigma %4.0f, SE %3.0f ns: best z %+.2f (left %2.0f %%): %8.0f shots %9.1f s"
           "  | all shots at the 50 %% point: %8.0f shots %9.1f s\n",
           what, sigma, se_ns, bz, 100 * pl, shots, ms / 1000, shots0, shots0 * (cl + cr) / 2 / 1000);
}

static void floors(void)
{
    printf("statistical floor per edge (known sigma, optimal placement; cost OK 0.15, LOST 1 or 20, CRASH 10 ms)\n");
    static const double sig[] = { 430, 530, 940, 1090 };
    static const double se[] = { 120, 10 };
    for (unsigned k = 0; k < 2; k++)
        for (unsigned i = 0; i < 4; i++) {
            floor_edge("LOST->CRASH (cluster -W 1000)", sig[i], 1.0, 10.0, se[k]);
            floor_edge("LOST->CRASH (20 ms wake timeout)", sig[i], 20.0, 10.0, se[k]);
            floor_edge("CRASH->OK", sig[i], 10.0, 0.15, se[k]);
        }
    printf("  with n shots at an edge the SE can't beat sigma x sqrt(pi/2) / sqrt(n): 19 shots -> 0.29 sigma\n\n");
}

/* The quick search (and, for its time, the default one) under the time model. */
static void run_quick(const struct race *race, const double *cost_ms, int seeds, int shots_per_edge, int verbose)
{
    struct ad_params p;
    ad_defaults(&p);
    p.start_ns = race->start;
    p.stop_ns = race->stop;
    p.names = names;
    p.coarse_step_ns = 3000;
    p.shots_per_edge = shots_per_edge;
    p.quick = 1;
    p.log = NULL;
    for (int c = 0; c < AD_CLASSES; c++)
        p.cost_ms[c] = cost_ms[c];

    double sq[4] = { 0 }, se_sum[4] = { 0 }, worst[4] = { 0 }, ms_sum = 0, ms_max = 0, ms_default = 0;
    long shots_sum = 0, shots_max = 0, shots_default = 0;
    int covered[4] = { 0 }, right_edges = 0;
    for (int seed = 1; seed <= seeds; seed++) {
        static struct ad_result r;
        struct timed t = { race, cost_ms, 0 };
        rng = 0x9e3779b97f4a7c15ull * (uint64_t)seed;
        ad_search_quick(&p, timed_shot, &t, &r);
        if (verbose && seed == 1)
            ad_print_summary(stdout, &p, &r);
        int ok = r.n_edges == race->n_edges;
        for (int i = 0; ok && i < r.n_edges; i++)
            ok = r.edges[i].left == race->cls[i] && r.edges[i].right == race->cls[i + 1];
        right_edges += ok;
        check(ok, "quick: edges and classes", seed);
        for (int i = 0; ok && i < r.n_edges; i++) {
            double err = fabs((double)r.edges[i].p50_ns - race->mu[i]);
            sq[i] += err * err;
            se_sum[i] += (double)r.edges[i].se_ns;
            covered[i] += err <= 2 * (double)r.edges[i].se_ns;
            if (err > worst[i])
                worst[i] = err;
        }
        ms_sum += t.ms;
        if (t.ms > ms_max)
            ms_max = t.ms;
        shots_sum += r.shots;
        if (r.shots > shots_max)
            shots_max = r.shots;

        struct ad_params pd;  /* the default search, same race and time model */
        ad_defaults(&pd);
        pd.start_ns = race->start;
        pd.stop_ns = race->stop;
        pd.log = NULL;
        pd.names = names;
        struct timed td = { race, cost_ms, 0 };
        ad_search(&pd, timed_shot, &td, &r);
        ms_default += td.ms;
        shots_default += r.shots;
    }
    printf("  quick, %d shots per edge, time model OK %.2f LOST %.1f CRASH %.1f ms: edges right in %d/%d\n",
           shots_per_edge, cost_ms[OK], cost_ms[LOST], cost_ms[CRASH], right_edges, seeds);
    for (int i = 0; i < race->n_edges; i++)
        printf("    edge %d (sigma %.0f): error rms %.0f ns, worst %.0f ns, reported SE %.0f ns on average, "
               "within 2 SE in %.0f %%\n", i + 1, race->sigma[i], sqrt(sq[i] / right_edges), worst[i],
               se_sum[i] / right_edges, 100.0 * covered[i] / right_edges);
    printf("    shots avg %ld max %ld; time avg %.0f ms max %.0f ms | default search: %ld shots, %.0f ms\n",
           shots_sum / seeds, shots_max, ms_sum / seeds, ms_max, shots_default / seeds, ms_default / seeds);
    check(right_edges >= seeds * 9 / 10, "quick: edges right in >= 90 % of the seeds", 0);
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

    /* The quick search against both measured shapes of the naive race (PIO injector): before the
     * reboot of 2026-12-15 (10-90 % widths 2.8 / 2.4 us) and after it (1.36 / 1.10 us). */
    static const struct race wide = {
        "quick, race 4: LOST < 8.64 us +-1.09, CRASH < 21.73 us +-0.94, OK (0..30 us)",
        2, { 8640, 21730 }, { 1090, 940 }, { LOST, CRASH, OK }, 0, 30000, 0, 0,
    };
    static const struct race narrow = {
        "quick, race 5: LOST < 8.05 us +-0.53, CRASH < 20.97 us +-0.43, OK (0..30 us)",
        2, { 8050, 20965 }, { 530, 430 }, { LOST, CRASH, OK }, 0, 30000, 0, 0,
    };
    static const double cost_w1000[AD_CLASSES] = { [OK] = 0.15, [LOST] = 1.0, [NOWAKE] = 1.0, [CRASH] = 10.0 };
    static const double cost_default[AD_CLASSES] = { [OK] = 0.15, [LOST] = 20.0, [NOWAKE] = 20.0, [CRASH] = 10.0 };
    floors();
    printf("%s\n", wide.title);
    run_quick(&wide, cost_w1000, 100, 18, 1);
    run_quick(&wide, cost_default, 100, 18, 0);
    run_quick(&wide, cost_w1000, 40, 100, 0);
    printf("%s\n", narrow.title);
    run_quick(&narrow, cost_w1000, 100, 18, 1);
    run_quick(&narrow, cost_default, 100, 18, 0);
    run_quick(&narrow, cost_w1000, 40, 100, 0);
    printf("\n");
    printf("%s (%d failed checks)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
