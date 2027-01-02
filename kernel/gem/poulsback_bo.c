// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_bo.h"
#include "poulsback_bo_use.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_compat.h"
#include "poulsback_errsite.h"
#include "poulsback_debug.h"
#include "poulsback_file.h"
#include "poulsback_gpu.h"
#include "poulsback_code_check.h"
#include "poulsback_colour.h"
#include "poulsback_wcpool.h"
#include "poulsback_vm.h"
#include "poulsback_vm_layout.h"

#include <linux/atomic.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/highmem.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/drm_prime.h>
#include <drm/drm_vma_manager.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

/* The backing of BOs and scenes together: 320 MiB, at most a third of the RAM (bo_budget), since
 * the pages stay pinned. */
#define BO_TOTAL_BYTES (320ULL << 20)
/* Room for a front buffer and its replacement within the same budget. */
#define BO_DISPLAY_BYTES (2ULL * POULSBACK_VM_SCANOUT_MAX_BYTES)

#define BO_ACCOUNT_SCENE POULSBACK_VM_CLASSES

/* How long a charge over the budget waits for released jobs: the engine's job timeout, by which a
 * hung job is lost unless others started behind it (docs/internals/kernel/execution.md,
 * "Deciding the loss"). */
#define BO_RECLAIM_MS 2000U

static DEFINE_MUTEX(bo_account_lock);
static u64 bo_total_bytes, bo_peak_bytes, bo_account_bytes[BO_ACCOUNT_SCENE + 1];
static u32 bo_account_charges[BO_ACCOUNT_SCENE + 1];
static u64 bo_display_bytes;
static u32 bo_reclaim_waits, bo_reclaim_fits, bo_refusals;
/* BO_CODE_WRITE with the metrics category: whole successful calls */
static u32 bo_code_calls;
static u64 bo_code_bytes, bo_code_ns;
/* Under bo_account_lock: the BOs with pages of their own, the 2D views, the bytes of scenes only
 * jobs hold, and the count of uncharges, which wake a waiting charge. */
static LIST_HEAD(bo_list);
static LIST_HEAD(bo_view_list);
static u64 bo_scene_job_bytes;
static u32 bo_uncharges;
static DECLARE_WAIT_QUEUE_HEAD(bo_released);
/* Woken when any BO's last display pin goes; each waiter checks its own BO. */
static DECLARE_WAIT_QUEUE_HEAD(bo_display_idle);

static int bo_charge(u64 bytes, u32 account, bool wait, bool display);
static void bo_uncharge_locked(u64 bytes, u32 account, bool display);
static void bo_uncharge(u64 bytes, u32 account, bool display);

int poulsback_bo_charge(u64 bytes)
{
	return bo_charge(bytes, BO_ACCOUNT_SCENE, true, false);
}

void poulsback_bo_uncharge(u64 bytes)
{
	bo_uncharge(bytes, BO_ACCOUNT_SCENE, false);
}

void poulsback_bo_scene_jobs_only(u64 bytes, bool only)
{
	mutex_lock(&bo_account_lock);
	if (only)
		bo_scene_job_bytes += bytes;
	else
		bo_scene_job_bytes -= bytes;
	mutex_unlock(&bo_account_lock);
}

/* Pages stay pinned for the BO's life. LOCK guards the mappings, one per address space, the pins
 * and the view. */
struct poulsback_bo {
	struct drm_gem_object base;
	struct page **pages;
	u32 count, flags, vm_class, display_pins;
	u64 alignment;
	struct mutex lock;
	struct list_head mappings;
	/* Unreleased jobs with a reference, without those retained for good. */
	atomic_t jobs;
	/* A mapping of it is kept for good (HOLD). */
	bool kept;
	/* A job an SGX recovery retained references it for good. */
	bool retained;
	/* The create's WB restore failed: pages, charge and module reference stay held (HOLD). */
	bool pages_held;
	bool display_budget;
	/* A 2D view's parent, on which it holds a reference: it uses the parent's pages and
	 * reservation. */
	struct poulsback_bo *parent;
	/* A parent's one live view. */
	struct poulsback_bo *view;
	/* In bo_list, or a view's in bo_view_list. */
	struct list_head link;
	struct rcu_head rcu;
};

struct bo_mapping {
	struct list_head link;
	struct poulsback_vm *vm;
	struct drm_mm_node node;
	/* Once kept (HOLD), the mapping holds a reference on the BO. */
	struct poulsback_bo_use use;
};

static const struct drm_gem_object_funcs bo_funcs;
static void bo_unmap(struct poulsback_bo *bo, struct bo_mapping *m);

static struct poulsback_bo *to_bo(struct drm_gem_object *obj)
{
	return obj && obj->funcs == &bo_funcs ? container_of(obj, struct poulsback_bo, base) : NULL;
}

/* With a reference. NULL also for gma500's own object behind the handle. */
static struct poulsback_bo *bo_lookup(struct drm_file *file, u32 handle)
{
	struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
	struct poulsback_bo *bo = to_bo(obj);
	if (!bo && obj)
		drm_gem_object_put(obj);
	return bo;
}

bool poulsback_bo_is_object(const struct drm_gem_object *obj)
{
	return obj && obj->funcs == &bo_funcs;
}

bool poulsback_bo_is_scanout(const struct drm_gem_object *obj)
{
	return poulsback_bo_is_object(obj) &&
	       (container_of(obj, struct poulsback_bo, base)->flags & POULSBACK_BO_SCANOUT);
}

bool poulsback_bo_is_display_source(const struct drm_gem_object *obj)
{
	const struct poulsback_bo *bo =
		poulsback_bo_is_object(obj) ? container_of(obj, struct poulsback_bo, base) : NULL;
	return bo && bo->pages && (bo->flags & POULSBACK_BO_CPU_WC) && !bo->parent &&
	       bo->vm_class != POULSBACK_VM_CODE;
}

int poulsback_bo_display_pin(struct drm_gem_object *obj, struct page ***pages, u32 *count)
{
	struct poulsback_bo *bo = poulsback_bo_is_display_source(obj) ? to_bo(obj) : NULL;
	int ret = 0;
	if (!bo)
		return POULSBACK_ERRSITE(-EINVAL);
	mutex_lock(&bo->lock);
	if (bo->display_pins == U32_MAX)
		ret = POULSBACK_ERRSITE(-EOVERFLOW);
	else
		WRITE_ONCE(bo->display_pins, bo->display_pins + 1);
	mutex_unlock(&bo->lock);
	if (ret)
		return ret;
	drm_gem_object_get(obj);
	*pages = bo->pages;
	*count = bo->count;
	return 0;
}

void poulsback_bo_display_unpin(struct drm_gem_object *obj)
{
	struct poulsback_bo *bo = to_bo(obj);
	bool idle;
	mutex_lock(&bo->lock);
	if (!WARN_ON(!bo->display_pins))
		WRITE_ONCE(bo->display_pins, bo->display_pins - 1);
	idle = !bo->display_pins;
	mutex_unlock(&bo->lock);
	if (idle)
		wake_up_all(&bo_display_idle);
	drm_gem_object_put(obj);
}

/* Takes no modeset lock: a wedged pipe or a held unit costs the caller only its timeout. */
int poulsback_bo_display_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_bo_display_wait *args = data;
	s64 timeout = args->timeout_ns;
	struct poulsback_bo *bo;
	u64 start;
	long left;
	int ret = 0;
	if (args->abi != POULSBACK_BO_ABI ||
	    !poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	bo = bo_lookup(file, args->handle);
	if (!bo)
		return POULSBACK_REFUSE(-ENOENT);
	if (!READ_ONCE(bo->display_pins))
		goto put;
	if (!timeout) {
		ret = -ETIMEDOUT;
		goto put;
	}
	start = ktime_get_ns();
	/* One jiffy more: the wait never ends before the limit. */
	left = timeout < 0 ? MAX_SCHEDULE_TIMEOUT
			   : (long)min_t(u64, nsecs_to_jiffies64(timeout) + 1,
					 MAX_SCHEDULE_TIMEOUT - 1);
	left = wait_event_interruptible_timeout(bo_display_idle, !READ_ONCE(bo->display_pins),
						left);
	ret = left > 0 ? 0 : left ? (int)left : -ETIMEDOUT;
	if (timeout > 0 && ret == -ETIMEDOUT)
		args->timeout_ns = 0;
	else if (timeout > 0)
		args->timeout_ns = max_t(s64, timeout - (s64)(ktime_get_ns() - start), 0);
put:
	drm_gem_object_put(&bo->base);
	return ret;
}

static struct bo_mapping *bo_mapping(struct poulsback_bo *bo, struct poulsback_vm *vm)
{
	struct bo_mapping *m;
	list_for_each_entry(m, &bo->mappings, link) if (m->vm == vm) return m;
	return NULL;
}

static int bo_open(struct drm_gem_object *obj, struct drm_file *file)
{
	struct poulsback_bo *bo = to_bo(obj);
	struct poulsback_vm *vm = poulsback_file_vm(file);
	struct bo_mapping *m;
	int ret = 0;
	if (!vm)
		return POULSBACK_ERRSITE(-ENODEV);
	mutex_lock(&bo->lock);
	/* A held address space takes no handle: a mapping kept in it may have cleared PTEs. Under
	 * the lock, since a racing last close holds the space before it keeps this BO's mapping. */
	if (poulsback_vm_held(vm)) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto unlock;
	}
	m = bo_mapping(bo, vm);
	if (m) {
		m->use.handles++;
		goto unlock;
	}
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m) {
		ret = -ENOMEM;
		goto unlock;
	}
	ret = poulsback_vm_map(vm, bo->vm_class, bo->alignment, bo->pages, bo->count,
			       !(bo->flags & POULSBACK_BO_CPU_WC), &m->node);
	if (ret && drm_mm_node_allocated(&m->node)) {
		/* The failed map could not be undone: kept (HOLD), as after a failed unmap. */
		m->vm = vm;
		list_add(&m->link, &bo->mappings);
		bo_unmap(bo, m);
		goto unlock;
	}
	if (ret) {
		kfree(m);
		goto unlock;
	}
	m->vm = vm;
	m->use.handles = 1;
	list_add(&m->link, &bo->mappings);
unlock:
	mutex_unlock(&bo->lock);
	return ret;
}

/* For a mapping without holders. A failed unmap keeps it for good (HOLD). Nothing waits for the
 * GPU: this file's jobs hold the mapping until their release, and other files' jobs use their
 * own. */
static void bo_unmap(struct poulsback_bo *bo, struct bo_mapping *m)
{
	if (poulsback_vm_unmap(m->vm, &m->node)) {
		list_del(&m->link);
		kfree(m);
	} else {
		m->use.kept = 1;
		WRITE_ONCE(bo->kept, true);
		drm_gem_object_get(&bo->base);
	}
}

static void bo_close(struct drm_gem_object *obj, struct drm_file *file)
{
	struct poulsback_bo *bo = to_bo(obj);
	struct bo_mapping *m;
	mutex_lock(&bo->lock);
	m = bo_mapping(bo, poulsback_file_vm(file));
	if (!WARN_ON(!m) && poulsback_bo_use_close(&m->use))
		bo_unmap(bo, m);
	mutex_unlock(&bo->lock);
}

#define BO_FAULT_AROUND 16UL

static vm_fault_t bo_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct poulsback_bo *bo = to_bo(vma->vm_private_data);
	unsigned long index, i;
	vm_fault_t ret;
	if (!bo)
		return VM_FAULT_SIGBUS;
	/* GEM maps and dma-buf maps both carry the fake offset in vm_pgoff (drm_gem_prime_mmap). */
	index = vmf->pgoff - drm_vma_node_start(&bo->base.vma_node);
	if (index >= bo->count)
		return VM_FAULT_SIGBUS;
	ret = vmf_insert_pfn(vma, vmf->address, page_to_pfn(bo->pages[index]));
	/* The pages are pinned: map up to 15 more now; a neighbour that fails is left to its own
	 * fault. */
	for (i = 1; ret == VM_FAULT_NOPAGE && i < BO_FAULT_AROUND && index + i < bo->count &&
		    vmf->address + i * PAGE_SIZE < vma->vm_end;
	     i++)
		if (vmf_insert_pfn(vma, vmf->address + i * PAGE_SIZE,
				   page_to_pfn(bo->pages[index + i])) != VM_FAULT_NOPAGE)
			break;
	return ret;
}

static const struct vm_operations_struct bo_vm_ops = {
	.fault = bo_fault,
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static int bo_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct poulsback_bo *bo = to_bo(obj);
	/* vmf_insert_pfn cannot serve a copy-on-write mapping; a view is mapped through its
	 * parent; shader code is written by BO_CODE_WRITE only. */
	if (vma_is_cow_mapping(vma) || bo->parent || bo->vm_class == POULSBACK_VM_CODE)
		return POULSBACK_REFUSE(-EINVAL);
	vm_flags_set(vma, VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	if (bo->flags & POULSBACK_BO_CPU_WC)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	vma->vm_ops = &bo_vm_ops;
	return 0;
}

/* psb_exit's rcu_barrier() waits for this callback before the module text goes. */
static void bo_free_rcu(struct rcu_head *rcu)
{
	struct poulsback_bo *bo = container_of(rcu, struct poulsback_bo, rcu);

	kfree(bo);
	module_put(THIS_MODULE);
}

static void bo_init_listed(struct poulsback_bo *bo, struct list_head *list)
{
	mutex_init(&bo->lock);
	INIT_LIST_HEAD(&bo->mappings);
	mutex_lock(&bo_account_lock);
	list_add(&bo->link, list);
	mutex_unlock(&bo_account_lock);
}

static void bo_free_view(struct poulsback_bo *bo)
{
	struct poulsback_bo *parent = bo->parent;

	drm_gem_object_release(&bo->base);
	mutex_lock(&bo_account_lock);
	list_del(&bo->link);
	mutex_unlock(&bo_account_lock);
	mutex_lock(&parent->lock);
	if (parent->view == bo)
		parent->view = NULL;
	mutex_unlock(&parent->lock);
	mutex_destroy(&bo->lock);
	call_rcu(&bo->rcu, bo_free_rcu);
	drm_gem_object_put(&parent->base);
}

static void bo_free(struct drm_gem_object *obj)
{
	struct poulsback_bo *bo = to_bo(obj);
	int ret = bo->pages_held ? -EIO : 0;

	WARN_ON(!list_empty(&bo->mappings));
	if (bo->parent) {
		bo_free_view(bo);
		return;
	}
	if (bo->pages) {
		/* Pages whose WB restore failed never return to the allocator: they stay held with
		 * the BO's charge and module reference (HOLD). */
		if (bo->flags & POULSBACK_BO_CPU_WC)
			ret = poulsback_wcpool_free((bo->flags & POULSBACK_BO_SCANOUT)
							    ? POULSBACK_COLOUR_DISPLAY
							    : POULSBACK_COLOUR_GPU,
						    bo->pages, bo->count);
		else
			poulsback_colour_free_pages(bo->pages, bo->count);
		if (ret)
			drm_err(obj->dev, "poulsback: BO pages held, set_pages_array_wb %d\n",
				POULSBACK_ERRSITE(ret));
	}
	drm_gem_object_release(obj);
	mutex_lock(&bo_account_lock);
	list_del(&bo->link);
	if (!ret)
		bo_uncharge_locked(obj->size, bo->vm_class, bo->display_budget);
	if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
		pr_debug("poulsback: %s obj=%px size=%llu total=%llu "
			 "wb_error=%d mappings_empty=%u\n",
			 __func__, obj, (unsigned long long)obj->size, bo_total_bytes, ret,
			 (u32)list_empty(&bo->mappings));
	mutex_unlock(&bo_account_lock);
	mutex_destroy(&bo->lock);
	if (ret)
		kfree(bo);
	else
		call_rcu(&bo->rcu, bo_free_rcu);
}

/* Own ops, so that poulsback_prime_import recognises them. */
static const struct dma_buf_ops bo_dmabuf_ops = {
	.attach = drm_gem_map_attach,
	.detach = drm_gem_map_detach,
	.map_dma_buf = drm_gem_map_dma_buf,
	.unmap_dma_buf = drm_gem_unmap_dma_buf,
	.release = drm_gem_dmabuf_release,
	.mmap = drm_gem_dmabuf_mmap,
	.vmap = drm_gem_dmabuf_vmap,
	.vunmap = drm_gem_dmabuf_vunmap,
};

/* gma500's dumb objects export too: wlroots' dumb allocator hands each buffer to its DRM backend's
 * file as a dma-buf. Their pages exist only while pinned, so no device attaches. */
static int legacy_attach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
	return POULSBACK_REFUSE(-EOPNOTSUPP);
}

static const struct dma_buf_ops legacy_dmabuf_ops = {
	.attach = legacy_attach,
	.map_dma_buf = drm_gem_map_dma_buf,
	.unmap_dma_buf = drm_gem_unmap_dma_buf,
	.release = drm_gem_dmabuf_release,
	.mmap = drm_gem_dmabuf_mmap,
};

static struct dma_buf *export_with(struct drm_gem_object *obj, int flags,
				   const struct dma_buf_ops *ops)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	info.ops = ops;
	info.size = obj->size;
	info.flags = flags;
	info.priv = obj;
	info.resv = obj->resv;
	return drm_gem_dmabuf_export(obj->dev, &info);
}

static struct dma_buf *bo_export(struct drm_gem_object *obj, int flags)
{
	if (to_bo(obj)->parent || to_bo(obj)->vm_class == POULSBACK_VM_CODE)
		return ERR_PTR(POULSBACK_REFUSE(-EOPNOTSUPP));
	return export_with(obj, flags, &bo_dmabuf_ops);
}

/* psb_gem_fault counts a map's pages from the object's fake offset, so it exists before the first
 * dma-buf map: a later MAP_DUMB would move it under that map. */
struct dma_buf *poulsback_prime_export_legacy(struct drm_gem_object *obj, int flags)
{
	int ret = drm_gem_create_mmap_offset(obj);
	if (ret)
		return ERR_PTR(ret);
	return export_with(obj, flags, &legacy_dmabuf_ops);
}

static struct sg_table *bo_get_sg_table(struct drm_gem_object *obj)
{
	struct poulsback_bo *bo = to_bo(obj);
	return drm_prime_pages_to_sg(obj->dev, bo->pages, bo->count);
}

static const struct drm_gem_object_funcs bo_funcs = {
	.free = bo_free,
	.open = bo_open,
	.close = bo_close,
	.export = bo_export,
	.get_sg_table = bo_get_sg_table,
	.mmap = bo_mmap,
	.vm_ops = &bo_vm_ops,
};

static bool own_dmabuf(struct drm_device *dev, struct dma_buf *buf)
{
	return (buf->ops == &bo_dmabuf_ops || buf->ops == &legacy_dmabuf_ops) &&
	       ((struct drm_gem_object *)buf->priv)->dev == dev;
}

struct drm_gem_object *poulsback_prime_import(struct drm_device *dev, struct dma_buf *buf)
{
	struct drm_gem_object *obj = buf->priv;
	if (!own_dmabuf(dev, buf))
		return ERR_PTR(POULSBACK_REFUSE(-EOPNOTSUPP));
	drm_gem_object_get(obj);
	return obj;
}

static int bo_fill(struct poulsback_bo *bo, struct drm_file *file, u64 *gpu_va, u64 *mmap_offset)
{
	struct bo_mapping *m;
	mutex_lock(&bo->lock);
	m = bo_mapping(bo, poulsback_file_vm(file));
	*gpu_va = m ? m->node.start : 0;
	mutex_unlock(&bo->lock);
	*mmap_offset = drm_vma_node_offset_addr(&bo->base.vma_node);
	return m ? 0 : POULSBACK_ERRSITE(-ENOENT);
}

/* BO_CREATE with POULSBACK_BO_VIEW_2D (docs/internals/kernel/memory.md, 2D views): the 2D core
 * addresses only the 2D class (TWOD_REQ_BASE plus 256 MiB), so a write-combined GENERAL BO (a
 * decoded video surface) gets a second object of the 2D class over the same pages, as the vendor's
 * services map an existing allocation into another heap of the same context. One view per parent
 * bounds the page tables views can cost. */
static int bo_create_view(struct drm_device *dev, struct poulsback_bo_create *args,
			  struct drm_file *file)
{
	struct poulsback_vm *vm = poulsback_file_vm(file);
	struct poulsback_bo *parent, *bo;
	u64 size, alignment;
	u32 handle;
	int ret, idx;
	if ((args->flags & ~(POULSBACK_BO_VIEW_2D | POULSBACK_BO_NO_WAIT)) ||
	    args->bo_class != POULSBACK_BO_CLASS_2D || args->handle || args->gpu_va ||
	    args->mmap_offset ||
	    !poulsback_reserved_clear(&args->reserved[1], ARRAY_SIZE(args->reserved) - 1))
		return POULSBACK_REFUSE(-EINVAL);
	if (poulsback_vm_check_bo(args->bo_class, args->size, &size, &alignment) != POULSBACK_VM_OK)
		return POULSBACK_REFUSE(-EINVAL);
	parent = bo_lookup(file, args->parent);
	if (!parent)
		return POULSBACK_REFUSE(-ENOENT);
	if (parent->parent || parent->vm_class != POULSBACK_VM_GENERAL ||
	    !(parent->flags & POULSBACK_BO_CPU_WC) || !parent->pages ||
	    args->size != parent->base.size) {
		ret = POULSBACK_REFUSE(-EINVAL);
		goto put_parent;
	}
	if (!drm_dev_enter(dev, &idx)) {
		ret = POULSBACK_ERRSITE(-ENODEV);
		goto put_parent;
	}
	if (vm && poulsback_vm_held(vm)) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto exit;
	}
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo) {
		ret = -ENOMEM;
		goto exit;
	}
	if (!try_module_get(THIS_MODULE)) {
		kfree(bo);
		ret = POULSBACK_ERRSITE(-ENODEV);
		goto exit;
	}
	mutex_lock(&parent->lock);
	ret = parent->view ? POULSBACK_REFUSE(-EBUSY) : 0;
	if (!ret)
		parent->view = bo;
	mutex_unlock(&parent->lock);
	if (ret) {
		kfree(bo);
		module_put(THIS_MODULE);
		goto exit;
	}
	bo->base.funcs = &bo_funcs;
	bo->parent = parent; /* the lookup's reference, dropped by bo_free_view */
	bo->pages = parent->pages;
	bo->count = parent->count;
	bo->flags = POULSBACK_BO_CPU_WC | POULSBACK_BO_VIEW_2D;
	bo->vm_class = POULSBACK_VM_2D;
	bo->alignment = alignment;
	bo_init_listed(bo, &bo_view_list);
	drm_gem_private_object_init(dev, &bo->base, parent->base.size);
	bo->base.resv = parent->base.resv;
	ret = drm_gem_handle_create(file, &bo->base, &handle);
	if (!ret)
		ret = bo_fill(bo, file, &args->gpu_va, &args->mmap_offset);
	if (!ret) {
		args->handle = handle;
		args->mmap_offset = 0;
	}
	/* On failure this was the last reference: bo_free_view undoes it all. */
	drm_gem_object_put(&bo->base);
	drm_dev_exit(idx);
	return ret;
exit:
	drm_dev_exit(idx);
put_parent:
	drm_gem_object_put(&parent->base);
	return ret;
}

int poulsback_bo_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_bo_create *args = data;
	struct poulsback_vm *vm = poulsback_file_vm(file);
	struct poulsback_bo *bo;
	u64 size, alignment;
	bool display;
	u32 handle;
	int ret, idx;
	BUILD_BUG_ON(POULSBACK_BO_DEPTH_MAX_BYTES != POULSBACK_VM_DEPTH_MAX_BYTES ||
		     POULSBACK_BO_SCANOUT_MAX_BYTES != POULSBACK_VM_SCANOUT_MAX_BYTES);
	BUILD_BUG_ON(POULSBACK_BO_CLASS_GENERAL != POULSBACK_VM_GENERAL ||
		     POULSBACK_BO_CLASS_PDS != POULSBACK_VM_PDS ||
		     POULSBACK_BO_CLASS_CODE != POULSBACK_VM_CODE ||
		     POULSBACK_BO_CLASS_DEPTH != POULSBACK_VM_DEPTH ||
		     POULSBACK_BO_CLASS_2D != POULSBACK_VM_2D ||
		     POULSBACK_BO_CLASS_PARAMETER != POULSBACK_VM_PARAMETER);
	if (args->abi == POULSBACK_BO_ABI && (args->flags & POULSBACK_BO_VIEW_2D))
		return bo_create_view(dev, args, file);
	if (args->abi != POULSBACK_BO_ABI ||
	    (args->flags & ~(POULSBACK_BO_CPU_WC | POULSBACK_BO_SCANOUT | POULSBACK_BO_NO_WAIT)) ||
	    args->handle || args->gpu_va || args->mmap_offset)
		return POULSBACK_REFUSE(-EINVAL);
	if (!poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	switch (poulsback_vm_check_bo(args->bo_class, args->size, &size, &alignment)) {
	case POULSBACK_VM_OK:
		break;
	case POULSBACK_VM_TOO_BIG:
		return POULSBACK_REFUSE(-E2BIG);
	default:
		return POULSBACK_REFUSE(-EINVAL);
	}
	/* Shader code: whether the instruction fetch snoops the CPU's cache is not measured, so what
	 * was checked goes straight to memory. */
	if (args->bo_class == POULSBACK_VM_CODE && !(args->flags & POULSBACK_BO_CPU_WC))
		return POULSBACK_REFUSE(-EINVAL);
	/* The display does not snoop: a BO that is WC for its life needs no cache flush before a
	 * show. */
	if ((args->flags & POULSBACK_BO_SCANOUT) &&
	    (!(args->flags & POULSBACK_BO_CPU_WC) ||
	     !poulsback_vm_scanout_ok(args->bo_class, size)))
		return POULSBACK_REFUSE(-EINVAL);
	if (!drm_dev_enter(dev, &idx))
		return POULSBACK_ERRSITE(-ENODEV);
	/* After a loss a file whose address space the GPU may still walk creates no BO; a file
	 * opened later does (docs/internals/kernel/execution.md, "The loss"). */
	if (vm && poulsback_vm_held(vm)) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto exit;
	}
	display = false;
	if (args->flags & POULSBACK_BO_SCANOUT) {
		/* Lease files do not own the device's display reserve. */
		mutex_lock(&dev->master_mutex);
		display = file->is_master && file->master == dev->master;
		mutex_unlock(&dev->master_mutex);
	}
	ret = bo_charge(size, args->bo_class, !(args->flags & POULSBACK_BO_NO_WAIT), display);
	if (ret)
		goto exit;
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo) {
		bo_uncharge(size, args->bo_class, display);
		ret = -ENOMEM;
		goto exit;
	}
	/* Taken before the pages: a kept mapping or a failed WB restore can keep the backing past
	 * every file, job and export. */
	if (!try_module_get(THIS_MODULE)) {
		bo_uncharge(size, args->bo_class, display);
		kfree(bo);
		ret = POULSBACK_ERRSITE(-ENODEV);
		goto exit;
	}
	bo->base.funcs = &bo_funcs;
	bo->count = size >> PAGE_SHIFT;
	bo->flags = args->flags & ~POULSBACK_BO_NO_WAIT;
	bo->vm_class = args->bo_class;
	bo->display_budget = display;
	bo->alignment = alignment;
	bo_init_listed(bo, &bo_list);
	/* From here on bo_free undoes a failure. */
	drm_gem_private_object_init(dev, &bo->base, size);
	if (bo->flags & POULSBACK_BO_CPU_WC) {
		ret = poulsback_wcpool_alloc(
			(bo->flags & POULSBACK_BO_SCANOUT) ? POULSBACK_COLOUR_DISPLAY
							   : POULSBACK_COLOUR_GPU,
			bo->count, GFP_USER | POULSBACK_VM_GFP | __GFP_ACCOUNT, &bo->pages);
		/* A failed WB restore holds the pages, so the BO keeps its charge. */
		if (ret == -EIO) {
			bo->pages_held = true;
			ret = -ENOMEM;
		}
		if (ret)
			goto put;
	} else {
		bo->pages =
			poulsback_colour_alloc_pages(POULSBACK_COLOUR_GPU, bo->count,
						     GFP_USER | POULSBACK_VM_GFP | __GFP_ACCOUNT);
		if (!bo->pages) {
			ret = -ENOMEM;
			goto put;
		}
	}
	ret = drm_gem_create_mmap_offset(&bo->base);
	if (ret)
		goto put;
	ret = drm_gem_handle_create(file, &bo->base, &handle);
	if (ret)
		goto put;
	/* Fails only after a racing close of the published handle, whose number
	 * may already name another object: nothing is left to delete. */
	ret = bo_fill(bo, file, &args->gpu_va, &args->mmap_offset);
	if (!ret) {
		args->handle = handle;
		if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
			pr_debug(
				"poulsback: %s obj=%px file=%px handle=%u size=%llu class=%u flags=%x\n",
				__func__, &bo->base, file, handle,
				(unsigned long long)bo->base.size, bo->vm_class, bo->flags);
	}
put:
	drm_gem_object_put(&bo->base);
exit:
	drm_dev_exit(idx);
	return ret;
}

bool poulsback_bo_cpu_wb(struct drm_gem_object *obj)
{
	struct poulsback_bo *bo = to_bo(obj);
	return bo && bo->pages && !(bo->flags & POULSBACK_BO_CPU_WC);
}

void poulsback_bo_write_u32(struct drm_gem_object *obj, u64 offset, u32 value)
{
	struct poulsback_bo *bo = to_bo(obj);
	u32 *page = kmap_local_page(bo->pages[offset >> PAGE_SHIFT]);
	page[(offset & ~PAGE_MASK) / 4] = value;
	kunmap_local(page);
}

int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len)
{
	struct poulsback_bo *bo = to_bo(obj);
	unsigned char *out = dst;
	if (!bo || !bo->pages || offset > obj->size || len > obj->size - offset)
		return POULSBACK_REFUSE(-EINVAL);
	while (len) {
		size_t page_off = (size_t)(offset & ~PAGE_MASK);
		size_t chunk = min_t(size_t, len, PAGE_SIZE - page_off);
		const unsigned char *src = kmap_local_page(bo->pages[offset >> PAGE_SHIFT]);
		memcpy(out, src + page_off, chunk);
		kunmap_local(src);
		out += chunk;
		offset += chunk;
		len -= chunk;
	}
	return 0;
}

/* One page's part: LEN bytes from SRC to OFFSET through WORDS, the file's page. The client may
 * change its memory at any time, so only the copy is checked and only the copy is stored. */
static int bo_code_store(struct poulsback_bo *bo, u64 offset, const void __user *src, u32 len,
			 u32 *words, struct poulsback_bo_code_write *args)
{
	const struct poulsback_code_rules *const rules = poulsback_sgx_gpu(bo->base.dev)->code;
	const u32 count = len / POULSBACK_CODE_INSTRUCTION;
	u32 *page, *dst, i;
	if (copy_from_user(words, src, len))
		return POULSBACK_REFUSE(-EFAULT);
	i = poulsback_code_check(rules, words, count, offset / POULSBACK_CODE_INSTRUCTION,
				 bo->base.size / POULSBACK_CODE_INSTRUCTION);
	if (i < count) {
		args->refused_offset = offset + i * POULSBACK_CODE_INSTRUCTION;
		args->refused_word = words[2 * i + 1];
		if (poulsback_debug_on(POULSBACK_DEBUG_SUBMIT))
			printk_ratelimited(KERN_NOTICE
					   "poulsback: BO %u: shader code at 0x%llx refused: "
					   "0x%08x 0x%08x\n",
					   args->handle, (unsigned long long)args->refused_offset,
					   words[2 * i], args->refused_word);
		return POULSBACK_REFUSE(-EINVAL);
	}
	/* The GPU may be fetching from this page and must never see what was not checked: whole
	 * words where the high word alone decides, else whole instructions. On i686 the latter reads
	 * the page, which may be write-combined, so only a core that needs it pays. */
	page = kmap_local_page(bo->pages[offset >> PAGE_SHIFT]);
	dst = page + (offset & ~PAGE_MASK) / sizeof(*dst);
	if (rules->both_words)
		for (i = 0; i < count; i++)
			atomic64_set((atomic64_t *)(dst + 2 * i),
				     (u64)words[2 * i + 1] << 32 | words[2 * i]);
	else
		for (i = 0; i < 2 * count; i++)
			WRITE_ONCE(dst[i], words[i]);
	kunmap_local(page);
	return 0;
}

int poulsback_bo_code_write_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_bo_code_write *args = data;
	struct poulsback_code_page *page = poulsback_file_code_page(file);
	const char __user *src = u64_to_user_ptr(args->data);
	u64 offset = args->offset, left = args->size, start;
	const bool metrics = poulsback_debug_metrics_on();
	struct poulsback_bo *bo;
	int ret, idx;
	if (args->abi != POULSBACK_BO_ABI || args->refused_offset || args->refused_word ||
	    args->reserved || !left || ((offset | left) & (POULSBACK_CODE_INSTRUCTION - 1)))
		return POULSBACK_REFUSE(-EINVAL);
	bo = bo_lookup(file, args->handle);
	if (!bo)
		return POULSBACK_REFUSE(-ENOENT);
	if (bo->vm_class != POULSBACK_VM_CODE || offset > bo->base.size ||
	    left > bo->base.size - offset) {
		ret = POULSBACK_REFUSE(-EINVAL);
		goto put;
	}
	if (!drm_dev_enter(dev, &idx)) {
		ret = POULSBACK_ERRSITE(-ENODEV);
		goto put;
	}
	if (poulsback_vm_held(poulsback_file_vm(file))) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto exit;
	}
	start = metrics ? ktime_get_ns() : 0;
	ret = mutex_lock_interruptible(&page->lock);
	if (ret)
		goto exit;
	if (!page->words)
		page->words = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!page->words)
		ret = -ENOMEM;
	while (!ret && left) {
		const u32 len = min_t(u64, left, PAGE_SIZE - (offset & ~PAGE_MASK));
		ret = bo_code_store(bo, offset, src, len, page->words, args);
		offset += len;
		src += len;
		left -= len;
	}
	mutex_unlock(&page->lock);
	wmb(); /* the code is in memory before the caller can submit a job that runs it */
	if (metrics && !ret) {
		mutex_lock(&bo_account_lock);
		bo_code_calls++;
		bo_code_bytes += args->size;
		bo_code_ns += ktime_get_ns() - start;
		mutex_unlock(&bo_account_lock);
	}
exit:
	drm_dev_exit(idx);
put:
	drm_gem_object_put(&bo->base);
	return ret;
}

int poulsback_bo_resolve(struct drm_file *file, u32 handle, struct drm_gem_object **out, u64 *va,
			 u64 *size)
{
	struct poulsback_bo *bo = bo_lookup(file, handle);
	struct drm_gem_object *obj;
	struct bo_mapping *m;
	if (!bo)
		return POULSBACK_REFUSE(-ENOENT);
	obj = &bo->base;
	mutex_lock(&bo->lock);
	m = bo_mapping(bo, poulsback_file_vm(file));
	if (m) {
		*va = m->node.start;
		m->use.jobs++;
	}
	mutex_unlock(&bo->lock);
	if (!m) {
		drm_gem_object_put(obj);
		return POULSBACK_REFUSE(-ENOENT);
	}
	atomic_inc(&bo->jobs);
	*size = obj->size;
	*out = obj;
	return 0;
}

void poulsback_bo_release(struct drm_gem_object *obj, struct poulsback_vm *vm)
{
	struct poulsback_bo *bo = to_bo(obj);
	struct bo_mapping *m;
	atomic_dec(&bo->jobs);
	mutex_lock(&bo->lock);
	m = bo_mapping(bo, vm);
	if (!WARN_ON(!m) && poulsback_bo_use_release(&m->use))
		bo_unmap(bo, m);
	mutex_unlock(&bo->lock);
	drm_gem_object_put(obj);
}

void poulsback_bo_retain(struct drm_gem_object *obj)
{
	struct poulsback_bo *bo = to_bo(obj);
	/* The reference stays, but no charge may wait for it. */
	WRITE_ONCE(bo->retained, true);
	atomic_dec(&bo->jobs);
}

int poulsback_bo_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_bo_info *args = data;
	struct drm_gem_object *obj;
	struct poulsback_bo *bo;
	int ret;
	if (args->abi != POULSBACK_BO_ABI || args->flags || args->bo_class || args->size ||
	    args->gpu_va || args->mmap_offset)
		return POULSBACK_REFUSE(-EINVAL);
	if (!poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	obj = drm_gem_object_lookup(file, args->handle);
	bo = to_bo(obj);
	if (!bo) {
		ret = POULSBACK_REFUSE(-ENOENT);
		goto put;
	}
	ret = bo_fill(bo, file, &args->gpu_va, &args->mmap_offset);
	if (!ret) {
		args->size = obj->size;
		args->flags = bo->flags;
		args->bo_class = bo->vm_class;
		args->features = POULSBACK_BO_FEATURE_DISPLAY_WAIT |
				 POULSBACK_BO_FEATURE_NOSTORE_SPLIT | POULSBACK_BO_FEATURE_2D_VIEW |
				 POULSBACK_BO_FEATURE_CODE_WRITE | POULSBACK_BO_FEATURE_2D_TURN |
				 POULSBACK_BO_FEATURE_2D_OVER | POULSBACK_BO_FEATURE_CONTEXT_STATUS;
	}
put:
	if (obj)
		drm_gem_object_put(obj);
	return ret;
}

/* dma_buf_get/put in the PRIME hooks. */
MODULE_INFO(import_ns, "DMA_BUF");

void poulsback_bo_file_usage(struct drm_file *file, u64 *bytes, u32 *objects, u32 *pinned_pages)
{
	struct drm_gem_object *obj;
	int handle;
	*bytes = 0;
	*objects = 0;
	*pinned_pages = 0;
	spin_lock(&file->table_lock);
	idr_for_each_entry(&file->object_idr, obj, handle)
	{
		/* A view's pages are its parent's. */
		if (IS_ERR_OR_NULL(obj) || obj->funcs != &bo_funcs || to_bo(obj)->parent)
			continue;
		*bytes += obj->size;
		++*objects;
		if (READ_ONCE(to_bo(obj)->display_pins))
			*pinned_pages += to_bo(obj)->count;
	}
	spin_unlock(&file->table_lock);
}

/* Divides pages, not bytes: a 32-bit division on i686. */
static u64 bo_budget(void)
{
	const u64 third = (u64)(totalram_pages() / 3) << PAGE_SHIFT;
	return third < BO_TOTAL_BYTES ? third : BO_TOTAL_BYTES;
}

/* Under bo_account_lock; 0 when a memory hot-remove shrank the budget below the charges. */
static u64 bo_room_locked(u64 budget)
{
	return budget > bo_total_bytes ? budget - bo_total_bytes : 0;
}

/* The room after USED bytes, DISPLAY_USED of them from the display reserve; a charge that is not
 * for the display leaves the rest of the reserve free. */
static u64 bo_admission_room(u64 budget, u64 used, u64 display_used, bool display)
{
	u64 room = budget > used ? budget - used : 0;
	u64 reserved = min_t(u64, BO_DISPLAY_BYTES, budget);

	if (POULSBACK_SELFCHECK)
		WARN_ON_ONCE(display_used > used);
	reserved = display || display_used >= reserved ? 0 : reserved - display_used;
	return room > reserved ? room - reserved : 0;
}

int poulsback_bo_budget_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct poulsback_bo_budget *args = data;
	u64 budget;

	if (args->abi != POULSBACK_BO_ABI || args->ordinary_bytes || args->ordinary_free_bytes ||
	    !poulsback_reserved_clear(args->reserved, ARRAY_SIZE(args->reserved)))
		return POULSBACK_REFUSE(-EINVAL);
	mutex_lock(&bo_account_lock);
	budget = bo_budget();
	args->ordinary_bytes = bo_admission_room(budget, 0, 0, false);
	args->ordinary_free_bytes =
		bo_admission_room(budget, bo_total_bytes, bo_display_bytes, false);
	mutex_unlock(&bo_account_lock);
	return 0;
}

/* *SEEN is the uncharge count the answer is for, so that a later release wakes the wait. */
static bool bo_try_charge(u64 bytes, u32 account, bool display, u32 *seen)
{
	bool fits;
	mutex_lock(&bo_account_lock);
	*seen = bo_uncharges;
	fits = bytes <= bo_admission_room(bo_budget(), bo_total_bytes, bo_display_bytes, display);
	if (fits) {
		bo_total_bytes += bytes;
		if (display)
			bo_display_bytes += bytes;
		bo_peak_bytes = max(bo_peak_bytes, bo_total_bytes);
		bo_account_bytes[account] += bytes;
		bo_account_charges[account]++;
	}
	mutex_unlock(&bo_account_lock);
	return fits;
}

/* Under bo_account_lock. A handle, export, CPU map, display pin or kept mapping has its own
 * reference. */
static bool bo_held_by_jobs(const struct poulsback_bo *bo)
{
	u32 jobs = (u32)atomic_read(&bo->jobs);
	return jobs && kref_read(&bo->base.refcount) == jobs;
}

static void bo_add_owned(const struct poulsback_bo *bo, u64 *owned, u64 *display_owned)
{
	*owned += bo->base.size;
	if (bo->display_budget)
		*display_owned += bo->base.size;
}

/* Whether the charge would fit once the unreleased jobs let go of what they alone hold. */
static bool bo_reclaim_may_fit(u64 bytes, bool display)
{
	struct poulsback_bo *bo;
	u64 owned, display_owned = 0;
	bool may;
	mutex_lock(&bo_account_lock);
	owned = bo_scene_job_bytes;
	list_for_each_entry(bo, &bo_list, link) if (bo_held_by_jobs(bo))
		bo_add_owned(bo, &owned, &display_owned);
	/* A parent whose one other reference is a view that only jobs hold. */
	list_for_each_entry(bo, &bo_view_list, link)
	{
		const struct poulsback_bo *parent = bo->parent;
		if (bo_held_by_jobs(bo) &&
		    kref_read(&parent->base.refcount) == (u32)atomic_read(&parent->jobs) + 1)
			bo_add_owned(parent, &owned, &display_owned);
	}
	may = bytes <= bo_admission_room(bo_budget(), bo_total_bytes - owned,
					 bo_display_bytes - display_owned, display);
	mutex_unlock(&bo_account_lock);
	return may;
}

u64 poulsback_bo_held_bytes(void)
{
	struct poulsback_bo *bo;
	u64 bytes = 0;
	if (!poulsback_vm_frozen())
		return 0;
	mutex_lock(&bo_account_lock);
	list_for_each_entry(bo, &bo_list, link) if (atomic_read(&bo->jobs) || READ_ONCE(bo->kept) ||
						    READ_ONCE(bo->retained)) bytes += bo->base.size;
	/* A parent the HOLD keeps through its view, once. */
	list_for_each_entry(bo, &bo_view_list, link)
	{
		const struct poulsback_bo *parent = bo->parent;
		if ((atomic_read(&bo->jobs) || READ_ONCE(bo->kept) || READ_ONCE(bo->retained)) &&
		    !atomic_read(&parent->jobs) && !READ_ONCE(parent->kept) &&
		    !READ_ONCE(parent->retained))
			bytes += parent->base.size;
	}
	mutex_unlock(&bo_account_lock);
	return bytes;
}

/* Over the budget, waits for backing that unreleased jobs alone hold, then fails with -ENOSPC
 * (docs/internals/kernel/memory.md, "Buffer objects"). After the loss held jobs are never released,
 * so nothing waits. */
static int bo_charge(u64 bytes, u32 account, bool wait, bool display)
{
	unsigned long end = jiffies + msecs_to_jiffies(BO_RECLAIM_MS);
	u32 seen;
	bool fits = bo_try_charge(bytes, account, display, &seen), waited = false;
	long left;
	while (!fits && wait && !poulsback_vm_frozen() && bo_reclaim_may_fit(bytes, display)) {
		waited = true;
		left = (long)(end - jiffies);
		if (left <= 0 || wait_event_killable_timeout(bo_released,
							     data_race(bo_uncharges) != seen ||
								     poulsback_vm_frozen(),
							     left) <= 0)
			break;
		fits = bo_try_charge(bytes, account, display, &seen);
	}
	mutex_lock(&bo_account_lock);
	bo_reclaim_waits += waited;
	bo_reclaim_fits += waited && fits;
	bo_refusals += !fits;
	mutex_unlock(&bo_account_lock);
	/* A refusal its caller asked for (NO_WAIT) is not an error site. */
	return fits ? 0 : wait ? POULSBACK_ERRSITE(-ENOSPC) : POULSBACK_REFUSE(-ENOSPC);
}

static void bo_uncharge_locked(u64 bytes, u32 account, bool display)
{
	bo_total_bytes -= bytes;
	if (display)
		bo_display_bytes -= bytes;
	bo_account_bytes[account] -= bytes;
	bo_account_charges[account]--;
	bo_uncharges++;
	wake_up_all(&bo_released);
}

void poulsback_bo_freeze(void)
{
	poulsback_vm_freeze();
	wake_up_all(&bo_released);
}

static void bo_uncharge(u64 bytes, u32 account, bool display)
{
	mutex_lock(&bo_account_lock);
	bo_uncharge_locked(bytes, account, display);
	mutex_unlock(&bo_account_lock);
}

void poulsback_bo_metrics(struct seq_file *m)
{
	static const char *const names[BO_ACCOUNT_SCENE + 1] = {
		[POULSBACK_VM_GENERAL] = "general", [POULSBACK_VM_PDS] = "pds",
		[POULSBACK_VM_CODE] = "code",	    [POULSBACK_VM_DEPTH] = "depth",
		[POULSBACK_VM_2D] = "2d",	    [POULSBACK_VM_PARAMETER] = "parameter",
		[BO_ACCOUNT_SCENE] = "scene",
	};
	const u64 budget = bo_budget();
	u32 i;
	mutex_lock(&bo_account_lock);
	seq_printf(m,
		   "bo.budget_bytes %llu\nbo.used_bytes %llu\nbo.peak_bytes %llu\n"
		   "bo.remaining_bytes %llu\n",
		   budget, bo_total_bytes, bo_peak_bytes, bo_room_locked(budget));
	seq_printf(m,
		   "bo.display_reserve_bytes %llu\nbo.display_used_bytes %llu\n"
		   "bo.ordinary_remaining_bytes %llu\n",
		   min_t(u64, BO_DISPLAY_BYTES, budget), bo_display_bytes,
		   bo_admission_room(budget, bo_total_bytes, bo_display_bytes, false));
	seq_printf(m, "bo.reclaim_waits %u\nbo.reclaim_fits %u\nbo.refusals %u\n", bo_reclaim_waits,
		   bo_reclaim_fits, bo_refusals);
	seq_printf(m, "bo.code_writes %u\nbo.code_write_bytes %llu\nbo.code_write_ns %llu\n",
		   bo_code_calls, bo_code_bytes, bo_code_ns);
	for (i = 0; i <= BO_ACCOUNT_SCENE; i++)
		seq_printf(m, "bo.%s.bytes %llu\nbo.%s.objects %u\n", names[i], bo_account_bytes[i],
			   names[i], bo_account_charges[i]);
	mutex_unlock(&bo_account_lock);
}
