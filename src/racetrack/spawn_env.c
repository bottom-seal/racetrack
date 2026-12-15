/*
 * spawn_env.c: see spawn_env.h. No QNX calls.
 *
 * SPDX-License-Identifier: MIT
 */
#include "spawn_env.h"

#include <stddef.h>
#include <string.h>

static size_t key_len(const char *entry)
{
    const char *eq = strchr(entry, '=');
    return eq ? (size_t)(eq - entry) : strlen(entry);
}

static int changed(const char *entry, char *const *changes, int n_changes)
{
    size_t len = key_len(entry);
    for (int i = 0; i < n_changes; i++)
        if (key_len(changes[i]) == len && strncmp(entry, changes[i], len) == 0)
            return 1;
    return 0;
}

int spawn_env(char **out, int max, char *const *base, char *const *changes, int n_changes)
{
    int n = 0;
    for (; base != NULL && *base != NULL; base++) {
        if (changed(*base, changes, n_changes))
            continue;
        if (n + 1 >= max)
            return -1;
        out[n++] = *base;
    }
    for (int i = 0; i < n_changes; i++) {
        if (strchr(changes[i], '=') == NULL)
            continue;  /* only a removal */
        if (n + 1 >= max)
            return -1;
        out[n++] = changes[i];
    }
    if (n >= max)
        return -1;
    out[n] = NULL;
    return n;
}
