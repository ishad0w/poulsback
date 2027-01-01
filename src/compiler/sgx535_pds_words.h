// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The PDS data layout and the instructions the project's PDS programs share. */
#ifndef SGX535_PDS_WORDS_H
#define SGX535_PDS_WORDS_H
#include "sgx535_use_encode.h"
#include <stdbool.h>
#include <stdint.h>

#define SGX535_PDS_HALT UINT32_C(0xaf000000)
/* A data store bank's first temporary; the constants are below it. */
#define SGX535_PDS_TEMPORARIES 48u
/* DOUTU0: the USE task waits for the program's DMA */
#define SGX535_PDS_TASK_WAITS_DMA (UINT32_C(1) << 21)

/* The SGX545's task: temporaries in fours over word 0's address, and the fields of word 1. */
static inline uint32_t sgx545_pds_task_temps(uint32_t temps)
{
    return (temps + 3u) / 4u << 24;
}
#define SGX545_PDS_TASK_SERIAL                                                                     \
    (UINT32_C(1) << 1) /* the first phase: one instance after the other */
#define SGX545_PDS_TASK_PIXEL (UINT32_C(1) << 2)
#define SGX545_PDS_TASK_ITERATED (UINT32_C(1) << 24) /* it waits for iterated values */
#define SGX545_PDS_TASK_TEXTURED (UINT32_C(1) << 25) /* and for texels */

/* What differs between the PDS of the cores: as shifts, a row of a data bank in a program's words
 * and the distance of two lines in a DMA descriptor; and whether a draw without constants runs a
 * program for them, too. */
static const struct sgx_pds_target {
    uint8_t row, line_distance;
    bool no_constants;
} sgx_pds_target[SGX_USE_CORES] = {
    [SGX_USE_SGX535] = {3, 21, false},
    [SGX_USE_SGX545] = {1, 22, true},
};
/* The program word of dword I of data store BANK (0 or 1): the two banks alternate by rows. */
static inline uint32_t sgx_pds_data(enum sgx_use_core core, uint32_t bank, uint32_t i)
{
    const uint32_t row = sgx_pds_target[core].row;
    return i >> row << (row + 1u) | bank << row | (i & ((1u << row) - 1u));
}
static inline uint32_t sgx535_pds_data(uint32_t bank, uint32_t i)
{
    return sgx_pds_data(SGX_USE_SGX535, bank, i);
}
/* mul ds1[TEMP], ir0.l, ds1[STRIDE].l: the vertex's offset at the stride in dword STRIDE */
static inline uint32_t sgx535_pds_vertex_offset(uint32_t temp, uint32_t stride)
{
    return UINT32_C(0x67800040) | (2u * stride) << 9 | temp;
}
/* movs doutd, ds0[2 PAIR], ds0[2 PAIR + 1]: a DMA from the address by the descriptor after it */
static inline uint32_t sgx535_pds_dma(uint32_t pair)
{
    return UINT32_C(0x07030223) | pair << 18;
}
/* movsa doutd, ds0[2 PAIR], ds0[2 PAIR + 1], ds1[TEMP]: that DMA from the address plus ds1[TEMP], an
 * even dword */
static inline uint32_t sgx535_pds_dma_at_offset(uint32_t pair, uint32_t temp)
{
    return UINT32_C(0x2f000343) | pair << 18 | (temp / 2u) << 13;
}
/* movs doutu, ds0[2 PAIR], ds0[2 PAIR + 1], ds1[LAST]: the USE task's three words */
static inline uint32_t sgx535_pds_task(uint32_t pair, uint32_t last)
{
    const uint32_t x = 2u + (last & 1u);
    return UINT32_C(0x07000005) | pair << 18 | (last >> 1) << 13 |
           (UINT32_C(0x10) | x << 2 | x) << 5;
}
/* (if0) of that: a vertex program's */
static inline uint32_t sgx535_pds_vertex_task(uint32_t pair, uint32_t last)
{
    return sgx535_pds_task(pair, last) & ~(UINT32_C(4) << 24);
}
#endif
