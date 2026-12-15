/*
 * sensorlog: a second racetrack target, with a different race than the cluster's: a sensor logger
 * whose interrupt thread writes each sample into a double buffer while the main thread publishes
 * the buffers. The naive publish has no synchronisation, so a sample can tear the record being
 * copied (CORRUPT) or land in a buffer that was already copied and is never read again (LOST).
 * Nothing crashes: the damage is in the data, found by a checksum and a sequence number.
 *
 *   sensorlog -m naive|fixed [-a acquire_us] [-b copy_us] [-c flush_us] [-W wake_timeout_us] [-N name]
 *
 * The wake edge is the sensor's "sample ready" interrupt. One RT_CYCLE (from racetrack -P):
 *
 *   marker high, t = 0
 *   [0, a)        acquire: the sample is written into buf[fill] before the publish starts -> OK
 *   pub = fill    the publish starts. naive: nothing stops the interrupt thread from still writing
 *   [a, a+b)      copy buf[pub] word by word (16 words, one every b/16): a sample written now goes
 *                 into the buffer being copied -> torn copy, CORRUPT
 *   [a+b, a+b+c)  flush the copy (the log write) before the swap: a sample now still goes into
 *                 buf[pub], which is already copied and is not read again -> LOST
 *   fill = !pub   the swap; marker low at a+b+c
 *   later         the sample goes into the new buf[fill], published after the wake -> OK
 *   then: wait for the sample (-W, default 20 ms; none -> NOWAKE), publish once more, and check
 *   that the sample was published exactly once and intact.
 *
 * So, measured from the marker to the moment the interrupt thread runs (racetrack's pi_delay_ns),
 * the prediction with the defaults a = 5, b = 10, c = 5 us is: OK below 5 us, CORRUPT 5-15 us,
 * LOST 15-20 us, OK from 20 us. In injector delay the same borders come earlier by the interrupt
 * latency (pi_delay_ns - delay_ns of the same shots).
 *
 * fixed: the publish (pub = fill ... swap) and every sample write hold one mutex with priority
 * inheritance. A sample that comes during the publish waits for the swap (its thread, at priority
 * 30, lends that priority to the main thread at 20 meanwhile, so the wait is the rest of the
 * publish, no more) and goes into the new buffer: OK at every delay.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "racetrack/marker.h"
#include "record.h"

#define MAIN_PRIO       20
#define SAMPLE_PRIO     30
#define WAKE_TIMEOUT_US 20000u

enum mode { MODE_NAIVE, MODE_FIXED };

static enum mode mode;
static unsigned acquire_us = 5, copy_us = 10, flush_us = 5;
static uint64_t wake_timeout_ns = WAKE_TIMEOUT_US * 1000ULL;
static const char *service = RT_NAME_PREFIX "sensorlog";

static volatile uint32_t buf[2][SL_WORDS];
static atomic_int fill;              /* the buffer samples go into */
static atomic_uint seq;              /* this cycle's sample number, from 1 */
static _Atomic uint64_t t_sample;    /* ClockCycles() when the interrupt thread took the wake */
static sem_t sample_sem;             /* interrupt thread -> main: a sample was written */
static sem_t thread_ready;
static pthread_mutex_t lock;         /* fixed mode only */

/* ---- the interrupt thread: one sample per wake ---- */

static void write_sample(void)
{
    if (mode == MODE_FIXED)
        pthread_mutex_lock(&lock);
    sl_write(buf[atomic_load(&fill)], atomic_load(&seq));  // RACE (naive): may be the buffer being published
    if (mode == MODE_FIXED)
        pthread_mutex_unlock(&lock);
}

static void *sample_thread(void *arg)
{
    (void)arg;
    if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) {
        perror("sensorlog: ThreadCtl");
        exit(1);
    }
    struct sigevent ev;
    SIGEV_INTR_INIT(&ev);
    if (rt_wake_attach_event(&ev) == -1)
        exit(1);
    sem_post(&thread_ready);
    for (;;) {
        if (InterruptWait(0, NULL) == -1)
            continue;
        if (!rt_wake_is_mine()) {  /* another GPIO bank 0 source */
            rt_wake_skip();
            continue;
        }
        rt_wake_ack();
        atomic_store(&t_sample, ClockCycles());
        write_sample();
        sem_post(&sample_sem);
        rt_wake_unmask();
    }
    return NULL;
}

static void start_sample_thread(void)
{
    pthread_attr_t attr;
    struct sched_param param = { .sched_priority = SAMPLE_PRIO };
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &param);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    int rc = pthread_create(&tid, &attr, sample_thread, NULL);
    if (rc != 0) {
        fprintf(stderr, "sensorlog: pthread_create: %s\n", strerror(rc));
        exit(1);
    }
    if (!rt_is_standby())  /* a standby's thread attaches at activation, which waits for it */
        sem_wait(&thread_ready);
}

/* ---- the main thread: publish ---- */

static uint64_t cycles_from_us(unsigned us)
{
    return (uint64_t)us * rt_cycles_per_sec() / 1000000u;
}

static void spin_until(uint64_t t)
{
    while (ClockCycles() < t) {
    }
}

/* pub = fill, copy buf[pub] word by word from copy_start to copy_end, flush until flush_end, swap.
 * The copy is spread over the copy phase so a sample can land between any two words, as in a slow
 * publish. */
static void publish(uint32_t out[SL_WORDS], uint64_t copy_start, uint64_t copy_end, uint64_t flush_end)
{
    if (mode == MODE_FIXED)
        pthread_mutex_lock(&lock);
    int pub = atomic_load(&fill);
    for (int i = 0; i < SL_WORDS; i++) {
        spin_until(copy_start + (copy_end - copy_start) * (uint64_t)i / (SL_WORDS - 1));
        out[i] = buf[pub][i];
    }
    spin_until(flush_end);
    atomic_store(&fill, !pub);  // RACE (naive): only now do samples go elsewhere
    if (mode == MODE_FIXED)
        pthread_mutex_unlock(&lock);
}

static int wait_sample(void)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(wake_timeout_ns / 1000000000ULL);
    deadline.tv_nsec += (long)(wake_timeout_ns % 1000000000ULL);
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;
    while (sem_timedwait_monotonic(&sample_sem, &deadline) == -1) {
        if (errno == ETIMEDOUT)
            return 0;
    }
    return 1;
}

static void run_cycle(void *arg, rt_cycle_reply_t *reply)
{
    (void)arg;
    uint32_t first[SL_WORDS], second[SL_WORDS];
    while (sem_trywait(&sample_sem) == 0) {  /* a sample from an earlier cycle's late wake */
    }
    memset((void *)buf, 0, sizeof buf);
    atomic_store(&fill, 0);
    atomic_store(&t_sample, 0);
    uint32_t s = atomic_fetch_add(&seq, 1) + 1;

    uint64_t t0 = rt_mark();
    reply->t_marker = t0;
    uint64_t copy_start = t0 + cycles_from_us(acquire_us);
    uint64_t copy_end = copy_start + cycles_from_us(copy_us);
    spin_until(copy_start);  /* phase A: acquire */
    publish(first, copy_start, copy_end, copy_end + cycles_from_us(flush_us));
    rt_mark_end();

    if (!wait_sample()) {
        reply->result = RT_NOWAKE;
        return;
    }
    uint64_t now = ClockCycles();
    publish(second, now, now, now);
    reply->t_wake = atomic_load(&t_sample);

    reply->result = sl_verdict(first, second, s);
}

/* ---- setup ---- */

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s -m naive|fixed [-a acquire_us] [-b copy_us] [-c flush_us] [-W wake_timeout_us] [-N name]\n",
            prog);
    exit(2);
}

static void parse_args(int argc, char **argv)
{
    const char *mode_name = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "m:a:b:c:W:N:")) != -1) {
        switch (opt) {
        case 'm': mode_name = optarg; break;
        case 'a': acquire_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'b': copy_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'c': flush_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'W':
            wake_timeout_ns = strtoull(optarg, NULL, 0) * 1000ULL;
            if (wake_timeout_ns == 0)
                usage(argv[0]);
            break;
        case 'N': service = optarg; break;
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

static void init_sync(void)
{
    sem_init(&sample_sem, 0, 0);
    sem_init(&thread_ready, 0, 0);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    int rc = pthread_mutex_init(&lock, &ma);
    pthread_mutexattr_destroy(&ma);
    if (rc != 0) {
        fprintf(stderr, "sensorlog: pthread_mutex_init: %s\n", strerror(rc));
        exit(1);
    }
}

int main(int argc, char **argv)
{
    parse_args(argc, argv);
    struct sched_param param = { .sched_priority = MAIN_PRIO };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0)
        fprintf(stderr, "sensorlog: pthread_setschedparam: %s\n", strerror(rc));

    if (rt_open(NULL) == -1)  /* wake pin from racetrack (RACETRACK_WAKE_PIN), else 23 */
        return 1;
    rt_led_off_at_exit();
    init_sync();
    int chid = rt_channel_create();
    if (chid == -1)
        return 1;
    start_sample_thread();
    if (rt_service_attach(chid, service) == -1)
        return 1;
    rt_led(1);

    printf("sensorlog: %s mode, acquire %u us, copy %u us, flush %u us, wake GPIO%u, serving '%s'\n",
           mode == MODE_NAIVE ? "naive" : "fixed", acquire_us, copy_us, flush_us, rt_wake_pin(), service);
    printf("sensorlog: predicted after the marker: OK < %u us, CORRUPT < %u us, LOST < %u us, then OK%s\n",
           acquire_us, acquire_us + copy_us, acquire_us + copy_us + flush_us,
           mode == MODE_FIXED ? " (fixed: OK everywhere)" : "");
    fflush(stdout);
    return rt_serve(chid, run_cycle, NULL) == -1;
}
