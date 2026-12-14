/*
 * rt_proto.h: messages between racetrack (client) and cluster (server).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RT_PROTO_H
#define RT_PROTO_H

#include <stdint.h>
#include <sys/neutrino.h>

#define RT_NAME "racetrack-cluster"

/* Message types start above _IO_MAX (0x1FF, sys/iomsg.h): a name_attach() channel also receives
 * _IO_* messages such as _IO_CONNECT from name_open(). */
#define RT_CYCLE 0x0400

/* Pulse code of the wake interrupt event in fixed mode. */
#define RT_PULSE_WAKE (_PULSE_CODE_MINAVAIL + 1)

enum rt_result {
    RT_OK = 0,      /* woke up through the wake interrupt */
    RT_LOST = 1,    /* a wake interrupt arrived, but the cluster slept until the timeout */
    RT_NOWAKE = 2,  /* no wake interrupt at all during the cycle */
};

typedef struct {
    uint16_t type;      /* RT_CYCLE */
    uint16_t subtype;   /* 0 */
    uint32_t reserved;  /* 0 */
} rt_hdr_t;

/* Request: run one sleep/wake cycle. */
typedef struct {
    rt_hdr_t hdr;
} rt_cycle_msg_t;

/* Reply. Timestamps are ClockCycles() values; ns = cycles * 1e9 / cycles_per_sec. */
typedef struct {
    int32_t result;          /* enum rt_result */
    uint32_t reserved;
    uint64_t t_marker;       /* marker GPIO17 went high (sleep entry) */
    uint64_t t_wake;         /* wake interrupt seen, 0 if none */
    uint64_t cycles_per_sec;
} rt_cycle_reply_t;

#endif
