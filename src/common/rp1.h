/*
 * rp1.h: the few RP1 (Raspberry Pi 5 I/O chip) helpers Racetrack needs:
 * the GPIO17 marker output, the GPIO22 status LED and the falling-edge wake interrupt on GPIO27 (external
 * injector) or GPIO23 (PIO injector inside RP1). Both are bank 0 pins: MSI-X vector 0, GIC SPI 160.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RP1_H
#define RP1_H

#include <stdint.h>

#define RP1_PIN_MARKER 17u   /* header pin 11, output */
#define RP1_PIN_WAKE   27u   /* header pin 13, input with pull-up: external injector (default) */
#define RP1_PIN_WAKE_PIO 23u /* header pin 16, nothing connected: driven by RP1 PIO (inj_pio.h) */
#define RP1_PIN_LED    22u   /* header pin 15, output: status LED (on = cluster serving) */

/* RP1 MSI-X vector 0 (IO_BANK0) arrives at the GIC as SPI 0xa0 = 160 through the BCM2712 MIP
 * (BSP msix-rp1; needs `msix-rp1 -i 0,...` in the build file; verified by qnx-tests/gpio_edge_test.c). */
#define RP1_WAKE_IRQ 160

/* Map the RP1 register blocks. Needs ThreadCtl(_NTO_TCTL_IO) first. Returns -1 on failure. */
int rp1_open(void);

/* Map only the RIO block, for rp1_led_set() in a process that needs nothing else (racetrack).
 * rp1_open() does this too. Returns -1 on failure; rp1_led_set() is then a no-op. */
int rp1_led_open(void);

/* Choose the wake pin: RP1_PIN_WAKE (27, default) or RP1_PIN_WAKE_PIO (23). Call before
 * rp1_setup_pins(). Returns -1 for any other pin. */
int rp1_set_wake_pin(unsigned pin);
unsigned rp1_wake_pin(void);

/* Configure the pins with the BSP's gpio-rp1 tool; marker and LED start low. GPIO27 as wake pin is
 * set to input with pull-up; GPIO23 is not configured (PIO owns its funcsel), only checked. */
int rp1_setup_pins(void);

/* Only the GPIO17 marker: RIO output, low (gpio-rp1). For the PIO injector's self-test. */
int rp1_setup_marker(void);

/* As rp1_setup_pins(), but if the pins are already set up as gpio-rp1 leaves them (a restart), only
 * drive the marker and LED low and set *skipped. Reads CTRL, pads and RIO_OE to decide. */
int rp1_setup_pins_fast(int *skipped);

/* How many gpio-rp1 runs (system()) this process has made. */
unsigned rp1_tool_runs(void);

/* Input level of a bank 0 pin through SYS_RIO RIO_IN (works for any funcsel), or -1 if the RIO
 * block is not mapped (rp1_open() or rp1_led_open()). */
int rp1_pin_level(unsigned pin);

/* Set RP1_WAKE_IRQ to edge mode in the MIP and the GIC. Call before InterruptAttachEvent() on it,
 * while the interrupt is still masked. Returns -1 (with a message) if the registers can't be mapped. */
int rp1_wake_irq_route(void);

/* Route the wake pin's falling edges to RP1_WAKE_IRQ and arm the MSI-X vector. */
void rp1_wake_irq_enable(void);

/* CTRL register of a bank 0 pin (maps the GPIO block if needed; 0 if it can't). */
uint32_t rp1_gpio_ctrl(unsigned pin);

/* Set a bank 0 pin's falling-edge interrupt enable again (and clear a stale latched edge), touching
 * no other CTRL bits. The RP1 firmware's GPIO_SET_FUNCTION rewrites the whole CTRL register, so a
 * cluster that is already running (under slm) loses its wake interrupt when racetrack -I pio hands
 * GPIO23 to PIO; this puts it back. Returns -1 if the GPIO block can't be mapped. */
int rp1_wake_edge_rearm(unsigned pin);

/* Clear the latched wake edge and re-arm the MSI-X vector (IACK). */
void rp1_wake_ack(void);

/* Re-arm the MSI-X vector (IACK) only, leaving a wake edge latched: for an interrupt from another
 * bank 0 pin. A wake edge latched in the meantime keeps the bank's line asserted, so it is
 * delivered after the IACK instead of being cleared. */
void rp1_irq_iack(void);

/* Nonzero if the wake pin has a latched falling edge (IRQ 160 is shared by all of GPIO bank 0).
 * Stores the raw wake pin STATUS register in *status if status is not NULL. */
int rp1_wake_edge_latched(uint32_t *status);

/* Drive the GPIO17 marker; a single register write. Needs the RIO block (rp1_open/rp1_led_open). */
void rp1_marker_set(int high);

/* Switch the GPIO22 status LED; a single register write, so it is safe in a signal handler.
 * The pin keeps its level after the process exits. No-op if the RIO block is not mapped. */
void rp1_led_set(int on);

uint64_t rp1_cycles_per_sec(void);

/* Busy-wait (no sleeping) for the given number of microseconds. */
void rp1_spin_us(unsigned us);

#endif
