/*
 * pio_blink: first RP1 PIO test from QNX. Loads a 6-instruction PIO program that toggles GPIO23
 * (header pin 16) at about 1.5 Hz, runs it, reads the pin back through SYS_RIO and cleans up.
 * Everything goes through the RP1 firmware mailbox (rp1_pio.h); every request and reply is printed.
 *
 * Usage (as root):
 *   pio_blink -n        dry run: print the messages of a full blink run, touch nothing
 *   pio_blink -f        GET_FIRMWARE_VERSION and GET_FEATURE("PIO ") only
 *   pio_blink -c        claim state machine 0, ask whether it is claimed, release it
 *   pio_blink [-t s]    blink GPIO23 for s seconds (default 10), read it back, clean up
 *   pio_blink -x        clean up after a crashed run: disable and release the SM, remove the program
 *   -s sm               state machine to use (0..3, default 0); -n combines with every mode
 * If RP1 stops answering (timeouts), reboot the Pi.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <hw/inout.h>

#include "rp1_fw.h"
#include "rp1_pio.h"

/* The only pin this tool may touch: GPIO23, header pin 16, not connected to anything. */
#define PIN 23u
_Static_assert(PIN == 23u, "pio_blink drives GPIO23 only");

/* Read-only views for the readback (RP1 peripherals datasheet; Linux pinctrl-rp1.c):
 * io_bank0 STATUS(n) = 8n, CTRL(n) = 8n + 4 (FUNCSEL [4:0]); sys_rio0 RIO_IN at +0x08;
 * pads_bank0 pad(n) at 4 + 4n (bit 6 input enable, bit 7 output disable). */
#define IO_BANK0_PA   0x1f000d0000UL
#define SYS_RIO0_PA   0x1f000e0000UL
#define PADS_BANK0_PA 0x1f000f0000UL
#define RIO_IN        0x08u
#define PAD_IE        (1u << 6)
#define PAD_OD        (1u << 7)

/* The program, assembled by hand for origin 0 (JMP targets are absolute):
 *   0: set pins, 1
 *   1: set x, 31
 *   2: jmp x--, 2 [31]     32 passes x 32 cycles
 *   3: set pins, 0
 *   4: set x, 31
 *   5: jmp x--, 5 [31]
 * 1026 cycles per half period; at 200 MHz / 65535 = 3052 Hz that is 0.336 s, so ~1.5 Hz. */
static const uint16_t program[] = {
    RP1_PIO_SET(RP1_PIO_SET_PINS, 1),
    RP1_PIO_SET(RP1_PIO_SET_X, 31),
    RP1_PIO_JMP(RP1_PIO_JMP_X_DEC, 2) | RP1_PIO_DELAY(31),
    RP1_PIO_SET(RP1_PIO_SET_PINS, 0),
    RP1_PIO_SET(RP1_PIO_SET_X, 31),
    RP1_PIO_JMP(RP1_PIO_JMP_X_DEC, 5) | RP1_PIO_DELAY(31),
};
#define PROG_LEN   (sizeof(program) / sizeof(program[0]))
#define PROG_ORIGIN 0u
#define CLKDIV_INT 65535u
#define HALF_PERIOD_S (1026.0 * CLKDIV_INT / RP1_PIO_CLK_HZ)

static volatile sig_atomic_t stop;
static uintptr_t bank0, rio, pads;

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static uintptr_t map_ro(uint64_t pa)
{
    void *p = mmap_device_memory(NULL, 0x1000, PROT_READ | PROT_NOCACHE, 0, pa);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mmap 0x%llx: %s\n", (unsigned long long)pa, strerror(errno));
        return 0;
    }
    return (uintptr_t)p;
}

static int pin_level(void)
{
    return (in32(rio + RIO_IN) >> PIN) & 1u;
}

static uint32_t pin_funcsel(void)
{
    return in32(bank0 + PIN * 8u + 4u) & 0x1fu;
}

static void show_pin(const char *when)
{
    if (!bank0)
        return;
    uint32_t pad = in32(pads + 4u + 4u * PIN);
    printf("GPIO%u %-7s CTRL=%08x (funcsel %u) STATUS=%08x PAD=%08x (IE %u, OD %u) level %d\n", PIN, when,
           in32(bank0 + PIN * 8u + 4u), pin_funcsel(), in32(bank0 + PIN * 8u), pad,
           !!(pad & PAD_IE), !!(pad & PAD_OD), pin_level());
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

/* Sample the pin every 5 ms; count edges and check their spacing against HALF_PERIOD_S. */
static int readback(int dry_run, unsigned secs)
{
    printf("readback: sampling GPIO%u through SYS_RIO RIO_IN for %u s (expect an edge every %.3f s)\n",
           PIN, secs, HALF_PERIOD_S);
    if (dry_run) {
        printf("  dry run: skipped\n");
        return 0;
    }
    double t0 = now_s(), last_edge = 0, min_gap = 1e9, max_gap = 0, next_print = t0 + 1;
    int level = pin_level(), edges = 0;
    while (!stop && now_s() - t0 < secs) {
        int l = pin_level();
        if (l != level) {
            double t = now_s();
            if (edges > 0) {
                double gap = t - last_edge;
                min_gap = gap < min_gap ? gap : min_gap;
                max_gap = gap > max_gap ? gap : max_gap;
            }
            last_edge = t;
            level = l;
            edges++;
        }
        if (now_s() >= next_print) {
            printf("  t=%2.0f s level %d edges %d\n", next_print - t0, level, edges);
            next_print += 1;
        }
        usleep(5000);
    }
    double ran = now_s() - t0;
    int expected = (int)(ran / HALF_PERIOD_S);
    printf("readback: %d edges in %.1f s (expected ~%d)", edges, ran, expected);
    if (edges > 1)
        printf(", gap min %.3f s max %.3f s", min_gap, max_gap);
    printf("\n");
    int ok = edges >= expected - 2 && edges <= expected + 2 && edges > 1 &&
             min_gap > HALF_PERIOD_S * 0.8 && max_gap < HALF_PERIOD_S * 1.2;
    printf("READBACK %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : -1;
}

static int do_feature(struct rp1_fw *fw)
{
    uint32_t v[5];
    printf("GET_FIRMWARE_VERSION\n");
    int n = rp1_fw_call(fw, RP1_FW_OP_GET_FIRMWARE_VERSION, NULL, 0, v, sizeof(v), 1000);
    if (n == (int)sizeof(v))
        printf("  -> RP1 firmware %08x%08x%08x%08x%08x\n", v[0], v[1], v[2], v[3], v[4]);
    else
        printf("  -> %d bytes\n", n);
    struct rp1_pio p;
    return rp1_pio_open(&p, fw);
}

static int do_claim_test(struct rp1_pio *p, int sm)
{
    int rc = rp1_pio_sm_claim(p, sm);
    if (rc < 0) {
        printf("claim failed: SM%d may be claimed by an earlier run (try -x)\n", sm);
        return -1;
    }
    rp1_pio_sm_is_claimed(p, (unsigned)sm);
    rc = rp1_pio_sm_unclaim(p, (unsigned)sm);
    rp1_pio_sm_is_claimed(p, (unsigned)sm);
    return rc < 0 ? -1 : 0;
}

static int do_cleanup(struct rp1_pio *p, int sm)
{
    show_pin("before");
    rp1_pio_sm_set_enabled(p, (unsigned)sm, 0);
    rp1_pio_sm_set_pindirs(p, (unsigned)sm, 0, 1u << PIN);
    rp1_pio_remove_program(p, PROG_LEN, PROG_ORIGIN);
    rp1_pio_sm_unclaim(p, (unsigned)sm);
    show_pin("after");
    printf("GPIO%u stays on its current function; 'gpio-rp1 set %u ip' returns it to a plain input\n", PIN, PIN);
    return 0;
}

static int do_blink(struct rp1_pio *p, int sm, unsigned secs)
{
    int dry = p->fw->dry_run, result = -1;
    uint32_t saved_fn = bank0 ? pin_funcsel() : 0x1fu;
    struct rp1_pio_sm_config cfg = {
        .clkdiv = RP1_PIO_CLKDIV(CLKDIV_INT, 0),
        .execctrl = RP1_PIO_EXEC_WRAP(PROG_ORIGIN, PROG_ORIGIN + PROG_LEN - 1),
        .shiftctrl = RP1_PIO_SHIFT_DEFAULT,
        .pinctrl = RP1_PIO_PIN_SET(PIN, 1),
    };

    printf("program (origin %u):", PROG_ORIGIN);
    for (unsigned i = 0; i < PROG_LEN; i++)
        printf(" %04x", program[i]);
    printf("\nconfig: clkdiv %08x execctrl %08x shiftctrl %08x pinctrl %08x\n",
           cfg.clkdiv, cfg.execctrl, cfg.shiftctrl, cfg.pinctrl);
    show_pin("before");

    if (rp1_pio_sm_claim(p, sm) < 0) {
        printf("claim failed: SM%d may be claimed by an earlier run (try -x)\n", sm);
        return -1;
    }
    int origin = rp1_pio_add_program(p, program, PROG_LEN, PROG_ORIGIN);
    if (origin != (int)PROG_ORIGIN) {
        printf("add_program returned %d, wanted %u: instruction memory in use? (try -x)\n", origin, PROG_ORIGIN);
        goto unclaim;
    }
    if (rp1_pio_gpio_set_function(p, PIN, RP1_GPIO_FUNC_PIO) < 0)
        goto remove;
    if (rp1_pio_sm_set_pindirs(p, (unsigned)sm, 1u << PIN, 1u << PIN) < 0)
        goto restore_pin;
    if (rp1_pio_sm_init(p, (unsigned)sm, PROG_ORIGIN, &cfg) < 0)
        goto restore_pin;
    if (rp1_pio_sm_set_enabled(p, (unsigned)sm, 1) < 0)
        goto restore_pin;
    show_pin("running");

    result = readback(dry, secs);

    rp1_pio_sm_set_enabled(p, (unsigned)sm, 0);
restore_pin:
    rp1_pio_sm_set_pindirs(p, (unsigned)sm, 0, 1u << PIN);
    if (dry || saved_fn != RP1_GPIO_FUNC_PIO)
        rp1_pio_gpio_set_function(p, PIN, saved_fn);
remove:
    rp1_pio_remove_program(p, PROG_LEN, PROG_ORIGIN);
unclaim:
    rp1_pio_sm_unclaim(p, (unsigned)sm);
    show_pin("after");
    return result;
}

static void usage(void)
{
    fprintf(stderr, "usage: pio_blink [-n] [-s sm] [-f | -c | -x | -t secs]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int dry = 0, sm = 0, opt;
    char mode = 'b';
    unsigned secs = 10;
    while ((opt = getopt(argc, argv, "nfcxt:s:")) != -1) {
        switch (opt) {
        case 'n': dry = 1; break;
        case 'f': case 'c': case 'x': mode = (char)opt; break;
        case 't': secs = (unsigned)strtoul(optarg, NULL, 0); break;
        case 's': sm = atoi(optarg); break;
        default: usage();
        }
    }
    if (sm < 0 || sm >= (int)RP1_PIO_SM_COUNT || secs == 0 || secs > 600)
        usage();

    if (!dry) {
        if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) {
            perror("ThreadCtl (run as root)");
            return 1;
        }
        bank0 = map_ro(IO_BANK0_PA);
        rio = map_ro(SYS_RIO0_PA);
        pads = map_ro(PADS_BANK0_PA);
        if (!bank0 || !rio || !pads)
            return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct rp1_fw fw;
    if (rp1_fw_open(&fw, dry, 1) < 0)
        return 1;
    if (dry)
        printf("DRY RUN: nothing is written to RP1\n");

    int rc;
    if (mode == 'f') {
        rc = do_feature(&fw);
    } else {
        struct rp1_pio p;
        rc = rp1_pio_open(&p, &fw);
        if (rc == 0) {
            if (mode == 'c')
                rc = do_claim_test(&p, sm);
            else if (mode == 'x')
                rc = do_cleanup(&p, sm);
            else
                rc = do_blink(&p, sm, secs);
        }
    }
    rp1_fw_close(&fw);
    printf("%s\n", rc == 0 ? "DONE" : "FAILED");
    return rc == 0 ? 0 : 1;
}
