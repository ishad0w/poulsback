/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The check of a client's shader code before the kernel stores it
 * (docs/internals/kernel/memory.md, "Checked code"). Pure functions. */
#ifndef POULSBACK_CODE_CHECK_H
#define POULSBACK_CODE_CHECK_H

#include "poulsback_types.h"

#define POULSBACK_CODE_INSTRUCTION 8U

/* One form of an instruction that a shader may use. */
struct poulsback_code_form {
	poulsback_u32 mask, high;    /* (high word & mask) == high */
	poulsback_u32 low_mask, low; /* the same of the low word */
	poulsback_u32 fields;	     /* the low bit of each two-bit field that may not be 3 */
	poulsback_u32 relative;	     /* the low word is a signed distance in instructions */
};

/* What the check asks of a core's instruction set. */
struct poulsback_code_rules {
	const struct poulsback_code_form *forms;
	poulsback_u32 form_count;
	poulsback_u32
		listed; /* bit N: of opcode N only the forms above pass, of any other all do */
	/* The low word decides too, so the two words of an instruction must reach memory as one; and
	 * no instruction may name a global special register but the two that a shader needs. */
	poulsback_u32 both_words;
};
extern const struct poulsback_code_rules poulsback_code_sgx535, poulsback_code_sgx545;

/* The index of the first refused instruction of COUNT at WORDS (two words each, low word first), or
 * COUNT. They are to stand from instruction FIRST on in an object of TOTAL. */
poulsback_u32 poulsback_code_check(const struct poulsback_code_rules *rules,
				   const poulsback_u32 *words, poulsback_u32 count,
				   poulsback_u32 first, poulsback_u32 total);
#endif
