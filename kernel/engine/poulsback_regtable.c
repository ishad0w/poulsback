// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_regtable.h"
#include "poulsback_vm_layout.h"
#include "sgx535_zls.h"

/* Rules of a value. PLAIN: bits outside `limit` must be zero. EXACT: only `limit`. MOST: at most
 * `limit`. START: 0x300, or 0x200 in a job without a TA. TILES: which tiles the raster draws, those of
 * all four pipes that hold a triangle, those and the empty ones, or what a job without a TA names.
 * ORDER: in a job without a TA alone, 3 with the bits that turn the order of its tiles; the kernel's
 * raster program writes the register, so a job may leave it out.
 * Rules of an address. VA: the BO address, aligned to `limit`. VA_LOW28: the low 28 bits of a BO
 * address ORed with the value, whose bits must lie in `limit`. PLANE: the low 28 bits of a 16-byte
 * aligned BO address ORed with the value, which is `limit`. VA_HIGH: a BO address's bits in
 * `limit`. BGOBJ, BGOBJ_SETS: BGOBJTAG, TSPDATASIZE (bits 29:24) from the value and the vertex
 * pointer (bits 23:0) from a 16-byte aligned PARAMETER BO address, in 16-byte units from the 3D
 * request base; BGOBJ_SETS takes at most `limit` coordinate sets (bits 26:25) and no other bit. But
 * for VA, a zero value without a BO means "unused", or no background. */
enum rule {
	PLAIN,
	EXACT,
	MOST,
	START,
	TILES,
	ORDER,
	VA,
	VA_LOW28,
	PLANE,
	VA_HIGH,
	BGOBJ,
	BGOBJ_SETS
};
#define BGOBJ_TSPDATASIZE 0x3f000000U
#define BGOBJ_SET 0x02000000U
#define WORD(offset) {(offset), PLAIN, 0xffffffffU}
#define ZERO(offset) {(offset), PLAIN, 0}
#define ONLY(offset, value) {(offset), EXACT, (value)}

struct poulsback_reg_entry {
	poulsback_u32 offset, rule, limit;
};

#define TABLE(entries, depth) {entries, sizeof(entries) / sizeof((entries)[0]), depth}

static const struct poulsback_reg_entry sgx535_ta[] = {
	/* TE and MTE state and the VDM control stream */
	{0x204, PLAIN, 0},	     /* TE_AA: single-sample scene backing */
	{0x218, PLAIN, 0xfeffffffU}, /* TE_PSG, bit 24 stays 0 */
	WORD(0x23c),
	WORD(0x240),
	WORD(0x244),
	WORD(0x250),
	{0x238, VA, 4},
};

static const struct poulsback_reg_entry sgx535_raster[] = {
	WORD(0x400),
	ZERO(0x404), /* ISP_RENDER: normal 3D, the job's own tiles */
	WORD(0x40c),
	WORD(0x410), /* RENDBOX2: 0 under EMGD */
	WORD(0x414),
	WORD(0x418),
	WORD(0x41c),
	WORD(0x420),
	WORD(0x424),
	ZERO(0x42c), /* 3D_AA_MODE: single-sample backing */
	WORD(0x480),
	{0xcb0, VA_HIGH, 0xf0000000U},
	{0x484, VA_LOW28, 0},
	{0x488, VA_LOW28, 0},
	{0x48c, VA_LOW28, 0x80000000U}, /* ENABLE: a separate stencil plane */
	{0x490, VA_LOW28, 0x80000000U},
	WORD(0x494),
	{0x4c4, BGOBJ, 0},
	WORD(0x4bc),
	WORD(0x4b8),
	WORD(0x4c8),
	WORD(0x4dc),
	WORD(0x800),
	{0xa5c, VA, 16},
	ONLY(0xa60, 4),	     /* the pixel event program's data size */
	ONLY(0xa64, 0x4fff), /* its task word: a pixel task */
};

static const struct poulsback_reg_depth_word sgx535_depth = {
	.uses = {[POULSBACK_REG_DEPTH_LOAD] = SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD,
		 [POULSBACK_REG_DEPTH_STORE] = SGX535_ZLS_DEPTH_STORE,
		 [POULSBACK_REG_STENCIL_LOAD] = SGX535_ZLS_STENCIL_LOAD,
		 [POULSBACK_REG_STENCIL_STORE] = SGX535_ZLS_STENCIL_STORE},
	.formats = SGX535_ZLS_FORMATS,
	.pitch_shift = 8,
	.pitch_mask = 0xff,
	.unit_shift = 4,
};

const struct poulsback_reg_table poulsback_registers_sgx535[POULSBACK_REG_PHASES] = {
	TABLE(sgx535_ta, &sgx535_depth), TABLE(sgx535_raster, &sgx535_depth)};

/* The samples (0x204, 0x230, 0x418, 0x42c, 0x4c8), 0x494 and 0x800 are the start-up's here, and the
 * kernel's raster program writes the box of tiles (0x40c, 0x410). */
static const struct poulsback_reg_entry sgx545_ta[] = {
	{0x218, EXACT, 0x01400000U}, /* TE_PSG: bit 24, and the scene ends with its only start */
	{0x23c, EXACT, 0xa2},
	{0x240, EXACT, 0x358637bdU}, /* 1e-6 as a float; its use is not known */
	{0x244, EXACT, 0x358637bdU},
	{0x238, VA, 4},
};

static const struct poulsback_reg_entry sgx545_raster[] = {
	{0x400, EXACT, 0x80},
	{0x404, ORDER, 0x30}, /* ISP_RENDER: columns from the right, rows from the bottom */
	{0x414, TILES, 0},
	{0x41c, PLAIN, 0xffffffffU}, /* the depth bias: a whole number and two floats */
	{0x420, PLAIN, 0xffffffffU},
	{0x424, PLAIN, 0xffffffffU},
	{0x480, PLAIN, 0x001ffffeU},   /* the format is 0: 32 bits of depth, the stencil apart */
	{0xcb0, VA_HIGH, 0xf0000000U}, /* the planes' distances from it are then address bits */
	{0x484, PLANE, 0},
	{0x488, PLANE, 0},
	{0x48c, PLANE, 0x80000000U}, /* a stencil plane of its own */
	{0x490, PLANE, 0x80000000U},
	{0x4b8, MOST, 0x3f800000U}, /* the background's depth, a float up to 1.0 */
	{0x4bc, START, 0},
	{0x4c4, BGOBJ_SETS, 2},
	{0x4dc, EXACT, 0},
	{0xa5c, VA, 16},
	{0xa60, EXACT, 4}, /* the pixel event program's data size */
	{0xa64, EXACT, 1}, /* its temporaries, in groups of four */
};

/* Bits 1 and 2 load and store every tile, 15 and 19 the draw mask with the depth, 14 and 18 the depth,
 * 13 and 17 the stencil; 12 and 16 say that a plane is tiled. */
static const struct poulsback_reg_depth_word sgx545_depth = {
	.uses = {[POULSBACK_REG_DEPTH_LOAD] = 0x0000c002U,
		 [POULSBACK_REG_DEPTH_STORE] = 0x000c0004U,
		 [POULSBACK_REG_STENCIL_LOAD] = 0x00002000U,
		 [POULSBACK_REG_STENCIL_STORE] = 0x00020000U},
	.stencil_shift = 2,
	.given = 0x00100000U,
	.pitch_shift = 3,
	.pitch_mask = 0x1ff,
	.unit_shift = 5,
};

const struct poulsback_reg_table poulsback_registers_sgx545[POULSBACK_REG_PHASES] = {
	TABLE(sgx545_ta, &sgx545_depth), TABLE(sgx545_raster, &sgx545_depth)};

_Static_assert(sizeof(sgx535_ta) / sizeof(sgx535_ta[0]) == POULSBACK_REG_TA_SLOTS &&
		       sizeof(sgx535_raster) / sizeof(sgx535_raster[0]) ==
			       POULSBACK_REG_RASTER_SLOTS,
	       "the slot counts are those of the longest tables");
_Static_assert(POULSBACK_REG_TA_SLOTS <= 32 && POULSBACK_REG_RASTER_SLOTS <= 32,
	       "`seen` holds one bit per slot of a phase");
_Static_assert(sizeof(sgx545_ta) <= sizeof(sgx535_ta) &&
		       sizeof(sgx545_raster) <= sizeof(sgx535_raster),
	       "a job has room for the registers of every core");

static int value_allowed(const struct poulsback_reg_entry *e, const struct poulsback_reg_request *r)
{
	switch (e->rule) {
	case EXACT:
		return r->value == e->limit;
	case MOST:
		return r->value <= e->limit;
	case START:
		return r->value == (r->raster_only ? 0x200U : 0x300U);
	case TILES:
		return r->value == 0xf0000U || r->value == 0xf0100U || r->value == 0x100U;
	case ORDER:
		return r->raster_only && (r->value & ~e->limit) == 3;
	default:
		return !(r->value & ~e->limit);
	}
}

enum poulsback_reg_status poulsback_reg_resolve(const struct poulsback_reg_table *table,
						const struct poulsback_reg_request *r,
						poulsback_u32 *seen, poulsback_u32 *value)
{
	const struct poulsback_reg_entry *e = table->entries;
	poulsback_u64 start, end;
	poulsback_u32 slot = 0;
	while (slot < table->slots && e->offset != r->offset) {
		slot++;
		e++;
	}
	if (slot == table->slots)
		return POULSBACK_REG_UNKNOWN;
	if (*seen & (1U << slot))
		return POULSBACK_REG_DUPLICATE;
	switch (e->rule) {
	case PLAIN:
	case EXACT:
	case MOST:
	case START:
	case TILES:
	case ORDER:
		if (r->has_va)
			return POULSBACK_REG_UNEXPECTED_BO;
		if (!value_allowed(e, r))
			return POULSBACK_REG_BAD_VALUE;
		*value = r->value;
		break;
	case VA:
		if (!r->has_va)
			return POULSBACK_REG_NEEDS_BO;
		if (r->value || r->va >> 32 || (r->va & (e->limit - 1)))
			return POULSBACK_REG_BAD_ADDRESS;
		*value = (poulsback_u32)r->va;
		break;
	case VA_LOW28:
	case PLANE:
	case VA_HIGH:
		if (!r->has_va) {
			if (r->value)
				return POULSBACK_REG_NEEDS_BO;
			*value = 0;
			break;
		}
		if ((r->value & ~(e->rule == VA_HIGH ? 0 : e->limit)) || r->va >> 32 ||
		    (e->rule == PLANE && (r->value != e->limit || r->va & 15)))
			return POULSBACK_REG_BAD_ADDRESS;
		*value = ((poulsback_u32)r->va & (e->rule == VA_HIGH ? e->limit : 0x0fffffffU)) |
			 r->value;
		break;
	default: /* BGOBJ, BGOBJ_SETS */
		if (e->rule == BGOBJ ? r->value & ~BGOBJ_TSPDATASIZE
				     : r->value % BGOBJ_SET || r->value / BGOBJ_SET > e->limit)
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
		*value = r->value | (poulsback_u32)((r->va - POULSBACK_VM_3D_REQ_BASE) >> 4);
		break;
	}
	*seen |= 1U << slot;
	return POULSBACK_REG_OK;
}

poulsback_u32 poulsback_reg_complete(const struct poulsback_reg_table *table, poulsback_u32 seen)
{
	poulsback_u32 slot, left = ~seen & (~0U >> (32U - table->slots));
	for (slot = 0; left; slot++, left >>= 1)
		if ((left & 1U) && table->entries[slot].rule != ORDER)
			return 0;
	return 1;
}

/* The rows' length in pixels. */
static poulsback_u32 zls_pitch(const struct poulsback_reg_depth_word *depth, poulsback_u32 zlsctl)
{
	return ((zlsctl >> depth->pitch_shift & depth->pitch_mask) + 1U) << depth->unit_shift;
}

poulsback_u64 poulsback_reg_zls_bytes(const struct poulsback_reg_depth_word *depth,
				      poulsback_u32 zlsctl, poulsback_u32 width,
				      poulsback_u32 height)
{
	const poulsback_u64 pitch = zls_pitch(depth, zlsctl);
	const poulsback_u64 frame = ((poulsback_u64)width + 31U) & ~(poulsback_u64)31U;
	const poulsback_u64 rows = ((poulsback_u64)height + 31U) & ~(poulsback_u64)31U;
	const poulsback_u64 element = (zlsctl & depth->formats) == 0xa0000U ? 2U : 4U;
	return (pitch > frame ? pitch : frame) * element * rows;
}

poulsback_u32 poulsback_reg_planes(const struct poulsback_reg_depth_word *depth,
				   poulsback_u32 zlsctl, poulsback_u32 stencil_store,
				   poulsback_u32 width)
{
	const poulsback_u32 formats = (zlsctl & depth->formats) >> 16, store = formats >> 2;
	if ((formats & 3U) == 3U)
		return 0;
	/* Rows shorter than the frame lie over each other, and each part would load a stencil that is
	 * not stored from before the job again. */
	if (depth->given && (!(zlsctl & depth->given) || zls_pitch(depth, zlsctl) < width ||
			     ((zlsctl & depth->uses[POULSBACK_REG_STENCIL_LOAD]) &&
			      !(stencil_store & 0x80000000U))))
		return 0;
	/* F32Z (0) holds depth only: stencil is the separate plane the store base's ENABLE names. */
	return store == 1U   ? POULSBACK_REG_PLANE_DEPTH | POULSBACK_REG_PLANE_STENCIL
	       : store == 2U ? POULSBACK_REG_PLANE_DEPTH
	       : store == 0U
		       ? POULSBACK_REG_PLANE_DEPTH |
				 (stencil_store & 0x80000000U ? POULSBACK_REG_PLANE_STENCIL : 0)
		       : 0;
}
