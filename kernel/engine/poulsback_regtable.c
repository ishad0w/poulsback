// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_regtable.h"
#include "poulsback_vm_layout.h"

/* Value rules. PLAIN: bits outside `mask` must be zero. EXACT: only the value given in the mask's
 * place. VA: the BO address, aligned to `align`. VA_LOW28 / VA_HIGH4: the low 28 or high 4 bits of a
 * BO address ORed with the value, whose bits must lie in `mask`; a zero value without a BO means
 * "unused". BGOBJ: BGOBJTAG, TSPDATASIZE (bits 29:24) from the value and the vertex pointer (bits
 * 23:0) from a 16-byte aligned PARAMETER BO address, in 16-byte units from the 3D request base; zero
 * without a BO means no background. */
enum rule { PLAIN, EXACT, VA, VA_LOW28, VA_HIGH4, BGOBJ };
#define BGOBJ_TSPDATASIZE 0x3f000000U
#define TA_WORD(offset) {POULSBACK_REG_TA, (offset), PLAIN, 0xffffffffU}
#define RASTER_WORD(offset) {POULSBACK_REG_RASTER, (offset), PLAIN, 0xffffffffU}
#define RASTER_ZERO(offset) {POULSBACK_REG_RASTER, (offset), PLAIN, 0}
#define RASTER_EXACT(offset, value) {POULSBACK_REG_RASTER, (offset), EXACT, (value)}

static const struct entry {
	sgx535_u32 phase, offset, rule, mask_or_align;
} table[] = {
	/* TE and MTE state and the VDM control stream */
	{POULSBACK_REG_TA, 0x204, PLAIN, 0},	       /* TE_AA: single-sample scene backing */
	{POULSBACK_REG_TA, 0x218, PLAIN, 0xfeffffffU}, /* TE_PSG, bit 24 stays 0 */
	TA_WORD(0x23c),
	TA_WORD(0x240),
	TA_WORD(0x244),
	TA_WORD(0x250),
	{POULSBACK_REG_TA, 0x238, VA, 4},
	RASTER_WORD(0x400),
	RASTER_ZERO(0x404), /* ISP_RENDER: normal 3D, the job's own tiles */
	RASTER_WORD(0x40c),
	RASTER_WORD(0x410), /* RENDBOX2: 0 under EMGD */
	RASTER_WORD(0x414),
	RASTER_WORD(0x418),
	RASTER_WORD(0x41c),
	RASTER_WORD(0x420),
	RASTER_WORD(0x424),
	RASTER_ZERO(0x42c), /* 3D_AA_MODE: single-sample backing */
	RASTER_WORD(0x480),
	{POULSBACK_REG_RASTER, 0xcb0, VA_HIGH4, 0},
	{POULSBACK_REG_RASTER, 0x484, VA_LOW28, 0},
	{POULSBACK_REG_RASTER, 0x488, VA_LOW28, 0},
	{POULSBACK_REG_RASTER, 0x48c, VA_LOW28, 0x80000000U}, /* ENABLE: a separate stencil plane */
	{POULSBACK_REG_RASTER, 0x490, VA_LOW28, 0x80000000U},
	RASTER_WORD(0x494),
	{POULSBACK_REG_RASTER, 0x4c4, BGOBJ, 0},
	RASTER_WORD(0x4bc),
	RASTER_WORD(0x4b8),
	RASTER_WORD(0x4c8),
	RASTER_WORD(0x4dc),
	RASTER_WORD(0x800),
	{POULSBACK_REG_RASTER, 0xa5c, VA, 16},
	RASTER_EXACT(0xa60, 4),	     /* the pixel event program's data size */
	RASTER_EXACT(0xa64, 0x4fff), /* its task word: a pixel task */
};
_Static_assert(sizeof(table) / sizeof(table[0]) ==
		       POULSBACK_REG_TA_SLOTS + POULSBACK_REG_RASTER_SLOTS,
	       "the slot counts cover the table");
_Static_assert(POULSBACK_REG_TA_SLOTS <= 32 && POULSBACK_REG_RASTER_SLOTS <= 32,
	       "`seen` holds one bit per slot of a phase");

enum poulsback_reg_status poulsback_reg_resolve(sgx535_u32 phase,
						const struct poulsback_reg_request *r,
						sgx535_u32 *seen, sgx535_u32 *value)
{
	sgx535_u64 start, end;
	sgx535_u32 slot, rank = 0;
	const struct entry *e = 0;
	for (slot = 0; slot < sizeof(table) / sizeof(table[0]); slot++) {
		if (table[slot].phase != phase)
			continue;
		if (table[slot].offset == r->offset) {
			e = &table[slot];
			break;
		}
		rank++;
	}
	if (!e)
		return POULSBACK_REG_UNKNOWN;
	if (*seen & (1U << rank))
		return POULSBACK_REG_DUPLICATE;
	switch (e->rule) {
	case PLAIN:
	case EXACT:
		if (r->has_va)
			return POULSBACK_REG_UNEXPECTED_BO;
		if (e->rule == EXACT ? r->value != e->mask_or_align : r->value & ~e->mask_or_align)
			return POULSBACK_REG_BAD_VALUE;
		*value = r->value;
		break;
	case VA:
		if (!r->has_va)
			return POULSBACK_REG_NEEDS_BO;
		if (r->value || r->va >> 32 || (r->va & (e->mask_or_align - 1)))
			return POULSBACK_REG_BAD_ADDRESS;
		*value = (sgx535_u32)r->va;
		break;
	case VA_LOW28:
	case VA_HIGH4:
		if (!r->has_va) {
			if (r->value)
				return POULSBACK_REG_NEEDS_BO;
			*value = 0;
			break;
		}
		if ((r->value & ~e->mask_or_align) || r->va >> 32)
			return POULSBACK_REG_BAD_ADDRESS;
		*value = (e->rule == VA_LOW28 ? (sgx535_u32)r->va & 0x0fffffffU
					      : (sgx535_u32)r->va & 0xf0000000U) |
			 r->value;
		break;
	default: /* BGOBJ */
		if (r->value & ~BGOBJ_TSPDATASIZE)
			return POULSBACK_REG_BAD_VALUE;
		if (!r->has_va) {
			if (r->value)
				return POULSBACK_REG_NEEDS_BO;
			*value = 0;
			break;
		}
		if (poulsback_vm_class_range(POULSBACK_VM_PARAMETER, &start, &end) ||
		    r->va < start || r->va >= end || (r->va & 15))
			return POULSBACK_REG_BAD_ADDRESS;
		*value = r->value | (sgx535_u32)((r->va - POULSBACK_VM_3D_REQ_BASE) >> 4);
		break;
	}
	*seen |= 1U << rank;
	return POULSBACK_REG_OK;
}

sgx535_u32 poulsback_reg_complete(sgx535_u32 phase, sgx535_u32 seen)
{
	sgx535_u32 slots = phase == POULSBACK_REG_TA	   ? POULSBACK_REG_TA_SLOTS
			   : phase == POULSBACK_REG_RASTER ? POULSBACK_REG_RASTER_SLOTS
							   : 0;
	return slots && seen == ~0U >> (32 - slots);
}

sgx535_u64 poulsback_reg_zls_bytes(sgx535_u32 zlsctl, sgx535_u32 width, sgx535_u32 height)
{
	const sgx535_u64 pitch = ((zlsctl >> 8 & 0xffU) + 1U) * 16U;
	const sgx535_u64 frame = ((sgx535_u64)width + 31U) & ~(sgx535_u64)31U;
	const sgx535_u64 rows = ((sgx535_u64)height + 31U) & ~(sgx535_u64)31U;
	const sgx535_u64 element = (zlsctl >> 16 & 3U) == 2U && (zlsctl >> 18 & 3U) == 2U ? 2U : 4U;
	return (pitch > frame ? pitch : frame) * element * rows;
}

sgx535_u32 poulsback_reg_planes(sgx535_u32 zlsctl, sgx535_u32 stencil_store)
{
	const sgx535_u32 store = zlsctl >> 18 & 3U;
	if ((zlsctl >> 16 & 3U) == 3U)
		return 0;
	/* F32Z (0) holds depth only: stencil is the separate plane the store base's ENABLE names. */
	return store == 1U   ? POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL
	       : store == 2U ? POULSBACK_REG_PLANE_DEPTH
	       : store == 0U
		       ? POULSBACK_REG_PLANE_DEPTH |
				 (stencil_store & 0x80000000U ? POULSBACK_REG_PLANE_STENCIL : 0)
		       : 0;
}
