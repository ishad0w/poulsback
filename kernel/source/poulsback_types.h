/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Fixed-width types for the code shared with host builds; not for wire structures. */
#ifndef POULSBACK_TYPES_H
#define POULSBACK_TYPES_H
#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 poulsback_u32;
typedef u64 poulsback_u64;
typedef u8 poulsback_u8;
#else
#include <stdint.h>
typedef uint32_t poulsback_u32;
typedef uint64_t poulsback_u64;
typedef uint8_t poulsback_u8;
#endif
#endif
