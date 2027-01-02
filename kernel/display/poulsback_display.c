// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* A pipe's GTT window and the SCANOUT BOs mapped in it (docs/internals/kernel/display.md). */
#include <linux/mm.h>
#include "poulsback_errsite.h"
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include "psb_drv.h"
#include "poulsback_bo.h"
#include "poulsback_display.h"
#include "poulsback_vm_layout.h"
#include "poulsback_source_epoch.h"

int poulsback_display_window_init(struct poulsback_display_window *w, struct drm_device *dev,
				  u64 epoch)
{
	u32 offset;
	int ret;

	memset(w, 0, sizeof(*w));
	ret = psb_gtt_allocate_resource(to_drm_psb_private(dev), &w->range,
					"poulsback-display-window", POULSBACK_DISPLAY_WINDOW,
					POULSBACK_DISPLAY_SLOT_ALIGN, false, &offset);
	if (ret)
		return ret;
	w->dev = dev;
	w->epoch = epoch;
	mutex_init(&w->lock);
	return 0;
}

void poulsback_display_window_fini(struct poulsback_display_window *w)
{
	WARN_ON(memchr_inv(w->images, 0, sizeof(w->images)));
	release_resource(&w->range);
	mutex_destroy(&w->lock);
}

int poulsback_display_exit(const struct poulsback_display_window *w, int idx, int ret)
{
	int end = poulsback_epoch_external_end(w->dev);

	drm_dev_exit(idx);
	return ret ?: end;
}

int poulsback_display_enter(const struct poulsback_display_window *w, int *idx)
{
	struct poulsback_epoch_snapshot epoch;
	int ret;

	if (!drm_dev_enter(w->dev, idx))
		return POULSBACK_ERRSITE(-ENODEV);
	ret = poulsback_epoch_external_begin(w->dev);
	if (ret) {
		drm_dev_exit(*idx);
		return ret;
	}
	poulsback_epoch_snapshot(&epoch);
	if (!epoch.bound || epoch.loss || epoch.epoch != w->epoch)
		return poulsback_display_exit(w, *idx, POULSBACK_ERRSITE(-ESTALE));
	return 0;
}

int poulsback_display_gtt_store(struct drm_device *dev, u64 epoch, u32 tolerated,
				const struct resource *res, struct page **pages, u32 *stored)
{
	/* Words one group stores with the source lock held and IRQs off. */
	enum { group = 16 };
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 __iomem *slot = p->gtt_map + ((res->start - p->gtt_mem->start) >> PAGE_SHIFT);
	u32 n = resource_size(res) >> PAGE_SHIFT, i = 0, end, scratch;
	unsigned long flags;
	int ret = 0;

	scratch = psb_gtt_mask_pte(page_to_pfn(p->scratch_page), PSB_MMU_CACHED_MEMORY);
	mutex_lock(&p->gtt_mutex);
	while (i < n) {
		end = min_t(u32, n, i + group);
		if (!poulsback_epoch_store_begin(dev, epoch, tolerated, &flags)) {
			ret = POULSBACK_ERRSITE(-ESTALE);
			break;
		}
		for (; i < end; i++)
			iowrite32(pages ? psb_gtt_mask_pte(page_to_pfn(pages[i]),
							   PSB_MMU_CACHED_MEMORY)
					: scratch,
				  slot + i);
		poulsback_epoch_store_end(flags);
	}
	/* The posting read: every word stored is complete before the return (HW-DISP-002). */
	if (i)
		ioread32(slot + i - 1);
	mutex_unlock(&p->gtt_mutex);
	if (stored)
		*stored = i;
	return ret;
}

/* *stored counts the words written, also on a refusal. */
static int store_words(struct poulsback_display_image *m, bool map, u32 *stored)
{
	struct poulsback_display_window *w = m->window;
	int ret, idx;

	*stored = 0;
	ret = poulsback_display_enter(w, &idx);
	if (ret)
		return ret;
	ret = poulsback_display_gtt_store(w->dev, w->epoch, 0, &m->slot, map ? m->pages : NULL,
					  stored);
	return poulsback_display_exit(w, idx, ret);
}

int poulsback_display_map(struct poulsback_display_window *w, struct drm_gem_object *obj,
			  struct poulsback_display_image *m)
{
	struct page *scratch = to_drm_psb_private(w->dev)->scratch_page;
	u32 slot, i, word, stored;
	int ret;

	lockdep_assert_held(&w->lock);
	for (slot = 0; slot < ARRAY_SIZE(w->images) && w->images[slot]; slot++)
		;
	if (slot == ARRAY_SIZE(w->images))
		return POULSBACK_REFUSE(-ENOSPC);
	ret = poulsback_bo_display_pin(obj, &m->pages, &m->count);
	if (ret)
		return ret;
	m->object = obj;
	m->window = w;
	/* psb_gtt_mask_pte BUG_ONs a page above 4 GiB, so refuse it first. */
	for (i = 0; i < m->count; i++)
		if (m->pages[i] == scratch ||
		    poulsback_vm_pte(page_to_phys(m->pages[i]), 0, &word)) {
			ret = POULSBACK_ERRSITE(-EOPNOTSUPP);
			goto unpin;
		}
	m->slot = (struct resource){.name = "poulsback-display-image"};
	ret = allocate_resource(&w->range, &m->slot, obj->size, w->range.start, w->range.end,
				POULSBACK_DISPLAY_SLOT_ALIGN, NULL, NULL);
	if (ret) {
		ret = POULSBACK_REFUSE(-ENOSPC);
		goto unpin;
	}
	ret = store_words(m, true, &stored);
	if (ret && stored) {
		/* A loss between groups: the stored words may be fetched, so the pages stay pinned
		 * for the boot. */
		drm_err(w->dev, "display image partly mapped (%d): kept pinned\n", ret);
		release_resource(&m->slot);
		memset(m, 0, sizeof(*m));
		return ret;
	}
	if (ret) {
		release_resource(&m->slot);
		goto unpin;
	}
	w->images[slot] = m;
	return 0;
unpin:
	poulsback_bo_display_unpin(obj);
	memset(m, 0, sizeof(*m));
	return ret;
}

int poulsback_display_unmap(struct poulsback_display_image *m)
{
	struct poulsback_display_window *w = m->window;
	u32 slot, stored;
	int ret;

	lockdep_assert_held(&w->lock);
	for (slot = 0; slot < ARRAY_SIZE(w->images) && w->images[slot] != m; slot++)
		;
	if (slot == ARRAY_SIZE(w->images))
		return POULSBACK_ERRSITE(-ESTALE);
	ret = store_words(m, false, &stored);
	if (ret)
		return ret;
	release_resource(&m->slot);
	w->images[slot] = NULL;
	poulsback_bo_display_unpin(m->object);
	/* window last: an unlocked reader that sees it NULL (framebuffer_destroy, the retirement)
	 * frees the framebuffer at once. */
	*m = (struct poulsback_display_image){.window = w};
	smp_store_release(&m->window, NULL);
	return 0;
}

u32 poulsback_display_offset(const struct poulsback_display_image *m)
{
	return m->slot.start - to_drm_psb_private(m->window->dev)->gtt_mem->start;
}
