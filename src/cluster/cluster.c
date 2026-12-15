/*
 * cluster: a simulated instrument-cluster display process with a sleep/wake cycle.
 * Each RT_CYCLE message runs one cycle: draw, tear the display down, sleep, wake on the wake pin.
 *
 *   cluster -m naive|fixed [-a gap1_us] [-b gap2_us] [-D demo_ms] [-w 27|23] [-W wake_timeout_us]
 *
 * -W: how long a cycle waits for the wake before it reports LOST or NOWAKE (default 20000 us). The
 *     wake comes at most ~35 us after the marker, so a shorter wait only ends a lost cycle sooner.
 *     Up to 2000 us the wait polls (a timed block would end on the next 1 ms tick); racetrack
 *     refuses a -W shorter than the sweep's last delay + 50 us.
 * -w: the wake pin. 27 (default) is the external injector's; 23 is driven by the PIO injector inside
 * RP1 (racetrack -I pio), which owns that pin's function: the cluster then only enables its edge
 * interrupt and does not reconfigure it (rt_open()).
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
 * The marker, the wake interrupt and the racetrack service come from the marker library
 * (racetrack/marker.h), which any other target program uses the same way (src/targets/).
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
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "racetrack/marker.h"
#include "rt_trace.h"

#define FB_SIZE         (64 * 1024)
#define WAKE_TIMEOUT_US 20000u
/* A wait of up to this long polls instead of blocking: a timed block ends on a clock tick (1 ms),
 * so -W 100 would still last ~1-2 ms. Only the wait after SLEEPING polls, not the race window. */
#define POLL_WAIT_NS    2000000ULL
#define MAIN_PRIO       20
#define WAKE_PRIO       30
#define COLOR_GAUGES    0x20
#define COLOR_SPLASH    0xff
#define SPLASH_SIZE     4096

enum mode { MODE_NAIVE, MODE_FIXED };
enum state { ACTIVE, SLEEPING };

static enum mode mode;
static rt_config hw = { .wake_pin = RT_PIN_WAKE_EXT };  /* -w */
static unsigned gap1_us = 10, gap2_us = 10;
static uint64_t wake_timeout_ns = WAKE_TIMEOUT_US * 1000ULL;  /* -W */
static unsigned demo_ms;  /* -D: startup delay for the demo video, 0 = off */
static int chid = -1;  /* RT_CYCLE messages and, in fixed mode, wake pulses */

static uint8_t *framebuffer;
static atomic_int state = ACTIVE;
static atomic_int wake_pending;
static _Atomic uint64_t t_wake;
static atomic_uint cycle_no;  /* d0 of the trace events */

int rt_trace_on;

static sem_t wake_sem;    /* naive: wake thread -> main thread */
static sem_t wake_ready;  /* naive: wake thread has attached the interrupt */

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
    if (rt_wake_attach_event(&ev) == -1)
        exit(1);
    sem_post(&wake_ready);

    for (;;) {
        if (InterruptWait(0, NULL) == -1)
            continue;
        if (!rt_wake_is_mine()) {  /* another GPIO bank 0 source: keep a wake edge */
            rt_wake_skip();
            continue;
        }
        rt_wake_ack();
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
        rt_wake_unmask();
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
    if (!rt_is_standby())  /* a standby's thread attaches at activation, which waits for it */
        sem_wait(&wake_ready);
}

static void naive_forget_old_wakes(void)
{
    while (sem_trywait(&wake_sem) == 0) {
    }
}

static uint64_t poll_deadline(void)
{
    return ClockCycles() + wake_timeout_ns * rt_cycles_per_sec() / 1000000000ULL;
}

static int naive_wait_wake(void)
{
    if (wake_timeout_ns <= POLL_WAIT_NS) {
        uint64_t deadline = poll_deadline();
        do {
            if (sem_trywait(&wake_sem) == 0)
                return 1;
        } while (ClockCycles() < deadline);
        return 0;
    }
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
    if (rt_wake_attach_pulse(chid, MAIN_PRIO, RT_PULSE_WAKE) == -1)
        exit(1);
}

static void fixed_ack_wake(void)
{
    rt_wake_ack();
    rt_wake_unmask();
}

static uint64_t ns_left(uint64_t deadline_cycles)
{
    uint64_t now = ClockCycles();
    if (now >= deadline_cycles)
        return 0;
    return (deadline_cycles - now) * 1000000000ULL / rt_cycles_per_sec();
}

/* The wake pulse has priority MAIN_PRIO, above the racetrack client, so a wake that arrives after a
 * cycle's timeout is received by rt_serve() before the next RT_CYCLE and cannot satisfy a later cycle. */
static int fixed_wait_wake(void)
{
    uint64_t deadline = poll_deadline();
    int poll = wake_timeout_ns <= POLL_WAIT_NS;  /* MsgReceive with a zero timeout: returns at once */
    for (;;) {
        uint64_t left = ns_left(deadline);
        if (left == 0)
            return 0;
        if (poll)
            left = 0;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &left, NULL);
        union msg msg;
        int rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            if (errno == ETIMEDOUT && !poll)
                return 0;
            continue;
        }
        if (rcvid > 0) {
            MsgError(rcvid, EBUSY);
            continue;
        }
        if (msg.pulse.code == RT_PULSE_WAKE && !rt_wake_is_mine()) {
            rt_wake_skip();  /* another GPIO bank 0 source: keep a wake edge */
            continue;
        }
        if (msg.pulse.code == RT_PULSE_WAKE) {
            atomic_store(&t_wake, ClockCycles());  /* receipt time, not interrupt time */
            atomic_store(&wake_pending, 1);
            rt_trace(RT_TR_WAKE_SEEN, atomic_load(&cycle_no), 1);  /* only reached while SLEEPING */
            fixed_ack_wake();
            return 1;
        }
        if (msg.pulse.code == _PULSE_CODE_DISCONNECT)
            ConnectDetach(msg.pulse.scoid);
    }
}

/* ---- one sleep/wake cycle ---- */

static void wake_up(void)
{
    display_map();
    atomic_store(&state, ACTIVE);
    display_draw();
}

/* One RT_CYCLE (rt_serve()); reply comes with result RT_OK and cycles_per_sec filled in. */
static void run_cycle(void *arg, rt_cycle_reply_t *reply)
{
    (void)arg;
    unsigned cycle = atomic_fetch_add(&cycle_no, 1) + 1;
    atomic_store(&wake_pending, 0);
    atomic_store(&t_wake, 0);
    if (mode == MODE_NAIVE)
        naive_forget_old_wakes();

    atomic_store(&state, ACTIVE);
    display_draw();

    reply->t_marker = rt_mark();
    rt_trace(RT_TR_MARKER_HIGH, cycle, 0);
    if (atomic_load(&wake_pending)) {
        rt_mark_end();
        reply->t_wake = atomic_load(&t_wake);
        rt_trace(RT_TR_RESULT, cycle, (unsigned)reply->result);
        return;
    }
    rt_spin_us(gap1_us);  /* phase A: stop renderer */
    display_release();
    rt_trace(RT_TR_RELEASED, cycle, 0);
    rt_spin_us(gap2_us);  /* phase B: panel power-down */
    atomic_store(&state, SLEEPING);
    rt_trace(RT_TR_SLEEPING, cycle, 0);
    rt_mark_end();

    int woke = (mode == MODE_NAIVE) ? naive_wait_wake() : fixed_wait_wake();
    if (!woke)
        reply->result = atomic_load(&wake_pending) ? RT_LOST : RT_NOWAKE;
    wake_up();
    reply->t_wake = atomic_load(&t_wake);
    rt_trace(RT_TR_RESULT, cycle, (unsigned)reply->result);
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
            hw.wake_pin = (unsigned)strtoul(optarg, NULL, 0);
            if (hw.wake_pin != RT_PIN_WAKE_EXT && hw.wake_pin != RT_PIN_WAKE_PIO)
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
           (unsigned long long)(cycles * 1000000000ULL / rt_cycles_per_sec() / CALIBRATE_EVENTS));
}

static void set_main_priority(void)
{
    struct sched_param param = { .sched_priority = MAIN_PRIO };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0)
        fprintf(stderr, "cluster: pthread_setschedparam: %s\n", strerror(rc));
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

int main(int argc, char **argv)
{
    parse_args(argc, argv);
    set_main_priority();
    if (rt_open(&hw) == -1)  /* I/O privileges, RP1 registers, pins, wake interrupt in edge mode */
        return 1;
    rt_led_off_at_exit();  /* a crash (SIGSEGV) leaves the LED on, racetrack switches it off */
    trace_setup();

    display_map();
    display_draw();

    chid = rt_channel_create();  /* fixed priority: the cycle runs at MAIN_PRIO, not racetrack's 15 */
    if (chid == -1)
        return 1;
    if (mode == MODE_NAIVE)
        naive_start();
    else
        fixed_start();
    demo_delay();
    if (rt_service_attach(chid, RT_NAME) == -1)  /* a client that can connect gets a cluster that is ready */
        return 1;
    rt_led(1);

    const char *service = getenv(RT_SERVICE_ENV);
    printf("cluster: %s mode, gap1 %u us, gap2 %u us, wake GPIO%u, serving '%s'%s\n",
           mode == MODE_NAIVE ? "naive" : "fixed", gap1_us, gap2_us, rt_wake_pin(),
           service && service[0] ? service : RT_NAME, rt_is_standby() ? " as hot standby" : "");
    fflush(stdout);
    return rt_serve(chid, run_cycle, NULL) == -1;
}
