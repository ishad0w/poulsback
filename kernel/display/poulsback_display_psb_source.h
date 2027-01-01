/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

#ifndef POULSBACK_DISPLAY_PSB_SOURCE_H
#define POULSBACK_DISPLAY_PSB_SOURCE_H
#include <linux/types.h>
#include "poulsback_compat.h"
struct drm_atomic_state;
struct drm_crtc;
struct drm_crtc_state;
struct drm_device;
struct drm_display_mode;
struct drm_file;
struct drm_framebuffer;
struct drm_minor;
struct drm_plane;
struct drm_plane_state;
struct poulsback_display_image;
struct poulsback_display_psb_commit;
struct work_struct;

/* A pipe's display owner exists (docs/internals/kernel/display.md): runtime power management and
 * the unload are refused, and system sleep parks an idle one. */
bool poulsback_display_psb_source_retained(struct drm_device *);
/* System sleep's prepare, with the display gate closed: 0 once only parked owners and idle
 * nonstolen GEM bindings hold display users, -EAGAIN while another user is in flight, -EBUSY for a
 * typed image or a binding on a plane, -EIO for a held owner. Nothing is changed; the counts are
 * the last ones read. */
struct poulsback_display_park {
	unsigned int users, owners, bindings;
};
int poulsback_display_psb_sleep_park(struct drm_device *, struct poulsback_display_park *);
/* lastclose, after fbdev's mode is back: frees each pipe's idle owner. */
void poulsback_display_psb_finish(struct drm_device *);

/* DRM_IOCTL_PB_DISPLAY_INFO, for render nodes too. */
int poulsback_display_info_ioctl(struct drm_device *, void *data, struct drm_file *);
/* drm_driver.debugfs_init: the read-only poulsback_* display files. */
void poulsback_display_debugfs_init(struct drm_minor *);

/* Pipe timing records, in drm_psb_private under dev->event_lock; written with the display debug
 * category only. */
enum poulsback_display_flip_kind { POULSBACK_DISPLAY_FLIP_VBLANK, POULSBACK_DISPLAY_FLIP_STORE };
struct poulsback_display_flip_record {
	u64 ns;
	u32 kind, pipe, scanline, frame, pixel;
};
struct poulsback_display_flips {
	struct poulsback_display_flip_record record[64];
	u32 count;
	/* The pipe's last flip: release runs once DRM's vblank count reaches target. */
	struct {
		u64 target;
		struct work_struct *release;
	} pending[2];
};
/* From gma500's vblank interrupt, after drm_handle_vblank: settles the pipe's last flip. */
void poulsback_display_psb_vblank(struct drm_device *, u32 pipe);

/* Oak Trail's pipe A gets the rotation property (0 or 180 degrees). The check refuses a turned
 * legacy framebuffer. */
int poulsback_display_psb_plane_init(struct drm_plane *primary, int pipe);
int poulsback_display_psb_plane_check(const struct drm_plane_state *);
/* A primary plane state the overlay shows on Poulsbo: a typed XRGB8888 image scaled to the pipe.
 * The primary plane is off meanwhile. */
bool poulsback_display_psb_borrowed(const struct drm_plane_state *);

/* atomic_check takes every modeset lock first when a typed framebuffer or an owner takes part. */
int poulsback_display_psb_atomic_lock(struct drm_atomic_state *);
/* Under those locks: a state that takes the plane off its typed framebuffer without a new one, on
 * an enabled pipe, gets the owner's legacy framebuffer back. -EINVAL under a late owner. */
int poulsback_display_psb_legacy_back(struct drm_crtc *, const struct drm_crtc_state *,
				      struct drm_plane_state *, struct drm_framebuffer *old);
/* The end of atomic_check: every rule a state alone decides, so TEST_ONLY answers as the commit
 * does. */
int poulsback_display_psb_atomic_check(struct drm_atomic_state *);
/* Whether a nonblocking commit may run in the commit work: no mode set, and each primary change is
 * typed to typed under an owner that shows one, or legacy to legacy. Any other runs its tail in the
 * caller. */
bool poulsback_display_psb_commit_async(struct drm_atomic_state *);
/* Before the state swap, where every refusal happens with nothing stored: prepares each primary
 * change's typed switch (the first one creates the pipe's owner) or gma500 flip. */
int poulsback_display_psb_commit_prepare(struct drm_atomic_state *, bool nonblock,
					 struct poulsback_display_psb_commit **);
/* The primary plane's prepare_fb, after commit_prepare: a first show maps the image into its pipe's
 * window. */
int poulsback_display_psb_prepare_fb(struct drm_plane *, struct drm_plane_state *);
/* The plane state takes the BO's writers as one fence that carries a failed writer's error (not a
 * dma_fence_chain); for the overlay plane too. */
int poulsback_display_psb_prepare_writers(struct drm_plane_state *);
/* Before the swap: a failed writer refuses the show; with wait, waits for the writers first. */
int poulsback_display_psb_commit_writers(struct drm_atomic_state *, bool wait);
/* In the tail, while the pipe runs (before a stop, after a start): stores crtc's prepared change.
 * False when there is none, and gma500's own base change then runs. */
bool poulsback_display_psb_commit_plane(struct poulsback_display_psb_commit *, struct drm_crtc *,
					struct drm_crtc_state *);
/* In the tail, after the overlay's commit: the stores that turn a primary plane off for its scaled
 * image. On failed, whose overlay show failed, the plane keeps its image lit. */
void poulsback_display_psb_commit_dark(struct poulsback_display_psb_commit *,
				       struct drm_atomic_state *, struct drm_crtc *failed);
/* Sets error on the out-fence of crtc's event, whether the event is still in crtc_state or already
 * taken by commit_plane. */
void poulsback_display_psb_event_error(struct poulsback_display_psb_commit *, struct drm_crtc *,
				       struct drm_crtc_state *, int error);
/* Bracket gma500's pipe-off in a commit tail: stopping takes the owner's window lock, and stopped
 * witnesses the stop from PIPECONF alone and drops the lock. scanned is the old state's adjusted
 * mode. A stop it cannot witness holds the owner and is returned. */
void poulsback_display_psb_pipe_stopping(struct drm_crtc *);
/* Poulsbo's display FIFO split and display memory priority, at every DPMS call. */
void poulsback_display_psb_fifo(struct drm_device *, struct drm_crtc *);
/* The priority alone (resume). */
void poulsback_display_psb_priority(struct drm_device *);
/* Unload: clears the priority bit if this driver set it. */
void poulsback_display_psb_priority_fini(struct drm_device *);
int poulsback_display_psb_pipe_stopped(struct drm_crtc *, const struct drm_display_mode *scanned);
/* A typed mode set's DSPSTRIDE and DSPBASE, called from gma500's mode_set_base. */
int poulsback_display_psb_mode_base(struct drm_crtc *, struct drm_framebuffer *, u32 cntr);
/* True once when gma500's legacy base change must unturn a plane whose turned typed front left on a
 * stopped pipe. */
bool poulsback_display_psb_unturn(struct drm_crtc *);
/* The console's return on a pipe that is off and stays off: admitted without a store. */
bool poulsback_display_psb_stopped_back(struct drm_crtc *, struct drm_framebuffer *old,
					struct drm_framebuffer *fb);
/* crtc's owner is late: it has no console to return, as no console was on the plane at its first
 * typed show. */
bool poulsback_display_psb_late(struct drm_crtc *);
/* For a new DRM master, and for lastclose before fbdev's restore: marks each running pipe without
 * an owner whose plane no longer shows its legacy framebuffer, because something outside the driver
 * reprogrammed it. atomic_check reads only the mark and makes the pipe's next commit a full mode
 * set, which clears it. Takes every modeset lock. */
void poulsback_display_psb_plane_audit(struct drm_device *dev);
/* Reads PIPECONF only (HW-DISP-001); false on a suspended device. */
bool poulsback_display_psb_pipe_running(struct drm_crtc *);
/* crtc's owner is held, so its pipe is in an unknown state: the commit tail writes nothing more to
 * it, neither its panel's DPMS nor its cursor nor an overlay show. */
bool poulsback_display_psb_pipe_held(struct drm_crtc *);
/* The commit takes a typed framebuffer off a pipe in a mode set, for a late owner or the console's
 * return: commit_plane must run before the pipe stops, so that the stop's witness retires the
 * image. */
bool poulsback_display_psb_mode_set_return(const struct poulsback_display_psb_commit *,
					   const struct drm_crtc *);
/* A client's event, not the empty one setup_commit makes for flip_done. */
bool poulsback_display_psb_event_real(const struct drm_crtc_state *);
/* After hw_done: arms each taken event for the vblank that proves its store latched. True when a
 * release took over the state's cleanup. */
bool poulsback_display_psb_commit_arm(struct poulsback_display_psb_commit *,
				      struct drm_atomic_state *);
/* After the tail, or instead of it: drops whatever was not stored. */
void poulsback_display_psb_commit_free(struct poulsback_display_psb_commit *);
/* PCI remove, after drm_atomic_helper_shutdown: runs every flip release and retirement. */
void poulsback_display_psb_drain(struct drm_device *);
/* After the framebuffer's last reference: unmaps the image, or -EAGAIN while it may still be
 * fetched (two frames after the store that replaced it). */
int poulsback_display_psb_retire(struct poulsback_display_image *);
#endif
