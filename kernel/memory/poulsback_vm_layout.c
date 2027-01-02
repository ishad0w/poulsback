// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_vm_layout.h"

/* An unmapped page follows every class, as every EMGD heap is its span less 0x1000, so a read or
 * write past a class's last BO faults in the BIF instead of reaching the next range: GENERAL, PDS,
 * DEPTH and 2D give up their last page (GUARD), PARAMETER the megabyte below the code (CODE_BELOW).
 * 2D ends the directory, but its addresses are 28-bit offsets from TWOD_REQ_BASE, so an overrun
 * could wrap onto the scratch page. CODE is followed by unmapped space, and a guard there would
 * keep a full-window code BO out of the last window. */
#define GUARD POULSBACK_VM_PAGE
#define DEPTH_RANGE 0x50000000ULL, 0x60000000ULL - GUARD
#define IMAGE_RANGE POULSBACK_VM_2D_SCRATCH_VA + POULSBACK_VM_PAGE, 0xE0000000ULL - GUARD
static const struct {
	poulsback_u64 start, end, max_bytes;
} classes[POULSBACK_VM_CLASSES] = {
	[POULSBACK_VM_GENERAL] = {0x60000000ULL, 0xD0000000ULL - GUARD, 64ULL << 20},
	[POULSBACK_VM_PDS] = {POULSBACK_VM_PDS_EXEC_BASE, POULSBACK_VM_3D_REQ_BASE - GUARD,
			      1ULL << 20},
	[POULSBACK_VM_CODE] = {POULSBACK_VM_CODE_VA,
			       POULSBACK_VM_CODE_VA +
				       POULSBACK_VM_CODE_WINDOWS * POULSBACK_VM_CODE_BANK,
			       POULSBACK_VM_CODE_BANK},
	[POULSBACK_VM_DEPTH] = {DEPTH_RANGE, POULSBACK_VM_DEPTH_MAX_BYTES},
	[POULSBACK_VM_2D] = {IMAGE_RANGE, 64ULL << 20},
	[POULSBACK_VM_PARAMETER] = {0x34000000ULL, POULSBACK_VM_CODE_VA - POULSBACK_VM_CODE_BELOW,
				    1ULL << 20},
};

/* The microkernel's own directory has its code from 0xE0000000 on. */
const struct poulsback_vm_layout poulsback_vm_sgx535 = {
	.depth = {DEPTH_RANGE},
	.images = {IMAGE_RANGE},
	.end = 0xE0000000ULL,
};

/* The texture unit may lose bits of an address: what it samples, depth buffers too, lies where the
 * upper ones are set. */
const struct poulsback_vm_layout poulsback_vm_sgx545 = {
	.depth = {0xF0000000ULL, 0x100000000ULL - GUARD},
	.images = {0xF0000000ULL, 0x100000000ULL - GUARD},
	.end = 0x100000000ULL,
};

enum poulsback_vm_status poulsback_vm_core_range(const struct poulsback_vm_layout *core,
						 poulsback_u32 vm_class, poulsback_u64 *start,
						 poulsback_u64 *end)
{
	const struct poulsback_vm_range *range;
	if (vm_class != POULSBACK_VM_DEPTH && vm_class != POULSBACK_VM_2D)
		return poulsback_vm_class_range(vm_class, start, end);
	range = vm_class == POULSBACK_VM_DEPTH ? &core->depth : &core->images;
	*start = range->start;
	*end = range->end;
	return POULSBACK_VM_OK;
}

enum poulsback_vm_status poulsback_vm_class_range(poulsback_u32 vm_class, poulsback_u64 *start,
						  poulsback_u64 *end)
{
	if (vm_class >= POULSBACK_VM_CLASSES)
		return POULSBACK_VM_BAD_CLASS;
	*start = classes[vm_class].start;
	*end = classes[vm_class].end;
	return POULSBACK_VM_OK;
}

enum poulsback_vm_status poulsback_vm_check_bo(poulsback_u32 vm_class, poulsback_u64 size,
					       poulsback_u64 *rounded, poulsback_u64 *alignment)
{
	poulsback_u64 pages, align = POULSBACK_VM_PAGE;
	if (vm_class >= POULSBACK_VM_CLASSES)
		return POULSBACK_VM_BAD_CLASS;
	if (!size)
		return POULSBACK_VM_BAD_SIZE;
	if (size > classes[vm_class].max_bytes)
		return POULSBACK_VM_TOO_BIG;
	pages = (size + POULSBACK_VM_PAGE - 1) / POULSBACK_VM_PAGE;
	if (vm_class == POULSBACK_VM_CODE)
		while (align < pages * POULSBACK_VM_PAGE)
			align <<= 1;
	*rounded = pages * POULSBACK_VM_PAGE;
	*alignment = align;
	return POULSBACK_VM_OK;
}

int poulsback_vm_scanout_ok(poulsback_u32 vm_class, poulsback_u64 size)
{
	return (vm_class == POULSBACK_VM_GENERAL || vm_class == POULSBACK_VM_2D) && size &&
	       size <= POULSBACK_VM_SCANOUT_MAX_BYTES;
}

int poulsback_vm_scanout_view_ok(poulsback_u32 width, poulsback_u32 height, poulsback_u32 pitch,
				 poulsback_u64 bo_size)
{
	return width && height && !(pitch % 64) && pitch >= (poulsback_u64)width * 4 &&
	       (poulsback_u64)pitch * height <= bo_size;
}

int poulsback_vm_span_ok(poulsback_u32 vm_class, poulsback_u64 va, poulsback_u64 size)
{
	if (vm_class >= POULSBACK_VM_CLASSES || !size || (va % POULSBACK_VM_PAGE) ||
	    va < classes[vm_class].start || va >= classes[vm_class].end ||
	    size > classes[vm_class].end - va)
		return 0;
	if (vm_class == POULSBACK_VM_CODE &&
	    va / POULSBACK_VM_CODE_BANK != (va + size - 1) / POULSBACK_VM_CODE_BANK)
		return 0;
	return 1;
}

enum poulsback_vm_status poulsback_vm_pte(poulsback_u64 phys, poulsback_u32 bits,
					  poulsback_u32 *word)
{
	if ((phys % POULSBACK_VM_PAGE) || phys >> 32)
		return POULSBACK_VM_BAD_ADDRESS;
	*word = (poulsback_u32)phys | POULSBACK_VM_PTE_VALID | bits;
	return POULSBACK_VM_OK;
}

enum poulsback_vm_status poulsback_vm_pde(poulsback_u64 phys, poulsback_u32 *word)
{
	if ((phys % POULSBACK_VM_PAGE) || phys >> 32)
		return POULSBACK_VM_BAD_ADDRESS;
	*word = (poulsback_u32)phys | POULSBACK_VM_PTE_VALID;
	return POULSBACK_VM_OK;
}
