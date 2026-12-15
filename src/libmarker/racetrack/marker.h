/*
 * racetrack/marker.h: make any QNX program a racetrack target (libracetrack-marker.a).
 *
 * racetrack hunts races between a program's own code and an interrupt. The program marks the start
 * of the code region to probe on GPIO17; an injector (the PIO state machine inside RP1, or an external
 * probe) fires a wake edge a precise delay later; the program reports what the wake did to it. The
 * library holds the pin and interrupt handling, and the protocol (racetrack/marker_proto.h).
 *
 * Adopting it (link with -lracetrack-marker, run with I/O privileges, i.e. as root):
 *
 *     static void cycle(void *arg, rt_cycle_reply_t *r)
 *     {
 *         r->t_marker = rt_mark();          // GPIO17 high: the probed region starts
 *         ...the code under test...
 *         rt_mark_end();
 *         ...wait for the wake (a pulse on chid, see rt_wake_attach_pulse())...
 *         r->result = ok ? RT_OK : RT_CORRUPT;
 *     }
 *     rt_open(NULL);                        // marker GPIO17, wake GPIO23 (PIO injector)
 *     int chid = rt_channel_create();
 *     rt_wake_attach_pulse(chid, 20, RT_PULSE_WAKE);
 *     rt_service_attach(chid, "racetrack-myprog");
 *     rt_serve(chid, cycle, NULL);          // racetrack -P /path/myprog drives it
 *
 * Pins: only the marker (GPIO17), the status LED (GPIO22) and the wake pin (GPIO23 for the PIO
 * injector, GPIO27 for the external one) are touched.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RACETRACK_MARKER_H
#define RACETRACK_MARKER_H

#include <stdint.h>
#include <sys/neutrino.h>

#include "racetrack/marker_proto.h"

#define RT_PIN_MARKER   17u  /* header pin 11, output */
#define RT_PIN_LED      22u  /* header pin 15, output: status LED (on = target serving) */
#define RT_PIN_WAKE_PIO 23u  /* header pin 16, driven by the PIO injector inside RP1 */
#define RT_PIN_WAKE_EXT 27u  /* header pin 13, the external injector's wake input */

/* Pulse code for the wake interrupt delivered as a pulse (rt_wake_attach_pulse()); rt_serve()
 * acknowledges a wake pulse that arrives outside a cycle. */
#define RT_PULSE_WAKE (_PULSE_CODE_MINAVAIL + 1)

typedef struct rt_config {
    unsigned wake_pin;  /* RT_PIN_WAKE_PIO or RT_PIN_WAKE_EXT; 0: $RACETRACK_WAKE_PIN, else 23 */
} rt_config;

/* Get I/O privileges for the calling thread (ThreadCtl), map the RP1 registers, configure the
 * marker and LED (low) and the wake pin, and set the wake interrupt to edge mode. cfg may be NULL.
 * Threads that touch the hardware or attach the interrupt need I/O privileges too: ThreadCtl() is
 * per thread unless called before they are created. Returns -1 with a message on stderr. */
int rt_open(const rt_config *cfg);

/* The wake pin in use (after rt_open()). */
unsigned rt_wake_pin(void);

/* Raise the marker: the probed region starts now. Returns ClockCycles() right after the pin write,
 * for rt_cycle_reply_t.t_marker. A single register write, safe in any thread. */
uint64_t rt_mark(void);

/* Lower the marker. */
void rt_mark_end(void);

/* ---- the wake interrupt ---- */

/* Attach the wake interrupt to an event (InterruptAttachEvent(), _NTO_INTR_FLAGS_TRK_MSK) and arm
 * the wake pin's edge interrupt. For SIGEV_INTR call it from the thread that will InterruptWait().
 * Returns the interrupt id, or -1. In a hot standby the attach waits for activation (see below):
 * other events return 0 at once, SIGEV_INTR blocks until then. */
int rt_wake_attach_event(const struct sigevent *ev);

/* The natural QNX way: the kernel turns each wake into a pulse with this code and priority on chid,
 * queued until the program receives it, so a wake can't be lost. Returns the interrupt id, or -1. */
int rt_wake_attach_pulse(int chid, int prio, int code);

/* The wake interrupt is shared with the rest of GPIO bank 0. On each interrupt or wake pulse:
 *     if (!rt_wake_is_mine()) { rt_wake_skip(); continue; }   // another pin: keep waiting
 *     rt_wake_ack(); ...handle the wake...; rt_wake_unmask();
 * rt_wake_take() does all three for a program with nothing to do in between. */
int rt_wake_is_mine(void);   /* the wake pin has a latched falling edge */
void rt_wake_ack(void);      /* clear the latched edge, re-arm the MSI-X vector */
void rt_wake_unmask(void);   /* InterruptUnmask(): the next wake can be delivered */
void rt_wake_skip(void);     /* not ours: re-arm and unmask, keep a wake edge latched meanwhile */
int rt_wake_take(void);      /* 1: a wake, acknowledged and unmasked; 0: not ours, skipped */

/* ---- the service racetrack talks to ---- */

/* A channel for the service and the wake pulses. _NTO_CHF_FIXED_PRIORITY keeps the receiving thread
 * at its own priority instead of racetrack's (message-driven priority inheritance would run the
 * cycle at the client's priority 15, below threads that could then preempt the race window).
 * Returns the chid, or -1. */
int rt_channel_create(void);

/* Publish the service under this name (/dev/name/local/<name>) on chid. Returns 0, or -1. */
int rt_service_attach(int chid, const char *name);

/* Run one cycle: reply is filled in with result RT_OK, cycles_per_sec and zero times. */
typedef void (*rt_cycle_fn)(void *arg, rt_cycle_reply_t *reply);

/* Handle one received message: _IO_CONNECT is accepted, RT_CYCLE runs fn and replies, anything else
 * gets ENOSYS. */
void rt_handle_message(int rcvid, const void *msg, rt_cycle_fn fn, void *arg);

/* Serve chid forever: cycles through rt_handle_message(), a wake pulse outside a cycle is
 * acknowledged, disconnect pulses are cleaned up. Returns -1 only if MsgReceive() fails. */
int rt_serve(int chid, rt_cycle_fn fn, void *arg);

/* ---- hot standby (racetrack -H) ----
 * racetrack -H keeps a second, fully started instance waiting, so a crash costs a switch instead of a
 * process start. It spawns it with RACETRACK_STANDBY=1 under its own name ("<service>-h<n>").
 * Such an instance does everything as usual except: rt_open() leaves the pins and the GIC config
 * alone (the active instance set them, and gpio-rp1 would drive them low under it), the wake
 * interrupt is not attached and rt_led() only remembers the wish. On RT_ACTIVATE (rt_handle_message())
 * the library attaches the interrupt and switches the LED, then replies; RT_CYCLE before that is
 * refused with EAGAIN.
 * The one rule for the program: rt_wake_attach_event() with SIGEV_INTR blocks its thread until
 * activation (that thread has to be the attacher), so the main thread must not wait for that call
 * before rt_service_attach() while rt_is_standby(); activation itself waits for the attach. */

/* Nonzero while this instance is a standby that has not been activated. */
int rt_is_standby(void);

/* ---- small helpers ---- */

/* Switch the GPIO22 status LED; one register write, safe in a signal handler. */
void rt_led(int on);

/* Switch the LED off on exit() and on SIGTERM/SIGINT (then die of the same signal). A crash leaves it
 * on: racetrack switches it off when it sees the crash. */
void rt_led_off_at_exit(void);

uint64_t rt_cycles_per_sec(void);

/* Busy-wait without sleeping. */
void rt_spin_us(unsigned us);

#endif
