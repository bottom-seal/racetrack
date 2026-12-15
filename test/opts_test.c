/*
 * opts_test.c: racetrack's -O / -Z / --fast logic (src/racetrack/opts.c) on the host.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "opts.h"

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("  FAIL: %s\n", what);
        failures++;
    }
}

static void check_str(const char *got, const char *want, const char *what)
{
    if (strcmp(got, want) != 0) {
        printf("  FAIL: %s\n    got  '%s'\n    want '%s'\n", what, got, want);
        failures++;
    }
}

int main(void)
{
    unsigned m = 12345;
    char bad[16], buf[256];

    check(opt_parse("poll", &m, bad, sizeof bad) == 0 && m == OPT_BIT(OPT_POLL), "parse one name");
    check(opt_parse("threads,pincheck,nocore", &m, bad, sizeof bad) == 0 &&
              m == (OPT_BIT(OPT_THREADS) | OPT_BIT(OPT_PINCHECK) | OPT_BIT(OPT_NOCORE)), "parse a list");
    check(opt_parse("pincheck,poll,nocore,overlap,threads", &m, bad, sizeof bad) == 0 && m == OPT_ALL_MASK,
          "parse all names");
    check(opt_parse("poll,poll", &m, bad, sizeof bad) == 0 && m == OPT_BIT(OPT_POLL), "a name twice");
    m = 77;
    check(opt_parse("poll,bogus", &m, bad, sizeof bad) == -1 && strcmp(bad, "bogus") == 0 && m == 77,
          "unknown name: error, named, mask untouched");
    check(opt_parse("", &m, bad, sizeof bad) == -1 && bad[0] == '\0', "empty list is an error");
    check(opt_parse("poll,", &m, bad, sizeof bad) == -1, "trailing comma is an error");
    check(opt_parse("Poll", &m, bad, sizeof bad) == -1, "names are case-sensitive");
    check(opt_parse("pollx", &m, bad, sizeof bad) == -1 && opt_parse("pol", &m, bad, sizeof bad) == -1,
          "no prefix matches");
    check(opt_parse("averyveryverylongname", &m, bad, sizeof bad) == -1 && strlen(bad) == sizeof bad - 1,
          "a long bad name is cut to fit");

    /* Faithful defaults: nothing asked, nothing on. */
    check(opt_resolve(0, 0, 0, 0) == 0, "defaults: all off");
    check(opt_resolve(1, 0, 0, 0) == OPT_F_MASK, "-F = pincheck poll nocore");
    check(opt_resolve(0, 1, 0, 0) == OPT_ALL_MASK, "--fast = all five");
    check(opt_resolve(1, 0, 0, OPT_BIT(OPT_POLL)) == (OPT_BIT(OPT_PINCHECK) | OPT_BIT(OPT_NOCORE)), "-F -Z poll");
    check(opt_resolve(0, 1, 0, OPT_BIT(OPT_THREADS)) == (OPT_ALL_MASK & ~OPT_BIT(OPT_THREADS)), "--fast -Z threads");
    check(opt_resolve(0, 0, OPT_BIT(OPT_THREADS), 0) == OPT_BIT(OPT_THREADS), "-O threads");
    check(opt_resolve(0, 0, OPT_BIT(OPT_THREADS), OPT_BIT(OPT_THREADS)) == 0, "-Z wins over -O");

    check(!opt_active(OPT_BIT(OPT_THREADS), 0, OPT_THREADS), "threads needs -Q");
    check(opt_active(OPT_BIT(OPT_THREADS), 1, OPT_THREADS), "threads with -Q");
    check(opt_active(OPT_BIT(OPT_POLL), 0, OPT_POLL), "poll without -Q");
    check(!opt_active(0, 1, OPT_OVERLAP), "overlap off by default");

    check_str(opt_describe(buf, sizeof buf, 0, 0, 0, NULL, 0, 0),
              "optimizations on: none | off: -X -W pincheck poll nocore overlap threads hot-standby",
              "describe defaults");
    check_str(opt_describe(buf, sizeof buf, OPT_ALL_MASK, 1, 1, "100", 1, 0),
              "optimizations on: -X -W 100 (auto) pincheck poll nocore overlap threads | off: hot-standby",
              "describe --fast -Q: hot standby stays off");
    check_str(opt_describe(buf, sizeof buf, OPT_ALL_MASK, 1, 1, "100", 1, 2),
              "optimizations on: -X -W 100 (auto) pincheck poll nocore overlap threads hot-standby(safe) | off: none",
              "describe --fast -Q -HH");
    check_str(opt_describe(buf, sizeof buf, opt_resolve(0, 1, 0, OPT_BIT(OPT_POLL)), 0, 1, "20000", 0, 0),
              "optimizations on: -X -W 20000 pincheck nocore | off: poll overlap (no -Q) threads (no -Q) hot-standby",
              "describe --fast -Z poll without -Q");
    check_str(opt_describe(buf, sizeof buf, 0, 0, 0, NULL, 0, 1),
              "optimizations on: hot-standby(background) | off: -X -W pincheck poll nocore overlap threads",
              "describe -H alone");
    check_str(opt_describe(buf, sizeof buf, OPT_F_MASK, 0, 0, NULL, 0, 3),
              "optimizations on: pincheck poll nocore hot-standby(safe) | off: -X -W overlap threads",
              "describe -F -HHH (more H = safe)");
    check_str(opt_describe(buf, 20, OPT_ALL_MASK, 1, 1, "100", 1, 0), "optimizations on: -", "describe cut to size");

    /* Hot standby is not an -O/-Z name, and --fast never turns it on (it has no bit). */
    check(opt_parse("hot", &m, bad, sizeof bad) == -1 && opt_parse("hot-standby", &m, bad, sizeof bad) == -1,
          "hot standby is not an -O name");
    check(strcmp(opt_hot_name(0), "hot-standby") == 0 && strcmp(opt_hot_name(1), "hot-standby(background)") == 0 &&
              strcmp(opt_hot_name(2), "hot-standby(safe)") == 0, "hot standby names");

    check(opt_auto_wake_us(30000) == 100, "auto -W: 30 us -> 100");
    check(opt_auto_wake_us(50000) == 100, "auto -W: 50 us -> 100");
    check(opt_auto_wake_us(50001) == 200, "auto -W: 50.001 us -> 200");
    check(opt_auto_wake_us(0) == 100, "auto -W: 0 -> 100");
    check(opt_auto_wake_us(300000) == 400, "auto -W: 300 us -> 400");

    printf("opts test: %s (%d failed checks)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
