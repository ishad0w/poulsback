/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_MK_LAYOUT_H
#define POULSBACK_MK_LAYOUT_H

/* The MK's 16 pages; the map is in docs/hardware/microkernel.md#memory-map. EDM (PTE bit 4, EDM
 * protect) keeps the data pages to the EDM requester, the MK's own tasks: the idle banks route
 * every requester to directory 15, which holds these PDEs. The vendor stack on rev 121 sets the
 * same bit on its MK control and ring buffers and leaves the code pages without it
 * (HW-ADDR-008). */

#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 poulsback_mk_u32;
typedef u64 poulsback_mk_u64;
#else
#include <stdint.h>
typedef uint32_t poulsback_mk_u32;
typedef uint64_t poulsback_mk_u64;
#endif

#define POULSBACK_MK_BUF_SLOTS 4U
#define POULSBACK_MK_BUF_MASK (POULSBACK_MK_BUF_SLOTS - 1U)
#define POULSBACK_MK_TWOD_PAGE_BASE 7U
#define POULSBACK_MK_ACT_PAGE_BASE (POULSBACK_MK_TWOD_PAGE_BASE + POULSBACK_MK_BUF_SLOTS)
#define POULSBACK_MK_USE2_PAGE (POULSBACK_MK_ACT_PAGE_BASE + POULSBACK_MK_BUF_SLOTS)
#define POULSBACK_MK_PAGES (POULSBACK_MK_USE2_PAGE + 1U)

#define POULSBACK_MK_USE_VA 0xe0000000U
#define POULSBACK_MK_PDS_VA 0xe0008000U
#define POULSBACK_MK_CTRL_VA 0xe0400000U
#define POULSBACK_MK_SCRATCH_VA 0xe0401000U
#define POULSBACK_MK_TWOD_BUF_VA 0xe0404000U
#define POULSBACK_MK_ACT_BUF_VA 0xe0408000U

#define POULSBACK_MK_PDS_PTE ((POULSBACK_MK_PDS_VA - POULSBACK_MK_USE_VA) >> 12)

#define POULSBACK_MK_PDE 1U
#define POULSBACK_MK_PTE_CODE 9U	   /* valid + snooped */
#define POULSBACK_MK_PTE_DATA (9U | 0x10U) /* valid + snooped + EDM protect */

static inline int poulsback_mk_phys_ok(const poulsback_mk_u64 phys[POULSBACK_MK_PAGES])
{
	unsigned int i, j;

	for (i = 0; i < POULSBACK_MK_PAGES; i++) {
		if (!phys[i] || (phys[i] & 4095ULL) || phys[i] >= (1ULL << 32))
			return 0;
		for (j = i + 1; j < POULSBACK_MK_PAGES; j++)
			if (phys[i] == phys[j])
				return 0;
	}
	return 1;
}

static inline int poulsback_mk_layout_init(poulsback_mk_u32 dir[1024],
					   poulsback_mk_u32 pt_code[1024],
					   poulsback_mk_u32 pt_data[1024],
					   const poulsback_mk_u64 phys[POULSBACK_MK_PAGES])
{
	unsigned int i;

	if (!poulsback_mk_phys_ok(phys))
		return -1;
	for (i = 0; i < 1024U; i++) {
		dir[i] = 0;
		pt_code[i] = 0;
		pt_data[i] = 0;
	}
	dir[0x380U] = (poulsback_mk_u32)phys[1] | POULSBACK_MK_PDE;
	dir[0x381U] = (poulsback_mk_u32)phys[2] | POULSBACK_MK_PDE;
	pt_code[0U] = (poulsback_mk_u32)phys[3] | POULSBACK_MK_PTE_CODE;
	pt_code[1U] = (poulsback_mk_u32)phys[POULSBACK_MK_USE2_PAGE] | POULSBACK_MK_PTE_CODE;
	pt_code[POULSBACK_MK_PDS_PTE] = (poulsback_mk_u32)phys[4] | POULSBACK_MK_PTE_CODE;
	pt_data[0U] = (poulsback_mk_u32)phys[5] | POULSBACK_MK_PTE_DATA;
	pt_data[1U] = (poulsback_mk_u32)phys[6] | POULSBACK_MK_PTE_DATA;
	for (i = 0; i < POULSBACK_MK_BUF_SLOTS; i++) {
		pt_data[4U + i] = (poulsback_mk_u32)phys[POULSBACK_MK_TWOD_PAGE_BASE + i] |
				  POULSBACK_MK_PTE_DATA;
		pt_data[8U + i] = (poulsback_mk_u32)phys[POULSBACK_MK_ACT_PAGE_BASE + i] |
				  POULSBACK_MK_PTE_DATA;
	}
	return 0;
}

#endif
