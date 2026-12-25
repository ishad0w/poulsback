// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The display overlay plane (docs/internals/kernel/overlay.md): one engine per device that either
 * pipe can take, loaded from a register image in memory at the bound pipe's vblank (HW-OVL-001). */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <asm/set_memory.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_property.h>
#include "poulsback_errsite.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "poulsback_display.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_framebuffer.h"
#include "poulsback_hdmi.h"
#include "poulsback_overlay.h"
#include "poulsback_overlay_regs.h"
#include "poulsback_video.h"
#include "psb_intel_reg.h"
#include "sgx535_source_epoch.h"

#define OVL_OVADD 0x30000
#define OVL_DOVSTA 0x30008
#define OVL_OGAMC0 0x30024 /* OGAMC5..0 at 0x30010..0x30024 */
#define OVL_LOADED 0x80000000u
/* DOVSTA's field names the buffer of the last image loaded, in the code of OCMD bits 3:2. */
#define OVL_OC_BUF_SHIFT 20
#define OVL_OCMD_BUF_SHIFT 2
/* A load takes one frame; 100 ms covers two at 24 Hz. A load not seen in it is written once more
 * and gets another 100 ms. */
#define OVL_LOAD_US 100000
#define OVL_RETIRE_POLL_MS 5
#define OVL_RETIRE_POLLS 40
/* COLORKEY bits 23..0 are the key. */
#define OVL_KEY_ON BIT(24)

/* What the overlay fetches for one framebuffer: a SCANOUT or CPU_WC BO mapped into its window, or,
 * for a gma500 object, that object's own GTT binding at gem_offset (gem holds the framebuffer, so
 * its pin). Plane states hold the references; the image is released once the OVADD write that
 * replaced it (replaced) has loaded. */
struct ovl_image {
	struct poulsback_display_image map;
	struct drm_framebuffer *gem;
	u32 gem_offset;
	struct kref ref;
	struct poulsback_overlay *ovl;
	struct delayed_work retire;
	struct list_head retiring;
	u64 replaced;
	u32 polls;
	bool shown;
};

/* lock serializes everything below it and the register page. It is taken before the window lock and
 * the SGX source's admission; every register or GTT access enters that admission on its own, so no
 * wait for a load blocks another pipe's flips.
 *
 * A session (active) lasts while an image is mapped or the overlay is on. It owns the window, a
 * display user, a power reference and a module reference, and on Oak Trail the register page's GTT
 * slot.
 *
 * held: an outcome the driver cannot know (a load that never came, a refused store). Nothing is
 * written or unmapped until an island cycle; without one the page, window, images and session stay
 * for the boot. */
struct poulsback_overlay {
	struct drm_plane plane;
	struct drm_property *colorkey, *brightness, *contrast, *saturation;
	enum poulsback_overlay_chip chip;
	struct page *page;
	struct mutex lock;
	bool active, on, held, buffer1, page_kept, stuck, borrowed;
	u32 pipe, ovadd, images, early;
	struct list_head retiring;
	/* Counts of OVADD writes: all, the last one DOVSTA showed loaded, and the last rewrite of a
	 * missed load. At most one load is pending. */
	u64 written, loaded, rewritten;
	ktime_t write_time;
	/* ocbuf: loads whose buffer DOVSTA did not report. ocbuf_run: those of buffer 1 in a
	 * row. */
	u32 write_frame, missed, ocbuf, ocbuf_run, cycles;
	/* cycle: an island cycle is due at the next master drop. */
	bool cycle, ocbuf_logged;
	/* Drops that refused a due cycle, the last one's reason, and whether this run of refusals
	 * is logged. */
	u32 refused;
	const char *refused_reason;
	bool refused_logged;
	/* A cycle failed past its power boundary: the display gate stays closed and the overlay is
	 * retained until reboot. */
	bool island_unknown;
	/* Images a held overlay let go of, still mapped. */
	struct list_head kept;
	struct ovl_image *current_image;
	struct poulsback_display_window window;
	struct resource slot;
	struct poulsback_overlay_image shadow;
	/* source and destination size and format of the shadow's coefficient tables */
	u32 tables[5];
};

/* A checked frame, plane offsets relative to the BO. wait: the commit carries a client's event or
 * out-fence, noted in the check because the helper adds its own events later and a typed primary's
 * latch may take the event before the overlay's step. borrowed: a primary plane's image
 * (ovl_borrow). */
struct ovl_state {
	struct drm_plane_state base;
	struct ovl_image *image;
	struct poulsback_overlay_source src;
	struct poulsback_overlay_dest dst;
	struct poulsback_overlay_colour colour;
	u32 colorkey;
	bool wait, borrowed;
};

static const struct drm_plane_funcs ovl_funcs;

static struct poulsback_overlay *to_ovl(struct drm_plane *plane)
{
	return container_of(plane, struct poulsback_overlay, plane);
}

static struct ovl_state *to_ovl_state(struct drm_plane_state *ps)
{
	return container_of(ps, struct ovl_state, base);
}

static struct drm_plane *ovl_plane(struct drm_device *dev)
{
	struct drm_plane *plane;

	drm_for_each_plane(plane, dev)
	{
		if (plane->funcs == &ovl_funcs)
			return plane;
	}
	return NULL;
}

static void __iomem *ovl_mmio(struct poulsback_overlay *o)
{
	return to_drm_psb_private(o->plane.dev)->vdc_reg;
}

static void ovl_hold(struct poulsback_overlay *o, int ret)
{
	o->held = true;
	/* The next island cycle may let it go. */
	if (o->chip == POULSBACK_OVERLAY_OAKTRAIL)
		o->cycle = true;
	drm_err(o->plane.dev, "overlay held (%d)\n", ret);
}

/* Under admission. The frame counter's two halves are not latched together. A disabled pipe reads
 * 0: its other registers must not be read (HW-DISP-001). */
static u32 ovl_pipe_frame(struct poulsback_overlay *o, u32 pipe, u32 *conf, u32 *stat)
{
	void __iomem *mmio = ovl_mmio(o);

	*conf = ioread32(mmio + (pipe ? PIPEBCONF : PIPEACONF));
	if (stat)
		*stat = 0;
	if (!(*conf & PIPEACONF_ENABLE))
		return 0;
	if (stat)
		*stat = ioread32(mmio + (pipe ? PIPEBSTAT : PIPEASTAT));
	return (ioread32(mmio + (pipe ? PIPEBFRAMEHIGH : PIPEAFRAMEHIGH)) & PIPE_FRAME_HIGH_MASK)
		       << 8 |
	       ioread32(mmio + (pipe ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL)) >> PIPE_FRAME_LOW_SHIFT;
}

static u32 ovl_image_pipe(const struct poulsback_overlay *o)
{
	return o->shadow.word[POULSBACK_OVL_OCONFIG / 4] & POULSBACK_OVL_OCONFIG_PIPE_B ? 1 : 0;
}

/* Under lock, a load pending past its 100 ms: log the registers and write the same load once more;
 * a second miss is -ETIMEDOUT. A miss with the pipe running has been seen once, at an overlay park
 * on Oak Trail's HDMI pipe B; EMGD waits 200 ms per load and leaves a miss to the next request,
 * with no other step on a pipe change. */
static int ovl_missed(struct poulsback_overlay *o)
{
	u32 pipe = ovl_image_pipe(o), conf[2], stat[2], frame[2], dovsta, ovadd;
	bool again = o->rewritten == o->written;
	int ret, idx;

	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	dovsta = ioread32(ovl_mmio(o) + OVL_DOVSTA);
	ovadd = ioread32(ovl_mmio(o) + OVL_OVADD);
	frame[0] = ovl_pipe_frame(o, 0, &conf[0], &stat[0]);
	frame[1] = ovl_pipe_frame(o, 1, &conf[1], &stat[1]);
	if (again || !((o->missed + 1) & o->missed))
		drm_warn(
			o->plane.dev,
			"overlay load %llu not seen after %lld us (%s): DOVSTA 0x%08x OVADD 0x%08x, "
			"image pipe %u, engine %s pipe %u; PIPEACONF 0x%08x PIPEASTAT 0x%08x "
			"PIPEBCONF 0x%08x PIPEBSTAT 0x%08x; frame %u, %u since the write; "
			"%u rewritten before\n",
			o->written, ktime_us_delta(ktime_get(), o->write_time),
			again ? "rewritten, holding" : "writing it again", dovsta, ovadd, pipe,
			o->on ? "on" : "off", o->pipe, conf[0], stat[0], conf[1], stat[1],
			frame[pipe], frame[pipe] - o->write_frame, o->missed);
	if (!again) {
		iowrite32(o->ovadd | 1, ovl_mmio(o) + OVL_OVADD);
		ioread32(ovl_mmio(o) + OVL_OVADD);
		o->written++;
		o->rewritten = o->written;
		o->missed++;
		o->write_time = ktime_get();
		o->write_frame = frame[pipe];
	}
	ret = poulsback_display_exit(&o->window, idx, 0);
	return ret ?: again ? POULSBACK_ERRSITE(-ETIMEDOUT) : 0;
}

/* Under lock, the last write loaded: OC_BUF must report the shown image's buffer; in the stuck-key
 * state it stays 0 (HW-GMA600-016). */
static void ovl_check_buffer(struct poulsback_overlay *o, u32 dovsta)
{
	const u32 ocmd = o->shadow.word[POULSBACK_OVL_OCMD / 4];
	const u32 buffer = (ocmd >> OVL_OCMD_BUF_SHIFT) & 3;

	if (!(ocmd & POULSBACK_OVL_OCMD_ENABLE))
		return;
	if (((dovsta >> OVL_OC_BUF_SHIFT) & 3) == buffer) {
		if (buffer)
			o->ocbuf_run = 0;
		return;
	}
	o->ocbuf++;
	o->ocbuf_run++;
	/* In the stuck state the colour key never matches until an island cycle, but loads still
	 * latch: the engine is turned off at the next show and visible states are refused, so
	 * clients show their video another way. */
	if (o->chip == POULSBACK_OVERLAY_OAKTRAIL) {
		if (o->ocbuf_run >= 2 && !o->stuck) {
			drm_err(o->plane.dev,
				"overlay buffer status stuck: DOVSTA 0x%08x OCMD 0x%08x, image pipe "
				"%u; the overlay is refused until %s\n",
				dovsta, ocmd, ovl_image_pipe(o),
				oaktrail_sleep_supported(o->plane.dev)
					? "the display island's next cycle (a master's drop)"
					: "a reboot");
			WRITE_ONCE(o->stuck, true);
		}
		return;
	}
	if (!o->ocbuf_logged) {
		o->ocbuf_logged = true;
		drm_warn(o->plane.dev,
			 "overlay buffer status disagrees with the loaded image: DOVSTA 0x%08x "
			 "OCMD 0x%08x, image pipe %u, %u such loads\n",
			 dovsta, ocmd, ovl_image_pipe(o), o->ocbuf);
	}
}

/* Under lock, a load pending. */
static int ovl_poll(struct poulsback_overlay *o)
{
	int ret, idx;
	u32 dovsta;

	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	dovsta = ioread32(ovl_mmio(o) + OVL_DOVSTA);
	if (dovsta & OVL_LOADED) {
		o->loaded = o->written;
		ovl_check_buffer(o, dovsta);
	}
	return poulsback_display_exit(&o->window, idx, 0);
}

/* Under lock; sleeps between reads with the admission released. */
static int ovl_wait_loaded(struct poulsback_overlay *o)
{
	ktime_t end = ktime_add_us(ktime_get(), OVL_LOAD_US);
	int ret;

	while (o->loaded != o->written) {
		ret = ovl_poll(o);
		if (ret)
			return ret;
		if (o->loaded == o->written)
			break;
		if (ktime_after(ktime_get(), end)) {
			ret = ovl_missed(o);
			if (ret)
				return ret;
			end = ktime_add_us(ktime_get(), OVL_LOAD_US);
			continue;
		}
		usleep_range(200, 500);
	}
	return 0;
}

/* Under lock, no load pending. OVADD is written with the coefficient reload bit (as EMGD and
 * psb_video write it every time) and read back so that DOVSTA is read after it. */
static int ovl_load(struct poulsback_overlay *o)
{
	int ret, idx;
	u32 conf;

	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	memcpy(page_address(o->page), &o->shadow, sizeof(o->shadow));
	wmb();
	iowrite32(o->ovadd | 1, ovl_mmio(o) + OVL_OVADD);
	ioread32(ovl_mmio(o) + OVL_OVADD);
	o->written++;
	if (ioread32(ovl_mmio(o) + OVL_DOVSTA) & OVL_LOADED)
		o->early++;
	o->write_time = ktime_get();
	o->write_frame = ovl_pipe_frame(o, ovl_image_pipe(o), &conf, NULL);
	if (o->chip == POULSBACK_OVERLAY_OAKTRAIL)
		o->cycle = true;
	return poulsback_display_exit(&o->window, idx, 0);
}

/* Under lock: the linear gamma. */
static int ovl_gamma(struct poulsback_overlay *o)
{
	static const u32 gamma[] = {0x080808, 0x101010, 0x202020, 0x404040, 0x808080, 0xc0c0c0};
	int ret, idx;
	u32 i;

	ret = poulsback_display_enter(&o->window, &idx);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(gamma); i++)
		iowrite32(gamma[i], ovl_mmio(o) + OVL_OGAMC0 - 4 * i);
	return poulsback_display_exit(&o->window, idx, 0);
}

static void ovl_replace(struct poulsback_overlay *o, struct ovl_image *next)
{
	if (o->current_image == next)
		return;
	if (o->current_image)
		o->current_image->replaced = o->written;
	o->current_image = next;
	if (next)
		next->shown = true;
}

/* Under lock. A pipe the overlay is off on first loads the disabled image, the address check
 * without pixel fetches (HW-OVL-004); OCONFIG's pipe bit never changes while the overlay is on. */
static int ovl_show(struct poulsback_overlay *o, struct ovl_state *s, u32 pipe)
{
	struct poulsback_overlay_source src = s->src;
	struct poulsback_overlay_dest dst = s->dst;
	u32 base = s->image->gem ? s->image->gem_offset : poulsback_display_offset(&s->image->map),
	    i;
	u32 tables[5] = {src.width, src.height, dst.width, dst.height, src.format};
	int ret;

	for (i = 0; i < ARRAY_SIZE(src.base); i++)
		src.base[i] += base;
	dst.pipe = pipe;
	ret = ovl_wait_loaded(o);
	if (!ret && !o->on) {
		const ktime_t start = ktime_get();

		poulsback_overlay_build_off(&o->shadow, o->chip, pipe);
		memset(o->tables, 0, sizeof(o->tables));
		ret = ovl_load(o) ?: ovl_wait_loaded(o);
		drm_dbg_kms(o->plane.dev, "overlay park pipe %u: %d after %lld us\n", pipe, ret,
			    ktime_us_delta(ktime_get(), start));
		if (!ret)
			ret = ovl_gamma(o);
	}
	if (!ret) {
		poulsback_overlay_build(&o->shadow, o->chip, &src, &dst, s->colorkey & OVL_KEY_ON,
					s->colorkey, o->buffer1);
		if (!poulsback_overlay_rgb(src.format))
			poulsback_overlay_set_colour(&o->shadow, &s->colour);
		if (memcmp(tables, o->tables, sizeof(tables))) {
			if (!poulsback_overlay_build_coefficients(&o->shadow, o->chip, &src, &dst))
				ret = POULSBACK_ERRSITE(-EINVAL);
			memcpy(o->tables, tables, sizeof(tables));
		}
	}
	if (!ret)
		ret = ovl_load(o);
	if (!ret) {
		o->buffer1 = !o->buffer1;
		ovl_replace(o, s->image);
		o->on = true;
		o->pipe = pipe;
	}
	return ret;
}

static void ovl_unmap(struct poulsback_overlay *o, struct ovl_image *m);

/* Under lock, the engine fetching nothing or the overlay held: cancels every waiting retirement and
 * does it here, so none is left after the remove path's workqueue flush. One whose work already
 * runs finishes itself, and that flush waits for it; it frees its image, so it must not be queued
 * again. */
static void ovl_retire_now(struct poulsback_overlay *o)
{
	struct ovl_image *m, *next;

	list_for_each_entry_safe(m, next, &o->retiring, retiring)
	{
		if (!cancel_delayed_work(&m->retire))
			continue;
		list_del(&m->retiring);
		if (!o->held)
			ovl_unmap(o, m);
		else
			list_add_tail(&m->retiring, &o->kept);
	}
}

/* Under lock. Once the off image has loaded, no image is fetched. */
static int ovl_off(struct poulsback_overlay *o)
{
	int ret;

	ret = ovl_wait_loaded(o);
	if (!ret) {
		o->shadow.word[POULSBACK_OVL_OCMD / 4] = 0;
		ret = ovl_load(o);
	}
	if (!ret) {
		ovl_replace(o, NULL);
		o->on = false;
		o->buffer1 = false;
		o->borrowed = false;
		ret = ovl_wait_loaded(o);
	}
	if (!ret)
		ovl_retire_now(o);
	return ret;
}

/* Under lock. Power comes first, so no window exists unpowered. */
static int ovl_session(struct poulsback_overlay *o)
{
	struct drm_device *dev = o->plane.dev;
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct sgx535_epoch_snapshot epoch;
	u32 offset;
	int ret, idx;

	sgx535_epoch_snapshot(&epoch);
	if (!epoch.bound || epoch.loss)
		return POULSBACK_ERRSITE(-ESTALE);
	ret = gma_display_get(dev);
	if (ret)
		return ret;
	/* -EBUSY, not -EAGAIN: drmIoctl repeats EAGAIN at once. */
	if (!gma_power_begin(dev, false)) {
		ret = -EBUSY;
		goto put;
	}
	ret = poulsback_display_window_init(&o->window, dev, epoch.epoch);
	if (ret)
		goto power;
	if (o->chip == POULSBACK_OVERLAY_POULSBO) {
		/* A physical address on Poulsbo. */
		o->ovadd = (u32)page_to_phys(o->page);
	} else {
		/* A 64 KiB-aligned GTT offset on Oak Trail. */
		o->slot = (struct resource){};
		ret = psb_gtt_allocate_resource(p, &o->slot, "poulsback-overlay-registers",
						PAGE_SIZE, SZ_64K, false, &offset);
		if (ret)
			goto window;
		ret = poulsback_display_enter(&o->window, &idx);
		if (!ret)
			ret = poulsback_display_exit(
				&o->window, idx,
				poulsback_display_gtt_store(dev, o->window.epoch, 0, &o->slot,
							    &o->page, NULL));
		if (ret) {
			release_resource(&o->slot);
			goto window;
		}
		o->ovadd = o->slot.start - p->gtt_mem->start;
	}
	o->active = true;
	o->ocbuf_logged = false;
	return 0;
window:
	poulsback_display_window_fini(&o->window);
power:
	gma_power_end(dev);
put:
	gma_display_put(dev);
	return ret;
}

/* Under lock: a session and its module reference, so no unload starts while it exists. */
static int ovl_begin(struct poulsback_overlay *o)
{
	int ret;

	if (o->active)
		return 0;
	if (!try_module_get(THIS_MODULE))
		return POULSBACK_ERRSITE(-ENODEV);
	ret = ovl_session(o);
	if (ret)
		module_put(THIS_MODULE);
	return ret;
}

/* Under lock, off with no image mapped. */
static void ovl_end(struct poulsback_overlay *o)
{
	struct drm_device *dev = o->plane.dev;
	int ret = 0, idx;

	if (o->chip == POULSBACK_OVERLAY_OAKTRAIL) {
		ret = poulsback_display_enter(&o->window, &idx);
		if (!ret)
			ret = poulsback_display_exit(
				&o->window, idx,
				poulsback_display_gtt_store(dev, o->window.epoch, 0, &o->slot, NULL,
							    NULL));
		if (ret && module_is_live(THIS_MODULE)) {
			ovl_hold(o, ret);
			return;
		}
		/* During an unload nothing holds. The GTT may still map the register page and a
		 * load that never latched may read it, so the page is kept for the boot. */
		if (ret) {
			drm_err(dev, "overlay register page left in the GTT at unload (%d); kept\n",
				ret);
			o->page_kept = true;
		}
		release_resource(&o->slot);
	}
	poulsback_display_window_fini(&o->window);
	gma_power_end(dev);
	gma_display_put(dev);
	o->active = false;
	module_put(THIS_MODULE);
}

/* Under lock; the last image ends an idle session. */
static void ovl_unmap(struct poulsback_overlay *o, struct ovl_image *m)
{
	int ret;

	if (m->gem) {
		drm_framebuffer_put(m->gem);
		kfree(m);
		if (!--o->images && !o->on)
			ovl_end(o);
		return;
	}
	mutex_lock(&o->window.lock);
	ret = poulsback_display_unmap(&m->map);
	mutex_unlock(&o->window.lock);
	if (ret) {
		drm_err(o->plane.dev, "overlay framebuffer kept mapped (%d)\n", ret);
		ovl_hold(o, ret);
		list_add_tail(&m->retiring, &o->kept);
		return;
	}
	kfree(m);
	if (!--o->images && !o->on)
		ovl_end(o);
}

/* Under lock: 0 once the write that replaced m has loaded. */
static int ovl_settled(struct poulsback_overlay *o, struct ovl_image *m)
{
	int ret;

	if (o->held)
		return -EIO;
	if (o->loaded < m->replaced) {
		ret = ovl_poll(o);
		if (ret)
			return ret;
	}
	return o->loaded >= m->replaced ? 0 : -EAGAIN;
}

static void ovl_retire(struct work_struct *work)
{
	struct ovl_image *m = container_of(to_delayed_work(work), struct ovl_image, retire);
	struct poulsback_overlay *o = m->ovl;
	int ret;

	mutex_lock(&o->lock);
	ret = ovl_settled(o, m);
	if (ret == -EAGAIN && m->polls >= OVL_RETIRE_POLLS) {
		ret = ovl_missed(o) ?: -EAGAIN;
		m->polls = OVL_RETIRE_POLLS / 2;
	}
	if (ret == -EAGAIN) {
		m->polls++;
		queue_delayed_work(to_drm_psb_private(o->plane.dev)->poulsback_display_wq,
				   &m->retire, msecs_to_jiffies(OVL_RETIRE_POLL_MS));
	} else {
		list_del(&m->retiring);
		if (!ret) {
			ovl_unmap(o, m);
		} else {
			if (!o->held)
				ovl_hold(o, ret);
			list_add_tail(&m->retiring, &o->kept);
		}
	}
	mutex_unlock(&o->lock);
}

/* The last plane state let go of m. A shown image waits for its replacement's load on the display
 * workqueue; a held overlay keeps every image. */
static void ovl_image_release(struct kref *ref)
{
	struct ovl_image *m = container_of(ref, struct ovl_image, ref);
	struct poulsback_overlay *o = m->ovl;

	mutex_lock(&o->lock);
	if (o->held) {
		list_add_tail(&m->retiring, &o->kept);
	} else if (!WARN_ON(m == o->current_image)) {
		if (!m->shown) {
			ovl_unmap(o, m);
		} else {
			list_add_tail(&m->retiring, &o->retiring);
			queue_delayed_work(to_drm_psb_private(o->plane.dev)->poulsback_display_wq,
					   &m->retire, 0);
		}
	}
	mutex_unlock(&o->lock);
}

static void ovl_image_put(struct ovl_image *m)
{
	if (m)
		kref_put(&m->ref, ovl_image_release);
}

static void ovl_reset(struct drm_plane *plane)
{
	struct ovl_state *s;

	if (plane->state) {
		plane->funcs->atomic_destroy_state(plane, plane->state);
		plane->state = NULL;
	}
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return;
	__drm_atomic_helper_plane_reset(plane, &s->base);
	poulsback_overlay_default_colour(to_ovl(plane)->chip, &s->colour);
}

/* The properties' values at load. */
static void ovl_defaults(struct drm_plane *plane, struct drm_plane_state *ps)
{
	struct ovl_state *s = to_ovl_state(ps);

	s->colorkey = 0;
	poulsback_overlay_default_colour(to_ovl(plane)->chip, &s->colour);
	ps->color_encoding = DRM_COLOR_YCBCR_BT601;
	ps->color_range = DRM_COLOR_YCBCR_LIMITED_RANGE;
}

static struct drm_plane_state *ovl_duplicate_state(struct drm_plane *plane)
{
	struct ovl_state *s = kmemdup(to_ovl_state(plane->state), sizeof(*s), GFP_KERNEL);

	if (!s)
		return NULL;
	__drm_atomic_helper_plane_duplicate_state(plane, &s->base);
	if (s->image)
		kref_get(&s->image->ref);
	return &s->base;
}

static void ovl_destroy_state(struct drm_plane *plane, struct drm_plane_state *ps)
{
	struct ovl_state *s = to_ovl_state(ps);

	__drm_atomic_helper_plane_destroy_state(ps);
	ovl_image_put(s->image);
	kfree(s);
}

static int ovl_set_property(struct drm_plane *plane, struct drm_plane_state *ps,
			    struct drm_property *property, u64 value)
{
	struct poulsback_overlay *o = to_ovl(plane);
	struct ovl_state *s = to_ovl_state(ps);

	if (property == o->colorkey)
		s->colorkey = (u32)value;
	else if (property == o->brightness)
		s->colour.brightness = (s32)(s64)value;
	else if (property == o->contrast)
		s->colour.contrast = (u32)value;
	else if (property == o->saturation)
		s->colour.saturation = (u32)value;
	else
		return -EINVAL;
	return 0;
}

static int ovl_get_property(struct drm_plane *plane, const struct drm_plane_state *ps,
			    struct drm_property *property, u64 *value)
{
	const struct ovl_state *s = container_of(ps, struct ovl_state, base);
	struct poulsback_overlay *o = to_ovl(plane);

	if (property == o->colorkey)
		*value = s->colorkey;
	else if (property == o->brightness)
		*value = (u64)(s64)s->colour.brightness;
	else if (property == o->contrast)
		*value = s->colour.contrast;
	else if (property == o->saturation)
		*value = s->colour.saturation;
	else
		return -EINVAL;
	return 0;
}

static bool ovl_format_mod_supported(struct drm_plane *plane, u32 format, u64 modifier)
{
	return modifier == DRM_FORMAT_MOD_LINEAR;
}

static int ovl_debugfs_show(struct seq_file *f, void *unused)
{
	static const u32 words[] = {
		POULSBACK_OVL_OCMD,	 POULSBACK_OVL_OCONFIG, POULSBACK_OVL_OBUF_0Y,
		POULSBACK_OVL_OBUF_0U,	 POULSBACK_OVL_OSTRIDE, POULSBACK_OVL_DWINPOS,
		POULSBACK_OVL_DWINSZ,	 POULSBACK_OVL_SWIDTH,	POULSBACK_OVL_SHEIGHT,
		POULSBACK_OVL_YRGBSCALE, POULSBACK_OVL_UVSCALE, POULSBACK_OVL_UVSCALEV,
		POULSBACK_OVL_DCLRKM};
	struct poulsback_overlay *o = f->private;
	int ret, idx;
	u32 i;

	mutex_lock(&o->lock);
	seq_printf(f, "overlay %s %s pipe %u held %d session %d images %u stuck %d borrowed %d\n",
		   o->chip == POULSBACK_OVERLAY_POULSBO ? "poulsbo" : "oaktrail",
		   o->on ? "on" : "off", o->pipe, o->held, o->active, o->images, o->stuck,
		   o->borrowed);
	seq_printf(f,
		   "ovadd 0x%08x writes %llu loaded %llu early %u missed %u ocbuf %u cycle %d "
		   "cycles %u refused %u%s%s\n",
		   o->ovadd, o->written, o->loaded, o->early, o->missed, o->ocbuf, o->cycle,
		   o->cycles, o->refused, o->refused_reason ? " reason " : "",
		   o->refused_reason ?: "");
	ret = o->active ? poulsback_display_enter(&o->window, &idx) : -ENODATA;
	if (!ret) {
		seq_printf(f, "OVADD 0x%08x DOVSTA 0x%08x OGAMC", ioread32(ovl_mmio(o) + OVL_OVADD),
			   ioread32(ovl_mmio(o) + OVL_DOVSTA));
		for (i = 0; i < 6; i++)
			seq_printf(f, " 0x%06x", ioread32(ovl_mmio(o) + OVL_OGAMC0 - 4 * i));
		seq_putc(f, '\n');
		ret = poulsback_display_exit(&o->window, idx, 0);
	}
	if (ret)
		seq_printf(f, "registers %s (%d)\n", o->active ? "refused" : "outside a session",
			   ret);
	for (i = 0; i < ARRAY_SIZE(words); i++)
		seq_printf(f, "image[0x%02x] 0x%08x\n", words[i],
			   poulsback_overlay_word(&o->shadow, words[i]));
	mutex_unlock(&o->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ovl_debugfs);

static int ovl_late_register(struct drm_plane *plane)
{
	debugfs_create_file("poulsback_overlay", 0444, plane->dev->primary->debugfs_root,
			    to_ovl(plane), &ovl_debugfs_fops);
	return 0;
}

void poulsback_overlay_master_gone(struct drm_device *dev, struct drm_file *file)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	int ret;

	if (!file->was_master || !dev->mode_config.num_crtc)
		return;
	plane = ovl_plane(dev);
	if (!plane)
		return;
	/* master_mutex keeps a new master out until the commit is done, as DRM's internal master
	 * acquire does for fbdev's restore. The order is master_mutex, then the modeset locks. */
	mutex_lock(&dev->master_mutex);
	if (dev->master)
		goto unlock;
	/* Inside master_mutex: a master's drop holds it while it waits for the display's users. */
	if (gma_display_get(dev)) {
		drm_dbg_kms(dev, "overlay defaults kept: the display gate is closed\n");
		goto unlock;
	}
	state = drm_atomic_state_alloc(dev);
	if (!state)
		goto put;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
retry:
	ps = drm_atomic_get_plane_state(state, plane);
	ret = PTR_ERR_OR_ZERO(ps);
	if (!ret)
		ret = drm_atomic_set_crtc_for_plane(ps, NULL);
	if (!ret) {
		drm_atomic_set_fb_for_plane(ps, NULL);
		ovl_defaults(plane, ps);
		ret = drm_atomic_commit(state);
	}
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret)
		drm_err(dev, "overlay defaults not restored (%d)\n", ret);
put:
	gma_display_put(dev);
unlock:
	mutex_unlock(&dev->master_mutex);
}

/* The MSVDX clock-gating override and the auto-clock-gating disable bits the video sets before a
 * kick. A firmware load behind the cycle's closed gate skips that write, so the cycle sets them. */
#define OVL_MSVDX_CLOCKGATING 0x2064
#define OVL_MSVDX_CLOCKGATING_OFF 0x000101ffU

/* For the first cycle's log line. */
struct ovl_cycle_seen {
	u32 gate, gate_up, enable_up, mask_up, identity_up;
	bool unknown;
};

/* The panel sequencer's power-cycle delay must be over before the island goes down. */
static int ovl_panel_rest(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i;
	u32 status;

	for (i = 0; i < 5000; i++) {
		status = PSB_RVDC32(PP_STATUS);
		if (status == U32_MAX)
			return POULSBACK_ERRSITE(-EIO);
		if (!(status & PP_CYCLE_DELAY_ACTIVE))
			return 0;
		usleep_range(1000, 2000);
	}
	return POULSBACK_ERRSITE(-ETIMEDOUT);
}

/* Waits up to 100 ms for the short display users (backlight, lid, ASLE, a video reload) to finish.
 * base counts the caller's and the overlay session's; GEM bindings and display owners stay. A user
 * waiting for the caller's locks (a hotplug work) never leaves, and the cycle waits for the next
 * drop. */
static int ovl_display_drain(struct drm_device *dev, unsigned int base)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned int i, users, owners;
	unsigned long flags;

	for (i = 0;; i++) {
		owners = !!READ_ONCE(dev_priv->poulsback_display_owners[0]) +
			 !!READ_ONCE(dev_priv->poulsback_display_owners[1]);
		spin_lock_irqsave(&dev->event_lock, flags);
		users = dev_priv->poulsback_display_users - dev_priv->poulsback_display_bindings;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		if (users <= base + owners)
			return 0;
		if (i == 100)
			return POULSBACK_REFUSE(-EBUSY);
		usleep_range(1000, 1100);
	}
}

/* Power-cycles the display island, as the GMA600 vendor driver cycles it when its pipes go off; the
 * steps and their order are in docs/internals/kernel/overlay.md "Oak Trail island power cycle".
 * Every pipe is off, and master_mutex and the modeset locks are held. A failure after the
 * power-down request leaves the island unknown and the display gate closed until reboot. */
static int ovl_display_cycle(struct drm_device *dev, unsigned int users,
			     struct ovl_cycle_seen *seen, const char **reason)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pci = to_pci_dev(dev->dev);
	const u32 engines = _PSB_IRQ_SGX_FLAG | _PSB_IRQ_MSVDX_FLAG;
	const u32 root = dev_priv->gtt.gtt_phys_start & (u32)PAGE_MASK;
	unsigned long flags;
	u32 display, live, i;
	u16 gmch = 0, posted = 0;
	bool busy, sgx, msvdx;
	int ret, cfg;

	spin_lock_irqsave(&dev->event_lock, flags);
	busy = dev_priv->poulsback_sleep_prepared;
	if (!busy) {
		dev_priv->poulsback_display_cycling = true;
		/* Set as the gate closes: an MSVDX cold boot behind the closed gate skips its own
		 * write, and no island is held through the drain and the panel waits below. */
		seen->gate = PSB_RVDC32(OVL_MSVDX_CLOCKGATING);
		PSB_WVDC32(seen->gate | OVL_MSVDX_CLOCKGATING_OFF, OVL_MSVDX_CLOCKGATING);
	}
	spin_unlock_irqrestore(&dev->event_lock, flags);
	if (busy) {
		*reason = "system-sleep";
		return POULSBACK_REFUSE(-EBUSY);
	}
	ret = ovl_display_drain(dev, users);
	if (ret) {
		*reason = "display-users";
		goto gate;
	}
	/* Pipe B's HDMI clock comes from the island. */
	if (PSB_RVDC32(PIPEBCONF) & PIPEACONF_ENABLE) {
		*reason = "pipe-b-on";
		ret = POULSBACK_REFUSE(-EBUSY);
		goto gate;
	}
	ret = poulsback_hdmi_cycle(dev, true);
	if (ret) {
		*reason = "hdmi-work";
		goto gate;
	}
	live = PSB_RVDC32(PSB_PGETBL_CTL);
	cfg = pci_read_config_word(pci, PSB_GMCH_CTRL, &gmch);
	if (cfg || gmch == U16_MAX || live == U32_MAX || (live & (u32)PAGE_MASK) != root) {
		ret = POULSBACK_ERRSITE(-EIO);
		goto hdmi;
	}
	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	display = dev_priv->vdc_irq_mask & ~engines;
	dev_priv->vdc_irq_mask &= engines;
	PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
	synchronize_irq(pci->irq);
	WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, current);
	ret = dev_priv->ops->save_regs(dev);
	WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, NULL);
	/* The panel off first, so its cycle delay is the one this off starts. */
	if (!ret)
		ret = oaktrail_sleep_blank(dev);
	if (!ret)
		ret = ovl_panel_rest(dev);
	if (ret)
		goto display;
	/* Held only while the island is off and the engines are routed again, so an engine's power
	 * or route change waits microseconds, never for a panel. */
	mutex_lock(&dev_priv->poulsback_island_lock);
	seen->unknown = true;
	ret = oaktrail_display_island(dev, false);
	if (!ret)
		ret = oaktrail_display_island(dev, true);
	if (!ret) {
		seen->gate_up = PSB_RVDC32(OVL_MSVDX_CLOCKGATING);
		seen->enable_up = PSB_RVDC32(PSB_INT_ENABLE_R);
		seen->mask_up = PSB_RVDC32(PSB_INT_MASK_R);
		seen->identity_up = PSB_RVDC32(PSB_INT_IDENTITY_R);
		PSB_WVDC32(root | _PSB_PGETBL_ENABLED, PSB_PGETBL_CTL);
		cfg = pci_write_config_word(pci, PSB_GMCH_CTRL, gmch | _PSB_GMCH_ENABLED);
		if (!cfg)
			cfg = pci_read_config_word(pci, PSB_GMCH_CTRL, &posted);
		live = PSB_RVDC32(PSB_PGETBL_CTL);
		/* Compared without the enable bits: PGETBL_CTL's may read 0 (HW-GMA600-008). */
		if (cfg || posted == U16_MAX || ((posted ^ gmch) & ~_PSB_GMCH_ENABLED) ||
		    live == U32_MAX || (live & (u32)PAGE_MASK) != root)
			ret = POULSBACK_ERRSITE(-EIO);
	}
	if (!ret) {
		PSB_WVDC32(seen->gate | OVL_MSVDX_CLOCKGATING_OFF, OVL_MSVDX_CLOCKGATING);
		spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
		PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
		PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
		sgx = dev_priv->vdc_irq_mask & _PSB_IRQ_SGX_FLAG;
		msvdx = dev_priv->vdc_irq_mask & _PSB_IRQ_MSVDX_FLAG;
		spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
		/* An SGX or MSVDX event raised while the island's reset route was closed may not
		 * have latched. The graphics and video islands stay on while this lock is held. */
		if (sgx)
			gma_sgx_service(dev);
		if (msvdx)
			poulsback_video_route_opened(dev);
	}
	mutex_unlock(&dev_priv->poulsback_island_lock);
	if (!ret) {
		WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, current);
		ret = dev_priv->ops->restore_regs(dev);
		WRITE_ONCE(dev_priv->poulsback_pm_i2c_owner, NULL);
	}
	if (ret) {
		/* Nothing is published into an island of unknown state: the gate stays closed and
		 * the HDMI unit gated until reboot, and system sleep is refused. The engines keep
		 * their routes. */
		spin_lock_irqsave(&dev->event_lock, flags);
		dev_priv->poulsback_display_island_unknown = true;
		spin_unlock_irqrestore(&dev->event_lock, flags);
		/* Orders the state before the waitqueue check; a GEM fault may wait for the cycle's
		 * end (gma_display_cycle_wait). */
		smp_mb();
		wake_up_var(&dev_priv->poulsback_display_cycling);
		drm_err(dev,
			"display island state unknown after its cycle (%d): held until reboot\n",
			ret);
		return ret;
	}
	seen->unknown = false;
display:
	spin_lock_irqsave(&dev_priv->irqmask_lock, flags);
	dev_priv->vdc_irq_mask |= display;
	for (i = 0; i < 2; i++) {
		const u32 reg = i ? PIPEBSTAT : PIPEASTAT;

		if (!(dev_priv->pipestat[i] & PIPE_LEGACY_BLC_EVENT_ENABLE))
			continue;
		/* The lower status half is write-one-to-clear. */
		PSB_WVDC32((PSB_RVDC32(reg) & 0x7fff0000U) | PIPE_LEGACY_BLC_EVENT_ENABLE, reg);
	}
	PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
	PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
	spin_unlock_irqrestore(&dev_priv->irqmask_lock, flags);
hdmi:
	poulsback_hdmi_cycle(dev, false);
gate:
	spin_lock_irqsave(&dev->event_lock, flags);
	dev_priv->poulsback_display_cycling = false;
	spin_unlock_irqrestore(&dev->event_lock, flags);
	smp_mb();
	wake_up_var(&dev_priv->poulsback_display_cycling);
	/* With the gate open: a firmware brightness request and a hotplug work run during the
	 * cycle were refused. */
	psb_intel_opregion_asle_resume(dev);
	poulsback_hdmi_reprobe(dev);
	return ret;
}

/* Under lock, after an island power cycle: the engine is reset (OVADD 0, nothing pending or shown),
 * so a hold ends here and the kept images are unmapped. */
static void ovl_island_reset(struct poulsback_overlay *o)
{
	struct ovl_image *m, *next;
	LIST_HEAD(kept);

	o->held = false;
	WRITE_ONCE(o->stuck, false);
	o->ocbuf_run = 0;
	o->on = false;
	o->buffer1 = false;
	o->current_image = NULL;
	o->loaded = o->written;
	o->rewritten = o->written;
	memset(o->tables, 0, sizeof(o->tables));
	/* One whose unmap fails again goes back to kept. */
	list_splice_init(&o->kept, &kept);
	list_for_each_entry_safe(m, next, &kept, retiring)
	{
		list_del(&m->retiring);
		ovl_unmap(o, m);
	}
	if (o->active && !o->images && !o->held)
		ovl_end(o);
}

/* o->lock held. True when it starts a run of refusals, which is logged once. */
static bool ovl_cycle_refused(struct poulsback_overlay *o, const char *reason)
{
	bool log = !o->refused_logged;

	o->refused++;
	o->refused_reason = reason;
	o->refused_logged = true;
	return log;
}

static void ovl_cycle_refused_log(struct drm_device *dev, bool log, const char *reason)
{
	if (log)
		drm_info(
			dev,
			"overlay: display island cycle deferred (%s): due at the next master drop\n",
			reason ?: "busy");
	else
		drm_dbg_kms(dev, "overlay: display island cycle deferred (%s)\n", reason ?: "busy");
}

/* An overlay engine left bound to a pipe that stopped has been seen to stop latching loads or keep
 * a wrong buffer status until reboot; an island cycle resets it (HW-GMA600-016). One cycle is due
 * after any overlay use. */
void poulsback_overlay_master_drop(struct drm_device *dev)
{
	struct drm_modeset_acquire_ctx ctx;
	struct ovl_cycle_seen seen = {};
	struct poulsback_overlay *o;
	const char *reason = NULL;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	bool held, first, log = false;
	int ret;

	if (!dev->mode_config.num_crtc)
		return;
	plane = ovl_plane(dev);
	if (!plane || to_ovl(plane)->chip != POULSBACK_OVERLAY_OAKTRAIL ||
	    !oaktrail_sleep_supported(dev))
		return;
	o = to_ovl(plane);
	mutex_lock(&o->lock);
	ret = o->cycle;
	if (ret && gma_display_get(dev)) {
		/* The gate is closed for system sleep, which defers the cycle, or for good after a
		 * cycle of unknown outcome. */
		bool sleeping = READ_ONCE(to_drm_psb_private(dev)->poulsback_sleep_prepared);

		if (sleeping) {
			reason = "system-sleep";
			log = ovl_cycle_refused(o, reason);
		}
		mutex_unlock(&o->lock);
		if (sleeping) {
			ret = POULSBACK_REFUSE(-EBUSY);
			ovl_cycle_refused_log(dev, log, reason);
		}
		return;
	}
	mutex_unlock(&o->lock);
	if (!ret)
		return;
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_atomic_helper_disable_all(dev, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	/* Such as by a display owner still showing or with images mapped. */
	if (ret == -EBUSY)
		reason = "pipe-disable";
	mutex_lock(&o->lock);
	held = o->held || o->stuck;
	/* Off unless held: the CRTCs are off, so a held image is not fetched. */
	if (!ret && o->on && !o->held)
		ret = POULSBACK_ERRSITE(-EINVAL);
	if (!ret) {
		ret = ovl_display_cycle(dev, 1 + o->active, &seen, &reason);
		/* The next DPMS on must be a full mode set: the island lost what restore_regs does
		 * not write (pipe B, the HDMI unit and its PLL). */
		drm_for_each_crtc(crtc, dev) to_gma_crtc(crtc)->programmed = false;
	}
	/* A failed cycle is not retried; one refused for now is due at the next drop. */
	o->cycle = ret == -EBUSY;
	if (ret == -EBUSY) {
		log = ovl_cycle_refused(o, reason);
	} else {
		o->refused_reason = NULL;
		o->refused_logged = false;
	}
	first = !o->cycles;
	if (seen.unknown && !o->island_unknown) {
		/* The module stays: a new load would not know the island's state. */
		o->island_unknown = true;
		__module_get(THIS_MODULE);
	}
	if (!ret) {
		o->cycles++;
		ovl_island_reset(o);
	}
	mutex_unlock(&o->lock);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	gma_display_put(dev);
	if (!ret && first)
		drm_info(dev,
			 "overlay: first display island cycle: MSVDX clock gating 0x%08x, 0x%08x "
			 "after power-up (restored); INT_ENABLE 0x%08x INT_MASK 0x%08x "
			 "INT_IDENTITY 0x%08x after power-up\n",
			 seen.gate, seen.gate_up, seen.enable_up, seen.mask_up, seen.identity_up);
	if (ret == -EBUSY)
		ovl_cycle_refused_log(dev, log, reason);
	else if (ret)
		drm_err(dev, "overlay: display island cycle failed (%d)\n", ret);
	else if (held)
		drm_info(dev,
			 "overlay: display island power-cycled; the overlay is usable again\n");
	else
		drm_dbg_kms(dev, "overlay: display island power-cycled\n");
}

bool poulsback_overlay_retained(struct drm_device *dev)
{
	struct drm_plane *plane;
	struct poulsback_overlay *o;
	bool retained;

	/* A load that failed before the mode config has no overlay. */
	if (!dev->mode_config.num_crtc)
		return false;
	plane = ovl_plane(dev);
	if (!plane)
		return false;
	o = to_ovl(plane);
	mutex_lock(&o->lock);
	retained = o->held || o->active || o->island_unknown;
	mutex_unlock(&o->lock);
	return retained;
}

/* Mode-config cleanup, after psb_driver_unload, which destroyed the display workqueue (NULL then)
 * unless it kept the device. An overlay still on, or a session still active after the state's image
 * is let go, is held: its register page, window, images and module reference stay for the boot and
 * only the plane goes. No module unload starts while a session exists, so that hold arises only at
 * an unbind. */
static void ovl_destroy(struct drm_plane *plane)
{
	struct poulsback_overlay *o = to_ovl(plane);
	struct workqueue_struct *wq = to_drm_psb_private(plane->dev)->poulsback_display_wq;
	bool held;

	mutex_lock(&o->lock);
	if (o->on && !o->held)
		ovl_hold(o, -EBUSY);
	mutex_unlock(&o->lock);
	if (plane->state) {
		ovl_destroy_state(plane, plane->state);
		plane->state = NULL;
	}
	mutex_lock(&o->lock);
	ovl_retire_now(o);
	mutex_unlock(&o->lock);
	if (wq)
		flush_workqueue(wq);
	/* Read again after every release above and the flush. */
	mutex_lock(&o->lock);
	if (o->active && !o->held)
		ovl_hold(o, -EBUSY);
	ovl_retire_now(o);
	held = o->held;
	WARN_ON(!list_empty(&o->retiring));
	mutex_unlock(&o->lock);
	drm_plane_cleanup(plane);
	if (held)
		return;
	if (!o->page_kept) {
		set_memory_wb((unsigned long)page_address(o->page), 1);
		__free_page(o->page);
	}
	mutex_destroy(&o->lock);
	kfree(o);
}

static const struct drm_plane_funcs ovl_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = ovl_destroy,
	.reset = ovl_reset,
	.atomic_duplicate_state = ovl_duplicate_state,
	.atomic_destroy_state = ovl_destroy_state,
	.atomic_set_property = ovl_set_property,
	.atomic_get_property = ovl_get_property,
	.late_register = ovl_late_register,
	.format_mod_supported = ovl_format_mod_supported,
};

static enum poulsback_overlay_format ovl_format(u32 fourcc)
{
	switch (fourcc) {
	case DRM_FORMAT_YUYV:
		return POULSBACK_OVERLAY_YUYV;
	case DRM_FORMAT_UYVY:
		return POULSBACK_OVERLAY_UYVY;
	case DRM_FORMAT_YUV420:
		return POULSBACK_OVERLAY_YUV420;
	case DRM_FORMAT_YVU420:
		return POULSBACK_OVERLAY_YVU420;
	case DRM_FORMAT_XRGB8888:
		return POULSBACK_OVERLAY_XRGB8888;
	default:
		return POULSBACK_OVERLAY_NV12;
	}
}

/* Whether the client left its part of the state, properties included, as it was. old may be
 * NULL. */
static bool ovl_untouched(const struct drm_plane_state *old, const struct drm_plane_state *ps)
{
	const struct ovl_state *a = container_of(old, struct ovl_state, base);
	const struct ovl_state *b = container_of(ps, struct ovl_state, base);

	if (!old || old->color_encoding != ps->color_encoding ||
	    old->color_range != ps->color_range || a->colorkey != b->colorkey ||
	    a->colour.brightness != b->colour.brightness ||
	    a->colour.contrast != b->colour.contrast ||
	    a->colour.saturation != b->colour.saturation)
		return false;
	return old->fb == ps->fb && old->crtc == ps->crtc && old->crtc_x == ps->crtc_x &&
	       old->crtc_y == ps->crtc_y && old->crtc_w == ps->crtc_w &&
	       old->crtc_h == ps->crtc_h && old->src_x == ps->src_x && old->src_y == ps->src_y &&
	       old->src_w == ps->src_w && old->src_h == ps->src_h;
}

/* crtc's state is not added to the commit: the core warns when a driver adds an enabled CRTC (an
 * HDMI pipe in DPMS off) to a commit that may not set modes. */
static int ovl_crtc_active(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	int ret;

	if (cs)
		return cs->active;
	ret = drm_modeset_lock(&crtc->mutex, state->acquire_ctx);
	if (ret)
		return ret;
	return crtc->state->active;
}

static int ovl_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	static const char *const refusals[] = {
		[POULSBACK_OVERLAY_SOURCE_SIZE] = "source size",
		[POULSBACK_OVERLAY_SOURCE_ALIGN] = "source alignment",
		[POULSBACK_OVERLAY_DEST] = "destination",
		[POULSBACK_OVERLAY_DOWNSCALE] = "downscale",
		[POULSBACK_OVERLAY_CLOCK] = "dot clock",
	};
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct ovl_state *s = to_ovl_state(ps);
	struct drm_framebuffer *fb = ps->fb;
	enum poulsback_overlay_refusal refusal;
	struct drm_crtc_state *cs;
	bool full, held;
	int ret, beside = 0;

	s->wait = false;
	if (!fb || !ps->crtc) {
		/* A duplicated state keeps the old one's visibility. */
		ps->visible = false;
		return 0;
	}
	cs = drm_atomic_get_new_crtc_state(state, ps->crtc);
	if (WARN_ON(!cs))
		return -EINVAL;
	s->wait = cs->event != NULL;
	/* gma500's own framebuffer, or I420 planes of two pitches: a client's choice, so a debug
	 * line and no errsite. */
	if (!poulsback_framebuffer_is_object(fb) ||
	    (fb->format->num_planes == 3 && fb->pitches[2] != fb->pitches[1])) {
		drm_dbg_kms(plane->dev, "overlay: framebuffer refused\n");
		return -EINVAL;
	}
	/* Any upscale; a downscale below 4.0 (HW-OVL-003). */
	ret = drm_atomic_helper_check_plane_state(ps, cs, 1, (4 << 16) - 1, true, true);
	/* The helper reads enable; a pipe in DPMS off shows nothing either. */
	if (!ret && !cs->active)
		ps->visible = false;
	if (ret || !ps->visible)
		return ret;
	s->src = (struct poulsback_overlay_source){
		.format = ovl_format(fb->format->format),
		.base = {fb->offsets[0], fb->offsets[1], fb->offsets[2]},
		.pitch = {fb->pitches[0], fb->pitches[1]},
		.x = (ps->src.x1 >> 16) & ~1,
		.y = (ps->src.y1 >> 16) & ~1,
		.bt709 = ps->color_encoding == DRM_COLOR_YCBCR_BT709,
	};
	s->src.width = ((ps->src.x2 >> 16) - s->src.x) & ~1;
	s->src.height = ((ps->src.y2 >> 16) - s->src.y) & ~1;
	/* An odd edge is refused (HW-OVL-003), not rounded: the client keys the exact rectangle,
	 * and a rounded one would show the video a pixel off its key. */
	s->dst = (struct poulsback_overlay_dest){
		.x = ps->dst.x1,
		.y = ps->dst.y1,
		.width = ps->dst.x2 - ps->dst.x1,
		.height = ps->dst.y2 - ps->dst.y1,
	};
	refusal = poulsback_overlay_check(&s->src, &s->dst, cs->mode.hdisplay, cs->mode.vdisplay,
					  cs->adjusted_mode.crtc_clock);
	full = ps->color_range == DRM_COLOR_YCBCR_FULL_RANGE;
	held = READ_ONCE(to_ovl(plane)->held) || READ_ONCE(to_ovl(plane)->stuck);
	/* Beside pipe B (the two-pipe FIFO split) XRGB8888 on pipe A latched FIFO underruns, and no
	 * RGB picture was seen there (HW-OVL-006). A pipe B lit later leaves the shown image to the
	 * next commit, which this refuses. */
	if (!refusal && to_ovl(plane)->chip == POULSBACK_OVERLAY_OAKTRAIL &&
	    poulsback_overlay_rgb(s->src.format) && to_gma_crtc(ps->crtc)->pipe == 0) {
		beside = ovl_crtc_active(state,
					 to_drm_psb_private(plane->dev)->pipe_to_crtc_mapping[1]);
		if (beside < 0)
			return beside;
	}
	if (!refusal && !full && !held && !beside)
		return 0;
	/* A state the client did not change, taken in for its pipe's mode set or DPMS change, hides
	 * the overlay rather than fail that commit. */
	if (drm_atomic_crtc_needs_modeset(cs) &&
	    ovl_untouched(drm_atomic_get_old_plane_state(state, plane), ps)) {
		ps->visible = false;
		return 0;
	}
	if (held)
		return -EIO;
	if (beside) {
		drm_dbg_kms(plane->dev, "overlay: XRGB8888 on pipe A beside pipe B refused\n");
		return -EINVAL;
	}
	drm_dbg_kms(plane->dev, "overlay: %s refused\n",
		    refusal ? refusals[refusal] : "full range");
	return -EINVAL;
}

/* A state that shows nothing holds no image, so an overlay that is off ends its session once its
 * images retire. */
static int ovl_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	struct poulsback_overlay *o = to_ovl(plane);
	struct ovl_state *s = to_ovl_state(ps);
	struct ovl_image *m;
	int ret;

	if (s->image && ps->fb && ps->visible &&
	    (s->image->gem ? s->image->gem->obj[0] : s->image->map.object) == ps->fb->obj[0])
		return poulsback_display_psb_prepare_writers(ps);
	ovl_image_put(s->image);
	s->image = NULL;
	if (!ps->fb || !ps->visible)
		return 0;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	mutex_lock(&o->lock);
	ret = o->held || o->stuck ? -EIO : ovl_begin(o);
	if (!ret && !poulsback_framebuffer_gem_offset(ps->fb, &m->gem_offset)) {
		drm_framebuffer_get(ps->fb);
		m->gem = ps->fb;
		o->images++;
	} else if (!ret) {
		mutex_lock(&o->window.lock);
		ret = poulsback_display_map(&o->window, ps->fb->obj[0], &m->map);
		mutex_unlock(&o->window.lock);
		if (!ret)
			o->images++;
		else if (!o->images && !o->on)
			ovl_end(o);
	}
	mutex_unlock(&o->lock);
	if (ret) {
		kfree(m);
		return ret;
	}
	kref_init(&m->ref);
	m->ovl = o;
	INIT_DELAYED_WORK(&m->retire, ovl_retire);
	s->image = m;
	return poulsback_display_psb_prepare_writers(ps);
}

static const struct drm_plane_helper_funcs ovl_helper_funcs = {
	.atomic_check = ovl_atomic_check,
	.prepare_fb = ovl_prepare_fb,
};

/* A primary plane's scaled image shown by the overlay (docs/internals/kernel/overlay.md): the
 * overlay's state copies the primary's framebuffer, CRTC and rectangles, also through commits that
 * leave that primary out. A client's own frame on the overlay, or a second such primary, is refused
 * with -EINVAL, so the compositor scales the image itself. */
static int ovl_borrow(struct drm_atomic_state *state, struct drm_plane *plane)
{
	struct drm_plane_state *old_ps, *new_ps, *ps, *os;
	const struct drm_plane_state *from = NULL;
	bool gone = false, claimed, was;
	struct ovl_state *s;
	struct drm_plane *p;
	int i, ret;

	for_each_oldnew_plane_in_state(state, p, old_ps, new_ps, i)
	{
		if (p->type != DRM_PLANE_TYPE_PRIMARY)
			continue;
		gone |= poulsback_display_psb_borrowed(old_ps);
		if (!poulsback_display_psb_borrowed(new_ps))
			continue;
		if (from)
			return -EINVAL;
		from = new_ps;
	}
	if (!plane)
		return from ? -EINVAL : 0;
	if (!from && !gone && !drm_atomic_get_new_plane_state(state, plane))
		return 0;
	ps = drm_atomic_get_plane_state(state, plane);
	if (IS_ERR(ps))
		return PTR_ERR(ps);
	os = drm_atomic_get_old_plane_state(state, plane);
	s = to_ovl_state(ps);
	was = to_ovl_state(os)->borrowed;
	claimed = ps->fb && !(was && ovl_untouched(os, ps));
	/* A primary outside this commit keeps the image it lent. */
	if (was && !gone) {
		if (from)
			return -EINVAL;
		from = os;
	}
	if (from && claimed) {
		drm_dbg_kms(plane->dev, "overlay: in use, no scaled primary\n");
		return -EINVAL;
	}
	s->borrowed = !!from;
	if (!from) {
		if (!was || claimed)
			return 0;
		drm_atomic_set_fb_for_plane(ps, NULL);
		return drm_atomic_set_crtc_for_plane(ps, NULL);
	}
	ret = drm_atomic_set_crtc_for_plane(ps, from->crtc);
	if (ret)
		return ret;
	ps->crtc_x = from->crtc_x;
	ps->crtc_y = from->crtc_y;
	ps->crtc_w = from->crtc_w;
	ps->crtc_h = from->crtc_h;
	drm_atomic_set_fb_for_plane(ps, from->fb);
	ps->src_x = from->src_x;
	ps->src_y = from->src_y;
	ps->src_w = from->src_w;
	ps->src_h = from->src_h;
	s->colorkey = 0;
	return 0;
}

int poulsback_overlay_atomic_check(struct drm_atomic_state *state)
{
	struct drm_plane *plane = ovl_plane(state->dev);
	struct drm_crtc_state *old_cs, *new_cs;
	struct drm_plane_state *ps;
	struct drm_crtc *crtc;
	int i;

	if (!plane)
		return ovl_borrow(state, NULL);
	for_each_oldnew_crtc_in_state(state, crtc, old_cs, new_cs, i)
	{
		if (!(old_cs->plane_mask & drm_plane_mask(plane)) ||
		    (old_cs->active == new_cs->active && !drm_atomic_crtc_needs_modeset(new_cs)))
			continue;
		ps = drm_atomic_get_plane_state(state, plane);
		if (IS_ERR(ps))
			return PTR_ERR(ps);
	}
	return ovl_borrow(state, plane);
}

static struct poulsback_overlay *ovl_in_state(struct drm_atomic_state *state,
					      struct drm_plane_state **new_ps)
{
	struct drm_plane *plane = ovl_plane(state->dev);

	*new_ps = plane ? drm_atomic_get_new_plane_state(state, plane) : NULL;
	return *new_ps ? to_ovl(plane) : NULL;
}

/* A held owner's pipe is in an unknown state, so the overlay is held with it, not written. */
static bool ovl_pipe_held(struct poulsback_overlay *o, struct drm_device *dev)
{
	struct drm_crtc *crtc = to_drm_psb_private(dev)->pipe_to_crtc_mapping[o->pipe];

	return crtc && poulsback_display_psb_pipe_held(crtc);
}

void poulsback_overlay_commit_off(struct drm_atomic_state *state)
{
	struct drm_plane_state *ps;
	struct poulsback_overlay *o = ovl_in_state(state, &ps);
	struct drm_crtc_state *cs;
	struct drm_crtc *crtc;
	bool keep;
	int ret;

	if (!o)
		return;
	mutex_lock(&o->lock);
	if (o->on && !o->held) {
		crtc = to_drm_psb_private(state->dev)->pipe_to_crtc_mapping[o->pipe];
		cs = crtc ? drm_atomic_get_new_crtc_state(state, crtc) : NULL;
		/* A primary's image that leaves a pipe that keeps running goes off after the
		 * primary's light store, in commit_on: no dark frame. */
		keep = (ps->visible ||
			to_ovl_state(drm_atomic_get_old_plane_state(state, &o->plane))->borrowed) &&
		       (!ps->visible || ps->crtc == crtc) &&
		       !(cs && (!cs->active || drm_atomic_crtc_needs_modeset(cs)));
		if (ovl_pipe_held(o, state->dev))
			ret = POULSBACK_ERRSITE(-EIO);
		else
			ret = keep ? 0 : ovl_off(o);
		if (ret)
			ovl_hold(o, ret);
	}
	mutex_unlock(&o->lock);
}

int poulsback_overlay_commit_on(struct drm_atomic_state *state, struct drm_crtc **crtc)
{
	struct drm_plane_state *ps;
	struct poulsback_overlay *o = ovl_in_state(state, &ps);
	struct drm_crtc_state *cs;
	int ret = 0;

	if (!o)
		return 0;
	if (!ps->visible) {
		mutex_lock(&o->lock);
		if (!o->on || o->held)
			ret = 0;
		else if (ovl_pipe_held(o, state->dev))
			ret = POULSBACK_ERRSITE(-EIO);
		else
			ret = ovl_off(o);
		if (ret) {
			ovl_hold(o, ret);
			*crtc = drm_atomic_get_old_plane_state(state, &o->plane)->crtc;
		}
		mutex_unlock(&o->lock);
		return ret;
	}
	if (!ps->crtc || !to_ovl_state(ps)->image)
		return 0;
	*crtc = ps->crtc;
	cs = drm_atomic_get_new_crtc_state(state, ps->crtc);
	/* An overlay still on is held with its pipe, which may still fetch the shown image; one
	 * already off is not. */
	if (cs && cs->active && poulsback_display_psb_pipe_held(ps->crtc)) {
		mutex_lock(&o->lock);
		if (o->on && !o->held)
			ovl_hold(o, -EIO);
		mutex_unlock(&o->lock);
		return POULSBACK_ERRSITE(-EIO);
	}
	mutex_lock(&o->lock);
	if (!o->held && cs && cs->active) {
		ret = ovl_show(o, to_ovl_state(ps), to_gma_crtc(ps->crtc)->pipe);
		if (!ret)
			o->borrowed = to_ovl_state(ps)->borrowed;
		/* A client's event or out-fence must not report the frame before the engine loaded
		 * it. Without one the next show waits instead. */
		if (!ret && to_ovl_state(ps)->wait)
			ret = ovl_wait_loaded(o);
		/* Stuck as seen by this show's wait for the last load; loads still latch, so the
		 * engine can go off now. */
		if (!ret && o->stuck)
			ret = ovl_off(o);
		if (ret)
			ovl_hold(o, ret);
	}
	mutex_unlock(&o->lock);
	return ret;
}

/* Each property is optional: a missing one keeps its default. */
static void ovl_properties(struct poulsback_overlay *o)
{
	struct drm_device *dev = o->plane.dev;
	struct poulsback_overlay_colour colour;

	poulsback_overlay_default_colour(o->chip, &colour);
	o->colorkey = drm_property_create_range(dev, 0, "COLORKEY", 0, OVL_KEY_ON | 0xffffff);
	if (o->colorkey)
		drm_object_attach_property(&o->plane.base, o->colorkey, 0);
	o->brightness = drm_property_create_signed_range(
		dev, 0, "BRIGHTNESS", POULSBACK_OVL_BRIGHTNESS_MIN, POULSBACK_OVL_BRIGHTNESS_MAX);
	if (o->brightness)
		drm_object_attach_property(&o->plane.base, o->brightness,
					   (u64)(s64)colour.brightness);
	o->contrast = drm_property_create_range(dev, 0, "CONTRAST", 0, POULSBACK_OVL_CONTRAST_MAX);
	if (o->contrast)
		drm_object_attach_property(&o->plane.base, o->contrast, colour.contrast);
	o->saturation =
		drm_property_create_range(dev, 0, "SATURATION", 0, POULSBACK_OVL_SATURATION_MAX);
	if (o->saturation)
		drm_object_attach_property(&o->plane.base, o->saturation, colour.saturation);
	/* The converter takes limited range only (HW-OVL-005), and ovl_atomic_check refuses full
	 * range on a shown image. Full range is listed because an enum of one value is no valid
	 * property and an immutable one fails the commit of a client that sets it. */
	drm_plane_create_color_properties(
		&o->plane, BIT(DRM_COLOR_YCBCR_BT601) | BIT(DRM_COLOR_YCBCR_BT709),
		BIT(DRM_COLOR_YCBCR_LIMITED_RANGE) | BIT(DRM_COLOR_YCBCR_FULL_RANGE),
		DRM_COLOR_YCBCR_BT601, DRM_COLOR_YCBCR_LIMITED_RANGE);
}

void poulsback_overlay_init(struct drm_device *dev)
{
	/* XRGB8888 on both chips: programmed as EMGD does, measured on Poulsbo and on an Oak Trail
	 * panel (HW-OVL-006). */
	static const u32 formats[] = {DRM_FORMAT_NV12,	 DRM_FORMAT_YUYV,   DRM_FORMAT_UYVY,
				      DRM_FORMAT_YUV420, DRM_FORMAT_YVU420, DRM_FORMAT_XRGB8888};
	static const u64 modifiers[] = {DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID};
	struct poulsback_overlay *o;
	int ret = -ENOMEM;

	if (!IS_PSB(dev) && !IS_MRST(dev))
		return;
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		goto fail;
	/* The register image: one zeroed uncached page below 4 GiB (EMGD's). */
	o->page = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
	if (!o->page || page_to_phys(o->page) > U32_MAX - PAGE_SIZE + 1 ||
	    set_memory_uc((unsigned long)page_address(o->page), 1))
		goto free;
	o->chip = IS_PSB(dev) ? POULSBACK_OVERLAY_POULSBO : POULSBACK_OVERLAY_OAKTRAIL;
	mutex_init(&o->lock);
	INIT_LIST_HEAD(&o->retiring);
	INIT_LIST_HEAD(&o->kept);
	ret = drm_universal_plane_init(dev, &o->plane, GENMASK(dev->mode_config.num_crtc - 1, 0),
				       &ovl_funcs, formats, ARRAY_SIZE(formats), modifiers,
				       DRM_PLANE_TYPE_OVERLAY, "overlay");
	if (ret) {
		set_memory_wb((unsigned long)page_address(o->page), 1);
		goto free;
	}
	drm_plane_helper_add(&o->plane, &ovl_helper_funcs);
	ovl_properties(o);
	/* Above the primary wherever the colour key does not apply (HW-OVL-004). */
	drm_plane_create_zpos_immutable_property(&o->plane, 1);
	return;
free:
	if (o && o->page)
		__free_page(o->page);
	kfree(o);
fail:
	drm_err(dev, "no overlay plane (%d)\n", ret);
}
