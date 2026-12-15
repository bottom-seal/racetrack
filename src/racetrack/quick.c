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
 * Speed (the search's CPU time is on racetrack's critical path, between shots): the cells are kept
 * as arrays (one per field), the crossing table is shared by edges with the same grid step, update()
 * computes the moments in its pruning pass, and the intervals use a radix sort. The placement does
 * not visit the cells once per candidate: a shot's B probability is linear in the two Phi values of
 * its cell, Phi((x - m1) / s) and Phi((x - m2) / s), so every sum the placement needs (mass, mass x
 * d and mass x d^2 of the outcome B, for each target crossing and for "plateau") is a sum over the
 * 48 x 5 (m, s) pairs of Phi times that pair's share of the cells. One pass over the cells (bins(),
 * only the sums the step needs)
 * fills the 240 shares (folded into update()'s normalize pass when it can guess the step); each
 * candidate then costs 240 x 8 multiply-adds instead of a pass over up to 28440 cells. update()'s
 * passes run on two threads, half the cells each (one helper, spin-then-block). Same quantities
 * as summing cell by cell, rounded differently: the gains differ in the last bits, so on a near-tie
 * a shot could go to the other candidate (on the host test races, 1400 searches: same shots and
 * estimates as summing cell by cell, every one). Pruned cells keep w = 0 until a quarter of the
 * cells are pruned (compact()); zeros change no sum.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adaptive.h"

#define QK_M 48             /* grid points for m1, m2 */
#define QK_S 5              /* grid points for s */
#define QK_H 5              /* grid points for h */
#define QK_MS (QK_M * QK_S) /* (m, s) pairs: the Phi values a delay needs */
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

static const int qk_target[] = { Q20, Q50, Q80 };   /* what the placement tries to pin down */
#define QK_TARGETS (int)(sizeof qk_target / sizeof qk_target[0])

/* What bins() sums per (m, s) pair, each weighted by the cell's mass and its share of that pair:
 * mass of plateau cells, mass, mass x d and mass x d^2 for each target (d = x - mean). A step needs
 * only a range of them: a plateau question [B_PLAT, B_W], a variance step [B_W, B_N). */
enum { B_PLAT, B_W, B_D1, B_D2 = B_D1 + QK_TARGETS, B_N = B_D2 + QK_TARGETS };
#define B_ASK_LO B_PLAT
#define B_ASK_HI B_D1
#define B_VAR_LO B_W
#define B_VAR_HI B_N

/* The posterior on the grid: cell k has steps at m[i1] <= m[i2] (i1 == i2: one probit step),
 * s = qk_sigma[js], h = qk_h[jh] (the B share between the steps), crossing delays x[q][k] and
 * posterior mass w[k]. One array per field, so the passes over the cells read only what they use. */
struct post {
    double m0, dm;                   /* m grid: m0 + i dm */
    int n;                           /* cells 0 .. n-1; a pruned one has w 0 until compact() */
    int dead;                        /* of them pruned */
    double w[QK_CELLS];
    float x[QK_Q][QK_CELLS];
    float h[QK_CELLS];               /* qk_h[jh], 1 for one step */
    unsigned short k1[QK_CELLS], k2[QK_CELLS];   /* i1 * QK_S + js, i2 * QK_S + js: index into t */
    unsigned char i1[QK_CELLS], i2[QK_CELLS], jh[QK_CELLS];
    unsigned char plateau[QK_CELLS]; /* two steps with a flat stretch between them */
    double t[QK_MS];                 /* Phi((x - m) / s) at the delay set by at() */
    double mean[QK_Q], var[QK_Q];    /* moments() of the live cells, kept current by update() */
    double pmass;                    /* plateau mass of the live cells, likewise */
    double bin[QK_MS][B_N];          /* bins(): each (m, s) pair's share */
    double bin2[QK_MS][B_N];         /* update(): the helper thread's half, added to bin */
    double tot[B_N];                 /* bins(): the same sums over all cells, unweighted by share */
    int bins_for;                    /* bin and tot are for: 1 a plateau question, 0 a variance step, -1 none */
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
    int n = 0;
    for (int i1 = 0; i1 < QK_M; i1++)
        for (int i2 = i1; i2 < QK_M; i2++)
            for (int js = 0; js < QK_S; js++)
                for (int jh = 0; jh < (i1 == i2 ? 1 : QK_H); jh++, n++) {
                    g->i1[n] = (unsigned char)i1;
                    g->i2[n] = (unsigned char)i2;
                    g->jh[n] = (unsigned char)jh;
                    g->k1[n] = (unsigned short)(i1 * QK_S + js);
                    g->k2[n] = (unsigned short)(i2 * QK_S + js);
                    g->w[n] = i1 == i2 ? w1 : w2;
                    g->h[n] = i1 == i2 ? 1.0f : (float)qk_h[jh];
                    g->plateau[n] = i1 != i2 && (i2 - i1) * g->dm - 4 * qk_sigma[js] >= QK_PLATEAU_NS;
                    for (int q = 0; q < QK_Q; q++)
                        g->x[q][n] = (float)(from + i1 * g->dm + qk_sigma[js] * z[i2 - i1][js][jh][q]);
                }
    g->n = n;
    g->dead = 0;
    g->bins_for = -1;
}

/* t[i * QK_S + j] = Phi((x - m_i) / s_j). */
static void phi_at(const struct post *g, double x, double t[QK_MS])
{
    for (int i = 0; i < QK_M; i++)
        for (int j = 0; j < QK_S; j++)
            t[i * QK_S + j] = phi((x - (g->m0 + i * g->dm)) / qk_sigma[j]);
}

/* Drops the pruned cells (w 0) for good. Until then they only add zeros to every sum, which
 * changes no sum, so when this runs makes no difference to the numbers. */
static void compact(struct post *g)
{
    int n = 0;
    for (int k = 0; k < g->n; k++) {
        if (g->w[k] == 0)
            continue;
        g->w[n] = g->w[k];
        for (int q = 0; q < QK_Q; q++)
            g->x[q][n] = g->x[q][k];
        g->h[n] = g->h[k];
        g->k1[n] = g->k1[k];
        g->k2[n] = g->k2[k];
        g->i1[n] = g->i1[k];
        g->i2[n] = g->i2[k];
        g->jh[n] = g->jh[k];
        g->plateau[n] = g->plateau[k];
        n++;
    }
    g->n = n;
    g->dead = 0;
}

static inline void bin_add(const struct post *g, int k, double w, const double ref[QK_TARGETS], double tot[B_N],
                           double (*bin)[B_N], int lo, int hi);

/* A helper thread for update(): pool_run(fn) runs fn(0) on the caller and fn(1) on the helper, and
 * returns when both are done. Between shots only. Each side spins up to QK_SPIN_US for the other
 * before it blocks on a condvar: update() hands off twice in a row, and a condvar wake-up can cost
 * as much as a half pass. If the helper can't be started, or with pool_one (racetrack -Z threads),
 * the caller runs both halves itself: the same numbers, only slower. */
#define QK_SPIN_US 50

static void (*pool_fn)(int b);
static int pool_one;  /* ad_params.one_thread of the running search */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t go, done;
    atomic_uint gen;       /* bumped per job */
    atomic_int pending;    /* the helper's half not finished yet */
    atomic_int helper_asleep, caller_asleep;
    int started;           /* 1 = helper running, -1 = failed to start */
} pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, 0, 0 };

static double spin_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void *helper(void *arg)
{
    (void)arg;
    unsigned seen = 0;
    for (;;) {
        double until = spin_now_us() + QK_SPIN_US;
        while (atomic_load(&pool.gen) == seen && spin_now_us() < until) {
        }
        if (atomic_load(&pool.gen) == seen) {
            pthread_mutex_lock(&pool.mu);
            atomic_store(&pool.helper_asleep, 1);  /* before the check: pool_run() sees one or the other */
            while (atomic_load(&pool.gen) == seen)
                pthread_cond_wait(&pool.go, &pool.mu);
            atomic_store(&pool.helper_asleep, 0);
            pthread_mutex_unlock(&pool.mu);
        }
        seen = atomic_load(&pool.gen);
        pool_fn(1);
        atomic_store(&pool.pending, 0);
        if (atomic_load(&pool.caller_asleep)) {
            pthread_mutex_lock(&pool.mu);
            pthread_cond_signal(&pool.done);
            pthread_mutex_unlock(&pool.mu);
        }
    }
    return NULL;
}

static void pool_run(void (*fn)(int b))
{
    pool_fn = fn;
    if (pool_one) {
        fn(0);
        fn(1);
        return;
    }
    if (pool.started == 0) {
        pthread_attr_t attr;
        pthread_t tid;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pool.started = pthread_create(&tid, &attr, helper, NULL) == 0 ? 1 : -1;
        pthread_attr_destroy(&attr);
    }
    if (pool.started < 0) {
        fn(0);
        fn(1);
        return;
    }
    atomic_store(&pool.pending, 1);
    atomic_fetch_add(&pool.gen, 1);
    if (atomic_load(&pool.helper_asleep)) {
        pthread_mutex_lock(&pool.mu);
        pthread_cond_signal(&pool.go);
        pthread_mutex_unlock(&pool.mu);
    }
    fn(0);
    double until = spin_now_us() + QK_SPIN_US;
    while (atomic_load(&pool.pending) && spin_now_us() < until) {
    }
    if (atomic_load(&pool.pending)) {
        pthread_mutex_lock(&pool.mu);
        atomic_store(&pool.caller_asleep, 1);
        while (atomic_load(&pool.pending))
            pthread_cond_wait(&pool.done, &pool.mu);
        atomic_store(&pool.caller_asleep, 0);
        pthread_mutex_unlock(&pool.mu);
    }
}

/* One update(), shared with the helper: half b of the cells is [b n / 2, (b + 1) n / 2). */
static struct {
    struct post *g;
    int nleft, nright, stats, bins_for;
    double s, ref[QK_TARGETS];
    struct {
        double s, sw, m[QK_Q], m2[QK_Q], pm, tot[B_N];
        int dead;
    } part[2];
} up;

/* Pass 1: the likelihood of the shot into w, and its sum. */
static void up_pass1(int b)
{
    struct post *g = up.g;
    int lo = (int)((long)g->n * b / 2), hi = (int)((long)g->n * (b + 1) / 2);
    double s = 0;
    for (int k = lo; k < hi; k++) {
        /* probability of a B shot in cell k; 1 - h in float */
        double p = QK_LAPSE / 2 + (1 - QK_LAPSE) * (g->h[k] * g->t[g->k1[k]] + (1 - g->h[k]) * g->t[g->k2[k]]);
        double w = g->w[k];
        for (int i = 0; i < up.nleft; i++)   /* counts are 0 or 1: no pow() */
            w *= 1 - p;
        for (int i = 0; i < up.nright; i++)
            w *= p;
        g->w[k] = w;
        s += w;
    }
    up.part[b].s = s;
}

/* Pass 2: normalize and prune (w = 0), and in the same pass the moments, the plateau mass and the
 * bins of what is left. */
static void up_pass2(int b)
{
    struct post *g = up.g;
    int lo = (int)((long)g->n * b / 2), hi = (int)((long)g->n * (b + 1) / 2), dead = 0;
    double sw = 0, m[QK_Q] = { 0 }, m2[QK_Q] = { 0 }, pm = 0, tot[B_N] = { 0 }, s = up.s;
    double (*bin)[B_N] = b ? g->bin2 : g->bin;
    for (int k = lo; k < hi; k++) {
        if (g->w[k] == 0)
            continue;
        double w = g->w[k] / s;
        if (w < QK_PRUNE) {
            g->w[k] = 0;
            dead++;
            continue;
        }
        g->w[k] = w;
        if (!up.stats)
            continue;
        sw += w;
        for (int q = 0; q < QK_Q; q++) {
            m[q] += w * g->x[q][k];
            m2[q] += w * (double)g->x[q][k] * g->x[q][k];
        }
        if (g->plateau[k])
            pm += w;
        if (up.bins_for == 1)
            bin_add(g, k, w, up.ref, tot, bin, B_ASK_LO, B_ASK_HI);
        else if (up.bins_for == 0)
            bin_add(g, k, w, up.ref, tot, bin, B_VAR_LO, B_VAR_HI);
    }
    up.part[b].sw = sw;
    up.part[b].pm = pm;
    up.part[b].dead = dead;
    memcpy(up.part[b].m, m, sizeof m);
    memcpy(up.part[b].m2, m2, sizeof m2);
    memcpy(up.part[b].tot, tot, sizeof tot);
}

/* stats = 0: leave g->mean, var, pmass stale (the caller refresh()es after a batch of updates).
 * With stats, bins_for = 1 or 0 also fills the bins for the next step (as bins() would, with d
 * taken from the mean before this update: the placement's sums do not depend on that reference),
 * -1 leaves them stale. Each pass runs on two threads, a half of the cells each; the halves' sums
 * are added at the end (so rounded differently from one pass over all cells). */
static void update(struct post *g, double x, int nleft, int nright, int stats, int bins_for)
{
    phi_at(g, x, g->t);
    if (!stats)
        bins_for = -1;
    up.g = g;
    up.nleft = nleft;
    up.nright = nright;
    up.stats = stats;
    up.bins_for = bins_for;
    if (bins_for >= 0) {
        for (int t = 0; t < QK_TARGETS; t++)
            up.ref[t] = g->mean[qk_target[t]];
        memset(g->bin, 0, sizeof g->bin);
        memset(g->bin2, 0, sizeof g->bin2);
    }
    pool_run(up_pass1);
    up.s = up.part[0].s + up.part[1].s;
    pool_run(up_pass2);
    g->dead += up.part[0].dead + up.part[1].dead;
    if (bins_for >= 0) {
        int lo = bins_for ? B_ASK_LO : B_VAR_LO, hi = bins_for ? B_ASK_HI : B_VAR_HI;
        for (int b = 0; b < QK_MS; b++)
            for (int j = lo; j < hi; j++)
                g->bin[b][j] += g->bin2[b][j];
        for (int j = 0; j < B_N; j++)
            g->tot[j] = up.part[0].tot[j] + up.part[1].tot[j];
    }
    g->bins_for = bins_for;
    if (4 * g->dead > g->n)
        compact(g);
    if (!stats)
        return;
    double sw = up.part[0].sw + up.part[1].sw;
    g->pmass = up.part[0].pm + up.part[1].pm;
    for (int q = 0; q < QK_Q; q++) {
        g->mean[q] = (up.part[0].m[q] + up.part[1].m[q]) / sw;
        g->var[q] = (up.part[0].m2[q] + up.part[1].m2[q]) / sw - g->mean[q] * g->mean[q];
        if (g->var[q] < 0)
            g->var[q] = 0;
    }
}

static void moments(const struct post *g, double mean[QK_Q], double var[QK_Q])
{
    double s = 0, m[QK_Q] = { 0 }, m2[QK_Q] = { 0 };
    for (int k = 0; k < g->n; k++) {
        double w = g->w[k];
        s += w;
        for (int q = 0; q < QK_Q; q++) {
            m[q] += w * g->x[q][k];
            m2[q] += w * (double)g->x[q][k] * g->x[q][k];
        }
    }
    for (int q = 0; q < QK_Q; q++) {
        mean[q] = m[q] / s;
        var[q] = m2[q] / s - mean[q] * mean[q];
        if (var[q] < 0)
            var[q] = 0;
    }
}

/* moments() and the plateau mass into g, after post_init() and the seeding. */
static void refresh(struct post *g)
{
    moments(g, g->mean, g->var);
    double s = 0;
    for (int k = 0; k < g->n; k++)
        if (g->plateau[k])
            s += g->w[k];
    g->pmass = s;
}

/* The shares for the placement. A cell's B probability at delay x is
 *     p = l/2 + (1 - l) (h t[k1] + (1 - h) t[k2]),   t = Phi((x - m) / s),
 * so for any per-cell value u:  sum_k w u p = l/2 sum_k w u + (1 - l) sum_b t[b] bin_u[b],  where
 * bin_u[b] = sum of w u h over the cells with k1 == b plus w u (1 - h) over those with k2 == b. */
/* Adds cell k (mass w) to the bins and to tot[], the sums u lo .. hi-1 only; d = x - ref. */
static inline void bin_add(const struct post *g, int k, double w, const double ref[QK_TARGETS], double tot[B_N],
                           double (*bin)[B_N], int lo, int hi)
{
    double u[B_N];
    u[B_PLAT] = g->plateau[k] ? w : 0;
    u[B_W] = w;
    if (hi > B_D1)
        for (int t = 0; t < QK_TARGETS; t++) {
            double d = g->x[qk_target[t]][k] - ref[t];
            u[B_D1 + t] = w * d;
            u[B_D2 + t] = w * d * d;
        }
    double h1 = g->h[k], h2 = 1 - g->h[k];
    double *b1 = bin[g->k1[k]], *b2 = bin[g->k2[k]];
    for (int j = lo; j < hi; j++) {
        tot[j] += u[j];
        b1[j] += h1 * u[j];
    }
    if (h2 != 0)  /* one step: k2 == k1 and h 1 */
        for (int j = lo; j < hi; j++)
            b2[j] += h2 * u[j];
}

/* The bins for a plateau question (ask) or a variance step. */
static void bins(struct post *g, int ask)
{
    double tot[B_N] = { 0 }, ref[QK_TARGETS];
    for (int t = 0; t < QK_TARGETS; t++)
        ref[t] = g->mean[qk_target[t]];
    memset(g->bin, 0, sizeof g->bin);
    for (int k = 0; k < g->n; k++) {
        double w = g->w[k];
        if (w == 0)
            continue;
        if (ask)
            bin_add(g, k, w, ref, tot, g->bin, B_ASK_LO, B_ASK_HI);
        else
            bin_add(g, k, w, ref, tot, g->bin, B_VAR_LO, B_VAR_HI);
    }
    memcpy(g->tot, tot, sizeof tot);
    g->bins_for = ask;
}

/* sum_k w u p for the u lo .. hi-1 of bins(), at the delay whose Phi values are t. */
static void b_sums(const struct post *g, const double t[QK_MS], int lo, int hi, double out[B_N])
{
    double acc[B_N] = { 0 };
    for (int b = 0; b < QK_MS; b++)
        for (int j = lo; j < hi; j++)
            acc[j] += t[b] * g->bin[b][j];
    for (int j = lo; j < hi; j++)
        out[j] = QK_LAPSE / 2 * g->tot[j] + (1 - QK_LAPSE) * acc[j];
}

/* Expected sum of the target variances after one shot at the delay whose Phi values are t;
 * *pa = probability the shot is A. */
static double expected_var(const struct post *g, const double t[QK_MS], const double wt[QK_TARGETS], double *pa)
{
    double b[B_N];
    b_sums(g, t, B_VAR_LO, B_VAR_HI, b);
    double sb = b[B_W], sa = g->tot[B_W] - sb, v = 0;
    for (int k = 0; k < QK_TARGETS; k++) {
        double b1 = b[B_D1 + k], b2 = b[B_D2 + k], a1 = g->tot[B_D1 + k] - b1, a2 = g->tot[B_D2 + k] - b2;
        v += wt[k] * ((sa > 0 ? a2 - a1 * a1 / sa : 0) + (sb > 0 ? b2 - b1 * b1 / sb : 0));
    }
    *pa = sa / (sa + sb);
    return v / (sa + sb);
}

static double entropy(double p)
{
    return p <= 0 || p >= 1 ? 0 : -p * log(p) - (1 - p) * log(1 - p);
}

/* Expected information (nats) one shot at the delay whose Phi values are t gives about "is there a
 * plateau"; *pa as above. */
static double plateau_info(const struct post *g, const double t[QK_MS], double *pa)
{
    double b[B_N];
    b_sums(g, t, B_ASK_LO, B_ASK_HI, b);
    double wp = g->tot[B_PLAT], wn = g->tot[B_W] - wp, wpb = b[B_PLAT], wnb = b[B_W] - wpb;
    double s = wp + wn, pp = wp / s;
    double bp = wp > 0 ? fmin(fmax(wpb / wp, 0), 1) : 0, bn = wn > 0 ? fmin(fmax(wnb / wn, 0), 1) : 0;
    *pa = 1 - (wpb + wnb) / s;
    return entropy(pp * bp + (1 - pp) * bn) - pp * entropy(bp) - (1 - pp) * entropy(bn);
}

static double target_var(const double var[QK_Q], const double wt[QK_TARGETS])
{
    double v = 0;
    for (int t = 0; t < QK_TARGETS; t++)
        v += wt[t] * var[qk_target[t]];
    return v;
}

static double seconds_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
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

/* One shot and its log line; their times go to r->shot_seconds and r->log_seconds, so the search's
 * own time is what is left of r->seconds. */
static int take(struct qsearch *s, long long d, long *phase)
{
    double t0 = seconds_now();
    int c = s->shot(s->arg, d);
    double t1 = seconds_now();
    s->r->shot_seconds += t1 - t0;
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
        s->r->log_seconds += seconds_now() - t1;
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
        key[k] = float_key(g->x[q][k]);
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
    const float *x = g->x[q];
    double s = 0, quant = g->dm / sqrt(12);
    *lo = *hi = x[idx[g->n - 1]];
    for (int k = 0; k < g->n; k++) {
        double before = s;
        s += g->w[idx[k]];
        if (before < 0.025 && s >= 0.025)
            *lo = x[idx[k]];
        if (before < 0.975 && s >= 0.975) {
            *hi = x[idx[k]];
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
        double w = g->w[k];
        if (g->i2[k] == QK_M - 1 || g->i1[k] == 0)
            edge_mass += w;
        if (!g->plateau[k])
            continue;
        pp += w;
        ph += w * qk_h[g->jh[k]];
        pm1 += w * (g->m0 + g->i1[k] * g->dm);
        pm2 += w * (g->m0 + g->i2[k] * g->dm);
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
    double half = (double)p->coarse_step_ns;  /* a noisy coarse shot can put the edge one step off */
    double from = (double)lo - half, to = (double)hi + half;
    post_init(&g, from, to);
    for (int k = 0; k < s->n; k++)  /* earlier shots within reach of this edge */
        if (s->x[k] >= from - 2 * half && s->x[k] <= to + 2 * half && (s->cls[k] == a || s->cls[k] == b))
            update(&g, (double)s->x[k], s->cls[k] == a, s->cls[k] == b, 0, -1);

    double mean[QK_Q], var[QK_Q];
    refresh(&g);
    g.bins_for = -1;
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
        if (g.bins_for != ask)  /* update() guessed the step wrong, or there was none */
            bins(&g, ask);
        for (int c = 0; c < QK_CANDIDATES; c++) {
            double x = c0 + (c1 - c0) * c / (QK_CANDIDATES - 1), t[QK_MS], pa;
            phi_at(&g, x, t);
            double gain = ask ? plateau_info(&g, t, &pa) : now - expected_var(&g, t, wt, &pa);
            double cost = ask ? 1 : pa * shot_cost(p, a) + (1 - pa) * shot_cost(p, b);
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
            /* the bins for the next step, which asks if odd and the plateau is still open (a guess:
             * its pmass is the one after this update) */
            update(&g, (double)d, c == a, c == b, 1,
                   shot + 1 == p->shots_per_edge ? -1 : ((shot + 1) & 1) && g.pmass > QK_ASK_LO && g.pmass < QK_ASK_HI);
        memcpy(mean, g.mean, sizeof mean);
        memcpy(var, g.var, sizeof var);
    }
    compact(&g);
    struct ad_edge *e = &r->edges[r->n_edges++];
    *e = (struct ad_edge){ .left = a, .right = b, .lo_ns = lo, .hi_ns = hi };
    report(&g, e);
}

int ad_search_quick(const struct ad_params *p, ad_shot_fn shot, void *arg, struct ad_result *r)
{
    struct qsearch s = { p, shot, arg, r, NULL, NULL, 0, 0 };
    double t0 = seconds_now();
    memset(r, 0, sizeof *r);
    phi_init();
    pool_one = p->one_thread;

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
