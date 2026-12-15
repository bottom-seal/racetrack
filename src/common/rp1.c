/*
 * rp1.c: RP1 register access for the marker and LED outputs and the wake interrupt.
 * Raw registers are used only because the BSP has no edge-interrupt API for RP1 GPIOs
 * (gpio-rp1 is a CLI); pin configuration itself goes through gpio-rp1.
 *
 * SPDX-License-Identifier: MIT
 */
#include "rp1.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <hw/inout.h>

/* RP1 peripherals datasheet: io_bank0 at RP1 0x400d0000, sys_rio0 at 0x400e0000, PCIe/MSI-X config
 * at 0x40108000. BCM2712 sees RP1's 0x40000000 window at CPU address 0x1f_00000000. */
#define RP1_IO_BANK0_PA 0x1f000d0000UL
#define RP1_SYS_RIO0_PA 0x1f000e0000UL
#define RP1_MSIX_PA     0x1f00108000UL
#define RP1_PADS_BANK0_PA 0x1f000f0000UL  /* pads_bank0 at RP1 0x400f0000 */

/* RP1 peripherals datasheet, atomic register access: +0x1000 XOR, +0x2000 SET, +0x3000 CLR. */
#define RP1_SET 0x2000u
#define RP1_CLR 0x3000u

/* RP1 peripherals datasheet, io_bank0: GPIOn_STATUS at 8n, GPIOn_CTRL at 8n+4. */
#define GPIO_CTRL(n) ((n) * 8u + 4u)
#define GPIO_STATUS(n) ((n) * 8u)
#define STATUS_FALLING (1u << 20)
/* GPIOn_CTRL IRQMASK_EDGE_LOW (bit 20) = falling edge, IRQMASK_EDGE_HIGH (bit 21) = rising edge,
 * IRQRESET (bit 28) clears the latched edge (also Linux drivers/pinctrl/pinctrl-rp1.c). */
#define CTRL_IRQEN_FALLING (1u << 20)
#define CTRL_IRQEN_RISING  (1u << 21)
#define CTRL_IRQRESET      (1u << 28)
/* io_bank0 PCIE_INTE: per-pin enable of the interrupt line that goes to the PCIe MSI-X block
 * (RP1 peripherals datasheet; Linux pinctrl-rp1.c uses the same offset). */
#define BANK_PCIE_INTE 0x11cu

/* sys_rio0: RIO_OUT at offset 0 drives the outputs of pins in RIO mode, RIO_IN at 0x8 reads every
 * pin's input level whatever its function (RP1 peripherals datasheet). */
#define RIO_OUT 0x0u
#define RIO_OE  0x4u
#define RIO_IN  0x8u
#define CTRL_FUNCSEL_MASK 0x1fu
#define FUNCSEL_RIO       5u
#define FUNCSEL_PIO       7u
/* CTRL OUTOVER (13:12), OEOVER (15:14), INOVER (17:16): 0 = normal, as gpio-rp1 leaves them. */
#define CTRL_OVERRIDES    0x3f000u
/* pads_bank0: GPIOn at 4 + 4n; PDE bit 2, PUE bit 3, IE bit 6, OD (output disable) bit 7. */
#define PAD(n)    (4u + 4u * (n))
#define PAD_PDE   (1u << 2)
#define PAD_PUE   (1u << 3)
#define PAD_IE    (1u << 6)
#define PAD_OD    (1u << 7)

/* MSI-X vector config registers: MSIX_CFG(v) at 0x08 + 4v, bit 0 ENABLE, bit 2 IACK, bit 3 IACK_EN
 * (Linux drivers/mfd/rp1.c). BSP msix-rp1/main.c: MSI-X SET alias is +0x800. */
#define MSIX_CFG0        0x08u
#define MSIX_SET         0x800u
#define MSIX_CFG_ENABLE  0x1u
#define MSIX_CFG_IACK    0x4u
#define MSIX_CFG_IACK_EN 0x8u

/* msix-rp1 sets GIC edge mode only for the vectors it knows, not vector 0 (BSP msix-rp1/main.c
 * gic_set_msi_irq_edge, MIP_INT_CFGL_HOST). Without it, wakes that come close together are lost.
 * GICD_ICFGR must only change while the interrupt is disabled (Arm GIC Architecture Specification,
 * GICD_ICFGR: changing Int_config of an enabled interrupt is UNPREDICTABLE), so this runs before
 * InterruptAttachEvent() unmasks it. */
#define MIP_PA         0x1000130000UL
#define MIP_CFGL_HOST  0x20u
#define GICD_ICFGR_PA  (0x107fff9000UL + 0xc00u)
#define GIC_WAKE_SPI   160u

static uintptr_t gpio, rio, msix;
static uint64_t cycles_per_sec;
static unsigned tool_runs;
static unsigned wake_pin = RP1_PIN_WAKE;

static uintptr_t map_regs(uint64_t pa, size_t len)
{
    void *p = mmap_device_memory(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, pa);
    if (p == MAP_FAILED) {
        fprintf(stderr, "rp1: mmap_device_memory 0x%llx: %s\n", (unsigned long long)pa, strerror(errno));
        return 0;
    }
    return (uintptr_t)p;
}

int rp1_led_open(void)
{
    if (!rio)
        rio = map_regs(RP1_SYS_RIO0_PA, 0x4000);
    return rio ? 0 : -1;
}

int rp1_open(void)
{
    cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    gpio = map_regs(RP1_IO_BANK0_PA, 0x4000);
    msix = map_regs(RP1_MSIX_PA, 0x1000);
    int led = rp1_led_open();
    return (gpio && msix && led == 0) ? 0 : -1;
}

static int run_tool(const char *cmd)
{
    tool_runs++;
    int rc = system(cmd);
    if (rc != 0)
        fprintf(stderr, "rp1: '%s' failed (%d)\n", cmd, rc);
    return rc == 0 ? 0 : -1;
}

int rp1_set_wake_pin(unsigned pin)
{
    if (pin != RP1_PIN_WAKE && pin != RP1_PIN_WAKE_PIO)
        return -1;
    wake_pin = pin;
    return 0;
}

unsigned rp1_wake_pin(void)
{
    return wake_pin;
}

/* GPIO23 belongs to the PIO injector (funcsel 7, PIO drives it high when idle). gpio-rp1 would set
 * its funcsel to RIO and cut PIO off, so it is left alone here: only rp1_wake_irq_enable() touches it,
 * and that writes just the CTRL interrupt bits (through the SET/CLR aliases), never FUNCSEL. */
static void check_pio_wake_pin(void)
{
    uint32_t fn = in32(gpio + GPIO_CTRL(wake_pin)) & CTRL_FUNCSEL_MASK;
    if (fn == FUNCSEL_PIO)
        printf("rp1: wake pin GPIO%u is driven by PIO (funcsel %u), left as it is\n", wake_pin, fn);
    else
        fprintf(stderr, "rp1: wake pin GPIO%u has funcsel %u, not PIO (%u): no wakes until the PIO injector "
                "(racetrack -I pio) owns it\n", wake_pin, fn, FUNCSEL_PIO);
}

int rp1_setup_pins(void)
{
    int rc = 0;
    if (wake_pin == RP1_PIN_WAKE)
        rc = run_tool("gpio-rp1 set 27 ip pu");
    else
        check_pio_wake_pin();
    if (rp1_setup_marker() != 0)
        rc = -1;
    if (run_tool("gpio-rp1 set 22 op pn dl") != 0)
        rc = -1;
    return rc;
}

int rp1_setup_marker(void)
{
    return run_tool("gpio-rp1 set 17 op pn dl");
}

unsigned rp1_tool_runs(void)
{
    return tool_runs;
}

/* Is pin as gpio-rp1 "set <pin> op pn" (output = 1) or "ip pu" (output = 0) leaves it? Only reads. */
static int pin_is(uintptr_t pads, unsigned pin, int output, char *why, size_t size)
{
    uint32_t ctrl = in32(gpio + GPIO_CTRL(pin)), pad = in32(pads + PAD(pin));
    int oe = (int)((in32(rio + RIO_OE) >> pin) & 1u);
    uint32_t pulls = pad & (PAD_PUE | PAD_PDE);
    int ok = (ctrl & CTRL_FUNCSEL_MASK) == FUNCSEL_RIO && (ctrl & CTRL_OVERRIDES) == 0 && oe == output &&
             (output ? pulls == 0 && !(pad & PAD_OD) : pulls == PAD_PUE && (pad & PAD_IE));
    if (!ok && why)
        snprintf(why, size, "GPIO%u ctrl 0x%08x pad 0x%02x oe %d", pin, ctrl, pad, oe);
    return ok;
}

int rp1_setup_pins_fast(int *skipped)
{
    char why[96] = "";
    *skipped = 0;
    uintptr_t pads = map_regs(RP1_PADS_BANK0_PA, 0x1000);
    if (pads) {
        int ok = pin_is(pads, RP1_PIN_MARKER, 1, why, sizeof why) && pin_is(pads, RP1_PIN_LED, 1, why, sizeof why) &&
                 (wake_pin != RP1_PIN_WAKE || pin_is(pads, RP1_PIN_WAKE, 0, why, sizeof why));
        munmap_device_memory((void *)pads, 0x1000);
        if (ok) {
            if (wake_pin != RP1_PIN_WAKE)
                check_pio_wake_pin();
            rp1_marker_set(0);  /* "dl": a crash during the marker leaves it high */
            rp1_led_set(0);
            *skipped = 1;
            return 0;
        }
    }
    fprintf(stderr, "rp1: -F: pins not set up yet (%s), running gpio-rp1\n", pads ? why : "no pads mapping");
    return rp1_setup_pins();
}

int rp1_pin_level(unsigned pin)
{
    if (!rio || pin > 27u)
        return -1;
    return (int)((in32(rio + RIO_IN) >> pin) & 1u);
}

int rp1_wake_irq_route(void)
{
    uintptr_t mip = map_regs(MIP_PA, 0x100);
    uintptr_t icfgr = map_regs(GICD_ICFGR_PA, 64 * 4);
    if (!mip || !icfgr) {
        fprintf(stderr, "rp1: cannot map the MIP/GIC registers, wake edges would be lost\n");
        if (mip)
            munmap_device_memory((void *)mip, 0x100);
        if (icfgr)
            munmap_device_memory((void *)icfgr, 64 * 4);
        return -1;
    }
    out32(mip + MIP_CFGL_HOST, in32(mip + MIP_CFGL_HOST) | 1u);
    uint32_t off = (GIC_WAKE_SPI / 16u) * 4u, bit = 0x2u << ((GIC_WAKE_SPI % 16u) * 2u);
    out32(icfgr + off, in32(icfgr + off) | bit);
    munmap_device_memory((void *)mip, 0x100);
    munmap_device_memory((void *)icfgr, 64 * 4);
    return 0;
}

void rp1_wake_irq_enable(void)
{
    out32(gpio + RP1_CLR + GPIO_CTRL(wake_pin), CTRL_IRQEN_FALLING | CTRL_IRQEN_RISING);
    out32(gpio + RP1_SET + GPIO_CTRL(wake_pin), CTRL_IRQRESET);
    out32(gpio + RP1_SET + GPIO_CTRL(wake_pin), CTRL_IRQEN_FALLING);
    out32(gpio + RP1_SET + BANK_PCIE_INTE, 1u << wake_pin);
    /* With IACK_EN the vector sends one MSI per assertion, then waits for IACK (same value as msix-rp1). */
    out32(msix + MSIX_SET + MSIX_CFG0, MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN);
    out32(msix + MSIX_SET + MSIX_CFG0, MSIX_CFG_IACK);
}

uint32_t rp1_gpio_ctrl(unsigned pin)
{
    if (!gpio && !(gpio = map_regs(RP1_IO_BANK0_PA, 0x4000)))
        return 0;
    return in32(gpio + GPIO_CTRL(pin));
}

int rp1_wake_edge_rearm(unsigned pin)
{
    if (!gpio && !(gpio = map_regs(RP1_IO_BANK0_PA, 0x4000)))
        return -1;
    out32(gpio + RP1_SET + GPIO_CTRL(pin), CTRL_IRQRESET);
    out32(gpio + RP1_SET + GPIO_CTRL(pin), CTRL_IRQEN_FALLING);
    return 0;
}

void rp1_wake_ack(void)
{
    out32(gpio + RP1_SET + GPIO_CTRL(wake_pin), CTRL_IRQRESET);
    rp1_irq_iack();
}

void rp1_irq_iack(void)
{
    out32(msix + MSIX_SET + MSIX_CFG0, MSIX_CFG_IACK);
}

/* GIC 160 is shared by all of GPIO bank 0, so check that this interrupt is the wake pin's falling edge.
 * STATUS bit 20 latches a falling edge until IRQRESET (RP1 peripherals datasheet). */
int rp1_wake_edge_latched(uint32_t *status)
{
    uint32_t st = in32(gpio + GPIO_STATUS(wake_pin));
    if (status)
        *status = st;
    return (st & STATUS_FALLING) != 0;
}

void rp1_marker_set(int high)
{
    out32(rio + (high ? RP1_SET : RP1_CLR) + RIO_OUT, 1u << RP1_PIN_MARKER);
}

void rp1_led_set(int on)
{
    if (rio)
        out32(rio + (on ? RP1_SET : RP1_CLR) + RIO_OUT, 1u << RP1_PIN_LED);
}

uint64_t rp1_cycles_per_sec(void)
{
    return cycles_per_sec;
}

void rp1_spin_us(unsigned us)
{
    uint64_t end = ClockCycles() + (uint64_t)us * cycles_per_sec / 1000000u;
    while (ClockCycles() < end) {
    }
}
