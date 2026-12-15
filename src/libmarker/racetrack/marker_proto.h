/*
 * racetrack/marker_proto.h: the message protocol between racetrack (client) and a target program
 * (server) that uses the marker library. Plain C, no QNX headers, so the host test can check it.
 *
 * racetrack sends RT_CYCLE ("run one cycle") to the target's name_attach() service and gets an
 * rt_cycle_reply_t back with the cycle's outcome. A target that dies during the cycle (the MsgSend
 * fails) is RT_CRASH: racetrack decides that, a target never reports it.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RACETRACK_MARKER_PROTO_H
#define RACETRACK_MARKER_PROTO_H

#include <stdint.h>

/* The cluster's service name, racetrack's default target. A target's name is by convention
 * "racetrack-" + its program name (racetrack -P derives it the same way). */
#define RT_NAME           "racetrack-cluster"
#define RT_NAME_PREFIX    "racetrack-"

/* Set by racetrack for a target it spawns (-P): the wake pin, "23" (PIO injector) or "27"
 * (external injector). rt_open() reads it when the program does not choose a pin itself. */
#define RT_WAKE_PIN_ENV   "RACETRACK_WAKE_PIN"
/* Set by racetrack -P to the service name it will connect to; rt_service_attach() uses it
 * instead of the program's own default, so a renamed or copied binary still matches. */
#define RT_SERVICE_ENV    "RACETRACK_SERVICE"
/* Set to "1" by racetrack -H for a hot standby instance: the program sets everything up but the wake
 * interrupt, publishes its service and waits for RT_ACTIVATE (racetrack/marker.h, "hot standby"). */
#define RT_STANDBY_ENV    "RACETRACK_STANDBY"

/* Message types start above _IO_MAX (0x1FF, sys/iomsg.h): a name_attach() channel also receives
 * _IO_* messages such as _IO_CONNECT from name_open(). */
#define RT_CYCLE 0x0400

/* Outcome of one cycle. The value is the class index racetrack counts, prints by name (CSV result
 * column) and separates in the adaptive search, so new outcomes are only appended. */
enum rt_result {
    RT_OK = 0,       /* the program handled the wake correctly */
    RT_LOST = 1,     /* a wake arrived, but the program missed it (slept until the timeout, lost data) */
    RT_NOWAKE = 2,   /* no wake interrupt at all during the cycle */
    RT_CRASH = 3,    /* the process died in the cycle: set by racetrack, never sent by a target */
    RT_CORRUPT = 4,  /* the wake was handled, but the data it produced is torn or inconsistent */
    RT_RESULTS
};

/* Names in the order of enum rt_result. */
extern const char *const rt_result_names[RT_RESULTS];

/* The name of an outcome, "?" for a value outside enum rt_result. */
const char *rt_result_name(int32_t result);

/* The outcome with this name, or -1. */
int rt_result_from_name(const char *name);

typedef struct {
    uint16_t type;      /* RT_CYCLE */
    uint16_t subtype;   /* 0 */
    uint32_t reserved;  /* 0 */
} rt_hdr_t;

/* Request: run one cycle. */
typedef struct {
    rt_hdr_t hdr;
} rt_cycle_msg_t;

/* Reply. Timestamps are ClockCycles() values; ns = cycles * 1e9 / cycles_per_sec. */
typedef struct {
    int32_t result;          /* enum rt_result */
    uint32_t reserved;
    uint64_t t_marker;       /* the marker went high (rt_mark()) */
    uint64_t t_wake;         /* the program saw the wake interrupt, 0 if not */
    uint64_t cycles_per_sec;
} rt_cycle_reply_t;

/* Startup timing (optional, for racetrack's restart breakdown). racetrack sends a bare rt_hdr_t with
 * type RT_STARTUP after it has connected; a target built with this library replies with when each
 * stage of its startup ended, a target without it answers ENOSYS and racetrack goes without. */
#define RT_STARTUP 0x0401

/* Set by racetrack -F: rt_open() skips the gpio-rp1 runs when the pins are already set up as they
 * would leave them (a restart after a crash), only driving the marker and LED low. */
#define RT_FAST_PINS_ENV  "RACETRACK_FAST_PINS"

enum rt_stage {
    RT_ST_START,   /* the program's code runs (a constructor of the library, before main()) */
    RT_ST_OPEN,    /* rt_open() called */
    RT_ST_MAPPED,  /* RP1 registers mapped */
    RT_ST_PINS,    /* pins set up (gpio-rp1, or the -F check) */
    RT_ST_OPENED,  /* rt_open() done (wake interrupt routing) */
    RT_ST_WAKE,    /* wake interrupt attached */
    RT_ST_NAMED,   /* name_attach() done: racetrack can connect from here */
    RT_STAGES
};

#define RT_STARTUP_PINS_TOOL 0x1u  /* flags: the pins were set up by gpio-rp1 runs */
#define RT_STARTUP_PINS_FAST 0x2u  /* flags: -F found them set up and skipped gpio-rp1 */

typedef struct {
    uint32_t stages;          /* RT_STAGES of the replying library */
    uint32_t flags;           /* RT_STARTUP_PINS_* */
    uint32_t tools;           /* gpio-rp1 runs (each a shell plus the tool) */
    uint32_t reserved;
    uint64_t t[8];            /* ClockCycles() at the end of each stage, 0 = not reached */
    uint64_t cycles_per_sec;
} rt_startup_reply_t;

/* Hot standby: become the active instance (attach the wake interrupt, own the LED). The reply is a
 * status only: EOK once the instance is armed and serves RT_CYCLE; an active instance answers EOK. */
#define RT_ACTIVATE 0x0402

/* Request: become the active instance (RT_ACTIVATE). */
typedef struct {
    rt_hdr_t hdr;
} rt_activate_msg_t;

/* A request for one cycle. */
rt_cycle_msg_t rt_cycle_request(void);

/* A request to activate a hot standby. */
rt_activate_msg_t rt_activate_request(void);

/* Nonzero if msg (at least len bytes) is a valid RT_ACTIVATE request. */
int rt_is_activate_request(const void *msg, unsigned long len);

/* racetrack -H gives every instance it spawns its own service name, "<service>-h<n>", so a new
 * instance never has to take over a name still held by one that is dying. Writes it to buf and
 * returns its length, or -1 if it does not fit (buf then holds ""). */
int rt_instance_name(char *buf, unsigned long size, const char *service, unsigned n);

/* Nonzero if msg (at least len bytes) is a valid RT_CYCLE request. */
int rt_is_cycle_request(const void *msg, unsigned long len);

/* The wake's time after the marker in ns (negative = before it). Returns 0 and leaves *ns alone if
 * the reply has no wake time. */
int rt_reply_wake_delay_ns(const rt_cycle_reply_t *reply, long long *ns);

#endif
