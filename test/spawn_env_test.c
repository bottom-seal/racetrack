/*
 * spawn_env_test: host-side test of the environment racetrack -H gives the instances it spawns
 * (src/racetrack/spawn_env.c). Plain gcc, no QNX: `make test-host`.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "racetrack/marker_proto.h"
#include "spawn_env.h"

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static int count(char *const *env, const char *entry)
{
    int n = 0;
    for (; *env; env++)
        n += strcmp(*env, entry) == 0;
    return n;
}

static int has_key(char *const *env, const char *key)
{
    size_t len = strlen(key);
    for (; *env; env++)
        if (strncmp(*env, key, len) == 0 && ((*env)[len] == '=' || (*env)[len] == '\0'))
            return 1;
    return 0;
}

int main(void)
{
    /* A parent environment that already carries racetrack's keys, e.g. from a user's shell. */
    char *base[] = { "PATH=/bin", RT_SERVICE_ENV "=old", RT_STANDBY_ENV "=1", "RACETRACK_SERVICEX=keep",
                     "HOME=/", NULL };
    char *out[16];

    /* Standby: own instance name, standby flag, old values gone. */
    char *standby[] = { RT_SERVICE_ENV "=racetrack-cluster-h1", RT_STANDBY_ENV "=1" };
    int n = spawn_env(out, 16, base, standby, 2);
    check(n == 5 && out[n] == NULL, "standby env size");
    check(count(out, RT_SERVICE_ENV "=racetrack-cluster-h1") == 1 && count(out, RT_SERVICE_ENV "=old") == 0,
          "service replaced, once");
    check(count(out, RT_STANDBY_ENV "=1") == 1, "standby flag once");
    check(count(out, "RACETRACK_SERVICEX=keep") == 1, "a longer key with the same prefix is kept");
    check(count(out, "PATH=/bin") == 1 && count(out, "HOME=/") == 1, "the rest is kept");

    /* Active instance (first start or cold start): the standby flag must not leak in from the parent. */
    char *active[] = { RT_SERVICE_ENV "=racetrack-cluster-h0", RT_STANDBY_ENV };
    n = spawn_env(out, 16, base, active, 2);
    check(n == 4 && !has_key(out, RT_STANDBY_ENV), "active: standby flag removed");
    check(count(out, RT_SERVICE_ENV "=racetrack-cluster-h0") == 1, "active: its name");

    /* Room: exactly enough, one too few. */
    check(spawn_env(out, 6, base, standby, 2) == 5, "fits with the NULL");
    check(spawn_env(out, 5, base, standby, 2) == -1, "one too few -> -1");
    check(spawn_env(out, 1, NULL, NULL, 0) == 0 && out[0] == NULL, "empty base");
    check(spawn_env(out, 0, NULL, NULL, 0) == -1, "no room for the NULL");

    printf("spawn_env_test: %s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
