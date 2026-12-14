/*
 * inj_pio.c: the PIO wake injector (inj_pio.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "inj_pio.h"

#include <stdlib.h>
#include <time.h>
#include <unistd.h>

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
static uint32_t armed_count;
static int armed;
static struct timespec armed_at;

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

int inj_pio_open(FILE *log)
{
    log_out = log;
    if (rp1_fw_open(&fw, 0, 0) < 0)
        return -1;
    fw.log = log;
    fw_open = 1;
    if (rp1_pio_open(&pio, &fw) < 0)
        goto fail;

    fprintf(log, "inj_pio: program (origin %u):", ORIGIN);
    for (unsigned i = 0; i < PROG_LEN; i++)
        fprintf(log, " %04x", program[i]);
    fprintf(log, "\ninj_pio: clkdiv %08x execctrl %08x shiftctrl %08x pinctrl %08x\n", sm_config.clkdiv,
            sm_config.execctrl, sm_config.shiftctrl, sm_config.pinctrl);

    cleanup_leftovers();
    if (rp1_pio_sm_claim(&pio, INJ_PIO_SM) < 0)
        goto fail;
    claimed = 1;
    if (rp1_pio_add_program(&pio, program, PROG_LEN, ORIGIN) != (int)ORIGIN) {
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
    fw_open = claimed = loaded = pin_given = 0;
}

int inj_pio_arm(long long delay_ns)
{
    armed = 0;
    if (!fw_open || delay_ns < 0 || delay_ns > INJ_PIO_MAX_DELAY_NS)
        return -1;
    uint32_t n = inj_pio_count(delay_ns);
    if (rp1_pio_sm_put(&pio, INJ_PIO_SM, n, 0) < 0)
        return -1;
    armed_count = n;
    armed = 1;
    clock_gettime(CLOCK_MONOTONIC, &armed_at);
    return 0;
}

enum inj_pio_result inj_pio_wait(void)
{
    if (!armed)
        return INJ_PIO_ERROR;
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
    fprintf(log_out, "SELFTEST %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : -1;
}
