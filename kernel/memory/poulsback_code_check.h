/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The check of a client's shader code before the kernel stores it
 * (docs/internals/kernel/memory.md, "Checked code"). Pure functions. */
#ifndef POULSBACK_CODE_CHECK_H
#define POULSBACK_CODE_CHECK_H

#include "sgx535_types.h"

#define POULSBACK_CODE_INSTRUCTION 8U

/* The index of the first refused instruction of COUNT at WORDS (two words each, low word first), or
 * COUNT. Only high words decide, so whichever low word a high word is paired with, the pair was
 * checked. */
sgx535_u32 poulsback_code_check(const sgx535_u32 *words, sgx535_u32 count);
#endif
