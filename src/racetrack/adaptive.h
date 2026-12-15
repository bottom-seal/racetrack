/*
 * adaptive.h: the adaptive race hunter (racetrack -A). Pure search logic, no hardware: it asks a
 * callback for one shot at a delay and gets the shot's class back. racetrack.c runs real shots,
 * test/adaptive_test.c runs a simulated race on the host.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ADAPTIVE_H
#define ADAPTIVE_H

#include <stdio.h>

#define AD_CLASSES   5    /* a class is a small int 0..AD_CLASSES-1 (racetrack: enum shot_result) */
#define AD_MAX_EDGES 32
#define AD_MAX_GRID  33   /* band_points upper limit */

/* One shot at delay_ns: returns its class, or -1 to stop the search (stop request, dead cluster). */
typedef int (*ad_shot_fn)(void *arg, long long delay_ns);

struct ad_params {
    long long start_ns, stop_ns;
    long long coarse_step_ns;   /* coarse pass spacing */
    int coarse_shots;           /* shots per coarse point */
    long long resolution_ns;    /* bisect until the bracket is this narrow */
    long long quantum_ns;       /* injector step: every probed delay is a multiple of it */
    int k;                      /* shots per bisection probe */
    int band_points;            /* grid points across a transition band */
    int band_shots;             /* shots per grid point where the outcome changes (k elsewhere) */
    /* ad_search_quick() only: */
    int shots_per_edge;         /* placement shots per edge after the coarse pass */
    long long se_target_ns;     /* stop an edge once sd(mu) is this small (0 = use all its shots) */
    double cost_ms[AD_CLASSES]; /* what a shot of each class costs (e.g. CRASH ~10 ms); 0 = 1 ms */
    int one_thread;             /* ad_search_quick(): the model update on the calling thread only (the
                                 * same numbers: the same halves, added the same way) */
    int quick;                  /* the summary describes ad_search_quick() */
    const char *const *names;   /* class names for the log and the summary */
    FILE *log;                  /* one line per probe point, may be NULL */
};

/* Defaults for everything but start/stop/names/log. */
void ad_defaults(struct ad_params *p);

/* A transition from class left to class right. p50 is where the fraction of left-class shots
 * crosses 50 %, p90/p10 where it crosses 90 % and 10 % (p90 <= p50 <= p10). */
struct ad_edge {
    int left, right;
    long long lo_ns, hi_ns;     /* final bisection bracket */
    long long p90_ns, p50_ns, p10_ns;
    long long se_ns;            /* standard error of p50 (for a sharp edge: +- grid_step_ns / 2) */
    long long grid_step_ns;     /* spacing of the last band grid */
    int sharp;                  /* < 2 mixed grid points: the width is only an upper bound */
    int clipped;                /* the 90 % or 10 % level was not reached inside the grid */
    /* ad_search_quick() only: */
    long long onset_ns, onset_se_ns;   /* where the right class first reaches 20 % */
    double plateau_p;           /* posterior mass of a plateau: a flat stretch >= 1 us between two steps */
    int plateau;                /* plateau_p >= 0.2: p50 +- 2 se spans onset .. end of the plateau */
    int plateau_pct;            /* right-class share on the plateau */
    long long plateau_from_ns, plateau_to_ns;
};

struct ad_zone {
    int cls;
    long long from_ns, to_ns;
};

struct ad_result {
    struct ad_edge edges[AD_MAX_EDGES];
    int n_edges;
    struct ad_zone zones[AD_MAX_EDGES + 1];
    int n_zones;
    long shots, coarse_shots, bisect_shots, band_shots;
    double seconds;
    double shot_seconds, log_seconds;   /* ad_search_quick() only: of seconds, in the shot callback
                                         * and writing log lines; the rest is the search's own CPU */
    int stopped;                /* the callback asked to stop; the result is partial */
};

/* Runs the search. Returns 0 when done, 1 when stopped early. */
int ad_search(const struct ad_params *p, ad_shot_fn shot, void *arg, struct ad_result *r);

/* The quick search (quick.c): one shot per coarse point, then shots_per_edge shots per edge placed
 * where they tell the most about the edge per ms of cost_ms. Same result layout; the band shots are
 * the placement shots. Returns 0 when done, 1 when stopped early. */
int ad_search_quick(const struct ad_params *p, ad_shot_fn shot, void *arg, struct ad_result *r);

/* Shots a uniform sweep with the same resolution and k shots per point would take. */
long ad_uniform_shots(const struct ad_params *p);

/* Human-readable summary: zones, transition bands, shots used, comparison with a uniform sweep. */
void ad_print_summary(FILE *f, const struct ad_params *p, const struct ad_result *r);

#endif
