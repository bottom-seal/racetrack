/*
 * quick.c: the quick race hunter (racetrack -A -Q). Same job as ad_search() (adaptive.c), with as
 * few shots and as little time as possible: every shot goes where it tells the most about an edge
 * per millisecond it costs.
 *
 * Algorithm
 *   1. Coarse pass: one shot every coarse_step_ns. A point whose class differs from two neighbours
 *      that agree gets two more shots (majority of three), so one noisy shot can't invent a zone.
 *   2. Each change between neighbouring coarse points A | B is an edge. Its shape is NOT assumed to
 *      be one probit step: the naive race on the Pi goes LOST -> ~55 % CRASH in ~100 ns, stays on
 *      a 50-70 % plateau for ~3 us, then goes to 100 % CRASH. So the fraction of B shots is modelled
 *      as two probit steps with a plateau between them:
 *          F(x) = l/2 + (1 - l) (h Phi((x - m1) / s) + (1 - h) Phi((x - m2) / s)),  m1 <= m2,
 *      l = lapse. m1 == m2 is the plain probit (half the prior mass). The posterior over
 *      (m1, m2, s, h) is kept on a grid: m over the bracket widened by one coarse step on each
 *      side, s log-spaced 30 ns .. 1.6 us, h in 0.2 .. 0.8. The coarse shots near the edge are its
 *      first data; shots of a third class are ignored.
 *   3. What is estimated are the delays where F (without lapse) crosses 10, 20, 50, 80 and 90 %:
 *      each grid cell has them, so each has a posterior distribution.
 *   4. Placement, even shots: among QK_CANDIDATES delays across the transition, the next shot goes
 *      where the expected drop of Var(x20) + (1 - P(plateau)) Var(x50) + Var(x80), divided by the
 *      expected cost of the shot, is largest. The cost of a shot is cost_ms[class] (e.g. CRASH
 *      ~10 ms, OK ~0.2 ms), weighted by how likely each class is there.
 *   5. Model check, odd shots, while P(plateau) is between 2 and 98 %: the shot goes where it tells
 *      the most (expected information) about "is there a plateau", anywhere in the edge's range and
 *      whatever it costs. A plateau is a flat stretch of >= QK_PLATEAU_NS between the steps. On the
 *      Pi the plateau is all CRASH-or-LOST at ~10 ms a shot: placement by cost alone never goes there
 *      and the old one-probit search reported the step as the 50 % point, 0.8-1 us low and
 *      overconfident against a dense sweep.
 *   6. Stop an edge after shots_per_edge shots or when sd(x20) and sd(x50) <= se_target_ns.
 *   Reported per edge, each as center +- se where center +- 2 se is the central 95 % posterior
 *   interval widened by the grid's quantization (the posterior is skewed or two-humped, so mean +-
 *   2 sd would hold less): the onset x20 (where B first reaches 20 %); the 50 % point x50; 10-90 %
 *   from the means of x10 and x90. If P(plateau) >= QK_PLATEAU_P the 50 % point is not well defined
 *   (B hovers around 50 % along the plateau; the first crossing, a probit fit to a dense sweep and
 *   the last crossing can be ~3 us apart), so it is reported as the whole range from the low end
 *   of x20's interval to the high end of x80's, and the summary says PLATEAU.
 *
 * Speed (the search's CPU time is on racetrack's critical path, between shots): the crossing table
 * is shared by edges with the same grid step, the 11 candidates are evaluated in one pass over the
 * cells on SIMD lanes and 3 threads, update() computes the moments in its pruning pass, and the
 * intervals use a radix sort. None of it changes an operation's order, so the shots and estimates
 * are the same as before (checked on the host test races, 1200 searches, identical output).
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adaptive.h"

#define QK_M 48             /* grid points for m1, m2 */
#define QK_S 5              /* grid points for s */
#define QK_H 5              /* grid points for h */
#define QK_CELLS (QK_M * (QK_M - 1) / 2 * QK_S * QK_H + QK_M * QK_S)
#define QK_CANDIDATES 11
#define QK_LAPSE 0.02
#define QK_PRUNE 1e-7      /* drop grid cells with less posterior mass than this */
#define QK_ASK_LO 0.02     /* ask about a plateau while its posterior mass is in this range */
#define QK_ASK_HI 0.98
#define QK_PLATEAU_NS 1000 /* a flat stretch at least this long is a plateau */
#define QK_PLATEAU_P 0.2    /* posterior mass of a plateau that makes the 50 % point a range */
#define QK_PHI_STEPS 4096   /* Phi table over z in [-8, 8] */

static const double qk_sigma[QK_S] = { 30, 100, 300, 700, 1600 };
static const double qk_h[QK_H] = { 0.2, 0.35, 0.5, 0.65, 0.8 };   /* B share on the plateau */
enum { Q10, Q20, Q50, Q80, Q90, QK_Q };
static const double qk_q[QK_Q] = { 0.1, 0.2, 0.5, 0.8, 0.9 };     /* fraction of B shots */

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

/* One grid cell: steps at m[i1] <= m[i2] (i1 == i2: one probit step), s = qk_sigma[js],
 * h = qk_h[jh] (the B share between the steps); x[] its crossing delays; w its posterior mass. */
struct cell {
    unsigned char i1, i2, js, jh;
    unsigned char plateau;           /* two steps with a flat stretch between them */
    float h;                         /* qk_h[jh], 1 for one step */
    float x[QK_Q];
    double w;
};

struct post {
    double m0, dm;                   /* m grid: m0 + i dm */
    int n;                           /* live cells */
    struct cell c[QK_CELLS];
    double t[QK_M][QK_S];            /* Phi((x - m) / s) at the delay set by at() */
    double mean[QK_Q], var[QK_Q];    /* moments() of the live cells, kept current by update() */
    double pmass;                    /* plateau_mass() of the live cells, likewise */
};

/* z where h Phi(z) + (1 - h) Phi(z - d) = q (z in units of s from m1). */
static double crossing(double h, double d, double q)
{
    double lo = -9, hi = d + 9;
    for (int it = 0; it < 32; it++) {
        double z = (lo + hi) / 2;
        if (h * phi(z) + (1 - h) * phi(z - d) < q)
            lo = z;
        else
            hi = z;
    }
    return (lo + hi) / 2;
}

/* The crossings in units of s, which depend only on the grid step: every edge between neighbouring
 * coarse points has the same step, so the table (6000 bisections, most of post_init()'s time) is
 * computed once and reused while dm stays the same. */
static double z[QK_M][QK_S][QK_H][QK_Q];
static double z_dm = -1;

static void crossings(double dm)
{
    if (dm == z_dm)
        return;
    for (int q = 0; q < QK_Q; q++) {  /* k = 0: one step, the same for every s and h */
        double z0 = crossing(1.0, 0.0, qk_q[q]);
        for (int js = 0; js < QK_S; js++)
            for (int jh = 0; jh < QK_H; jh++)
                z[0][js][jh][q] = z0;
    }
    for (int k = 1; k < QK_M; k++)
        for (int js = 0; js < QK_S; js++)
            for (int jh = 0; jh < QK_H; jh++)
                for (int q = 0; q < QK_Q; q++)
                    z[k][js][jh][q] = crossing(qk_h[jh], k * dm / qk_sigma[js], qk_q[q]);
    z_dm = dm;
}

static void post_init(struct post *g, double from, double to)
{
    g->m0 = from;
    g->dm = (to - from) / (QK_M - 1);
    crossings(g->dm);
    /* Prior: half the mass on one probit step, half on two steps with a plateau; flat within each. */
    double w1 = 0.5 / (QK_M * QK_S), w2 = 0.5 / (QK_M * (QK_M - 1) / 2 * QK_S * QK_H);
    g->n = 0;
    for (int i1 = 0; i1 < QK_M; i1++)
        for (int i2 = i1; i2 < QK_M; i2++)
            for (int js = 0; js < QK_S; js++)
                for (int jh = 0; jh < (i1 == i2 ? 1 : QK_H); jh++) {
                    struct cell *c = &g->c[g->n++];
                    c->i1 = (unsigned char)i1;
                    c->i2 = (unsigned char)i2;
                    c->js = (unsigned char)js;
                    c->jh = (unsigned char)jh;
                    c->w = i1 == i2 ? w1 : w2;
                    c->h = i1 == i2 ? 1.0f : (float)qk_h[jh];
                    c->plateau = i1 != i2 && (i2 - i1) * g->dm - 4 * qk_sigma[js] >= QK_PLATEAU_NS;
                    for (int q = 0; q < QK_Q; q++)
                        c->x[q] = (float)(from + i1 * g->dm + qk_sigma[js] * z[i2 - i1][js][jh][q]);
                }
}

static void at(struct post *g, double x)
{
    for (int i = 0; i < QK_M; i++)
        for (int j = 0; j < QK_S; j++)
            g->t[i][j] = phi((x - (g->m0 + i * g->dm)) / qk_sigma[j]);
}

/* Probability of a B shot in cell c at the delay set by at(). */
static double p_right(const struct post *g, const struct cell *c)
{
    double f = c->h * g->t[c->i1][c->js] + (1 - c->h) * g->t[c->i2][c->js];
    return QK_LAPSE / 2 + (1 - QK_LAPSE) * f;
}

/* Helper threads: pool_run(fn) runs fn(0) on the caller and fn(1) .. fn(QK_BLOCKS - 1) on them, and
 * returns when all are done. Used only between shots (for the placement), never while a shot is
 * in flight. Each block does work of its own (its candidates) in the same order as one
 * thread would, so the numbers are the same. If the helpers can't be started, the caller runs every
 * block itself: the same numbers, only slower. */
#define QK_BLOCKS 3

static void (*pool_fn)(int b);
static struct {
    pthread_mutex_t mu;
    pthread_cond_t go, done;
    unsigned gen;   /* bumped per job */
    int pending;    /* helper blocks not finished yet */
    int started;    /* 1 = helpers running, -1 = failed to start */
} pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0 };

static void *helper(void *arg)
{
    int b = (int)(intptr_t)arg;
    unsigned seen = 0;
    pthread_mutex_lock(&pool.mu);
    for (;;) {
        while (pool.gen == seen)
            pthread_cond_wait(&pool.go, &pool.mu);
        seen = pool.gen;
        pthread_mutex_unlock(&pool.mu);
        pool_fn(b);
        pthread_mutex_lock(&pool.mu);
        if (--pool.pending == 0)
            pthread_cond_signal(&pool.done);
    }
    return NULL;
}

static void pool_start(void)
{
    pool.started = -1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    for (int b = 1; b < QK_BLOCKS; b++) {
        pthread_t tid;
        if (pthread_create(&tid, &attr, helper, (void *)(intptr_t)b) != 0) {
            pthread_attr_destroy(&attr);
            return;  /* helpers already started wait for a job that never comes: harmless */
        }
    }
    pthread_attr_destroy(&attr);
    pool.started = 1;
}

static void pool_run(void (*fn)(int b))
{
    pool_fn = fn;
    if (pool.started == 0)
        pool_start();
    if (pool.started < 0) {
        for (int b = 0; b < QK_BLOCKS; b++)
            fn(b);
        return;
    }
    pthread_mutex_lock(&pool.mu);
    pool.pending = QK_BLOCKS - 1;
    pool.gen++;
    pthread_cond_broadcast(&pool.go);
    pthread_mutex_unlock(&pool.mu);
    fn(0);
    pthread_mutex_lock(&pool.mu);
    while (pool.pending > 0)
        pthread_cond_wait(&pool.done, &pool.mu);
    pthread_mutex_unlock(&pool.mu);
}

/* stats = 0: leave g->mean, var, pmass stale (the caller refresh()es after a batch of updates). */
static void update(struct post *g, double x, int nleft, int nright, int stats)
{
    at(g, x);
    double s = 0;
    for (int k = 0; k < g->n; k++) {
        double p = p_right(g, &g->c[k]);
        for (int i = 0; i < nleft; i++)   /* counts are 0 or 1: no pow() */
            g->c[k].w *= 1 - p;
        for (int i = 0; i < nright; i++)
            g->c[k].w *= p;
        s += g->c[k].w;
    }
    /* Normalize and prune, and in the same pass (same cells, same order, so the same sums as
     * separate passes) the moments and the plateau mass of what is left. */
    int n = 0;
    if (!stats) {
        for (int k = 0; k < g->n; k++) {
            g->c[k].w /= s;
            if (g->c[k].w >= QK_PRUNE)
                g->c[n++] = g->c[k];
        }
        g->n = n;
        return;
    }
    double sw = 0, m[QK_Q] = { 0 }, m2[QK_Q] = { 0 }, pm = 0;
    for (int k = 0; k < g->n; k++) {
        g->c[k].w /= s;
        if (g->c[k].w >= QK_PRUNE) {
            const struct cell *c = &g->c[n++];
            g->c[n - 1] = g->c[k];
            sw += c->w;
            for (int q = 0; q < QK_Q; q++) {
                m[q] += c->w * c->x[q];
                m2[q] += c->w * (double)c->x[q] * c->x[q];
            }
            if (c->plateau)
                pm += c->w;
        }
    }
    g->n = n;
    g->pmass = pm;
    for (int q = 0; q < QK_Q; q++) {
        g->mean[q] = m[q] / sw;
        g->var[q] = m2[q] / sw - g->mean[q] * g->mean[q];
        if (g->var[q] < 0)
            g->var[q] = 0;
    }
}

static void moments(const struct post *g, double mean[QK_Q], double var[QK_Q])
{
    double s = 0, m[QK_Q] = { 0 }, m2[QK_Q] = { 0 };
    for (int k = 0; k < g->n; k++) {
        const struct cell *c = &g->c[k];
        s += c->w;
        for (int q = 0; q < QK_Q; q++) {
            m[q] += c->w * c->x[q];
            m2[q] += c->w * (double)c->x[q] * c->x[q];
        }
    }
    for (int q = 0; q < QK_Q; q++) {
        mean[q] = m[q] / s;
        var[q] = m2[q] / s - mean[q] * mean[q];
        if (var[q] < 0)
            var[q] = 0;
    }
}

static const int qk_target[] = { Q20, Q50, Q80 };   /* what the placement tries to pin down */
#define QK_TARGETS (int)(sizeof qk_target / sizeof qk_target[0])

/* All candidates of one placement step in one pass over the cells. Each candidate keeps its own sums
 * and adds the cells in the same order as a pass of its own would, so the gains are the same to the
 * last bit. The candidates (QK_LANES, padded) are split into blocks of QK_BLOCK: the inner loops run
 * on SIMD lanes, and each block runs on its own thread (cand_eval()), between shots only. */
#define QK_LANES 12
#define QK_BLOCK 4
_Static_assert(QK_LANES == QK_BLOCK * QK_BLOCKS, "one candidate block per thread");

struct cand {
    double t[QK_M][QK_S][QK_LANES];  /* Phi((x - m) / s) per candidate, as at() */
};

static void cand_at(struct cand *cd, const struct post *g, const double x[QK_LANES])
{
    for (int i = 0; i < QK_M; i++)
        for (int j = 0; j < QK_S; j++)
            for (int l = 0; l < QK_LANES; l++)
                cd->t[i][j][l] = phi((x[l] - (g->m0 + i * g->dm)) / qk_sigma[j]);
}

/* As p_right() for the candidates l0 .. l0 + QK_BLOCK - 1. */
static inline void cand_p(const struct cand *cd, const struct cell *c, int l0, double p[QK_BLOCK])
{
    const double *t1 = &cd->t[c->i1][c->js][l0], *t2 = &cd->t[c->i2][c->js][l0];
    double h = c->h, h2 = 1 - c->h;  /* 1 - c->h in float, as p_right() */
    for (int l = 0; l < QK_BLOCK; l++)
        p[l] = QK_LAPSE / 2 + (1 - QK_LAPSE) * (h * t1[l] + h2 * t2[l]);
}

/* Expected sum of the target variances after one shot at candidate l; pl[l] = probability it is A. */
static void expected_var(const struct post *g, const struct cand *cd, int l0, const double mean[QK_Q],
                         const double wt[QK_TARGETS], double v_out[QK_LANES], double pl[QK_LANES])
{
    double sa[QK_BLOCK] = { 0 }, sb[QK_BLOCK] = { 0 }, a1[QK_TARGETS][QK_BLOCK] = { { 0 } },
           a2[QK_TARGETS][QK_BLOCK] = { { 0 } }, b1[QK_TARGETS][QK_BLOCK] = { { 0 } },
           b2[QK_TARGETS][QK_BLOCK] = { { 0 } };
    for (int k = 0; k < g->n; k++) {
        const struct cell *c = &g->c[k];
        double p[QK_BLOCK], wa[QK_BLOCK], wb[QK_BLOCK];
        cand_p(cd, c, l0, p);
        for (int l = 0; l < QK_BLOCK; l++) {
            wa[l] = c->w * (1 - p[l]);
            wb[l] = c->w * p[l];
            sa[l] += wa[l];
            sb[l] += wb[l];
        }
        for (int t = 0; t < QK_TARGETS; t++) {
            double d = c->x[qk_target[t]] - mean[qk_target[t]];
            for (int l = 0; l < QK_BLOCK; l++) {
                a1[t][l] += wa[l] * d;
                a2[t][l] += wa[l] * d * d;
                b1[t][l] += wb[l] * d;
                b2[t][l] += wb[l] * d * d;
            }
        }
    }
    for (int l = 0; l < QK_BLOCK; l++) {
        double v = 0;
        for (int t = 0; t < QK_TARGETS; t++)
            v += wt[t] * ((sa[l] > 0 ? a2[t][l] - a1[t][l] * a1[t][l] / sa[l] : 0) +
                          (sb[l] > 0 ? b2[t][l] - b1[t][l] * b1[t][l] / sb[l] : 0));
        pl[l0 + l] = sa[l] / (sa[l] + sb[l]);
        v_out[l0 + l] = v / (sa[l] + sb[l]);
    }
}

static double entropy(double p)
{
    return p <= 0 || p >= 1 ? 0 : -p * log(p) - (1 - p) * log(1 - p);
}

/* Expected information (nats) one shot at candidate l gives about "is there a plateau"; pl as above. */
static void plateau_info(const struct post *g, const struct cand *cd, int l0, double info[QK_LANES],
                         double pl[QK_LANES])
{
    double wp = 0, wn = 0, wpb[QK_BLOCK] = { 0 }, wnb[QK_BLOCK] = { 0 };
    for (int k = 0; k < g->n; k++) {
        const struct cell *c = &g->c[k];
        double p[QK_BLOCK];
        cand_p(cd, c, l0, p);
        if (c->plateau) {
            wp += c->w;
            for (int l = 0; l < QK_BLOCK; l++)
                wpb[l] += c->w * p[l];
        } else {
            wn += c->w;
            for (int l = 0; l < QK_BLOCK; l++)
                wnb[l] += c->w * p[l];
        }
    }
    for (int l = 0; l < QK_BLOCK; l++) {
        double s = wp + wn, pp = wp / s, bp = wp > 0 ? wpb[l] / wp : 0, bn = wn > 0 ? wnb[l] / wn : 0;
        pl[l0 + l] = 1 - (wpb[l] + wnb[l]) / s;
        info[l0 + l] = entropy(pp * bp + (1 - pp) * bn) - pp * entropy(bp) - (1 - pp) * entropy(bn);
    }
}

/* One placement step's evaluation, shared with the helper threads. */
static struct {
    const struct post *g;
    const struct cand *cd;
    const double *mean, *wt;
    int ask;
    double *val, *pl;
} job;

static void run_block(int b)
{
    if (job.ask)
        plateau_info(job.g, job.cd, b * QK_BLOCK, job.val, job.pl);
    else
        expected_var(job.g, job.cd, b * QK_BLOCK, job.mean, job.wt, job.val, job.pl);
}

static void cand_eval(const struct post *g, const struct cand *cd, const double mean[QK_Q],
                      const double wt[QK_TARGETS], int ask, double val[QK_LANES], double pl[QK_LANES])
{
    job.g = g;
    job.cd = cd;
    job.mean = mean;
    job.wt = wt;
    job.ask = ask;
    job.val = val;
    job.pl = pl;
    pool_run(run_block);
}

/* moments() and the plateau mass into g, after post_init() and the seeding. */
static void refresh(struct post *g)
{
    moments(g, g->mean, g->var);
    double s = 0;
    for (int k = 0; k < g->n; k++)
        if (g->c[k].plateau)
            s += g->c[k].w;
    g->pmass = s;
}

static double target_var(const double var[QK_Q], const double wt[QK_TARGETS])
{
    double v = 0;
    for (int t = 0; t < QK_TARGETS; t++)
        v += wt[t] * var[qk_target[t]];
    return v;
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

/* idx[0 .. n-1] = the cells in ascending x[q], ties in cell order: a stable LSD radix sort on the
 * float bits (3 passes of 11 bits), the order a stable comparison sort gives, at O(n). */
#define QK_RADIX_BITS 11
#define QK_RADIX (1 << QK_RADIX_BITS)

static uint32_t float_key(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return (u & 0x80000000u) ? ~u : u | 0x80000000u;  /* ascending as unsigned */
}

static void sort_by_x(const struct post *g, int q, int *idx)
{
    static int tmp[QK_CELLS];
    static uint32_t key[QK_CELLS], key_tmp[QK_CELLS];
    for (int k = 0; k < g->n; k++) {
        idx[k] = k;
        key[k] = float_key(g->c[k].x[q]);
    }
    int *src = idx, *dst = tmp;
    uint32_t *ksrc = key, *kdst = key_tmp;
    for (int shift = 0; shift < 32; shift += QK_RADIX_BITS) {
        static int count[QK_RADIX];
        memset(count, 0, sizeof count);
        for (int k = 0; k < g->n; k++)
            count[(ksrc[k] >> shift) & (QK_RADIX - 1)]++;
        for (int b = 0, sum = 0; b < QK_RADIX; b++) {
            int c = count[b];
            count[b] = sum;
            sum += c;
        }
        for (int k = 0; k < g->n; k++) {
            int at = count[(ksrc[k] >> shift) & (QK_RADIX - 1)]++;
            dst[at] = src[k];
            kdst[at] = ksrc[k];
        }
        int *t = src; src = dst; dst = t;
        uint32_t *kt = ksrc; ksrc = kdst; kdst = kt;
    }
    if (src != idx)  /* 3 passes: the result is in tmp */
        memcpy(idx, src, sizeof *idx * (size_t)g->n);
}

/* Central 95 % posterior interval of crossing q, widened by the grid's quantization. The posterior
 * is often skewed or two-humped (plateau or not), so mean +- 2 sd would not hold 95 %. */
static void interval(const struct post *g, int q, double *lo, double *hi)
{
    static int idx[QK_CELLS];
    sort_by_x(g, q, idx);
    double s = 0, quant = g->dm / sqrt(12);
    *lo = *hi = g->c[idx[g->n - 1]].x[q];
    for (int k = 0; k < g->n; k++) {
        double before = s;
        s += g->c[idx[k]].w;
        if (before < 0.025 && s >= 0.025)
            *lo = g->c[idx[k]].x[q];
        if (before < 0.975 && s >= 0.975) {
            *hi = g->c[idx[k]].x[q];
            break;
        }
    }
    *lo -= 2 * quant;
    *hi += 2 * quant;
}

/* Fills e from the posterior: crossings, onset, plateau check. Every +- is a quarter of a central
 * 95 % interval, so center +- 2 se is that interval. */
static void report(const struct post *g, struct ad_edge *e)
{
    double mean[QK_Q], var[QK_Q], lo[QK_Q], hi[QK_Q];
    moments(g, mean, var);
    for (int q = 0; q < QK_Q; q++)
        interval(g, q, &lo[q], &hi[q]);
    double pp = 0, ph = 0, pm1 = 0, pm2 = 0, edge_mass = 0;
    for (int k = 0; k < g->n; k++) {
        const struct cell *c = &g->c[k];
        if (c->i2 == QK_M - 1 || c->i1 == 0)
            edge_mass += c->w;
        if (!c->plateau)
            continue;
        pp += c->w;
        ph += c->w * qk_h[c->jh];
        pm1 += c->w * (g->m0 + c->i1 * g->dm);
        pm2 += c->w * (g->m0 + c->i2 * g->dm);
    }
    e->onset_ns = llround((lo[Q20] + hi[Q20]) / 2);
    e->onset_se_ns = llround((hi[Q20] - lo[Q20]) / 4);
    e->p90_ns = llround(mean[Q10]);
    e->p10_ns = llround(mean[Q90]);
    e->plateau_p = pp;
    e->clipped = edge_mass > 0.2;
    double l50 = lo[Q50], h50 = hi[Q50];
    if (pp >= QK_PLATEAU_P) {
        l50 = fmin(lo[Q20], l50);
        h50 = fmax(hi[Q80], h50);
        e->plateau = 1;
        e->plateau_pct = (int)lround(100 * ph / pp);   /* B share on the plateau */
        e->plateau_from_ns = llround(pm1 / pp);
        e->plateau_to_ns = llround(pm2 / pp);
    }
    e->p50_ns = llround((l50 + h50) / 2);
    e->se_ns = llround((h50 - l50) / 4);
    e->grid_step_ns = (long long)g->dm;
}

static void edge(struct qsearch *s, int a, long long lo, int b, long long hi)
{
    const struct ad_params *p = s->p;
    struct ad_result *r = s->r;
    if (r->n_edges == AD_MAX_EDGES)
        return;
    static struct post g;
    static struct cand cd;
    double half = (double)p->coarse_step_ns;  /* a noisy coarse shot can put the edge one step off */
    double from = (double)lo - half, to = (double)hi + half;
    post_init(&g, from, to);
    for (int k = 0; k < s->n; k++)  /* earlier shots within reach of this edge */
        if (s->x[k] >= from - 2 * half && s->x[k] <= to + 2 * half && (s->cls[k] == a || s->cls[k] == b))
            update(&g, (double)s->x[k], s->cls[k] == a, s->cls[k] == b, 0);

    double mean[QK_Q], var[QK_Q];
    refresh(&g);
    memcpy(mean, g.mean, sizeof mean);
    memcpy(var, g.var, sizeof var);
    for (int shot = 0; shot < p->shots_per_edge; shot++) {
        double t2 = (double)p->se_target_ns * p->se_target_ns;
        if (p->se_target_ns > 0 && var[Q20] <= t2 && var[Q50] <= t2)
            break;
        /* candidates across the transition as the posterior sees it now */
        double c0 = fmax(from, mean[Q10] - 2 * sqrt(var[Q10])), c1 = fmin(to, mean[Q90] + 2 * sqrt(var[Q90]));
        if (c1 - c0 < 2 * g.dm) {
            c0 = fmax(from, (c0 + c1) / 2 - g.dm);
            c1 = fmin(to, c0 + 2 * g.dm);
        }
        /* Every other shot asks "is there a plateau?" while the answer is open: over the whole range
         * and whatever it costs, or it would never go where the model believes all shots are B. */
        double pm = g.pmass;
        int ask = (shot & 1) && pm > QK_ASK_LO && pm < QK_ASK_HI;
        if (ask) {
            c0 = from;
            c1 = to;
        }
        /* Once a plateau is likely, its 50 % point is a range from x20 to x80 whatever is done, so
         * the shots go to x20 and x80. */
        double wt[QK_TARGETS] = { 1, 1 - pm, 1 };
        double now = target_var(var, wt), best = -1, best_x = mean[Q50];
        double xs[QK_LANES], val[QK_LANES], pl[QK_LANES];
        for (int l = 0; l < QK_LANES; l++) {  /* lanes past the last candidate repeat it, unused */
            int c = l < QK_CANDIDATES ? l : QK_CANDIDATES - 1;
            xs[l] = c0 + (c1 - c0) * c / (QK_CANDIDATES - 1);
        }
        cand_at(&cd, &g, xs);
        cand_eval(&g, &cd, mean, wt, ask, val, pl);
        for (int c = 0; c < QK_CANDIDATES; c++) {
            double gain = ask ? val[c] : now - val[c];
            double cost = ask ? 1 : pl[c] * shot_cost(p, a) + (1 - pl[c]) * shot_cost(p, b);
            if (gain / cost > best) {
                best = gain / cost;
                best_x = xs[c];
            }
        }
        long long d = snap_q(p, best_x);
        int c = take(s, d, &r->band_shots);
        if (c < 0)
            break;
        if (c == a || c == b)
            update(&g, (double)d, c == a, c == b, 1);
        memcpy(mean, g.mean, sizeof mean);
        memcpy(var, g.var, sizeof var);
    }
    struct ad_edge *e = &r->edges[r->n_edges++];
    *e = (struct ad_edge){ .left = a, .right = b, .lo_ns = lo, .hi_ns = hi };
    report(&g, e);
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
