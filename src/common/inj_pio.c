/*
 * inj_pio.c: the PIO wake injector (inj_pio.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "inj_pio.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <hw/inout.h>

#include "rp1.h"
#include "rp1_fw.h"
#include "rp1_pio.h"

#define WAKE_PIN   RP1_PIN_WAKE_PIO
#define MARKER_PIN RP1_PIN_MARKER
#define ORIGIN     0u

_Static_assert(WAKE_PIN < RP1_PIO_GPIO_COUNT && MARKER_PIN < RP1_PIO_GPIO_COUNT, "PIO reaches bank 0 only");

/* The program, hand-assembled for origin 0 (JMP targets are absolute; no relocation). Cycle numbers
 * count from the cycle in which instruction 3 sees the synchronized marker high (cycle 0).
 *
 *  0: pull block          80a0   wait for the host's delay count N (TX FIFO -> OSR)
 *  1: mov x, osr          a027   X = N; OSR keeps N for the completion word
 *  2: wait 0 gpio 17      2011   marker low first, so only a rising edge starts the shot
 *  3: wait 1 gpio 17      2091   cycle 0: marker high (absolute GPIO number, any funcsel)
 *  4: jmp x--, 4          0044   cycles 1 .. N+1: falls through when X was 0
 *  5: set pins, 0         e000   cycle N+2: wake pin low from the end of this cycle
 *  6: set y, 17           e051   cycle N+3
 *  7: jmp y--, 7 [10]     0a87   18 passes x 11 cycles = 198 cycles
 *  8: set pins, 1         e001   wake pin high again: low for 1 + 1 + 198 = 200 cycles = 1000 ns
 *  9: mov isr, osr        a0c7   completion word = N
 * 10: push block          8020   to the RX FIFO; then wrap to 0
 *
 * The marker passes the 2-flop input synchronizer before instruction 3 sees it, and the first PIO
 * clock edge after the pin rises comes 0..5 ns later: marker edge -> wake edge is
 * (N + 4) cycles + [0, 5) ns, i.e. INJ_PIO_OFFSET_CYCLES = 4. */
static const uint16_t program[] = {
    RP1_PIO_PULL_BLOCK,
    RP1_PIO_MOV(RP1_PIO_MOV_X, RP1_PIO_MOV_OSR),
    RP1_PIO_WAIT_GPIO(0, MARKER_PIN),
    RP1_PIO_WAIT_GPIO(1, MARKER_PIN),
    RP1_PIO_JMP(RP1_PIO_JMP_X_DEC, 4),
    RP1_PIO_SET(RP1_PIO_SET_PINS, 0),
    RP1_PIO_SET(RP1_PIO_SET_Y, 17),
    RP1_PIO_JMP(RP1_PIO_JMP_Y_DEC, 7) | RP1_PIO_DELAY(10),
    RP1_PIO_SET(RP1_PIO_SET_PINS, 1),
    RP1_PIO_MOV(RP1_PIO_MOV_ISR, RP1_PIO_MOV_OSR),
    RP1_PIO_PUSH_BLOCK,
};
#define PROG_LEN (sizeof(program) / sizeof(program[0]))

/* -X: the same program with a shot tag. The host sends (tag << 16) | N; instruction 1 takes N into X
 * (OUT X, 16: same one cycle as MOV X, OSR, so the timing is identical) and leaves the tag in OSR,
 * which instruction 9 pushes as the completion word. A tag is 1..65535, so the word can't be
 * mistaken for 0 or 0xffffffff (what an empty or unreachable FIFO might read as). N <= 65535:
 * delays up to 327 us. */
static const uint16_t program_tagged[] = {
    RP1_PIO_PULL_BLOCK,
    RP1_PIO_OUT(RP1_PIO_OUT_X, 16),
    RP1_PIO_WAIT_GPIO(0, MARKER_PIN),
    RP1_PIO_WAIT_GPIO(1, MARKER_PIN),
    RP1_PIO_JMP(RP1_PIO_JMP_X_DEC, 4),
    RP1_PIO_SET(RP1_PIO_SET_PINS, 0),
    RP1_PIO_SET(RP1_PIO_SET_Y, 17),
    RP1_PIO_JMP(RP1_PIO_JMP_Y_DEC, 7) | RP1_PIO_DELAY(10),
    RP1_PIO_SET(RP1_PIO_SET_PINS, 1),
    RP1_PIO_MOV(RP1_PIO_MOV_ISR, RP1_PIO_MOV_OSR),
    RP1_PIO_PUSH_BLOCK,
};
_Static_assert(sizeof program_tagged == sizeof program, "same length, same wrap");
#define TAGGED_MAX_COUNT 0xffffu

/* The host-visible PIO FIFO window (Linux rp1.dtsi pio@178000, reg 0x40178000 size 0x20; rp1-pio.c
 * uses it only as a DMA address): TXn at 4n, RXn at 0x10 + 4n. RP1 0x40000000 = CPU 0x1f_00000000. */
#define FIFO_PA    0x1f00178000UL
#define FIFO_TX(n) (4u * (n))
#define FIFO_RX(n) (0x10u + 4u * (n))
#define DIRECT_SPIN_US 200u  /* direct wait: tight polling this long, then 1 ms naps */

/* Low time = set pins,0 + set y + 18 x (1 + 10) cycles. */
_Static_assert((1 + 1 + 18 * 11) * INJ_PIO_NS_PER_CYCLE == INJ_PIO_WIDTH_NS, "pulse width");

static const struct rp1_pio_sm_config sm_config = {
    .clkdiv = RP1_PIO_CLKDIV(1, 0),
    .execctrl = RP1_PIO_EXEC_WRAP(ORIGIN, ORIGIN + PROG_LEN - 1),
    .shiftctrl = RP1_PIO_SHIFT_DEFAULT,  /* no autopush/autopull */
    .pinctrl = RP1_PIO_PIN_SET(WAKE_PIN, 1),
};

static struct rp1_fw fw;
static struct rp1_pio pio;
static FILE *log_out;
static int fw_open, claimed, loaded, pin_given;
static uint32_t armed_count;  /* the completion word this shot will push: N, or the tag with -X */
static int armed;
static struct timespec armed_at;
static int tagged;           /* -X asked: program_tagged is loaded */
static int direct;           /* the FIFO window passed its self-test: arm and wait without firmware */
static uintptr_t fifo;       /* the mapped FIFO window, 0 if none */
static uint32_t next_tag = 1;

static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000L + (t.tv_nsec - t0->tv_nsec) / 1000000L;
}

uint32_t inj_pio_count(long long delay_ns)
{
    long long n = (delay_ns - INJ_PIO_OFFSET_CYCLES * INJ_PIO_NS_PER_CYCLE + INJ_PIO_NS_PER_CYCLE / 2) /
                  INJ_PIO_NS_PER_CYCLE;
    return n > 0 ? (uint32_t)n : 0u;
}

long long inj_pio_delay_ns(uint32_t count)
{
    return ((long long)count + INJ_PIO_OFFSET_CYCLES) * INJ_PIO_NS_PER_CYCLE;
}

/* Disable, re-init (clears both FIFOs, restarts, jumps to 0) and enable. The wake pin keeps its
 * output level (high) throughout: no instruction drives it in between. */
static int restart_sm(void)
{
    armed = 0;
    if (rp1_pio_sm_set_enabled(&pio, INJ_PIO_SM, 0) < 0 || rp1_pio_sm_init(&pio, INJ_PIO_SM, ORIGIN, &sm_config) < 0 ||
        rp1_pio_sm_set_enabled(&pio, INJ_PIO_SM, 1) < 0) {
        fprintf(log_out, "inj_pio: restarting SM%u failed\n", INJ_PIO_SM);
        return -1;
    }
    return 0;
}

/* An earlier run that died (SIGKILL, crash) leaves the SM claimed and running and the program loaded. */
static void cleanup_leftovers(void)
{
    if (rp1_pio_sm_is_claimed(&pio, INJ_PIO_SM) <= 0)
        return;
    fprintf(log_out, "inj_pio: SM%u is still claimed by an earlier run, releasing it\n", INJ_PIO_SM);
    rp1_pio_sm_set_enabled(&pio, INJ_PIO_SM, 0);
    rp1_pio_remove_program(&pio, PROG_LEN, ORIGIN);
    rp1_pio_sm_unclaim(&pio, INJ_PIO_SM);
}

int inj_pio_open(FILE *log, int want_direct)
{
    log_out = log;
    tagged = want_direct;
    direct = 0;
    if (rp1_fw_open(&fw, 0, 0) < 0)
        return -1;
    fw.log = log;
    fw_open = 1;
    if (rp1_pio_open(&pio, &fw) < 0)
        goto fail;

    const uint16_t *prog = tagged ? program_tagged : program;
    fprintf(log, "inj_pio: %sprogram (origin %u):", tagged ? "tagged " : "", ORIGIN);
    for (unsigned i = 0; i < PROG_LEN; i++)
        fprintf(log, " %04x", prog[i]);
    fprintf(log, "\ninj_pio: clkdiv %08x execctrl %08x shiftctrl %08x pinctrl %08x\n", sm_config.clkdiv,
            sm_config.execctrl, sm_config.shiftctrl, sm_config.pinctrl);

    cleanup_leftovers();
    if (rp1_pio_sm_claim(&pio, INJ_PIO_SM) < 0)
        goto fail;
    claimed = 1;
    if (rp1_pio_add_program(&pio, prog, PROG_LEN, ORIGIN) != (int)ORIGIN) {
        fprintf(log, "inj_pio: could not load the program at %u (instruction memory in use? pio_blink -x)\n", ORIGIN);
        goto fail;
    }
    loaded = 1;
    /* Configure while disabled, drive the pin's PIO output high and make it an output, and only then
     * switch GPIO23 to PIO: it goes from its old state straight to high, never low (no stray wake). */
    if (rp1_pio_sm_init(&pio, INJ_PIO_SM, ORIGIN, &sm_config) < 0 ||
        rp1_pio_sm_set_pins(&pio, INJ_PIO_SM, 1u << WAKE_PIN, 1u << WAKE_PIN) < 0 ||
        rp1_pio_sm_set_pindirs(&pio, INJ_PIO_SM, 1u << WAKE_PIN, 1u << WAKE_PIN) < 0)
        goto fail;
    pin_given = 1;
    uint32_t ctrl_before = rp1_gpio_ctrl(WAKE_PIN);
    if (rp1_pio_gpio_set_function(&pio, WAKE_PIN, RP1_GPIO_FUNC_PIO) < 0)
        goto fail;
    /* GPIO_SET_FUNCTION rewrites all of CTRL, which drops the falling-edge interrupt enable a running
     * cluster (slm, racetrack -S) set on the pin. Put it back; a cluster we spawn later sets it anyway. */
    uint32_t ctrl_fw = rp1_gpio_ctrl(WAKE_PIN);
    if (rp1_wake_edge_rearm(WAKE_PIN) < 0)
        goto fail;
    fprintf(log, "inj_pio: GPIO%u CTRL %08x -> %08x (after GPIO_SET_FUNCTION) -> %08x (edge irq re-armed)\n",
            WAKE_PIN, (unsigned)ctrl_before, (unsigned)ctrl_fw, (unsigned)rp1_gpio_ctrl(WAKE_PIN));
    if (rp1_pio_sm_set_enabled(&pio, INJ_PIO_SM, 1) < 0)
        goto fail;
    pio.verbose = 0;  /* from here on only failures are printed */

    int level = rp1_pin_level(WAKE_PIN);
    fprintf(log, "inj_pio: SM%u running, GPIO%u level %s, delay = (N + %d) x %d ns, pulse %d ns\n", INJ_PIO_SM,
            WAKE_PIN, level < 0 ? "unknown" : level ? "high" : "LOW (unexpected)", INJ_PIO_OFFSET_CYCLES,
            INJ_PIO_NS_PER_CYCLE, INJ_PIO_WIDTH_NS);
    return 0;

fail:
    inj_pio_close();
    return -1;
}

void inj_pio_close(void)
{
    if (!fw_open)
        return;
    if (claimed)
        rp1_pio_sm_set_enabled(&pio, INJ_PIO_SM, 0);
    /* The SM's output latch holds the pin high; gpio-rp1 makes it a RIO input with pull-up, so it
     * stays high and the cluster sees no edge. */
    if (pin_given && system("gpio-rp1 set 23 ip pu") != 0)
        fprintf(log_out, "inj_pio: 'gpio-rp1 set 23 ip pu' failed\n");
    if (loaded)
        rp1_pio_remove_program(&pio, PROG_LEN, ORIGIN);
    if (claimed)
        rp1_pio_sm_unclaim(&pio, INJ_PIO_SM);
    rp1_fw_close(&fw);
    if (fifo)
        munmap_device_memory((void *)fifo, 0x1000);
    fifo = 0;
    fw_open = claimed = loaded = pin_given = direct = 0;
}

int inj_pio_arm(long long delay_ns)
{
    armed = 0;
    if (!fw_open || delay_ns < 0 || delay_ns > INJ_PIO_MAX_DELAY_NS)
        return -1;
    uint32_t n = inj_pio_count(delay_ns), word = n;
    if (tagged) {
        if (n > TAGGED_MAX_COUNT)
            return -1;
        uint32_t tag = next_tag;
        next_tag = next_tag == 0xffffu ? 1u : next_tag + 1u;
        word = tag << 16 | n;
        n = tag;
    }
    if (direct)
        out32(fifo + FIFO_TX(INJ_PIO_SM), word);
    else if (rp1_pio_sm_put(&pio, INJ_PIO_SM, word, 0) < 0)
        return -1;
    armed_count = n;
    armed = 1;
    clock_gettime(CLOCK_MONOTONIC, &armed_at);
    return 0;
}

/* -X: read the RX FIFO through the window. A read of an empty FIFO returns something that is not
 * this shot's tag (checked by the self-test), so polling is just reading until the tag shows up. */
static enum inj_pio_result wait_direct(void)
{
    uint64_t t0 = ClockCycles(), cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t spin = t0 + DIRECT_SPIN_US * cps / 1000000u, end = t0 + INJ_PIO_TIMEOUT_MS * cps / 1000u;
    uint32_t reported = 0;
    for (;;) {
        uint32_t word = in32(fifo + FIFO_RX(INJ_PIO_SM));
        if (word == armed_count) {
            armed = 0;
            return INJ_PIO_FIRED;
        }
        if (word != 0 && word <= 0xffffu && word != reported) {  /* an older shot's tag */
            fprintf(log_out, "inj_pio: ignored completion word %u (this shot is %u)\n", word, armed_count);
            reported = word;
        }
        uint64_t now = ClockCycles();
        if (now >= end) {
            restart_sm();
            return INJ_PIO_MISS;
        }
        if (now >= spin)
            usleep(1000);
    }
}

enum inj_pio_result inj_pio_wait(void)
{
    if (!armed)
        return INJ_PIO_ERROR;
    if (direct)
        return wait_direct();
    for (;;) {
        int empty = 1;
        if (rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) < 0) {
            restart_sm();
            return INJ_PIO_ERROR;
        }
        if (!empty) {
            uint32_t word;
            if (rp1_pio_sm_get(&pio, INJ_PIO_SM, &word, 0) < 0) {
                restart_sm();
                return INJ_PIO_ERROR;
            }
            if (word == armed_count) {
                armed = 0;
                return INJ_PIO_FIRED;
            }
            fprintf(log_out, "inj_pio: ignored completion word %u (this shot is %u)\n", word, armed_count);
            continue;
        }
        if (ms_since(&armed_at) >= INJ_PIO_TIMEOUT_MS) {
            /* The SM still waits for the marker with this count: restart it so the count can't fire
             * on the next shot's marker. */
            restart_sm();
            return INJ_PIO_MISS;
        }
        usleep(1000);
    }
}

static void spin_us(unsigned us)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000000L + (t.tv_nsec - t0.tv_nsec) / 1000L >= (long)us)
            return;
    }
}

/* FIFO empty after `ms` with the marker low: nothing fired by itself. */
static int rx_empty_after(unsigned ms)
{
    usleep(ms * 1000u);
    int empty = 0;
    return rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) == 0 && empty;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000u, .tv_nsec = (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) == -1) {
    }
}

int inj_pio_calibrate(int shots)
{
    static const long long delays[] = { 0, 1000, 5000, 10000, 15000, 20000, 30000 };
    enum { N_DELAYS = sizeof delays / sizeof delays[0] };
    int fired[N_DELAYS] = { 0 };
    rp1_marker_set(0);
    sleep_ms(100);
    for (unsigned i = 0; i < N_DELAYS; i++) {
        for (int s = 0; s < shots; s++) {
            if (inj_pio_arm(delays[i]) == -1)
                return -1;
            rp1_marker_set(1);
            spin_us((unsigned)(delays[i] / 1000) + 5u);  /* past the wake pulse's end */
            rp1_marker_set(0);
            fired[i] += inj_pio_wait() == INJ_PIO_FIRED;
            sleep_ms(1);
        }
        sleep_ms(20);  /* a gap that separates the groups in the capture */
    }
    fprintf(log_out, "calibrate: %d shots per delay, marker GPIO%u rise -> wake GPIO%u fall; expected = "
            "(N + %d) x %d ns + U[0, %d) ns, mean +%.1f ns. Groups 20 ms apart, shots 1 ms apart.\n",
            shots, MARKER_PIN, WAKE_PIN, INJ_PIO_OFFSET_CYCLES, INJ_PIO_NS_PER_CYCLE, INJ_PIO_NS_PER_CYCLE,
            INJ_PIO_NS_PER_CYCLE / 2.0);
    fprintf(log_out, "calibrate: group requested_ns N nominal_ns expected_mean_ns fired\n");
    for (unsigned i = 0; i < N_DELAYS; i++) {
        uint32_t n = inj_pio_count(delays[i]);
        fprintf(log_out, "calibrate: %u %lld %u %lld %.1f %d/%d\n", i + 1, delays[i], n, inj_pio_delay_ns(n),
                inj_pio_delay_ns(n) + INJ_PIO_NS_PER_CYCLE / 2.0, fired[i], shots);
    }
    return 0;
}

static void marker_pulse(void)
{
    rp1_marker_set(1);
    spin_us(50);
    rp1_marker_set(0);
}

static double us_since(uint64_t t0)
{
    return (double)(ClockCycles() - t0) * 1e6 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

/* Proves each half of the FIFO window on its own before using it, with the firmware as the
 * reference: (1) a direct TX write is run by the SM (the firmware reads the completion), (2) a direct
 * RX read returns the word the firmware saw arrive and pops it, (3) three shots fully direct. Any
 * failure: the SM is restarted and the firmware mailbox stays in use. */
static void direct_selftest(void)
{
    void *p = mmap_device_memory(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, FIFO_PA);
    if (p == MAP_FAILED) {
        fprintf(log_out, "direct: mmap of the FIFO window 0x%lx failed: %s\n", FIFO_PA, strerror(errno));
        return;
    }
    fifo = (uintptr_t)p;
    int empty = 0;
    uint32_t word = 0;
    if (rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) < 0 || !empty) {
        fprintf(log_out, "direct: RX FIFO not empty before the test\n");
        goto fail;
    }
    uint32_t idle = in32(fifo + FIFO_RX(INJ_PIO_SM));
    fprintf(log_out, "direct: RX read with the FIFO empty: 0x%08x\n", idle);

    /* (1) direct TX, firmware RX */
    direct = 1;
    int rc = inj_pio_arm(5000);
    direct = 0;
    uint32_t tag = armed_count;
    marker_pulse();
    usleep(1000);
    if (rc < 0 || rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) < 0 || empty ||
        rp1_pio_sm_get(&pio, INJ_PIO_SM, &word, 0) < 0 || word != tag) {
        fprintf(log_out, "direct: (1) TX write not run by the SM (RX %s, word 0x%08x, want 0x%08x)\n",
                empty ? "empty" : "not empty", word, tag);
        goto fail;
    }
    fprintf(log_out, "direct: (1) TX write ran: completion 0x%08x via firmware\n", word);
    armed = 0;

    /* (2) firmware TX, direct RX */
    if (inj_pio_arm(5000) < 0)
        goto fail;
    tag = armed_count;
    marker_pulse();
    usleep(1000);
    if (rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) < 0 || empty) {
        fprintf(log_out, "direct: (2) the shot did not complete\n");
        goto fail;
    }
    word = in32(fifo + FIFO_RX(INJ_PIO_SM));
    if (word != tag || rp1_pio_sm_fifo_state(&pio, INJ_PIO_SM, 0, NULL, &empty, NULL) < 0 || !empty) {
        fprintf(log_out, "direct: (2) RX read 0x%08x (want 0x%08x), FIFO %s afterwards\n", word, tag,
                empty ? "empty" : "NOT empty");
        goto fail;
    }
    fprintf(log_out, "direct: (2) RX read 0x%08x and popped it\n", word);
    armed = 0;

    /* (3) fully direct */
    direct = 1;
    for (int i = 0; i < 3; i++) {
        uint64_t t0 = ClockCycles();
        rc = inj_pio_arm(1000);
        double arm_us = us_since(t0);
        marker_pulse();
        t0 = ClockCycles();
        enum inj_pio_result r = rc < 0 ? INJ_PIO_ERROR : inj_pio_wait();
        double wait_us = us_since(t0);
        fprintf(log_out, "direct: (3) shot %d: %s, arm %.2f us, completion %.2f us\n", i + 1,
                r == INJ_PIO_FIRED ? "fired" : "FAILED", arm_us, wait_us);
        if (r != INJ_PIO_FIRED) {
            direct = 0;
            goto fail;
        }
    }
    return;
fail:
    direct = 0;
    armed = 0;
    restart_sm();
    munmap_device_memory((void *)fifo, 0x1000);
    fifo = 0;
}

int inj_pio_selftest(void)
{
    static const long long delays[] = { 0, 5000, 30000 };
    int ok = 1;
    rp1_marker_set(0);
    int m = rp1_pin_level(MARKER_PIN), w = rp1_pin_level(WAKE_PIN);
    fprintf(log_out, "selftest: marker GPIO%u level %d (want 0), wake GPIO%u level %d (want 1)\n", MARKER_PIN, m,
            WAKE_PIN, w);
    if (m != 0 || w != 1)
        ok = 0;

    for (unsigned i = 0; i < sizeof delays / sizeof delays[0] && ok; i++) {
        if (inj_pio_arm(delays[i]) == -1) {
            fprintf(log_out, "selftest: arm %lld ns failed\n", delays[i]);
            ok = 0;
            break;
        }
        if (!rx_empty_after(5)) {
            fprintf(log_out, "selftest: shot %lld ns fired (or FIFO unreadable) with the marker LOW: PIO does "
                    "not see GPIO%u\n", delays[i], MARKER_PIN);
            restart_sm();
            ok = 0;
            break;
        }
        rp1_marker_set(1);
        spin_us(50);
        rp1_marker_set(0);
        enum inj_pio_result r = inj_pio_wait();
        fprintf(log_out, "selftest: marker pulse, count %u (%lld ns): %s\n", inj_pio_count(delays[i]),
                inj_pio_delay_ns(inj_pio_count(delays[i])),
                r == INJ_PIO_FIRED ? "fired" : r == INJ_PIO_MISS ? "MISS: PIO did not see the marker rise" : "ERROR");
        if (r != INJ_PIO_FIRED)
            ok = 0;
    }
    w = rp1_pin_level(WAKE_PIN);
    if (w != 1) {
        fprintf(log_out, "selftest: wake GPIO%u level %d after the shots (want 1)\n", WAKE_PIN, w);
        ok = 0;
    }
    if (ok && tagged)
        direct_selftest();
    fprintf(log_out, "SELFTEST %s%s\n", ok ? "PASS" : "FAIL",
            !tagged ? "" : direct ? " (FIFO window: direct)" : " (FIFO window unusable: firmware mailbox)");
    return ok ? 0 : -1;
}
