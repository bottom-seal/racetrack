/*
 * quick.c: the quick race hunter (racetrack -A -Q). Same job as ad_search() (adaptive.c), with as
 * few shots and as little time as possible: every shot goes where it tells the most about an edge
 * per millisecond it costs.
 *
 * Algorithm
 *   1. Coarse pass: one shot every coarse_step_ns. A point whose class differs from two neighbours
 *      that agree gets two more shots (majority of three), so one noisy shot can't invent a zone.
 *   2. Each change between neighbouring coarse points A | B is an edge with a probit shape: a shot at
 *      delay x is A with probability p(x) = l/2 + (1 - l) (1 - Phi((x - mu) / sigma)), l = lapse.
 *      The posterior over (mu, sigma) is kept on a grid: mu over the bracket widened by one coarse
 *      step on each side, sigma log-spaced from 20 ns to 4 us; flat priors. The coarse shots near
 *      the edge are its first data. Shots of a third class are ignored.
 *   3. Placement: among QK_CANDIDATES delays across the mu range, the next shot goes where the
 *      expected drop of Var(mu) divided by the expected cost of the shot is largest. The cost of a
 *      shot is cost_ms[class] (e.g. CRASH ~10 ms for the restart, OK ~0.2 ms), weighted by how
 *      likely each class is there: crash-prone delays are avoided unless they are worth it.
 *   4. Stop an edge after shots_per_edge shots or when sd(mu) <= se_target_ns.
 *   The edge: p50 = posterior mean of mu, se = posterior sd of mu, width 10-90 % = 2.563 x the
 *   posterior mean of sigma.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adaptive.h"

#define QK_MU    240   /* grid points for mu */
#define QK_SIGMA 16    /* grid points for sigma */
#define QK_CANDIDATES 33
#define QK_LAPSE 0.02
#define QK_SIGMA_MIN 20.0
#define QK_SIGMA_MAX 4000.0
#define QK_PHI_STEPS 2048   /* Phi table over z in [-8, 8] */

static double phi_table[QK_PHI_STEPS + 1];

static void phi_init(void)
{
    if (phi_table[QK_PHI_STEPS] != 0)
        return;
    for (int i = 0; i <= QK_PHI_STEPS; i++)
        phi_table[i] = 0.5 * erfc(-(-8.0 + 16.0 * i / QK_PHI_STEPS) / sqrt(2.0));
}

static double phi(double z)
{
    if (z <= -8)
        return 0;
    if (z >= 8)
        return 1;
    double f = (z + 8) * QK_PHI_STEPS / 16;
    int i = (int)f;
    return phi_table[i] + (phi_table[i + 1] - phi_table[i]) * (f - i);
}

struct post {
    double mu0, dmu;                 /* mu grid: mu0 + i dmu */
    double sigma[QK_SIGMA];
    double w[QK_MU][QK_SIGMA];       /* normalized posterior */
};

static double p_left(const struct post *g, int i, int j, double x)
{
    return QK_LAPSE / 2 + (1 - QK_LAPSE) * (1 - phi((x - (g->mu0 + i * g->dmu)) / g->sigma[j]));
}

static void normalize(struct post *g)
{
    double s = 0;
    for (int i = 0; i < QK_MU; i++)
        for (int j = 0; j < QK_SIGMA; j++)
            s += g->w[i][j];
    for (int i = 0; i < QK_MU; i++)
        for (int j = 0; j < QK_SIGMA; j++)
            g->w[i][j] /= s;
}

static void update(struct post *g, double x, int nleft, int nright)
{
    for (int i = 0; i < QK_MU; i++)
        for (int j = 0; j < QK_SIGMA; j++) {
            double p = p_left(g, i, j, x);
            g->w[i][j] *= pow(p, nleft) * pow(1 - p, nright);
        }
    normalize(g);
}

static void moments(const struct post *g, double *mean, double *var, double *sigma_mean)
{
    double m = 0, m2 = 0, s = 0;
    for (int i = 0; i < QK_MU; i++) {
        double mu = g->mu0 + i * g->dmu, wi = 0;
        for (int j = 0; j < QK_SIGMA; j++) {
            wi += g->w[i][j];
            s += g->w[i][j] * g->sigma[j];
        }
        m += wi * mu;
        m2 += wi * mu * mu;
    }
    *mean = m;
    *var = m2 - m * m;
    if (sigma_mean)
        *sigma_mean = s;
}

/* Expected posterior variance of mu after one shot at x, and the probability that it is left. */
static double expected_var(const struct post *g, double x, double *pl_out)
{
    double sl = 0, sl_mu = 0, sl_mu2 = 0, sr = 0, sr_mu = 0, sr_mu2 = 0;
    for (int i = 0; i < QK_MU; i++) {
        double mu = g->mu0 + i * g->dmu, al = 0, ar = 0;
        for (int j = 0; j < QK_SIGMA; j++) {
            double p = p_left(g, i, j, x), w = g->w[i][j];
            al += w * p;
            ar += w * (1 - p);
        }
        sl += al;
        sl_mu += al * mu;
        sl_mu2 += al * mu * mu;
        sr += ar;
        sr_mu += ar * mu;
        sr_mu2 += ar * mu * mu;
    }
    double vl = sl > 0 ? sl_mu2 / sl - (sl_mu / sl) * (sl_mu / sl) : 0;
    double vr = sr > 0 ? sr_mu2 / sr - (sr_mu / sr) * (sr_mu / sr) : 0;
    *pl_out = sl;
    return sl * vl + sr * vr;
}

static long long snap_q(const struct ad_params *p, double d)
{
    long long q = p->quantum_ns > 0 ? p->quantum_ns : 1;
    long long x = (long long)floor(d / q + 0.5) * q;
    return x < p->start_ns ? p->start_ns : x > p->stop_ns ? p->stop_ns : x;
}

struct qsearch {
    const struct ad_params *p;
    ad_shot_fn shot;
    void *arg;
    struct ad_result *r;
    /* every shot so far, to seed an edge's posterior with the coarse shots near it */
    long long *x;
    int *cls, n, cap;
};

static int take(struct qsearch *s, long long d, long *phase)
{
    int c = s->shot(s->arg, d);
    if (c < 0 || c >= AD_CLASSES) {
        s->r->stopped = 1;
        return -1;
    }
    s->r->shots++;
    (*phase)++;
    if (s->n == s->cap) {
        s->cap = s->cap ? 2 * s->cap : 64;
        s->x = realloc(s->x, sizeof *s->x * (size_t)s->cap);
        s->cls = realloc(s->cls, sizeof *s->cls * (size_t)s->cap);
        if (s->x == NULL || s->cls == NULL) {
            s->r->stopped = 1;
            return -1;
        }
    }
    s->x[s->n] = d;
    s->cls[s->n++] = c;
    if (s->p->log) {
        fprintf(s->p->log, "quick %lld ns: %s\n", d, s->p->names ? s->p->names[c] : "?");
        fflush(s->p->log);
    }
    return c;
}

static double shot_cost(const struct ad_params *p, int cls)
{
    return p->cost_ms[cls] > 0 ? p->cost_ms[cls] : 1.0;
}

static void edge(struct qsearch *s, int a, long long lo, int b, long long hi)
{
    const struct ad_params *p = s->p;
    struct ad_result *r = s->r;
    if (r->n_edges == AD_MAX_EDGES)
        return;
    static struct post g;
    double half = (double)p->coarse_step_ns;  /* a noisy coarse shot can put the edge one step off */
    double from = (double)lo - half, to = (double)hi + half;
    g.mu0 = from;
    g.dmu = (to - from) / (QK_MU - 1);
    for (int j = 0; j < QK_SIGMA; j++)
        g.sigma[j] = QK_SIGMA_MIN * pow(QK_SIGMA_MAX / QK_SIGMA_MIN, (double)j / (QK_SIGMA - 1));
    for (int i = 0; i < QK_MU; i++)
        for (int j = 0; j < QK_SIGMA; j++)
            g.w[i][j] = 1;
    normalize(&g);
    for (int k = 0; k < s->n; k++)  /* earlier shots within reach of this edge */
        if (s->x[k] >= from - 2 * half && s->x[k] <= to + 2 * half && (s->cls[k] == a || s->cls[k] == b))
            update(&g, (double)s->x[k], s->cls[k] == a, s->cls[k] == b);

    double mean, var, sig;
    moments(&g, &mean, &var, &sig);
    for (int shot = 0; shot < p->shots_per_edge; shot++) {
        if (p->se_target_ns > 0 && var <= (double)p->se_target_ns * p->se_target_ns)
            break;
        double best = -1, best_x = mean;
        for (int c = 0; c < QK_CANDIDATES; c++) {
            double x = from + (to - from) * c / (QK_CANDIDATES - 1), pl;
            double gain = var - expected_var(&g, x, &pl);
            double cost = pl * shot_cost(p, a) + (1 - pl) * shot_cost(p, b);
            if (gain / cost > best) {
                best = gain / cost;
                best_x = x;
            }
        }
        long long d = snap_q(p, best_x);
        int c = take(s, d, &r->band_shots);
        if (c < 0)
            break;
        if (c == a || c == b)
            update(&g, (double)d, c == a, c == b);
        moments(&g, &mean, &var, &sig);
    }
    struct ad_edge *e = &r->edges[r->n_edges++];
    *e = (struct ad_edge){ .left = a, .right = b, .lo_ns = lo, .hi_ns = hi };
    e->p50_ns = (long long)llround(mean);
    e->se_ns = (long long)llround(sqrt(var > 0 ? var : 0));
    e->p90_ns = (long long)llround(mean - 1.2816 * sig);
    e->p10_ns = (long long)llround(mean + 1.2816 * sig);
    e->grid_step_ns = (long long)g.dmu;
}

static double seconds_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

int ad_search_quick(const struct ad_params *p, ad_shot_fn shot, void *arg, struct ad_result *r)
{
    struct qsearch s = { p, shot, arg, r, NULL, NULL, 0, 0 };
    double t0 = seconds_now();
    memset(r, 0, sizeof *r);
    phi_init();

    long long step = p->coarse_step_ns > 0 ? p->coarse_step_ns : 1;
    int n = (int)((p->stop_ns - p->start_ns + step - 1) / step) + 1, done = 0;
    long long *x = malloc(sizeof *x * (size_t)n);
    int *cls = malloc(sizeof *cls * (size_t)n);
    if (x == NULL || cls == NULL) {
        r->stopped = 1;
        goto out;
    }
    for (; done < n; done++) {
        long long d = p->start_ns + step * done;
        x[done] = snap_q(p, (double)(d < p->stop_ns ? d : p->stop_ns));
        if ((cls[done] = take(&s, x[done], &r->coarse_shots)) < 0)
            break;
    }
    /* A lone point between two agreeing neighbours: two more shots, majority of three. */
    for (int i = 1; i + 1 < done && !r->stopped; i++) {
        if (cls[i] == cls[i - 1] || cls[i - 1] != cls[i + 1])
            continue;
        int count[AD_CLASSES] = { 0 };
        count[cls[i]]++;
        for (int k = 0; k < 2; k++) {
            int c = take(&s, x[i], &r->coarse_shots);
            if (c < 0)
                break;
            count[c]++;
        }
        int best = cls[i];
        for (int c = 0; c < AD_CLASSES; c++)
            if (count[c] > count[best])
                best = c;
        cls[i] = best;
    }
    for (int i = 1; i < done && !r->stopped; i++)
        if (cls[i] != cls[i - 1])
            edge(&s, cls[i - 1], x[i - 1], cls[i], x[i]);
    if (done > 0) {  /* zones from one 50 % point to the next, as in adaptive.c */
        long long from = p->start_ns;
        int c = cls[0];
        for (int i = 0; i < r->n_edges; i++) {
            long long to = r->edges[i].p50_ns < from ? from : r->edges[i].p50_ns > p->stop_ns ? p->stop_ns : r->edges[i].p50_ns;
            r->zones[r->n_zones++] = (struct ad_zone){ r->edges[i].left, from, to };
            from = to;
            c = r->edges[i].right;
        }
        r->zones[r->n_zones++] = (struct ad_zone){ c, from, p->stop_ns };
    }
out:
    free(x);
    free(cls);
    free(s.x);
    free(s.cls);
    r->seconds = seconds_now() - t0;
    return r->stopped;
}
