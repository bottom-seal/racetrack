/*
 * racetrack-injector: Raspberry Pi Debug Probe (RP2040) firmware that fires a precisely delayed
 * pulse after a marker edge. The host side is src/racetrack/racetrack.c.
 *
 * Pins (Debug Probe "U" port): GP5 = marker input (probe UART RX), GP4 = inject output (probe
 * UART TX). Commands over USB CDC serial, one per line ('\n', a trailing '\r' is ignored).
 *
 * Build (Pico SDK 2.x and arm-none-eabi-gcc):
 *   export PICO_SDK_PATH=/path/to/pico-sdk
 *   cmake -B build -DPICO_BOARD=debug_probe
 *   cmake --build build
 * Flash: hold the probe's BOOTSEL button while plugging it in (or open its serial port at
 * 1200 baud once this firmware runs), then copy build/racetrack_injector.uf2 to the RPI-RP2 drive.
 *
 * Commands (each setting replies with the INFO line showing the new value):
 *   INFO                   INFO racetrack-injector 0.1 clk_hz=... step_ns=... overhead_cycles=...
 *                          edge=R pol=L width_ns=2000 timeout_ms=1000 marker_pin=5 inject_pin=4
 *   EDGE R|F               marker edge that triggers a shot
 *   POL L|H                L: idle high, pulse low. H: idle low, pulse high.
 *   WIDTH <ns>             pulse width (rounded to the clock step, at least 2 steps)
 *   TIMEOUT <ms>           how long a shot waits for the marker
 *   SHOT <delay_ns>        -> SHOT 0 <delay_ns> OK|MISS
 *   SWEEP <start> <stop> <step> <repeats>
 *                          -> SHOT <i> <delay_ns> OK|MISS per shot, then DONE <shots> <misses>;
 *                             "S" stops it early
 *   PULSE                  one pulse now, through the same PIO path -> PULSED
 *   COUNT <ms>             -> COUNT <n> edges in <ms> ms (rising and falling)
 *   HELP
 * Anything else (including a command without its argument): ERR unknown command.
 *
 * Timing: a PIO state machine (injector.pio) waits for the edge, counts the delay and drives the
 * pulse, so the CPU and USB never sit in the timed path. Delay = OVERHEAD_CYCLES + loops, see the
 * cycle accounting in injector.pio.
 *
 * SPDX-License-Identifier: MIT
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"

#include "injector.pio.h"

#define VERSION          "0.1"
#define INJECT_PIN       4
#define MARKER_PIN       5
#define SYS_KHZ          125000u      /* 8.00 ns per cycle */
#define OVERHEAD_CYCLES  5u           /* marker edge -> output edge with 0 delay loops (injector.pio) */
#define WIDTH_MIN_CYCLES 2u           /* pulse = width loops + 2 cycles (injector.pio) */
#define PULSE_WAIT_US    100000u      /* PULSE: time allowed for the done flag on top of the width */

#define MAX_DELAY_NS     10000000000LL /* 10 s: keeps ns * clk_hz inside 64 bits */
#define MAX_WIDTH_NS     1000000000LL
#define MAX_TIMEOUT_MS   600000LL
#define MAX_COUNT_MS     600000LL
#define MAX_REPEATS      1000000LL

#define INJ_PIO          pio0          /* both state machines live in PIO0 */
static uint sm_shot, sm_count;
static uint off_shot, off_count;
static uint32_t clk_hz;

static struct {
    bool falling;          /* EDGE F */
    bool active_high;      /* POL H */
    uint32_t width_cycles;
    uint32_t timeout_ms;
} cfg = { .falling = false, .active_high = false, .width_cycles = 250, .timeout_ms = 1000 };

enum shot_result { SHOT_OK, SHOT_MISS, SHOT_STOPPED };

/* ---- clock conversions ---- */

static uint64_t ns_to_cycles(int64_t ns)
{
    return ((uint64_t)ns * clk_hz + 500000000u) / 1000000000u;
}

static uint64_t cycles_to_ns(uint64_t cycles)
{
    return (cycles * 1000000000u + clk_hz / 2) / clk_hz;
}

/* ---- pins ---- */

/* The state machine only knows "rising edge" and "pin 1 = active"; the IO mux maps both. Note:
 * gpio_set_function() rewrites the whole CTRL register, so these must follow any (re)init. */
static void apply_input_override(void)
{
    gpio_set_inover(MARKER_PIN, cfg.falling ? GPIO_OVERRIDE_INVERT : GPIO_OVERRIDE_NORMAL);
}

static void apply_output_override(void)
{
    gpio_set_outover(INJECT_PIN, cfg.active_high ? GPIO_OVERRIDE_NORMAL : GPIO_OVERRIDE_INVERT);
}

static void pins_init(void)
{
    gpio_init(MARKER_PIN);
    gpio_set_dir(MARKER_PIN, GPIO_IN);
    gpio_pull_down(MARKER_PIN);  /* an unconnected marker reads idle instead of floating */
    apply_input_override();

    pio_gpio_init(INJ_PIO, INJECT_PIN);
    apply_output_override();
    pio_sm_set_pins_with_mask(INJ_PIO, sm_shot, 0, 1u << INJECT_PIN);  /* idle before driving */
    pio_sm_set_consecutive_pindirs(INJ_PIO, sm_shot, INJECT_PIN, 1, true);
}

/* ---- injector state machine ---- */

static void shot_arm(uint32_t delay_loops, uint32_t width_loops)
{
    pio_sm_config c = injector_config(off_shot, MARKER_PIN, INJECT_PIN);
    pio_sm_init(INJ_PIO, sm_shot, off_shot, &c);  /* disabled, FIFOs cleared, PC at the start */
    pio_sm_set_pins_with_mask(INJ_PIO, sm_shot, 0, 1u << INJECT_PIN);
    pio_sm_put(INJ_PIO, sm_shot, delay_loops);
    pio_sm_put(INJ_PIO, sm_shot, width_loops);
    pio_sm_set_enabled(INJ_PIO, sm_shot, true);
}

/* Stop the state machine and leave the output idle (also cuts a pulse in progress). Returns true
 * if the shot had completed, i.e. the done flag is in the RX FIFO. */
static bool shot_disarm(void)
{
    pio_sm_set_enabled(INJ_PIO, sm_shot, false);
    pio_sm_set_pins_with_mask(INJ_PIO, sm_shot, 0, 1u << INJECT_PIN);
    if (pio_sm_is_rx_fifo_empty(INJ_PIO, sm_shot))
        return false;
    (void)pio_sm_get(INJ_PIO, sm_shot);
    return true;
}

static bool done_flag(void)
{
    return !pio_sm_is_rx_fifo_empty(INJ_PIO, sm_shot);
}

/* Consumes pending input; true if it contained an 'S'. */
static bool stop_requested(void)
{
    int ch;
    while ((ch = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT)
        if (ch == 'S' || ch == 's')
            return true;
    return false;
}

/* One armed shot. The timeout covers the wait for the marker; the delay and pulse time are added
 * so a long delay that did start is not cut off. */
static enum shot_result shot_run(int64_t delay_ns, bool watch_stop)
{
    uint64_t cycles = ns_to_cycles(delay_ns);
    uint32_t loops = cycles > OVERHEAD_CYCLES ? (uint32_t)(cycles - OVERHEAD_CYCLES) : 0;
    uint64_t width_us = cycles_to_ns(cfg.width_cycles) / 1000u;
    uint64_t deadline = time_us_64() + (uint64_t)cfg.timeout_ms * 1000u + (uint64_t)delay_ns / 1000u + width_us + 1;

    shot_arm(loops, cfg.width_cycles - WIDTH_MIN_CYCLES);
    while (!done_flag() && time_us_64() < deadline) {
        if (watch_stop && stop_requested()) {
            shot_disarm();
            return SHOT_STOPPED;
        }
    }
    return shot_disarm() ? SHOT_OK : SHOT_MISS;
}

/* Wiring check through the real PIO path: force the (post-inversion) marker input low, arm with no
 * delay, then force it high, which is the rising edge the state machine waits for. */
static bool pulse_now(void)
{
    gpio_set_inover(MARKER_PIN, GPIO_OVERRIDE_LOW);
    shot_arm(0, cfg.width_cycles - WIDTH_MIN_CYCLES);
    busy_wait_us(2);  /* the SM needs a few cycles to pull both words and pass "wait 0" */
    gpio_set_inover(MARKER_PIN, GPIO_OVERRIDE_HIGH);
    uint64_t deadline = time_us_64() + cycles_to_ns(cfg.width_cycles) / 1000u + PULSE_WAIT_US;
    while (!done_flag() && time_us_64() < deadline)
        tight_loop_contents();
    bool ok = shot_disarm();
    apply_input_override();
    return ok;
}

/* ---- edge counter state machine ---- */

static bool count_edges(uint32_t ms, uint32_t *edges)
{
    pio_sm_config c = edge_count_config(off_count, MARKER_PIN);
    pio_sm_init(INJ_PIO, sm_count, off_count, &c);
    pio_sm_exec(INJ_PIO, sm_count, pio_encode_set(pio_x, 0));
    pio_sm_set_enabled(INJ_PIO, sm_count, true);
    sleep_ms(ms);
    pio_sm_set_enabled(INJ_PIO, sm_count, false);
    /* Read X: copy it to the ISR and push it (instructions executed directly on the stopped SM). */
    pio_sm_exec(INJ_PIO, sm_count, pio_encode_mov(pio_isr, pio_x));
    pio_sm_exec(INJ_PIO, sm_count, pio_encode_push(false, false));
    if (pio_sm_is_rx_fifo_empty(INJ_PIO, sm_count))
        return false;
    *edges = 0u - pio_sm_get(INJ_PIO, sm_count);  /* X counted down from 0 */
    return true;
}

/* ---- commands ---- */

static void print_info(void)
{
    uint32_t step_x100 = (uint32_t)((100000000000ull + clk_hz / 2) / clk_hz);
    printf("INFO racetrack-injector " VERSION " clk_hz=%lu step_ns=%lu.%02lu overhead_cycles=%u"
           " edge=%c pol=%c width_ns=%llu timeout_ms=%lu marker_pin=%d inject_pin=%d\n",
           (unsigned long)clk_hz, (unsigned long)(step_x100 / 100), (unsigned long)(step_x100 % 100),
           OVERHEAD_CYCLES, cfg.falling ? 'F' : 'R', cfg.active_high ? 'H' : 'L',
           (unsigned long long)cycles_to_ns(cfg.width_cycles), (unsigned long)cfg.timeout_ms,
           MARKER_PIN, INJECT_PIN);
}

static void print_help(void)
{
    printf("INFO                  settings and timing constants\n"
           "EDGE R|F              trigger on the marker's rising or falling edge\n"
           "POL L|H               L: idle high, pulse low; H: idle low, pulse high\n"
           "WIDTH <ns>            pulse width\n"
           "TIMEOUT <ms>          how long a shot waits for the marker\n"
           "SHOT <delay_ns>       arm, fire delay_ns after the marker edge\n"
           "SWEEP <start> <stop> <step> <repeats>   shots over a delay range; S stops\n"
           "PULSE                 one pulse now (wiring check)\n"
           "COUNT <ms>            count marker edges for ms\n"
           "HELP                  this list\n");
}

/* Decimal integer in [min, max], nothing else in the word. */
static bool parse_num(const char *s, int64_t min, int64_t max, int64_t *out)
{
    char *end;
    long long v = strtoll(s, &end, 10);
    if (end == s || *end != '\0' || v < min || v > max)
        return false;
    *out = v;
    return true;
}

static void bad_argument(void)
{
    printf("ERR bad argument\n");
}

static void cmd_sweep(char **argv)
{
    int64_t start, stop, step, repeats;
    if (!parse_num(argv[1], 0, MAX_DELAY_NS, &start) || !parse_num(argv[2], start, MAX_DELAY_NS, &stop) ||
        !parse_num(argv[3], 1, MAX_DELAY_NS, &step) || !parse_num(argv[4], 1, MAX_REPEATS, &repeats)) {
        bad_argument();
        return;
    }
    stop_requested();  /* drop anything typed before the sweep */
    unsigned long shots = 0, misses = 0;
    for (int64_t d = start; d <= stop; d += step) {
        for (int64_t r = 0; r < repeats; r++) {
            enum shot_result res = shot_run(d, true);
            if (res == SHOT_STOPPED)
                goto done;
            printf("SHOT %lu %lld %s\n", shots, (long long)d, res == SHOT_OK ? "OK" : "MISS");
            shots++;
            if (res == SHOT_MISS)
                misses++;
        }
    }
done:
    printf("DONE %lu %lu\n", shots, misses);
}

static void handle_line(char *line)
{
    char *argv[6];
    int argc = 0;
    for (char *tok = strtok(line, " \t"); tok != NULL; tok = strtok(NULL, " \t")) {
        if (argc == (int)(sizeof argv / sizeof argv[0])) {
            printf("ERR unknown command\n");
            return;
        }
        for (char *p = tok; *p; p++)
            *p = (char)toupper((unsigned char)*p);
        argv[argc++] = tok;
    }
    if (argc == 0)
        return;

    const char *cmd = argv[0];
    int64_t v;
    if (argc == 1 && strcmp(cmd, "INFO") == 0) {
        print_info();
    } else if (argc == 1 && strcmp(cmd, "HELP") == 0) {
        print_help();
    } else if (argc == 2 && strcmp(cmd, "EDGE") == 0) {
        if (strcmp(argv[1], "R") == 0 || strcmp(argv[1], "F") == 0) {
            cfg.falling = argv[1][0] == 'F';
            apply_input_override();
            print_info();
        } else {
            bad_argument();
        }
    } else if (argc == 2 && strcmp(cmd, "POL") == 0) {
        if (strcmp(argv[1], "L") == 0 || strcmp(argv[1], "H") == 0) {
            cfg.active_high = argv[1][0] == 'H';
            apply_output_override();
            print_info();
        } else {
            bad_argument();
        }
    } else if (argc == 2 && strcmp(cmd, "WIDTH") == 0) {
        if (parse_num(argv[1], 1, MAX_WIDTH_NS, &v)) {
            uint64_t cycles = ns_to_cycles(v);
            cfg.width_cycles = cycles < WIDTH_MIN_CYCLES ? WIDTH_MIN_CYCLES : (uint32_t)cycles;
            print_info();
        } else {
            bad_argument();
        }
    } else if (argc == 2 && strcmp(cmd, "TIMEOUT") == 0) {
        if (parse_num(argv[1], 1, MAX_TIMEOUT_MS, &v)) {
            cfg.timeout_ms = (uint32_t)v;
            print_info();
        } else {
            bad_argument();
        }
    } else if (argc == 2 && strcmp(cmd, "SHOT") == 0) {
        if (parse_num(argv[1], 0, MAX_DELAY_NS, &v))
            printf("SHOT 0 %lld %s\n", (long long)v, shot_run(v, false) == SHOT_OK ? "OK" : "MISS");
        else
            bad_argument();
    } else if (argc == 5 && strcmp(cmd, "SWEEP") == 0) {
        cmd_sweep(argv);
    } else if (argc == 1 && strcmp(cmd, "PULSE") == 0) {
        printf("%s\n", pulse_now() ? "PULSED" : "ERR pulse not confirmed by the state machine");
    } else if (argc == 2 && strcmp(cmd, "COUNT") == 0) {
        uint32_t edges;
        if (!parse_num(argv[1], 1, MAX_COUNT_MS, &v))
            bad_argument();
        else if (count_edges((uint32_t)v, &edges))
            printf("COUNT %lu edges in %lu ms\n", (unsigned long)edges, (unsigned long)v);
        else
            printf("ERR count not read back\n");
    } else {
        printf("ERR unknown command\n");
    }
}

int main(void)
{
    set_sys_clock_khz(SYS_KHZ, true);  /* explicit: the 8 ns step depends on it */
    clk_hz = clock_get_hz(clk_sys);
    stdio_init_all();

    off_shot = pio_add_program(INJ_PIO, &injector_program);
    off_count = pio_add_program(INJ_PIO, &edge_count_program);
    sm_shot = (uint)pio_claim_unused_sm(INJ_PIO, true);
    sm_count = (uint)pio_claim_unused_sm(INJ_PIO, true);
    pins_init();

    char line[128];
    size_t len = 0;
    bool overlong = false;
    for (;;) {
        int ch = getchar_timeout_us(100000);
        if (ch == PICO_ERROR_TIMEOUT)
            continue;
        if (ch == '\r')
            continue;
        if (ch != '\n') {
            if (len < sizeof line - 1)
                line[len++] = (char)ch;
            else
                overlong = true;
            continue;
        }
        line[len] = '\0';
        if (overlong)
            printf("ERR unknown command\n");
        else
            handle_line(line);
        stdio_flush();
        len = 0;
        overlong = false;
    }
}
