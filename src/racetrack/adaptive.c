/*
 * adaptive.c: the adaptive race hunter. Finds the zones of a race (e.g. LOST, CRASH, OK over the
 * wake delay) with far fewer shots than a uniform sweep, by spending them only near the edges.
 *
 * Algorithm
 *   1. Coarse pass: coarse_shots shots at start, start + coarse_step, ..., stop. Each point gets the
 *      class most of its shots had (NOWAKE is a class of its own).
 *   2. Bisection: for each pair of neighbouring coarse points with different classes A | B, probe
 *      the middle with k shots and keep the half whose ends still differ, until the bracket is
 *      resolution_ns wide. The outcome is noisy near the edge, so "the middle is A" means "most of
 *      its k shots were A": the bisection converges on the delay where A is seen 50 % of the time.
 *      A third class C in the middle means a zone the coarse pass stepped over: then both A | C and
 *      C | B are bisected.
 *   3. Transition band: band_points delays spread over +-coarse_step around the bracket, k shots
 *      each, then up to band_shots where the outcome changes (mixed points and their neighbours).
 *      p = A / (A + B) per point (other classes left out), made non-increasing (pool adjacent
 *      violators). The edge (50 % point) is the area under p (Spearman-Kaerber), or where p
 *      crosses 50 % if the grid does not hold the whole band; its width is the distance between
 *      the 90 % and 10 % crossings. If fewer than 2 points are mixed the edge is sharper than the
 *      grid: one more grid around the bracket, spaced at the resolution.
 *   Zones run from one edge's 50 % point to the next. Every delay is a multiple of quantum_ns.
 *   Shots, defaults, range 0..30 us: coarse 16 x 3, bisection ~6 x 5 and band ~100-200 per edge,
 *   about 350 for two edges, against 601 x 5 = 3005 for a uniform sweep at 50 ns.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adaptive.h"

struct search {
    const struct ad_params *p;
    ad_shot_fn shot;
    void *arg;
    struct ad_result *r;
};

void ad_defaults(struct ad_params *p)
{
    p->coarse_step_ns = 2000;
    p->coarse_shots = 3;
    p->resolution_ns = 50;
    p->quantum_ns = 5;
    p->k = 5;
    p->band_points = 9;
    p->band_shots = 20;
    p->shots_per_edge = 18;
    p->se_target_ns = 0;
    for (int c = 0; c < AD_CLASSES; c++)
        p->cost_ms[c] = 0;
    p->one_thread = 0;
    p->quick = 0;
}

static long long max_ll(long long a, long long b) { return a > b ? a : b; }
static long long min_ll(long long a, long long b) { return a < b ? a : b; }

/* Round to the injector step, keep inside [start, stop]. */
static long long snap(const struct ad_params *p, long long d)
{
    long long q = p->quantum_ns > 0 ? p->quantum_ns : 1;
    d = (d + q / 2) / q * q;
    return min_ll(max_ll(d, p->start_ns), p->stop_ns);
}

static const char *name(const struct ad_params *p, int cls)
{
    return p->names ? p->names[cls] : "?";
}

/* Take n shots at delay d and count them per class. Returns -1 if the callback asked to stop. */
static int probe(struct search *s, const char *phase, long *phase_shots, long long d, int n, int count[AD_CLASSES])
{
    memset(count, 0, sizeof(int) * AD_CLASSES);
    for (int i = 0; i < n; i++) {
        int cls = s->shot(s->arg, d);
        if (cls < 0 || cls >= AD_CLASSES) {
            s->r->stopped = 1;
            return -1;
        }
        count[cls]++;
        s->r->shots++;
        (*phase_shots)++;
    }
    if (s->p->log) {
        fprintf(s->p->log, "adaptive %s %lld ns:", phase, d);
        for (int c = 0; c < AD_CLASSES; c++)
            if (count[c])
                fprintf(s->p->log, " %s %d", name(s->p, c), count[c]);
        fprintf(s->p->log, "\n");
        fflush(s->p->log);
    }
    return 0;
}

/* The class most shots had. Ties go to prefer1, then prefer2, then the lower class. */
static int majority(const int count[AD_CLASSES], int prefer1, int prefer2)
{
    int best = 0;
    for (int c = 1; c < AD_CLASSES; c++)
        if (count[c] > count[best])
            best = c;
    if (prefer2 >= 0 && count[prefer2] == count[best])
        best = prefer2;
    if (prefer1 >= 0 && count[prefer1] == count[best])
        best = prefer1;
    return best;
}

/* Weighted least-squares non-increasing fit of y: pool adjacent violators. */
static void fit_decreasing(const double *y, const double *w, double *fit, int n)
{
    double val[AD_MAX_GRID], wt[AD_MAX_GRID];
    int len[AD_MAX_GRID], m = 0;
    for (int i = 0; i < n; i++) {
        val[m] = y[i];
        wt[m] = w[i];
        len[m++] = 1;
        while (m > 1 && val[m - 2] < val[m - 1]) {
            val[m - 2] = (val[m - 2] * wt[m - 2] + val[m - 1] * wt[m - 1]) / (wt[m - 2] + wt[m - 1]);
            wt[m - 2] += wt[m - 1];
            len[m - 2] += len[m - 1];
            m--;
        }
    }
    for (int b = 0, i = 0; b < m; b++)
        for (int j = 0; j < len[b]; j++)
            fit[i++] = val[b];
}

/* Where the non-increasing fit q falls below level (or to it, with or_equal), interpolated between
 * grid points. Outside the grid: the grid end, and *clipped is set. */
static double crossing(const long long *x, const double *q, int n, double level, int or_equal, int *clipped)
{
    for (int i = 0; i < n; i++) {
        int below = or_equal ? q[i] <= level : q[i] < level;
        if (!below)
            continue;
        if (i == 0)
            break;
        return (double)x[i - 1] + (q[i - 1] - level) / (q[i - 1] - q[i]) * (double)(x[i] - x[i - 1]);
    }
    *clipped = 1;
    return (double)(q[0] < level ? x[0] : x[n - 1]);
}

/* The band grid of one edge: per point the shots taken, how many were the left class, and how many
 * the left or the right class (others, e.g. a neighbouring zone the grid reaches into, don't count). */
struct grid {
    int n;
    long long x[AD_MAX_GRID], step_ns;
    int shots[AD_MAX_GRID], left[AD_MAX_GRID], pair[AD_MAX_GRID];
};

static int mixed(const struct grid *g, int i)
{
    return g->left[i] > 0 && g->left[i] < g->pair[i];
}

static int mostly_left(const struct grid *g, int i)
{
    return 2 * g->left[i] > g->pair[i];
}

/* More shots at grid point i, up to want in total. */
static int top_up(struct search *s, const struct ad_edge *e, struct grid *g, int i, int want)
{
    int count[AD_CLASSES];
    int more = want - g->shots[i];
    if (more <= 0)
        return 0;
    if (probe(s, "band", &s->r->band_shots, g->x[i], more, count) == -1)
        return -1;
    g->shots[i] += more;
    g->left[i] += count[e->left];
    g->pair[i] += count[e->left] + count[e->right];
    return 0;
}

/* k shots at every grid point over [from, to], then up to band_shots where the outcome changes:
 * at mixed points and their neighbours, and at two pure neighbours of different classes. */
static int sample_grid(struct search *s, const struct ad_edge *e, struct grid *g, long long from, long long to)
{
    const struct ad_params *p = s->p;
    int n = g->n, dense[AD_MAX_GRID] = { 0 };
    g->step_ns = (to - from) / (n - 1);
    for (int i = 0; i < n; i++) {
        g->x[i] = snap(p, from + (to - from) * i / (n - 1));
        g->shots[i] = g->left[i] = g->pair[i] = 0;
        if (top_up(s, e, g, i, p->k) == -1)
            return -1;
    }
    for (int i = 0; i < n; i++) {
        if (g->pair[i] == 0)
            continue;
        if (mixed(g, i))
            for (int j = i - 1; j <= i + 1; j++)
                dense[j < 0 ? 0 : j >= n ? n - 1 : j] = 1;
        if (i + 1 < n && g->pair[i + 1] > 0 && mostly_left(g, i) != mostly_left(g, i + 1))
            dense[i] = dense[i + 1] = 1;
    }
    for (int i = 0; i < n; i++)
        if (dense[i] && top_up(s, e, g, i, p->band_shots) == -1)
            return -1;
    return 0;
}

/* p90/p50/p10 from the grid. When the grid holds the whole band (the fit goes from 1 to 0), p50 is
 * the Spearman-Kaerber estimate (the mean edge position: the area under the fit), which uses every
 * point and is less noisy than interpolating between two; else the interpolated 50 % crossing.
 * Its standard error: sqrt of the sum over the points of h^2 q(1 - q) / (n - 1), with h the
 * spacing there, q the fitted fraction, n the shots. */
static void fit_edge(const struct grid *g, struct ad_edge *e)
{
    long long x[AD_MAX_GRID];
    double y[AD_MAX_GRID], w[AD_MAX_GRID], q[AD_MAX_GRID], var = 0, area = 0;
    int m = 0, n_mixed = 0;
    for (int i = 0; i < g->n; i++) {
        if (g->pair[i] == 0)
            continue;
        x[m] = g->x[i];
        y[m] = (double)g->left[i] / g->pair[i];
        w[m++] = g->pair[i];
        n_mixed += mixed(g, i);
    }
    e->grid_step_ns = g->step_ns;
    e->sharp = n_mixed < 2;
    if (m == 0)
        return;  /* neither class seen: keep the bisection bracket */
    fit_decreasing(y, w, q, m);
    for (int i = 0; i < m; i++) {
        double h = (double)(x[i + 1 < m ? i + 1 : i] - x[i > 0 ? i - 1 : i]) / 2;
        if (w[i] > 1)
            var += h * h * q[i] * (1 - q[i]) / (w[i] - 1);
        if (i + 1 < m)
            area += (double)(x[i + 1] - x[i]) * (q[i] + q[i + 1]) / 2;
    }
    int clipped = 0;
    if (q[0] == 1.0 && q[m - 1] == 0.0)
        e->p50_ns = x[0] + (long long)area;
    else
        e->p50_ns = (long long)((crossing(x, q, m, 0.5, 0, &clipped) + crossing(x, q, m, 0.5, 1, &clipped)) / 2);
    e->p90_ns = (long long)crossing(x, q, m, 0.9, 0, &clipped);
    e->p10_ns = (long long)crossing(x, q, m, 0.1, 0, &clipped);
    e->se_ns = (long long)sqrt(var);
    e->clipped = clipped;
}

/* Step 3: sample the band around e's bracket. If the edge is sharper than that grid, the bracket is
 * where it is: sample once more around the bracket with a grid spaced at the resolution. */
static int band(struct search *s, struct ad_edge *e)
{
    const struct ad_params *p = s->p;
    struct grid g = { .n = p->band_points < 3 ? 3 : p->band_points > AD_MAX_GRID ? AD_MAX_GRID : p->band_points };
    long long centre = (e->lo_ns + e->hi_ns) / 2, half = p->coarse_step_ns;
    for (int pass = 0; pass < 2; pass++) {
        if (sample_grid(s, e, &g, max_ll(p->start_ns, centre - half), min_ll(p->stop_ns, centre + half)) == -1)
            return -1;
        fit_edge(&g, e);
        if (!e->sharp || g.step_ns <= p->resolution_ns)
            break;
        half =max_ll(p->resolution_ns, p->quantum_ns) * (g.n - 1) / 2;
    }
    return 0;
}

static void add_edge(struct search *s, int a, long long lo, int b, long long hi)
{
    struct ad_result *r = s->r;
    if (r->n_edges == AD_MAX_EDGES) {
        if (s->p->log)
            fprintf(s->p->log, "adaptive: more than %d edges, %lld..%lld ns skipped\n", AD_MAX_EDGES, lo, hi);
        return;
    }
    struct ad_edge *e = &r->edges[r->n_edges++];
    *e = (struct ad_edge){ .left = a, .right = b, .lo_ns = lo, .hi_ns = hi };
    e->p90_ns = e->p50_ns = e->p10_ns = (lo + hi) / 2;  /* until the band is measured */
    band(s, e);
}

/* Step 2: bisect between lo (class a) and hi (class b), then measure the band. */
static int refine(struct search *s, long long lo, int a, long long hi, int b)
{
    const struct ad_params *p = s->p;
    long long width = max_ll(p->resolution_ns, p->quantum_ns);
    while (hi - lo > width) {
        long long mid = snap(p, (lo + hi) / 2);
        if (mid <= lo || mid >= hi)
            break;
        int count[AD_CLASSES];
        if (probe(s, "bisect", &s->r->bisect_shots, mid, p->k, count) == -1)
            return -1;
        int m = majority(count, a, b);
        if (m == a)
            lo = mid;
        else if (m == b)
            hi = mid;
        else  /* a zone the coarse pass stepped over */
            return refine(s, lo, a, mid, m) == -1 ? -1 : refine(s, mid, m, hi, b);
    }
    add_edge(s, a, lo, b, hi);
    return s->r->stopped ? -1 : 0;
}

static void build_zones(const struct ad_params *p, struct ad_result *r, int first_class)
{
    long long from = p->start_ns;
    int cls = first_class;
    r->n_zones = 0;
    for (int i = 0; i < r->n_edges; i++) {
        const struct ad_edge *e = &r->edges[i];
        long long to = max_ll(from, min_ll(p->stop_ns, e->p50_ns));
        r->zones[r->n_zones++] = (struct ad_zone){ e->left, from, to };
        from = to;
        cls = e->right;
    }
    r->zones[r->n_zones++] = (struct ad_zone){ cls, from, p->stop_ns };
}

static double seconds_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

int ad_search(const struct ad_params *p, ad_shot_fn shot, void *arg, struct ad_result *r)
{
    struct search s = { p, shot, arg, r };
    double t0 = seconds_now();
    memset(r, 0, sizeof *r);

    /* Step 1: coarse pass, the last point exactly at stop. */
    long long step = p->coarse_step_ns > 0 ? p->coarse_step_ns : 1;
    int n = (int)((p->stop_ns - p->start_ns + step - 1) / step) + 1;
    long long *x = malloc(sizeof *x * (size_t)n);
    int *cls = malloc(sizeof *cls * (size_t)n);
    int done = 0;
    if (x == NULL || cls == NULL) {
        r->stopped = 1;
        goto out;
    }
    for (; done < n; done++) {
        int count[AD_CLASSES];
        x[done] = snap(p, min_ll(p->start_ns + step * done, p->stop_ns));
        if (probe(&s, "coarse", &r->coarse_shots, x[done], p->coarse_shots, count) == -1)
            break;
        cls[done] = majority(count, -1, -1);
    }
    /* Steps 2 and 3, edge by edge from left to right. */
    for (int i = 1; i < done && !r->stopped; i++)
        if (cls[i] != cls[i - 1])
            refine(&s, x[i - 1], cls[i - 1], x[i], cls[i]);
    if (done > 0)
        build_zones(p, r, cls[0]);
out:
    free(x);
    free(cls);
    r->seconds = seconds_now() - t0;
    return r->stopped;
}

long ad_uniform_shots(const struct ad_params *p)
{
    long long res = max_ll(max_ll(p->resolution_ns, p->quantum_ns), 1);
    return (long)((p->stop_ns - p->start_ns) / res + 1) * p->k;
}

void ad_print_summary(FILE *f, const struct ad_params *p, const struct ad_result *r)
{
    if (p->quick)
        fprintf(f, "quick search %lld..%lld ns: coarse step %lld ns x1, %d placement shots per edge%s\n", p->start_ns,
                p->stop_ns, p->coarse_step_ns, p->shots_per_edge, r->stopped ? " (STOPPED EARLY: partial result)" : "");
    else
        fprintf(f, "adaptive search %lld..%lld ns: coarse step %lld ns x%d, bisect to %lld ns x%d, band %d points x%d%s\n",
                p->start_ns, p->stop_ns, p->coarse_step_ns, p->coarse_shots, p->resolution_ns, p->k, p->band_points,
                p->band_shots, r->stopped ? " (STOPPED EARLY: partial result)" : "");
    fprintf(f, "zones (edges at the 50 %% points):\n");
    for (int i = 0; i < r->n_zones; i++)
        fprintf(f, "  %-7s %9lld .. %9lld ns\n", name(p, r->zones[i].cls), r->zones[i].from_ns, r->zones[i].to_ns);
    fprintf(f, "transitions:\n");
    for (int i = 0; i < r->n_edges; i++) {
        const struct ad_edge *e = &r->edges[i];
        fprintf(f, "  %s -> %s: 50 %% at %lld +- %lld ns, 10-90 %% width %lld ns (%lld .. %lld), bisect bracket %lld .. %lld, grid %lld ns%s%s\n",
                name(p, e->left), name(p, e->right), e->p50_ns, e->sharp ? e->grid_step_ns / 2 : e->se_ns,
                e->p10_ns - e->p90_ns, e->p90_ns, e->p10_ns,
                e->lo_ns, e->hi_ns, e->grid_step_ns, e->sharp ? ", sharper than the grid (width is an upper bound)" : "",
                e->clipped ? ", band wider than the grid (width is a lower bound)" : "");
        if (p->quick)
            fprintf(f, "    onset (20 %% %s) at %lld +- %lld ns; plateau check: p = %.2f\n", name(p, e->right), e->onset_ns,
                    e->onset_se_ns, e->plateau_p);
        if (p->quick && e->plateau)
            fprintf(f, "    PLATEAU: %s stays ~%d %% from ~%lld to ~%lld ns, so the 50 %% point is only known to lie in"
                    " %lld .. %lld ns (the +- above is a quarter of that)\n", name(p, e->right), e->plateau_pct,
                    e->plateau_from_ns, e->plateau_to_ns, e->p50_ns - 2 * e->se_ns, e->p50_ns + 2 * e->se_ns);
    }
    if (r->n_edges == 0)
        fprintf(f, "  none\n");
    long uniform = ad_uniform_shots(p);
    fprintf(f, "shots: %ld (coarse %ld, bisect %ld, band %ld) in %.1f s\n", r->shots, r->coarse_shots,
            r->bisect_shots, r->band_shots, r->seconds);
    fprintf(f, "uniform sweep at %lld ns x%d: %ld shots, %.1fx the adaptive search\n",
            max_ll(p->resolution_ns, p->quantum_ns), p->k, uniform, r->shots ? (double)uniform / r->shots : 0.0);
}
