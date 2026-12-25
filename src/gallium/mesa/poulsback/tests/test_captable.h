// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The capability table's kernel (test_captable_kernel.c) as test_captable.c sees it. */
#ifndef POULSBACK_TEST_CAPTABLE_H
#define POULSBACK_TEST_CAPTABLE_H
#include <stdbool.h>
#include <stdint.h>

/* What the kernel was asked for since the table last cleared it. */
struct captable_kernel {
    unsigned bos, submits, submits_2d;
};
extern struct captable_kernel captable_kernel;

/* A new descriptor of the fake device (the first call makes the kernel's BO memory). */
int captable_device(void);
/* The BOs whose memory the kernel still has: a handle, a view or a dma-buf holds each. */
unsigned captable_held(void);
/* The next TIMES creations of a BO of BYTES or more are refused for want of memory. */
void captable_refuse(uint64_t bytes, unsigned times);
/* The PCI device id the screens made next read. */
void captable_device_id(uint16_t id);

#endif
