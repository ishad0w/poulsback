/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* A file's SGX address space: one page directory and a VA allocator
 * (docs/internals/kernel/memory.md, "Buffer objects and per-file address spaces"). */
#ifndef POULSBACK_VM_H
#define POULSBACK_VM_H

#include <drm/drm_mm.h>
#include <linux/types.h>

struct page;
struct poulsback_gpu;
struct poulsback_vm;

/* A space for this core: its layout and code windows and, with a 2D core, the scratch page. */
struct poulsback_vm *poulsback_vm_create(const struct poulsback_gpu *gpu);
/* References: the file's, put at close, and each job's and scene's. The VM goes with the last put,
 * when every mapping must be gone; a held VM (below) never goes. */
struct poulsback_vm *poulsback_vm_get(struct poulsback_vm *vm);
void poulsback_vm_put(struct poulsback_vm *vm);

/* Maps `count` pages at a new VA in the class range; snooped PTEs for write-back CPU pages. A
 * failure that leaves the node allocated is a HOLD: the caller keeps the pages and the node for
 * good, as after a false poulsback_vm_unmap. */
int poulsback_vm_map(struct poulsback_vm *vm, u32 vm_class, u64 alignment, struct page **pages,
		     u32 count, bool snooped, struct drm_mm_node *node);
/* False when the VM is held (its PTEs stay) or the invalidation after the clear failed (HOLD, the
 * PTEs are clear): the caller keeps the node and the pages for good. */
bool poulsback_vm_unmap(struct poulsback_vm *vm, struct drm_mm_node *node);
/* The engine's part of an unmap, called with vm's PTEs cleared and flushed, before their pages may
 * be freed: INVALDC when a job of vm is on the GPU or may be started there by the microkernel.
 * Non-zero when it failed and the engine stopped (HOLD). */
int poulsback_engine_vm_unmapped(struct poulsback_vm *vm);
/* The decoder's part: INVALDC when vm's job runs on MSVDX; any other space's translations go at the
 * next job's bind. Non-zero when it failed and the decoder entered HOLD. */
int poulsback_video_vm_unmapped(struct poulsback_vm *vm);
/* Maps a scene's pages, non-snooped, at the lowest free 1 MiB scene slot, a device range outside
 * every class; -ENOSPC when every slot is taken. A failure keeps the node as poulsback_vm_map's
 * does. */
int poulsback_vm_map_scene(struct poulsback_vm *vm, struct page **pages, u32 count,
			   struct drm_mm_node *node);

/* Writes fixed PDEs (device ranges outside every class) into the directory, unless the VM is
 * held. */
void poulsback_vm_link(struct poulsback_vm *vm, const u32 *index, const u32 *pde, u32 count);

/* The loss (HOLD, docs/internals/kernel/memory.md): the engine freezes the VM layer when it stops
 * on an unknown outcome, before any lost fence signals. Every VM that existed then is held: unmaps
 * and releases keep its PTEs, tables and pages, and its file creates no BO. */
void poulsback_vm_freeze(void);
bool poulsback_vm_frozen(void);
/* Holds one VM alone, in the same way: a decoder HOLD holds the spaces MSVDX's directory may name,
 * an SGX recovery those of the jobs that may have reached the GPU. */
void poulsback_vm_hold(struct poulsback_vm *vm);
bool poulsback_vm_held(const struct poulsback_vm *vm);
/* What held spaces kept; counts both kinds of hold. */
void poulsback_vm_kept(u32 *maps, u64 *bytes, u32 *spaces);

/* The space's own links of the parameter memory's free list, one word for each page of the pool, and
 * the PTEs that map them. WHOLE: every page is in LIST, its first page | its last << 16, with
 * PREVIOUS before the last; never while the list is loaded. The engine's, changed from its ordered
 * queue and the scheduler's worker. */
#define POULSBACK_VM_LINK_PAGES 8U
struct poulsback_vm_links {
	struct page *pages[POULSBACK_VM_LINK_PAGES];
	u32 ptes[POULSBACK_VM_LINK_PAGES];
	u32 list, previous;
	bool whole;
};
/* Before a job with a TA is queued: gives the space its links once; they go with it. -ENOMEM. */
int poulsback_vm_links_alloc(struct poulsback_vm *vm);
struct poulsback_vm_links *poulsback_vm_links(const struct poulsback_vm *vm);
/* For a BIF directory slot. */
u32 poulsback_vm_directory(const struct poulsback_vm *vm);
/* va's PDE and PTE in the CPU's page tables, not the BIF cache; IRQ-safe, serialized with table
 * changes. The caller holds a VM reference. */
void poulsback_vm_peek(struct poulsback_vm *vm, u64 va, u32 *pde, u32 *pte);
#endif
