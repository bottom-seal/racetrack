/*
 * rp1_pio.c: RP1 PIO firmware ops. Request layouts are the structs of Linux
 * include/uapi/misc/rp1_pio_if.h, sent with their exact sizeof as the request length, and replies
 * are read like rp1_pio_message()/rp1_pio_message_resp() in drivers/misc/rp1-pio.c: a 4-byte reply
 * is the op's int result; PIO_SM_GET replies a zero result word followed by the data word.
 *
 * SPDX-License-Identifier: MIT
 */
#include "rp1_pio.h"

#include <stdio.h>
#include <string.h>

#define FW_TIMEOUT_MS 1000u

struct sm_mask_args   { uint16_t mask; };
struct sm_args        { uint16_t sm; };
struct gpio_args      { uint16_t gpio; };
struct program_args   { uint16_t num_instrs, origin; uint16_t instrs[RP1_PIO_INSTR_COUNT]; };
struct remove_args    { uint16_t num_instrs, origin; };
struct init_args      { uint16_t sm, initial_pc; struct rp1_pio_sm_config config; };
struct exec_args      { uint16_t sm, instr; uint8_t blocking, rsvd; };
struct clkdiv_args    { uint16_t sm, div_int; uint8_t div_frac, rsvd; };
struct pins_args      { uint16_t sm, rsvd; uint32_t values, mask; };
struct enabled_args   { uint16_t mask; uint8_t enable, rsvd; };
struct fifo_args      { uint16_t sm; uint8_t blocking, rsvd; uint32_t data; };
struct function_args  { uint16_t gpio, fn; };
struct fifo_state_args { uint16_t sm; uint8_t tx, rsvd; uint16_t level; uint8_t empty, full; }; /* level..full: OUT, sent as 0 like Linux */

/* Sizes must match the Linux structs, because they are the request lengths the firmware sees. */
_Static_assert(sizeof(struct program_args) == 68, "add_program args");
_Static_assert(sizeof(struct init_args) == 20, "sm_init args");
_Static_assert(sizeof(struct exec_args) == 6, "sm_exec args");
_Static_assert(sizeof(struct clkdiv_args) == 6, "sm_set_clkdiv args");
_Static_assert(sizeof(struct pins_args) == 12, "sm_set_pins args");
_Static_assert(sizeof(struct enabled_args) == 4, "sm_set_enabled args");
_Static_assert(sizeof(struct fifo_args) == 8, "sm_put/get args");
_Static_assert(sizeof(struct fifo_state_args) == 8, "sm_fifo_state args");

static const char *const op_names[RP1_PIO_OP_COUNT_MIN] = {
    "CAN_ADD_PROGRAM", "ADD_PROGRAM", "REMOVE_PROGRAM", "CLEAR_INSTR_MEM",
    "SM_CLAIM", "SM_UNCLAIM", "SM_IS_CLAIMED",
    "SM_INIT", "SM_SET_CONFIG", "SM_EXEC", "SM_CLEAR_FIFOS", "SM_SET_CLKDIV", "SM_SET_PINS",
    "SM_SET_PINDIRS", "SM_SET_ENABLED", "SM_RESTART", "SM_CLKDIV_RESTART", "SM_ENABLE_SYNC",
    "SM_PUT", "SM_GET", "SM_SET_DMACTRL",
    "GPIO_INIT", "GPIO_SET_FUNCTION", "GPIO_SET_PULLS", "GPIO_SET_OUTOVER", "GPIO_SET_INOVER",
    "GPIO_SET_OEOVER", "GPIO_SET_INPUT_ENABLED", "GPIO_SET_DRIVE_STRENGTH",
    "READ_HW", "WRITE_HW", "SM_FIFO_STATE", "SM_DRAIN_TX",
};

/* One PIO op. Returns the op's int result (0 if the reply was empty) or a negative error.
 * If data is not NULL the reply must be [result 0][data] (PIO_SM_GET). */
static int pio_call(struct rp1_pio *p, enum rp1_pio_op op, const void *req, unsigned len, uint32_t *data)
{
    uint32_t resp[2] = {0, 0};
    FILE *log = p->fw->log;
    if (p->verbose)
        fprintf(log, "PIO %s (fw op %u)\n", op_names[op], p->op_base + op);
    if (op >= p->op_count) {
        fprintf(log, "PIO %s: not offered by this firmware (%u ops)\n", op_names[op], p->op_count);
        return -1;
    }
    int n = rp1_fw_call(p->fw, (uint16_t)(p->op_base + op), req, len, resp, sizeof(resp), FW_TIMEOUT_MS);
    if (n < 0) {
        fprintf(log, "PIO %s -> FAILED (%s)\n", op_names[op], n == RP1_FW_TIMEOUT ? "timeout" : "firmware error bit");
        return n;
    }
    int32_t rc = n >= 4 ? (int32_t)resp[0] : 0;
    if (data) {
        if (n < 8 || rc != 0) {
            fprintf(log, "PIO %s -> FAILED: %d reply bytes, result %d\n", op_names[op], n, rc);
            return rc < 0 ? rc : -1;
        }
        *data = resp[1];
        if (p->verbose)
            fprintf(log, "  -> ok, data 0x%08x\n", *data);
        return 0;
    }
    if (rc < 0)
        fprintf(log, "PIO %s -> FAILED: %d reply bytes, result %d\n", op_names[op], n, rc);
    else if (p->verbose)
        fprintf(log, "  -> ok: %d reply bytes, result %d\n", n, rc);
    return rc;
}

int rp1_pio_open(struct rp1_pio *p, struct rp1_fw *fw)
{
    p->fw = fw;
    p->verbose = 1;
    fprintf(fw->log, "GET_FEATURE 'PIO '\n");
    if (fw->dry_run) {
        (void)rp1_fw_get_feature(fw, RP1_PIO_FOURCC, &p->op_base, &p->op_count);
        p->op_base = 3;
        p->op_count = 38;
        fprintf(fw->log, "  -> dry run: assuming op base %u, %u ops\n", p->op_base, p->op_count);
        return 0;
    }
    if (rp1_fw_get_feature(fw, RP1_PIO_FOURCC, &p->op_base, &p->op_count) < 0) {
        fprintf(fw->log, "  -> FAILED: no PIO feature (base %u, count %u)\n", p->op_base, p->op_count);
        return -1;
    }
    fprintf(fw->log, "  -> op base %u, %u ops\n", p->op_base, p->op_count);
    if (p->op_count < RP1_PIO_OP_COUNT_MIN) {
        fprintf(fw->log, "  firmware offers fewer PIO ops than the %u this code knows; refusing\n", RP1_PIO_OP_COUNT_MIN);
        return -1;
    }
    return 0;
}

int rp1_pio_add_program(struct rp1_pio *p, const uint16_t *instrs, unsigned n, uint16_t origin)
{
    struct program_args a;
    if (n == 0 || n > RP1_PIO_INSTR_COUNT || (origin != 0xffffu && origin + n > RP1_PIO_INSTR_COUNT))
        return -1;
    memset(&a, 0, sizeof(a));
    a.num_instrs = (uint16_t)n;
    a.origin = origin;
    memcpy(a.instrs, instrs, n * sizeof(instrs[0]));
    return pio_call(p, RP1_PIO_ADD_PROGRAM, &a, sizeof(a), NULL);
}

int rp1_pio_remove_program(struct rp1_pio *p, unsigned n, uint16_t origin)
{
    struct remove_args a = { (uint16_t)n, origin };
    return pio_call(p, RP1_PIO_REMOVE_PROGRAM, &a, sizeof(a), NULL);
}

int rp1_pio_sm_claim(struct rp1_pio *p, int sm)
{
    if (sm >= (int)RP1_PIO_SM_COUNT)
        return -1;
    struct sm_mask_args a = { (uint16_t)(sm < 0 ? 0u : 1u << sm) };
    int rc = pio_call(p, RP1_PIO_SM_CLAIM, &a, sizeof(a), NULL);
    if (rc < 0)
        return rc;
    return sm < 0 ? rc : sm;
}

int rp1_pio_sm_unclaim(struct rp1_pio *p, unsigned sm)
{
    struct sm_mask_args a = { (uint16_t)(1u << sm) };
    return pio_call(p, RP1_PIO_SM_UNCLAIM, &a, sizeof(a), NULL);
}

int rp1_pio_sm_is_claimed(struct rp1_pio *p, unsigned sm)
{
    struct sm_mask_args a = { (uint16_t)(1u << sm) };
    return pio_call(p, RP1_PIO_SM_IS_CLAIMED, &a, sizeof(a), NULL);
}

int rp1_pio_sm_init(struct rp1_pio *p, unsigned sm, unsigned initial_pc, const struct rp1_pio_sm_config *c)
{
    struct init_args a = { (uint16_t)sm, (uint16_t)initial_pc, *c };
    return pio_call(p, RP1_PIO_SM_INIT, &a, sizeof(a), NULL);
}

int rp1_pio_sm_set_config(struct rp1_pio *p, unsigned sm, const struct rp1_pio_sm_config *c)
{
    struct init_args a = { (uint16_t)sm, 0, *c };
    return pio_call(p, RP1_PIO_SM_SET_CONFIG, &a, sizeof(a), NULL);
}

int rp1_pio_sm_exec(struct rp1_pio *p, unsigned sm, uint16_t instr)
{
    struct exec_args a = { (uint16_t)sm, instr, 0, 0 };
    return pio_call(p, RP1_PIO_SM_EXEC, &a, sizeof(a), NULL);
}

int rp1_pio_sm_clear_fifos(struct rp1_pio *p, unsigned sm)
{
    struct sm_args a = { (uint16_t)sm };
    return pio_call(p, RP1_PIO_SM_CLEAR_FIFOS, &a, sizeof(a), NULL);
}

int rp1_pio_sm_set_clkdiv(struct rp1_pio *p, unsigned sm, uint16_t div_int, uint8_t div_frac)
{
    struct clkdiv_args a = { (uint16_t)sm, div_int, div_frac, 0 };
    return pio_call(p, RP1_PIO_SM_SET_CLKDIV, &a, sizeof(a), NULL);
}

int rp1_pio_sm_set_pins(struct rp1_pio *p, unsigned sm, uint32_t values, uint32_t mask)
{
    struct pins_args a = { (uint16_t)sm, 0, values, mask };
    return pio_call(p, RP1_PIO_SM_SET_PINS, &a, sizeof(a), NULL);
}

int rp1_pio_sm_set_pindirs(struct rp1_pio *p, unsigned sm, uint32_t dirs, uint32_t mask)
{
    struct pins_args a = { (uint16_t)sm, 0, dirs, mask };
    return pio_call(p, RP1_PIO_SM_SET_PINDIRS, &a, sizeof(a), NULL);
}

int rp1_pio_sm_set_enabled(struct rp1_pio *p, unsigned sm, int enable)
{
    struct enabled_args a = { (uint16_t)(1u << sm), (uint8_t)(enable != 0), 0 };
    return pio_call(p, RP1_PIO_SM_SET_ENABLED, &a, sizeof(a), NULL);
}

int rp1_pio_sm_put(struct rp1_pio *p, unsigned sm, uint32_t data, int blocking)
{
    struct fifo_args a = { (uint16_t)sm, (uint8_t)(blocking != 0), 0, data };
    return pio_call(p, RP1_PIO_SM_PUT, &a, sizeof(a), NULL);
}

int rp1_pio_sm_get(struct rp1_pio *p, unsigned sm, uint32_t *data, int blocking)
{
    struct fifo_args a = { (uint16_t)sm, (uint8_t)(blocking != 0), 0, 0 };
    return pio_call(p, RP1_PIO_SM_GET, &a, sizeof(a), data);
}

int rp1_pio_sm_fifo_state(struct rp1_pio *p, unsigned sm, int tx, unsigned *level, int *empty, int *full)
{
    struct fifo_state_args a = { (uint16_t)sm, (uint8_t)(tx != 0), 0, 0, 0, 0 };
    uint32_t data = 0;
    int rc = pio_call(p, RP1_PIO_SM_FIFO_STATE, &a, sizeof(a), &data);
    if (rc < 0)
        return rc;
    /* Reply payload = the args' OUT fields: u16 level, u8 empty, u8 full (little endian). */
    if (level)
        *level = data & 0xffffu;
    if (empty)
        *empty = (int)((data >> 16) & 0xffu);
    if (full)
        *full = (int)((data >> 24) & 0xffu);
    return 0;
}

int rp1_pio_gpio_init(struct rp1_pio *p, unsigned gpio)
{
    if (gpio >= RP1_PIO_GPIO_COUNT)
        return -1;
    struct gpio_args a = { (uint16_t)gpio };
    return pio_call(p, RP1_PIO_GPIO_INIT, &a, sizeof(a), NULL);
}

int rp1_pio_gpio_set_function(struct rp1_pio *p, unsigned gpio, unsigned fn)
{
    if (gpio >= RP1_PIO_GPIO_COUNT)
        return -1;
    struct function_args a = { (uint16_t)gpio, (uint16_t)fn };
    return pio_call(p, RP1_PIO_GPIO_SET_FUNCTION, &a, sizeof(a), NULL);
}
