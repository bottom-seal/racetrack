/*
 * record.h: sensorlog's sample record and the cycle verdict. Plain C, so the host test
 * (test/sensorlog_test.c) checks the detection and the predicted zones without the hardware.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SENSORLOG_RECORD_H
#define SENSORLOG_RECORD_H

#include <stdint.h>

#include "racetrack/marker_proto.h"

#define SL_WORDS 16  /* seq, 14 data words, checksum */

static inline uint32_t sl_data_word(uint32_t s, int i)
{
    return s * 0x9e3779b1u + (uint32_t)i;
}

static inline uint32_t sl_checksum(const volatile uint32_t *w)
{
    uint32_t x = 0xa5a5a5a5u;
    for (int i = 0; i < SL_WORDS - 1; i++)
        x = (x << 5 | x >> 27) ^ w[i];
    return x;
}

/* Write sample number s into w, word by word as a device driver would. */
static inline void sl_write(volatile uint32_t *w, uint32_t s)
{
    w[0] = s;
    for (int i = 1; i < SL_WORDS - 1; i++)
        w[i] = sl_data_word(s, i);
    w[SL_WORDS - 1] = sl_checksum(w);
}

enum sl_record { SL_EMPTY, SL_SAMPLE, SL_TORN };

/* A copied record is empty (all zero), sample s intact, or anything else: torn. */
static inline enum sl_record sl_classify(const uint32_t *w, uint32_t s)
{
    int zero = 1;
    for (int i = 0; i < SL_WORDS; i++)
        zero &= w[i] == 0;
    if (zero)
        return SL_EMPTY;
    if (w[0] != s || w[SL_WORDS - 1] != sl_checksum(w))
        return SL_TORN;
    for (int i = 1; i < SL_WORDS - 1; i++)
        if (w[i] != sl_data_word(s, i))
            return SL_TORN;
    return SL_SAMPLE;
}

/* The cycle's outcome from its two published copies: a torn copy is CORRUPT; the sample must be
 * published exactly once, else it went into a buffer that was already published: LOST. */
static inline enum rt_result sl_verdict(const uint32_t *first, const uint32_t *second, uint32_t s)
{
    enum sl_record a = sl_classify(first, s), b = sl_classify(second, s);
    if (a == SL_TORN || b == SL_TORN)
        return RT_CORRUPT;
    return (a == SL_SAMPLE) + (b == SL_SAMPLE) == 1 ? RT_OK : RT_LOST;
}

#endif
