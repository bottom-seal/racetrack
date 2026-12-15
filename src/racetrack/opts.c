/*
 * opts.c: racetrack's switchable optimizations (see opts.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "opts.h"

#include <stdio.h>
#include <string.h>

const char *const rt_opt_names[OPT_COUNT] = { "pincheck", "poll", "nocore", "overlap", "threads" };

int opt_parse(const char *list, unsigned *mask, char *bad, size_t bad_size)
{
    unsigned m = 0;
    const char *p = list;
    for (;;) {
        size_t len = strcspn(p, ",");
        int k = 0;
        while (k < OPT_COUNT && !(strlen(rt_opt_names[k]) == len && strncmp(p, rt_opt_names[k], len) == 0))
            k++;
        if (k == OPT_COUNT) {
            if (bad && bad_size) {
                size_t n = len < bad_size - 1 ? len : bad_size - 1;
                memcpy(bad, p, n);
                bad[n] = '\0';
            }
            return -1;
        }
        m |= OPT_BIT(k);
        if (p[len] == '\0')
            break;
        p += len + 1;
    }
    *mask = m;
    return 0;
}

unsigned opt_resolve(int fast, int preset, unsigned on, unsigned off)
{
    unsigned m = on;
    if (fast)
        m |= OPT_F_MASK;
    if (preset)
        m |= OPT_ALL_MASK;
    return m & ~off & OPT_ALL_MASK;
}

static int needs_quick(enum rt_opt k)
{
    return k == OPT_OVERLAP || k == OPT_THREADS;
}

int opt_active(unsigned mask, int quick, enum rt_opt k)
{
    return (mask & OPT_BIT(k)) && (quick || !needs_quick(k));
}

/* Appends to buf, never past size. */
static void put(char *buf, size_t size, const char *s)
{
    size_t used = strlen(buf);
    if (used + 1 < size)
        snprintf(buf + used, size - used, "%s", s);
}

const char *opt_hot_name(int hot)
{
    return hot <= 0 ? "hot-standby" : hot == 1 ? "hot-standby(background)" : "hot-standby(safe)";
}

char *opt_describe(char *buf, size_t size, unsigned mask, int quick, int pio_direct, const char *wake_us,
                   int wake_auto, int hot)
{
    char w[48];
    if (size == 0)
        return buf;
    buf[0] = '\0';
    put(buf, size, "optimizations on:");
    int n_on = 0;
    if (pio_direct) {
        put(buf, size, " -X");
        n_on++;
    }
    if (wake_us) {
        snprintf(w, sizeof w, " -W %s%s", wake_us, wake_auto ? " (auto)" : "");
        put(buf, size, w);
        n_on++;
    }
    for (int k = 0; k < OPT_COUNT; k++)
        if (opt_active(mask, quick, (enum rt_opt)k)) {
            put(buf, size, " ");
            put(buf, size, rt_opt_names[k]);
            n_on++;
        }
    if (hot > 0) {
        put(buf, size, " ");
        put(buf, size, opt_hot_name(hot));
        n_on++;
    }
    if (n_on == 0)
        put(buf, size, " none");
    put(buf, size, " | off:");
    if (!pio_direct)
        put(buf, size, " -X");
    if (!wake_us)
        put(buf, size, " -W");
    for (int k = 0; k < OPT_COUNT; k++)
        if (!opt_active(mask, quick, (enum rt_opt)k)) {
            put(buf, size, " ");
            put(buf, size, rt_opt_names[k]);
            if (mask & OPT_BIT(k))
                put(buf, size, " (no -Q)");
        }
    if (hot <= 0) {
        put(buf, size, " ");
        put(buf, size, opt_hot_name(0));
    }
    if (n_on == OPT_COUNT + 3)
        put(buf, size, " none");
    return buf;
}

long long opt_auto_wake_us(long long stop_ns)
{
    long long us = (stop_ns + 999) / 1000 + 50;
    return (us + 99) / 100 * 100;
}
