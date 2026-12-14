/*
 * rp1_fw.h: the RP1 firmware mailbox, as used by Linux drivers/firmware/rp1-fw.c.
 * The RP1's M3 firmware serves requests such as the PIO ops (rp1_pio.h) through one shared buffer.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef RP1_FW_H
#define RP1_FW_H

#include <stdint.h>
#include <stdio.h>

/* Common firmware ops (Linux drivers/firmware/rp1-fw.c, enum rp1_firmware_ops). */
#define RP1_FW_OP_GET_FIRMWARE_VERSION 1u /* -> 5 x u32 version */
#define RP1_FW_OP_GET_FEATURE          2u /* u32 fourcc -> u32 op_base (0 = absent), u32 op_count */

#define RP1_FOURCC(a, b, c, d) \
    ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

/* The shared buffer is 0x100 bytes (Linux rp1.dtsi, rp1_fw_shmem); word 0 is the header. */
#define RP1_FW_MAX_PAYLOAD (0x100u - 4u)

/* Returned by rp1_fw_call() when no reply arrived in time. Firmware errors are returned as the raw
 * reply header (bit 31 set), which is also negative, like Linux rp1_firmware_message(). */
#define RP1_FW_TIMEOUT (-1000)

struct rp1_fw {
    uintptr_t syscfg;  /* SYSCFG registers (doorbells), 0 in dry-run mode */
    uintptr_t buf;     /* the shared buffer in RP1 SRAM, 0 in dry-run mode */
    int dry_run;       /* print the messages only; never touch RP1 */
    int verbose;       /* print every request and reply */
    uint32_t last_hdr; /* raw reply header of the last call */
    FILE *log;         /* where the messages are printed; rp1_fw_open() sets stdout */
};

/* Map the mailbox registers (needs ThreadCtl(_NTO_TCTL_IO) and root). With dry_run nothing is
 * mapped and rp1_fw_call() only prints. Returns -1 on failure. */
int rp1_fw_open(struct rp1_fw *fw, int dry_run, int verbose);
void rp1_fw_close(struct rp1_fw *fw);

/* Send one request and wait up to timeout_ms for the reply. Copies at most resp_space reply bytes
 * to resp. Returns the reply length in bytes (>= 0), RP1_FW_TIMEOUT, or the negative raw reply
 * header if the firmware set the error bit. In dry-run mode resp is zeroed and resp_space is
 * returned. */
int rp1_fw_call(struct rp1_fw *fw, uint16_t op, const void *req, unsigned req_len,
                void *resp, unsigned resp_space, unsigned timeout_ms);

/* GET_FEATURE: the op range the firmware serves for a feature such as RP1_FOURCC('P','I','O',' ').
 * Returns 0 and sets *op_base and *op_count, or -1 if the call failed or the feature is absent. */
int rp1_fw_get_feature(struct rp1_fw *fw, uint32_t fourcc, uint16_t *op_base, uint16_t *op_count);

#endif
