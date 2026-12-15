/*
 * opts.h: racetrack's optimizations with a side effect, each switchable. The defaults are faithful:
 * without an option racetrack runs as the un-optimized original. -F turns on the three restart
 * items, -O name,... turns on single ones, --fast is the preset (-X, -F, -O threads,overlap, -W auto)
 * and -Z name,... turns single ones off again after all of these. Hot standby (-H, -HH) is a separate
 * choice like -X and -W: not nameable in -O/-Z and never part of --fast, only recorded in the header
 * line. Pure C, no QNX: test/opts_test.c checks it on the host.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPTS_H
#define OPTS_H

#include <stddef.h>

enum rt_opt {
    OPT_PINCHECK,  /* the marker library skips gpio-rp1 when the pins are already set up */
    OPT_POLL,      /* racetrack polls name_open() every 50 us (busy) instead of 1, 2, 4 ms sleeps */
    OPT_NOCORE,    /* RLIMIT_CORE 0 for the target, no core dump */
    OPT_OVERLAP,   /* -Q: the next shot is computed while the restarter thread restarts the target */
    OPT_THREADS,   /* -Q: the model update on two threads (spin, then block) */
    OPT_COUNT
};

#define OPT_BIT(k)   (1u << (k))
#define OPT_F_MASK   (OPT_BIT(OPT_PINCHECK) | OPT_BIT(OPT_POLL) | OPT_BIT(OPT_NOCORE))
#define OPT_ALL_MASK (OPT_BIT(OPT_COUNT) - 1)

extern const char *const rt_opt_names[OPT_COUNT];

/* Parses a list ("poll,threads") into a bit mask, OPT_BIT(enum rt_opt) per name. Returns 0, or -1
 * for an empty or unknown name, which is copied to bad (may be NULL). */
int opt_parse(const char *list, unsigned *mask, char *bad, size_t bad_size);

/* The optimizations asked for: -F's items, --fast's (all), -O's, minus -Z's. */
unsigned opt_resolve(int fast, int preset, unsigned on, unsigned off);

/* Whether optimization k is in effect: asked for, and for overlap and threads -Q given. */
int opt_active(unsigned mask, int quick, enum rt_opt k);

/* The line recorded in every result file, e.g.
 * "optimizations on: -X -W 100 (auto) pincheck poll nocore overlap threads hot-standby(safe) | off: none"
 * pio_direct: -X given; wake_us: -W, NULL = the cluster's default (20 ms); wake_auto: --fast set it;
 * hot: 0 off, 1 -H (next standby spawned in the background), 2 or more -HH (safe: waited for).
 * An item asked for that does not apply (overlap without -Q) is listed off with the reason. */
char *opt_describe(char *buf, size_t size, unsigned mask, int quick, int pio_direct, const char *wake_us,
                   int wake_auto, int hot);

/* The header's name for hot standby: "hot-standby(background)" (-H), "hot-standby(safe)" (-HH), or
 * "hot-standby" when off (hot 0). */
const char *opt_hot_name(int hot);

/* --fast without -W: the last delay + 50 us, rounded up to 100 us. */
long long opt_auto_wake_us(long long stop_ns);

#endif
