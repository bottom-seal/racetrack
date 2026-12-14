/*
 * rp1_pio.h: drive the RP1 PIO block through the RP1 firmware, like Linux drivers/misc/rp1-pio.c.
 * The PIO control registers are not mapped for the host; the M3 firmware owns them and serves the
 * ops below. Same instruction set and SMx_CLKDIV/EXECCTRL/SHIFTCTRL/PINCTRL layout as the RP2040 PIO.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RP1_PIO_H
#define RP1_PIO_H

#include <stdint.h>

#include "rp1_fw.h"

#define RP1_PIO_FOURCC      RP1_FOURCC('P', 'I', 'O', ' ')
#define RP1_PIO_SM_COUNT    4u
#define RP1_PIO_INSTR_COUNT 32u
#define RP1_PIO_GPIO_COUNT  28u /* PIO reaches GPIO bank 0 only */
#define RP1_GPIO_FUNC_PIO   7u  /* GPIO CTRL funcsel (Linux pinctrl-rp1.c, rp1_pio_if.h) */
#define RP1_PIO_CLK_HZ      200000000u /* clk_sys (piolib pio_rp1.c rp1_clock_get_hz) */

/* Firmware op numbers relative to the PIO feature's op base (Linux drivers/misc/rp1-fw-pio.h). */
enum rp1_pio_op {
    RP1_PIO_CAN_ADD_PROGRAM,   /* u16 num_instrs, u16 origin -> origin */
    RP1_PIO_ADD_PROGRAM,       /* u16 num_instrs, u16 origin, u16 prog[32] -> origin */
    RP1_PIO_REMOVE_PROGRAM,    /* u16 num_instrs, u16 origin */
    RP1_PIO_CLEAR_INSTR_MEM,   /* - */
    RP1_PIO_SM_CLAIM,          /* u16 mask (0 = any) -> sm */
    RP1_PIO_SM_UNCLAIM,        /* u16 mask */
    RP1_PIO_SM_IS_CLAIMED,     /* u16 mask -> claimed */
    RP1_PIO_SM_INIT,           /* u16 sm, u16 initial_pc, u32 config[4] */
    RP1_PIO_SM_SET_CONFIG,     /* u16 sm, u16 rsvd, u32 config[4] */
    RP1_PIO_SM_EXEC,           /* u16 sm, u16 instr, u8 blocking, u8 rsvd */
    RP1_PIO_SM_CLEAR_FIFOS,    /* u16 sm */
    RP1_PIO_SM_SET_CLKDIV,     /* u16 sm, u16 div_int, u8 div_frac, u8 rsvd */
    RP1_PIO_SM_SET_PINS,       /* u16 sm, u16 rsvd, u32 values, u32 mask */
    RP1_PIO_SM_SET_PINDIRS,    /* u16 sm, u16 rsvd, u32 dirs, u32 mask */
    RP1_PIO_SM_SET_ENABLED,    /* u16 mask, u8 enable, u8 rsvd */
    RP1_PIO_SM_RESTART,        /* u16 mask */
    RP1_PIO_SM_CLKDIV_RESTART, /* u16 mask */
    RP1_PIO_SM_ENABLE_SYNC,    /* u16 mask */
    RP1_PIO_SM_PUT,            /* u16 sm, u8 blocking, u8 rsvd, u32 data */
    RP1_PIO_SM_GET,            /* u16 sm, u8 blocking, u8 rsvd -> u32 data */
    RP1_PIO_SM_SET_DMACTRL,    /* u16 sm, u16 is_tx, u32 ctrl */
    RP1_PIO_GPIO_INIT,         /* u16 gpio */
    RP1_PIO_GPIO_SET_FUNCTION, /* u16 gpio, u16 fn */
    RP1_PIO_GPIO_SET_PULLS,    /* u16 gpio, u8 up, u8 down */
    RP1_PIO_GPIO_SET_OUTOVER,  /* u16 gpio, u16 value */
    RP1_PIO_GPIO_SET_INOVER,   /* u16 gpio, u16 value */
    RP1_PIO_GPIO_SET_OEOVER,   /* u16 gpio, u16 value */
    RP1_PIO_GPIO_SET_INPUT_ENABLED,   /* u16 gpio, u16 value */
    RP1_PIO_GPIO_SET_DRIVE_STRENGTH,  /* u16 gpio, u16 value */
    RP1_PIO_READ_HW,           /* u32 addr, u32 len -> data */
    RP1_PIO_WRITE_HW,          /* u32 addr, data */
    RP1_PIO_SM_FIFO_STATE,     /* u16 sm, u8 tx -> u16 level, u8 empty, u8 full */
    RP1_PIO_SM_DRAIN_TX,       /* u16 sm */
    RP1_PIO_OP_COUNT_MIN       /* rpi-6.12.y has these 33; rpi-6.18.y firmware adds 5 more (38) */
};

/* The four SM registers, in the order the firmware expects (rp1_pio_sm_config). */
struct rp1_pio_sm_config {
    uint32_t clkdiv;    /* INT [31:16], FRAC [15:8] */
    uint32_t execctrl;  /* WRAP_TOP [16:12], WRAP_BOTTOM [11:7], SIDE_EN 30, ... */
    uint32_t shiftctrl; /* OUT_SHIFTDIR 19, IN_SHIFTDIR 18, ... */
    uint32_t pinctrl;   /* SIDESET_COUNT [31:29], SET_COUNT [28:26], OUT_COUNT [25:20],
                           IN_BASE [19:15], SIDESET_BASE [14:10], SET_BASE [9:5], OUT_BASE [4:0] */
};

struct rp1_pio {
    struct rp1_fw *fw;
    uint16_t op_base;
    uint16_t op_count;
    int verbose;  /* print every op (rp1_pio_open() sets 1); 0 prints failures only */
};

/* GET_FEATURE("PIO "). In dry-run mode assumes op base 3, 38 ops (what this Pi's firmware reports).
 * Returns -1 if the firmware has no PIO feature or too few ops. */
int rp1_pio_open(struct rp1_pio *p, struct rp1_fw *fw);

/* Every call below returns the firmware's 32-bit result (>= 0) or a negative value on failure
 * (transport error, firmware error bit, or a negative result from the op). Each prints a line. */

/* PIO_ADD_PROGRAM at a fixed origin (0..31) or any (0xffff). Returns the origin used. The program
 * is written as given: the firmware's handling of JMP targets for a moved program is unverified,
 * so load programs with JMPs at the origin they were assembled for. */
int rp1_pio_add_program(struct rp1_pio *p, const uint16_t *instrs, unsigned n, uint16_t origin);
int rp1_pio_remove_program(struct rp1_pio *p, unsigned n, uint16_t origin);

/* Claim one SM (sm < 4) and return its index; sm = -1 claims any free SM. */
int rp1_pio_sm_claim(struct rp1_pio *p, int sm);
int rp1_pio_sm_unclaim(struct rp1_pio *p, unsigned sm);
int rp1_pio_sm_is_claimed(struct rp1_pio *p, unsigned sm);

/* Disable, configure, clear FIFOs, restart and jump to initial_pc (like pico-sdk pio_sm_init). */
int rp1_pio_sm_init(struct rp1_pio *p, unsigned sm, unsigned initial_pc, const struct rp1_pio_sm_config *c);
int rp1_pio_sm_set_config(struct rp1_pio *p, unsigned sm, const struct rp1_pio_sm_config *c);
int rp1_pio_sm_exec(struct rp1_pio *p, unsigned sm, uint16_t instr);
int rp1_pio_sm_clear_fifos(struct rp1_pio *p, unsigned sm);
int rp1_pio_sm_set_clkdiv(struct rp1_pio *p, unsigned sm, uint16_t div_int, uint8_t div_frac);
int rp1_pio_sm_set_pins(struct rp1_pio *p, unsigned sm, uint32_t values, uint32_t mask);
int rp1_pio_sm_set_pindirs(struct rp1_pio *p, unsigned sm, uint32_t dirs, uint32_t mask);
int rp1_pio_sm_set_enabled(struct rp1_pio *p, unsigned sm, int enable);

/* TX/RX FIFO words go through the firmware (PIO_SM_PUT/GET), as in Linux rp1_pio_sm_put/get.
 * Bulk data in Linux uses RP1 DMA to the FIFO registers at RP1 0x40178000 instead (not done here).
 * With blocking = 0 the firmware does not wait for FIFO space/data. */
int rp1_pio_sm_put(struct rp1_pio *p, unsigned sm, uint32_t data, int blocking);
int rp1_pio_sm_get(struct rp1_pio *p, unsigned sm, uint32_t *data, int blocking);

/* PIO_SM_FIFO_STATE for the TX (tx = 1) or RX FIFO. Any of level, empty, full may be NULL. Returns 0
 * or a negative error. Reply layout as Linux rp1_pio_sm_fifo_state(): [0][u16 level, u8 empty, u8 full]. */
int rp1_pio_sm_fifo_state(struct rp1_pio *p, unsigned sm, int tx, unsigned *level, int *empty, int *full);

int rp1_pio_gpio_init(struct rp1_pio *p, unsigned gpio);
int rp1_pio_gpio_set_function(struct rp1_pio *p, unsigned gpio, unsigned fn);

/* Instruction encoding (RP2040 datasheet 3.4; identical in piolib pio_instructions.h). */
#define RP1_PIO_DELAY(d)        ((uint16_t)(((d) & 0x1fu) << 8))
#define RP1_PIO_JMP(cond, addr) ((uint16_t)(0x0000u | ((cond) & 7u) << 5 | ((addr) & 0x1fu)))
#define RP1_PIO_JMP_X_DEC       2u
#define RP1_PIO_SET(dest, v)    ((uint16_t)(0xe000u | ((dest) & 7u) << 5 | ((v) & 0x1fu)))
#define RP1_PIO_SET_PINS        0u
#define RP1_PIO_SET_X           1u
#define RP1_PIO_SET_PINDIRS     4u
#define RP1_PIO_SET_Y           2u
#define RP1_PIO_JMP_Y_DEC       4u
#define RP1_PIO_OUT(dest, n)    ((uint16_t)(0x6000u | ((dest) & 7u) << 5 | ((n) & 0x1fu)))
#define RP1_PIO_OUT_X           1u
#define RP1_PIO_PULL_BLOCK      ((uint16_t)0x80a0u)
#define RP1_PIO_PUSH_BLOCK      ((uint16_t)0x8020u)
#define RP1_PIO_MOV(dst, src)   ((uint16_t)(0xa000u | ((dst) & 7u) << 5 | ((src) & 7u)))
#define RP1_PIO_MOV_X           1u
#define RP1_PIO_MOV_ISR         6u
#define RP1_PIO_MOV_OSR         7u
#define RP1_PIO_WAIT_GPIO(pol, gpio) ((uint16_t)(0x2000u | ((pol) & 1u) << 7 | ((gpio) & 0x1fu)))

/* Config field helpers (piolib include/hardware/regs/proc_pio.h). */
#define RP1_PIO_CLKDIV(i, f)        ((uint32_t)(i) << 16 | (uint32_t)(f) << 8)
#define RP1_PIO_EXEC_WRAP(bot, top) (((uint32_t)(top) & 0x1fu) << 12 | ((uint32_t)(bot) & 0x1fu) << 7)
#define RP1_PIO_SHIFT_DEFAULT       (1u << 19 | 1u << 18) /* both shift right, thresholds 32 */
#define RP1_PIO_PIN_SET(base, cnt)  (((uint32_t)(cnt) & 7u) << 26 | ((uint32_t)(base) & 0x1fu) << 5)

#endif
