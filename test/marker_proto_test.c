/*
 * marker_proto_test: host-side test of the racetrack <-> target protocol (racetrack/marker_proto.h):
 * outcome names, the wire layout both sides rely on, request check, wake delay decoding.
 * Plain gcc, no QNX: `make test-host`.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "racetrack/marker_proto.h"

/* The layout is the ABI between racetrack and every target binary: it must not move. */
_Static_assert(sizeof(rt_hdr_t) == 8, "header is 8 bytes");
_Static_assert(sizeof(rt_cycle_msg_t) == 8, "request is 8 bytes");
_Static_assert(sizeof(rt_cycle_reply_t) == 32, "reply is 32 bytes");
_Static_assert(offsetof(rt_cycle_reply_t, t_marker) == 8 && offsetof(rt_cycle_reply_t, t_wake) == 16 &&
               offsetof(rt_cycle_reply_t, cycles_per_sec) == 24, "reply field offsets");
/* Existing CSVs and the adaptive classes depend on these values. */
_Static_assert(RT_OK == 0 && RT_LOST == 1 && RT_NOWAKE == 2 && RT_CRASH == 3 && RT_CORRUPT == 4, "outcome codes");

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

int main(void)
{
    static const char *const expect[RT_RESULTS] = { "OK", "LOST", "NOWAKE", "CRASH", "CORRUPT" };
    for (int i = 0; i < RT_RESULTS; i++) {
        check(strcmp(rt_result_name(i), expect[i]) == 0, "name of each outcome");
        check(rt_result_from_name(expect[i]) == i, "name -> outcome round trip");
    }
    check(strcmp(rt_result_name(-1), "?") == 0 && strcmp(rt_result_name(RT_RESULTS), "?") == 0, "unknown -> ?");
    check(rt_result_from_name("ok") == -1 && rt_result_from_name(NULL) == -1, "unknown name -> -1");

    rt_cycle_msg_t req = rt_cycle_request();
    check(req.hdr.type == RT_CYCLE && req.hdr.subtype == 0 && req.hdr.reserved == 0, "request encoding");
    check(rt_is_cycle_request(&req, sizeof req), "request accepted");
    check(!rt_is_cycle_request(&req, sizeof req - 1), "short request rejected");
    rt_hdr_t connect = { .type = 0x100 };  /* _IO_CONNECT */
    check(!rt_is_cycle_request(&connect, sizeof connect), "other message rejected");

    /* Hot standby (-H): activation is its own message, never taken for a cycle or the reverse. */
    rt_activate_msg_t act = rt_activate_request();
    check(sizeof act == sizeof req && act.hdr.type == RT_ACTIVATE && act.hdr.subtype == 0 && act.hdr.reserved == 0,
          "activate encoding");
    check(RT_ACTIVATE > 0x1FF && RT_ACTIVATE != RT_CYCLE && RT_ACTIVATE != RT_STARTUP,
          "activate above _IO_MAX, not a cycle or a startup query");
    check(rt_is_activate_request(&act, sizeof act) && !rt_is_cycle_request(&act, sizeof act), "activate accepted");
    check(!rt_is_activate_request(&req, sizeof req) && !rt_is_activate_request(&connect, sizeof connect),
          "cycle and connect are not activations");
    check(!rt_is_activate_request(&act, sizeof act - 1) && !rt_is_activate_request(NULL, 8), "short activate rejected");

    char name[32];
    check(rt_instance_name(name, sizeof name, RT_NAME, 0) == 20 && strcmp(name, "racetrack-cluster-h0") == 0,
          "instance 0 name");
    check(rt_instance_name(name, sizeof name, RT_NAME, 4294967295u) > 0 && strcmp(name, "racetrack-cluster-h4294967295") == 0,
          "largest instance name fits");
    char small[21];
    check(rt_instance_name(small, sizeof small, RT_NAME, 1) == 20, "name exactly fits");
    check(rt_instance_name(small, sizeof small, RT_NAME, 10) == -1 && small[0] == '\0', "too long -> -1, empty");

    long long ns = 123;
    rt_cycle_reply_t r = { .result = RT_OK, .t_marker = 1000, .t_wake = 0, .cycles_per_sec = 54000000 };
    check(!rt_reply_wake_delay_ns(&r, &ns) && ns == 123, "no wake time -> no delay");
    r.t_wake = 1000 + 540;  /* 540 cycles at 54 MHz = 10 us */
    check(rt_reply_wake_delay_ns(&r, &ns) && ns == 10000, "wake 10 us after the marker");
    r.t_wake = 1000 - 54;
    check(rt_reply_wake_delay_ns(&r, &ns) && ns == -1000, "wake before the marker is negative");
    r.cycles_per_sec = 0;
    check(!rt_reply_wake_delay_ns(&r, &ns), "no clock rate -> no delay");

    printf("marker_proto_test: %s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
