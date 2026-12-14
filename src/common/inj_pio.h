/*
 * inj_pio.h: the wake injector as a PIO program inside RP1, instead of the external probe.
 * One state machine waits for the rising edge of the GPIO17 marker, counts delay cycles and pulls the
 * GPIO23 wake pin (header pin 16, nothing connected) low for 1 us. No wires; the cluster runs with
 * -w 23. Everything goes through the RP1 firmware mailbox (rp1_pio.h), 2-5 us per op.
 *
 * Timing (200 MHz, clkdiv 1, 5 ns per cycle): for a count N the wake pin falls
 *     (N + INJ_PIO_OFFSET_CYCLES) * 5 ns + [0, 5) ns
 * after the marker's rising edge at the pin: N+1 cycles of the delay loop, 1 cycle for `set pins`,
 * 2 cycles of input synchronizer, plus 0..1 cycle until the next PIO clock edge samples the marker.
 * Resolution 5 ns; shortest delay 20 ns (N = 0). Pad delays (a few ns) are not included.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef INJ_PIO_H
#define INJ_PIO_H

#include <stdint.h>
#include <stdio.h>

#define INJ_PIO_SM            0u     /* state machine used (pio_blink uses 0 too: never run both) */
#define INJ_PIO_NS_PER_CYCLE  5      /* 200 MHz clk_sys, clkdiv 1.0 */
#define INJ_PIO_OFFSET_CYCLES 4      /* constant part of the delay, see above */
#define INJ_PIO_WIDTH_NS      1000   /* wake pulse width, fixed in the program (200 cycles) */
#define INJ_PIO_MAX_DELAY_NS  1000000000LL
#define INJ_PIO_TIMEOUT_MS    200    /* from arm: no completion word by then = MISS (like TIMEOUT 200) */

enum inj_pio_result {
    INJ_PIO_FIRED,  /* the completion word for this shot arrived: the pulse was sent */
    INJ_PIO_MISS,   /* no marker rising edge within the timeout; the SM was restarted */
    INJ_PIO_ERROR,  /* a firmware call failed; the SM was restarted if possible */
};

/* Set up: GET_FEATURE, clean up after a crashed earlier run, claim the SM, load the program at
 * origin 0, drive GPIO23 high and give it to PIO (funcsel 7), start. Needs ThreadCtl(_NTO_TCTL_IO).
 * Setup ops are printed to log. Returns -1 on failure (after undoing what was done).
 * want_direct (racetrack -X): load the tagged program; the self-test then tries the host-visible
 * FIFO window and, if it works, arm/wait use it instead of firmware calls. */
int inj_pio_open(FILE *log, int want_direct);

/* Stop the SM, return GPIO23 to an input with pull-up (gpio-rp1 set 23 ip pu), release the SM and
 * the program. Safe to call more than once and when inj_pio_open() failed. */
void inj_pio_close(void);

/* Delay count for delay_ns, and the nominal delay that count gives. */
uint32_t inj_pio_count(long long delay_ns);
long long inj_pio_delay_ns(uint32_t count);

/* Hand the next shot's delay to the SM (TX FIFO). Returns -1 if the delay is out of range or the
 * firmware call failed. */
int inj_pio_arm(long long delay_ns);

/* Wait until INJ_PIO_TIMEOUT_MS after inj_pio_arm() for the shot's completion word (the count, echoed
 * through the RX FIFO). Polls the RX FIFO level; never issues a blocking firmware call. */
enum inj_pio_result inj_pio_wait(void);

/* Check that the SM sees the GPIO17 marker: needs the RIO block mapped (rp1_led_open()) and GPIO17
 * configured as an output (rp1_setup_marker()). Toggles GPIO17 through RIO: no shot may fire while
 * it stays low, each rising edge must fire one. Prints each step to log. Returns 0 on PASS. */
int inj_pio_selftest(void);

/* For the logic analyzer (marker GPIO17, wake GPIO23): `shots` shots at each of 0, 1, 5, 10, 15, 20
 * and 30 us, racetrack driving the marker itself (no cluster), 1 ms between shots, 20 ms between
 * delays. Prints the expected marker-rise -> wake-fall delay of each group. Returns -1 if a shot
 * could not be armed. */
int inj_pio_calibrate(int shots);

#endif
