/*
 * pair.c: the smallest racetrack target. A main thread updates a two-word record (a, then b) while
 * an interrupt thread, woken by racetrack's injector, reads it. A wake that lands between the two
 * writes reads a torn record: CORRUPT. With -m fixed both sides hold a priority-inheritance mutex,
 * so the read waits for the update and every cycle is OK.
 *
 *   pair -m naive|fixed [-g gap_us] [-W wake_timeout_us] [-N service]
 *   racetrack -P /path/pair -I pio -s 0 -e 30000 -t 1000 -r 5 -- -m naive
 *
 * Expected (default gap 20 us): OK for the first few us after the marker (the update's first write
 * only becomes visible to the other core after that; measured on the Pi), then CORRUPT until about
 * the end of the gap, then OK. A gap of only a few us is mostly hidden by that delay.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include <racetrack/marker.h>

static int fixed;
static unsigned gap_us = 20, wake_timeout_us = 20000;
static volatile uint32_t rec_a, rec_b;   /* the shared record: a == b when consistent */
static atomic_int torn;                  /* what the interrupt thread saw this cycle */
static _Atomic uint64_t t_wake;
static sem_t woke, ready;
static pthread_mutex_t lock;

static void *wake_thread(void *arg)
{
    (void)arg;
    ThreadCtl(_NTO_TCTL_IO, 0);
    struct sigevent ev;
    SIGEV_INTR_INIT(&ev);
    if (rt_wake_attach_event(&ev) == -1)
        exit(1);
    sem_post(&ready);
    for (;;) {
        if (InterruptWait(0, NULL) == -1 || !rt_wake_take())
            continue;                    /* another GPIO bank 0 source: skipped */
        atomic_store(&t_wake, ClockCycles());
        if (fixed) pthread_mutex_lock(&lock);
        atomic_store(&torn, rec_a != rec_b);   // RACE (naive): may read between the two writes
        if (fixed) pthread_mutex_unlock(&lock);
        sem_post(&woke);
    }
    return NULL;
}

static void cycle(void *arg, rt_cycle_reply_t *r)
{
    (void)arg;
    static uint32_t n;
    while (sem_trywait(&woke) == 0) { }  /* a late wake from an earlier cycle */
    atomic_store(&t_wake, 0);
    n++;
    r->t_marker = rt_mark();             /* the probed region starts */
    if (fixed) pthread_mutex_lock(&lock);
    rec_a = n;
    rt_spin_us(gap_us);                  /* the window: a is new, b is old */
    rec_b = n;
    if (fixed) pthread_mutex_unlock(&lock);
    rt_mark_end();

    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_nsec += (long)wake_timeout_us * 1000L;
    dl.tv_sec += dl.tv_nsec / 1000000000L;
    dl.tv_nsec %= 1000000000L;
    if (sem_timedwait_monotonic(&woke, &dl) == -1) {
        r->result = RT_NOWAKE;
        return;
    }
    r->t_wake = atomic_load(&t_wake);
    r->result = atomic_load(&torn) ? RT_CORRUPT : RT_OK;
}

int main(int argc, char **argv)
{
    const char *service = RT_NAME_PREFIX "pair";
    int opt;
    while ((opt = getopt(argc, argv, "m:g:W:N:")) != -1) {
        if (opt == 'm') fixed = strcmp(optarg, "fixed") == 0;
        else if (opt == 'g') gap_us = (unsigned)atoi(optarg);
        else if (opt == 'W') wake_timeout_us = (unsigned)atoi(optarg);
        else if (opt == 'N') service = optarg;
        else { fprintf(stderr, "usage: %s -m naive|fixed [-g us] [-W us] [-N name]\n", argv[0]); return 2; }
    }
    struct sched_param sp = { .sched_priority = 20 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rt_open(NULL) == -1)
        return 1;
    rt_led_off_at_exit();
    sem_init(&woke, 0, 0);
    sem_init(&ready, 0, 0);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&lock, &ma);

    pthread_attr_t at;                   /* the interrupt thread runs above the main thread */
    struct sched_param wp = { .sched_priority = 30 };
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_FIFO);
    pthread_attr_setschedparam(&at, &wp);
    pthread_t tid;
    if (pthread_create(&tid, &at, wake_thread, NULL) != 0)
        return 1;
    sem_wait(&ready);

    int chid = rt_channel_create();
    if (chid == -1 || rt_service_attach(chid, service) == -1)
        return 1;
    rt_led(1);
    printf("pair: %s, gap %u us, wake GPIO%u, serving '%s'\n", fixed ? "fixed" : "naive", gap_us,
           rt_wake_pin(), service);
    fflush(stdout);
    return rt_serve(chid, cycle, NULL) == -1;
}
