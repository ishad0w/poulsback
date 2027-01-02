/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Fixed per-file SGX VA layout and page-table words (docs/internals/kernel/memory.md). Pure
 * functions. */
#ifndef POULSBACK_VM_LAYOUT_H
#define POULSBACK_VM_LAYOUT_H

#include "poulsback_types.h"

/* Same values as the POULSBACK_BO_CLASS_* UAPI constants; poulsback_bo.c compares them, and the
 * two size limits below, when it is built. */
enum poulsback_vm_class {
	POULSBACK_VM_GENERAL = 0,
	POULSBACK_VM_PDS,
	POULSBACK_VM_CODE,
	POULSBACK_VM_DEPTH,
	POULSBACK_VM_2D,
	POULSBACK_VM_PARAMETER,
	POULSBACK_VM_CLASSES
};

enum poulsback_vm_status {
	POULSBACK_VM_OK = 0,
	POULSBACK_VM_BAD_CLASS,
	POULSBACK_VM_BAD_SIZE,
	POULSBACK_VM_TOO_BIG,
	POULSBACK_VM_BAD_ADDRESS
};

#define POULSBACK_VM_PAGE 4096U
/* Every directory spans [START, end of the core's struct poulsback_vm_layout); below and above stay
 * unmapped. */
#define POULSBACK_VM_START 0x20000000ULL
/* PDS_EXEC_BASE: PDS pointers are offsets from the PDS class's start. */
#define POULSBACK_VM_PDS_EXEC_BASE 0x20000000U
/* The 3D request base (BIF 3D_REQ_BASE). ISP addresses relative to it, such as
 * BGOBJTAG's vertex pointer, reach [base, base + 256 MiB): the device range and
 * the PARAMETER class. */
#define POULSBACK_VM_3D_REQ_BASE 0x30000000U
/* Device ranges outside every class: the parameter buffer and kernel objects at the 3D request base
 * and the DPM tables, at the same VAs in the kernel directory and in every file's, and the scene
 * buffers in each file's, one 1 MiB slot per live scene. */
#define POULSBACK_VM_PARAM_VA POULSBACK_VM_3D_REQ_BASE
#define POULSBACK_VM_TABLE_VA 0x48000000U
/* The 4 MiB that only MSVDX's own directories map: the two RENDEC buffers, the shadow command
 * buffer and the job's codec state page. */
#define POULSBACK_VM_MSVDX_RENDEC_VA 0x4A000000U
#define POULSBACK_VM_MSVDX_RENDEC_A_VA POULSBACK_VM_MSVDX_RENDEC_VA
#define POULSBACK_VM_MSVDX_RENDEC_B_VA (POULSBACK_VM_MSVDX_RENDEC_VA + (2U << 20))
#define POULSBACK_VM_MSVDX_CMD_VA (POULSBACK_VM_MSVDX_RENDEC_B_VA + (512U << 10))
#define POULSBACK_VM_MSVDX_STATE_VA (POULSBACK_VM_MSVDX_CMD_VA + (512U << 10))
#define POULSBACK_VM_SCENE_VA 0x4C000000ULL
#define POULSBACK_VM_SCENE_END 0x50000000ULL
#define POULSBACK_VM_SCENE_SLOT (1ULL << 20)
/* Six 512 KiB code windows from CODE_VA, each covered by one vertex and
 * one pixel USE code bank (docs/internals/kernel/memory.md). */
#define POULSBACK_VM_CODE_VA 0x40000000U
#define POULSBACK_VM_CODE_WINDOWS 6U
#define POULSBACK_VM_CODE_BANK 0x80000U
/* An SGX545 instruction names a relative target with 18 bits, 1 MiB down from the first window. What
 * the code check misses must find nothing there that a client can write. */
#define POULSBACK_VM_CODE_BELOW (1U << 20)
/* The 2D request base (BIF TWOD_REQ_BASE) reaches [base, base + 256 MiB): the 2D class above its
 * first page, which is the file's 2D scratch page in every address space of a core with a 2D core.
 * After a job's last operation the 2D core touches the last page it wrote again when the next 2D job starts, under
 * that job's directory (HW-2D-004), so every job ends with a write here. */
#define POULSBACK_VM_TWOD_REQ_BASE 0xD0000000U
#define POULSBACK_VM_2D_SCRATCH_VA POULSBACK_VM_TWOD_REQ_BASE
#define POULSBACK_VM_PTE_VALID 1U
#define POULSBACK_VM_PTE_READ_ONLY 4U
#define POULSBACK_VM_PTE_SNOOPED 8U

/* What a core sets of the layout: the ranges of DEPTH and of 2D, the class of images, and the end of
 * the address space. The profile names it (struct poulsback_gpu). */
struct poulsback_vm_layout {
	struct poulsback_vm_range {
		poulsback_u64 start, end;
	} depth, images;
	poulsback_u64 end;
};
extern const struct poulsback_vm_layout poulsback_vm_sgx535, poulsback_vm_sgx545;

/* [start, end) of a class's range on this core. */
enum poulsback_vm_status poulsback_vm_core_range(const struct poulsback_vm_layout *core,
						 poulsback_u32 vm_class, poulsback_u64 *start,
						 poulsback_u64 *end);
/* The same with a 2D core. The other classes than DEPTH and 2D lie there on every core. */
enum poulsback_vm_status poulsback_vm_class_range(poulsback_u32 vm_class, poulsback_u64 *start,
						  poulsback_u64 *end);

/* Our own limit (the ZLS constraint is the 256 MiB window), which holds the largest draw-mask
 * scratch: 2048 x 2048 pixels at 5 bytes (F32Z, then stencil). */
#define POULSBACK_VM_DEPTH_MAX_BYTES (20U << 20)

/* Rounds a BO's size to pages, within the class limit, and gives the alignment that keeps a code BO
 * inside one 512 KiB bank. */
enum poulsback_vm_status poulsback_vm_check_bo(poulsback_u32 vm_class, poulsback_u64 size,
					       poulsback_u64 *rounded, poulsback_u64 *alignment);

/* SCANOUT BOs: GENERAL or 2D class (the 2D core reaches only the 2D range). */
#define POULSBACK_VM_SCANOUT_MAX_BYTES (16U << 20)
int poulsback_vm_scanout_ok(poulsback_u32 vm_class, poulsback_u64 size);

/* One LINEAR 32 bpp plane of a framebuffer over a SCANOUT BO of bo_size
 * bytes: nonzero size, pitch a multiple of 64 holding a row, all rows inside. */
int poulsback_vm_scanout_view_ok(poulsback_u32 width, poulsback_u32 height, poulsback_u32 pitch,
				 poulsback_u64 bo_size);

/* Whether [va, va + size) lies in the class range (and, for code, one bank). DEPTH and 2D are the
 * ranges with a 2D core: only the check of a 2D job may ask for them. */
int poulsback_vm_span_ok(poulsback_u32 vm_class, poulsback_u64 va, poulsback_u64 size);

/* The flags of every page we allocate for SGX, MSVDX or a display plane to reach: page-table words
 * and base registers hold 32 bits, and a 64-bit kernel keeps only this zone below 4 GiB. */
#define POULSBACK_VM_GFP (GFP_KERNEL | __GFP_DMA32)

/* PTE for a page at phys with BITS: SNOOPED for write-back CPU pages, READ_ONLY for shader code. */
enum poulsback_vm_status poulsback_vm_pte(poulsback_u64 phys, poulsback_u32 bits,
					  poulsback_u32 *word);

enum poulsback_vm_status poulsback_vm_pde(poulsback_u64 phys, poulsback_u32 *word);

static inline poulsback_u32 poulsback_vm_pde_index(poulsback_u64 va)
{
	return (poulsback_u32)(va >> 22) & 1023U;
}

static inline poulsback_u32 poulsback_vm_pte_index(poulsback_u64 va)
{
	return (poulsback_u32)(va >> 12) & 1023U;
}
#endif
