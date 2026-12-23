// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_code_check.h"

/* The opcode is bits 31:27 of the high word. 26 and 27 are no SGX535 instructions. */
#define FIRST_UNKNOWN 0xd0000000U
#define FIRST_AFTER_UNKNOWN 0xe0000000U
#define FIRST_SPECIAL 0xf8000000U
/* A load (29) or a store (30). Its address mode is bits 11:10, its increment 9:8 and its size 5:4;
 * the value 3 of each is reserved. */
#define FIRST_LOAD 0xe8000000U
#define RESERVED_MODE(high) ((high) & (high) >> 1 & 0x510U)

/* The special instructions (opcode 31) a shader may use, as (high word & mask) == value. Every bit
 * the form does not define is in its mask and zero in its value. All other special forms are
 * refused: register loads and stores, the mutex, waits for an event, the emit to the PDS, the
 * primitive emit, link and MOE forms, and forms the SGX535 does not define. */
static const struct {
	sgx535_u32 mask, value;
} forms[] = {
	{0xf87fffffU, 0xf8000000U}, /* ba */
	{0xf87fffffU, 0xf8000040U}, /* br */
	{0xf87bf7ffU, 0xf8000140U}, /* nop */
	{0xfffffffcU, 0xf8200000U}, /* idf, stores */
	{0xfffffffcU, 0xf8204000U}, /* idf, pixel back end */
	{0xfffffffcU, 0xf9200000U}, /* wdf */
	{0xff30000cU, 0xfc200000U}, /* limm */
	{0xff30fe00U, 0xfb200000U}, /* emit, pixel */
	{0xfff0fff8U, 0xfb204000U}, /* emit, MTE state */
	{0xfff0fff8U, 0xfb205000U}, /* emit, MTE vertex */
	{0xfff0fffbU, 0xf8300000U}, /* pcoeff */
	{0xfffbffffU, 0xf8308000U}, /* ptoff */
	/* Bits 8:7 name a predicate that only bit 6 uses, so they are free. */
	{0xff30f800U, 0xf9300000U}, /* atst8 */
	{0xff70f9cbU, 0xfb300000U}, /* depthf */
};

static int special_allowed(sgx535_u32 high)
{
	sgx535_u32 i;

	for (i = 0; i < sizeof(forms) / sizeof(forms[0]); i++)
		if ((high & forms[i].mask) == forms[i].value)
			return 1;
	return 0;
}

sgx535_u32 poulsback_code_check(const sgx535_u32 *words, sgx535_u32 count)
{
	sgx535_u32 i;

	for (i = 0; i < count; i++) {
		const sgx535_u32 high = words[2 * i + 1];

		if (high < FIRST_UNKNOWN || (high >= FIRST_AFTER_UNKNOWN && high < FIRST_LOAD) ||
		    (high >= FIRST_LOAD && high < FIRST_SPECIAL && !RESERVED_MODE(high)))
			continue;
		if (high < FIRST_SPECIAL || !special_allowed(high))
			return i;
	}
	return count;
}
