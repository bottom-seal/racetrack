/*
 * rt_trace.h: Racetrack's user events for the QNX System Analysis Toolkit (tracelogger, traceprinter).
 * Every event code is defined here; tools/trace-one-shot.sh maps the numbers back to these names.
 *
 * Events are simple user events, _NTO_TRACE_INSERTSUSEREVENT with two integers (SAT User's Guide,
 * "User class: _NTO_TRACE_USER"; TraceEvent() in the C Library Reference). traceprinter shows them as
 * "USREVENT:EVENT:<code>, d0:<d0> d1:<d1>".
 *
 * TraceEvent() is a kernel call (the SAT tutorials show it as KER_CALL TRACE_EVENT), and the docs do
 * not promise that it is free when nobody is logging. So nothing is emitted unless rt_trace_on is set
 * (cluster: environment variable RT_TRACE=1); untraced, each call site costs one predictable branch.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RT_TRACE_H
#define RT_TRACE_H

#include <sys/neutrino.h>
#include <sys/trace.h>

/* Must stay within _NTO_TRACE_USERFIRST .. _NTO_TRACE_USERLAST (0 .. 0x3ff). d0 is the cycle number. */
enum rt_trace_event {
    RT_TR_CALIBRATE = 100,  /* startup only: d0 = index; times the cost of one event */
    RT_TR_MARKER_HIGH,      /* 101: marker GPIO17 driven high (sleep entry starts) */
    RT_TR_RELEASED,         /* 102: munmap() of the display buffer returned */
    RT_TR_SLEEPING,         /* 103: state = SLEEPING */
    RT_TR_WAKE_SEEN,        /* 104: wake taken (naive: interrupt thread, fixed: MsgReceive pulse);
                                    d1 = 1 if the cluster was SLEEPING at that moment */
    RT_TR_SPLASH,           /* 105: naive only: wake splash drawn into the display buffer */
    RT_TR_RESULT,           /* 106: cycle done; d1 = enum rt_result */
};

extern int rt_trace_on;

static inline void rt_trace(enum rt_trace_event ev, unsigned d0, unsigned d1)
{
    if (rt_trace_on)
        (void)TraceEvent((int)_NTO_TRACE_INSERTSUSEREVENT, (int)ev, (int)d0, (int)d1);
}

#endif
