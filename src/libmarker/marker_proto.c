/*
 * marker_proto.c: outcome names and request/reply helpers (racetrack/marker_proto.h). No QNX calls:
 * racetrack, the targets and the host test share it.
 *
 * SPDX-License-Identifier: MIT
 */
#include "racetrack/marker_proto.h"

#include <stdio.h>
#include <string.h>

const char *const rt_result_names[RT_RESULTS] = { "OK", "LOST", "NOWAKE", "CRASH", "CORRUPT" };

const char *rt_result_name(int32_t result)
{
    return result >= 0 && result < RT_RESULTS ? rt_result_names[result] : "?";
}

int rt_result_from_name(const char *name)
{
    for (int i = 0; i < RT_RESULTS; i++)
        if (name != NULL && strcmp(name, rt_result_names[i]) == 0)
            return i;
    return -1;
}

rt_cycle_msg_t rt_cycle_request(void)
{
    return (rt_cycle_msg_t){ .hdr = { .type = RT_CYCLE } };
}

int rt_is_cycle_request(const void *msg, unsigned long len)
{
    const rt_hdr_t *hdr = msg;
    return msg != NULL && len >= sizeof *hdr && hdr->type == RT_CYCLE;
}

rt_activate_msg_t rt_activate_request(void)
{
    return (rt_activate_msg_t){ .hdr = { .type = RT_ACTIVATE } };
}

int rt_is_activate_request(const void *msg, unsigned long len)
{
    const rt_hdr_t *hdr = msg;
    return msg != NULL && len >= sizeof *hdr && hdr->type == RT_ACTIVATE;
}

int rt_instance_name(char *buf, unsigned long size, const char *service, unsigned n)
{
    int len = snprintf(buf, size, "%s-h%u", service, n);
    if (len < 0 || (unsigned long)len >= size) {
        if (size > 0)
            buf[0] = '\0';
        return -1;
    }
    return len;
}

int rt_reply_wake_delay_ns(const rt_cycle_reply_t *reply, long long *ns)
{
    if (reply->t_wake == 0 || reply->cycles_per_sec == 0)
        return 0;
    *ns = (long long)((double)((int64_t)(reply->t_wake - reply->t_marker)) * 1e9 / (double)reply->cycles_per_sec);
    return 1;
}
