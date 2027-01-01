/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_COMPAT_H
#define POULSBACK_COMPAT_H

/* The kernel series of kernel/linux differ for the shared sources here and in
 * poulsback_sched_compat.h only: the sources use the newest series' interfaces, and these headers
 * give them to the older ones. A version compared with is the first series that has the interface
 * (docs/development/building.md#kernel-series). Only drm_atomic_state keeps its older name, as the
 * newer one is a function's too. Where a callback, the console's life or a behaviour differs, the
 * file that has it holds the #if: kernel/gma500/. */

#include <asm/msr.h>
#include <asm/set_memory.h>
#include <drm/drm_atomic.h>
#include <drm/drm_blend.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_modeset_helper.h>
#include <linux/device.h>
#include <linux/dma-fence-array.h>
#include <linux/i2c.h>
#include <linux/mm.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#define kmalloc_obj(object) kmalloc(sizeof(object), GFP_KERNEL)
#define kmalloc_objs(object, count) kmalloc_array(count, sizeof(object), GFP_KERNEL)
#define kzalloc_obj(object) kzalloc(sizeof(object), GFP_KERNEL)
#define kzalloc_objs(object, count) kcalloc(count, sizeof(object), GFP_KERNEL)
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
static inline void vm_flags_set(struct vm_area_struct *vma, vm_flags_t flags)
{
	vma->vm_flags |= flags;
}

/* The caller puts the reference. */
static inline struct device *bus_get_dev_root(const struct bus_type *bus)
{
	return get_device(bus->dev_root);
}

/* 6.1's cleanup also ends what a commit prepared and did not swap in. */
#define drm_atomic_helper_unprepare_planes drm_atomic_helper_cleanup_planes

#define INTEL_ATOM_BONNELL VFM_MAKE(X86_VENDOR_INTEL, 6, INTEL_FAM6_ATOM_BONNELL)
#define INTEL_ATOM_BONNELL_MID VFM_MAKE(X86_VENDOR_INTEL, 6, INTEL_FAM6_ATOM_BONNELL_MID)

#define system_percpu_wq system_wq
#define system_dfl_wq system_unbound_wq
#endif

/* NULL: no memory. shrinker_free() ends and frees it, and takes NULL. */
static inline struct shrinker *
poulsback_shrinker(const char *name,
		   unsigned long (*count)(struct shrinker *s, struct shrink_control *sc),
		   unsigned long (*scan)(struct shrinker *s, struct shrink_control *sc))
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	struct shrinker *s = shrinker_alloc(0, "%s", name);
#else
	struct shrinker *s = kzalloc(sizeof(*s), GFP_KERNEL);
#endif

	if (!s)
		return NULL;
	s->count_objects = count;
	s->scan_objects = scan;
	s->seeks = DEFAULT_SEEKS;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	shrinker_register(s);
#else
	if (register_shrinker(s, "%s", name)) {
		kfree(s);
		return NULL;
	}
#endif
	return s;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
static inline void shrinker_free(struct shrinker *s)
{
	if (!s)
		return;
	unregister_shrinker(s);
	kfree(s);
}
#endif

/* A bus whose DDC devices the I2C core may offer to its legacy clients; 6.12's core has no class
 * for them. */
static inline void poulsback_i2c_class_ddc(struct i2c_adapter *adapter)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	adapter->class = I2C_CLASS_DDC;
#endif
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
#include <linux/pfn_t.h>

/* The mode a connector's mode_valid is asked about. */
typedef struct drm_display_mode poulsback_checked_mode;

/* The driver has no get_format_info hook: a format alone names its description. */
#define drm_get_format_info(dev, format, modifier) drm_format_info(format)
#define drm_helper_mode_fill_fb_struct(dev, fb, info, cmd)                                         \
	drm_helper_mode_fill_fb_struct(dev, fb, cmd)
#define vmf_insert_mixed(vma, address, pfn)                                                        \
	vmf_insert_mixed(vma, address, __pfn_to_pfn_t(pfn, PFN_DEV))
#define rdmsrq_safe rdmsrl_safe
#define wrmsrq_safe wrmsrl_safe
#define rdmsrq_safe_on_cpu rdmsrl_safe_on_cpu
#else
typedef const struct drm_display_mode poulsback_checked_mode;
#endif

#define poulsback_fill_fb(dev, fb, cmd)                                                            \
	drm_helper_mode_fill_fb_struct(dev, fb, drm_format_info((cmd)->pixel_format), cmd)

#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 3, 0)
#define vma_is_cow_mapping(vma) is_cow_mapping((vma)->vm_flags)
#define dma_fence_enable_signaling dma_fence_enable_sw_signaling
#define dma_fence_array_create(count, fences, context, seqno)                                      \
	dma_fence_array_create(count, fences, context, seqno, false)
#else
#define drm_atomic_state drm_atomic_commit
#define drm_atomic_state_alloc drm_atomic_commit_alloc
#define drm_atomic_state_clear drm_atomic_commit_clear
#define drm_atomic_state_get drm_atomic_commit_get
#define drm_atomic_state_put drm_atomic_commit_put
#endif

/* The blend modes of a plane with an alpha format, which 7.3's core wants declared. Before, a plane
 * without the property is pre-multiplied to every client. */
static inline int poulsback_plane_blend_modes(struct drm_plane *plane, unsigned int modes)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
	return drm_plane_create_blend_mode_property(plane, modes);
#else
	return 0;
#endif
}

/* Whether a plane's atomic_async_check is asked for a page flip off the vblank: an argument of
 * 6.18's hook, which the earlier series never call for one. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
#define POULSBACK_ASYNC_CHECK_FLIP , bool flip
#define poulsback_async_check_flip(flip) (flip)
#else
#define POULSBACK_ASYNC_CHECK_FLIP
#define poulsback_async_check_flip(flip) false
#endif

/* SET is set_pages_array_wc or set_pages_array_wb. 6.18's flush the TLB for one range from the
 * first page on, as if the pages were contiguous: right for one page, and for more than 33, where
 * the flush is of the whole TLB (tlb_single_page_flush_ceiling's default, which stays). */
static inline int poulsback_set_pages(struct page **pages, int count,
				      int (*set)(struct page **pages, int count))
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0) && LINUX_VERSION_CODE < KERNEL_VERSION(7, 3, 0)
	if (count <= 33) {
		int i, ret = 0;

		for (i = 0; i < count && !ret; i++)
			ret = set(&pages[i], 1);
		return ret;
	}
#endif
	return set(pages, count);
}

#endif
