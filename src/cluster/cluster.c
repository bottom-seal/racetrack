/*
 * cluster: a simulated instrument-cluster display process with a sleep/wake cycle.
 * Each RT_CYCLE message runs one cycle: draw, tear the display down, sleep, wake on the wake pin.
 *
 *   cluster -m naive|fixed [-a gap1_us] [-b gap2_us] [-D demo_ms] [-w 27|23] [-W wake_timeout_us]
 *
 * -W: how long a cycle waits for the wake before it reports LOST or NOWAKE (default 20000 us). The
 *     wake comes at most ~35 us after the marker, so a shorter wait only ends a lost cycle sooner.
 * -w: the wake pin. 27 (default) is the external injector's; 23 is driven by the PIO injector inside
 * RP1 (racetrack -I pio), which owns that pin's function: the cluster then only enables its edge
 * interrupt and does not reconfigure it (rp1_setup_pins()).
 *
 * naive: a wake-interrupt thread draws a splash and signals only a sleeping main thread, so a wake
 *        during teardown is lost, or crashes the process when the display buffer is unmapped.
 * fixed: the kernel turns the wake interrupt into a pulse on the cluster's own channel; it stays
 *        queued until the main thread receives it, and only the main thread touches the display.
 *
 * The GPIO22 status LED is on while the cluster serves: switched on once it is connectable, off on
 * exit or SIGTERM/SIGINT. After a crash it stays on; racetrack, which sees the crash, switches it off.
 * -D demo_ms holds the startup that long before the LED goes on and the name is published, so a
 * restart is visible on video (for slm, which restarts the cluster at once). Not for measurements.
 *
 * With RT_TRACE=1 in the environment it emits user trace events (src/common/rt_trace.h) for
 * tracelogger; tools/trace-one-shot.sh records one run.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "rp1.h"
#include "rt_proto.h"
#include "rt_trace.h"

#define FB_SIZE         (64 * 1024)
#define WAKE_TIMEOUT_US 20000u
#define MAIN_PRIO       20
#define WAKE_PRIO       30
#define COLOR_GAUGES    0x20
#define COLOR_SPLASH    0xff
#define SPLASH_SIZE     4096

enum mode { MODE_NAIVE, MODE_FIXED };
enum state { ACTIVE, SLEEPING };

static enum mode mode;
static unsigned gap1_us = 10, gap2_us = 10;
static uint64_t wake_timeout_ns = WAKE_TIMEOUT_US * 1000ULL;  /* -W */
static unsigned demo_ms;  /* -D: startup delay for the demo video, 0 = off */
static name_attach_t *attach;
static int chid = -1;  /* RT_CYCLE messages and, in fixed mode, wake pulses */

static uint8_t *framebuffer;
static atomic_int state = ACTIVE;
static atomic_int wake_pending;
static _Atomic uint64_t t_wake;
static atomic_uint cycle_no;  /* d0 of the trace events */

int rt_trace_on;

static sem_t wake_sem;    /* naive: wake thread -> main thread */
static sem_t wake_ready;  /* naive: wake thread has attached the interrupt */
static int fixed_irq_id = -1;

union msg {
    struct _pulse pulse;
    rt_hdr_t hdr;
    rt_cycle_msg_t cycle;
};

static void die(const char *what)
{
    perror(what);
    exit(1);
}

/* ---- display ---- */

static void display_map(void)
{
    void *p = mmap(NULL, FB_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (p == MAP_FAILED)
        die("mmap framebuffer");
    framebuffer = p;
}

static void display_release(void)
{
    munmap(framebuffer, FB_SIZE);
}

static void display_draw(void)
{
    memset(framebuffer, COLOR_GAUGES, FB_SIZE);
}

static void display_wake_splash(void)
{
    memset(framebuffer, COLOR_SPLASH, SPLASH_SIZE);
}

/* ---- naive mode: interrupt thread ---- */

static void *naive_wake_thread(void *arg)
{
    (void)arg;
    if (ThreadCtl(_NTO_TCTL_IO, 0) == -1)
        die("ThreadCtl");
    struct sigevent ev;
    SIGEV_INTR_INIT(&ev);
    int id = InterruptAttachEvent(RP1_WAKE_IRQ, &ev, _NTO_INTR_FLAGS_TRK_MSK);
    if (id == -1)
        die("InterruptAttachEvent");
    sem_post(&wake_ready);

    for (;;) {
        if (InterruptWait(0, NULL) == -1)
            continue;
        if (!rp1_wake_edge_latched(NULL)) {  /* another GPIO bank 0 source: keep a wake edge */
            rp1_irq_iack();
            InterruptUnmask(RP1_WAKE_IRQ, id);
            continue;
        }
        rp1_wake_ack();
        atomic_store(&t_wake, ClockCycles());
        atomic_store(&wake_pending, 1);
        int sleeping = atomic_load(&state) == SLEEPING;
        rt_trace(RT_TR_WAKE_SEEN, atomic_load(&cycle_no), (unsigned)sleeping);
        if (sleeping) {
            sem_post(&wake_sem);  // RACE: only a sleeper is signalled, a wake before SLEEPING is lost
        } else {
            display_wake_splash();  // RACE: the buffer is unmapped between release and SLEEPING -> SIGSEGV
            rt_trace(RT_TR_SPLASH, atomic_load(&cycle_no), 0);
        }
        InterruptUnmask(RP1_WAKE_IRQ, id);
    }
    return NULL;
}

static void naive_start(void)
{
    sem_init(&wake_sem, 0, 0);
    sem_init(&wake_ready, 0, 0);

    pthread_attr_t attr;
    struct sched_param param = { .sched_priority = WAKE_PRIO };
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &param);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    pthread_t tid;
    int rc = pthread_create(&tid, &attr, naive_wake_thread, NULL);
    if (rc != 0) {
        errno = rc;
        die("pthread_create");
    }
    sem_wait(&wake_ready);
}

static void naive_forget_old_wakes(void)
{
    while (sem_trywait(&wake_sem) == 0) {
    }
}

static int naive_wait_wake(void)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(wake_timeout_ns / 1000000000ULL);
    deadline.tv_nsec += (long)(wake_timeout_ns % 1000000000ULL);
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;

    while (sem_timedwait_monotonic(&wake_sem, &deadline) == -1) {
        if (errno == ETIMEDOUT)
            return 0;
    }
    return 1;
}

/* ---- fixed mode: interrupt as a pulse ---- */

static void fixed_start(void)
{
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1)
        die("ConnectAttach");
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, MAIN_PRIO, RT_PULSE_WAKE, 0);
    fixed_irq_id = InterruptAttachEvent(RP1_WAKE_IRQ, &ev, _NTO_INTR_FLAGS_TRK_MSK);
    if (fixed_irq_id == -1)
        die("InterruptAttachEvent");
}

static void fixed_ack_wake(void)
{
    rp1_wake_ack();
    InterruptUnmask(RP1_WAKE_IRQ, fixed_irq_id);
}

static void handle_pulse(const struct _pulse *pulse)
{
    if (pulse->code == RT_PULSE_WAKE)
        fixed_ack_wake();  /* a wake outside a cycle: nothing is sleeping */
    else if (pulse->code == _PULSE_CODE_DISCONNECT)
        ConnectDetach(pulse->scoid);
}

static uint64_t ns_left(uint64_t deadline_cycles)
{
    uint64_t now = ClockCycles();
    if (now >= deadline_cycles)
        return 0;
    return (deadline_cycles - now) * 1000000000ULL / rp1_cycles_per_sec();
}

/* The wake pulse has priority MAIN_PRIO, above the racetrack client, so a wake that arrives after a
 * cycle's timeout is received by serve() before the next RT_CYCLE and cannot satisfy a later cycle. */
static int fixed_wait_wake(void)
{
    uint64_t deadline = ClockCycles() + wake_timeout_ns * rp1_cycles_per_sec() / 1000000000ULL;
    for (;;) {
        uint64_t left = ns_left(deadline);
        if (left == 0)
            return 0;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &left, NULL);
        union msg msg;
        int rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            if (errno == ETIMEDOUT)
                return 0;
            continue;
        }
        if (rcvid > 0) {
            MsgError(rcvid, EBUSY);
            continue;
        }
        if (msg.pulse.code == RT_PULSE_WAKE && !rp1_wake_edge_latched(NULL)) {
            rp1_irq_iack();  /* another GPIO bank 0 source: keep a wake edge */
            InterruptUnmask(RP1_WAKE_IRQ, fixed_irq_id);
            continue;
        }
        if (msg.pulse.code == RT_PULSE_WAKE) {
            atomic_store(&t_wake, ClockCycles());  /* receipt time, not interrupt time */
            atomic_store(&wake_pending, 1);
            rt_trace(RT_TR_WAKE_SEEN, atomic_load(&cycle_no), 1);  /* only reached while SLEEPING */
            fixed_ack_wake();
            return 1;
        }
        handle_pulse(&msg.pulse);
    }
}

/* ---- one sleep/wake cycle ---- */

static void wake_up(void)
{
    display_map();
    atomic_store(&state, ACTIVE);
    display_draw();
}

static rt_cycle_reply_t run_cycle(void)
{
    rt_cycle_reply_t reply = { .result = RT_OK, .cycles_per_sec = rp1_cycles_per_sec() };
    unsigned cycle = atomic_fetch_add(&cycle_no, 1) + 1;
    atomic_store(&wake_pending, 0);
    atomic_store(&t_wake, 0);
    if (mode == MODE_NAIVE)
        naive_forget_old_wakes();

    atomic_store(&state, ACTIVE);
    display_draw();

    rp1_marker_set(1);
    reply.t_marker = ClockCycles();
    rt_trace(RT_TR_MARKER_HIGH, cycle, 0);
    if (atomic_load(&wake_pending)) {
        rp1_marker_set(0);
        reply.t_wake = atomic_load(&t_wake);
        rt_trace(RT_TR_RESULT, cycle, (unsigned)reply.result);
        return reply;
    }
    rp1_spin_us(gap1_us);  /* phase A: stop renderer */
    display_release();
    rt_trace(RT_TR_RELEASED, cycle, 0);
    rp1_spin_us(gap2_us);  /* phase B: panel power-down */
    atomic_store(&state, SLEEPING);
    rt_trace(RT_TR_SLEEPING, cycle, 0);
    rp1_marker_set(0);

    int woke = (mode == MODE_NAIVE) ? naive_wait_wake() : fixed_wait_wake();
    if (!woke)
        reply.result = atomic_load(&wake_pending) ? RT_LOST : RT_NOWAKE;
    wake_up();
    reply.t_wake = atomic_load(&t_wake);
    rt_trace(RT_TR_RESULT, cycle, (unsigned)reply.result);
    return reply;
}

/* ---- server ---- */

static void handle_message(int rcvid, const union msg *msg)
{
    if (msg->hdr.type == _IO_CONNECT) {
        MsgReply(rcvid, EOK, NULL, 0);
    } else if (msg->hdr.type == RT_CYCLE) {
        rt_cycle_reply_t reply = run_cycle();
        MsgReply(rcvid, EOK, &reply, sizeof reply);
    } else {
        MsgError(rcvid, ENOSYS);
    }
}

static void serve(void)
{
    for (;;) {
        union msg msg;
        int rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
        if (rcvid == -1)
            die("MsgReceive");
        if (rcvid == 0)
            handle_pulse(&msg.pulse);
        else
            handle_message(rcvid, &msg);
    }
}

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s -m naive|fixed [-a gap1_us] [-b gap2_us] [-D demo_ms] [-w 27|23] [-W wake_timeout_us]\n", prog);
    exit(2);
}

static void parse_args(int argc, char **argv)
{
    const char *mode_name = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "m:a:b:D:w:W:")) != -1) {
        switch (opt) {
        case 'm': mode_name = optarg; break;
        case 'a': gap1_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'b': gap2_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'D': demo_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'W':
            wake_timeout_ns = strtoull(optarg, NULL, 0) * 1000ULL;
            if (wake_timeout_ns == 0)
                usage(argv[0]);
            break;
        case 'w':
            if (rp1_set_wake_pin((unsigned)strtoul(optarg, NULL, 0)) == -1)
                usage(argv[0]);
            break;
        default: usage(argv[0]);
        }
    }
    if (mode_name && strcmp(mode_name, "naive") == 0)
        mode = MODE_NAIVE;
    else if (mode_name && strcmp(mode_name, "fixed") == 0)
        mode = MODE_FIXED;
    else
        usage(argv[0]);
}

/* RT_TRACE=1 in the environment turns the trace events on (racetrack passes its environment on). The
 * startup line reports what one event costs here, so the perturbation of the race window is known. */
static void trace_setup(void)
{
    const char *env = getenv("RT_TRACE");
    rt_trace_on = env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
    if (!rt_trace_on)
        return;
    enum { CALIBRATE_EVENTS = 16 };
    uint64_t t0 = ClockCycles();
    for (unsigned i = 0; i < CALIBRATE_EVENTS; i++)
        rt_trace(RT_TR_CALIBRATE, i, 0);
    uint64_t cycles = ClockCycles() - t0;
    printf("cluster: trace events on, %llu ns per event\n",
           (unsigned long long)(cycles * 1000000000ULL / rp1_cycles_per_sec() / CALIBRATE_EVENTS));
}

static void set_main_priority(void)
{
    struct sched_param param = { .sched_priority = MAIN_PRIO };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0)
        fprintf(stderr, "cluster: pthread_setschedparam: %s\n", strerror(rc));
}

/* Message-driven priority inheritance would run each RT_CYCLE at the client's priority (racetrack is
 * 15), not at MAIN_PRIO, so any thread at 16..20 could preempt the race window. _NTO_CHF_FIXED_PRIORITY
 * turns that off for this channel. name_attach(NULL, ...) can't take channel flags, so the channel is
 * made here with the flags name_attach() would set plus FIXED_PRIORITY, and given to name_attach()
 * through dispatch_create_channel(). Messages and pulses are still received in priority order. */
static void create_channel(void)
{
    chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT |
                         _NTO_CHF_COID_DISCONNECT);
    if (chid == -1)
        die("ChannelCreate");
}

/* ---- status LED ---- */

static void led_off(void)
{
    rp1_led_set(0);
}

/* Only async-signal-safe work: one register write, then die of the same signal so the exit status
 * still says which signal it was. */
static void led_off_on_signal(int sig)
{
    rp1_led_set(0);
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Switch the LED off on every exit this process lives through. A crash (SIGSEGV) leaves it on. */
static void led_off_at_exit(void)
{
    atexit(led_off);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = led_off_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

/* -D: hold the startup so the LED stays visibly off across a restart. */
static void demo_delay(void)
{
    if (demo_ms == 0)
        return;
    fprintf(stderr, "cluster: DEMO MODE: restart slowed by %u ms for visibility (not real restart time)\n",
            demo_ms);
    struct timespec ts = { .tv_sec = demo_ms / 1000u, .tv_nsec = (long)(demo_ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

/* Publish the name; racetrack (and slm's waitfor) can connect from here on. */
static void attach_name(void)
{
    dispatch_t *dpp = dispatch_create_channel(chid, 0);
    if (dpp == NULL)
        die("dispatch_create_channel");
    attach = name_attach(dpp, RT_NAME, 0);
    if (attach == NULL)
        die("name_attach");
}

int main(int argc, char **argv)
{
    parse_args(argc, argv);
    set_main_priority();
    if (ThreadCtl(_NTO_TCTL_IO, 0) == -1)
        die("ThreadCtl");
    if (rp1_open() == -1)
        return 1;
    led_off_at_exit();
    trace_setup();
    if (rp1_setup_pins() == -1)
        return 1;  /* rp1_setup_pins() said which gpio-rp1 command failed */

    display_map();
    display_draw();

    if (rp1_wake_irq_route() == -1)
        return 1;
    create_channel();
    if (mode == MODE_NAIVE)
        naive_start();
    else
        fixed_start();
    rp1_wake_irq_enable();
    demo_delay();
    attach_name();  /* a client that can connect gets a cluster that is ready */
    rp1_led_set(1);

    printf("cluster: %s mode, gap1 %u us, gap2 %u us, wake GPIO%u, serving '%s'\n",
           mode == MODE_NAIVE ? "naive" : "fixed", gap1_us, gap2_us, rp1_wake_pin(), RT_NAME);
    fflush(stdout);
    serve();
    return 0;
}
