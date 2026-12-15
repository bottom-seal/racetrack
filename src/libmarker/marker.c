/*
 * marker.c: the target side of racetrack (racetrack/marker.h). The register work is rp1.c's,
 * shared with racetrack; this file only puts it behind a small API.
 *
 * SPDX-License-Identifier: MIT
 */
#include "racetrack/marker.h"

#include <errno.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "rp1.h"

_Static_assert(RT_STAGES <= 8, "rt_startup_reply_t.t[] holds every stage");

_Static_assert(RT_PIN_MARKER == RP1_PIN_MARKER && RT_PIN_LED == RP1_PIN_LED &&
               RT_PIN_WAKE_PIO == RP1_PIN_WAKE_PIO && RT_PIN_WAKE_EXT == RP1_PIN_WAKE, "pins as in rp1.h");

static int irq_id = -1;

/* Startup timing for racetrack's restart breakdown (RT_STARTUP): ClockCycles() at the end of each
 * stage, one read each. */
static uint64_t stage_t[RT_STAGES];
static uint32_t startup_flags;

static void stage(enum rt_stage st)
{
    stage_t[st] = ClockCycles();
}

/* Runs before main() (after the loader and libc's init): when the program's own code starts. */
__attribute__((constructor)) static void stage_start(void)
{
    stage(RT_ST_START);
}

static int fast_pins(void)
{
    const char *env = getenv(RT_FAST_PINS_ENV);
    return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

/* ---- hot standby (racetrack -H) ----
 * A standby is set up like an active instance except for what is shared with the instance that serves
 * meanwhile: the pins (gpio-rp1 would drive the marker and the LED low under it), the GIC edge config,
 * and the wake interrupt. GIC 160 is one level for all of GPIO bank 0: every attacher gets each
 * interrupt and the level stays masked until all of them have unmasked, and the first to acknowledge
 * the pin's latched edge takes it from the others. So the standby attaches nothing until RT_ACTIVATE.
 *
 * rt_wake_attach_event() asks for the attach; activation (rt_activate(), in the thread that receives
 * RT_ACTIVATE) waits for that request, then attaches. A SIGEV_INTR event must be attached by the
 * thread that will InterruptWait(), so that thread blocks in the call until activation; any other
 * event is attached by the activating thread. */
static volatile sig_atomic_t standby;      /* started as a standby and not activated yet */
static volatile sig_atomic_t led_wanted;   /* rt_led() asked for while standby */
static sem_t sb_requested;  /* an attach was asked for (posted once) */
static sem_t sb_go;         /* activation -> the SIGEV_INTR thread: attach now */
static sem_t sb_done;       /* that thread -> activation: attached, result in sb_rc */
static struct sigevent sb_event;
static int sb_deferred;     /* sb_event is attached by the activating thread */
static int sb_rc;

#define SB_REQUEST_WAIT_NS 1000000000ULL  /* how long activation waits for the attach request */

static void standby_init(void)
{
    const char *env = getenv(RT_STANDBY_ENV);
    if (env == NULL || strcmp(env, "1") != 0)
        return;
    sem_init(&sb_requested, 0, 0);
    sem_init(&sb_go, 0, 0);
    sem_init(&sb_done, 0, 0);
    standby = 1;
}

int rt_is_standby(void)
{
    return standby;
}

static int sem_wait_all(sem_t *s)
{
    while (sem_wait(s) == -1)
        if (errno != EINTR)
            return -1;
    return 0;
}

static unsigned wake_pin_from(const rt_config *cfg)
{
    if (cfg != NULL && cfg->wake_pin != 0)
        return cfg->wake_pin;
    const char *env = getenv(RT_WAKE_PIN_ENV);
    if (env != NULL && env[0] != '\0')
        return (unsigned)strtoul(env, NULL, 0);
    return RT_PIN_WAKE_PIO;
}

int rt_open(const rt_config *cfg)
{
    unsigned pin = wake_pin_from(cfg);
    stage(RT_ST_OPEN);
    if (rp1_set_wake_pin(pin) == -1) {
        fprintf(stderr, "racetrack-marker: wake pin GPIO%u: only %u or %u\n", pin, RT_PIN_WAKE_PIO, RT_PIN_WAKE_EXT);
        return -1;
    }
    if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) {
        fprintf(stderr, "racetrack-marker: ThreadCtl(_NTO_TCTL_IO): %s (run as root)\n", strerror(errno));
        return -1;
    }
    standby_init();
    if (rp1_open() == -1)
        return -1;  /* rp1.c said what failed */
    stage(RT_ST_MAPPED);
    if (standby)
        return 0;  /* pins and GIC config belong to the active instance, which made them so already */
    int skipped = 0;
    if ((fast_pins() ? rp1_setup_pins_fast(&skipped) : rp1_setup_pins()) == -1)
        return -1;
    startup_flags |= skipped ? RT_STARTUP_PINS_FAST : RT_STARTUP_PINS_TOOL;
    stage(RT_ST_PINS);
    if (rp1_wake_irq_route() == -1)
        return -1;
    stage(RT_ST_OPENED);
    return 0;
}

unsigned rt_wake_pin(void)
{
    return rp1_wake_pin();
}

uint64_t rt_mark(void)
{
    rp1_marker_set(1);
    return ClockCycles();
}

void rt_mark_end(void)
{
    rp1_marker_set(0);
}

/* ---- the wake interrupt ---- */

static int wake_attach_now(const struct sigevent *ev)
{
    int id = InterruptAttachEvent(RP1_WAKE_IRQ, ev, _NTO_INTR_FLAGS_TRK_MSK);
    if (id == -1) {
        fprintf(stderr, "racetrack-marker: InterruptAttachEvent: %s\n", strerror(errno));
        return -1;
    }
    irq_id = id;
    rp1_wake_irq_enable();
    stage(RT_ST_WAKE);
    return id;
}

int rt_wake_attach_event(const struct sigevent *ev)
{
    if (!standby)
        return wake_attach_now(ev);
    if (SIGEV_GET_TYPE(ev) != SIGEV_INTR) {
        sb_event = *ev;
        sb_deferred = 1;
        sem_post(&sb_requested);
        return 0;  /* attached at activation */
    }
    sem_post(&sb_requested);
    if (sem_wait_all(&sb_go) == -1)
        return -1;
    sb_rc = wake_attach_now(ev);
    sem_post(&sb_done);
    return sb_rc;
}

/* RT_ACTIVATE: attach the wake interrupt (see "hot standby" above), take over the LED. Returns 0, or
 * -1 with errno. Runs once; an active instance returns 0 at once. */
static int rt_activate(void)
{
    if (!standby)
        return 0;
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(SB_REQUEST_WAIT_NS / 1000000000ULL);
    while (sem_timedwait_monotonic(&sb_requested, &deadline) == -1) {
        if (errno != EINTR) {
            fprintf(stderr, "racetrack-marker: activated, but the program never attached the wake interrupt\n");
            errno = ETIMEDOUT;
            return -1;
        }
    }
    /* The instance that died usually crashed inside its marked region, so the marker is still high.
     * A cold start drives it low in rp1_setup_pins(); without this the first cycle's rt_mark() makes
     * no rising edge, the injector never fires and the shot comes out NOWAKE (seen on the Pi). */
    rp1_marker_set(0);
    int rc;
    if (sb_deferred) {
        rc = wake_attach_now(&sb_event);
    } else {
        sem_post(&sb_go);
        rc = sem_wait_all(&sb_done) == -1 ? -1 : sb_rc;
    }
    if (rc == -1) {
        errno = EIO;
        return -1;
    }
    standby = 0;
    if (led_wanted)
        rp1_led_set(1);
    return 0;
}

int rt_wake_attach_pulse(int chid, int prio, int code)
{
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        fprintf(stderr, "racetrack-marker: ConnectAttach: %s\n", strerror(errno));
        return -1;
    }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, code, 0);
    return rt_wake_attach_event(&ev);
}

int rt_wake_is_mine(void)
{
    return rp1_wake_edge_latched(NULL);
}

void rt_wake_ack(void)
{
    rp1_wake_ack();
}

void rt_wake_unmask(void)
{
    InterruptUnmask(RP1_WAKE_IRQ, irq_id);
}

void rt_wake_skip(void)
{
    rp1_irq_iack();
    InterruptUnmask(RP1_WAKE_IRQ, irq_id);
}

int rt_wake_take(void)
{
    if (!rt_wake_is_mine()) {
        rt_wake_skip();
        return 0;
    }
    rt_wake_ack();
    rt_wake_unmask();
    return 1;
}

/* ---- the service ---- */

int rt_channel_create(void)
{
    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT |
                             _NTO_CHF_COID_DISCONNECT);
    if (chid == -1)
        fprintf(stderr, "racetrack-marker: ChannelCreate: %s\n", strerror(errno));
    return chid;
}

/* name_attach(NULL, ...) can't take channel flags, so the channel made by rt_channel_create() is
 * given to name_attach() through dispatch_create_channel(). */
int rt_service_attach(int chid, const char *name)
{
    dispatch_t *dpp = dispatch_create_channel(chid, 0);
    if (dpp == NULL) {
        fprintf(stderr, "racetrack-marker: dispatch_create_channel: %s\n", strerror(errno));
        return -1;
    }
    const char *env = getenv(RT_SERVICE_ENV);
    if (env != NULL && env[0] != '\0')
        name = env;
    if (name_attach(dpp, name, 0) == NULL) {
        fprintf(stderr, "racetrack-marker: name_attach %s: %s\n", name, strerror(errno));
        return -1;
    }
    stage(RT_ST_NAMED);
    return 0;
}

void rt_handle_message(int rcvid, const void *msg, rt_cycle_fn fn, void *arg)
{
    const rt_hdr_t *hdr = msg;
    if (hdr->type == _IO_CONNECT) {
        MsgReply(rcvid, EOK, NULL, 0);
    } else if (hdr->type == RT_ACTIVATE) {
        if (rt_activate() == 0)
            MsgReply(rcvid, EOK, NULL, 0);
        else
            MsgError(rcvid, errno);
    } else if (hdr->type == RT_CYCLE && standby) {
        MsgError(rcvid, EAGAIN);  /* no wake interrupt yet: activate first */
    } else if (hdr->type == RT_CYCLE) {
        rt_cycle_reply_t reply = { .result = RT_OK, .cycles_per_sec = rp1_cycles_per_sec() };
        fn(arg, &reply);
        MsgReply(rcvid, EOK, &reply, sizeof reply);
    } else if (hdr->type == RT_STARTUP) {
        rt_startup_reply_t reply = { .stages = RT_STAGES, .flags = startup_flags, .tools = rp1_tool_runs(),
                                     .cycles_per_sec = rp1_cycles_per_sec() };
        memcpy(reply.t, stage_t, sizeof stage_t);
        MsgReply(rcvid, EOK, &reply, sizeof reply);
    } else {
        MsgError(rcvid, ENOSYS);
    }
}

int rt_serve(int chid, rt_cycle_fn fn, void *arg)
{
    for (;;) {
        union {
            struct _pulse pulse;
            rt_hdr_t hdr;
            rt_cycle_msg_t cycle;
        } msg;
        int rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            fprintf(stderr, "racetrack-marker: MsgReceive: %s\n", strerror(errno));
            return -1;
        }
        if (rcvid > 0) {
            rt_handle_message(rcvid, &msg, fn, arg);
        } else if (msg.pulse.code == RT_PULSE_WAKE) {
            rt_wake_ack();  /* a wake outside a cycle: nothing is waiting for it */
            rt_wake_unmask();
        } else if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
            ConnectDetach(msg.pulse.scoid);
        }
    }
}

/* ---- helpers ---- */

/* A standby leaves the LED to the active instance: it only remembers the wish until activation. */
void rt_led(int on)
{
    if (standby)
        led_wanted = on;
    else
        rp1_led_set(on);
}

static void led_off(void)
{
    if (!standby)
        rp1_led_set(0);
}

/* Only async-signal-safe work: one register write, then die of the same signal so the exit status
 * still says which signal it was. */
static void led_off_on_signal(int sig)
{
    if (!standby)
        rp1_led_set(0);
    signal(sig, SIG_DFL);
    raise(sig);
}

void rt_led_off_at_exit(void)
{
    atexit(led_off);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = led_off_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

uint64_t rt_cycles_per_sec(void)
{
    return rp1_cycles_per_sec();
}

void rt_spin_us(unsigned us)
{
    rp1_spin_us(us);
}
