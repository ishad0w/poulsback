// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The capability table's kernel (test_captable_kernel.c) as test_captable.c sees it. */
#ifndef POULSBACK_TEST_CAPTABLE_H
#define POULSBACK_TEST_CAPTABLE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What the kernel was asked for since the table last cleared it. */
struct captable_kernel {
    unsigned bos, submits, submits_2d;
    unsigned refused_bos;   /* by the budget */
    unsigned refused_waits; /* those of them asked without POULSBACK_BO_NO_WAIT */
    uint64_t refused_bytes; /* the last one's size */
    unsigned refused_submits;
    unsigned counted; /* jobs with an occlusion query: a counter and the BO it goes to */
    bool mask_cut;    /* the last job cut the draw mask */
};
extern struct captable_kernel captable_kernel;

/* A new descriptor of the fake device (the first call makes the kernel's BO memory). */
int captable_device(void);
/* The BOs whose memory the kernel still has: a handle, a view or a dma-buf holds each. */
unsigned captable_held(void);
/* The flags of the BO HANDLE, and its first BYTES bytes into OUT. */
uint32_t captable_bo(uint32_t handle, void *out, size_t bytes);
/* The next TIMES creations of a BO of BYTES or more are refused for want of memory. */
void captable_refuse(uint64_t bytes, unsigned times);
/* The next TIMES jobs are refused with ERROR. */
void captable_refuse_jobs(unsigned times, int error);
/* The bytes of those BOs, and how many they may be from now on (0: any number): a creation past it
 * is refused with ENOSPC. */
uint64_t captable_bytes(void);
void captable_budget(uint64_t bytes);
/* The first job of a context from now on makes its scene, of BYTES, which the budget bounds too. */
void captable_scene(uint64_t bytes);
/* The jobs submitted from now on run until something waits for them, or for a later one. */
void captable_jobs_run(bool run);
/* How many jobs have ended, in the order of their submission. */
unsigned captable_jobs_ended(void);
/* The jobs that run and the later ones end with -EIO. */
void captable_jobs_lost(void);
/* The PCI device id the screens made next read. */
void captable_device_id(uint16_t id);
/* The core and the abilities that the kernel names from now on, an SGX535 with both of its engines
 * at first. */
void captable_core(uint32_t core_id, uint32_t caps);
/* The last job's value of a raster register, 0 for one it has not. */
uint32_t captable_raster(uint32_t offset);

#endif
