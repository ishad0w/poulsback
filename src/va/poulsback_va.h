// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_VA_H
#define POULSBACK_VA_H
#include "msvdx_cmd.h"
#include "msvdx_proto.h"
#include "msvdx_vlc.h"
#include "va_bob.h"
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

/* The VA-API 1.x backend for MSVDX (docs/internals/video/va-driver.md). All hardware access goes
 * through struct pb_va_ops. */

#define PB_VA_MAX_CONFIGS 32u
#define PB_VA_MAX_SURFACES 128u
#define PB_VA_MAX_CONTEXTS 16u
#define PB_VA_MAX_BUFFERS 4096u
#define PB_VA_MAX_IMAGES 128u

#define PB_VA_MIN_WIDTH 16u
#define PB_VA_MIN_HEIGHT 16u
#define PB_VA_MAX_WIDTH 1920u
#define PB_VA_MAX_HEIGHT 1088u
/* Larger Bob regions are refused before any GPU work, as they cost too much at field rate. A
 * pipeline without a filter and the VideoProc config's surfaces take PB_VA_MAX_WIDTH x
 * PB_VA_MAX_HEIGHT. */
#define PB_VA_BOB_MAX_WIDTH 720u
#define PB_VA_BOB_MAX_HEIGHT 576u

#define PB_VA_STRIDE_512 (1u << 0)
#define PB_VA_STRIDE_1024 (1u << 1)
#define PB_VA_STRIDE_2048 (1u << 2)
#define PB_VA_STRIDE_4096 (1u << 3)
#define PB_VA_STRIDE_POULSBO_MASK                                                                  \
    (PB_VA_STRIDE_512 | PB_VA_STRIDE_1024 | PB_VA_STRIDE_2048 | PB_VA_STRIDE_4096)

/* The codecs the booted firmware decodes (VIDEO_INFO caps). */
#define PB_VA_CAP_MPEG2 (1u << 0)
#define PB_VA_CAP_H264 (1u << 1)
#define PB_VA_CAP_VC1 (1u << 2)
#define PB_VA_CAP_MPEG4 (1u << 3)
uint32_t pb_va_codec_caps_from_info(uint32_t caps);

/* Of the bitstream and VC-1 bitplane BOs, which MSVDX reads after the submit returns. */
#define PB_VA_CMDBUF_RING_LEN 8u
/* A context's command BO starts at MIN and doubles when a picture does not fit, up to MAX or the
 * whole pages of a smaller VIDEO_INFO max_cmd_bytes. It starts small because the kernel copies the
 * whole BO on every submit. */
#define PB_VA_CMDBUF_MIN_BYTES 4096u
#define PB_VA_CMDBUF_MAX_BYTES 524288u
#define PB_VA_CMDBUF_MAX_BYTES_FLOOR 131072u /* POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES */
/* The most render messages of one submission: VIDEO_INFO max_msgs, at most this. */
#define PB_VA_CMDBUF_MSG_CAP 1024u
#define PB_VA_SUBMIT_MSGS_FLOOR 128u /* POULSBACK_VIDEO_SUBMIT_MAX_MSGS */
#define PB_VA_BS_RING_INIT_BYTES 262144u
#define PB_VA_BS_RING_MAX_BYTES (UINT32_C(16) << 20)
#define PB_VA_MAX_SLICE_BUFS 1024u
#define PB_VA_SUBMIT_MAX_BOS 128u
#define PB_VA_CODEC_STATE_BYTES 512u

#define PB_VA_ID_TAG_CONFIG 0x01000000u
#define PB_VA_ID_TAG_CONTEXT 0x02000000u
#define PB_VA_ID_TAG_SURFACE 0x04000000u
#define PB_VA_ID_TAG_BUFFER 0x08000000u
#define PB_VA_ID_TAG_IMAGE 0x0a000000u
#define PB_VA_ID_TAG_MASK 0xff000000u
#define PB_VA_ID_GEN_SHIFT 12u
#define PB_VA_ID_GEN_MASK 0x00fff000u
#define PB_VA_ID_INDEX_MASK 0x00000fffu

struct pb_va_info {
    bool present;
    bool fw_ready;
    uint16_t chip_id;
    uint32_t core_id;
    uint32_t core_rev;
    uint32_t stride_mask;
    uint32_t codec_caps;
    /* VIDEO_INFO max_msgs and max_cmd_bytes; 0 for a kernel without them, which takes the UAPI
     * floors. */
    uint32_t max_msgs, max_cmd_bytes;
    /* Filled whenever VIDEO_INFO answered, even when probe_info returns false. wedged: the unit is
     * in HOLD. reset_pending: a failed picture's buffers are still owned, so MSVDX may write them.
     * reset_gen: how often a reset has released such buffers. */
    bool wedged;
    bool reset_gen_valid;
    bool reset_pending;
    uint32_t reset_gen;
};

struct pb_va_bo {
    uint32_t handle;
    uint32_t gpu_va;
    uint32_t size;
    void *cpu;
};

struct pb_va_submit_bo {
    uint32_t handle;
    bool write;
};

struct pb_va_submit {
    uint32_t context_id;
    uint32_t cmd_bo_handle;
    uint32_t msg_offset;
    uint32_t msg_count;
    uint32_t msg_bytes;
    const struct pb_va_submit_bo *bos;
    uint32_t bo_count;
    uint32_t out_syncobj;
};

/* A 2D copy of an NV12 box from SRC (a surface's 2D view) to the same place in DST (a write-back
 * stage of the same layout). x and width are multiples of 4 bytes; the chroma rows are those of the
 * luma rows. */
struct pb_va_copy_2d {
    uint32_t src, dst;
    uint32_t stride, chroma_offset;
    uint32_t x, y, width, height;
    /* With linear_dst (0: none), the job also copies linear_rows rows of
     * PB_VA_COPY_2D_LINEAR_STRIDE bytes: a skipped VC-1 picture's co-located parameters. */
    uint32_t linear_src, linear_dst, linear_rows;
};
#define PB_VA_COPY_2D_LINEAR_STRIDE 4096u

/* The errnos after which a SUBMIT or SUBMIT_2D was not queued (poulsback_exec_uapi.h). After EFAULT
 * or any other one the job may be queued. */
static inline bool pb_va_submit_not_queued(int rc)
{
    return rc == -ENOSPC || rc == -ENOMEM || rc == -EINTR || rc == -EAGAIN || rc == -EINVAL ||
           rc == -ENOENT || rc == -EOPNOTSUPP || rc == -ENODEV || rc == -EBUSY || rc == -EIO;
}

struct pb_va_drm_syscalls {
    int (*ioctl_fn)(int fd, unsigned long req, void *arg);
    void *(*mmap_fn)(void *addr, size_t len, int prot, int flags, int fd, int64_t offset);
    int (*munmap_fn)(void *addr, size_t len);
    int (*close_fn)(int fd);
    int (*clock_ns_fn)(uint64_t *out_ns);
    int (*poll_sync_file_fn)(int fd, int timeout_ms);
};

struct pb_va_draw;
struct pb_va_bob_draw;

const struct pb_va_ops *pb_va_drm_ops(void);
struct pb_va_ops pb_va_drm_make_ops(const struct pb_va_drm_syscalls *sys);

struct pb_va_ops {
    void *user;
    bool (*probe_info)(void *user, int drm_fd, struct pb_va_info *out);
    bool (*bo_alloc)(void *user, int drm_fd, uint32_t size, bool wc, struct pb_va_bo *out);
    void (*bo_free)(void *user, int drm_fd, struct pb_va_bo *bo);
    int (*bo_export_dmabuf)(void *user, int drm_fd, uint32_t handle);
    bool (*syncobj_create)(void *user, int drm_fd, uint32_t *handle_out);
    void (*syncobj_destroy)(void *user, int drm_fd, uint32_t handle);
    /* 0 signalled, 1 timed out, <0 error. */
    int (*syncobj_wait)(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns);
    /* DST takes SRC's current fence. On a negative errno DST is unchanged. */
    int (*syncobj_transfer)(void *user, int drm_fd, uint32_t dst, uint32_t src);
    /* Before a CPU read: waits for the GPU's writers; before a CPU write: for its readers too. 0, 1
     * timed out, <0 error. */
    int (*bo_wait)(void *user, int drm_fd, const struct pb_va_submit_bo *bos, uint32_t count,
                   uint32_t timeout_ms);
    int (*submit)(void *user, int drm_fd, const struct pb_va_submit *req);
    /* vaPutSurface (NULL refuses it): a 2D-class target BO for a BGRX Present slot, or for a
     * field's NV12 scratch, which is never SCANOUT. */
    bool (*bo_alloc_target)(void *user, int drm_fd, uint32_t size, bool scanout,
                            struct pb_va_bo *out);
    /* STATE is the draw's own, NULL at first; draw_release ends it. */
    int (*draw_nv12)(void *user, int drm_fd, void **state, const struct pb_va_draw *draw);
    void (*draw_release)(void *user, void *state);
    /* VideoProc (any NULL: no such entrypoint). draw_bob queues Bob's two passes, with a STATE like
     * draw_nv12's. bo_fence_to_syncobj imports the BO's pending writes. draw_bob_check comes after
     * that import: a negative errno when a pass already ended with an error, as its fence may have
     * left the reservation before the import; else 0. With WAIT (the import failed) it first waits
     * for the passes, and returns 1 when that wait failed: they may still run, and the engine is
     * held. */
    int (*draw_bob)(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *bob);
    int (*bo_fence_to_syncobj)(void *user, int drm_fd, uint32_t handle, uint32_t syncobj);
    int (*draw_bob_check)(void *user, void *state, bool wait);
    /* The overlay path (any NULL: no overlay). bo_display_wait waits until no display pin is left
     * on HANDLE: 0 none, 1 timed out, <0 error. Times are CLOCK_MONOTONIC. */
    bool (*bo_display_wait_supported)(void *user, int drm_fd, uint32_t handle);
    int (*bo_display_wait)(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns);
    uint64_t (*clock_ns)(void *user);
    void (*sleep_until_ns)(void *user, uint64_t deadline_ns);
    /* Staged reads (any NULL: CPU reads only). bo_view_2d: a 2D-class handle over the pages, never
     * CPU-mapped; -EOPNOTSUPP on a kernel without views, else its errno. bo_alloc_stage: a
     * write-back 2D-class BO mapped for the CPU. copy_2d: 0 queued, else the kernel's errno
     * (pb_va_submit_not_queued). */
    int (*bo_view_2d)(void *user, int drm_fd, uint32_t parent, uint32_t size, struct pb_va_bo *out);
    bool (*bo_alloc_stage)(void *user, int drm_fd, uint32_t size, struct pb_va_bo *out);
    uint32_t (*context_2d_create)(void *user, int drm_fd); /* 0: none */
    void (*context_2d_destroy)(void *user, int drm_fd, uint32_t context);
    int (*copy_2d)(void *user, int drm_fd, uint32_t context, uint32_t out_syncobj,
                   const struct pb_va_copy_2d *copy);
};

#define PB_VA_PRESENT_RING 3u
#define PB_VA_PRESENT_DRAWABLES 4u
#define PB_VA_PRESENT_MAX_CLIPS 16u

struct pb_va_rect {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
};

struct pb_va_draw {
    uint32_t src_handle; /* Y at 0, UV at chroma_offset, both at src_stride */
    uint32_t src_width;
    uint32_t src_height;
    uint32_t src_stride;
    uint32_t chroma_offset;
    uint32_t dst_handle; /* BGRX */
    uint32_t dst_width;
    uint32_t dst_height;
    uint32_t dst_pitch;
    struct pb_va_rect src; /* surface pixels */
    struct pb_va_rect dst; /* target pixels */
    /* target pixels, inside dst; never empty */
    const struct pb_va_rect *clip;
    uint32_t clip_count;
    /* One clip rectangle is the whole target, so the job need not load the target's old colours. */
    bool covered;
    bool bt709;
    bool linear; /* scaled: LINEAR filtering; 1:1 samples texel centres (NEAREST) */
    uint32_t src_gpu_va;
    uint32_t dst_gpu_va;
    uint32_t dst_size;
};

/* The input surface's BO is read, the output's written. */
struct pb_va_bob_draw {
    uint32_t src_handle;
    uint32_t src_gpu_va;
    uint32_t dst_handle;
    uint32_t dst_gpu_va;
    uint32_t dst_size;
    struct pb_va_bob_job job;
};

/* All requests are checked: a failure (a destroyed window) comes back here, never as an
 * asynchronous X error to the application. */
/* The longest wait for a busy ring buffer. Above the 2 s GPU job timeout, so that a slow frame is
 * never cut; bounded, so that a window whose Present events stopped cannot hold the driver lock for
 * good. */
#define PB_VA_PRESENT_WAIT_MS 3000

struct poulsback_pbs1;

struct pb_va_x11_ops {
    void *user;
    /* False when DRAWABLE is gone. */
    bool (*geometry)(void *user, void *dpy, uint32_t drawable, uint32_t *width, uint32_t *height,
                     uint32_t *depth, uint32_t *root, uint32_t *screen_width,
                     uint32_t *screen_height);
    /* Present IdleNotify and ConfigureNotify on a queue of WINDOW's own; NULL on failure. */
    void *(*watch)(void *user, void *dpy, uint32_t window);
    void (*unwatch)(void *user, void *dpy, uint32_t window, void *queue);
    /* Takes FD in all cases; 0 when refused. */
    uint32_t (*pixmap_from_fd)(void *user, void *dpy, uint32_t window, int fd, uint32_t width,
                               uint32_t height, uint32_t pitch, uint32_t depth);
    void (*free_pixmap)(void *user, void *dpy, uint32_t pixmap);
    /* Shows PIXMAP with its top-left pixel at (X, Y). UPDATE: the rectangles of PIXMAP to show, in
     * its coordinates, always by a copy; UPDATE_COUNT 0: the whole pixmap, which may flip. */
    bool (*present)(void *user, void *dpy, uint32_t window, uint32_t pixmap, int16_t x, int16_t y,
                    uint32_t serial, const struct pb_va_rect *update, uint32_t update_count);
    /* 0 none, 1 idle (*pixmap), 2 configure (*width, *height), -1 the window is gone, the
     * connection failed, or a blocking wait took PB_VA_PRESENT_WAIT_MS. */
    int (*next_event)(void *user, void *dpy, void *queue, bool block, uint32_t *pixmap,
                      uint32_t *width, uint32_t *height);
    /* The adaptor of ROOT that lists PBS1 (include/poulsback/poulsback_pbs1.h). 0: its *PORT, and a
     * *GC good for ROOT's depth-24 drawables; -1: none. */
    int (*xv_open)(void *user, void *dpy, uint32_t window, uint32_t root, uint32_t *port,
                   uint32_t *gc);
    /* GrabPort: 0 grabbed, 1 another client's, -1 no reply. UngrabPort: 0. */
    int (*xv_grab)(void *user, void *dpy, uint32_t port, bool grab);
    /* The X error code, 0 when shown, -1 when the connection failed. IMAGE is WIDTH x HEIGHT. */
    int (*xv_put)(void *user, void *dpy, uint32_t port, uint32_t gc, uint32_t window,
                  const struct poulsback_pbs1 *image, uint32_t width, uint32_t height,
                  const struct pb_va_rect *src, const struct pb_va_rect *dst);
    /* The window may be gone. */
    void (*xv_stop)(void *user, void *dpy, uint32_t port, uint32_t window);
    void (*xv_close)(void *user, void *dpy, uint32_t gc);
    /* No _NET_WM_WINDOW_OPACITY below 0xffffffff on WINDOW or its ancestors below the root. False
     * also when WINDOW is gone. */
    bool (*opaque)(void *user, void *dpy, uint32_t window);
    /* Mapped, and its ancestors too. */
    bool (*viewable)(void *user, void *dpy, uint32_t window);
};

const struct pb_va_x11_ops *pb_va_x11_xcb_ops(void);

/* The Xv wire format (va_xv_wire.c): minor opcodes, requests for xcb_send_request, replies. */
#define PB_XV_QUERY_ADAPTORS 1u
#define PB_XV_GRAB_PORT 3u
#define PB_XV_UNGRAB_PORT 4u
#define PB_XV_STOP_VIDEO 9u
#define PB_XV_LIST_IMAGE_FORMATS 16u
#define PB_XV_PUT_IMAGE 18u
#define PB_XV_REQUEST_BYTES 12u
#define PB_XV_PUT_IMAGE_BYTES 72u /* the request and the PBS1 payload */
#define PB_XV_MAX_PORTS 8u

/* Writes request MINOR and returns its size in bytes. QueryAdaptors and ListImageFormats take FIRST
 * only. */
size_t pb_xv_request(uint8_t out[PB_XV_REQUEST_BYTES], uint32_t minor, uint32_t first,
                     uint32_t second);
void pb_xv_put_image(uint8_t out[PB_XV_PUT_IMAGE_BYTES], uint32_t port, uint32_t drawable,
                     uint32_t gc, const struct poulsback_pbs1 *image, uint32_t width,
                     uint32_t height, const struct pb_va_rect *src, const struct pb_va_rect *dst);
/* The first port of each input image adaptor in a QueryAdaptors reply; returns their number. */
uint32_t pb_xv_image_ports(const uint8_t *reply, uint32_t *ports, uint32_t max);
/* REPLY: ListImageFormats. */
bool pb_xv_lists_image(const uint8_t *reply, uint32_t id);

struct pb_va_present_slot {
    struct pb_va_bo bo;
    uint32_t pixmap;
    bool busy; /* presented, no IdleNotify yet */
};

struct pb_va_present_ring {
    bool in_use;
    uint32_t drawable;
    void *queue;
    /* Read when the ring opens, after each ConfigureNotify and when a destination does not fit.
     * After a RandR change that leaves the window alone they are stale until the next
     * ConfigureNotify; then only the buffers' SCANOUT choice can be wrong, as the server picks copy
     * or flip itself. */
    bool geometry_valid;
    uint32_t win_width, win_height, win_depth, root, screen_width, screen_height;
    /* Frames left on the 3D path after a BadAlloc (a ConfigureNotify zeroes it); never the overlay
     * again after a BadMatch or an unknown error; the window's opacity: 0 not read, 1 opaque, -1
     * translucent, read again from opacity_check_ns on. */
    uint32_t overlay_backoff;
    bool overlay_never;
    int8_t overlay_opaque;
    uint64_t opacity_check_ns;
    uint32_t width; /* the buffers' size: the destination rectangle's */
    uint32_t height;
    uint32_t pitch;
    uint32_t depth;
    bool scanout;
    uint32_t next;
    uint32_t serial;
    struct pb_va_present_slot slot[PB_VA_PRESENT_RING];
    /* Buffers of an earlier size that the server still holds: each is freed at its IdleNotify. */
    struct pb_va_present_slot retired[PB_VA_PRESENT_RING];
    uint32_t retired_count;
    /* The NV12 output of a field's bob. */
    struct pb_va_bo bob_bo;
};

struct pb_va_present_counters {
    uint32_t frames; /* drawn by the 3D core and presented */
    uint32_t rings;
    uint32_t resizes;
    uint32_t waits;
    uint32_t refused;
};

/* The overlay path (va_x11.c). */
#define PB_VA_OVERLAY_BACKOFF_FRAMES 15u
#define PB_VA_OVERLAY_REGRAB_NS UINT64_C(1000000000)      /* after another client's grab */
#define PB_VA_OVERLAY_REPROBE_NS UINT64_C(10000000000)    /* after no PBS1 adaptor */
#define PB_VA_OVERLAY_DISPLAYS 8u                         /* X connections showing at once */
#define PB_VA_OVERLAY_OWNER_CHECK_NS UINT64_C(1000000000) /* is the plane's window still shown */
/* A change of the opacity sends no event that we select. */
#define PB_VA_OVERLAY_OPACITY_CHECK_NS UINT64_C(1000000000)
/* The longest wait before a surface that was shown is written. After it the writer is refused
 * (VA_STATUS_ERROR_SURFACE_BUSY), or a decode target whose BO nothing shares gets a new BO. */
#define PB_VA_OVERLAY_RELEASE_WAIT_NS UINT64_C(50000000)
/* Without the kernel's display wait: the plane reads a replaced image until the next vblank's load,
 * and the image is unmapped within 5 ms of it. One refresh takes at most 1/24 s, the slowest
 * mode's. */
#define PB_VA_OVERLAY_TIMED_RELEASE_NS (UINT64_C(41666667) + UINT64_C(5000000))

/* Why a frame went to the 3D path: the first that applies. */
enum pb_va_overlay_reason {
    PB_VA_OVERLAY_NO_PORT,      /* no PBS1 adaptor on the display, or no overlay transport */
    PB_VA_OVERLAY_INELIGIBLE,   /* fields, clip rectangles, an odd crop, an oversized surface */
    PB_VA_OVERLAY_TRANSLUCENT,  /* _NET_WM_WINDOW_OPACITY below opaque */
    PB_VA_OVERLAY_GRABBED,      /* the port is another client's */
    PB_VA_OVERLAY_OTHER_WINDOW, /* the plane shows another window of this X connection */
    PB_VA_OVERLAY_BACKOFF,      /* within the frames after a BadAlloc */
    PB_VA_OVERLAY_NOT_NOW,      /* BadAlloc */
    PB_VA_OVERLAY_NEVER,        /* BadMatch */
    PB_VA_OVERLAY_BAD_RECT,     /* BadValue */
    PB_VA_OVERLAY_FAILED,       /* import refused, decode still running, any other error */
    PB_VA_OVERLAY_REASONS
};

struct pb_va_overlay_counters {
    uint32_t shown;
    uint32_t sgx[PB_VA_OVERLAY_REASONS];
    uint32_t imports;
    uint32_t release_waits;
    uint64_t release_wait_max_ns;
    uint32_t refused_while_shown; /* writers refused: the plane may still read the BO */
    uint32_t orphans;             /* decode targets swapped to a fresh BO while shown */
};

struct pb_va_overlay {
    int8_t port_state; /* 0 not probed, 1 the adaptor's port found, -1 none (until retry_ns) */
    int8_t release;    /* 0 not probed, 1 the kernel's display wait, -1 timed */
    uint32_t root, port, gc;
    uint64_t retry_ns;        /* no PBS1 adaptor: the next probe */
    uint64_t grab_retry_ns;   /* the port was another client's: the next GrabPort */
    bool session;             /* this display holds a share of the port's grab (va_x11.c) */
    uint64_t generation;      /* the grab's generation the share is of (a takeover ends it) */
    uint32_t drawable;        /* the window of the port's latest image, 0 none */
    bool plane_on;            /* the plane shows it (no refusal or stop since) */
    VASurfaceID current;      /* the surface the plane shows (its latest image), 0 none */
    uint32_t deferred_pixmap; /* the destroyed current surface's: freed once replaced */
    VASurfaceID sending;      /* the surface of the put on its way (the lock dropped), 0 none */
    uint32_t sending_pixmap;  /* its pixmap, when it was destroyed or orphaned meanwhile */
    uint32_t orphan_pixmaps[PB_VA_MAX_SURFACES]; /* non-current pixmaps queued for X11 free */
    uint32_t orphan_pixmap_count;
    struct pb_va_overlay_counters counters;
};

struct pb_va_slot_hdr {
    bool in_use;
    uint32_t id;
};

struct pb_va_shared_bo {
    struct pb_va_bo bo;
    /* For staged reads, made at the first one; handle 0: none. */
    struct pb_va_bo view;
    uint32_t refs;
    bool retained; /* of the surface; a derived image may outlive it */
    bool reset_wait;
    uint32_t reset_gen;
};

/* A write-back 2D-class BO for staged reads, mapped for the CPU, and the syncobj of its copy.
 * Handle 0: none. */
struct pb_va_stage {
    struct pb_va_bo bo;
    uint32_t syncobj;
    /* Its copy failed after the submission: never read or reused. It stays mapped until its buffer
     * ends, as an earlier map of that buffer may still point into it. */
    bool failed;
};

struct pb_va_config {
    struct pb_va_slot_hdr hdr;
    VAProfile profile;
    VAEntrypoint entrypoint;
};

struct msvdx_vc1_vlc_lib;

struct pb_va_vc1_ic_slot {
    uint8_t ic1;
    uint8_t scale1;
    uint8_t shift1;
    uint8_t ic2;
    uint8_t scale2;
    uint8_t shift2;
};

struct pb_va_surface {
    struct pb_va_slot_hdr hdr;
    uint32_t width;
    uint32_t height;
    uint32_t aligned_width;
    uint32_t aligned_height;
    uint32_t stride;
    uint8_t stride_mode;
    uint32_t chroma_offset;
    struct pb_va_bo bo;
    struct pb_va_shared_bo *shared_bo;
    struct pb_va_bo colocated_bo;
    struct pb_va_bo colocated_view; /* kept while the BO lives */
    uint32_t h264_col_pic_params;
    uint8_t mpeg2_first_field_type;
    uint8_t vc1_fcm;
    uint8_t vc1_tff;
    uint8_t vc1_rangered;
    uint32_t syncobj;
    /* The other fences of the picture that SYNCOBJ ends: a split picture's earlier parts, a skipped
     * picture's forward ones. Each has its own syncobj, as a sync-file merge keeps one fence per
     * scheduler context, and all MSVDX jobs of a file share one: a merge could lose a failed part.
     * part_count of part_cap are this picture's; the syncobjs are reused. */
    uint32_t *part_syncobjs;
    uint32_t part_count, part_cap;
    uint32_t submit_seq;
    bool submitted;
    bool last_failed;
    /* The last picture that a sync settled, and its result, for a waiter that returns after the
     * surface's next submission. */
    uint32_t settled_seq;
    bool settled_failed;
    /* Only some of the last picture's submissions were sent: sync reports a decoding error even if
     * the fence succeeds. */
    bool picture_incomplete;
    /* The fence failed in a HOLD: the engine may still access the job's BOs, so the kernel keeps
     * them and nobody writes the BO until reboot. */
    bool retained;
    /* The fence failed while the kernel still owned a failed picture's buffers, outside a HOLD:
     * MSVDX may write them until a reset. No CPU or SGX writer touches the BO until VIDEO_INFO,
     * asked again at each writer, shows another reset_gen than the one recorded here, or a ready
     * unit with nothing retained. A HOLD seen meanwhile sets `retained`. A decode need not wait:
     * the kernel resets the unit before it feeds the next job. */
    bool reset_wait;
    uint32_t reset_gen;
    /* The DRI3 pixmap over BO (0: none yet); whether a display plane may still read BO; with the
     * timed release, when it stops at the latest (0: not replaced yet). */
    uint32_t overlay_pixmap;
    bool overlay_shown;
    uint64_t overlay_release_ns;
};

struct pb_va_buffer {
    struct pb_va_slot_hdr hdr;
    VABufferType type;
    uint32_t elem_size;
    uint32_t num_elements;
    uint32_t alloc_bytes;
    bool is_gpu_bo;
    struct pb_va_bo bo;
    struct pb_va_shared_bo *shared_bo;
    uint8_t *cpu_data;
    uint32_t cpu_capacity; /* allocated bytes of cpu_data */
    bool cpu_spare; /* a vaCreateImage buffer: cpu_data comes from the spare and goes back to it */
    /* Destroyed while a picture in progress or a running read holds it: freed when that ends. */
    bool destroy_pending;
    /* Reads into this buffer that run with the driver's lock dropped; the buffer and its memory
     * stay until the last one ends. */
    uint32_t cpu_readers;
    VASurfaceID derived_surface; /* vaDeriveImage's buffer maps this surface's BO */
    /* The last read-only map's copy of the image's rows. */
    VAImageID derived_image;
    uint8_t *snapshot;
    uint32_t snapshot_bytes;
    /* The staged copy a read-only map returned, kept for the next map. */
    struct pb_va_stage stage;
    /* vaAcquireBufferHandle's count: export_fd stays the driver's until the last release or the
     * buffer's destruction closes it. */
    uint32_t export_refs;
    int export_fd;
};

struct pb_va_image {
    struct pb_va_slot_hdr hdr;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t chroma_offset;
    uint32_t data_size;
    VABufferID buf_id;
    VASurfaceID derived_surface; /* VA_INVALID_SURFACE for a vaCreateImage image */
};

struct pb_va_context {
    struct pb_va_slot_hdr hdr;
    VAProfile profile;
    uint32_t width;
    uint32_t height;
    uint32_t hw_context_id;
    struct pb_va_bo vlc_bo;
    struct msvdx_vlc_regs vlc_regs;
    uint16_t vlc_bytes;
    struct pb_va_bo h264_ref_cache_bo;
    struct msvdx_vc1_vlc_lib *vc1_vlc;
    struct pb_va_bo vc1_aux_bo;
    struct pb_va_bo vc1_bp_ring[PB_VA_CMDBUF_RING_LEN];
    struct pb_va_vc1_ic_slot vc1_ic[2][2];
    /* The intensity compensation that the last anchor P frame applied to its forward reference: the
     * B pictures up to the next anchor have the same forward reference and apply it too. */
    struct {
        uint8_t on, scale, shift;
    } vc1_frame_ic;
    uint8_t iq_non_intra[64];
    uint8_t iq_intra[64];
    /* Written in place: the submit ioctl copies it before it returns, and MSVDX runs the kernel's
     * repacked copy. */
    struct pb_va_bo cmd_bo;
    struct pb_va_bo bs_ring[PB_VA_CMDBUF_RING_LEN];
    /* The picture that last used each bs_ring and vc1_bp_ring slot, waited for before the slot's
     * reuse. */
    VASurfaceID cmd_ring_surface[PB_VA_CMDBUF_RING_LEN];
    uint32_t cmd_ring_idx;
    uint32_t cmd_bytes;
    bool in_picture;
    pthread_t pic_owner;
    VASurfaceID target_surface;
    VABufferID pic_param_buf;
    VABufferID iq_matrix_buf;
    VABufferID bitplane_buf;
    VABufferID slice_param_bufs[PB_VA_MAX_SLICE_BUFS];
    VABufferID slice_data_bufs[PB_VA_MAX_SLICE_BUFS];
    uint32_t slice_pair_count;
    uint32_t slice_pending_start;
    VABufferID last_slice_data_buf;
    /* A VideoProc context has no MSVDX state. */
    bool vpp;
    struct pb_va_vpp *vpp_state;
    VABufferID vpp_pipeline_buf;
    /* Pictures refused for a reference that is not live or not in the DPB; list entries that name
     * no picture (decoded with the entry unset); the time of the last stderr line about either. */
    uint32_t unknown_refs;
    uint32_t missing_refs;
    uint64_t ref_log_ns;
    /* Bit i of h264_slot_used: DPB slot i holds h264_slot_ids[i]. A surface keeps its slot while it
     * stays in ReferenceFrames (codec_h264.c). */
    uint16_t h264_slot_used;
    VASurfaceID h264_slot_ids[16];
};

struct pb_va_counters {
    uint32_t refused_profile;
    uint32_t refused_dims;
    uint32_t refused_format;
    uint32_t refused_op;
    /* VOPs with video packets refused as B-VOPs or outside Simple profile
     * (docs/internals/video/va-driver.md) */
    uint32_t refused_mpeg4_packets;
    /* MPEG-4 S-VOPs whose global motion is not a translation */
    uint32_t refused_mpeg4_gmc;
    uint32_t pictures_submitted;
    uint32_t cmdbuf_grows;
    /* submissions after a picture's first */
    uint32_t picture_splits;
    uint32_t vpp_jobs;
    /* Of the contexts destroyed so far. */
    uint32_t unknown_refs;
    uint32_t missing_refs;
    /* Staged reads: done; refused before the submission; failed after it. */
    uint32_t read_2d, read_2d_refused, read_2d_failed;
    /* Skipped VC-1 pictures, by who copied them. */
    uint32_t vc1_skip_2d, vc1_skip_cpu;
};

/* POULSBACK_TRACE: times on stderr at vaTerminate. An indented entry is a part of the one above
 * it. */
enum pb_va_time {
    PB_VA_TIME_BEGIN,
    PB_VA_TIME_RENDER,
    PB_VA_TIME_END,
    PB_VA_TIME_END_SLOT,    /*   the wait for the ring slot's previous picture */
    PB_VA_TIME_END_DISPLAY, /*   the waits for its target: display release, earlier picture */
    PB_VA_TIME_SYNC,
    PB_VA_TIME_PUT,
    PB_VA_TIME_PUT_SYNC, /*   the decode's finish before an overlay put */
    PB_VA_TIME_PUT_XV,   /*   the XvPutImage round trip */
    PB_VA_TIME_PUT_IDLE, /*   the wait for another thread's put */
    PB_VA_TIME_PUT_SLOT, /*   the 3D ring's slot waits */
    PB_VA_TIME_PUT_X,    /*   the other X round trips (geometry, grab, stop, present...) */
    PB_VA_TIME_PUT_REST, /*   the rest */
    PB_VA_TIME_GET_IMAGE,
    PB_VA_TIME_MAP_READ,   /* a derived image's read-only map (its snapshot) */
    PB_VA_TIME_MAP_DIRECT, /* a derived image's other maps (the surface's pages) */
    PB_VA_TIME_READ_2D,    /* a staged read's 2D copy (submission and wait), part of GET_IMAGE or
                              MAP_READ */
    PB_VA_TIMES
};
#define PB_VA_TIME_BINS 6u /* up to 1, 5, 10, 20 and 40 ms, and longer */
struct pb_va_time_stat {
    uint32_t count;
    uint32_t bins[PB_VA_TIME_BINS];
    uint64_t max_ns;
};

struct pb_va_driver {
    pthread_mutex_t lock;
    pthread_cond_t pic_cond;
    pthread_cond_t term_cond;
    uint32_t active_waiters;
    bool terminating;
    int drm_fd;
    struct pb_va_ops ops;
    struct pb_va_info info;
    struct pb_va_counters counters;
    uint32_t next_gen;
    struct pb_va_config configs[PB_VA_MAX_CONFIGS];
    struct pb_va_surface surfaces[PB_VA_MAX_SURFACES];
    struct pb_va_context contexts[PB_VA_MAX_CONTEXTS];
    struct pb_va_buffer buffers[PB_VA_MAX_BUFFERS];
    uint32_t pending_buffers; /* buffers with destroy_pending set */
    struct pb_va_image images[PB_VA_MAX_IMAGES];
    /* The largest CPU memory of a destroyed image or snapshot, kept for the next one. */
    uint8_t *spare_cpu;
    uint32_t spare_cpu_bytes;
    /* Staged reads: on or off (POULSBACK_VA_READBACK, off after a failure), and the SGX context of
     * their copies (0: none yet). */
    bool read_2d;
    uint32_t ctx_2d;
    /* Off once the 2D route for skipped VC-1 pictures proved missing (no views or contexts). */
    bool skip_2d_off;
    struct pb_va_stage spare_stage;
    /* NULL on a DRM display. */
    const struct pb_va_x11_ops *x11;
    void *x11_dpy;
    struct pb_va_present_ring rings[PB_VA_PRESENT_DRAWABLES];
    void *draw_state;
    struct pb_va_present_counters present;
    struct pb_va_overlay overlay;
    bool trace;
    struct pb_va_time_stat times[PB_VA_TIMES];
};

/* 0 unless DRV traces. */
uint64_t pb_va_time_start(const struct pb_va_driver *drv);
/* Records the time since START as WHICH, under DRV's lock, and returns it; START 0: nothing, 0. */
uint64_t pb_va_time_locked(struct pb_va_driver *drv, enum pb_va_time which, uint64_t start);
/* Records NS as WHICH, under DRV's lock. */
void pb_va_time_record(struct pb_va_driver *drv, enum pb_va_time which, uint64_t ns);

/* Under DRV's lock. */
VAStatus pb_va_x11_put_surface(struct pb_va_driver *drv, struct pb_va_surface *surface,
                               uint32_t drawable, const struct pb_va_rect *src,
                               const struct pb_va_rect *dst, const struct pb_va_rect *clips,
                               uint32_t clip_count, unsigned int flags);
void pb_va_x11_release(struct pb_va_driver *drv);
void pb_va_x11_attach(struct pb_va_driver *drv, const struct pb_va_x11_ops *x11, void *dpy);
/* Before a write into surface ID, under DRV's lock, which it may drop (look pointers up again):
 * waits, bounded, until no display plane reads the BO. SUCCESS only once that is known;
 * SURFACE_BUSY while a pin may remain. CAN_ORPHAN: does not wait for the plane's current image or
 * one being sent, which stay until a later vaPutSurface, and leaves refused_while_shown to the
 * caller. */
VAStatus pb_va_overlay_release_locked(struct pb_va_driver *drv, VASurfaceID id, bool can_orphan);
/* Makes no X11 call, so it is safe on decode threads: a pixmap the plane still needs stays with the
 * overlay, any other is queued for the next X11 call. */
void pb_va_overlay_detach_pixmap(struct pb_va_driver *drv, struct pb_va_surface *s);
/* For a surface's destruction: frees its pixmap, or keeps it until the plane shows another
 * image. */
void pb_va_overlay_forget(struct pb_va_driver *drv, struct pb_va_surface *s);

int pb_va_draw_nv12(void *user, int drm_fd, void **state, const struct pb_va_draw *draw);
int pb_va_draw_bob(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *bob);
int pb_va_draw_bob_check(void *user, void *state, bool wait);
void pb_va_draw_release(void *user, void *state);

struct pb_va_vpp;
struct VADriverVTableVPP;
bool pb_va_vpp_enabled(const struct pb_va_driver *drv);
struct pb_va_vpp *pb_va_vpp_create(void);
void pb_va_vpp_put(struct pb_va_driver *drv, struct pb_va_vpp **vpp);
void pb_va_vpp_fill_vtable(struct VADriverVTableVPP *vpp);
/* vaEndPicture of a VPP context, under DRV's lock, which it drops around the draw: C may be gone on
 * return (look it up again). */
VAStatus pb_va_vpp_run_locked(struct pb_va_driver *drv, struct pb_va_context *c);

/* The smallest supported stride >= WIDTH, 0 if none, and its MSVDX ROW_STRIDE mode (4 = 512, 5 =
 * 1024, 6 = 2048, 7 = 4096). */
uint32_t pb_va_pick_stride(uint32_t width, uint32_t stride_mask, uint8_t *mode_out);

VAStatus pb_va_init_with_ops(VADriverContextP ctx, int drm_fd, const struct pb_va_ops *ops);

/* Generation-tagged slot tables: every slot starts with a pb_va_slot_hdr. */
void *pb_va_table_lookup(void *base, size_t elem_size, uint32_t limit, uint32_t tag, uint32_t id);
void *pb_va_table_alloc(void *base, size_t elem_size, uint32_t limit, uint32_t tag,
                        uint32_t *gen_counter, uint32_t *id_out);
#define PB_VA_LOOKUP(drv, field, tag, id)                                                          \
    ((drv) ? pb_va_table_lookup((drv)->field, sizeof((drv)->field[0]),                             \
                                (uint32_t)(sizeof((drv)->field) / sizeof((drv)->field[0])), (tag), \
                                (id))                                                              \
           : NULL)
#define PB_VA_ALLOC(drv, field, tag, id_out)                                                       \
    pb_va_table_alloc((drv)->field, sizeof((drv)->field[0]),                                       \
                      (uint32_t)(sizeof((drv)->field) / sizeof((drv)->field[0])), (tag),           \
                      &(drv)->next_gen, (id_out))
void pb_va_shared_bo_put(struct pb_va_driver *drv, struct pb_va_shared_bo **sb);
struct pb_va_surface *pb_va_lookup_surface(struct pb_va_driver *drv, VASurfaceID id);
/* Made at its first use and kept with SB: 0, else a negative errno. */
int pb_va_shared_view(struct pb_va_driver *drv, struct pb_va_shared_bo *sb);
/* A live surface of TARGET's stride with at least MIN_HEIGHT rows, else NULL: a picture programs
 * one pitch for every plane it reads. */
struct pb_va_surface *pb_va_lookup_ref(struct pb_va_driver *drv, const struct pb_va_surface *target,
                                       VASurfaceID id, uint32_t min_height);
struct pb_va_buffer *pb_va_lookup_buffer(struct pb_va_driver *drv, VABufferID id);
void pb_va_destroy_surface_slot(struct pb_va_driver *drv, struct pb_va_surface *s);
void pb_va_destroy_buffer_slot(struct pb_va_driver *drv, struct pb_va_buffer *b);
void pb_va_destroy_image_slot(struct pb_va_driver *drv, struct pb_va_image *im);
/* Staged reads are on unless ENV (POULSBACK_VA_READBACK) is "cpu". */
bool pb_va_read_2d_default(const char *env);
void pb_va_stage_free(struct pb_va_driver *drv, struct pb_va_stage *st);
/* Frees the buffers with destroy_pending that no picture or read holds any more. */
void pb_va_free_released_buffers(struct pb_va_driver *drv);
/* Around a wait that drops DRV's lock: vaTerminate waits for every such waiter. */
void pb_va_unlock_for_wait(struct pb_va_driver *drv);
void pb_va_relock_after_wait(struct pb_va_driver *drv);
/* One wait on pic_cond, counted as a waiter for vaTerminate. */
void pb_va_wait_pic_locked(struct pb_va_driver *drv);
VAStatus pb_va_destroy_object(VADriverContextP ctx, uint32_t id, uint32_t tag, VAStatus invalid_st);
int pb_va_surface_add_part(struct pb_va_driver *drv, struct pb_va_surface *s, uint32_t src);
VAStatus pb_va_sync_surface_locked(struct pb_va_driver *drv, VASurfaceID render_target,
                                   uint64_t timeout_ns);
/* Who writes a surface's BO. The kernel orders a decode behind the surface's job, its reset and
 * every reader, a VPP target (SGX) behind readers only, and the CPU (vaPutImage, a writable map or
 * export) behind nothing. */
enum pb_va_writer { PB_VA_WRITER_DECODE, PB_VA_WRITER_GPU, PB_VA_WRITER_CPU };
/* Before WRITER writes surface ID's BO, under DRV's lock, which it may drop. Any but a decode first
 * reaps a submitted job (TIMEOUT_NS, 0 polls) and needs the reset after a failed one (reset_wait);
 * the CPU then waits up to 2 s for the BO's GPU readers and writers, keeping the lock. SUCCESS also
 * after a failed decode that the kernel retired. SURFACE_BUSY: retained, still waiting for a reset,
 * or a display pin not known released. Else a wait's TIMEDOUT or OPERATION_FAILED. */
VAStatus pb_va_surface_writable_locked(struct pb_va_driver *drv, VASurfaceID id,
                                       enum pb_va_writer writer, uint64_t timeout_ns);
/* Under DRV's lock: asks VIDEO_INFO about S when its fence failed (FAILURE) or while it waits for a
 * reset, and sets or clears retained and reset_wait, also on its shared BO. */
void pb_va_surface_reset_probe(struct pb_va_driver *drv, struct pb_va_surface *s, bool failure);
VAStatus pb_va_refuse_unimpl(VADriverContextP ctx);
void pb_va_fill_vtable(struct VADriverVTable *vt, const struct VADriverVTable *core);

static inline struct pb_va_driver *pb_va_lock_ctx(VADriverContextP ctx)
{
    struct pb_va_driver *drv = ctx ? (struct pb_va_driver *)ctx->pDriverData : NULL;
    if (drv)
        pthread_mutex_lock(&drv->lock);
    return drv;
}

static inline void pb_va_unlock(struct pb_va_driver *drv)
{
    pthread_mutex_unlock(&drv->lock);
}

struct pb_va_reg_pair {
    uint32_t reg;
    uint32_t val;
};

struct pb_va_pic_job {
    struct pb_va_driver *drv;
    struct pb_va_context *ctx;
    struct pb_va_surface *target;
    struct pb_va_bo *cmd_bo;
    struct pb_va_bo *bs_bo;
    uint32_t ring_slot;
    uint32_t bitplane_gpu_va;
    const uint8_t *vc1_bp_data;
    uint32_t vc1_bp_bytes;
    struct msvdx_cmd_writer w;
    struct pb_va_submit_bo bos[PB_VA_SUBMIT_MAX_BOS];
    uint32_t bo_count;
    uint32_t col_ref_reg; /* the codec's BE register of the co-located base, or 0 */
    uint32_t intra_va;    /* the intra buffer's address; 0: the target's Y */
    bool addr_defaults_done;
    uint32_t first_slice; /* the picture's index of this submission's first slice */
    /* The current slice in the client's cached buffer: codec parsers read this, not the
     * write-combined copy in the bitstream ring. */
    const uint8_t *slice_data;
    VAStatus refusal; /* set by a codec hook that counted the refusal itself */
};

struct pb_va_codec_ops {
    size_t pic_param_size;
    size_t iq_matrix_size;
    size_t slice_param_size;
    VAStatus (*prepare_picture)(struct pb_va_pic_job *job, const void *pic_param,
                                const void *iq_matrix, void *state_buf);
    bool (*begin_slice)(struct pb_va_pic_job *job, void *state_buf, const void *slice_param,
                        uint32_t bs_gpu_va, uint32_t bs_size);
    bool (*end_slice)(struct pb_va_pic_job *job, void *state_buf, const void *slice_param,
                      uint32_t slice_idx);
};

static inline void pb_va_set_ref_pair(uint32_t dst[2], const struct pb_va_surface *s)
{
    dst[0] = s->bo.gpu_va;
    dst[1] = s->bo.gpu_va + s->chroma_offset;
}

void pb_va_bo_free(struct pb_va_driver *drv, struct pb_va_bo *bo);
bool pb_va_ensure_bo(struct pb_va_driver *drv, struct pb_va_bo *bo, uint32_t need_bytes,
                     struct pb_va_submit_bo *bos, uint32_t *bo_count, bool write);
/* A new BO drops the old one's 2D view. */
bool pb_va_ensure_colocated(struct pb_va_driver *drv, struct pb_va_surface *s, uint32_t need_bytes,
                            struct pb_va_submit_bo *bos, uint32_t *bo_count, bool write);
bool pb_va_bo_list_add(struct pb_va_submit_bo *list, uint32_t *count, uint32_t cap, uint32_t handle,
                       bool write);
bool pb_va_emit_reg_pairs(struct msvdx_cmd_writer *w, const struct pb_va_reg_pair *pairs,
                          uint32_t count);
bool pb_va_emit_rendec_words(struct msvdx_cmd_writer *w, uint32_t dest_reg, const uint32_t *words,
                             uint32_t count);
bool pb_va_emit_vlc_regs(struct msvdx_cmd_writer *w, const struct msvdx_vlc_regs *regs);
bool pb_va_emit_vlc_upload(struct msvdx_cmd_writer *w, const struct pb_va_context *c,
                           bool cond_skip);
/* Writes every address register the hardware may read, once per job, at its first slice; the
 * codec's own writes follow and win. */
bool pb_va_emit_addr_defaults(struct pb_va_pic_job *job);
bool pb_va_begin_slice_std(struct pb_va_pic_job *job, uint32_t slice_params, uint32_t save_va,
                           uint32_t restore_va, uint32_t bs_va, uint32_t bs_size, uint32_t bit_off,
                           uint32_t sr_flags, bool cond_skip);
bool pb_va_emit_iq_ram(struct msvdx_cmd_writer *w, const uint8_t non_intra[64],
                       const uint8_t intra[64]);
bool pb_va_emit_display_prefix(struct msvdx_cmd_writer *w, uint32_t disp_size, uint32_t coded_size,
                               uint32_t op_mode, const struct pb_va_surface *target);

void pb_va_load_iq_pair(struct pb_va_context *c, int load_non_intra, const uint8_t non_intra[64],
                        int load_intra, const uint8_t intra[64]);
void pb_va_mpeg2_init_defaults(struct pb_va_context *c);
void pb_va_mpeg4_init_defaults(struct pb_va_context *c);
bool pb_va_vc1_is_skipped(VAProfile profile, const VAPictureParameterBufferVC1 *pic);
/* A new anchor picture, skipped ones too: the history of intensity compensation moves on by one. */
void pb_va_vc1_new_anchor(struct pb_va_context *c);
void pb_va_vc1_commit_picture(struct pb_va_context *c, struct pb_va_surface *target,
                              const void *state_buf);
/* Calls VISIT for each slice parameter element of the picture, in submission order; false if a
 * slice buffer is unusable. */
bool pb_va_visit_slice_params(const struct pb_va_pic_job *job, size_t slice_param_size,
                              void (*visit)(void *arg, const void *slice_param), void *arg);
extern const struct pb_va_codec_ops pb_va_mpeg2_ops;
extern const struct pb_va_codec_ops pb_va_h264_ops;
extern const struct pb_va_codec_ops pb_va_mpeg4_ops;
extern const struct pb_va_codec_ops pb_va_vc1_ops;
#endif
