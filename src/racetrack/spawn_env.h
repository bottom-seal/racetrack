/*
 * spawn_env.h: an environment for posix_spawn() built from a base one plus changes, without setenv(),
 * so a second thread can spawn while the main one runs (racetrack -H). Plain C, host-tested.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SPAWN_ENV_H
#define SPAWN_ENV_H

/* Fill out[] (room for max pointers, the closing NULL included) with base's entries, minus those whose
 * key a change names, then the changes: "KEY=VALUE" sets KEY, a bare "KEY" removes it. The strings are
 * not copied. Returns the number of entries, or -1 if they do not fit. */
int spawn_env(char **out, int max, char *const *base, char *const *changes, int n_changes);

#endif
