/*
 * rp1_fw.c: RP1 firmware mailbox transport.
 *
 * Protocol (Linux drivers/firmware/rp1-fw.c rp1_firmware_message() and
 * drivers/mailbox/rp1-mailbox.c, rpi-6.12.y), verified on this Pi by qnx-tests/rp1_fw_test.c:
 *   buf[0] = (op << 16) | request length in bytes, request in buf[1..]
 *   ring:  set bit 0 of SYSCFG PROC_EVENTS (+0x08) through the SET alias (+0x2000)
 *   wait:  bit 0 of SYSCFG HOST_EVENTS (+0x0c), then clear it through the CLR alias (+0x3000)
 *   reply: buf[0] bit 31 = error, else the reply length in bytes; reply in buf[1..]
 *
 * SPDX-License-Identifier: MIT
 */
#include "rp1_fw.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <hw/inout.h>

/* BCM2712 sees RP1's 0x40000000 window at CPU address 0x1f_00000000. SYSCFG is RP1 0x40008000
 * (rp1.dtsi rp1_mbox); the shared buffer is RP1 SRAM 0x4040ff00 (rp1.dtsi rp1_fw_shmem). */
#define SYSCFG_PA     0x1f00008000UL
#define SYSCFG_LEN    0x4000u
#define SHMEM_PAGE_PA 0x1f0040f000UL
#define SHMEM_OFF     0xf00u
#define SHMEM_LEN     0x100u

#define PROC_EVENTS 0x08u /* host -> M3 doorbells */
#define HOST_EVENTS 0x0cu /* M3 -> host doorbells */
#define HW_SET      0x2000u
#define HW_CLR      0x3000u
#define DOORBELL_FW 1u    /* mailbox channel 0 (rp1.dtsi: mboxes = <&rp1_mbox 0>) */

#define HDR_ERROR 0x80000000u

int rp1_fw_open(struct rp1_fw *fw, int dry_run, int verbose)
{
    memset(fw, 0, sizeof(*fw));
    fw->dry_run = dry_run;
    fw->verbose = verbose;
    fw->log = stdout;
    if (dry_run)
        return 0;
    void *sys = mmap_device_memory(NULL, SYSCFG_LEN, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, SYSCFG_PA);
    if (sys == MAP_FAILED) {
        fprintf(stderr, "rp1_fw: mmap SYSCFG: %s (run as root)\n", strerror(errno));
        return -1;
    }
    void *shm = mmap_device_memory(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, SHMEM_PAGE_PA);
    if (shm == MAP_FAILED) {
        fprintf(stderr, "rp1_fw: mmap shared buffer: %s (run as root)\n", strerror(errno));
        munmap_device_memory(sys, SYSCFG_LEN);
        return -1;
    }
    fw->syscfg = (uintptr_t)sys;
    fw->buf = (uintptr_t)shm + SHMEM_OFF;
    return 0;
}

void rp1_fw_close(struct rp1_fw *fw)
{
    if (fw->syscfg)
        munmap_device_memory((void *)fw->syscfg, SYSCFG_LEN);
    if (fw->buf)
        munmap_device_memory((void *)(fw->buf - SHMEM_OFF), 0x1000);
    fw->syscfg = fw->buf = 0;
}

static void print_words(FILE *log, const char *tag, uint32_t hdr, const uint32_t *w, unsigned bytes)
{
    fprintf(log, "  %s %08x:", tag, hdr);
    for (unsigned i = 0; i < (bytes + 3u) / 4u; i++)
        fprintf(log, " %08x", w[i]);
    fprintf(log, "\n");
}

static long elapsed_ns(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000000000L + (t.tv_nsec - t0->tv_nsec);
}

int rp1_fw_call(struct rp1_fw *fw, uint16_t op, const void *req, unsigned req_len,
                void *resp, unsigned resp_space, unsigned timeout_ms)
{
    uint32_t words[RP1_FW_MAX_PAYLOAD / 4u];
    if (req_len > RP1_FW_MAX_PAYLOAD || resp_space > RP1_FW_MAX_PAYLOAD) {
        fprintf(stderr, "rp1_fw: op %u: message too long\n", op);
        return -EINVAL;
    }
    /* Pad to whole words with zeros; the header carries the exact length, as in Linux. */
    memset(words, 0, sizeof(words));
    if (req_len)
        memcpy(words, req, req_len);
    uint32_t hdr = ((uint32_t)op << 16) | req_len;

    if (fw->verbose || fw->dry_run)
        print_words(fw->log, fw->dry_run ? "would send" : "send", hdr, words, req_len);
    if (fw->dry_run) {
        if (resp_space)
            memset(resp, 0, resp_space);
        fw->last_hdr = resp_space;
        return (int)resp_space;
    }

    /* Drop a stale reply bit so it cannot be taken for this call's reply. */
    out32(fw->syscfg + HW_CLR + HOST_EVENTS, DOORBELL_FW);
    for (unsigned i = 0; i < (req_len + 3u) / 4u; i++)
        out32(fw->buf + 4u + 4u * i, words[i]);
    out32(fw->buf, hdr);
    __asm__ __volatile__("dsb sy" ::: "memory");
    out32(fw->syscfg + HW_SET + PROC_EVENTS, DOORBELL_FW);

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!(in32(fw->syscfg + HOST_EVENTS) & DOORBELL_FW)) {
        if (elapsed_ns(&t0) > (long)timeout_ms * 1000000L) {
            fprintf(fw->log, "  op %u: TIMEOUT after %u ms (HOST_EVENTS=0x%08x, buf[0]=0x%08x)\n", op, timeout_ms,
                   in32(fw->syscfg + HOST_EVENTS), in32(fw->buf));
            return RP1_FW_TIMEOUT;
        }
    }
    long ns = elapsed_ns(&t0);
    out32(fw->syscfg + HW_CLR + HOST_EVENTS, DOORBELL_FW);
    __asm__ __volatile__("dsb sy" ::: "memory");

    uint32_t rc = in32(fw->buf);
    fw->last_hdr = rc;
    if (rc & HDR_ERROR) {
        fprintf(fw->log, "  reply %08x: FIRMWARE ERROR (%ld us)\n", rc, ns / 1000);
        return (int)(int32_t)rc;
    }
    unsigned n = rc < resp_space ? rc : resp_space;
    for (unsigned i = 0; i < (rc + 3u) / 4u && i < RP1_FW_MAX_PAYLOAD / 4u; i++)
        words[i] = in32(fw->buf + 4u + 4u * i);
    if (n)
        memcpy(resp, words, n);
    if (fw->verbose) {
        print_words(fw->log, "reply", rc, words, rc < RP1_FW_MAX_PAYLOAD ? rc : RP1_FW_MAX_PAYLOAD);
        fprintf(fw->log, "  (%ld us)\n", ns / 1000);
    }
    return (int)n;
}

int rp1_fw_get_feature(struct rp1_fw *fw, uint32_t fourcc, uint16_t *op_base, uint16_t *op_count)
{
    uint32_t resp[2] = {0, 0};
    int n = rp1_fw_call(fw, RP1_FW_OP_GET_FEATURE, &fourcc, sizeof(fourcc), resp, sizeof(resp), 1000);
    *op_base = (uint16_t)resp[0];
    *op_count = (uint16_t)resp[1];
    if (n < (int)sizeof(resp) || resp[0] == 0)
        return -1;
    return 0;
}
