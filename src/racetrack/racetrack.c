/*
 * racetrack: sweeps the wake delay across the cluster's sleep entry and records what happens.
 * For every shot the injector waits for the GPIO17 marker, fires a wake pulse after delay_ns, and
 * the cluster reports whether it woke up, lost the wake, or crashed.
 *
 *   racetrack -m naive|fixed -i <tty> | -I pio  -s <start_ns> -e <stop_ns> -t <step_ns> -r <repeats>
 *             [-o out.csv] [-a gap1_us -b gap2_us] [-c /usr/bin/cluster] [-S]
 *   racetrack -d -i <tty> | -I pio  [-m naive|fixed] [-a gap1_us -b gap2_us] [-c /usr/bin/cluster] [-S]
 *   racetrack -m naive|fixed -i <tty> | -I pio  -A -s <start_ns> -e <stop_ns> [-t <coarse_step_ns>]
 *             [-r <k>] [-R <resolution_ns>] [-J summary.txt] [-o out.csv] ...
 *   racetrack -I pio -T | -K <shots>
 *
 * -A hunts the zone edges instead of sweeping uniformly (adaptive.c): a coarse pass every -t ns
 * (default 2000), bisection of every change between neighbours down to -R ns (default 50) with -r
 * shots per probe (default 5), then a dense sample across each transition band. The CSV gets every
 * shot as usual (delays in search order); the summary of zones and bands goes to stderr and -J.
 *
 * Injectors: -i <tty> is the external probe on a serial port, which drives GPIO27. -I pio is a PIO
 * program inside RP1 (src/common/inj_pio.c) that drives GPIO23; the spawned cluster gets -w 23. It
 * self-tests at startup (does PIO see the marker?); -T runs only the self-test.
 *
 * With -d it serves /dev/racetrack instead (device.c): write commands, read the status.
 * By default racetrack spawns the cluster and respawns it after a crash. With -S slm owns it
 * (image/slm-racetrack.xml): racetrack only reconnects and reports how long the restart took.
 * With -HH / -H (hot standby, opt-in, off by default) a second instance waits fully started and
 * takes over after a crash; -HH waits for the next standby before the next shot, -H spawns it while
 * the shots go on (see "-H: hot standby" below).
 *
 * The GPIO22 status LED is on while a cluster serves. A crashed cluster can't switch it off (the pin
 * keeps its level), so racetrack does when a MsgSend fails, in both modes.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "adaptive.h"
#include "inj_pio.h"
#include "racetrack.h"
#include "rp1.h"
#include "spawn_env.h"

#define MY_PRIO            15
#define CONNECT_MS         2000      /* for a cluster we spawned */
#define CONNECT_SLM_MS     3000      /* for slm to restart its cluster (-S) */
#define CONNECT_POLL_US    20000     /* retry backoff: 1 ms, doubling up to this */
#define CONNECT_FAST_US    50        /* -F: busy-wait this long between name_open() tries */
#define SHOT_REPLY_MS      500
#define SETUP_REPLY_MS     300
#define ARM_DELAY_US       2000      /* let the injector parse SHOT before the marker rises */
#define WAKE_MARGIN_US     50        /* -W must be at least the last delay + this */
#define INJ_STEP_NS        8         /* injector delay resolution (racetrack-injector 0.1, 125 MHz) */

extern char **environ;

static const char *const inj_names[INJ_STATUSES] = { "OK", "MISS", "TIMEOUT" };

static int use_pio;     /* -I pio: the PIO injector instead of the serial one */
static int pio_armed;   /* the current shot's delay reached the PIO SM */

/* Any of -F's restart items still in effect after -Z: the restart times are then not the restart as
 * originally measured, and the output says so. */
static int fast_any(const struct options *o)
{
    return opt_on(o, OPT_PINCHECK) || opt_on(o, OPT_POLL) || opt_on(o, OPT_NOCORE);
}

/* The target process: the cluster, or a -P program. */
struct cluster {
    const char *name;  /* service name */
    const char *label; /* "cluster" or the program's name */
    pid_t pid;         /* our child, -1 if none (always -1 with -S) */
    pid_t server;      /* process behind coid, kept after a crash to recognize a stale name */
    int coid;
    uint64_t lost_us;  /* when the last MsgSend failed */
    /* restart breakdown, ClockCycles() */
    uint64_t t_fail, t_kill, t_reaped, t_spawned, t_connected;
    int tries;         /* name_open() calls of the last connect */
};

volatile sig_atomic_t stop_requested;

/* Progress and summary lines: stdout, or stderr when the CSV goes to stdout (set in main()). */
static FILE *progress;

/* Where the time of a sweep or search goes, in ClockCycles (two reads per phase, ~40 ns each):
 * arm = handing the delay to the injector, cycle = the MsgSend (the cluster's whole cycle; for a
 * crash: until the kernel fails the send), done = collecting the injector's completion, restart =
 * respawn and reconnect after a crash. The rest of the wall time is racetrack's own bookkeeping
 * (search logic, CSV, log lines). */
enum phase { PH_ARM, PH_CYCLE, PH_DONE, PH_RESTART, PHASES };
static const char *const phase_names[PHASES] = { "arm", "cycle", "completion", "restart" };
static struct {
    uint64_t sum[PHASES], max[PHASES];
    long n[PHASES];
    uint64_t cycle_sum[SHOT_RESULTS];  /* the cycle phase per result class */
    long cycle_n[SHOT_RESULTS];
} tb;

static void tb_add(enum phase ph, uint64_t t0)
{
    uint64_t dt = ClockCycles() - t0;
    tb.sum[ph] += dt;
    tb.n[ph]++;
    if (dt > tb.max[ph])
        tb.max[ph] = dt;
}

static double cycles_to_us(uint64_t c)
{
    return (double)c * 1e6 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

/* Where a restart goes (-A and sweeps, without -S): from the failed MsgSend to the reconnect, in
 * consecutive stamps. racetrack's own, plus the target's startup stages (RT_STARTUP), all in
 * ClockCycles(), which is one clock for every process. Who owns each step: QNX (procnto, loader),
 * target (its own main()), ours (racetrack or the marker library: the harness). */
enum rb_step { RB_KILL, RB_REAP, RB_SPAWN, RB_LOAD, RB_MAIN, RB_MAP, RB_PINS, RB_ROUTE, RB_ATTACH, RB_NAME, RB_POLL,
               RB_STEPS };
static const char *const rb_names[RB_STEPS] = {
    "crash seen -> kill: injector completion, CSV row (ours)",
    "kill + waitpid: teardown of the crashed process (QNX)",
    "posix_spawn() returns (QNX: procnto creates the process)",
    "-> library constructor: loader, libc init (QNX)",
    "-> rt_open(): the target's main() (target)",
    "rt_open: I/O privity, map RP1 (QNX + ours)",
    "pin setup: gpio-rp1 runs, or the -F check (ours)",
    "wake IRQ routing, MIP/GIC (ours)",
    "-> wake IRQ attached: display, channel, thread (target + QNX)",
    "-> name_attach() done (QNX)",
    "-> racetrack's name_open() succeeds: polling (ours)",
};
static struct {
    int64_t sum[RB_STEPS], min[RB_STEPS], max[RB_STEPS];
    long n;              /* restarts with the target's stages */
    long n_plain;        /* restarts without them (target without RT_STARTUP) */
    int64_t plain_sum;   /* those: spawned -> connected */
    long tries, tools, fast, restarts;
    long fail_errno[3];  /* the failed MsgSend: ESRCH, EBADF, other */
    long dead_at_fail;   /* the child had already exited when the MsgSend failed */
    long fail_n;
} rb;

static void rb_step(int i, int64_t dt)
{
    if (rb.n == 1 || dt < rb.min[i])
        rb.min[i] = dt;
    if (rb.n == 1 || dt > rb.max[i])
        rb.max[i] = dt;
    rb.sum[i] += dt;
}

/* A step can be negative: the child may run its constructor before posix_spawn() returns here. */
static double scycles_to_us(int64_t c)
{
    return c < 0 ? -cycles_to_us((uint64_t)-c) : cycles_to_us((uint64_t)c);
}

static void rb_print(FILE *f)
{
    if (rb.restarts > 0)
        fprintf(f, "restart breakdown, %ld restarts (avg us, min, max):\n", rb.restarts);
    if (rb.n > 0)
        for (int i = 0; i < RB_STEPS; i++)
            fprintf(f, "  %-64s %8.1f %8.1f %8.1f\n", rb_names[i], scycles_to_us(rb.sum[i] / rb.n),
                    scycles_to_us(rb.min[i]), scycles_to_us(rb.max[i]));
    if (rb.n_plain > 0)
        fprintf(f, "  %ld restarts without the target's stages: spawned -> connected avg %.1f us\n", rb.n_plain,
                scycles_to_us(rb.plain_sum / rb.n_plain));
    if (rb.restarts > 0)
        fprintf(f, "  name_open tries per connect %.2f; gpio-rp1 runs per start %.2f; -F skipped them in %ld\n",
                (double)rb.tries / rb.restarts, rb.n ? (double)rb.tools / rb.n : 0.0, rb.fast);
    if (rb.fail_n)
        fprintf(f, "crash detection: MsgSend failed with ESRCH %ld, EBADF %ld, other %ld; the child had already "
                "exited (waitid WNOWAIT) at %ld of %ld\n", rb.fail_errno[0], rb.fail_errno[1], rb.fail_errno[2],
                rb.dead_at_fail, rb.fail_n);
}

/* After a restart (its time already taken): ask the target for its startup stages and add them. */
static void rb_add(const struct cluster *c)
{
    rt_hdr_t q = { .type = RT_STARTUP };
    rt_startup_reply_t st;
    rb.restarts++;
    rb.tries += c->tries;
    memset(&st, 0, sizeof st);
    int ok = MsgSend(c->coid, &q, sizeof q, &st, sizeof st) == 0 && st.stages >= RT_STAGES;
    for (int i = 0; ok && i < RT_STAGES; i++)
        ok = st.t[i] != 0;
    if (!ok) {
        rb.n_plain++;
        rb.plain_sum += (int64_t)(c->t_connected - c->t_spawned);
        return;
    }
    uint64_t t[RB_STEPS + 1] = { c->t_fail, c->t_kill, c->t_reaped, c->t_spawned, st.t[RT_ST_START], st.t[RT_ST_OPEN],
                                 st.t[RT_ST_MAPPED], st.t[RT_ST_PINS], st.t[RT_ST_OPENED], st.t[RT_ST_WAKE],
                                 st.t[RT_ST_NAMED], c->t_connected };
    rb.n++;
    for (int i = 0; i < RB_STEPS; i++)
        rb_step(i, (int64_t)(t[i + 1] - t[i]));
    rb.tools += st.tools;
    rb.fast += (st.flags & RT_STARTUP_PINS_FAST) != 0;
}

/* The MsgSend to the target failed: how, and was the child already gone (exited, not yet reaped)? */
static void rb_fail(const struct cluster *c, int err)
{
    rb.fail_n++;
    rb.fail_errno[err == ESRCH ? 0 : err == EBADF ? 1 : 2]++;
    siginfo_t si;
    memset(&si, 0, sizeof si);
    if (c->pid > 0 && waitid(P_PID, (id_t)c->pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == c->pid)
        rb.dead_at_fail++;
}

/* -Q: what the search cost between shots, for tb_print(). */
static struct {
    int on;
    double search_ms, model_ms, log_ms, hidden_ms;
} qt;

static void tb_print(FILE *f, uint64_t wall)
{
    uint64_t phases = 0;
    fprintf(f, "time: %.1f ms wall\n", cycles_to_us(wall) / 1000);
    for (int ph = 0; ph < PHASES; ph++) {
        phases += tb.sum[ph];
        if (tb.n[ph])
            fprintf(f, "  %-10s %9.1f ms  %5.1f %%  n %4ld  avg %8.1f us  max %8.1f us\n", phase_names[ph],
                    cycles_to_us(tb.sum[ph]) / 1000, wall ? 100.0 * tb.sum[ph] / wall : 0.0, tb.n[ph],
                    cycles_to_us(tb.sum[ph] / tb.n[ph]), cycles_to_us(tb.max[ph]));
    }
    for (int c = 0; c < SHOT_RESULTS; c++)
        if (tb.cycle_n[c])
            fprintf(f, "    cycle %-6s %9.1f ms  n %4ld  avg %8.1f us\n", rt_result_names[c],
                    cycles_to_us(tb.cycle_sum[c]) / 1000, tb.cycle_n[c], cycles_to_us(tb.cycle_sum[c] / tb.cycle_n[c]));
    uint64_t rest = wall > phases ? wall - phases : 0;
    fprintf(f, "  %-10s %9.1f ms  %5.1f %%  (search logic, CSV, log lines)\n", "other", cycles_to_us(rest) / 1000,
            wall ? 100.0 * rest / wall : 0.0);
    if (qt.on)
        fprintf(f, "  search     %9.1f ms between shots: model %.1f ms, log lines %.1f ms; %.1f ms of it while a restart"
                " ran (hidden), %.1f ms on the critical path\n", qt.search_ms, qt.model_ms, qt.log_ms, qt.hidden_ms,
                qt.search_ms - qt.hidden_ms);
    rb_print(f);
}

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t now_ms(void)
{
    return now_us() / 1000u;
}

/* ---- injector: line protocol over a serial port ---- */

static int inj_fd = -1;
static char inj_buf[512];
static size_t inj_len;

static int inj_open(const char *tty)
{
    inj_fd = open(tty, O_RDWR | O_NOCTTY);
    if (inj_fd == -1) {
        fprintf(stderr, "racetrack: open %s: %s\n", tty, strerror(errno));
        return -1;
    }
    struct termios t;
    if (tcgetattr(inj_fd, &t) == -1) {
        perror("tcgetattr");
        return -1;
    }
    cfmakeraw(&t);
    cfsetispeed(&t, B115200);
    cfsetospeed(&t, B115200);
    if (tcsetattr(inj_fd, TCSANOW, &t) == -1) {
        perror("tcsetattr");
        return -1;
    }
    tcflush(inj_fd, TCIOFLUSH);
    return 0;
}

static int inj_send(const char *fmt, ...)
{
    char line[128];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (len < 0 || len >= (int)sizeof line - 1)
        return -1;
    line[len++] = '\n';
    for (int done = 0; done < len;) {
        ssize_t n = write(inj_fd, line + done, (size_t)(len - done));
        if (n == -1) {
            if (errno == EINTR && !stop_requested)
                continue;
            return -1;
        }
        done += (int)n;
    }
    return 0;
}

/* Take one complete line out of inj_buf, without the line ending. */
static int inj_take_line(char *line, size_t size)
{
    char *nl = memchr(inj_buf, '\n', inj_len);
    if (nl == NULL)
        return 0;
    size_t len = (size_t)(nl - inj_buf);
    size_t copy = len < size - 1 ? len : size - 1;
    memcpy(line, inj_buf, copy);
    line[copy] = '\0';
    if (copy > 0 && line[copy - 1] == '\r')
        line[copy - 1] = '\0';
    inj_len -= len + 1;
    memmove(inj_buf, nl + 1, inj_len);
    return 1;
}

/* Returns 1 with a line, 0 on timeout, -1 on error or stop request. */
static int inj_read_line(char *line, size_t size, int timeout_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        if (inj_take_line(line, size))
            return 1;
        if (inj_len == sizeof inj_buf)
            inj_len = 0;  /* overlong garbage without a newline */
        uint64_t now = now_ms();
        if (now >= deadline)
            return 0;
        struct pollfd pfd = { .fd = inj_fd, .events = POLLIN };
        int rc = poll(&pfd, 1, (int)(deadline - now));
        if (rc == -1 && errno != EINTR)
            return -1;
        if (stop_requested)
            return -1;
        if (rc <= 0)
            continue;
        ssize_t n = read(inj_fd, inj_buf + inj_len, sizeof inj_buf - inj_len);
        if (n > 0)
            inj_len += (size_t)n;
    }
}

static int inj_expect(const char *prefix, char *line, size_t size, int timeout_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= deadline)
            return 0;
        int rc = inj_read_line(line, size, (int)(deadline - now));
        if (rc <= 0)
            return rc;
        if (strncmp(line, prefix, strlen(prefix)) == 0)
            return 1;
        fprintf(stderr, "injector: ignored '%s'\n", line);
    }
}

/* Send one setting. The firmware answers a setting with its INFO line, which shows the new value as
 * e.g. "edge=R" or "width_ns=1000", and an unknown command with "ERR ...". */
static int inj_configure(const char *cmd, const char *expect)
{
    char line[256];
    if (inj_send("%s", cmd) == -1 || inj_read_line(line, sizeof line, SETUP_REPLY_MS) != 1) {
        fprintf(stderr, "racetrack: injector: %s -> (no reply)\n", cmd);
        return -1;
    }
    if (strncmp(line, "INFO", 4) != 0 || strstr(line, expect) == NULL) {
        fprintf(stderr, "racetrack: injector: %s -> '%s', expected an INFO line with %s\n", cmd, line, expect);
        return -1;
    }
    fprintf(progress, "injector: %s -> %s\n", cmd, line);
    return 0;
}

static int inj_setup(void)
{
    char line[256];
    inj_send("INFO");
    if (inj_expect("INFO", line, sizeof line, 1000) != 1) {
        fprintf(stderr, "racetrack: injector did not answer INFO\n");
        return -1;
    }
    fprintf(progress, "injector: %s\n", line);
    if (inj_configure("EDGE R", " edge=R ") == -1 || inj_configure("POL L", " pol=L ") == -1 ||
        inj_configure("WIDTH 1000", " width_ns=1000 ") == -1 || inj_configure("TIMEOUT 200", " timeout_ms=200 ") == -1)
        return -1;
    return 0;
}

/* Throw away anything the injector sent before this shot (a late reply to an earlier one), so it
 * can't be taken as this shot's reply. */
static void inj_discard_input(void)
{
    inj_len = 0;
    tcflush(inj_fd, TCIFLUSH);
}

/* Wait for "SHOT <i> <delay_ns> OK|MISS" for this shot. The firmware may round the delay to its
 * step (step_ns in its INFO line), so an echo within one step counts as this shot's; a reply for
 * another delay is a late one from an earlier shot and is skipped. */
static enum inj_status inj_wait_shot(long long delay_ns)
{
    uint64_t deadline = now_ms() + SHOT_REPLY_MS;
    for (;;) {
        char line[256], word[16];
        long long echoed;
        uint64_t now = now_ms();
        if (now >= deadline || inj_expect("SHOT ", line, sizeof line, (int)(deadline - now)) != 1)
            return INJ_TIMEOUT;
        if (sscanf(line, "SHOT %*s %lld %15s", &echoed, word) != 2) {
            fprintf(stderr, "injector: unexpected '%s'\n", line);
            return INJ_TIMEOUT;
        }
        if (llabs(echoed - delay_ns) >= INJ_STEP_NS) {
            fprintf(stderr, "injector: ignored '%s' (late, this shot is %lld ns)\n", line, delay_ns);
            continue;
        }
        if (strcmp(word, "OK") == 0)
            return INJ_OK;
        if (strcmp(word, "MISS") == 0)
            return INJ_MISS;
        fprintf(stderr, "injector: unexpected '%s'\n", line);
        return INJ_TIMEOUT;
    }
}

/* ---- injector backend ---- */

/* Before the cluster's cycle: give the injector this shot's delay. */
static void inj_arm(long long delay_ns)
{
    if (use_pio) {
        pio_armed = inj_pio_arm(delay_ns) == 0;  /* the SM has the count when this returns */
        return;
    }
    inj_discard_input();
    inj_send("SHOT %lld", delay_ns);
    tcdrain(inj_fd);
    usleep(ARM_DELAY_US);
}

/* After the cycle. PIO: FIRED -> OK, no marker edge within INJ_PIO_TIMEOUT_MS -> MISS (as the probe's
 * own TIMEOUT 200 reports MISS), a failed firmware call -> TIMEOUT (as a probe that does not answer). */
static enum inj_status inj_result(long long delay_ns)
{
    if (!use_pio)
        return inj_wait_shot(delay_ns);
    if (!pio_armed)
        return INJ_TIMEOUT;
    switch (inj_pio_wait()) {
    case INJ_PIO_FIRED: return INJ_OK;
    case INJ_PIO_MISS: return INJ_MISS;
    default: return INJ_TIMEOUT;
    }
}

/* ---- cluster process ---- */

#define MAX_TARGET_ARGS 32

/* A -P target gets -m and -W (if given) and the arguments after --, and its wake pin in the
 * environment (RT_WAKE_PIN_ENV, read by rt_open()). */
static const char *spawn_target_args(const struct options *o, char **argv)
{
    int argc = 0;
    argv[argc++] = (char *)o->target_path;
    if (o->mode) {
        argv[argc++] = "-m";
        argv[argc++] = (char *)o->mode;
    }
    if (o->wake_timeout) {
        argv[argc++] = "-W";
        argv[argc++] = (char *)o->wake_timeout;
    }
    for (int i = 0; i < o->n_target_args; i++)
        argv[argc++] = o->target_args[i];
    argv[argc] = NULL;
    return o->target_path;
}

static const char *spawn_cluster_args(const struct options *o, char **argv)
{
    char *fixed[] = { (char *)o->cluster_path, "-m", (char *)o->mode, "-a", (char *)o->gap1, "-b", (char *)o->gap2 };
    int argc = 0;
    for (; argc < (int)(sizeof fixed / sizeof fixed[0]); argc++)
        argv[argc] = fixed[argc];
    if (o->wake_timeout) {
        argv[argc++] = "-W";
        argv[argc++] = (char *)o->wake_timeout;
    }
    if (use_pio) {
        argv[argc++] = "-w";
        argv[argc++] = "23";
    }
    argv[argc] = NULL;
    return o->cluster_path;
}

#define SPAWN_ENV_MAX 256

/* One spawn at a time: with -H the standby helper thread spawns while the main thread may fall back to
 * a cold start, and both the -F (nocore) RLIMIT_CORE switch and the environment are process-wide. */
static pthread_mutex_t spawn_lock = PTHREAD_MUTEX_INITIALIZER;

/* Spawn the target; *t_spawned (if not NULL) is ClockCycles() when posix_spawn() returned.
 * instance NULL: as always, the settings for the child go into our own environment. With -H,
 * instance is the instance's own service name and the environment is built for the child instead
 * (spawn_env()), so the standby helper thread can spawn while the main thread runs; standby sets
 * RACETRACK_STANDBY=1, else it is removed. */
static int spawn_process(const struct options *o, const char *instance, int standby, pid_t *pid,
                         uint64_t *t_spawned)
{
    char *argv[MAX_TARGET_ARGS + 6];
    int pincheck = opt_on(o, OPT_PINCHECK);  /* the marker library skips gpio-rp1 when the pins are set up */
    pthread_mutex_lock(&spawn_lock);
    const char *path = o->target_path ? spawn_target_args(o, argv) : spawn_cluster_args(o, argv);
    char *const *envp = environ;
    char *env[SPAWN_ENV_MAX], service[128];
    if (instance == NULL) {
        if (pincheck)
            setenv(RT_FAST_PINS_ENV, "1", 1);
        else
            unsetenv(RT_FAST_PINS_ENV);
        if (o->target_path) {
            setenv(RT_WAKE_PIN_ENV, use_pio ? "23" : "27", 1);
            setenv(RT_SERVICE_ENV, o->service, 1);
        }
    } else {
        snprintf(service, sizeof service, "%s=%s", RT_SERVICE_ENV, instance);
        char *changes[] = { service, standby ? RT_STANDBY_ENV "=1" : RT_STANDBY_ENV,
                            pincheck ? RT_FAST_PINS_ENV "=1" : RT_FAST_PINS_ENV,
                            use_pio ? RT_WAKE_PIN_ENV "=23" : RT_WAKE_PIN_ENV "=27" };
        int n_changes = o->target_path ? 4 : 3;  /* the cluster gets its pin as -w */
        if (spawn_env(env, SPAWN_ENV_MAX, environ, changes, n_changes) == -1) {
            pthread_mutex_unlock(&spawn_lock);
            fprintf(stderr, "racetrack: environment too large to spawn %s\n", path);
            return -1;
        }
        envp = env;
    }
    /* The child would inherit the caller's signal mask; the /dev/racetrack worker blocks SIGTERM,
     * and cluster_stop() relies on it.
     * The child gets its own process group (pgroup 0 = its pid): in racetrack's group, a Ctrl-C at the
     * terminal would kill it too, and the shot in flight would look like a crash. racetrack stops it. */
    posix_spawnattr_t attr;
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);
    /* When the CSV goes to stdout, the cluster's own messages go to stderr with ours. */
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (progress != stdout)
        posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
    /* -F (nocore): no core dump for the target. dumper writes one on every crash (~3 ms, the process
     * is not gone until it is written; speed2 E6). A child inherits its resource limits, so lower
     * RLIMIT_CORE to 0 ("no core file", QNX setrlimit()) around the spawn only; dumper stays on for
     * every other process, racetrack included. With -H this covers the standbys too (spawned here). */
    struct rlimit core_saved;
    int core_off = opt_on(o, OPT_NOCORE) && getrlimit(RLIMIT_CORE, &core_saved) == 0;
    if (core_off) {
        struct rlimit none = core_saved;
        none.rlim_cur = 0;
        if (setrlimit(RLIMIT_CORE, &none) == -1)
            core_off = 0;
    }
    int rc = posix_spawn(pid, path, &fa, &attr, argv, envp);
    if (core_off)
        (void)setrlimit(RLIMIT_CORE, &core_saved);
    if (t_spawned)
        *t_spawned = ClockCycles();
    pthread_mutex_unlock(&spawn_lock);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        fprintf(stderr, "racetrack: spawn %s: %s\n", path, strerror(rc));
        return -1;
    }
    return 0;
}

/* ConnectServerInfo() returns the next higher coid if coid is gone, so check that it is ours. */
static pid_t server_pid(int coid)
{
    struct _server_info info;
    return ConnectServerInfo(0, coid, &info) == coid ? info.pid : -1;
}

/* -F: wait between name_open() tries without sleeping: usleep() ends on a clock tick (1 ms), so the
 * backoff below finds a target that is ready after ~5 ms only at ~7 ms or later. */
static void spin_us(unsigned us)
{
    uint64_t end = ClockCycles() + (uint64_t)us * SYSPAGE_ENTRY(qtime)->cycles_per_sec / 1000000u;
    while (ClockCycles() < end && !stop_requested) {
    }
}

/* name_open() with retry and backoff (-F: tight polling). A name still served by the process that
 * just failed (c->server) is skipped: it can outlive the failed MsgSend() until its owner is fully
 * gone. */
static int cluster_connect(struct cluster *c, int timeout_ms, int fast)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    useconds_t pause = 1000;
    c->tries = 0;
    while (!stop_requested) {
        c->tries++;
        c->coid = name_open(c->name, 0);
        if (c->coid != -1) {
            pid_t server = server_pid(c->coid);
            if (server == -1 || server != c->server) {
                c->t_connected = ClockCycles();
                if (server != -1)  /* keep the last known pid for the stale-name check */
                    c->server = server;
                return 0;
            }
            name_close(c->coid);
            c->coid = -1;
        }
        if (c->pid > 0 && waitpid(c->pid, NULL, WNOHANG) == c->pid) {
            c->pid = -1;
            fprintf(stderr, "racetrack: %s exited during startup\n", c->label);
            return -1;
        }
        if (now_ms() >= deadline)
            break;
        if (fast) {
            spin_us(CONNECT_FAST_US);
            continue;
        }
        usleep(pause);
        pause = pause * 2 < CONNECT_POLL_US ? pause * 2 : CONNECT_POLL_US;
    }
    fprintf(stderr, "racetrack: cannot connect to '%s'\n", c->name);
    return -1;
}

/* Without -S: spawn a cluster and connect. With -S: wait for the one slm runs (or restarts).
 * A connected cluster is serving, so the LED is switched on here too: with -S, slm can restart the
 * cluster, and the cluster switch it on, before racetrack has switched it off for the crash. */
static int cluster_start(struct cluster *c, const struct options *o)
{
    int rc, poll = opt_on(o, OPT_POLL);
    if (o->external)
        rc = cluster_connect(c, CONNECT_SLM_MS + (int)o->demo_ms, poll);
    else
        rc = spawn_process(o, NULL, 0, &c->pid, &c->t_spawned) == -1 ? -1 : cluster_connect(c, CONNECT_MS, poll);
    if (rc == 0)
        rp1_led_set(1);
    return rc;
}

static void cluster_reap(struct cluster *c)
{
    int status;
    pid_t pid = c->pid;
    if (c->coid != -1)
        name_close(c->coid);
    c->coid = -1;
    c->pid = -1;
    if (pid <= 0 || waitpid(pid, &status, 0) != pid)
        return;
    if (WIFSIGNALED(status))
        fprintf(progress, "%s %d killed by signal %d (%s)\n", c->label, pid, WTERMSIG(status),
                strsignal(WTERMSIG(status)));
    else if (WIFEXITED(status))
        fprintf(progress, "%s %d exited with status %d\n", c->label, pid, WEXITSTATUS(status));
}

static void demo_label(const struct options *o)
{
    if (o->demo_ms > 0)
        fprintf(stderr, "racetrack: DEMO MODE: restart slowed by %u ms for visibility (not real restart time)%s\n",
                o->demo_ms, o->external ? ", by the slm component's cluster -D" : "");
}

/* -D without -S: wait before the respawn so the LED stays visibly off. With -S the cluster waits. */
static void demo_pause(const struct options *o)
{
    if (o->demo_ms == 0 || o->external)
        return;
    struct timespec ts = { .tv_sec = o->demo_ms / 1000u, .tv_nsec = (long)(o->demo_ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !stop_requested) {
    }
}

static void cluster_stop(struct cluster *c)
{
    if (c->pid > 0)
        kill(c->pid, SIGTERM);
    cluster_reap(c);
}

static void add_restart(struct restarts *r, long long us)
{
    if (r == NULL)
        return;
    if (r->n == 0 || us < r->min_us)
        r->min_us = us;
    if (us > r->max_us)
        r->max_us = us;
    r->sum_us += us;
    r->n++;
}

/* ---- -H: hot standby ----
 *
 * Besides the active instance a second one is kept started and waiting: spawned with
 * RACETRACK_STANDBY=1 under its own name <service>-h<n>, so it does all of its setup (process, I/O
 * privileges, RP1 mapping, channel, threads, name) but leaves the pins and the wake interrupt to the
 * active one (racetrack/marker.h). It is ready when name_open() gets through: the name is published
 * after the setup, and the connect itself is answered by its MsgReceive() loop.
 *
 * After a crash (cluster_failover()): collect the dead instance first (waitpid), because its
 * interrupt attach goes with the process and may still hold GIC 160 masked (the naive cluster dies
 * between InterruptWait() and InterruptUnmask(); _NTO_INTR_FLAGS_TRK_MSK unmasks at detach), then
 * RT_ACTIVATE to the standby over the connection opened beforehand. Its reply says the wake
 * interrupt is attached, so the next RT_CYCLE goes to a cluster as ready as a freshly started one.
 * Only then a helper thread (below racetrack's priority) spawns the next standby. -H lets the shots
 * go on meanwhile (fastest, but the spawn on another core moves the CRASH->OK border ~2-3 us later,
 * results/hot-standby E3); -HH, the safe mode, waits for it before the next shot (borders as cold).
 * Unique names mean no instance ever waits for the name of a dying one.
 *
 * With the other switches: -F nocore and pincheck apply to every spawn here (spawn_process()); a
 * standby skips the pin setup anyway and activation drives the marker low. A failover is not a
 * restart for the breakdown (rb): it has its own parts in hot_print(); a cold start that replaces a
 * failed failover is counted there too. With -Q overlap the failover runs in the restarter thread,
 * like a restart: that thread is the only one touching the cluster until the next hunt_shot() waits
 * for it, the standby state is under hot.lock, and -HH's wait is part of the restart it waits for. */

#define HELPER_PRIO      10
#define STANDBY_POLL_US  250   /* the helper's name_open() retry: also the resolution of the respawn time */

enum sb_state { SB_NONE, SB_WANTED, SB_STARTING, SB_READY, SB_FAILED };

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;       /* state changes, quit */
    pthread_t helper;
    int helper_running;
    int quit;
    enum sb_state state;
    const struct options *o;
    unsigned next_n;           /* instance number of the next spawn */
    pid_t pid;                 /* SB_READY: the standby and its connection */
    int coid;
    char name[96];
    char active_name[96];      /* the active instance's name (struct cluster points to it) */
    struct restarts respawn;   /* standby spawn -> connectable, us (in the background) */
    struct restarts reap;      /* failover: crash seen -> dead instance collected, us */
    struct restarts activate;  /* failover: RT_ACTIVATE round trip, us */
    int not_ready;             /* crashes that found no ready standby and had to wait for it */
    int cold;                  /* crashes that fell back to a cold start */
    int failed;                /* standbys that never became ready */
} hot = { .lock = PTHREAD_MUTEX_INITIALIZER, .coid = -1, .pid = -1 };

/* The helper reads stop_requested and quit without the lock: an int read, at worst one poll late. */
static int helper_should_stop(void)
{
    return stop_requested || *(volatile int *)&hot.quit;
}

/* name_open() until the standby answers; -1 if it exits (then *pid is -1: already collected) or the
 * time is up. */
static int standby_connect(const char *name, pid_t *pid)
{
    uint64_t deadline = now_ms() + CONNECT_MS;
    while (!helper_should_stop()) {
        int coid = name_open(name, 0);
        if (coid != -1)
            return coid;
        if (waitpid(*pid, NULL, WNOHANG) == *pid) {
            fprintf(stderr, "racetrack: standby %s exited during startup\n", name);
            *pid = -1;
            return -1;
        }
        if (now_ms() >= deadline) {
            fprintf(stderr, "racetrack: standby %s not connectable after %d ms\n", name, CONNECT_MS);
            return -1;
        }
        usleep(STANDBY_POLL_US);
    }
    return -1;
}

static void standby_discard(pid_t pid, int coid)
{
    if (coid != -1)
        name_close(coid);
    if (pid > 0) {
        kill(pid, SIGTERM);  /* a standby's handler leaves the LED alone */
        waitpid(pid, NULL, 0);
    }
}

static void *standby_helper(void *arg)
{
    (void)arg;
    /* SIGINT/SIGTERM go to the main thread, whose blocking calls they must interrupt (EINTR). The
     * children get an empty mask from spawn_process() all the same. */
    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGINT);
    sigaddset(&stop, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stop, NULL);
    pthread_mutex_lock(&hot.lock);
    for (;;) {
        while (!hot.quit && hot.state != SB_WANTED)
            pthread_cond_wait(&hot.cond, &hot.lock);
        if (hot.quit)
            break;
        hot.state = SB_STARTING;
        unsigned n = hot.next_n++;
        pthread_mutex_unlock(&hot.lock);

        char name[sizeof hot.name];
        pid_t pid = -1;
        int coid = -1;
        uint64_t t0 = now_us();
        if (rt_instance_name(name, sizeof name, hot.o->service, n) != -1 && spawn_process(hot.o, name, 1, &pid, NULL) == 0)
            coid = standby_connect(name, &pid);
        long long us = (long long)(now_us() - t0);

        pthread_mutex_lock(&hot.lock);
        if (coid != -1 && !hot.quit) {
            hot.pid = pid;
            hot.coid = coid;
            memcpy(hot.name, name, sizeof name);
            hot.state = SB_READY;
            add_restart(&hot.respawn, us);
        } else {
            pthread_mutex_unlock(&hot.lock);
            standby_discard(pid, coid);
            pthread_mutex_lock(&hot.lock);
            if (!hot.quit) {
                hot.failed++;
                hot.state = SB_FAILED;
            }
        }
        pthread_cond_broadcast(&hot.cond);
    }
    pthread_mutex_unlock(&hot.lock);
    return NULL;
}

static void hot_want_standby(void)
{
    pthread_mutex_lock(&hot.lock);
    hot.state = SB_WANTED;
    pthread_cond_broadcast(&hot.cond);
    pthread_mutex_unlock(&hot.lock);
}

/* Wait (lock held) until the helper has a standby or gave up; 1 if one is ready. */
static int hot_wait_ready(int timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;
    while ((hot.state == SB_WANTED || hot.state == SB_STARTING) && !stop_requested)
        if (pthread_cond_timedwait(&hot.cond, &hot.lock, &deadline) == ETIMEDOUT)
            break;
    return hot.state == SB_READY;
}

/* Start an active instance the ordinary way (spawn, connect), under the next instance name: at the
 * start of a sweep, and when no standby can take over. */
static int hot_cold_start(struct cluster *c, const struct options *o)
{
    pthread_mutex_lock(&hot.lock);
    unsigned n = hot.next_n++;
    pthread_mutex_unlock(&hot.lock);
    if (rt_instance_name(hot.active_name, sizeof hot.active_name, o->service, n) == -1) {
        fprintf(stderr, "racetrack: service name '%s' too long for -H\n", o->service);
        return -1;
    }
    c->name = hot.active_name;
    if (spawn_process(o, hot.active_name, 0, &c->pid, &c->t_spawned) == -1 ||
        cluster_connect(c, CONNECT_MS, opt_on(o, OPT_POLL)) == -1)
        return -1;
    rp1_led_set(1);
    return 0;
}

/* The first active instance, the helper thread, the first standby (waited for, so the sweep starts
 * with one ready; a missing one is only a warning: crashes then fall back to cold starts). */
static int hot_start(struct cluster *c, const struct options *o)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&hot.cond, &ca);
    pthread_condattr_destroy(&ca);
    hot.o = o;
    if (hot_cold_start(c, o) == -1)
        return -1;

    pthread_attr_t attr;
    struct sched_param param = { .sched_priority = HELPER_PRIO };
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &param);
    int rc = pthread_create(&hot.helper, &attr, standby_helper, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        fprintf(stderr, "racetrack: -H helper thread: %s\n", strerror(rc));
        return -1;
    }
    hot.helper_running = 1;
    hot_want_standby();
    pthread_mutex_lock(&hot.lock);
    if (!hot_wait_ready(CONNECT_MS))
        fprintf(stderr, "racetrack: -H: no standby ready at the start, crashes may need cold starts\n");
    else
        fprintf(progress, "hot standby: %s ready (pid %d) beside %s\n", hot.name, hot.pid, hot.active_name);
    pthread_mutex_unlock(&hot.lock);
    return 0;
}

/* Stop the helper and the standby (the active instance is cluster_stop()'s). */
static void hot_stop(void)
{
    if (hot.helper_running) {
        pthread_mutex_lock(&hot.lock);
        hot.quit = 1;
        pthread_cond_broadcast(&hot.cond);
        pthread_mutex_unlock(&hot.lock);
        pthread_join(hot.helper, NULL);
        hot.helper_running = 0;
    }
    if (hot.state == SB_READY)
        standby_discard(hot.pid, hot.coid);
    hot.state = SB_NONE;
    hot.pid = -1;
    hot.coid = -1;
}

static void print_stat(FILE *f, const char *label, const struct restarts *r)
{
    if (r->n > 0)
        fprintf(f, "  %-9s n %4d  min %7lld  avg %7lld  max %7lld us\n", label, r->n, r->min_us,
                r->sum_us / r->n, r->max_us);
}

static void hot_print(FILE *f, const struct options *o)
{
    fprintf(f, "hot standby (%s): failovers %d, standby not ready in time %d, cold starts %d, standbys failed %d\n",
            o->hot >= 2 ? "-HH, safe: next standby waited for" : "-H, background spawn: shifts the race",
            hot.activate.n, hot.not_ready, hot.cold, hot.failed);
    print_stat(f, "reap", &hot.reap);
    print_stat(f, "activate", &hot.activate);
    print_stat(f, "respawn", &hot.respawn);
    fprintf(f, "  (reap: crash seen -> dead instance collected; activate: RT_ACTIVATE round trip;\n"
               "   respawn: next standby spawned -> connectable, in the background)\n");
}

/* -H, after a failed MsgSend: collect the dead instance, activate the standby, have the next one
 * spawned. Falls back to a cold start if no standby comes up in time or the activation fails. */
static int cluster_failover(struct cluster *c, const struct options *o, struct restarts *r)
{
    pid_t old = c->server;
    uint64_t t0 = ClockCycles();
    if (c->pid > 0)
        kill(c->pid, SIGKILL);
    cluster_reap(c);  /* waitpid: its interrupt attach is gone with it */
    uint64_t t_reaped = now_us();

    pthread_mutex_lock(&hot.lock);
    int ready = hot.state == SB_READY;
    if (!ready) {
        hot.not_ready++;
        ready = hot_wait_ready(CONNECT_MS);
    }
    if (ready) {
        c->pid = c->server = hot.pid;
        c->coid = hot.coid;
        memcpy(hot.active_name, hot.name, sizeof hot.name);
        c->name = hot.active_name;
        hot.state = SB_NONE;
        hot.pid = -1;
        hot.coid = -1;
    }
    pthread_mutex_unlock(&hot.lock);

    uint64_t t_act = now_us(), t_done = t_act;
    if (ready) {
        rt_activate_msg_t msg = rt_activate_request();
        if (MsgSend(c->coid, &msg, sizeof msg, NULL, 0) == -1) {
            fprintf(stderr, "racetrack: activating standby %s: %s (a -P target needs the -H library)\n",
                    c->name, strerror(errno));
            cluster_stop(c);
            ready = 0;
        }
        t_done = now_us();
    }
    if (!ready) {
        if (stop_requested)
            return -1;
        hot.cold++;
        if (hot_cold_start(c, o) == -1)
            return -1;
        t_done = now_us();
    } else {
        rp1_led_set(1);
        add_restart(&hot.reap, (long long)(t_reaped - c->lost_us));
        add_restart(&hot.activate, (long long)(t_done - t_act));
    }
    hot_want_standby();  /* the next standby, while the sweep goes on */
    tb_add(PH_RESTART, t0);
    long long us = (long long)(t_done - c->lost_us);
    fprintf(progress, "%s %d replaced by %s %d after %lld us\n", c->label, old, ready ? "standby" : "cold start",
            c->pid, us);
    add_restart(r, us);
    if (o->hot >= 2) {
        /* -HH (safe): wait for the next standby before the next shot, so no spawn overlaps a shot (the
         * background spawn of -H moves the CRASH->OK border). Not part of the failover time above. */
        pthread_mutex_lock(&hot.lock);
        (void)hot_wait_ready(CONNECT_MS);
        pthread_mutex_unlock(&hot.lock);
    }
    return 0;
}

/* After a failed MsgSend: the cluster is dead (or hung), so make sure, collect it, start a new one
 * (with -S: wait for slm to start it). Records the time since the crashed shot ended (c->lost_us). */
static int cluster_restart(struct cluster *c, const struct options *o, struct restarts *r)
{
    if (o->hot)
        return cluster_failover(c, o, r);
    pid_t old = c->server;
    uint64_t t0 = ClockCycles();
    c->t_kill = t0;
    if (c->pid > 0)
        kill(c->pid, SIGKILL);
    cluster_reap(c);
    c->t_reaped = ClockCycles();
    demo_label(o);
    demo_pause(o);
    if (stop_requested || cluster_start(c, o) == -1)
        return -1;
    tb_add(PH_RESTART, t0);
    long long us = (long long)(now_us() - c->lost_us);
    fprintf(progress, "%s %d replaced by %d after %lld us\n", c->label, old, c->server, us);
    add_restart(r, us);
    if (!o->external)
        rb_add(c);
    return 0;
}

/* ---- one shot ---- */

/* The target's outcome is the shot's class. CRASH is racetrack's to decide, and a code this racetrack
 * does not know is counted as NOWAKE, with a warning. */
static enum shot_result result_from_reply(int32_t result)
{
    if (result >= 0 && result < RT_RESULTS && result != RT_CRASH)
        return (enum shot_result)result;
    fprintf(stderr, "racetrack: target reported outcome %d, which is not a target outcome: counted as NOWAKE\n",
            (int)result);
    return SHOT_NOWAKE;
}

/* Returns -1 if the shot was interrupted by a stop request and should not be recorded. */
static int run_shot(struct cluster *c, long long delay_ns, struct shot *s)
{
    rt_cycle_msg_t msg = rt_cycle_request();
    rt_cycle_reply_t reply;

    memset(s, 0, sizeof *s);
    uint64_t t0 = ClockCycles();
    inj_arm(delay_ns);
    tb_add(PH_ARM, t0);

    uint64_t t1 = ClockCycles();
    int rc = MsgSend(c->coid, &msg, sizeof msg, &reply, sizeof reply);
    uint64_t cycle = ClockCycles() - t1;
    int send_errno = errno;
    if (rc == -1 && errno != EINTR) {
        rp1_led_set(0);  /* the cluster is gone: first thing, before waiting for the injector */
        c->t_fail = t1 + cycle;
        rb_fail(c, send_errno);
    }
    t0 = ClockCycles();
    s->inj = inj_result(delay_ns);
    tb_add(PH_DONE, t0);
    tb.sum[PH_CYCLE] += cycle;
    tb.n[PH_CYCLE]++;
    if (cycle > tb.max[PH_CYCLE])
        tb.max[PH_CYCLE] = cycle;
    enum shot_result cls = rc == -1 ? SHOT_CRASH : result_from_reply(reply.result);
    tb.cycle_sum[cls] += cycle;
    tb.cycle_n[cls]++;
    /* After a stop request a failed send or a missing injector reply says nothing about the race:
     * whatever the errno (EINTR, or ESRCH if the cluster got the signal too), drop the shot. */
    if (stop_requested && (rc == -1 || s->inj == INJ_TIMEOUT))
        return -1;
    if (rc == -1) {
        c->lost_us = now_us();  /* restart time starts here, not counting the injector's reply */
        s->result = SHOT_CRASH;
        return 0;
    }
    s->result = cls;
    s->has_pi_delay = rt_reply_wake_delay_ns(&reply, &s->pi_delay_ns);  /* negative = wake before the marker */
    return 0;
}

static void write_csv_row(FILE *csv, int shot_no, long long delay_ns, const char *mode, const struct shot *s)
{
    fprintf(csv, "%d,%lld,%s,%s,", shot_no, delay_ns, mode, rt_result_names[s->result]);
    if (s->has_pi_delay)
        fprintf(csv, "%lld", s->pi_delay_ns);
    fprintf(csv, ",%s\n", inj_names[s->inj]);
}

static void print_counts(const char *label, const struct counts *n)
{
    fprintf(progress, "%s", label);
    for (int c = 0; c < SHOT_RESULTS; c++)
        if (c < SHOT_ALWAYS_SHOWN || n->result[c])
            fprintf(progress, " %s %d", rt_result_names[c], n->result[c]);
    fprintf(progress, " | injector MISS %d TIMEOUT %d\n", n->inj[INJ_MISS], n->inj[INJ_TIMEOUT]);
}

static void add_counts(struct counts *total, const struct counts *n)
{
    for (int i = 0; i < SHOT_RESULTS; i++)
        total->result[i] += n->result[i];
    for (int i = 0; i < INJ_STATUSES; i++)
        total->inj[i] += n->inj[i];
}

/* Returns 1 if the sweep ended early, 0 if it ran to the end. */
static int sweep(struct cluster *c, const struct options *o, shot_fn on_shot, void *arg, struct counts *total,
                 struct restarts *restarts)
{
    int stop = 0;
    for (long long d = o->start_ns; d <= o->stop_ns && !stop && !stop_requested; d += o->step_ns) {
        struct counts n = { 0 };
        for (int r = 0; r < o->repeats && !stop && !stop_requested; r++) {
            struct shot s;
            if (run_shot(c, d, &s) == -1)
                break;
            n.result[s.result]++;
            n.inj[s.inj]++;
            if (on_shot(arg, d, &s))
                stop = 1;
            else if (s.result == SHOT_CRASH && !stop_requested && cluster_restart(c, o, restarts) == -1)
                stop = 1;
        }
        char label[64];
        snprintf(label, sizeof label, "delay %lld ns:", d);
        print_counts(label, &n);
        fflush(progress);
        add_counts(total, &n);
    }
    return stop || stop_requested;
}

/* ---- -A: adaptive search ---- */

_Static_assert(AD_CLASSES == SHOT_RESULTS, "adaptive.c classes are enum shot_result");

struct hunt {
    struct cluster *c;
    const struct options *o;
    shot_fn on_shot;
    void *arg;
    struct counts *total;
    struct restarts *restarts;
    int dead;  /* the cluster did not come back after a crash */
    struct ad_params *p;  /* -Q: its cost_ms[] follows the measured time per class */
    double ms_sum[SHOT_RESULTS];
    int ms_n[SHOT_RESULTS];
    /* -Q: after a crash, hunt_shot() returns CRASH at once and the restarter thread restarts the
     * cluster while the search picks the next shot; the next hunt_shot() waits for the restart.
     * Only one of the two threads touches the cluster (and the restart statistics) at a time. */
    int overlap;
    pthread_t restarter;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    enum { RS_IDLE, RS_RUN, RS_DONE, RS_QUIT } job;
    int pending;                /* a restart was handed to the restarter and not yet waited for */
    int restart_rc;
    uint64_t crash_t0, restart_end;  /* the crashed shot's start, the restart's end (ClockCycles) */
    uint64_t returned;          /* when hunt_shot() last returned: the search runs from then on */
    uint64_t search, hidden;    /* between shots, and of that the part while a restart ran */
};

static void *restarter(void *arg)
{
    struct hunt *h = arg;
    pthread_mutex_lock(&h->mu);
    for (;;) {
        while (h->job == RS_IDLE || h->job == RS_DONE)
            pthread_cond_wait(&h->cv, &h->mu);
        if (h->job == RS_QUIT)
            break;
        pthread_mutex_unlock(&h->mu);
        int rc = cluster_restart(h->c, h->o, h->restarts);
        uint64_t end = ClockCycles();
        pthread_mutex_lock(&h->mu);
        h->restart_rc = rc;
        h->restart_end = end;
        h->job = RS_DONE;
        pthread_cond_broadcast(&h->cv);
    }
    pthread_mutex_unlock(&h->mu);
    return NULL;
}

static void cost_add(struct hunt *h, int cls, uint64_t cycles)
{
    h->ms_sum[cls] += cycles_to_us(cycles) / 1000;
    h->ms_n[cls]++;
    if (h->p)
        h->p->cost_ms[cls] = h->ms_sum[cls] / h->ms_n[cls];
}

/* Waits for the restart handed to the restarter, if any; the crash's cost is its shot to the end of
 * its restart, as without the overlap. */
static void restart_wait(struct hunt *h)
{
    if (!h->pending)
        return;
    pthread_mutex_lock(&h->mu);
    while (h->job != RS_DONE)
        pthread_cond_wait(&h->cv, &h->mu);
    h->job = RS_IDLE;
    pthread_mutex_unlock(&h->mu);
    h->pending = 0;
    if (h->restart_rc == -1)
        h->dead = 1;  /* the crashed shot counted, this one stops the search */
    cost_add(h, SHOT_CRASH, h->restart_end - h->crash_t0);
}

/* One shot for ad_search(): run, record, restart the cluster after a crash. Returns the result. */
static int hunt_shot(void *arg, long long delay_ns)
{
    struct hunt *h = arg;
    struct shot s;
    uint64_t t_in = ClockCycles();
    if (h->returned) {
        h->search += t_in - h->returned;
        if (h->pending) {
            uint64_t end = ClockCycles();  /* the restart ends at the latest now */
            pthread_mutex_lock(&h->mu);
            if (h->job == RS_DONE)
                end = h->restart_end;
            pthread_mutex_unlock(&h->mu);
            end = end < t_in ? end : t_in;
            h->hidden += end > h->returned ? end - h->returned : 0;
        }
    }
    restart_wait(h);
    int rc = -1;
    uint64_t t0 = ClockCycles();
    if (h->dead || stop_requested || run_shot(h->c, delay_ns, &s) == -1)
        goto out;
    h->total->result[s.result]++;
    h->total->inj[s.inj]++;
    if (h->on_shot(h->arg, delay_ns, &s))
        goto out;
    rc = (int)s.result;
    if (s.result == SHOT_CRASH && !stop_requested && h->overlap) {
        h->crash_t0 = t0;
        pthread_mutex_lock(&h->mu);
        h->job = RS_RUN;
        pthread_cond_broadcast(&h->cv);
        pthread_mutex_unlock(&h->mu);
        h->pending = 1;
        goto out;
    }
    if (s.result == SHOT_CRASH && !stop_requested && cluster_restart(h->c, h->o, h->restarts) == -1)
        h->dead = 1;  /* this shot counts, the next one stops the search */
    cost_add(h, s.result, ClockCycles() - t0);  /* the shot, its CSV row, a restart */
out:
    h->returned = ClockCycles();
    return rc;
}


/* Returns 1 if the search ended early, 0 if it ran to the end. */
static int hunt(struct cluster *c, const struct options *o, shot_fn on_shot, void *arg, struct counts *total,
                struct restarts *restarts)
{
    struct ad_params p;
    ad_defaults(&p);
    p.start_ns = o->start_ns;
    p.stop_ns = o->stop_ns;
    p.coarse_step_ns = o->step_ns;
    p.k = o->repeats;
    p.resolution_ns = o->resolution_ns;
    p.quantum_ns = use_pio ? INJ_PIO_NS_PER_CYCLE : INJ_STEP_NS;
    p.names = rt_result_names;
    p.log = progress;
    struct hunt h = { .c = c, .o = o, .on_shot = on_shot, .arg = arg, .total = total, .restarts = restarts };
    if (o->quick) {
        /* Until a class has been seen: the expected costs (ms). LOST and NOWAKE last the cluster's
         * wake timeout, a crash ~10 ms (detection, respawn, reconnect). Then the measured means. */
        double timeout_ms = o->wake_timeout ? strtod(o->wake_timeout, NULL) / 1000 : 20.0;
        p.quick = 1;
        p.shots_per_edge = o->repeats;
        p.cost_ms[SHOT_OK] = 0.2;
        p.cost_ms[SHOT_LOST] = p.cost_ms[SHOT_NOWAKE] = timeout_ms + 0.2;
        p.cost_ms[SHOT_CRASH] = 10.0;
        p.cost_ms[SHOT_CORRUPT] = 0.2;  /* the target replied, as for OK */
        p.one_thread = !opt_on(o, OPT_THREADS);
        h.p = &p;
        /* Without the restarter (-Z overlap, or it can't start) the restarts run inline, as for
         * ad_search(): the same result. */
        h.overlap = opt_on(o, OPT_OVERLAP) && pthread_mutex_init(&h.mu, NULL) == 0 &&
                    pthread_cond_init(&h.cv, NULL) == 0 && pthread_create(&h.restarter, NULL, restarter, &h) == 0;
    }

    static struct ad_result r;
    int rc = o->quick ? ad_search_quick(&p, hunt_shot, &h, &r) : ad_search(&p, hunt_shot, &h, &r);
    if (h.overlap) {
        restart_wait(&h);
        pthread_mutex_lock(&h.mu);
        h.job = RS_QUIT;
        pthread_cond_broadcast(&h.cv);
        pthread_mutex_unlock(&h.mu);
        pthread_join(h.restarter, NULL);
        pthread_cond_destroy(&h.cv);
        pthread_mutex_destroy(&h.mu);
    }
    if (o->quick) {
        qt.on = 1;
        qt.search_ms = cycles_to_us(h.search) / 1000;
        qt.hidden_ms = cycles_to_us(h.hidden) / 1000;
        qt.model_ms = 1000 * (r.seconds - r.shot_seconds - r.log_seconds);
        qt.log_ms = 1000 * r.log_seconds;
    }
    ad_print_summary(stderr, &p, &r);
    if (o->summary_path) {
        FILE *f = fopen(o->summary_path, "w");
        if (f == NULL) {
            fprintf(stderr, "racetrack: open %s: %s\n", o->summary_path, strerror(errno));
        } else {
            write_run_header(f, o);
            fprintf(f, "racetrack -A%s%s, mode %s, injector %s\n", o->quick ? " -Q" : "",
                    fast_any(o) ? " -F (restarts without harness overhead)" : "", mode_tag(o), use_pio ? "pio" : o->tty);
            ad_print_summary(f, &p, &r);
            fclose(f);
        }
    }
    return rc || stop_requested;
}

int run_sweep(const struct options *o, shot_fn on_shot, void *arg, struct counts *total,
              struct restarts *restarts)
{
    struct cluster c = { .name = o->service, .label = o->label, .pid = -1, .server = -1, .coid = -1 };
    if ((o->hot ? hot_start(&c, o) : cluster_start(&c, o)) == -1) {
        hot_stop();
        cluster_stop(&c);
        return -1;
    }
    memset(&tb, 0, sizeof tb);
    memset(&rb, 0, sizeof rb);
    memset(&qt, 0, sizeof qt);
    uint64_t t0 = ClockCycles();
    int rc = o->adaptive ? hunt(&c, o, on_shot, arg, total, restarts) : sweep(&c, o, on_shot, arg, total, restarts);
    uint64_t wall = ClockCycles() - t0;
    hot_stop();
    cluster_stop(&c);
    if (!o->daemon) {
        tb_print(progress, wall);
        if (o->hot)
            hot_print(progress, o);
        if (o->adaptive && o->summary_path) {
            FILE *f = fopen(o->summary_path, "a");
            if (f) {
                tb_print(f, wall);
                if (o->hot)
                    hot_print(f, o);
                fclose(f);
            }
        }
    }
    return rc;
}

struct csv_out {
    FILE *f;
    const char *mode;
    int shot_no;
};

static int csv_shot(void *arg, long long delay_ns, const struct shot *s)
{
    struct csv_out *out = arg;
    write_csv_row(out->f, ++out->shot_no, delay_ns, out->mode, s);
    fflush(out->f);
    return 0;
}

/* ---- setup ---- */

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -m naive|fixed -i <tty>|-I pio -s <start_ns> -e <stop_ns> -t <step_ns> -r <repeats>\n"
            "          [-o out.csv] [-a gap1_us -b gap2_us] [-c /usr/bin/cluster] [-S] [-D demo_ms] [-W wake_timeout_us]\n"
            "          [-X] [-F] [-O opt,...] [-Z opt,...] [--fast]\n"
            "       %s -d -i <tty>|-I pio [-m naive|fixed] [-a gap1_us -b gap2_us] [-c /usr/bin/cluster] [-S] [-D demo_ms]\n"
            "       %s -m naive|fixed -i <tty>|-I pio -A -s <start_ns> -e <stop_ns> [-t coarse_step_ns] [-r k]\n"
            "          [-Q] [-R resolution_ns] [-J summary.txt] [-o out.csv] [-a gap1_us -b gap2_us] [-c /usr/bin/cluster] [-S]\n"
            "       %s -P /path/prog [-N service] [-m mode] <injector, sweep or -A options> [-- prog args]\n"
            "       %s -I pio -T | -K shots\n"
            "  -P  drive this target program (uses libracetrack-marker) instead of the cluster: spawned with\n"
            "      -m mode and -W us if given, then the args after --, wake pin in $RACETRACK_WAKE_PIN;\n"
            "      respawned after a crash. -a -b -c are the cluster's and not used\n"
            "  -N  the target's service name (default racetrack-<prog name>, or racetrack-cluster);\n"
            "      with -S: connect to this service under slm\n"
            "  -A  adaptive: coarse pass every -t ns (2000) x3, bisect each change to -R ns (50) with -r (5)\n"
            "      shots per probe, then sample each transition band; summary on stderr and to -J\n"
            "  -Q  with -A: quick search, one shot every -t ns (3000), then -r (18) shots per edge, each\n"
            "      placed where it tells the most about the edge per ms it costs (crashes cost ~10 ms);\n"
            "      every other shot checks for a plateau; reports the onset (20 %%) and the 50 %% point\n"
            "      (on a plateau: the range it can be in)\n"
            "  -i  external injector on this serial port, wake on GPIO27\n"
            "  -I pio  PIO injector inside RP1, wake on GPIO23 (cluster -w 23); -T: self-test only;\n"
            "      -K: shots at 0..30 us with racetrack driving the marker, for a logic analyzer;\n"
            "      -X: arm and collect each shot through the PIO FIFO window instead of firmware calls,\n"
            "      if the self-test proves it works (else the firmware, as without -X); delays <= 327 us\n"
            "  -W  the spawned cluster's wake timeout (cluster -W; default 20000 us): a LOST cycle ends\n"
            "      after this long instead of 20 ms; does not change the race (the wake comes within ~35 us).\n"
            "      At least the last delay + 50 us (e.g. -W 100 for sweeps to 50 us); up to 2000 the\n"
            "      cluster polls for the wake instead of sleeping to the next 1 ms tick\n"
            "  -HH hot standby, safe mode (recommended): keep a second, started instance waiting (no wake\n"
            "      interrupt yet), switch to it after a crash (failover ~0.2 ms instead of a restart), and\n"
            "      wait for the next standby before the next shot; borders as without it\n"
            "  -H  hot standby, background: as -HH, but the next standby is spawned while the shots go on;\n"
            "      fastest, but SHIFTS THE RACE (CRASH->OK border ~2-3 us later on the Pi). Off by default,\n"
            "      not in --fast, not with -S, -d or -D; a -P target must use this marker library\n"
            "  -F  harness fast path for restarts, NOT the restart as originally measured: the target's\n"
            "      marker library skips gpio-rp1 when the pins are already set up (pincheck), racetrack\n"
            "      polls name_open() every 50 us instead of sleeping 1, 2, 4 .. ms (poll), and the target\n"
            "      gets no core dump (nocore: RLIMIT_CORE 0, dumper's ~3 ms per crash); the restart line\n"
            "      says -F while any of them is on\n"
            "  Defaults are faithful: without the options below racetrack runs as the un-optimized original.\n"
            "  -O  turn optimizations on, comma-separated (each has a side effect, docs/design.md):\n"
            "        pincheck  skip gpio-rp1 at a start when the pins are already set up (a -F part)\n"
            "        poll      busy-poll name_open() every 50 us, spins a core while waiting (a -F part)\n"
            "        nocore    no core dump for the target (a -F part)\n"
            "        overlap   -Q: compute the next shot while the target restarts (restarter thread)\n"
            "        threads   -Q: the model update on two threads (same results; a 2nd core spins up\n"
            "                  to 50 us per hand-off)\n"
            "  -Z  turn these off again, comma-separated, after -F, -O and --fast\n"
            "  --fast  preset: -X (with -I pio), -F, -O threads,overlap, and -W the last delay + 50 us\n"
            "      rounded up to 100 us unless -W is given (not with -S). -Q stays separate: it trades\n"
            "      precision for speed\n"
            "  Every result file (CSV, -J) and the console start with '# racetrack <version> <argv>' and\n"
            "  '# optimizations on: ... | off: ...'\n"
            "  -S  slm runs the cluster: connect to it, reconnect after a crash; -a -b -c are unused\n"
            "      and -m only labels the CSV (slm's config picks the mode)\n"
            "  -D  demo: wait demo_ms after a crash before the respawn, so the LED is seen off; with -S\n"
            "      the slm component waits (cluster-naive-demo), give the same value to label the output.\n"
            "      Restart times then include it; shot results are unaffected\n", prog, prog, prog, prog, prog);
    exit(2);
}

const char *mode_tag(const struct options *o)
{
    return o->mode ? o->mode : o->label;
}

int opt_on(const struct options *o, enum rt_opt k)
{
    return opt_active(o->opt_mask, o->quick, k);
}

#ifndef RT_VERSION
#define RT_VERSION "unknown"
#endif

void write_run_header(FILE *f, const struct options *o)
{
    char opts[256];
    fprintf(f, "# racetrack %s %s\n", RT_VERSION, o->cmdline ? o->cmdline : "");
    fprintf(f, "# %s\n", opt_describe(opts, sizeof opts, o->opt_mask, o->quick, o->pio_direct, o->wake_timeout,
                                      o->wake_auto, o->hot));
}

/* argv joined by spaces (an argument with a space in quotes), for write_run_header(). */
static const char *join_args(int argc, char **argv)
{
    static char line[1024];
    size_t used = 0;
    for (int i = 0; i < argc && used + 1 < sizeof line; i++) {
        int quote = strchr(argv[i], ' ') != NULL || argv[i][0] == '\0';
        int n = snprintf(line + used, sizeof line - used, "%s%s%s%s", i ? " " : "", quote ? "'" : "", argv[i],
                         quote ? "'" : "");
        if (n < 0)
            break;
        used += (size_t)n < sizeof line - used ? (size_t)n : sizeof line - used - 1;
    }
    return line;
}

/* -P / -N: the service name and the label for messages. Without them: the cluster, as always. The
 * args after -- are only for a -P target. Returns -1 for a bad combination. */
static int target_names(struct options *o)
{
    o->label = "cluster";
    if (o->target_path == NULL) {
        if (o->service == NULL)
            o->service = RT_NAME;
        else
            o->label = o->service;
        return o->n_target_args > 0 ? -1 : 0;
    }
    if (o->n_target_args > MAX_TARGET_ARGS)
        return -1;
    const char *slash = strrchr(o->target_path, '/');
    o->label = slash ? slash + 1 : o->target_path;
    if (o->label[0] == '\0')
        return -1;
    if (o->service == NULL) {
        static char name[64];
        snprintf(name, sizeof name, "%s%s", RT_NAME_PREFIX, o->label);
        o->service = name;
    }
    return 0;
}

static void parse_args(int argc, char **argv, struct options *o)
{
    *o = (struct options){ .gap1 = "10", .gap2 = "10", .cluster_path = "/usr/bin/cluster",
                           .start_ns = -1, .stop_ns = -1 };
    int opt;
    o->cmdline = join_args(argc, argv);
    /* --fast, the preset: a long option, taken out before getopt() sees the rest. */
    int n = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {  /* the -P target's own args: keep as they are */
            while (i < argc)
                argv[n++] = argv[i++];
            break;
        }
        if (strcmp(argv[i], "--fast") == 0)
            o->fast_preset = 1;
        else
            argv[n++] = argv[i];
    }
    argc = n;
    argv[argc] = NULL;
    char bad[32];
    unsigned mask, on = 0, off = 0;
    while ((opt = getopt(argc, argv, "dSTAQXFHm:i:I:s:e:t:r:o:a:b:c:D:R:J:K:W:P:N:O:Z:")) != -1) {
        switch (opt) {
        case 'O':  /* several -O or -Z add up */
        case 'Z':
            if (opt_parse(optarg, &mask, bad, sizeof bad) == 0) {
                *(opt == 'O' ? &on : &off) |= mask;
            } else {
                fprintf(stderr, "racetrack: -%c: unknown optimization '%s'; valid:", opt, bad);
                for (int k = 0; k < OPT_COUNT; k++)
                    fprintf(stderr, " %s", rt_opt_names[k]);
                fprintf(stderr, " (comma-separated)\n");
                exit(2);
            }
            break;
        case 'd': o->daemon = 1; break;
        case 'H': o->hot++; break;  /* -HH: also wait for the next standby before the next shot */
        case 'A': o->adaptive = 1; break;
        case 'Q': o->quick = 1; break;
        case 'R': o->resolution_ns = strtoll(optarg, NULL, 0); break;
        case 'J': o->summary_path = optarg; break;
        case 'T': o->selftest = 1; break;
        case 'X': o->pio_direct = 1; break;
        case 'F': o->fast = 1; break;
        case 'K': o->calibrate = atoi(optarg); break;
        case 'W': o->wake_timeout = optarg; break;
        case 'I':
            if (strcmp(optarg, "pio") != 0)
                usage(argv[0]);
            o->pio = 1;
            break;
        case 'S': o->external = 1; break;
        case 'm': o->mode = optarg; break;
        case 'i': o->tty = optarg; break;
        case 's': o->start_ns = strtoll(optarg, NULL, 0); break;
        case 'e': o->stop_ns = strtoll(optarg, NULL, 0); break;
        case 't': o->step_ns = strtoll(optarg, NULL, 0); break;
        case 'r': o->repeats = atoi(optarg); break;
        case 'o': o->csv_path = optarg; break;
        case 'a': o->gap1 = optarg; break;
        case 'b': o->gap2 = optarg; break;
        case 'c': o->cluster_path = optarg; break;
        case 'D': o->demo_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'P': o->target_path = optarg; break;
        case 'N': o->service = optarg; break;
        default: usage(argv[0]);
        }
    }
    o->opt_mask = opt_resolve(o->fast, o->fast_preset, on, off);
    if (o->fast_preset && o->pio)
        o->pio_direct = 1;  /* -X is the PIO injector's; with -i the preset leaves it out */
    o->target_args = argv + optind;
    o->n_target_args = argc - optind;
    if (target_names(o) == -1)
        usage(argv[0]);
    if ((o->pio == 0) == (o->tty == NULL) || ((o->selftest || o->calibrate || o->pio_direct) && !o->pio) || o->calibrate < 0)
        usage(argv[0]);  /* exactly one injector; -T and -K need the PIO one */
    if (o->selftest || o->calibrate)
        return;
    if (o->daemon && o->mode == NULL)
        o->mode = "naive";
    int mode_ok = o->mode && (strcmp(o->mode, "naive") == 0 || strcmp(o->mode, "fixed") == 0);
    if (o->target_path || o->service)
        mode_ok = o->mode == NULL || o->mode[0] != '\0';  /* the target's own modes, or none */
    if (!mode_ok || (o->adaptive && o->daemon))
        usage(argv[0]);
    if (o->quick && !o->adaptive)
        usage(argv[0]);
    if (o->hot && (o->external || o->daemon || o->demo_ms)) {  /* -H spawns its own instances, for sweeps */
        fprintf(stderr, "racetrack: -H/-HH (hot standby) does not go with -S, -d or -D\n");
        exit(2);
    }
    if (o->adaptive) {  /* defaults for the coarse step, shots per probe (-Q: per edge), resolution */
        if (o->step_ns == 0)
            o->step_ns = o->quick ? 3000 : 2000;
        if (o->repeats == 0)
            o->repeats = o->quick ? 18 : 5;
        if (o->resolution_ns == 0)
            o->resolution_ns = 50;
        if (o->resolution_ns < 0)
            usage(argv[0]);
    }
    if (!o->daemon && (o->start_ns < 0 || o->stop_ns < o->start_ns || o->step_ns <= 0 || o->repeats <= 0))
        usage(argv[0]);
    /* A cycle must not give up on the wake before it can come: at the delay, plus the wake latency
     * (max seen ~5 us) and margin. The target's wait starts after the marker, so this is generous. */
    long long min_wait_us = o->stop_ns / 1000 + WAKE_MARGIN_US;
    if (o->fast_preset && !o->wake_timeout && !o->daemon && !o->external) {  /* -S: slm's cluster has its own */
        static char wake[24];
        snprintf(wake, sizeof wake, "%lld", opt_auto_wake_us(o->stop_ns));
        o->wake_timeout = wake;
        o->wake_auto = 1;
    }
    if (o->wake_timeout && !o->daemon && strtoll(o->wake_timeout, NULL, 0) < min_wait_us) {
        fprintf(stderr, "racetrack: -W %s us is shorter than the last delay + %d us (%lld us)%s\n", o->wake_timeout,
                WAKE_MARGIN_US, min_wait_us, o->target_path ? ", continuing (-P target)" : "");
        if (!o->target_path)
            exit(2);
    }
}

static void set_priority(void)
{
    struct sched_param param = { .sched_priority = MY_PRIO };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0)
        fprintf(stderr, "racetrack: pthread_setschedparam: %s\n", strerror(rc));
}

static void install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;  /* no SA_RESTART: blocking calls return EINTR */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static FILE *open_csv(const struct options *o)
{
    const char *path = o->csv_path;
    FILE *csv = path ? fopen(path, "w") : stdout;
    if (csv == NULL) {
        fprintf(stderr, "racetrack: open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    write_run_header(csv, o);  /* '#' comment lines: CSV readers skip them */
    fprintf(csv, "shot,delay_ns,mode,result,pi_delay_ns,injector\n");
    return csv;
}

/* -I pio: start the PIO injector, released again at exit, and check that it sees the marker. */
static int pio_injector_start(const struct options *o)
{
    fprintf(progress, "injector: pio (RP1 PIO SM%u, wake GPIO%u, pulse %d ns, step %d ns)\n", INJ_PIO_SM,
            RP1_PIN_WAKE_PIO, INJ_PIO_WIDTH_NS, INJ_PIO_NS_PER_CYCLE);
    if (o->external)
        fprintf(stderr, "racetrack: -S with -I pio: slm's cluster must run with -w 23\n");
    if (inj_pio_open(progress, o->pio_direct) == -1)
        return -1;
    atexit(inj_pio_close);
    if (rp1_setup_marker() == -1 || inj_pio_selftest() == -1) {
        fprintf(stderr, "racetrack: PIO injector self-test failed\n");
        return -1;
    }
    fflush(progress);
    return 0;
}

static void print_restarts(FILE *f, const struct options *o, const struct restarts *r)
{
    if (r->n > 0)
        fprintf(f, "restart (%s) %d: min %lld avg %lld max %lld us%s%s\n",
                o->external ? "slm" : o->hot ? "hot standby" : "racetrack", r->n, r->min_us, r->sum_us / r->n,
                r->max_us, o->demo_ms > 0 ? " (DEMO MODE: includes the demo delay, not real restart time)" : "",
                fast_any(o) ? " (-F: harness overhead removed, not the restart as originally measured)" : "");
}

int main(int argc, char **argv)
{
    struct options o;
    parse_args(argc, argv, &o);
    progress = (o.daemon || o.csv_path) ? stdout : stderr;
    install_signal_handlers();
    set_priority();
    if (ThreadCtl(_NTO_TCTL_IO, 0) == -1 || rp1_led_open() == -1)
        fprintf(stderr, "racetrack: no status LED (cannot map RP1), continuing without it\n");
    demo_label(&o);

    use_pio = o.pio;
    if (use_pio) {
        if (pio_injector_start(&o) == -1)
            return 1;
        if (o.selftest)
            return 0;
        if (o.calibrate)
            return inj_pio_calibrate(o.calibrate) == -1;
    } else if (inj_open(o.tty) == -1 || inj_setup() == -1) {
        return 1;
    }
    if (o.daemon)
        return device_run(&o);
    FILE *csv = open_csv(&o);
    if (csv == NULL)
        return 1;

    write_run_header(progress, &o);  /* the run header line, also on the console */
    fflush(progress);
    struct csv_out out = { .f = csv, .mode = mode_tag(&o) };
    struct counts total = { 0 };
    struct restarts restarts = { 0 };
    int rc = run_sweep(&o, csv_shot, &out, &total, &restarts);
    if (rc == -1)
        return 1;

    if (csv != stdout)
        fclose(csv);
    print_counts(rc ? "stopped, total:" : "done, total:", &total);
    print_restarts(progress, &o, &restarts);
    if (o.adaptive && o.summary_path) {  /* with the -A summary too, so -H and cold runs compare there */
        FILE *f = fopen(o.summary_path, "a");
        if (f) {
            print_restarts(f, &o, &restarts);
            fclose(f);
        }
    }
    return 0;
}
