// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_code_check.h"

/* The opcode is bits 31:27 of the high word. */
#define OPCODE(high) ((high) >> 27)
#define OP(n) (1U << (n))
#define OP_LIMM 0xfc200000U
#define LIMM_MASK 0xff30000cU
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Every bit that a form does not define is in its mask and zero in its value. The special
 * instructions (opcode 31) that no list has are refused: register loads and stores, the mutex, waits
 * for an event, the emit to the PDS, branches to a register's address, forms that move the operands
 * of later instructions, and forms the core does not define. */
static const struct poulsback_code_form sgx535_forms[] = {
	/* A load's or store's address mode is bits 11:10, its increment 9:8 and its size 5:4. */
	{.mask = 0xf8000000U, .high = 0xe8000000U, .fields = 0x510U},
	{.mask = 0xf8000000U, .high = 0xf0000000U, .fields = 0x510U},
	{.mask = 0xf87fffffU, .high = 0xf8000000U}, /* ba */
	{.mask = 0xf87fffffU, .high = 0xf8000040U}, /* br */
	{.mask = 0xf87bf7ffU, .high = 0xf8000140U}, /* nop */
	{.mask = 0xfffffffcU, .high = 0xf8200000U}, /* idf, stores */
	{.mask = 0xfffffffcU, .high = 0xf8204000U}, /* idf, pixel back end */
	{.mask = 0xfffffffcU, .high = 0xf9200000U}, /* wdf */
	{.mask = LIMM_MASK, .high = OP_LIMM},
	{.mask = 0xff30fe00U, .high = 0xfb200000U}, /* emit, pixel */
	{.mask = 0xfff0fff8U, .high = 0xfb204000U}, /* emit, MTE state */
	{.mask = 0xfff0fff8U, .high = 0xfb205000U}, /* emit, MTE vertex */
	{.mask = 0xfff0fffbU, .high = 0xf8300000U}, /* pcoeff */
	{.mask = 0xfffbffffU, .high = 0xf8308000U}, /* ptoff */
	/* atst8; bits 8:7 name a predicate that only bit 6 uses, so they are free */
	{.mask = 0xff30f800U, .high = 0xf9300000U},
	{.mask = 0xff70f9cbU, .high = 0xfb300000U}, /* depthf */
};
/* The core has no opcodes 26 and 27. */
const struct poulsback_code_rules poulsback_code_sgx535 = {
	.forms = sgx535_forms,
	.form_count = COUNT(sgx535_forms),
	.listed = OP(26) | OP(27) | OP(29) | OP(30) | OP(31),
};

/* A branch or a phase names its target with 18 bits, four code windows. Counted from the window's
 * base it stays inside with 16 bits (TARGET); counted from the instruction, inside its object. */
#define TARGET 0xffff0000U
#define DISTANCE 0xfffc0000U
#define ALL 0xffffffffU
static const struct poulsback_code_form sgx545_forms[] = {
	/* No address mode 2 (tiled), no short load, and a store goes past the data cache, whose
	 * lines would outlive the job. */
	{.mask = 0xf8400800U, .high = 0xe8000000U, .fields = 0x110U},
	{.mask = 0xf80808c2U, .high = 0xf0000002U, .fields = 0x110U},
	/* A sample that returns a colour or a comparison. Its dimension is bits 11:10, the comparison
	 * 6:5, the coordinates' type 4:3. */
	{.mask = 0xf808c002U, .high = 0xe0000000U, .fields = 0x428U},
	/* ima32 with no predicate; bit 6 has the high word written too, to what 5:4 name */
	{.mask = 0xff300078U, .high = 0xd0000000U},
	{.mask = 0xff300048U, .high = 0xd0000040U, .fields = 0x10U},
	/* ba, predicates 0 to 3, then 4 to 6; 7 is no predicate of a branch */
	{.mask = 0xfc7fffffU, .high = 0xf8000000U, .low_mask = TARGET},
	{.mask = 0xfc7fffffU, .high = 0xfc000000U, .low_mask = TARGET, .fields = 0x1000000U},
	/* br, the same */
	{.mask = 0xfc7fffffU, .high = 0xf8000040U, .low_mask = DISTANCE, .relative = 1},
	{.mask = 0xfc7fffffU,
	 .high = 0xfc000040U,
	 .low_mask = DISTANCE,
	 .fields = 0x1000000U,
	 .relative = 1},
	/* nop */
	{.mask = 0xff7bf7ffU, .high = 0xf8000140U, .low_mask = ALL},
	/* idf */
	{.mask = 0xffffbffeU, .high = 0xf8200000U, .low_mask = ALL},
	/* wdf */
	{.mask = 0xfffffffeU, .high = 0xf9200000U, .low_mask = ALL},
	/* phas, at once or wait 1 */
	{.mask = 0xfff7d6e0U, .high = 0xfa440000U, .low_mask = TARGET},
	/* phas, wait 2 */
	{.mask = 0xfff7d7e0U, .high = 0xfa440200U, .low_mask = TARGET},
	/* phas, the last */
	{.mask = 0xfff7d7e0U, .high = 0xfa440700U, .low_mask = ALL},
	/* limm */
	{.mask = LIMM_MASK, .high = OP_LIMM, .low_mask = 0xf0000000U},
	/* emit, pixel */
	{.mask = 0xff38fe03U, .high = 0xfb200000U},
	/* emit, MTE state and vertex; low bit 21 frees the partition */
	{.mask = 0xfffbfbffU, .high = 0xfb234000U, .low_mask = 0xffdfffffU, .low = 0xa0000000U},
	{.mask = 0xfffbfbffU, .high = 0xfb235000U, .low_mask = 0xffdfffffU, .low = 0xa0000000U},
	/* emit, VCB state and vertex */
	{.mask = 0xfffbfbffU, .high = 0xfb23c000U, .low_mask = ALL, .low = 0xa0000000U},
	{.mask = 0xfffbfbffU, .high = 0xfb23d000U, .low_mask = ALL, .low = 0xa0000000U},
	/* wop, partition 0 */
	{.mask = ALL, .high = 0xff200000U, .low_mask = ALL},
	/* pcoeff */
	{.mask = 0xfff0fffbU, .high = 0xf8300000U},
	/* ptoff */
	{.mask = 0xfffbffffU, .high = 0xf8308000U},
	/* atst8 */
	{.mask = 0xff30f800U, .high = 0xf9300000U},
	/* depthf */
	{.mask = 0xff70f9cbU, .high = 0xfb300000U},
};
/* Opcode 27 is refused until its form is known. */
const struct poulsback_code_rules poulsback_code_sgx545 = {
	.forms = sgx545_forms,
	.form_count = COUNT(sgx545_forms),
	.listed = OP(26) | OP(27) | OP(28) | OP(29) | OP(30) | OP(31),
	.both_words = 1,
};

/* The most registers by which a repeat of an SGX545 instruction can move an operand's number. */
static poulsback_u32 steps(poulsback_u32 high)
{
	const poulsback_u32 op = OP(OPCODE(high)), count = high >> 12 & 15U;

	if (op & (OP(9) | OP(15))) /* a test: one enable bit for each lane */
		return count > 1 ? 3 : 0;
	if (op & (OP(29) | OP(30)) ||
	    (high & 1U << 21 && op & (OP(1) | OP(5) | OP(8) | 0x1fU << 10)))
		return count;
	return 7;
}

/* Numbers 0 to 63 of the special bank are constants, those from 64 on registers of the core, of
 * which a shader reads two, one at a time: the face of its triangle and its pipe. */
#define FACE 80U
#define PIPE 81U
static int special_readable(poulsback_u32 number, poulsback_u32 more)
{
	return number + more < 64 || ((number == FACE || number == PIPE) && !more);
}

/* Whether an SGX545 instruction writes and reads no global register but those. A destination in the
 * special bank is the sink of an instruction that writes nothing, number 0. */
static int operands_allowed(poulsback_u32 low, poulsback_u32 high)
{
	const poulsback_u32 op = OPCODE(high), more = steps(high);
	const int limm = (high & LIMM_MASK) == OP_LIMM;
	/* The second source's bank extension; in opcode 7 bits 17:16 say what is added. */
	const poulsback_u32 second = op == 7 ? 1U << 7 : 1U << 16;
	/* Bit 19 extends the destination's bank but in opcode 7, two forms of the dot product and
	 * from the samples on. */
	const int extends = op < 27 ? op != 7 && !(op == 2 && ((high >> 9 & 3U) - 1) < 2) : limm;

	if (extends && (high & 0x80003U) == 0x80001U && low & 0xfe00000U)
		return 0;
	if (limm) /* the rest is its value */
		return 1;
	if (op != 7 && high & 1U << 17 && low >> 30 == 1 &&
	    !special_readable(low >> 7 & 127U, more))
		return 0;
	return !(high & second && (low >> 28 & 3U) == 1 && !special_readable(low & 127U, more));
}

static int form_allowed(const struct poulsback_code_rules *rules, poulsback_u32 low,
			poulsback_u32 high, poulsback_u32 at, poulsback_u32 total)
{
	poulsback_u32 i;

	for (i = 0; i < rules->form_count; i++) {
		const struct poulsback_code_form *const f = &rules->forms[i];

		if ((high & f->mask) == f->high && (low & f->low_mask) == f->low &&
		    !(high & high >> 1 & f->fields))
			/* the 18 bits' sign is bit 17 */
			return !f->relative || at + (low ^ 0x20000U) - 0x20000U < total;
	}
	return 0;
}

poulsback_u32 poulsback_code_check(const struct poulsback_code_rules *rules,
				   const poulsback_u32 *words, poulsback_u32 count,
				   poulsback_u32 first, poulsback_u32 total)
{
	poulsback_u32 i;

	for (i = 0; i < count; i++) {
		const poulsback_u32 low = words[2 * i], high = words[2 * i + 1];

		if ((rules->listed >> OPCODE(high) & 1U &&
		     !form_allowed(rules, low, high, first + i, total)) ||
		    (rules->both_words && !operands_allowed(low, high)))
			return i;
	}
	return count;
}
