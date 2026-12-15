/*
 * racetrack.h: the sweep (racetrack.c), shared by the command line and /dev/racetrack (device.c).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RACETRACK_H
#define RACETRACK_H

#include <signal.h>
#include <stdio.h>

#include "opts.h"
#include "racetrack/marker_proto.h"

/* A shot's class is the target's outcome (enum rt_result), CRASH when the target died. Names come
 * from rt_result_names[]. */
enum shot_result {
    SHOT_OK = RT_OK, SHOT_LOST = RT_LOST, SHOT_NOWAKE = RT_NOWAKE, SHOT_CRASH = RT_CRASH,
    SHOT_CORRUPT = RT_CORRUPT, SHOT_RESULTS = RT_RESULTS
};
/* Progress and status lines always show the classes below this; later ones only when they occur. */
#define SHOT_ALWAYS_SHOWN (SHOT_CRASH + 1)
enum inj_status { INJ_OK, INJ_MISS, INJ_TIMEOUT, INJ_STATUSES };

/* Set by SIGINT/SIGTERM. */
extern volatile sig_atomic_t stop_requested;

struct options {
    const char *mode;
    const char *tty;
    const char *csv_path;
    const char *gap1;
    const char *gap2;
    const char *cluster_path;
    const char *target_path;   /* -P: a target program instead of the cluster, NULL = the cluster */
    char *const *target_args;  /* -P: the arguments after --, passed on to it */
    int n_target_args;
    const char *service;       /* -N: the target's service name (default RT_NAME or racetrack-<prog>) */
    const char *label;         /* "cluster" or the target program's name, for messages */
    long long start_ns, stop_ns, step_ns;
    int repeats;
    int daemon;
    int external;  /* -S: slm runs the cluster; only connect and reconnect */
    int hot;       /* hot standby after a crash: 0 off, 1 -H (background spawn), 2+ -HH (safe) */
    int pio;       /* -I pio: PIO injector, wake on GPIO23 */
    int selftest;  /* -T: only run the PIO injector's self-test */
    int calibrate; /* -K: only fire this many shots per delay for the logic analyzer */
    int pio_direct; /* -X: try the PIO FIFO window instead of the firmware for each shot */
    const char *wake_timeout;  /* -W: passed to the spawned cluster as -W (us), NULL = its default */
    unsigned demo_ms;  /* -D: slowed restart for the demo video, 0 = off */
    int fast;          /* -F: harness fast path for restarts (pins check, tight name_open polling) */
    int adaptive;      /* -A: adaptive search (adaptive.c) instead of the uniform sweep */
    int quick;         /* -Q: with -A, the quick search (quick.c) */
    int fast_preset;   /* --fast: -X (with -I pio), -F, -O threads,overlap, -W auto */
    int wake_auto;     /* --fast set wake_timeout (no -W given) */
    unsigned opt_mask; /* the optimizations asked for (-F, -O, --fast, minus -Z), OPT_BIT() (opts.h) */
    const char *cmdline;       /* racetrack's own command line, for the result files */
    long long resolution_ns;   /* -R: bisection target with -A */
    const char *summary_path;  /* -J: also write the -A summary here */
};

struct shot {
    enum shot_result result;
    enum inj_status inj;
    int has_pi_delay;
    long long pi_delay_ns;
};

struct counts {
    int result[SHOT_RESULTS];
    int inj[INJ_STATUSES];
};

/* Time from the end of a crashed shot (failed MsgSend, injector reply collected) to the connect to a
 * new cluster, which is ready by then; over all crashes of a sweep. With -H: to the standby's reply
 * to RT_ACTIVATE (its wake interrupt attached), when it is just as ready. */
struct restarts {
    int n;
    long long min_us, max_us, sum_us;
};

/* Called after every recorded shot; a nonzero return ends the sweep. */
typedef int (*shot_fn)(void *arg, long long delay_ns, const struct shot *s);

/* The CSV mode column: -m, or the target's name if a -P target got no -m. */
const char *mode_tag(const struct options *o);

/* Whether optimization k (opts.h) is in effect for this run. */
int opt_on(const struct options *o, enum rt_opt k);

/* The two comment lines every result file starts with: "# racetrack <version> <argv>" and
 * "# optimizations on: ... | off: ...". */
void write_run_header(FILE *f, const struct options *o);

/* Starts a cluster in o->mode (or the -P target), sweeps, stops the cluster. With o->external it only connects to the
 * cluster slm runs, reconnects after each crash, and leaves the cluster running at the end.
 * Returns -1 if the cluster did not start, 1 if the sweep ended early, 0 if it ran to the end.
 * restarts may be NULL. */
int run_sweep(const struct options *o, shot_fn on_shot, void *arg, struct counts *total,
              struct restarts *restarts);

/* Serves /dev/racetrack until a signal arrives. The injector must already be set up. */
int device_run(const struct options *o);

#endif
