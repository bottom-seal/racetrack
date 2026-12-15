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
static const char *const names[AD_CLASSES] = { "OK", "LOST", "NOWAKE", "CRASH", "CORRUPT" };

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

/* The naive race as measured on the Pi (dense sweep 4-26 us at 250 ns x10 and fine sweeps at
 * 10-20 ns, 2026-12-15): LOST -> CRASH is NOT one probit step. No crash below 7.56 us, a ~5 % tail
 * from there, a step to ~55 % CRASH at ~7.68 us (within ~100 ns), a plateau of 50-70 % CRASH up to
 * ~10.5 us, then 100 %. CRASH -> OK looks like a probit. A shot is OK with probability
 * Phi((x - ok_mu) / ok_sigma), else CRASH with probability crash_share(x), else LOST. */
struct curve {
    const char *title;
    double tail_from, tail;                /* tail: CRASH share from tail_from up to the step */
    double step, step_sigma;               /* the step to the plateau */
    double plat_lo, plat_hi, plat_end, end_sigma;   /* plateau level rising lo -> hi, then to 100 % */
    double ok_mu, ok_sigma;
};

static double cdf(double z)
{
    return 0.5 * erfc(-z / sqrt(2));
}

static double crash_share(const struct curve *k, double x)
{
    double base = x >= k->tail_from ? k->tail : 0, u = (x - k->step) / (k->plat_end - k->step);
    double level = k->plat_lo + (k->plat_hi - k->plat_lo) * (u < 0 ? 0 : u > 1 ? 1 : u);
    double f = base + (level - base) * cdf((x - k->step) / k->step_sigma);
    return f + (1 - f) * cdf((x - k->plat_end) / k->end_sigma);
}

static int curve_shot(void *arg, long long d)
{
    const struct curve *k = arg;
    if (uniform01() < cdf(((double)d - k->ok_mu) / k->ok_sigma))
        return OK;
    return uniform01() < crash_share(k, (double)d) ? CRASH : LOST;
}

/* Time model of one shot on the Pi, per class (ms): OK ~ the cluster's cycle plus host overhead;
 * LOST = the cluster's wake timeout (20 ms default, 1 ms with -W 1000); CRASH = crash detection plus
 * respawn and reconnect (restart measured 5-11 ms, avg 9.4 ms). */
struct timed {
    ad_shot_fn fn;
    void *arg;
    const double *cost_ms;
    double ms;
};

static int timed_shot(void *arg, long long d)
{
    struct timed *t = arg;
    int c = t->fn(t->arg, d);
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

/* What the quick search should report per edge: the onset (right class at 20 %) and the 50 %
 * point. p50[] holds every value a fair reading of "the 50 % point" can take (for a plateau: the
 * first crossing of 50 % and what a probit fit to a dense sweep gives); p50 +- 2 se must hold all. */
struct truth {
    int n_edges, cls[3];
    double onset[2], p50[2][2];
};

/* The quick search (and, for its time, the default one) under the time model. Checks that the
 * reported intervals (+- 2 se) hold the truth in >= 90 % of the seeds. */
static void run_quick(const char *what, ad_shot_fn fn, void *race, const struct truth *tr, const double *cost_ms,
                      int seeds, int shots_per_edge, int verbose)
{
    struct ad_params p;
    ad_defaults(&p);
    p.start_ns = 0;
    p.stop_ns = 30000;
    p.names = names;
    p.coarse_step_ns = 3000;
    p.shots_per_edge = shots_per_edge;
    p.quick = 1;
    p.log = NULL;
    for (int c = 0; c < AD_CLASSES; c++)
        p.cost_ms[c] = cost_ms[c];

    double sq[2] = { 0 }, se_sum[2] = { 0 }, on_sq[2] = { 0 }, on_se[2] = { 0 }, ms_sum = 0, ms_max = 0, cpu = 0;
    double ms_default = 0;
    long shots_sum = 0, shots_max = 0, shots_default = 0;
    int cov50[2] = { 0 }, cov_on[2] = { 0 }, plateaus[2] = { 0 }, right_edges = 0;
    for (int seed = 1; seed <= seeds; seed++) {
        static struct ad_result r;
        struct timed t = { fn, race, cost_ms, 0 };
        rng = 0x9e3779b97f4a7c15ull * (uint64_t)seed;
        ad_search_quick(&p, timed_shot, &t, &r);
        if (verbose && seed == 1)
            ad_print_summary(stdout, &p, &r);
        int ok = r.n_edges == tr->n_edges;
        for (int i = 0; ok && i < r.n_edges; i++)
            ok = r.edges[i].left == tr->cls[i] && r.edges[i].right == tr->cls[i + 1];
        right_edges += ok;
        check(ok, "quick: edges and classes", seed);
        for (int i = 0; ok && i < r.n_edges; i++) {
            const struct ad_edge *e = &r.edges[i];
            double err = (double)e->p50_ns - tr->p50[i][0], on = (double)e->onset_ns - tr->onset[i];
            sq[i] += err * err;
            se_sum[i] += (double)e->se_ns;
            on_sq[i] += on * on;
            on_se[i] += (double)e->onset_se_ns;
            cov50[i] += fabs((double)e->p50_ns - tr->p50[i][0]) <= 2 * (double)e->se_ns &&
                        fabs((double)e->p50_ns - tr->p50[i][1]) <= 2 * (double)e->se_ns;
            cov_on[i] += fabs(on) <= 2 * (double)e->onset_se_ns;
            plateaus[i] += e->plateau;
        }
        ms_sum += t.ms;
        if (t.ms > ms_max)
            ms_max = t.ms;
        cpu += r.seconds;
        shots_sum += r.shots;
        if (r.shots > shots_max)
            shots_max = r.shots;

        struct ad_params pd;  /* the default search, same race and time model */
        ad_defaults(&pd);
        pd.start_ns = 0;
        pd.stop_ns = 30000;
        pd.log = NULL;
        pd.names = names;
        struct timed td = { fn, race, cost_ms, 0 };
        ad_search(&pd, timed_shot, &td, &r);
        ms_default += td.ms;
        shots_default += r.shots;
    }
    printf("  %s, quick, %d shots per edge, time model OK %.2f LOST %.1f CRASH %.1f ms: edges right in %d/%d\n",
           what, shots_per_edge, cost_ms[OK], cost_ms[LOST], cost_ms[CRASH], right_edges, seeds);
    int n = right_edges ? right_edges : 1;
    for (int i = 0; i < tr->n_edges; i++) {
        printf("    edge %d %s -> %s: 50 %% truth %.0f", i + 1, names[tr->cls[i]], names[tr->cls[i + 1]], tr->p50[i][0]);
        if (tr->p50[i][1] != tr->p50[i][0])
            printf(" and %.0f (probit fit)", tr->p50[i][1]);
        printf(": error rms %.0f ns, reported SE %.0f on average, interval holds the truth in %.0f %%; plateau flagged"
               " in %.0f %%\n", sqrt(sq[i] / n), se_sum[i] / n, 100.0 * cov50[i] / n, 100.0 * plateaus[i] / n);
        printf("      onset truth %.0f: error rms %.0f ns, reported SE %.0f on average, within 2 SE in %.0f %%\n",
               tr->onset[i], sqrt(on_sq[i] / n), on_se[i] / n, 100.0 * cov_on[i] / n);
        check(cov50[i] * 10 >= right_edges * 9, "quick: 50 % interval holds the truth in >= 90 % of the seeds", 0);
        check(cov_on[i] * 10 >= right_edges * 9, "quick: onset within 2 SE in >= 90 % of the seeds", 0);
    }
    printf("    shots avg %ld max %ld; time avg %.0f ms max %.0f ms, search CPU (host) %.1f ms avg | default search:"
           " %ld shots, %.0f ms\n", shots_sum / seeds, shots_max, ms_sum / seeds, ms_max, 1000 * cpu / seeds,
           shots_default / seeds, ms_default / seeds);
    check(right_edges >= seeds * 9 / 10, "quick: edges right in >= 90 % of the seeds", 0);
}

/* One quick search's footprint: the delays shot, in order, folded into a hash. */
struct recorded {
    struct timed t;
    uint64_t hash;
    long n;
};

static int recorded_shot(void *arg, long long d)
{
    struct recorded *rec = arg;
    rec->hash = (rec->hash ^ (uint64_t)d) * 0x100000001b3ull;
    rec->n++;
    return timed_shot(&rec->t, d);
}

/* racetrack -O threads (two threads in update()) against one thread: every shot and every reported
 * number must be the same, bit for bit (the same halves, added the same way). */
static void threads_identical(const char *what, ad_shot_fn fn, void *race, const double *cost_ms, int seeds)
{
    int same = 0;
    for (int seed = 1; seed <= seeds; seed++) {
        static struct ad_result r[2];
        struct recorded rec[2];
        for (int one = 0; one < 2; one++) {
            struct ad_params p;
            ad_defaults(&p);
            p.start_ns = 0;
            p.stop_ns = 30000;
            p.names = names;
            p.coarse_step_ns = 3000;
            p.quick = 1;
            p.one_thread = one;
            p.log = NULL;
            for (int c = 0; c < AD_CLASSES; c++)
                p.cost_ms[c] = cost_ms[c];
            rec[one] = (struct recorded){ { fn, race, cost_ms, 0 }, 0xcbf29ce484222325ull, 0 };
            rng = 0x9e3779b97f4a7c15ull * (uint64_t)seed;
            ad_search_quick(&p, recorded_shot, &rec[one], &r[one]);
        }
        int ok = rec[0].hash == rec[1].hash && rec[0].n == rec[1].n && r[0].n_edges == r[1].n_edges &&
                 r[0].n_zones == r[1].n_zones && r[0].shots == r[1].shots;
        for (int i = 0; ok && i < r[0].n_edges; i++) {  /* field by field: struct padding is not compared */
            const struct ad_edge *a = &r[0].edges[i], *b = &r[1].edges[i];
            ok = a->left == b->left && a->right == b->right && a->lo_ns == b->lo_ns && a->hi_ns == b->hi_ns &&
                 a->p90_ns == b->p90_ns && a->p50_ns == b->p50_ns && a->p10_ns == b->p10_ns && a->se_ns == b->se_ns &&
                 a->grid_step_ns == b->grid_step_ns && a->sharp == b->sharp && a->clipped == b->clipped &&
                 a->onset_ns == b->onset_ns && a->onset_se_ns == b->onset_se_ns && a->plateau_p == b->plateau_p &&
                 a->plateau == b->plateau && a->plateau_pct == b->plateau_pct &&
                 a->plateau_from_ns == b->plateau_from_ns && a->plateau_to_ns == b->plateau_to_ns;
        }
        for (int i = 0; ok && i < r[0].n_zones; i++)
            ok = r[0].zones[i].cls == r[1].zones[i].cls && r[0].zones[i].from_ns == r[1].zones[i].from_ns &&
                 r[0].zones[i].to_ns == r[1].zones[i].to_ns;
        check(ok, "quick: threads on and off give the same shots and results", seed);
        same += ok;
    }
    printf("  %s: update() on 2 threads vs 1: identical shots and results in %d/%d seeds\n", what, same, seeds);
}

static struct truth probit_truth(const struct race *race)
{
    struct truth t = { race->n_edges, { race->cls[0], race->cls[1], race->cls[2] }, { 0 }, { { 0 } } };
    for (int i = 0; i < race->n_edges; i++) {
        t.onset[i] = race->mu[i] - 0.8416 * race->sigma[i];
        t.p50[i][0] = t.p50[i][1] = race->mu[i];
    }
    return t;
}

/* First delay where f(x) = q (f non-decreasing), by bisection. */
static double solve(const struct curve *k, double (*f)(const struct curve *, double), double q, double lo, double hi)
{
    for (int it = 0; it < 60; it++) {
        double m = (lo + hi) / 2;
        if (f(k, m) < q)
            lo = m;
        else
            hi = m;
    }
    return (lo + hi) / 2;
}

static double ok_share(const struct curve *k, double x)
{
    return cdf((x - k->ok_mu) / k->ok_sigma);
}

/* The 50 % point a probit fit gives for LOST -> CRASH over an endless dense sweep 4-21.5 us at
 * 250 ns, as tools/compare-borders.py fits it (LOST and CRASH shots only). */
static double probit_fit(const struct curve *k)
{
    double best = -1e300, bmu = 0, lo = 4000, hi = 16000;
    for (int pass = 0; pass < 3; pass++) {
        double step = (hi - lo) / 120, nlo = lo, nhi = hi;
        for (double mu = lo; mu <= hi; mu += step)
            for (int j = 0; j <= 80; j++) {
                double s = 20 * pow(4000 / 20.0, j / 80.0), ll = 0;
                for (double x = 4000; x <= 21500; x += 250) {
                    double n = 1 - ok_share(k, x), fr = crash_share(k, x), pr = cdf((x - mu) / s);
                    pr = fmin(fmax(pr, 1e-12), 1 - 1e-12);
                    ll += n * ((1 - fr) * log(1 - pr) + fr * log(pr));
                }
                if (ll > best) {
                    best = ll;
                    bmu = mu;
                    nlo = mu - 2 * step;
                    nhi = mu + 2 * step;
                }
            }
        lo = nlo;
        hi = nhi;
    }
    return bmu;
}

static struct truth curve_truth(const struct curve *k)
{
    struct truth t = { 2, { LOST, CRASH, OK }, { 0 }, { { 0 } } };
    t.onset[0] = solve(k, crash_share, 0.2, 0, 30000);
    t.p50[0][0] = solve(k, crash_share, 0.5, 0, 30000);
    t.p50[0][1] = probit_fit(k);
    t.onset[1] = k->ok_mu - 0.8416 * k->ok_sigma;
    t.p50[1][0] = t.p50[1][1] = k->ok_mu;
    return t;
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

    /* The quick search against both measured probit shapes of the naive race (PIO injector): before
     * the reboot of 2026-12-15 (10-90 % widths 2.8 / 2.4 us) and after it (1.36 / 1.10 us). */
    static const struct race wide = {
        "quick, race 4: LOST < 8.64 us +-1.09, CRASH < 21.73 us +-0.94, OK (0..30 us)",
        2, { 8640, 21730 }, { 1090, 940 }, { LOST, CRASH, OK }, 0, 30000, 0, 0,
    };
    static const struct race narrow = {
        "quick, race 5: LOST < 8.05 us +-0.53, CRASH < 20.97 us +-0.43, OK (0..30 us)",
        2, { 8050, 20965 }, { 530, 430 }, { LOST, CRASH, OK }, 0, 30000, 0, 0,
    };
    /* The measured non-probit shape (see struct curve), and a variant with a lower plateau. */
    static const struct curve measured = {
        "quick, race 6 (as measured 2026-12-15): CRASH 5 % from 7.56 us, step to 55 % at 7.68 +-0.05, "
        "plateau 55-70 % to 10.5 us, then 100 %; OK from 21.7 us +-0.55",
        7560, 0.05, 7680, 50, 0.55, 0.70, 10500, 100, 21700, 550,
    };
    static const struct curve low = {
        "quick, race 7: as race 6 with a plateau of 40-55 % CRASH",
        7560, 0.05, 7680, 50, 0.40, 0.55, 10500, 100, 21700, 550,
    };
    static const double cost_w1000[AD_CLASSES] = { [OK] = 0.15, [LOST] = 1.0, [NOWAKE] = 1.0, [CRASH] = 10.0 };
    static const double cost_default[AD_CLASSES] = { [OK] = 0.15, [LOST] = 20.0, [NOWAKE] = 20.0, [CRASH] = 10.0 };
    floors();
    const struct race *probit_races[] = { &wide, &narrow };
    for (int i = 0; i < 2; i++) {
        struct truth t = probit_truth(probit_races[i]);
        printf("%s\n", probit_races[i]->title);
        run_quick("w1000", simulated_shot, (void *)probit_races[i], &t, cost_w1000, 200, 18, i == 0);
        run_quick("20 ms LOST", simulated_shot, (void *)probit_races[i], &t, cost_default, 100, 18, 0);
    }
    const struct curve *curves[] = { &measured, &low };
    for (int i = 0; i < 2; i++) {
        struct truth t = curve_truth(curves[i]);
        printf("%s\n  truth: LOST -> CRASH onset (20 %%) %.0f ns, first 50 %% %.0f ns, probit fit of a dense sweep %.0f ns\n",
               curves[i]->title, t.onset[0], t.p50[0][0], t.p50[0][1]);
        run_quick("w1000", curve_shot, (void *)curves[i], &t, cost_w1000, 200, 18, 1);
        run_quick("20 ms LOST", curve_shot, (void *)curves[i], &t, cost_default, 100, 18, 0);
        if (i == 0) {  /* what more shots buy (racetrack -A -Q -r 30, -r 50) */
            run_quick("w1000", curve_shot, (void *)curves[i], &t, cost_w1000, 100, 30, 0);
            run_quick("w1000", curve_shot, (void *)curves[i], &t, cost_w1000, 100, 50, 0);
        }
    }
    printf("racetrack -O threads (the maths thread) on vs off\n");
    threads_identical("race 4, w1000", simulated_shot, (void *)&wide, cost_w1000, 50);
    threads_identical("race 5, 20 ms LOST", simulated_shot, (void *)&narrow, cost_default, 50);
    threads_identical("race 6, w1000", curve_shot, (void *)&measured, cost_w1000, 50);
    threads_identical("race 7, w1000", curve_shot, (void *)&low, cost_w1000, 50);
    printf("\n");
    printf("%s (%d failed checks)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
