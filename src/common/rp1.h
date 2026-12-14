/*
 * rp1.h: the few RP1 (Raspberry Pi 5 I/O chip) helpers Racetrack needs:
 * the GPIO17 marker output and the GPIO27 falling-edge wake interrupt.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RP1_H
#define RP1_H

#include <stdint.h>

#define RP1_PIN_MARKER 17u   /* header pin 11, output */
#define RP1_PIN_WAKE   27u   /* header pin 13, input with pull-up */

/* RP1 MSI-X vector 0 (IO_BANK0) arrives at the GIC as SPI 0xa0 = 160 through the BCM2712 MIP
 * (BSP msix-rp1; needs `msix-rp1 -i 0,...` in the build file; verified by qnx-tests/gpio_edge_test.c). */
#define RP1_WAKE_IRQ 160

/* Map the RP1 register blocks. Needs ThreadCtl(_NTO_TCTL_IO) first. Returns -1 on failure. */
int rp1_open(void);

/* Configure both pins with the BSP's gpio-rp1 tool; marker starts low. */
int rp1_setup_pins(void);

/* Set RP1_WAKE_IRQ to edge mode in the MIP and the GIC. Call before InterruptAttachEvent() on it,
 * while the interrupt is still masked. Returns -1 (with a message) if the registers can't be mapped. */
int rp1_wake_irq_route(void);

/* Route GPIO27 falling edges to RP1_WAKE_IRQ and arm the MSI-X vector. */
void rp1_wake_irq_enable(void);

/* Clear the latched GPIO27 edge and re-arm the MSI-X vector (IACK). */
void rp1_wake_ack(void);

/* Re-arm the MSI-X vector (IACK) only, leaving a GPIO27 edge latched: for an interrupt from another
 * bank 0 pin. An edge GPIO27 latched in the meantime keeps the bank's line asserted, so it is
 * delivered after the IACK instead of being cleared. */
void rp1_irq_iack(void);

/* Nonzero if GPIO27 has a latched falling edge (IRQ 160 is shared by all of GPIO bank 0).
 * Stores the raw GPIO27 STATUS register in *status if status is not NULL. */
int rp1_wake_edge_latched(uint32_t *status);

/* Drive the GPIO17 marker; a single register write. */
void rp1_marker_set(int high);

uint64_t rp1_cycles_per_sec(void);

/* Busy-wait (no sleeping) for the given number of microseconds. */
void rp1_spin_us(unsigned us);

#endif
