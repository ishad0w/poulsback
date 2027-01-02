// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_vm.h"
#include "poulsback_gpu.h"
#include "poulsback_vm_layout.h"
#include "poulsback_errsite.h"
#include "poulsback_debug.h"

#include <asm/cacheflush.h>
#include <linux/atomic.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define VM_TABLES 1024U

/* The directory and page tables are lowmem pages written through their linear mapping and flushed
 * with clflush, since the BIF reads them without snooping. */
struct poulsback_vm {
	struct kref ref;
	struct mutex lock;
	/* Inner to lock and the engine IRQ lock; no allocation, flush or free under it.
	 * poulsback_vm_peek reads a table's PTE under it, so a table is unlinked under it before it
	 * is freed. */
	raw_spinlock_t table_lock;
	struct page *directory, *scratch;
	struct drm_mm_node scratch_node;
	struct page *tables[VM_TABLES];
	u16 used[VM_TABLES];
	struct drm_mm mm;
	/* Created before the freeze: a BIF slot may still name its directory. */
	bool reachable;
	/* Held alone (poulsback_vm_hold). */
	bool held_alone;
	struct poulsback_vm_links *links; /* set once */
	const struct poulsback_gpu *gpu;
};

/* The loss (poulsback_vm_freeze): set once, never cleared. One SGX per system. */
static bool vm_frozen;
/* Orders the HOLD decision against every PDE and PTE store of a space it may hold: no store follows
 * it. Innermost: under table_lock, the engine IRQ lock and the video IRQ lock. */
static DEFINE_RAW_SPINLOCK(vm_hold_lock);
/* What a HOLD kept: mappings and their pages, and whole address spaces. */
static atomic_t vm_kept_maps, vm_kept_pages, vm_kept_spaces;

void poulsback_vm_freeze(void)
{
	unsigned long flags;
	raw_spin_lock_irqsave(&vm_hold_lock, flags);
	smp_store_release(&vm_frozen, true);
	raw_spin_unlock_irqrestore(&vm_hold_lock, flags);
}

bool poulsback_vm_frozen(void)
{
	return smp_load_acquire(&vm_frozen);
}

void poulsback_vm_kept(u32 *maps, u64 *bytes, u32 *spaces)
{
	*maps = (u32)atomic_read(&vm_kept_maps);
	*bytes = (u64)(u32)atomic_read(&vm_kept_pages) << PAGE_SHIFT;
	*spaces = (u32)atomic_read(&vm_kept_spaces);
}

void poulsback_vm_hold(struct poulsback_vm *vm)
{
	unsigned long flags;
	raw_spin_lock_irqsave(&vm_hold_lock, flags);
	smp_store_release(&vm->held_alone, true);
	raw_spin_unlock_irqrestore(&vm_hold_lock, flags);
}

bool poulsback_vm_held(const struct poulsback_vm *vm)
{
	return (vm->reachable && poulsback_vm_frozen()) || smp_load_acquire(&vm->held_alone);
}

static u32 *table_words(struct page *page)
{
	return page_address(page);
}

/* Under table_lock. Takes vm_hold_lock in either case; the caller stores only on false, and then
 * calls vm_hold_unlock. */
static bool vm_hold_lock_held(struct poulsback_vm *vm, unsigned long *flags)
{
	raw_spin_lock_irqsave(&vm_hold_lock, *flags);
	return poulsback_vm_held(vm);
}

static void vm_hold_unlock(unsigned long flags)
{
	raw_spin_unlock_irqrestore(&vm_hold_lock, flags);
}

/* Stores WORDS (NULL: zeros) in one lock section, so that poulsback_vm_peek sees them together, and
 * flushes their lines. False when the space is held: nothing stored. */
static bool vm_store_run(struct poulsback_vm *vm, u32 *first, u32 count, const u32 *words)
{
	unsigned long flags, hold;
	bool held;
	u32 i;
	raw_spin_lock_irqsave(&vm->table_lock, flags);
	held = vm_hold_lock_held(vm, &hold);
	for (i = 0; !held && i < count; i++)
		first[i] = words ? words[i] : 0;
	vm_hold_unlock(hold);
	raw_spin_unlock_irqrestore(&vm->table_lock, flags);
	if (!held)
		clflush_cache_range(first, count * sizeof(*first));
	return !held;
}

static int vm_fill(struct poulsback_vm *vm, struct page **pages, u32 count, u32 bits,
		   struct drm_mm_node *node);
static int vm_clear(struct poulsback_vm *vm, u64 va, u32 count);

/* The file's 2D scratch page: only the 2D core writes it, and nothing reads it. */
static int vm_scratch(struct poulsback_vm *vm)
{
	int ret;
	vm->scratch = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	if (!vm->scratch)
		return -ENOMEM;
	clflush_cache_range(page_address(vm->scratch), PAGE_SIZE);
	vm->scratch_node.start = POULSBACK_VM_2D_SCRATCH_VA;
	vm->scratch_node.size = PAGE_SIZE;
	mutex_lock(&vm->lock);
	ret = drm_mm_reserve_node(&vm->mm, &vm->scratch_node);
	if (!ret)
		ret = vm_fill(vm, &vm->scratch, 1, 0, &vm->scratch_node);
	mutex_unlock(&vm->lock);
	return ret;
}

struct poulsback_vm *poulsback_vm_create(const struct poulsback_gpu *gpu)
{
	struct poulsback_vm *vm = kzalloc(sizeof(*vm), GFP_KERNEL);
	if (!vm)
		return NULL;
	vm->directory = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	if (!vm->directory) {
		kfree(vm);
		return NULL;
	}
	clflush_cache_range(table_words(vm->directory), PAGE_SIZE);
	/* After the freeze no job runs, so no BIF slot will ever name it. */
	vm->reachable = !poulsback_vm_frozen();
	vm->gpu = gpu;
	kref_init(&vm->ref);
	mutex_init(&vm->lock);
	raw_spin_lock_init(&vm->table_lock);
	drm_mm_init(&vm->mm, POULSBACK_VM_START, gpu->layout->end - POULSBACK_VM_START);
	if (gpu->twod && vm_scratch(vm)) {
		poulsback_vm_put(vm);
		return NULL;
	}
	return vm;
}

static void vm_links_free(struct poulsback_vm_links *l)
{
	u32 i;

	for (i = 0; l && i < POULSBACK_VM_LINK_PAGES; i++)
		if (l->pages[i])
			__free_page(l->pages[i]);
	kfree(l);
}

int poulsback_vm_links_alloc(struct poulsback_vm *vm)
{
	struct poulsback_vm_links *l;
	int ret = 0;
	u32 i;

	if (READ_ONCE(vm->links))
		return 0;
	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;
	for (i = 0; !ret && i < POULSBACK_VM_LINK_PAGES; i++) {
		l->pages[i] = alloc_page(POULSBACK_VM_GFP);
		if (!l->pages[i] || poulsback_vm_pte(page_to_phys(l->pages[i]), 0, &l->ptes[i]))
			ret = -ENOMEM;
	}
	/* another job of the space may have been first */
	if (ret || cmpxchg(&vm->links, NULL, l))
		vm_links_free(l);
	return ret;
}

struct poulsback_vm_links *poulsback_vm_links(const struct poulsback_vm *vm)
{
	return vm->links;
}

/* A held space keeps its directory, tables, links, scratch page and mappings. A space that still has a
 * mapping keeps its directory and tables under it. */
static void vm_release(struct kref *ref)
{
	struct poulsback_vm *vm = container_of(ref, struct poulsback_vm, ref);
	u32 i;
	if (poulsback_vm_held(vm)) {
		atomic_inc(&vm_kept_spaces);
		return;
	}
	if (drm_mm_node_allocated(&vm->scratch_node)) {
		(void)vm_clear(vm, vm->scratch_node.start, 1); /* no job holds it */
		drm_mm_remove_node(&vm->scratch_node);
	}
	if (vm->scratch)
		__free_page(vm->scratch);
	if (WARN_ON(!drm_mm_clean(&vm->mm))) {
		atomic_inc(&vm_kept_spaces);
		return;
	}
	for (i = 0; i < VM_TABLES; i++)
		if (vm->tables[i])
			__free_page(vm->tables[i]);
	vm_links_free(vm->links);
	drm_mm_takedown(&vm->mm);
	__free_page(vm->directory);
	mutex_destroy(&vm->lock);
	if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
		pr_debug("poulsback: %s vm=%px\n", __func__, vm);
	kfree(vm);
}

struct poulsback_vm *poulsback_vm_get(struct poulsback_vm *vm)
{
	kref_get(&vm->ref);
	return vm;
}

void poulsback_vm_put(struct poulsback_vm *vm)
{
	if (vm)
		kref_put(&vm->ref, vm_release);
}

/* A held space gets no link: a later 3D job fails when its scene is mapped. */
void poulsback_vm_link(struct poulsback_vm *vm, const u32 *index, const u32 *pde, u32 count)
{
	u32 *dir = table_words(vm->directory), i;
	mutex_lock(&vm->lock);
	for (i = 0; i < count; i++) {
		WARN_ON(vm->tables[index[i]]);
		if (!vm_store_run(vm, &dir[index[i]], 1, &pde[i]))
			break;
	}
	mutex_unlock(&vm->lock);
}

u32 poulsback_vm_directory(const struct poulsback_vm *vm)
{
	return (u32)page_to_phys(vm->directory);
}

void poulsback_vm_peek(struct poulsback_vm *vm, u64 va, u32 *pde, u32 *pte)
{
	u32 index = poulsback_vm_pde_index(va);
	struct page *table;
	unsigned long flags;
	raw_spin_lock_irqsave(&vm->table_lock, flags);
	table = vm->tables[index];
	*pde = table_words(vm->directory)[index];
	*pte = table ? table_words(table)[poulsback_vm_pte_index(va)] : 0;
	raw_spin_unlock_irqrestore(&vm->table_lock, flags);
}

/* The page table for va's 4 MiB, made on first use; NULL with *ERROR set (-EIO: the space is
 * held). */
static u32 *vm_table(struct poulsback_vm *vm, u64 va, int *error)
{
	u32 index = poulsback_vm_pde_index(va), *dir = table_words(vm->directory), pde;
	struct page *table = vm->tables[index];
	unsigned long flags, hold;
	bool held;
	if (table)
		return table_words(table);
	/* A linked device PDE is never replaced. */
	if (WARN_ON_ONCE(dir[index]))
		goto nomem;
	table = alloc_page(POULSBACK_VM_GFP | __GFP_ZERO);
	if (!table)
		goto nomem;
	if (poulsback_vm_pde(page_to_phys(table), &pde)) {
		__free_page(table);
		goto nomem;
	}
	clflush_cache_range(table_words(table), PAGE_SIZE);
	raw_spin_lock_irqsave(&vm->table_lock, flags);
	held = vm_hold_lock_held(vm, &hold);
	if (!held) {
		vm->tables[index] = table;
		dir[index] = pde;
	}
	vm_hold_unlock(hold);
	raw_spin_unlock_irqrestore(&vm->table_lock, flags);
	if (held) {
		__free_page(table); /* never published */
		*error = POULSBACK_ERRSITE(-EIO);
		return NULL;
	}
	clflush_cache_range(&dir[index], sizeof(dir[index]));
	return table_words(table);
nomem:
	*error = POULSBACK_ERRSITE(-ENOMEM);
	return NULL;
}

/* The invalidation after PTEs were cleared or a table unlinked, before what they named may be
 * freed. Non-zero: keep what the change covered. A loss during the clear skips the pulse, but its
 * freeze precedes the engine's IRQ lock release, so the check after the pulse sees it. */
static int vm_invalidate(struct poulsback_vm *vm)
{
	int ret = poulsback_engine_vm_unmapped(vm);
	if (!ret)
		ret = poulsback_video_vm_unmapped(vm);
	if (!ret && poulsback_vm_held(vm))
		ret = POULSBACK_ERRSITE(-EIO);
	return ret;
}

/* Unlinks a table that maps nothing; its page may be freed only after an invalidation. NULL in a
 * held space, where the GPU may still walk the table. */
static struct page *vm_unlink_table(struct poulsback_vm *vm, u32 index)
{
	u32 *dir = table_words(vm->directory);
	struct page *table = NULL;
	unsigned long flags, hold;
	if (!vm->tables[index] || vm->used[index])
		return NULL;
	raw_spin_lock_irqsave(&vm->table_lock, flags);
	if (!vm_hold_lock_held(vm, &hold)) {
		table = vm->tables[index];
		vm->tables[index] = NULL;
		dir[index] = 0;
	}
	vm_hold_unlock(hold);
	raw_spin_unlock_irqrestore(&vm->table_lock, flags);
	if (table)
		clflush_cache_range(&dir[index], sizeof(dir[index]));
	return table;
}

/* A failed invalidation (HOLD) keeps the unlinked tables allocated. */
static int vm_free_tables(struct poulsback_vm *vm, struct page **tables, u32 count)
{
	int ret = vm_invalidate(vm);
	while (!ret && count)
		__free_page(tables[--count]);
	return ret;
}

static int vm_drop_table(struct poulsback_vm *vm, u32 index, bool *dropped)
{
	struct page *table = vm_unlink_table(vm, index);
	if (!table)
		return 0;
	*dropped = true;
	return vm_free_tables(vm, &table, 1);
}

/* A run is at most a cache line of PTEs; one invalidation covers at most VM_GONE_BATCH tables. */
#define VM_RUN_WORDS 16U
#define VM_GONE_BATCH 16U

/* Clears `count` PTEs from va and frees the tables left empty. Non-zero when the space is held or
 * an invalidation failed (HOLD): the caller keeps the node and its pages. */
static int vm_clear(struct poulsback_vm *vm, u64 va, u32 count)
{
	u32 first = poulsback_vm_pde_index(va), last, index, run, dropped = 0;
	struct page *gone[VM_GONE_BATCH];
	bool batched = false;
	int ret;
	if (!count)
		return 0;
	last = poulsback_vm_pde_index(va + ((u64)(count - 1) << PAGE_SHIFT));
	for (; count; count -= run, va += (u64)run << PAGE_SHIFT) {
		index = poulsback_vm_pde_index(va);
		run = 1024U - poulsback_vm_pte_index(va);
		run = run < count ? run : count;
		if (WARN_ON(!vm->tables[index]))
			continue;
		/* Held: what it maps stays (HOLD). */
		if (!vm_store_run(vm, &table_words(vm->tables[index])[poulsback_vm_pte_index(va)],
				  run, NULL))
			return POULSBACK_ERRSITE(-EIO);
		vm->used[index] = (u16)(vm->used[index] - run);
	}
	for (index = first; index <= last; index++) {
		gone[dropped] = vm_unlink_table(vm, index);
		if (!gone[dropped] || ++dropped < VM_GONE_BATCH)
			continue;
		ret = vm_free_tables(vm, gone, dropped);
		if (ret)
			return ret;
		dropped = 0;
		batched = true;
	}
	return dropped || !batched ? vm_free_tables(vm, gone, dropped) : 0;
}

/* Writes the PTEs of a node just allocated, with the VM lock held. On failure the node is removed,
 * unless its clear failed: then it stays allocated (HOLD). */
static int vm_fill(struct poulsback_vm *vm, struct page **pages, u32 count, u32 bits,
		   struct drm_mm_node *node)
{
	bool dropped = false;
	u64 va;
	u32 i;
	int ret = 0;
	u32 words[VM_RUN_WORDS], run = 0, *at = NULL;
	for (i = 0, va = node->start; i < count; i++, va += PAGE_SIZE) {
		u32 *table, *pte;
		if (run && (!poulsback_vm_pte_index(va) || run == VM_RUN_WORDS)) {
			if (!vm_store_run(vm, at, run, words)) {
				ret = POULSBACK_ERRSITE(-EIO);
				break;
			}
			run = 0;
		}
		table = vm_table(vm, va, &ret);
		if (!table)
			break;
		pte = &table[poulsback_vm_pte_index(va)];
		/* A fresh node covers clear PTEs: a held one keeps its node. */
		if (POULSBACK_SELFCHECK && WARN_ON_ONCE(*pte)) {
			ret = POULSBACK_ERRSITE(-EBUSY);
			break;
		}
		if (poulsback_vm_pte(page_to_phys(pages[i]), bits, &words[run])) {
			ret = POULSBACK_ERRSITE(-EFAULT);
			break;
		}
		if (!run)
			at = pte;
		run++;
		vm->used[poulsback_vm_pde_index(va)]++;
	}
	if (!ret && run && !vm_store_run(vm, at, run, words))
		ret = POULSBACK_ERRSITE(-EIO);
	if (!ret)
		return 0;
	/* The map's own error is the one returned. The failed page's table may be new and empty. */
	if (vm_clear(vm, node->start, i))
		return ret;
	(void)vm_drop_table(vm, poulsback_vm_pde_index(va), &dropped);
	drm_mm_remove_node(node);
	return ret;
}

static int vm_map_range(struct poulsback_vm *vm, u64 alignment, u64 start, u64 end,
			enum drm_mm_insert_mode mode, struct page **pages, u32 count, u32 bits,
			struct drm_mm_node *node)
{
	int ret;
	mutex_lock(&vm->lock);
	ret = drm_mm_insert_node_in_range(&vm->mm, node, (u64)count << PAGE_SHIFT, alignment, 0,
					  start, end, mode);
	if (!ret)
		ret = vm_fill(vm, pages, count, bits, node);
	mutex_unlock(&vm->lock);
	return ret;
}

int poulsback_vm_map(struct poulsback_vm *vm, u32 vm_class, u64 alignment, struct page **pages,
		     u32 count, bool snooped, struct drm_mm_node *node)
{
	const u32 bits = (snooped ? POULSBACK_VM_PTE_SNOOPED : 0) |
			 (vm_class == POULSBACK_VM_CODE ? POULSBACK_VM_PTE_READ_ONLY : 0);
	u64 start, end;
	if (poulsback_vm_core_range(vm->gpu->layout, vm_class, &start, &end) || !count)
		return POULSBACK_ERRSITE(-EINVAL);
	if (vm_class == POULSBACK_VM_CODE)
		end = start + (u64)vm->gpu->code_banks.windows * POULSBACK_VM_CODE_BANK;
	return vm_map_range(vm, alignment, start, end, DRM_MM_INSERT_BEST, pages, count, bits,
			    node);
}

int poulsback_vm_map_scene(struct poulsback_vm *vm, struct page **pages, u32 count,
			   struct drm_mm_node *node)
{
	/* the slot's last page stays unmapped, as each class's (vm_layout.c GUARD) */
	if ((u64)count * PAGE_SIZE > POULSBACK_VM_SCENE_SLOT - PAGE_SIZE)
		return POULSBACK_ERRSITE(-EINVAL);
	return vm_map_range(vm, POULSBACK_VM_SCENE_SLOT, POULSBACK_VM_SCENE_VA,
			    POULSBACK_VM_SCENE_END, DRM_MM_INSERT_LOW, pages, count, 0, node);
}

bool poulsback_vm_unmap(struct poulsback_vm *vm, struct drm_mm_node *node)
{
	u32 count = (u32)(node->size >> PAGE_SHIFT);
	bool held;
	mutex_lock(&vm->lock);
	held = poulsback_vm_held(vm) || vm_clear(vm, node->start, count);
	if (held) {
		atomic_inc(&vm_kept_maps);
		atomic_add(count, &vm_kept_pages);
	} else {
		drm_mm_remove_node(node);
	}
	mutex_unlock(&vm->lock);
	return !held;
}
