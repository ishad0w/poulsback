// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The display path's register sequences.
 *
 * tools/check-display-modeset.py extracts the bodies of kernel/gma500 as one
 * kernel series compiles them (the atomic check, commit and tail, CRTC
 * mode_set, DPMS, base, cursor, the LVDS encoder) and runs them against the
 * register model below. Every register read and write, delay, vblank switch,
 * pin and cursor copy prints one line, in order; the printed log of all
 * scenarios is the golden sequence (display-modeset.golden): that of
 * the core's legacy helpers without their writes to objects no atomic state
 * holds (the unused SDVO encoders' DPMS off and pipe A's DSPARB in every mode set and the disable).
 *
 * The core is not in the lock. Its entries are restated here as atomic states
 * from the locked linux 6.1: drm_atomic_helper_set_config (drm_atomic_helper.c:
 * 3196-3221, __drm_atomic_helper_set_config drm_atomic.c:1578-1650) and
 * drm_atomic_connector_commit_dpms (drm_atomic_uapi.c:917-969); of the core's
 * checks and commit steps, drm_atomic_helper_check_modeset's flags, routing
 * and fixups (644-822), setup_commit's events (2304-2322), the state swap and
 * update_legacy_modeset_state (1298-1356). The panel's modes are recorded
 * facts: the Dell's EDID-preferred 1280x800 and the LOOX's fixed 1280x800;
 * BLC_PWM_CTL is each device's boot word (dmesg).
 * The other user modes reach the registers only through their visible size
 * (PIPESRC, DSPSIZE, the panel fitter). Pipe A's SDVO VGA encoder is a
 * recording stand-in (its DPMS only) in the commit scenarios; last, its own
 * mode set, DPMS, restore and connector check run over a recording model of
 * the SDVO device's commands (sdvo_checks).
 *
 * The typed source path is kernel/display's own files, whole but for their
 * #include lines, over gma500's GTT helpers: the legacy scenarios
 * pass through them unchanged, and after both panels' legacy scenarios each
 * panel's typed scenarios show two typed framebuffers on the console's pipe,
 * return the console, then show one over a legacy framebuffer wider than the
 * mode (a DSPSTRIDE store each way). Their GTT words and DSPSTRIDE and DSPBASE
 * stores go through iowrite32/ioread32 on the GTT table and register models
 * below; consecutive GTT words of a constant step print as one line. Page flips are
 * restated from drm_atomic_helper_page_flip (drm_atomic_helper.c:3560-3640) and
 * the vblank interrupt from drm_handle_vblank (drm_vblank.c:1891-1960). Last, a
 * typed framebuffer on the cursor plane (a wlroots hardware cursor) on each
 * panel and on both chips' cursor rules: its copy, registers, writers and the
 * ADDFB2 matrix (cursor_typed_checks).
 *
 * With the argument "cedarview" the program runs that chip's mode sets alone
 * (cedarview_checks), for display-modeset-cedarview.golden. */

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64; /* int-ll64.h, as the kernel on both arches */

typedef int32_t s32;
typedef long long s64;
typedef s64 ktime_t;       /* ktime.h */
typedef u32 poulsback_u32; /* poulsback_types.h */
typedef u64 poulsback_u64;
typedef unsigned long long __u64;
typedef u32 __u32;
typedef s32 __s32;
typedef s64 __s64;
typedef uint64_t resource_size_t;

#define U32_MAX 0xffffffffU
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096UL
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define SZ_256K 0x00040000 /* linux/sizes.h */
#define SZ_32M 0x02000000
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(nr) (1UL << (nr))
#define __iomem

#include "psb_intel_reg.h"
#include "psb_intel_drv-h-defines.current.inc"
#include "psb_intel_display-c-defines.current.inc"
#include "psb_intel_lvds-c-defines.current.inc"
#include "oaktrail_crtc-c-defines.current.inc"
#include "gma_display-c-defines.current.inc"
#include "psb_drv-h-defines.current.inc"
#include "poulsback_debug-h-defines.current.inc"
#include "poulsback_display_psb_source-c-defines.current.inc"
/* Our own files, whole. */
#include "poulsback_errsite-h.current.inc"
/* Counted, as outside a module both only give the error. */
static unsigned int driver_faults, client_refusals;
#undef POULSBACK_ERRSITE
#define POULSBACK_ERRSITE(err) (driver_faults++, (err))
#undef POULSBACK_REFUSE
#define POULSBACK_REFUSE(err) (client_refusals++, (err))
#include "poulsback_bo_uapi-h.current.inc"
#include "poulsback_exec_uapi-h.current.inc"
#include "poulsback_vm_layout-h.current.inc"
#include "poulsback_display_vblank-h.current.inc"

/* --- The log ------------------------------------------------------------- */

static unsigned int failures;
static void fail(const char *what)
{
    fprintf(stderr, "FAIL: %s\n", what);
    failures++;
}

/* --- Bitmaps (linux/types.h, bitmap.h, bitops.h), in words of the build's long ---- */

#define BITS_PER_LONG (8 * sizeof(long))
#define BITS_TO_LONGS(bits) (((bits) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define DECLARE_BITMAP(name, bits) unsigned long name[BITS_TO_LONGS(bits)]
static bool test_bit(unsigned int bit, const unsigned long *map)
{
    return map[bit / BITS_PER_LONG] >> bit % BITS_PER_LONG & 1;
}
static void __set_bit(unsigned int bit, unsigned long *map)
{
    map[bit / BITS_PER_LONG] |= BIT(bit % BITS_PER_LONG);
}
static void bitmap_zero(unsigned long *map, unsigned int bits)
{
    memset(map, 0, BITS_TO_LONGS(bits) * sizeof(long));
}
/* OBJECT, the bytes of the map where the compiler knows them (its own array, not the structure
 * around it), must hold every word of BITS. */
static void bitmap_bound(size_t object, unsigned int bits)
{
    if (object < BITS_TO_LONGS(bits) * sizeof(long))
        fail("a bit operation leaves its bitmap");
}
#define BITMAP_BOUND(map, bits) bitmap_bound(__builtin_object_size((map), 1), (bits))
#define test_bit(bit, map) (BITMAP_BOUND(map, (bit) + 1), (test_bit)((bit), (map)))
#define __set_bit(bit, map) (BITMAP_BOUND(map, (bit) + 1), (__set_bit)((bit), (map)))
#define bitmap_zero(map, bits) (BITMAP_BOUND(map, bits), (bitmap_zero)((map), (bits)))

/* Consecutive palette writes, or reads, of one pipe print as one line with an
 * FNV-1a hash of the words. */
static struct {
    const char *pipe;
    unsigned int count;
    u64 hash;
    bool read;
} palette;

/* Consecutive GTT words written, or read, whose difference is constant print as
 * one line: the first and last slot and word, and the step. */
static struct {
    u32 first, count, word, last, step;
    bool read;
} gtt_run;

static void flush_gtt(void)
{
    if (gtt_run.count == 1 && gtt_run.read)
        printf("R gtt[0x%05x] = 0x%08x\n", (unsigned int)gtt_run.first, (unsigned int)gtt_run.word);
    else if (gtt_run.count == 1)
        printf("W gtt[0x%05x] 0x%08x\n", (unsigned int)gtt_run.first, (unsigned int)gtt_run.word);
    else if (gtt_run.count)
        printf("%s gtt[0x%05x..0x%05x] 0x%08x..0x%08x step 0x%x\n", gtt_run.read ? "R" : "W",
               (unsigned int)gtt_run.first, (unsigned int)(gtt_run.first + gtt_run.count - 1),
               (unsigned int)gtt_run.word, (unsigned int)gtt_run.last, (unsigned int)gtt_run.step);
    gtt_run.count = 0;
}

static void flush_palette(void)
{
    flush_gtt();
    if (!palette.count)
        return;
    printf("%s %s.palette[%u] fnv=0x%016llx\n", palette.read ? "R" : "W", palette.pipe,
           palette.count, (unsigned long long)palette.hash);
    palette.count = 0;
}

static void event(const char *text, long value)
{
    flush_palette();
    printf("%s %ld\n", text, value);
}

static void event_hex(const char *text, unsigned long value)
{
    flush_palette();
    printf("%s 0x%08lx\n", text, value);
}

static void mark(const char *text)
{
    flush_palette();
    printf("%s\n", text);
}

/* --- Stand-ins for the kernel types the bodies use ------------------------ */

struct list_head {
    struct list_head *next, *prev;
};
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))

static inline void INIT_LIST_HEAD(struct list_head *list)
{
    list->next = list;
    list->prev = list;
}

static inline void list_add_tail(struct list_head *new_entry, struct list_head *head)
{
    head->prev->next = new_entry;
    new_entry->prev = head->prev;
    new_entry->next = head;
    head->prev = new_entry;
}

struct device;
struct drm_file;
struct dma_fence;
struct dma_resv;
struct page {
    u8 bytes[PAGE_SIZE];
    unsigned long pfn; /* the model's physical page */
};
struct resource {
    resource_size_t start, end;
    const char *name;
    struct resource *parent, *sibling, *child;
};
struct mutex {
    bool held;
};
#define DRM_MODE_TYPE_DRIVER (1 << 6)
struct drm_display_mode {
    struct list_head head;
    int clock, hdisplay, hsync_start, hsync_end, htotal, hskew;
    int vdisplay, vsync_start, vsync_end, vtotal, vscan;
    unsigned int flags, type;
    int crtc_clock;
    u16 crtc_hdisplay, crtc_hblank_start, crtc_hblank_end, crtc_hsync_start, crtc_hsync_end;
    u16 crtc_htotal, crtc_hskew, crtc_vdisplay, crtc_vblank_start, crtc_vblank_end;
    u16 crtc_vsync_start, crtc_vsync_end, crtc_vtotal;
};
struct drm_format_info {
    u8 depth;
    u8 cpp[4];
    u32 format;
    u8 num_planes;
};
struct drm_vma_offset_node {
    unsigned long start; /* in pages */
};
struct drm_gem_object {
    size_t size;
    struct drm_device *dev;
    struct dma_resv *resv;
    struct drm_vma_offset_node vma_node;
};
struct psb_gem_object {
    struct drm_gem_object base;
    u32 offset;
    struct page **pages;
    int in_gart, poulsback_display_pins, poulsback_held, mmapping;
    bool stolen, poulsback_pages_module_ref, poulsback_freeing, poulsback_put_after_free;
    struct resource resource;
};
struct drm_framebuffer_funcs {
    int tag;
};
static const struct drm_framebuffer_funcs psb_fb_funcs, typed_fb_funcs;
struct drm_framebuffer {
    const struct drm_framebuffer_funcs *funcs;
    struct drm_device *dev;
    const struct drm_format_info *format;
    unsigned int width, height;
    unsigned int pitches[4], offsets[4];
    u64 modifier;
    struct drm_gem_object *obj[4];
    bool typed;        /* a poulsback SCANOUT framebuffer, as X's front */
    bool overlay_only; /* typed over a CPU_WC BO: XRGB8888 for the overlay plane alone */
    int refcount;      /* the driver's drm_framebuffer_get/put */
};
struct drm_crtc;
/* A commit's hw_done (drm_crtc_commit, completion.h), and the modeset locks with the
 * acquire context that holds them (ww_mutex.h, drm_modeset_lock.h). */
struct completion {
    bool done;
};
struct drm_crtc_commit {
    struct completion hw_done;
};
/* completion.h without waiting: a commit's hw_done. */
static bool try_wait_for_completion(struct completion *x)
{
    return x->done;
}
static bool completion_done(struct completion *x)
{
    return x->done;
}
struct ww_acquire_ctx {
    int unused;
};
struct ww_mutex {
    struct ww_acquire_ctx *ctx;
};
struct drm_modeset_lock {
    struct ww_mutex mutex;
};
struct drm_plane_state {
    struct drm_framebuffer *fb;
    struct drm_crtc *crtc;
    int crtc_x, crtc_y;
    u32 crtc_w, crtc_h, src_x, src_y, src_w, src_h;
    struct dma_fence *fence;
    struct drm_crtc_commit *commit;
    unsigned int rotation;
};
/* drm_mode.h's rotations; the fixture's Poulsbo planes have no rotation property. */
#define DRM_MODE_ROTATE_0 (1 << 0)
#define DRM_MODE_ROTATE_180 (1 << 2)
enum drm_plane_type { DRM_PLANE_TYPE_OVERLAY, DRM_PLANE_TYPE_PRIMARY, DRM_PLANE_TYPE_CURSOR };
struct drm_plane {
    struct drm_device *dev;
    int type;
    struct drm_plane_state *state;
    struct drm_modeset_lock mutex;
};
struct drm_pending_vblank_event {
    struct {
        void *file_priv;         /* drm_pending_event's: PAGE_FLIP_EVENT's file */
        struct dma_fence *fence; /* and a client's OUT_FENCE_PTR */
        struct list_head link;   /* drm_vblank.c's pending list (armed) */
    } base;
    bool sent;
    u64 sequence;
    /* At the send: DRM's count and the cleanups done so far. */
    u64 sent_count;
    unsigned int sent_cleanups;
};
/* drm_mode.h's entry and drm_property.h's blob, with drm_color_mgmt.h's size of a table. */
struct drm_color_lut {
    u16 red, green, blue, reserved;
};
struct drm_property_blob {
    size_t length;
    void *data;
};
static int drm_color_lut_size(const struct drm_property_blob *blob)
{
    return (int)(blob->length / sizeof(struct drm_color_lut));
}
struct drm_crtc_state {
    bool enable, active, mode_changed, active_changed, connectors_changed, color_mgmt_changed;
    struct drm_display_mode mode, adjusted_mode;
    struct drm_property_blob *gamma_lut;
    struct drm_pending_vblank_event *event;
    struct drm_crtc_commit *commit;
    u32 encoder_mask; /* bit 0 the panel's, bit 1 pipe A's output (check_modeset) */
};
/* As kernel/compat/poulsback_compat.h has it from 6.18 on. */
typedef const struct drm_display_mode poulsback_checked_mode;
struct drm_atomic_state;
/* drm_modes.h's mode status values the source returns. */
enum drm_mode_status {
    MODE_OK = 0,
    MODE_NO_INTERLACE = 7,
    MODE_NO_DBLESCAN = 8,
    MODE_NOCLOCK = 14,
    MODE_CLOCK_HIGH = 15,
    MODE_PANEL = 29,
    MODE_BAD = -2,
};
struct drm_crtc_helper_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_crtc *crtc, const struct drm_display_mode *mode);
    bool (*mode_fixup)(struct drm_crtc *crtc, const struct drm_display_mode *mode,
                       struct drm_display_mode *adjusted_mode);
    void (*dpms)(struct drm_crtc *crtc, int mode);
    void (*prepare)(struct drm_crtc *crtc);
    void (*commit)(struct drm_crtc *crtc);
    int (*mode_set)(struct drm_crtc *crtc, struct drm_display_mode *mode,
                    struct drm_display_mode *adjusted_mode, int x, int y,
                    struct drm_framebuffer *old_fb);
    int (*mode_set_base)(struct drm_crtc *crtc, int x, int y, struct drm_framebuffer *old_fb);
    void (*disable)(struct drm_crtc *crtc);
    bool (*get_scanout_position)(struct drm_crtc *crtc, bool in_vblank_irq, int *vpos, int *hpos,
                                 ktime_t *stime, ktime_t *etime,
                                 const struct drm_display_mode *mode);
};
struct drm_property {
    int tag;
    const char *name;
};
/* drm_mode_object.h: a connector's properties and their stored values. The bound is 24 before 6.12
 * and more than an i386 word has bits from there on. */
#define DRM_OBJECT_MAX_PROPERTY 64
struct drm_object_properties {
    int count;
    struct drm_property *properties[DRM_OBJECT_MAX_PROPERTY];
    u64 values[DRM_OBJECT_MAX_PROPERTY];
};
struct drm_device {
    struct device *dev;
    struct {
        struct list_head encoder_list;
        struct drm_property *scaling_mode_property;
        u32 cursor_width, cursor_height;
    } mode_config;
    int event_lock;
    struct drm_fb_helper *fb_helper;
};
struct drm_crtc {
    struct drm_device *dev;
    struct drm_plane *primary, *cursor;
    const struct drm_crtc_helper_funcs *helper_private;
    struct drm_crtc_state *state;
    struct drm_modeset_lock mutex;
    struct {
        u32 id;
    } base;
    bool enabled;
    u32 gamma_size, gamma_lut_size;
    int x, y;
    struct drm_display_mode mode, hwmode;
};
struct drm_encoder;
struct drm_connector_state;
struct drm_encoder_helper_funcs {
    void (*dpms)(struct drm_encoder *encoder, int mode);
    bool (*mode_fixup)(struct drm_encoder *encoder, const struct drm_display_mode *mode,
                       struct drm_display_mode *adjusted_mode);
    int (*atomic_check)(struct drm_encoder *encoder, struct drm_crtc_state *crtc_state,
                        struct drm_connector_state *conn_state);
    void (*prepare)(struct drm_encoder *encoder);
    void (*commit)(struct drm_encoder *encoder);
    void (*mode_set)(struct drm_encoder *encoder, struct drm_display_mode *mode,
                     struct drm_display_mode *adjusted_mode);
    void (*disable)(struct drm_encoder *encoder);
};
struct drm_encoder {
    struct drm_device *dev;
    struct drm_crtc *crtc;
    const struct drm_encoder_helper_funcs *helper_private;
    struct list_head head;
    u32 possible_crtcs;
};
struct gma_encoder {
    struct drm_encoder base;
    int type;
    u32 ddi_select;
    void *dev_priv;
};
struct drm_connector_state {
    struct drm_crtc *crtc;
    struct drm_encoder *best_encoder;
    struct drm_connector *connector;
};
struct drm_connector;
/* psb_intel_drv.h's gma_connector, of which the fixture's connectors carry
 * the apply hook only (to_gma_connector below). */
struct gma_connector {
    int (*apply)(struct drm_connector *connector, struct drm_property *property, u64 value);
};
enum drm_connector_status {
    connector_status_connected = 1,
    connector_status_disconnected = 2,
};
struct drm_connector {
    struct drm_device *dev;
    const char *name;
    enum drm_connector_status status;
    struct gma_connector gma;
    struct {
        struct drm_object_properties *properties;
    } base;
    struct drm_encoder *encoder;
    struct gma_encoder *attached;
    int dpms;
    struct drm_connector_state *state;
    void *ddc;
    struct list_head probed_modes;
};
/* One commit's objects, the old and new state of each (drm_atomic.h). */
struct drm_atomic_state {
    struct drm_device *dev;
    struct {
        struct drm_crtc *ptr;
        struct drm_crtc_state *old_state, *new_state;
    } crtcs[2];
    struct {
        struct drm_plane *ptr;
        struct drm_plane_state *old_state, *new_state;
    } planes[4]; /* the primaries, then the cursors, by pipe */
    struct {
        struct drm_connector *ptr;
        struct drm_connector_state *old_state, *new_state;
    } connectors[2];
    bool legacy_cursor_update, async_update;
    /* drm_atomic_state_init sets it (set_config, fbdev's restore); the atomic
     * ioctl takes DRM_MODE_ATOMIC_ALLOW_MODESET. */
    bool allow_modeset;
    struct drm_modeset_acquire_ctx *acquire_ctx;
    int refs; /* drm_atomic_state_get/put */
};
struct drm_modeset_acquire_ctx {
    int locked;
    struct ww_acquire_ctx ww_ctx;
    struct drm_modeset_lock *contended;
};
struct poulsback_display_psb_commit;
struct drm_connector_list_iter {
    int index;
};

#include "gma_display-h.current.inc" /* the gma_* clock and limit structures */
#include "poulsback_connector-h.current.inc"
#include "psb_drv-h.current.inc"       /* struct psb_offset */
#include "psb_intel_drv-h.current.inc" /* saved CRTC registers */

struct gma_crtc {
    struct drm_crtc base;
    struct psb_intel_crtc_state *crtc_state;
    int pipe, plane;
    bool active;
    int panel_dpms;
    bool programmed, cursor_lost, mode_failed;
    u32 primary_swaps;
    const struct gma_clock_funcs *clock_funcs;
    struct psb_gem_object *cursor_pobj;
    struct drm_gem_object *cursor_obj;
    uint32_t cursor_addr;
    struct drm_display_mode saved_mode, saved_adjusted_mode;
    struct drm_framebuffer *scanout; /* gma_crtc_scanout_swap */
};
struct psb_intel_mode_device {
    struct drm_display_mode *panel_fixed_mode, *panel_fixed_mode2;
    u32 saveBLC_PWM_CTL;
    int backlight_duty_cycle;
    bool backlight_initialized, panel_wants_dither;
    struct mutex backlight_lock;
};
struct bdb_lvds_backlight {
    int pol;
};
#include "chip-data.current.inc" /* each chip's plane data */
struct psb_ops {
    int lvds_mask;
    int hdmi_mask;
    int cursor_needs_phys;
    u32 max_vblank_count;
    int vblank_late;
    bool scan_lines;
    bool no_xrgb1555, plane_surf, lvds_center, center_timings, pfit_mode;
    int rotate_mask;
    u32 pgetbl_mask, dspfw4;
    enum poulsback_overlay_chip overlay;
    void (*update_wm)(struct drm_device *dev, struct drm_crtc *crtc);
};
struct workqueue_struct;
struct work_struct {
    void (*func)(struct work_struct *);
};

#include "poulsback_source_epoch-h.current.inc"
#include "poulsback_display-h.current.inc"
#include "poulsback_display_psb_source-h.current.inc"

struct poulsback_display_owner;
struct poulsback_hdmi; /* opaque: the fixture only tests whether it is bound */
struct drm_psb_private {
    struct drm_device dev;
    struct poulsback_hdmi *hdmi;
    bool poulsback_sleep_prepared, poulsback_sleeping, poulsback_display_cycling;
    int poulsback_i2c_users;
    void *poulsback_pm_i2c_owner;
    bool poulsback_display_island_unknown, poulsback_display_priority_set;
    struct mutex poulsback_island_lock;
    unsigned int irqmask_lock, poulsback_fifo_lock;
    u32 pipestat[3]; /* gma500's shadow of the PIPExSTAT enables */
    unsigned int poulsback_display_users, poulsback_display_bindings;
    struct workqueue_struct *poulsback_display_wq;
    struct poulsback_display_owner *poulsback_display_owners[2];
    bool poulsback_display_plane_lost[2];
    bool poulsback_display_unturn[2];
    struct poulsback_display_flips poulsback_display_flips;
    struct drm_crtc *plane_to_crtc_mapping[2], *pipe_to_crtc_mapping[2];
    /* The GTT as psb_gtt_init leaves it (gtt.h's struct psb_gtt). */
    struct {
        u32 gtt_phys_start;
        unsigned long stolen_size;
    } gtt;
    struct resource *gtt_mem;
    u32 *gtt_map;
    u32 pge_ctl;
    struct mutex gtt_mutex, mmap_mutex;
    struct page *scratch_page;
    u8 *vdc_reg;
    const struct psb_offset *regmap;
    const struct psb_ops *ops;
    struct psb_intel_mode_device mode_dev;
    struct bdb_lvds_backlight *lvds_bl;
    struct drm_property *backlight_property;
    bool lvds_dither, dplla_96mhz, lvds_use_ssc;
    int lvds_ssc_freq;
    int core_freq;
    u8 *vram_addr;
    u32 stolen_base;
    void *tnc_gtt_table; /* never set here */
    struct {
        u32 saveBLC_PWM_CTL;
        struct {
            u32 palette[256];
        } pipe[2];
    } regs;
};

#define to_drm_psb_private(d) container_of((d), struct drm_psb_private, dev)
#define to_gma_crtc(c) container_of((c), struct gma_crtc, base)
#define to_gma_connector(c) (&(c)->gma)
#define for_each_set_bit(bit, addr, size)                                                          \
    for (BITMAP_BOUND(addr, size), (bit) = 0; (bit) < (size); (bit)++)                             \
    for_each_if(test_bit((bit), (addr)))
#define to_gma_encoder(e) container_of((e), struct gma_encoder, base)
#define to_psb_gem_object(o) container_of((o), struct psb_gem_object, base)
static bool model_mrst;
#define IS_MRST(d) ((void)(d), model_mrst)
/* Tunnel Creek (4108) never runs in the recorded sequences: the golden log stays the other IDs'.
 * test_oaktrail_system_sleep.c runs its setup and panel power, test_tunnel_creek.c its own display
 * code; here only the checks of pipe B's clocks and of the SDVO port's word and wake set model_tnc. */
static bool model_tnc;
#define IS_TNC(d) ((void)(d), model_tnc)
#define DRM_MODE_DPMS_ON 0
#define DRM_MODE_DPMS_STANDBY 1
#define DRM_MODE_DPMS_SUSPEND 2
#define DRM_MODE_DPMS_OFF 3
#define DRM_MODE_FLAG_PHSYNC (1U << 0)
#define DRM_MODE_FLAG_PVSYNC (1U << 2)
#define DRM_MODE_FLAG_INTERLACE (1U << 4)
#define DRM_MODE_FLAG_DBLSCAN (1U << 5)
#define CRTC_INTERLACE_HALVE_V (1 << 0)

/* --- The register model --------------------------------------------------- */

#include "psb_device-c.current.inc"      /* psb_regmap */
#include "oaktrail_device-c.current.inc" /* oaktrail_regmap */

static u32 reg_model[0x80000 / 4];
static const char *const pipe_names[2] = {"A", "B"};
static const struct {
    const char *name;
    size_t at;
} fields[] = {
#define FIELD(f) {#f, offsetof(struct psb_offset, f)}
    FIELD(fp0),    FIELD(fp1),    FIELD(cntr),   FIELD(conf),   FIELD(src),
    FIELD(dpll),   FIELD(htotal), FIELD(hblank), FIELD(hsync),  FIELD(vtotal),
    FIELD(vblank), FIELD(vsync),  FIELD(stride), FIELD(size),   FIELD(pos),
    FIELD(surf),   FIELD(base),   FIELD(status), FIELD(linoff),
#undef FIELD
};
/* The names of the log at their addresses, as literals: a register of the driver's at another address
 * loses its name there. */
struct named_register {
    const char *name;
    u32 at;
};
static const struct named_register others[] = {
    {"LVDS", 0x61180},
    {"PFIT_CONTROL", 0x61230},
    {"PFIT_PGM_RATIOS", 0x61234},
    {"PFIT_AUTO_RATIOS", 0x61238},
    {"BCLRPAT_A", 0x60020},
    {"BCLRPAT_B", 0x61020},
    {"PP_STATUS", 0x61200},
    {"PP_CONTROL", 0x61204},
    {"BLC_PWM_CTL", 0x61254},
    {"VGACNTRL", 0x71400},
    {"DSPARB", 0x70030},
    {"DSPFW1", 0x70034},
    {"DSPFW2", 0x70038},
    {"DSPFW3", 0x7003c},
    {"DSPFW4", 0x70050},
    {"DSPFW5", 0x70054},
    {"DSPFW6", 0x70058},
    {"DSPCHICKENBIT", 0x70400},
    {"FW_BLC1", 0x020d8},
    {"FW_BLC2", 0x020dc},
    {"FW_BLC_SELF", 0x020e0},
    {"MI_ARB_STATE", 0x020e4},
    {"FW_BLC3", 0x020ec},
    {"G_DEBUG", 0x020fc},
    {"CURACNTR", 0x70080},
    {"CURABASE", 0x70084},
    {"CURAPOS", 0x70088},
    {"CURBCNTR", 0x700c0},
    {"CURBBASE", 0x700c4},
    {"CURBPOS", 0x700c8},
    {"PGETBL_CTL", 0x02020},
    {"PIPEBFRAMEHIGH", 0x71040},
    {"PIPEBFRAMEPIXEL", 0x71044},
    {"PIPEBCONF-8", 0x71000}, /* the scanline psb_pipe_position reads */
    {"DPLL_A_MD", 0x0601c},
    {"DPLL_B_MD", 0x06020},
    {"SB_PCKT", 0x02100},
    {"SB_ADDR", 0x02108},
    {"SB_DATA", 0x02104},
    {"DPIO_CFG", 0x02110},
};

/* Cedarview's, before those: it has the last three FIFO words elsewhere, and there pipe A's
 * DisplayPort ratios. */
static const struct named_register cdv_others[] = {
    {"DSPFW4", 0x70070},   {"DSPFW5", 0x70074},   {"DSPFW6", 0x70078},
    {"A.DATA_M", 0x70050}, {"A.DATA_N", 0x70054},
};
static bool model_cdv; /* the chip is Cedarview */

static bool name_from(const struct named_register *list, size_t count, u32 where, char *name,
                      size_t size)
{
    for (size_t i = 0; i < count; i++)
        if (list[i].at == where) {
            snprintf(name, size, "%s", list[i].name);
            return true;
        }
    return false;
}

static void name_of(u32 where, char *name, size_t size)
{
    unsigned int p, i;
    for (p = 0; p < 2; p++)
        for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
            if (*(const u32 *)((const char *)&psb_regmap[p] + fields[i].at) == where) {
                snprintf(name, size, "%s.%s", pipe_names[p], fields[i].name);
                return;
            }
    if ((model_cdv && name_from(cdv_others, ARRAY_SIZE(cdv_others), where, name, size)) ||
        name_from(others, ARRAY_SIZE(others), where, name, size))
        return;
    snprintf(name, size, "0x%05x", (unsigned int)where);
}

static u32 *slot(u32 where)
{
    if (where % 4 || where / 4 >= sizeof(reg_model) / sizeof(reg_model[0])) {
        fail("register offset outside the display MMIO model");
        exit(2);
    }
    return &reg_model[where / 4];
}

/* Adds a palette word of either pipe to the run; false: not a palette word. */
static bool palette_word(u32 where, u32 value, bool read)
{
    unsigned int p;
    for (p = 0; p < 2; p++) {
        u32 first = psb_regmap[p].palette;
        if (where >= first && where < first + 4 * 256) {
            flush_gtt();
            if (palette.count && (palette.pipe != pipe_names[p] || palette.read != read ||
                                  first + 4 * palette.count != where))
                flush_palette();
            if (!palette.count) {
                palette.pipe = pipe_names[p];
                palette.hash = 0xcbf29ce484222325ULL;
                palette.read = read;
            }
            palette.hash = (palette.hash ^ value) * 0x100000001b3ULL;
            palette.count++;
            return true;
        }
    }
    return false;
}

/* PIPECONF's state bit (30), which gma500 never reads: 0 not modelled (the
 * Poulsbo records: 0x80000000 while the pipe runs), 1 set while the pipe runs
 * and clear once it is off (Oak Trail's records: 0xe0000000), 2 set and stuck
 * after the stop. */
static unsigned int model_pipe_state;
/* Set: this PIPECONF keeps its ENABLE bit whatever is written (a Poulsbo pipe
 * whose stop did not take: the witness reads ENABLE still set). */
static u32 model_enable_stuck;
/* Cedarview: the display sideband's registers, the DPLL's lock bit and
 * PIPECONF's state bit, each of the last two missing for as many starts as set. */
static u32 sideband[0x9000 / 4];
static unsigned int model_no_lock, model_no_start;
static void cdv_written(u32 where, u32 value, u32 old)
{
    if (where == SB_PCKT) {
        u32 at = *slot(SB_ADDR) / 4;
        if (at >= sizeof(sideband) / sizeof(sideband[0])) {
            fail("a sideband register outside the model");
            exit(2);
        }
        if (GET_FIELD(value, SB_OPCODE) == SB_OPCODE_WRITE)
            sideband[at] = *slot(SB_DATA);
        else
            *slot(SB_DATA) = sideband[at];
    } else if ((where == DPLL_A || where == DPLL_B) && value & DPLL_VCO_ENABLE) {
        if (old & DPLL_VCO_ENABLE)
            *slot(where) |= old & DPLL_LOCK;
        else if (model_no_lock)
            model_no_lock--;
        else
            *slot(where) |= DPLL_LOCK;
    } else if (where == PIPEACONF || where == PIPEBCONF) {
        *slot(where) &= ~PIPEACONF_PIPE_STATE;
        if (value & PIPEACONF_ENABLE && model_no_start)
            model_no_start--;
        else if (value & PIPEACONF_ENABLE)
            *slot(where) |= PIPEACONF_PIPE_STATE;
    }
}
static u32 reg_read(struct drm_device *dev, u32 where)
{
    char name[32];
    u32 value = *slot(where);
    if (palette_word(where, value, true))
        return value;
    name_of(where, name, sizeof(name));
    flush_palette();
    printf("R %s = 0x%08x\n", name, (unsigned int)value);
    return value;
}

static void reg_write(struct drm_device *dev, u32 where, u32 value)
{
    char name[32];
    if ((where == PIPEASTAT || where == PIPEBSTAT) && !to_drm_psb_private(dev)->irqmask_lock)
        fail("PIPExSTAT written outside irqmask_lock");
    if (where == PFIT_CONTROL) {
        if (*slot(model_mrst ? PIPEACONF : PIPEBCONF) & PIPEACONF_ENABLE)
            fail("PFIT_CONTROL written while panel pipe is enabled");
        if (*slot(PP_STATUS) & PP_ON)
            fail("PFIT_CONTROL written while panel power sequencer is on");
    }
    if (palette_word(where, value, false)) {
        *slot(where) = value;
        return;
    }
    const u32 old = *slot(where);
    name_of(where, name, sizeof(name));
    flush_palette();
    printf("W %s 0x%08x\n", name, (unsigned int)value);
    *slot(where) = value;
    /* PIPExSTAT: bits 30-16 enable; bit 31 (FIFO underrun) and 15-0 are sticky
     * status a written 1 clears (psb_intel_reg.h). */
    if (where == PIPEASTAT || where == PIPEBSTAT)
        *slot(where) = (value & 0x7fff0000U) | (old & 0x8000ffffU & ~value);
    if (model_pipe_state && (where == PIPEACONF || where == PIPEBCONF)) {
        if (value & PIPEACONF_ENABLE || model_pipe_state == 2)
            *slot(where) |= PIPEACONF_PIPE_STATE;
        else
            *slot(where) &= ~PIPEACONF_PIPE_STATE;
    }
    if (model_enable_stuck && where == model_enable_stuck)
        *slot(where) |= PIPEACONF_ENABLE;
    if (model_cdv)
        cdv_written(where, value, old);
    /* The panel sequencer settles at once. */
    if (where == PP_CONTROL)
        *slot(PP_STATUS) = value & POWER_TARGET_ON ? PP_ON : 0;
}

/* HW-DISP-001 for the driver's own reads (REGISTER_READ, ioread32): on a
 * pipe whose PIPECONF is off, only PIPECONF. gma500's own sequences (REG_READ)
 * keep their reads, DPMS on's plane and DPLL reads included. */
static bool pipe_found_off; /* a scenario stops the pipe behind the driver */
static void stopped_pipe_read(u32 where)
{
    unsigned int p, i;
    if (pipe_found_off || model_cdv)
        return;
    for (p = 0; p < 2; p++) {
        const struct psb_offset *map = &psb_regmap[p];
        bool ours = where == (p ? PIPEBFRAMEHIGH : PIPEAFRAMEHIGH) ||
                    where == (p ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL) || where == map->conf - 8;
        if (where == map->conf || *slot(map->conf) & PIPEACONF_ENABLE)
            continue;
        for (i = 0; i < sizeof(fields) / sizeof(fields[0]) && !ours; i++)
            ours = *(const u32 *)((const char *)map + fields[i].at) == where;
        if (ours)
            fail("the driver read a stopped pipe's register other than PIPECONF");
    }
}
/* Set while a debugfs show runs: a pipe's position or timing
 * register is read only under the display state lock
 * (DRM_MODESET_LOCK_ALL), which a CRTC stop needs, so the whole snapshot sees
 * one enabled state and no stop runs between its PIPECONF test and its
 * reads. */
static int modeset_all_held;
static bool snapshot_needs_lock;
static void snapshot_read(u32 where)
{
    unsigned int p;
    if (!snapshot_needs_lock || modeset_all_held)
        return;
    for (p = 0; p < 2; p++) {
        const struct psb_offset *map = &psb_regmap[p];
        if (where == map->conf || where == map->conf - 8 ||
            where == (p ? PIPEBFRAMEHIGH : PIPEAFRAMEHIGH) ||
            where == (p ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL) || where == map->htotal ||
            where == map->hblank || where == map->hsync || where == map->vtotal ||
            where == map->vblank || where == map->vsync)
            fail("a debugfs snapshot read a pipe register outside the display state lock");
    }
}
static u32 reg_read_driver(struct drm_device *dev, u32 where)
{
    stopped_pipe_read(where);
    snapshot_read(where);
    return reg_read(dev, where);
}

/* As gma500's REG_READ/REG_WRITE and REGISTER_READ (psb_drv.h), through the
 * caller's dev. */
#define REG_READ(where) reg_read(dev, (where))
#define REG_READ_WITH_AUX(where, aux) ((void)(aux), reg_read(dev, (where)))
#define REG_WRITE(where, value) reg_write(dev, (where), (value))
#define REG_WRITE_WITH_AUX(where, value, aux) ((void)(aux), reg_write(dev, (where), (value)))
#define REGISTER_READ(d, where) reg_read_driver((d), (where))
#define REGISTER_WRITE(d, where, value) reg_write((d), (where), (value))

/* The display GTT, gma500's gtt_map: one word per 4 KiB aperture page
 * (HW-ADDR-001) of a model aperture of 256 MiB. */
#define MODEL_APERTURE_PAGES 65536U
static u32 gtt_table[MODEL_APERTURE_PAGES];

static void gtt_word(u32 index, u32 value, bool read)
{
    if (gtt_run.count && gtt_run.read == read && index == gtt_run.first + gtt_run.count &&
        (gtt_run.count == 1 || value - gtt_run.last == gtt_run.step)) {
        if (gtt_run.count == 1)
            gtt_run.step = value - gtt_run.last;
        gtt_run.last = value;
        gtt_run.count++;
    } else {
        flush_palette();
        gtt_run.first = index;
        gtt_run.count = 1;
        gtt_run.word = gtt_run.last = value;
        gtt_run.step = 0;
        gtt_run.read = read;
    }
}
/* Every GTT word inside a source gate (poulsback_epoch_store_begin). */
static unsigned int store_gate_open;
static void gtt_write(u32 index, u32 value)
{
    if (!store_gate_open)
        fail("a GTT word stored outside its source gate");
    gtt_word(index, value, false);
    gtt_table[index] = value;
}

/* The typed path's plane stores and gma500's GTT helpers use iowrite32 and
 * ioread32 on vdc_reg and gtt_map; each one must be under drm_dev_enter and
 * the SGX source's admission. */
static int entered, admitted;
static u32 mmio(const void *where, bool *gtt)
{
    uintptr_t at = (uintptr_t)where, table = (uintptr_t)gtt_table, model = (uintptr_t)reg_model;
    if (!entered || !admitted)
        fail("an iowrite32/ioread32 outside drm_dev_enter and admission");
    *gtt = at >= table && at < table + sizeof(gtt_table);
    if (!*gtt && (at < model || at >= model + sizeof(reg_model))) {
        fail("an MMIO address outside the register and GTT models");
        exit(2);
    }
    return *gtt ? (u32)((at - table) / 4) : (u32)(at - model);
}
/* Set: the driver's next write to this register is lost (its readback misses). */
static u32 lost_write_at;
static void iowrite32(u32 value, void *where)
{
    bool gtt;
    u32 at = mmio(where, &gtt);
    if (!gtt && lost_write_at && at == lost_write_at) {
        lost_write_at = 0;
        return;
    }
    if (gtt)
        gtt_write(at, value);
    else
        reg_write(NULL, at, value);
}
/* Stolen memory (vram_addr, reset_device): the cursor images, read word by word
 * without a log line and, as psb_display_cursor_hash does, without admission. */
static const u8 *stolen_model;
static size_t stolen_model_bytes;
static u32 ioread32(const void *where)
{
    bool gtt;
    u32 at;
    if (stolen_model && (uintptr_t)where >= (uintptr_t)stolen_model &&
        (uintptr_t)where + 4 <= (uintptr_t)stolen_model + stolen_model_bytes) {
        u32 word;
        memcpy(&word, where, 4);
        return word;
    }
    at = mmio(where, &gtt);
    if (!gtt)
        return reg_read_driver(NULL, at);
    gtt_word(at, gtt_table[at], true);
    return gtt_table[at];
}
#define udelay(us) event("udelay", (us))
#define usleep_range(min, max) event("usleep_range", (min))
#define mdelay(ms) event("mdelay", (ms))
/* iopoll.h's, which gives up after three reads: the log needs no more. */
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, before, ...)                        \
    ({                                                                                             \
        int left_ = 3;                                                                             \
        while ((val) = op(__VA_ARGS__), !(cond) && --left_)                                        \
            usleep_range(sleep_us, sleep_us);                                                      \
        left_ ? 0 : -ETIMEDOUT;                                                                    \
    })
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))

/* --- Kernel services the bodies call ------------------------------------- */

static struct drm_connector *connectors[2];
static struct drm_connector *connector_at(int index)
{
    return index < 2 ? connectors[index] : NULL;
}
#define drm_connector_list_iter_begin(dev, it) ((void)(dev), (it)->index = 0)
#define drm_connector_list_iter_end(it) ((void)(it))
#define drm_for_each_connector_iter(c, it) for (; ((c) = connector_at((it)->index)); (it)->index++)

static struct gma_encoder *gma_attached_encoder(struct drm_connector *connector)
{
    return connector->attached;
}

static int power_refs, power_forced; /* power_forced: calls that may resume (and sleep) */
static bool power_off;               /* gma_power_begin refuses: the island is off */
static bool gma_power_begin(struct drm_device *dev, bool force)
{
    power_forced += force;
    if (power_off)
        return false;
    power_refs++;
    return true;
}
static void gma_power_end(struct drm_device *dev)
{
    power_refs--;
}

static int pin_error, pin_calls, fail_pin_after, unpin_calls;
static bool use_real_gem;
/* The driver's code takes the stand-ins by these names; gem_checks calls the real functions. */
int psb_gem_pin(struct psb_gem_object *);
void psb_gem_unpin(struct psb_gem_object *);
static int psb_gem_pin_stub(struct psb_gem_object *pobj)
{
    event_hex("pin", pobj->offset);
    ++pin_calls;
    if (fail_pin_after && pin_calls > fail_pin_after)
        return -ENOMEM;
    if (pin_error)
        return pin_error;
    return use_real_gem ? psb_gem_pin(pobj) : 0;
}
static void psb_gem_unpin_stub(struct psb_gem_object *pobj)
{
    event_hex("unpin", pobj->offset);
    ++unpin_calls;
    if (use_real_gem)
        psb_gem_unpin(pobj);
}
#define psb_gem_pin psb_gem_pin_stub
#define psb_gem_unpin psb_gem_unpin_stub
/* The display flows' stand-ins for the pin and unpin of a display owner, whose count
 * moves with the pin; the bodies of poulsback_gem_object.c run in gem_checks under their real names. */
static int psb_gem_pin_for_stub(struct psb_gem_object *pobj, bool display)
{
    pobj->poulsback_display_pins += display;
    return psb_gem_pin(pobj);
}
static void psb_gem_unpin_for_stub(struct psb_gem_object *pobj, bool display)
{
    if (display && !pobj->poulsback_display_pins) {
        fail("a display unpin without its pin");
        return;
    }
    pobj->poulsback_display_pins -= display;
    psb_gem_unpin(pobj);
}

static int psb_gem_display_pin_stub(struct psb_gem_object *pobj)
{
    return psb_gem_pin_for_stub(pobj, true);
}
static void psb_gem_display_unpin_stub(struct psb_gem_object *pobj)
{
    psb_gem_unpin_for_stub(pobj, true);
}

static void memcpy_from_page(void *to, struct page *page, size_t offset, size_t len)
{
    memcpy(to, page->bytes + offset, len);
    event("cursor-copy", (long)len);
}

static void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
    event("vblank-on", to_gma_crtc(crtc)->pipe);
}
/* DRM's clock for a pipe's vblank times: vblank_off clears it, the timestamping constants set
 * it; from 6.6 on a commit without a mode set that finds it clear warns (set_fence_deadline). */
static bool vblank_clock[2];
static void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
    vblank_clock[to_gma_crtc(crtc)->pipe] = false;
    event("vblank-off", to_gma_crtc(crtc)->pipe);
}

/* Locked linux 6.1 drivers/gpu/drm/drm_modes.c:870-930 for a progressive mode. */
#define DIV_ROUND_CLOSEST(n, d) (((n) + (d) / 2) / (d))
static struct drm_display_mode *drm_mode_create(struct drm_device *dev)
{
    (void)dev;
    return calloc(1, sizeof(struct drm_display_mode));
}
static void drm_mode_destroy(struct drm_device *dev, struct drm_display_mode *mode)
{
    (void)dev;
    free(mode);
}
#define drm_mode_set_name(mode) ((void)(mode))
static void drm_mode_set_crtcinfo(struct drm_display_mode *p, int adjust_flags)
{
    if (p->flags & DRM_MODE_FLAG_INTERLACE)
        fail("interlaced mode in the fixture");
    p->crtc_clock = p->clock;
    p->crtc_hdisplay = p->hdisplay;
    p->crtc_hsync_start = p->hsync_start;
    p->crtc_hsync_end = p->hsync_end;
    p->crtc_htotal = p->htotal;
    p->crtc_hskew = p->hskew;
    p->crtc_vdisplay = p->vdisplay;
    p->crtc_vsync_start = p->vsync_start;
    p->crtc_vsync_end = p->vsync_end;
    p->crtc_vtotal = p->vtotal;
    p->crtc_vblank_start = min(p->crtc_vsync_start, p->crtc_vdisplay);
    p->crtc_vblank_end = max(p->crtc_vsync_end, p->crtc_vtotal);
    p->crtc_hblank_start = min(p->crtc_hsync_start, p->crtc_hdisplay);
    p->crtc_hblank_end = max(p->crtc_hsync_end, p->crtc_htotal);
}
#define drm_mode_debug_printmodeline(mode) ((void)(mode))

/* Messages are part of the sequence: only the refusal scenario expects one. */
static void message(const char *format, ...)
{
    char text[256];
    size_t length;
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    length = strlen(text);
    while (length && text[length - 1] == '\n')
        text[--length] = 0;
    flush_palette();
    printf("message %s\n", text);
}
#define DRM_ERROR message
#define DRM_DEBUG_DRIVER(...) ((void)0)
#define pr_err message
#define dev_err(dev, ...) message(__VA_ARGS__)
#define dev_dbg(dev, ...) ((void)0)

/* The poulsback boundaries: a typed front is X's SCANOUT framebuffer. Its
 * legacy-helper refusals are part of the sequence; their callers' errors are
 * recorded by the scenarios. */
static bool poulsback_framebuffer_is_object(const struct drm_framebuffer *fb)
{
    return fb && fb->typed;
}
static bool poulsback_framebuffer_scanout(const struct drm_framebuffer *fb)
{
    return poulsback_framebuffer_is_object(fb) && !fb->overlay_only;
}
/* The one GEM object a scenario calls a poulsback BO (the scanout's guard), else none. */
static const struct drm_gem_object *bo_object_model;
static bool poulsback_bo_is_object(const struct drm_gem_object *obj)
{
    return obj && obj == bo_object_model;
}
/* The overlay plane (poulsback_overlay.c) has its own host suite: here no device has one, so its
 * hooks add no plane to a commit and write no register. */
static int poulsback_overlay_atomic_check(struct drm_atomic_state *state)
{
    (void)state;
    return 0;
}
/* The overlay's off result on pipe overlay_off_pipe: 0, or the failure
 * poulsback_overlay_commit_off returns. */
static int overlay_off_error;
static unsigned int overlay_off_pipe;
static struct drm_crtc *crtc_at(unsigned int index);
static int poulsback_overlay_commit_off(struct drm_atomic_state *state, struct drm_crtc **crtc)
{
    (void)state;
    if (overlay_off_error)
        *crtc = crtc_at(overlay_off_pipe);
    return overlay_off_error;
}
/* An overlay load's wait in the tail that a pipe's vblank passes:
 * the pipe whose vblank comes there, or -1. */
static int overlay_wait_vblank = -1;
static void pipe_vblank(unsigned int pipe);
/* The overlay's load result on pipe overlay_on_pipe: 0, or the
 * failure poulsback_overlay_commit_on returns. */
static int overlay_on_error;
static unsigned int overlay_on_pipe;
/* DSPBCNTR as the overlay's commit found it (the scaled primary: still on as the image loads). */
static u32 overlay_on_cntr_b;
static int poulsback_overlay_commit_on(struct drm_atomic_state *state, struct drm_crtc **crtc)
{
    (void)state;
    overlay_on_cntr_b = *slot(DSPBCNTR);
    if (overlay_wait_vblank >= 0)
        pipe_vblank((unsigned int)overlay_wait_vblank);
    if (!overlay_on_error)
        return 0;
    *crtc = crtc_at(overlay_on_pipe);
    return overlay_on_error;
}
/* poulsback_hdmi.c's refusal of pipe B while the HDMI unit is held in its reset (the
 * HDMI model below); hdmi_hold_at_mode_set makes the next HDMI mode set hold it. */
static bool hdmi_model, hdmi_held_model, hdmi_hold_at_mode_set;
static bool poulsback_hdmi_pipe_held(struct drm_crtc *crtc, const struct drm_crtc_state *cs)
{
    (void)cs;
    return hdmi_model && hdmi_held_model && to_gma_crtc(crtc)->pipe == 1;
}
/* A typed cursor's copy into the cursor memory (poulsback_framebuffer.c): below,
 * over the typed buffer's pages. */
static int poulsback_framebuffer_cursor_copy(struct drm_framebuffer *fb, void *dst);

/* --- The atomic core the bodies call, restated (see the header) ----------- */

#define for_each_if(condition)                                                                     \
    if (!(condition)) {                                                                            \
    } else
#define drm_for_each_encoder(encoder, drm)                                                         \
    list_for_each_entry(encoder, &(drm)->mode_config.encoder_list, head)
static u32 drm_encoder_mask(const struct drm_encoder *encoder);
#define drm_for_each_encoder_mask(encoder, drm, mask)                                              \
    drm_for_each_encoder(encoder, drm) for_each_if((mask) & drm_encoder_mask(encoder))
static struct drm_crtc *crtc_at(unsigned int index);
#define drm_for_each_crtc(crtc, drm)                                                               \
    for (unsigned int crtc_index_ = 0; ((crtc) = crtc_at(crtc_index_)); crtc_index_++)
#define for_each_oldnew_crtc_in_state(s, c, o, n, i)                                               \
    for ((i) = 0; (i) < 2; (i)++)                                                                  \
    for_each_if((s)->crtcs[i].ptr && ((c) = (s)->crtcs[i].ptr, (o) = (s)->crtcs[i].old_state,      \
                                      (n) = (s)->crtcs[i].new_state, true))
#define for_each_new_crtc_in_state(s, c, n, i)                                                     \
    for ((i) = 0; (i) < 2; (i)++)                                                                  \
    for_each_if((s)->crtcs[i].ptr &&                                                               \
                ((c) = (s)->crtcs[i].ptr, (void)(c), (n) = (s)->crtcs[i].new_state, true))
#define for_each_new_connector_in_state(s, c, n, i)                                                \
    for ((i) = 0; (i) < 2; (i)++)                                                                  \
    for_each_if((s)->connectors[i].ptr &&                                                          \
                ((c) = (s)->connectors[i].ptr, (n) = (s)->connectors[i].new_state, true))
/* drm_atomic.h's, with its (void)(plane) for a loop that reads only the state. */
#define for_each_new_plane_in_state(s, p, n, i)                                                    \
    for ((i) = 0; (i) < 4; (i)++)                                                                  \
    for_each_if((s)->planes[i].ptr &&                                                              \
                ((p) = (s)->planes[i].ptr, (void)(p), (n) = (s)->planes[i].new_state, true))
#define drm_mode_copy(to, from) (*(to) = *(from))
/* The last KMS debug format: a refusal's reason, for checks that need it. */
static const char *last_dbg_kms;
#define drm_dbg_kms(drm, fmt, ...) ((void)(drm), (void)(last_dbg_kms = (fmt)))
#define spin_lock_irq(lock) ((void)(lock))
#define spin_unlock_irq(lock) ((void)(lock))
#define drm_modeset_lock_all(drm) ((void)(drm))
#define drm_modeset_unlock_all(drm) ((void)(drm))

static struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_atomic_state *s,
                                                            struct drm_crtc *crtc)
{
    unsigned int i;
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr == crtc)
            return s->crtcs[i].new_state;
    return NULL;
}
static struct drm_plane_state *plane_state(struct drm_atomic_state *s, struct drm_plane *plane,
                                           bool new_state)
{
    unsigned int i;
    for (i = 0; i < 4; i++)
        if (s->planes[i].ptr == plane)
            return new_state ? s->planes[i].new_state : s->planes[i].old_state;
    return NULL;
}
static struct drm_crtc_state *drm_atomic_get_old_crtc_state(struct drm_atomic_state *s,
                                                            struct drm_crtc *crtc)
{
    unsigned int i;
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr == crtc)
            return s->crtcs[i].old_state;
    return NULL;
}
#define for_each_oldnew_plane_in_state(s, p, o, n, i)                                              \
    for ((i) = 0; (i) < 4; (i)++)                                                                  \
    for_each_if((s)->planes[i].ptr && ((p) = (s)->planes[i].ptr, (o) = (s)->planes[i].old_state,   \
                                       (n) = (s)->planes[i].new_state, true))
#define swap(a, b)                                                                                 \
    do {                                                                                           \
        __typeof__(a) swapped_ = (a);                                                              \
        (a) = (b);                                                                                 \
        (b) = swapped_;                                                                            \
    } while (0)
#define drm_atomic_get_new_plane_state(s, plane) plane_state((s), (plane), true)
#define drm_atomic_get_old_plane_state(s, plane) plane_state((s), (plane), false)
static bool drm_atomic_crtc_needs_modeset(const struct drm_crtc_state *s)
{
    return s->mode_changed || s->active_changed || s->connectors_changed;
}
/* drm_modes.c drm_mode_equal: the timings and flags. */
static bool drm_mode_equal(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
    return a->clock == b->clock && a->hdisplay == b->hdisplay && a->htotal == b->htotal &&
           a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end &&
           a->vdisplay == b->vdisplay && a->vtotal == b->vtotal &&
           a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end &&
           a->hskew == b->hskew && a->vscan == b->vscan && a->flags == b->flags;
}

static struct drm_plane planes[2]; /* defined with the fixture's objects */
static void add_plane(struct drm_atomic_state *s, unsigned int pipe);
static void add_connector(struct drm_atomic_state *s, unsigned int index);
static void add_crtc(struct drm_atomic_state *s, unsigned int pipe);
static struct drm_connector_state *
drm_atomic_get_new_connector_state(struct drm_atomic_state *s, struct drm_connector *connector)
{
    unsigned int i;
    for (i = 0; i < 2; i++)
        if (s->connectors[i].ptr == connector)
            return s->connectors[i].new_state;
    return NULL;
}
/* drm_atomic_get_crtc_state: the CRTC's new state, added to the commit first. */
static struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *s,
                                                        struct drm_crtc *crtc)
{
    add_crtc(s, (unsigned int)to_gma_crtc(crtc)->pipe);
    return drm_atomic_get_new_crtc_state(s, crtc);
}
/* drm_atomic_helper_check_modeset (drm_atomic_helper.c:644-822): the CRTC
 * flags, each connector's routing (update_connector_routing, possible_crtcs),
 * the connectors and primary plane of every CRTC that needs a mode set
 * (drm_atomic_add_affected_connectors/planes), then mode_fixup() of each,
 * encoders first. */
static int drm_atomic_helper_check_modeset(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i, j;
    for (i = 0; i < 2; i++) {
        struct drm_crtc_state *o = s->crtcs[i].old_state, *n = s->crtcs[i].new_state;
        if (!s->crtcs[i].ptr)
            continue;
        if (!drm_mode_equal(&o->mode, &n->mode))
            n->mode_changed = true;
        if (o->enable != n->enable)
            n->mode_changed = n->connectors_changed = true;
        if (o->active != n->active)
            n->active_changed = true;
    }
    for (j = 0; j < 2; j++) {
        struct drm_connector_state *o = s->connectors[j].old_state, *n = s->connectors[j].new_state;
        struct drm_crtc_state *cs;
        struct drm_encoder *encoder;
        if (!s->connectors[j].ptr)
            continue;
        if (o->crtc != n->crtc) {
            if (o->crtc && (cs = drm_atomic_get_new_crtc_state(s, o->crtc)))
                cs->connectors_changed = true;
            if (n->crtc && (cs = drm_atomic_get_new_crtc_state(s, n->crtc)))
                cs->connectors_changed = true;
        }
        if (!n->crtc) {
            n->best_encoder = NULL;
            continue;
        }
        encoder = &s->connectors[j].ptr->attached->base;
        if (!(encoder->possible_crtcs & (1U << to_gma_crtc(n->crtc)->pipe)))
            return -EINVAL;
        if (n->best_encoder != encoder)
            drm_atomic_get_new_crtc_state(s, n->crtc)->connectors_changed = true;
        n->best_encoder = encoder;
    }
    for (i = 0; i < 2; i++) {
        struct drm_crtc *crtc = s->crtcs[i].ptr;
        if (!crtc || !drm_atomic_crtc_needs_modeset(s->crtcs[i].new_state))
            continue;
        for (j = 0; j < 2; j++)
            if (connectors[j]->state->crtc == crtc)
                add_connector(s, j);
        if (!s->planes[i].ptr && planes[i].state->crtc == crtc)
            add_plane(s, i);
    }
    for (i = 0; i < 2; i++) {
        struct drm_crtc *crtc = s->crtcs[i].ptr;
        struct drm_crtc_state *n = s->crtcs[i].new_state;
        if (!crtc || !n->enable || !drm_atomic_crtc_needs_modeset(n))
            continue;
        n->adjusted_mode = n->mode;
        n->encoder_mask = 0;
        for (j = 0; j < 2; j++)
            if (s->connectors[j].ptr && s->connectors[j].new_state->crtc == crtc)
                n->encoder_mask |= drm_encoder_mask(s->connectors[j].new_state->best_encoder);
        for (j = 0; j < 2; j++) {
            struct drm_connector_state *cs = s->connectors[j].new_state;
            const struct drm_encoder_helper_funcs *f;
            if (!s->connectors[j].ptr || cs->crtc != crtc)
                continue;
            f = cs->best_encoder->helper_private;
            if (f->atomic_check ? f->atomic_check(cs->best_encoder, n, cs)
                                : f->mode_fixup &&
                                      !f->mode_fixup(cs->best_encoder, &n->mode, &n->adjusted_mode))
                return -EINVAL;
        }
        if (crtc->helper_private->mode_fixup &&
            !crtc->helper_private->mode_fixup(crtc, &n->mode, &n->adjusted_mode))
            return -EINVAL;
    }
    return 0;
}
/* The plane checks write nothing: drm_atomic_helper_check_plane_state. */
/* The cursor plane's helpers, which the core calls (drm_atomic_helper.c);
 * the primary's own (a typed buffer's map) are not in this log. */
static int psb_intel_cursor_atomic_check(struct drm_plane *plane, struct drm_atomic_state *s);
static int psb_intel_cursor_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps);
static void psb_intel_cursor_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *ps);
/* As kernel/compat/poulsback_compat.h has them. */
#if LINUX_SERIES >= 618
#define POULSBACK_ASYNC_CHECK_FLIP , bool flip
#define poulsback_async_check_flip(flip) (flip)
#else
#define POULSBACK_ASYNC_CHECK_FLIP
#define poulsback_async_check_flip(flip) false
#endif
static int psb_intel_cursor_async_check(struct drm_plane *plane,
                                        struct drm_atomic_state *s POULSBACK_ASYNC_CHECK_FLIP);
static void psb_intel_cursor_async_update(struct drm_plane *plane, struct drm_atomic_state *s);
int poulsback_display_psb_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps);
static int drm_atomic_helper_check_planes(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i;
    int ret;
    for (i = 2; i < 4; i++)
        if (s->planes[i].ptr && (ret = psb_intel_cursor_atomic_check(s->planes[i].ptr, s)))
            return ret;
    return 0;
}
/* async_check 1867-1927: one plane on an unchanged CRTC, no mode set. */
static int drm_atomic_helper_async_check(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i, n = 0, at = 0;
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr && drm_atomic_crtc_needs_modeset(s->crtcs[i].new_state))
            return -22;
    for (i = 0; i < 4; i++)
        if (s->planes[i].ptr) {
            n++;
            at = i;
        }
    if (n != 1 || !s->planes[at].new_state->crtc ||
        s->planes[at].old_state->crtc != s->planes[at].new_state->crtc)
        return -22;
    if (at < 2)
        return -22;
#if LINUX_SERIES >= 618
    return psb_intel_cursor_async_check(s->planes[at].ptr, s, false);
#else
    return psb_intel_cursor_async_check(s->planes[at].ptr, s);
#endif
}
static void drm_atomic_helper_async_commit(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 2; i < 4; i++)
        if (s->planes[i].ptr)
            psb_intel_cursor_async_update(s->planes[i].ptr, s);
}

/* setup_commit's event for every CRTC that is on before or after and has none
 * (a page flip brings its own; drm_atomic_helper.c:2304-2322); the tail must
 * send each one. */
static struct drm_pending_vblank_event commit_events[2];
/* Each CRTC's event of the commit, setup_commit's or a client's: commit_flags checks its end. */
static struct drm_pending_vblank_event *used_events[2];
static int drm_atomic_helper_setup_commit(struct drm_atomic_state *s, bool nonblock)
{
    unsigned int i;
    for (i = 0; i < 2; i++) {
        if (s->crtcs[i].ptr && !s->crtcs[i].new_state->event &&
            (s->crtcs[i].old_state->active || s->crtcs[i].new_state->active)) {
            commit_events[i].sent = false;
            s->crtcs[i].new_state->event = &commit_events[i];
        }
        used_events[i] = s->crtcs[i].ptr ? s->crtcs[i].new_state->event : NULL;
    }
    return 0;
}
/* Each new plane state's fence, waited for and dropped (drm_atomic_helper.c
 * of the locked linux 6.1, drm_atomic_helper_wait_for_fences). */
static long dma_fence_wait(struct dma_fence *fence, bool intr);
static int drm_atomic_helper_wait_for_fences(struct drm_device *drm, struct drm_atomic_state *s,
                                             bool pre_swap)
{
    unsigned int i;
    long ret;
    for (i = 0; i < 4; i++) {
        struct drm_plane_state *ps = s->planes[i].ptr ? s->planes[i].new_state : NULL;
        if (!ps || !ps->fence)
            continue;
        ret = dma_fence_wait(ps->fence, pre_swap);
        if (ret)
            return (int)ret;
        ps->fence = NULL;
    }
    return 0;
}
static void drm_atomic_helper_wait_for_dependencies(struct drm_atomic_state *s)
{
}
/* Each plane's prepare_fb (drm_atomic_helper.c:2575-2610): the primary's maps a
 * typed framebuffer's first show (poulsback_display_psb_prepare_fb) and acts on
 * typed framebuffers only, the cursor's pins a new image. */
static int drm_atomic_helper_prepare_planes(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i;
    int ret;
    for (i = 0; i < 4; i++)
        if (s->planes[i].ptr &&
            (ret = (i < 2 ? poulsback_display_psb_prepare_fb
                          : psb_intel_cursor_prepare_fb)(s->planes[i].ptr, s->planes[i].new_state)))
            return ret;
    return 0;
}
static int drm_atomic_helper_swap_state(struct drm_atomic_state *s, bool stall)
{
    unsigned int i;
    for (i = 0; i < 4; i++) {
        if (i < 2 && s->crtcs[i].ptr)
            s->crtcs[i].ptr->state = s->crtcs[i].new_state;
        if (s->planes[i].ptr)
            s->planes[i].ptr->state = s->planes[i].new_state;
        if (i < 2 && s->connectors[i].ptr)
            s->connectors[i].ptr->state = s->connectors[i].new_state;
    }
    return 0;
}
/* The commit's reference: put by the tail's cleanup, or by a flip's release. */
static void drm_atomic_state_get(struct drm_atomic_state *s)
{
    s->refs++;
}
static void drm_atomic_state_put(struct drm_atomic_state *s)
{
    if (s->refs-- <= 0)
        fail("an atomic state put without its reference");
}
static void drm_atomic_helper_commit_hw_done(struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr && s->crtcs[i].new_state->event)
            fail("an event left at hw_done");
}
/* The old state. 6.1's took the new one before the swap (or in place), which is
 * drm_atomic_helper_unprepare_planes's from 6.6 on. */
static void drm_atomic_helper_cleanup_planes(struct drm_device *drm, struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 2; i < 4; i++)
        if (s->planes[i].ptr)
            psb_intel_cursor_cleanup_fb(s->planes[i].ptr,
                                        LINUX_SERIES < 606 &&
                                                s->planes[i].old_state == s->planes[i].ptr->state
                                            ? s->planes[i].new_state
                                            : s->planes[i].old_state);
}
/* The planes a commit prepared and does not swap in, or an update in place replaced; inline: not
 * every series has a caller of it, nor of each helper below that is inline. */
static inline void drm_atomic_helper_unprepare_planes(struct drm_device *drm,
                                                      struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 2; i < 4; i++)
        if (s->planes[i].ptr)
            psb_intel_cursor_cleanup_fb(s->planes[i].ptr, s->planes[i].new_state);
}
static unsigned int cleanup_done_calls;
static void drm_atomic_helper_commit_cleanup_done(struct drm_atomic_state *s)
{
    (void)s;
    cleanup_done_calls++;
}
static void drm_calc_timestamping_constants(struct drm_crtc *crtc,
                                            const struct drm_display_mode *mode)
{
    vblank_clock[to_gma_crtc(crtc)->pipe] = true;
    event("timestamp-constants", to_gma_crtc(crtc)->pipe);
}
static void drm_atomic_helper_calc_timestamping_constants(struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr && s->crtcs[i].new_state->enable)
            drm_calc_timestamping_constants(s->crtcs[i].ptr, &s->crtcs[i].new_state->adjusted_mode);
}
static void dma_fence_signal(struct dma_fence *fence);
static u64 drm_crtc_vblank_count(struct drm_crtc *crtc);
static void drm_crtc_send_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e)
{
    /* The kernel frees an event as it sends it. */
    if (e->sent)
        fail("an event sent twice");
    e->sent = true;
    e->sent_count = drm_crtc_vblank_count(crtc);
    e->sent_cleanups = cleanup_done_calls;
    if (e->base.fence) /* drm_send_event_helper, drm_file.c:783-788 (locked 6.1) */
        dma_fence_signal(e->base.fence);
}
/* drm_atomic_helper_update_legacy_modeset_state (drm_atomic_helper.c:1298-1356). */
static void drm_atomic_helper_update_legacy_modeset_state(struct drm_device *drm,
                                                          struct drm_atomic_state *s)
{
    unsigned int i;
    for (i = 0; i < 2; i++) {
        struct drm_connector *c = s->connectors[i].ptr;
        struct drm_crtc *crtc;
        if (!c)
            continue;
        if (c->encoder) {
            c->encoder->crtc = NULL;
            c->encoder = NULL;
        }
        crtc = s->connectors[i].new_state->crtc;
        if ((!crtc && s->connectors[i].old_state->crtc) ||
            (crtc && drm_atomic_crtc_needs_modeset(crtc->state)))
            c->dpms = crtc && crtc->state->active ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
    }
    for (i = 0; i < 2; i++) {
        struct drm_connector *c = s->connectors[i].ptr;
        if (!c || !s->connectors[i].new_state->crtc)
            continue;
        c->encoder = s->connectors[i].new_state->best_encoder;
        c->encoder->crtc = s->connectors[i].new_state->crtc;
    }
    for (i = 0; i < 2; i++) {
        struct drm_crtc *crtc = s->crtcs[i].ptr;
        struct drm_plane_state *ps;
        if (!crtc)
            continue;
        crtc->mode = s->crtcs[i].new_state->mode;
        crtc->enabled = s->crtcs[i].new_state->enable;
        ps = drm_atomic_get_new_plane_state(s, crtc->primary);
        if (ps && ps->crtc == crtc) {
            crtc->x = (int)(ps->src_x >> 16);
            crtc->y = (int)(ps->src_y >> 16);
        }
    }
}

/* Run work inline except when a scenario tests the gap between publication
 * and execution. */
#define GFP_KERNEL 0
static bool kzalloc_fail;
static bool defer_work;
static struct work_struct *deferred_work;
#define kzalloc(size, flags) (kzalloc_fail ? NULL : calloc(1, (size)))
#define kzalloc_obj(object) kzalloc(sizeof(object), GFP_KERNEL)
#define kfree(p) free(p)
#define INIT_WORK(w, f) ((w)->func = (f))
typedef struct {
    int refs;
} refcount_t;
#define refcount_set(r, n) ((r)->refs = (int)(n))
#define refcount_dec_and_test(r) (--(r)->refs == 0)
static bool queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
    (void)wq;
    if (defer_work) {
        if (deferred_work)
            fail("more than one deferred display work item");
        deferred_work = w;
    } else {
        w->func(w);
    }
    return true;
}
static void run_deferred_work(void)
{
    struct work_struct *w = deferred_work;
    defer_work = false;
    deferred_work = NULL;
    if (w)
        w->func(w);
    else
        fail("missing deferred display work");
}
/* flush_workqueue runs a deferred item while set (a late owner's finish, which
 * flushes the queue before it looks for mapped images). */
static bool flush_runs_deferred;
static void flush_workqueue(struct workqueue_struct *wq)
{
    (void)wq;
    if (flush_runs_deferred && deferred_work)
        run_deferred_work();
}

/* --- The services the typed source path calls ------------------------------ */

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, value) ((x) = (value))
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
/* A scenario that drives a WARN_ON on purpose logs it instead of failing. */
static bool warn_expected;
#define WARN_ON(condition)                                                                         \
    ({                                                                                             \
        bool warned_ = !!(condition);                                                              \
        if (warned_ && warn_expected)                                                              \
            mark("WARN_ON(" #condition ") expected");                                              \
        else if (warned_)                                                                          \
            fail("WARN_ON(" #condition ")");                                                       \
        warned_;                                                                                   \
    })
#define drm_WARN_ONCE(drm, condition, ...)                                                         \
    ({                                                                                             \
        int warned_ = !!(condition);                                                               \
        if (warned_)                                                                               \
            mark("drm_WARN_ONCE(" #condition ")");                                                 \
        warned_;                                                                                   \
    })
#define BUG_ON(condition)                                                                          \
    do {                                                                                           \
        if (condition) {                                                                           \
            fail("BUG_ON(" #condition ")");                                                        \
            exit(2);                                                                               \
        }                                                                                          \
    } while (0)
#define wmb() mark("wmb")
#define msleep(ms) event("msleep", (ms))
static unsigned int drm_warnings;
#define drm_warn(drm, ...) ((void)(drm), message(__VA_ARGS__), (void)drm_warnings++)
#define spin_lock_irqsave(lock, flags) ((void)++*(lock), local_irq_save(flags))
#define spin_unlock_irqrestore(lock, flags) ((void)--*(lock), local_irq_restore(flags))
#define drm_info(drm, ...) message(__VA_ARGS__)
#define drm_err(drm, ...) message(__VA_ARGS__)
#define drm_err_once(drm, ...) message(__VA_ARGS__)
#define drm_warn_on_modeset_not_all_locked(drm) ((void)(drm))
#define THIS_MODULE ((struct module *)0)
static bool module_get_refused;
#define try_module_get(module) ((void)(module), !module_get_refused)
#define module_put(module) ((void)(module), mark("module_put"))
#define INT_MAX 2147483647
#define ERR_PTR(error) ((void *)(long)(error))
#define PTR_ERR(pointer) ((long)(pointer))
#define IS_ERR(pointer) ((unsigned long)(pointer) >= (unsigned long)-4095)
#define DRM_MODE_SCALE_FULLSCREEN 1 /* drm_mode.h; NO_SCALE is gma500's name for CENTER */
#define DRM_MODE_SCALE_CENTER 2
#define DRM_MODE_SCALE_NO_SCALE DRM_MODE_SCALE_CENTER
#define DRM_MODE_SCALE_ASPECT 3
#define DRM_PLANE_NO_SCALING (1 << 16)
/* drm_fourcc.h */
#define fourcc_code(a, b, c, d) ((u32)(a) | ((u32)(b) << 8) | ((u32)(c) << 16) | ((u32)(d) << 24))
#define DRM_FORMAT_XRGB8888 fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888 fourcc_code('X', 'B', '2', '4')
#define DRM_FORMAT_ARGB8888 fourcc_code('A', 'R', '2', '4')
#define DRM_FORMAT_RGB565 fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_XRGB1555 fourcc_code('X', 'R', '1', '5')
#define DRM_FORMAT_C8 fourcc_code('C', '8', ' ', ' ')
#define DRM_FORMAT_MOD_LINEAR 0
/* dma-resv.h's usages: prepare_fb takes a typed BO's WRITE fences. */
enum dma_resv_usage { DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE };

/* 0, except where the debugfs scenario sets a time past 2^32 ns. */
static u64 ktime_ns;
static u64 ktime_get_ns(void)
{
    return ktime_ns;
}
/* irqflags.h and ktime.h for the scanout query's timing window: each clock read
 * logs whether local interrupts are off. */
static int irqs_off;
#define local_irq_save(flags) ((flags) = (unsigned long)irqs_off++)
#define local_irq_restore(flags) (irqs_off = (int)(flags))
static ktime_t clock_reads; /* each read is 1 us later */
static ktime_t ktime_get(void)
{
    flush_palette();
    printf("ktime_get, interrupts %s\n", irqs_off ? "off" : "on");
    return ++clock_reads * 1000;
}
/* The display debug category is off, so no timing record is taken, except where
 * the debugfs scenario turns it on. */
static bool debug_display;
static bool poulsback_debug_on(u32 categories)
{
    return debug_display && (categories & POULSBACK_DEBUG_DISPLAY);
}
static void *memchr_inv(const void *start, int c, size_t bytes)
{
    const u8 *at = start;
    for (; bytes; bytes--, at++)
        if (*at != (u8)c)
            return (void *)at;
    return NULL;
}
static void mutex_init(struct mutex *lock)
{
    lock->held = false;
}
static void mutex_destroy(struct mutex *lock)
{
    if (lock->held)
        fail("a held mutex destroyed");
}
static void mutex_lock(struct mutex *lock)
{
    if (lock->held)
        fail("a mutex taken twice");
    lock->held = true;
}
/* A display cycle that ends as the fault drops this lock (gem fault). */
static struct mutex *cycle_end_lock;
static bool *cycle_end_flag;
static void mutex_unlock(struct mutex *lock)
{
    if (!lock->held)
        fail("a mutex released unheld");
    lock->held = false;
    if (lock == cycle_end_lock) {
        *cycle_end_flag = false;
        cycle_end_lock = NULL;
    }
}
#define lockdep_assert_held(lock)                                                                  \
    do {                                                                                           \
        if (!(lock)->held)                                                                         \
            fail("lockdep_assert_held(" #lock ")");                                                \
    } while (0)

/* The SGX source is bound with its first epoch and nothing lost. */
#define MODEL_EPOCH 1
void poulsback_epoch_snapshot(struct poulsback_epoch_snapshot *out)
{
    *out = (struct poulsback_epoch_snapshot){.epoch = MODEL_EPOCH, .bound = true};
}
/* A store group's gate: the groups admitted before a loss commits (-1: no
 * loss); a typed store needs the model's epoch. */
static int store_groups_left = -1;
bool poulsback_epoch_store_begin(struct drm_device *dev, u64 want, u32 tolerated,
                                 unsigned long *flags)
{
    (void)dev, (void)tolerated;
    *flags = 0;
    if ((want && want != MODEL_EPOCH) || !store_groups_left)
        return false;
    if (store_groups_left > 0)
        store_groups_left--;
    store_gate_open++;
    return true;
}
void poulsback_epoch_store_end(unsigned long flags)
{
    (void)flags;
    if (!store_gate_open--)
        fail("a source gate closed twice");
}
static int admission_refused;   /* the next admission's answer (0: admitted) */
static unsigned int admissions; /* every admission granted */
int poulsback_epoch_external_begin(struct drm_device *dev)
{
    int ret = admission_refused;
    admissions += !ret;
    admission_refused = 0;
    if (!ret)
        admitted++;
    return ret;
}
int poulsback_epoch_external_end(struct drm_device *dev)
{
    if (admitted-- <= 0)
        fail("an admission ended twice");
    return 0;
}
static bool unplugged; /* drm_dev_enter refuses */
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    if (unplugged)
        return false;
    *idx = ++entered;
    return true;
}
static void drm_dev_exit(int idx)
{
    if (idx != entered--)
        fail("drm_dev_exit out of order");
}

/* The model's physical pages (struct page's pfn). */
static unsigned long page_to_pfn(const struct page *page)
{
    return page->pfn;
}
static u64 page_to_phys(const struct page *page)
{
    return (u64)page_to_pfn(page) << PAGE_SHIFT;
}

/* kernel/resource.c's allocate_resource for these calls (no alignf): the first
 * aligned gap among root's children inside [min, max], or EBUSY. */
static int allocate_resource(struct resource *root, struct resource *r, resource_size_t size,
                             resource_size_t min_at, resource_size_t max_at, resource_size_t align,
                             void *alignf, void *alignf_data)
{
    struct resource **link = &root->child;
    resource_size_t at = max(min_at, root->start), last = min(max_at, root->end);
    for (;;) {
        struct resource *next = *link;
        resource_size_t start = (at + align - 1) & ~(align - 1);
        resource_size_t end = next && next->start - 1 < last ? next->start - 1 : last;
        if (size && start >= at && start <= end && size - 1 <= end - start) {
            r->start = start;
            r->end = start + size - 1;
            r->parent = root;
            r->sibling = next;
            r->child = NULL;
            *link = r;
            return 0;
        }
        if (!next)
            return -EBUSY;
        at = max(at, next->end + 1);
        link = &next->sibling;
    }
}
static int release_resource(struct resource *r)
{
    struct resource **link = r->parent ? &r->parent->child : NULL;
    while (link && *link != r)
        link = &(*link)->sibling;
    if (!link) {
        fail("a resource released twice");
        return -EINVAL;
    }
    *link = r->sibling;
    r->parent = r->sibling = NULL;
    return 0;
}
static resource_size_t resource_size(const struct resource *r)
{
    return r->end - r->start + 1;
}

/* A fence: waited for, it signals (waits counts the waits that blocked); its status is 0 until then, then its
 * error or 1 (dma-fence.h). The legacy scenarios have none. */
struct dma_fence {
    bool signaled;
    int error, waits, signals;
    /* A dma_fence_array (dma-fence-array.c, 6.1): its children; it carries the
     * first failed child's error only once its signalling is enabled
     * (dma_fence_array_signaled clears the pending error otherwise). */
    struct dma_fence **children;
    unsigned count;
    bool enabled;
};
struct dma_fence_array {
    struct dma_fence base;
};
/* The WRITE fence a typed BO's reservation holds, where a scenario sets one;
 * no BO has a kernel fence. Two writers (resv_writers) make dma-resv.c's
 * singleton an array (dma_resv_get_singleton, 6.1 dma-resv.c:615-655). */
static struct dma_fence *resv_write_fence, *resv_writers[2];
static struct dma_fence resv_writers_array = {.children = resv_writers, .count = 2};
static int dma_resv_get_singleton(struct dma_resv *resv, enum dma_resv_usage usage,
                                  struct dma_fence **fence)
{
    *fence = usage != DMA_RESV_USAGE_WRITE ? NULL
             : resv_writers[0]             ? &resv_writers_array
                                           : resv_write_fence;
    return 0;
}
static bool dma_fence_children_signaled(const struct dma_fence *fence)
{
    unsigned i;
    for (i = 0; i < fence->count; i++)
        if (!fence->children[i]->signaled)
            return false;
    return true;
}
/* Whether the BO's WRITE fence, if any, has signalled (dma_resv_test_signaled). */
static bool dma_resv_test_signaled(struct dma_resv *resv, enum dma_resv_usage usage)
{
    if (usage == DMA_RESV_USAGE_WRITE && resv_writers[0])
        return dma_fence_children_signaled(&resv_writers_array);
    return usage != DMA_RESV_USAGE_WRITE || !resv_write_fence || resv_write_fence->signaled;
}
static void dma_fence_enable_signaling(struct dma_fence *fence)
{
    fence->enabled = true;
}
static long dma_fence_wait(struct dma_fence *fence, bool intr)
{
    unsigned i;
    if (fence->children) {
        fence->enabled = true;
        fence->waits += !dma_fence_children_signaled(fence);
        for (i = 0; i < fence->count; i++)
            fence->children[i]->signaled = true;
        return 0;
    }
    fence->waits += !fence->signaled;
    fence->signaled = true;
    return 0;
}
static int dma_fence_get_status(struct dma_fence *fence)
{
    unsigned i;
    if (fence->children) {
        if (!dma_fence_children_signaled(fence))
            return 0;
        for (i = 0; fence->enabled && i < fence->count; i++)
            if (fence->children[i]->error)
                return fence->children[i]->error;
        return 1;
    }
    return fence->signaled ? (fence->error ?: 1) : 0;
}
static bool dma_fence_is_array(struct dma_fence *fence)
{
    return fence->children != NULL;
}
/* No fence is counted: a scenario's fences live on its stack. */
static struct dma_fence *dma_fence_get(struct dma_fence *fence)
{
    return fence;
}
static void dma_fence_put(struct dma_fence *fence)
{
    (void)fence;
}
static u64 dma_fence_context_alloc(unsigned num)
{
    return num;
}
/* An array of a client's IN fence and a kernel fence: none in these scenarios. */
static struct dma_fence_array *dma_fence_array_create(int num, struct dma_fence **fences,
                                                      u64 context, unsigned seqno)
{
    (void)num, (void)fences, (void)context, (void)seqno;
    fail("an IN fence beside a kernel fence, which no scenario sets");
    return NULL;
}
static void dma_fence_signal(struct dma_fence *fence)
{
    fence->signaled = true;
    fence->signals++;
}
static void dma_fence_set_error(struct dma_fence *fence, int error)
{
    if (fence->signaled)
        fail("an error set on a signalled fence");
    fence->error = error;
}
/* drm_gem_atomic_helper.c:143-200 (locked 6.1): a client's IN_FENCE_FD (the
 * plane state's fence) takes only the BO's kernel fences; without one the
 * plane waits for its WRITE fences. One plane, no fence chain. */
static int drm_gem_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct dma_fence *fence = state->fence, *next;
    int ret;
    if (!state->fb)
        return 0;
    ret = dma_resv_get_singleton(state->fb->obj[0]->resv,
                                 fence ? DMA_RESV_USAGE_KERNEL : DMA_RESV_USAGE_WRITE, &next);
    if (ret)
        return ret;
    if (next && fence)
        fail("a fence chain, which the fixture does not model");
    state->fence = next ?: fence;
    return 0;
}

static void drm_framebuffer_get(struct drm_framebuffer *fb)
{
    fb->refcount++;
}
static void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    if (fb->refcount-- <= 0)
        fail("a framebuffer put without its reference");
}

/* DRM's vblank state per pipe: the count, the references and the event armed
 * for a later count (drm_vblank.c:1057-1068). */
static struct {
    u64 count;
    int refs;
    struct drm_pending_vblank_event *armed;
    /* Vblanks the hardware passed with the interrupt off (no reference): the
     * first reference's enable counts them (drm_vblank_enable,
     * drm_update_vblank_count, drm_vblank.c:1162-1203). */
    u64 lag;
} vblanks[2];
static int vblank_fail_at;
static int drm_crtc_vblank_get(struct drm_crtc *crtc)
{
    unsigned int pipe = (unsigned int)to_gma_crtc(crtc)->pipe;
    if (vblank_fail_at && !--vblank_fail_at)
        return -EINVAL;
    if (!vblanks[pipe].refs++) {
        vblanks[pipe].count += vblanks[pipe].lag;
        vblanks[pipe].lag = 0;
    }
    return 0;
}
static void drm_crtc_vblank_put(struct drm_crtc *crtc)
{
    if (vblanks[to_gma_crtc(crtc)->pipe].refs-- <= 0)
        fail("a vblank reference put twice");
}
static u64 drm_crtc_vblank_count(struct drm_crtc *crtc)
{
    return vblanks[to_gma_crtc(crtc)->pipe].count;
}
static u64 drm_crtc_accurate_vblank_count(struct drm_crtc *crtc)
{
    return vblanks[to_gma_crtc(crtc)->pipe].count;
}
/* Set: the hardware passes a vblank just before drm_crtc_arm_vblank_event's own
 * count sample (its interrupt waits for the event lock; pipe_vblank_irq runs it). */
static bool arm_hw_vblank[2];
static void hw_vblank(unsigned int pipe);
static void drm_crtc_arm_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e)
{
    unsigned int pipe = (unsigned int)to_gma_crtc(crtc)->pipe;
    if (vblanks[pipe].armed)
        fail("two events armed on one pipe");
    if (arm_hw_vblank[pipe]) {
        arm_hw_vblank[pipe] = false;
        hw_vblank(pipe);
    }
    e->sequence = drm_crtc_accurate_vblank_count(crtc) + 1;
    INIT_LIST_HEAD(&e->base.link);
    vblanks[pipe].armed = e;
}
/* list_del of an armed event's link (under the event lock): disarmed. */
static void list_del(struct list_head *entry)
{
    unsigned int p;
    for (p = 0; p < 2; p++)
        if (vblanks[p].armed && &vblanks[p].armed->base.link == entry)
            vblanks[p].armed = NULL;
    entry->next = entry->prev = NULL;
}
static struct drm_crtc *drm_crtc_from_index(struct drm_device *drm, int index)
{
    return index >= 0 ? crtc_at((unsigned int)index) : NULL;
}
static unsigned int lock_all_calls, lock_all_base;
static int drm_modeset_lock_all_ctx(struct drm_device *drm, struct drm_modeset_acquire_ctx *ctx)
{
    lock_all_calls++;
    return 0;
}
/* drm_modeset_lock.h's DRM_MODESET_LOCK_ALL_BEGIN/END without contention. */
/* modeset_all_held: DRM_MODESET_LOCK_ALL_BEGIN without its END (above). */
#define DRM_MODESET_LOCK_ALL_BEGIN(drm, ctx, flags, ret)                                           \
    ((ctx).locked = 1, modeset_all_held++, (ret) = drm_modeset_lock_all_ctx((drm), &(ctx)))
#define DRM_MODESET_LOCK_ALL_END(drm, ctx, ret)                                                    \
    ((void)(drm), (ctx).locked = 0, modeset_all_held--, (void)(ret))
/* drm_atomic_uapi.c:187-226 and 239-260, a plane state's CRTC and framebuffer:
 * the CRTC's state is in every state that reaches them, and the core's
 * framebuffer references are not the driver's (refcount above). */
static int drm_atomic_set_crtc_for_plane(struct drm_plane_state *ps, struct drm_crtc *crtc)
{
    ps->crtc = crtc;
    return 0;
}
static void drm_atomic_set_fb_for_plane(struct drm_plane_state *ps, struct drm_framebuffer *fb)
{
    ps->fb = fb;
}

/* framebuffer.c's items follow the legacy ADDFB2 mocks (framebuffer-c.current.inc below). */
bool psb_framebuffer_is_legacy(const struct drm_framebuffer *fb);
/* poulsback_framebuffer.c and poulsback_bo.h over the fixture's buffers (below). */
static struct poulsback_display_image *poulsback_framebuffer_image(struct drm_framebuffer *fb);
static int poulsback_bo_display_pin(struct drm_gem_object *obj, struct page ***pages, u32 *count);
static void poulsback_bo_display_unpin(struct drm_gem_object *obj);

/* --- The typed source path, with gma500's GTT helpers and display pin ------- */

#include "gtt-c.current.inc"
int poulsback_display_gtt_store(struct drm_device *dev, u64 epoch, u32 tolerated,
                                const struct resource *res, struct page **pages, u32 *stored);
/* The real pin and unpin of poulsback_gem_object.c (the hold, the admission, the reservation, the pages
 * and the GTT) run in the gem scenarios at the end of main; the display flows keep
 * the logging stand-ins above, under the real names' macros while they are included. */
struct dma_buf;
/* A VMA as the object's mmap sees it; protections are flag bits here. */
typedef unsigned long pgprot_t;
struct vm_area_struct {
    unsigned long vm_flags, vm_pgoff, vm_start;
    pgprot_t vm_page_prot;
    void *vm_private_data;
};
/* gem.c's fault on such a VMA: SIGBUS kills the client; NOPAGE resumes it. */
typedef unsigned int vm_fault_t;
typedef unsigned long pgoff_t;
#define VM_FAULT_OOM 0x0001U
#define VM_FAULT_SIGBUS 0x0002U
#define VM_FAULT_NOPAGE 0x0100U
struct vm_fault {
    struct vm_area_struct *vma;
    unsigned long address;
    pgoff_t pgoff;
};
static vm_fault_t vmf_error(int err)
{
    return err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
}
static unsigned long inserted_pfn; /* the last one */
static vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn)
{
    inserted_pfn = pfn;
    (void)vma;
    (void)addr;
    event_hex("insert pfn", (u32)pfn);
    return VM_FAULT_NOPAGE;
}
#define VM_SHARED 0x08UL
#define VM_MAYWRITE 0x20UL
#define VM_IO 0x4000UL
#define VM_DONTEXPAND 0x40000UL
#define VM_PFNMAP 0x400UL
#define VM_DONTDUMP 0x4000000UL
#define PGPROT_WC 0x10000000UL
#define PGPROT_DECRYPTED 0x20000000UL
static inline void vm_flags_set(struct vm_area_struct *vma, unsigned long flags)
{
    vma->vm_flags |= flags;
}
static inline bool vma_is_cow_mapping(const struct vm_area_struct *vma)
{
    return (vma->vm_flags & (VM_SHARED | VM_MAYWRITE)) == VM_MAYWRITE;
}
static pgprot_t vm_get_page_prot(unsigned long flags)
{
    return flags & VM_SHARED;
}
static pgprot_t pgprot_writecombine(pgprot_t prot)
{
    return prot | PGPROT_WC;
}
static pgprot_t pgprot_decrypted(pgprot_t prot)
{
    return prot | PGPROT_DECRYPTED;
}
static unsigned long drm_vma_node_start(const struct drm_vma_offset_node *node)
{
    return node->start;
}
/* poulsback_bo.c's export of a page-backed object: a marker dma-buf. */
static int legacy_exports;
static struct dma_buf *poulsback_prime_export_legacy(struct drm_gem_object *obj, int flags)
{
    static char marker;
    (void)obj, (void)flags;
    legacy_exports++;
    return (struct dma_buf *)&marker;
}
static int resv_lock_error;
static int *resv_sets_held;
static struct page **gem_pages_result;
static int pages_wc_error, pages_wb_error;
static int dma_resv_lock(struct dma_resv *resv, void *ctx)
{
    (void)resv;
    (void)ctx;
    if (resv_lock_error) {
        mark("resv lock refused");
        return resv_lock_error;
    }
    if (resv_sets_held)
        *resv_sets_held = -EIO; /* another caller's hold lands while this one waits */
    mark("resv lock");
    return 0;
}
static void dma_resv_unlock(struct dma_resv *resv)
{
    (void)resv;
    mark("resv unlock");
}
static struct page **drm_gem_get_pages(struct drm_gem_object *obj)
{
    (void)obj;
    mark("get pages");
    return gem_pages_result;
}
static void drm_gem_put_pages(struct drm_gem_object *obj, struct page **pages, bool dirty,
                              bool accessed)
{
    (void)obj;
    (void)pages;
    (void)dirty;
    (void)accessed;
    mark("put pages");
}
static int set_pages_array_wc(struct page **pages, int count)
{
    (void)pages;
    event("set wc", count);
    return pages_wc_error;
}
static int set_pages_array_wb(struct page **pages, int count)
{
    (void)pages;
    event("set wb", count);
    return pages_wb_error;
}
static inline int poulsback_set_pages(struct page **pages, int count,
                                      int (*set)(struct page **, int))
{
    return set(pages, count);
}
static void poulsback_gem_hold_locked(struct psb_gem_object *pobj, int error)
{
    event("gem hold (locked)", error);
    pobj->poulsback_held = error;
}
static void poulsback_gem_hold(struct psb_gem_object *pobj, int error)
{
    event("gem hold", error);
    pobj->poulsback_held = error;
}
/* The fault's wait for the display cycle: the cycle ends meanwhile (the gate
 * open, or closed for good with the island unknown) or a signal interrupts. */
#define ERESTARTSYS 512
static struct drm_psb_private owner;
static bool cycle_wait_signal, cycle_wait_unknown;
static int cycle_wait(void *var)
{
    if (var != &owner.poulsback_display_cycling)
        fail("the fault waited on something other than the display cycle");
    mark("wait for the display cycle");
    if (cycle_wait_signal)
        return -ERESTARTSYS;
    if (cycle_wait_unknown)
        owner.poulsback_display_island_unknown = true;
    else
        owner.poulsback_display_cycling = false;
    return 0;
}
#define wait_var_event_interruptible(var, condition)                                               \
    ({                                                                                             \
        int wait_ret_ = (condition) ? 0 : cycle_wait(var);                                         \
        if (!wait_ret_ && !(condition))                                                            \
            fail("the wait for the display cycle ended without its condition");                    \
        wait_ret_;                                                                                 \
    })
/* The I2C buses' side of the gate: no scenario here starts a transfer. */
#define current ((void *)&owner)
#define INT_MIN (-0x7fffffff - 1)
#define atomic_inc_unless_negative(a) (*(a) < 0 ? false : (++*(a), true))
#define atomic_dec_return(a) (--*(a))
#define atomic_or(value, a) (*(a) |= (value))
#define atomic_read_acquire(a) (*(a))
#define wake_up_var(var) ((void)(var))
#define wait_var_event(var, condition) ((condition) ? (void)0 : fail("a wait for I2C transfers"))
#include "poulsback_display_gate-h.current.inc"
#include "poulsback_display_gate-c.current.inc"
#undef current
#include "poulsback_gem_object-h.current.inc"
#undef psb_gem_pin
#undef psb_gem_unpin
#include "poulsback_gem_object-c.current.inc"
#define psb_gem_pin psb_gem_pin_stub
#define psb_gem_unpin psb_gem_unpin_stub
#include "gem-c.current.inc"
#include "poulsback_vm_layout-c.current.inc" /* poulsback_vm_pte, ADDFB2's view rule */
#include "poulsback_display-c.current.inc"

/* --- Debugfs and DISPLAY_INFO's kernel services ---------------------------- */

/* seq_file.h: what a show writes is logged line by line as "S ...". */
struct seq_file {
    void *private;
};
static bool seq_line_start = true;
static void seq_printf(struct seq_file *f, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void seq_printf(struct seq_file *f, const char *format, ...)
{
    char text[512];
    const char *at;
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    flush_palette();
    for (at = text; *at; at++) {
        if (seq_line_start)
            fputs("S ", stdout);
        putchar(*at);
        seq_line_start = *at == '\n';
    }
}
#define seq_puts(f, text) seq_printf((f), "%s", (text))
/* debugfs.h and fs.h's file operations; show is the fixture's own way to a seq_file's text, with
 * the file's data as private. The scanout files have none. */
struct dentry {
    int unused;
};
struct inode {
    void *i_private;
};
struct file {
    void *private_data;
};
struct file_operations {
    struct module *owner;
    int (*open)(struct inode *inode, struct file *file);
    ssize_t (*read)(struct file *file, char *to, size_t count, loff_t *ppos);
    int (*release)(struct inode *inode, struct file *file);
    loff_t (*llseek)(struct file *file, loff_t offset, int whence);
    int (*show)(struct seq_file *f, void *unused);
};
static loff_t default_llseek(struct file *file, loff_t offset, int whence)
{
    fail("a debugfs file was seeked");
    return -EINVAL;
}
static struct debugfs_file {
    const char *name;
    void *data;
    const struct file_operations *fops;
} debugfs_files[5];
static unsigned int debugfs_count;
static struct dentry *debugfs_create_file(const char *name, unsigned short mode,
                                          struct dentry *parent, void *data,
                                          const struct file_operations *fops)
{
    flush_palette();
    printf("debugfs %s 0%o\n", name, (unsigned int)mode);
    if (debugfs_count == 5)
        fail("more debugfs files than the source creates");
    else
        debugfs_files[debugfs_count++] = (struct debugfs_file){name, data, fops};
    return NULL;
}
enum drm_minor_type { DRM_MINOR_PRIMARY, DRM_MINOR_CONTROL, DRM_MINOR_RENDER };
struct drm_minor {
    int type;
    struct dentry *debugfs_root;
    struct drm_device *dev;
};
/* slab.h's kmalloc; kmalloc_fails refuses the next one. */
static bool kmalloc_fails;
static void *kmalloc(size_t size, int flags)
{
    if (kmalloc_fails) {
        kmalloc_fails = false;
        return NULL;
    }
    return malloc(size);
}
static void *kmalloc_array(size_t n, size_t size, int flags)
{
    return kmalloc(n * size, flags);
}
/* drm_modeset_lock.c over the lock model (a lock's ww_mutex ctx), as 6.1's
 * modeset_lock, drm_modeset_drop_locks and modeset_backoff: a lock the context
 * holds is taken again with 0 (-EALREADY there); deadlocks answers that many later
 * locks, taken while the context holds another, with -EDEADLK and marks the lock
 * contended. A contended context takes no lock and drops none until its backoff
 * (each a WARN_ON there), which drops every lock the context holds and takes the
 * contended one; a backoff without contention is a WARN_ON too. */
static struct drm_modeset_lock *acquired[4];
static unsigned int acquired_count;
static int deadlocks;
static void drm_modeset_acquire_init(struct drm_modeset_acquire_ctx *ctx, u32 flags)
{
    if (acquired_count)
        fail("an acquire context begun over held locks");
    ctx->locked = 0;
    ctx->contended = NULL;
}
static int modeset_lock(struct drm_modeset_lock *lock, struct drm_modeset_acquire_ctx *ctx)
{
    if (lock->mutex.ctx == &ctx->ww_ctx)
        return 0;
    if (lock->mutex.ctx || acquired_count == 4) {
        fail("a modeset lock held by another context, or more than four");
        return -EBUSY;
    }
    lock->mutex.ctx = &ctx->ww_ctx;
    acquired[acquired_count++] = lock;
    return 0;
}
static int drm_modeset_lock(struct drm_modeset_lock *lock, struct drm_modeset_acquire_ctx *ctx)
{
    if (!ctx)
        return 0;
    if (ctx->contended)
        fail("a modeset lock taken by a contended context (no backoff)");
    if (acquired_count && deadlocks && lock->mutex.ctx != &ctx->ww_ctx) {
        deadlocks--;
        ctx->contended = lock;
        event("modeset lock -EDEADLK, locks held", (long)acquired_count);
        return -EDEADLK;
    }
    return modeset_lock(lock, ctx);
}
static void drm_modeset_drop_locks(struct drm_modeset_acquire_ctx *ctx)
{
    if (ctx->contended)
        fail("modeset locks dropped by a contended context (no backoff)");
    while (acquired_count)
        acquired[--acquired_count]->mutex.ctx = NULL;
}
static int drm_modeset_backoff(struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_modeset_lock *contended = ctx->contended;
    ctx->contended = NULL;
    if (!contended) {
        fail("a modeset backoff without contention");
        return 0;
    }
    drm_modeset_drop_locks(ctx);
    return modeset_lock(contended, ctx);
}
static void drm_modeset_acquire_fini(struct drm_modeset_acquire_ctx *ctx)
{
    if (acquired_count)
        fail("an acquire context finished with locks held");
}
static void drm_modeset_unlock(struct drm_modeset_lock *lock)
{
    (void)lock;
}
static bool drm_modeset_is_locked(const struct drm_modeset_lock *lock)
{
    return lock->mutex.ctx != NULL;
}
static void drm_crtc_wait_one_vblank(struct drm_crtc *crtc)
{
    (void)crtc;
    puts("drain wait vblank");
}

/* drm_plane.c's planes, live from their init to their cleanup, and drm_blend.c's properties; a
 * property answers plane_property_error, and the call that plane_refusal counts down to is refused.
 */
struct drm_plane_funcs {
    int (*update_plane)(struct drm_plane *plane, struct drm_crtc *crtc, struct drm_framebuffer *fb,
                        int crtc_x, int crtc_y, unsigned int crtc_w, unsigned int crtc_h,
                        uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                        struct drm_modeset_acquire_ctx *ctx);
    int (*disable_plane)(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx);
    void (*destroy)(struct drm_plane *plane);
    void (*reset)(struct drm_plane *plane);
    struct drm_plane_state *(*atomic_duplicate_state)(struct drm_plane *plane);
    void (*atomic_destroy_state)(struct drm_plane *plane, struct drm_plane_state *state);
};
struct drm_plane_helper_funcs {
    int (*prepare_fb)(struct drm_plane *plane, struct drm_plane_state *state);
    void (*cleanup_fb)(struct drm_plane *plane, struct drm_plane_state *state);
    int (*atomic_check)(struct drm_plane *plane, struct drm_atomic_state *state);
    int (*atomic_async_check)(struct drm_plane *plane,
                              struct drm_atomic_state *state POULSBACK_ASYNC_CHECK_FLIP);
    void (*atomic_async_update)(struct drm_plane *plane, struct drm_atomic_state *state);
};
/* The core's own table entries; no scenario calls one through a table. */
#define drm_atomic_helper_disable_plane NULL
#define drm_plane_helper_destroy NULL
#define drm_atomic_helper_plane_reset NULL
#define drm_atomic_helper_plane_duplicate_state NULL
#define drm_atomic_helper_plane_destroy_state NULL
static unsigned int planes_live, plane_refusal;
static int plane_property_error;
static int plane_call(void)
{
    return plane_refusal && !--plane_refusal ? -ENOMEM : plane_property_error;
}
static struct plane_properties {
    unsigned int zpos_calls, zpos, rotation_calls, rotation, supported;
} plane_properties;
static int drm_plane_create_zpos_immutable_property(struct drm_plane *plane, unsigned int zpos)
{
    (void)plane;
    plane_properties.zpos_calls++;
    plane_properties.zpos = zpos;
    return plane_call();
}
static int drm_plane_create_rotation_property(struct drm_plane *plane, unsigned int rotation,
                                              unsigned int supported)
{
    (void)plane;
    plane_properties.rotation_calls++;
    plane_properties.rotation = rotation;
    plane_properties.supported = supported;
    return plane_call();
}
#define DRM_MODE_BLEND_PREMULTI 0
#define DRM_MODE_BLEND_PIXEL_NONE 2
static int poulsback_plane_blend_modes(struct drm_plane *plane, unsigned int modes)
{
    if (modes != (plane->type == DRM_PLANE_TYPE_CURSOR
                      ? BIT(DRM_MODE_BLEND_PREMULTI)
                      : BIT(DRM_MODE_BLEND_PREMULTI) | BIT(DRM_MODE_BLEND_PIXEL_NONE)))
        fail("a plane's blend modes");
    return plane_call();
}
static const u32 *primary_formats; /* of the last primary plane made */
static unsigned int primary_format_count;

static int drm_universal_plane_init(struct drm_device *dev, struct drm_plane *plane, u32 crtcs,
                                    const struct drm_plane_funcs *funcs, const u32 *formats,
                                    unsigned int count, const u64 *modifiers,
                                    enum drm_plane_type type, const char *name)
{
    if (crtcs || !funcs || !formats || !count || modifiers || name)
        fail("a plane's description");
    if (plane_call())
        return -ENOMEM;
    plane->dev = dev;
    plane->type = type;
    if (type == DRM_PLANE_TYPE_PRIMARY) {
        primary_formats = formats;
        primary_format_count = count;
    }
    planes_live++;
    return 0;
}
static void drm_plane_helper_add(struct drm_plane *plane, const struct drm_plane_helper_funcs *f)
{
    if (!f->prepare_fb || !f->atomic_check ||
        !f->cleanup_fb != (plane->type == DRM_PLANE_TYPE_PRIMARY))
        fail("a plane's helpers");
}
static void drm_plane_cleanup(struct drm_plane *plane)
{
    (void)plane;
    planes_live--;
}

/* poulsback_framebuffer.c's counters (its own suite checks them): distinct values,
 * so the debugfs line shows their order. */
static void poulsback_framebuffer_counts(u32 counts[5])
{
    u32 i;
    for (i = 0; i < 5; i++)
        counts[i] = 50 - 10 * i;
}

/* gma500's kernel build passes no -Wextra, so no -Wsign-compare: psb_display_cursor_hash
 * compares gma_crtc's int pipe with a u32. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
/* seq_file.h's DEFINE_SHOW_ATTRIBUTE; an open is logged by name. */
static int single_open(struct file *file, const char *name, void *data)
{
    file->private_data = data;
    printf("single_open %s\n", name + 4);
    return 0;
}
#define DEFINE_SHOW_ATTRIBUTE(name)                                                                \
    static int name##_open(struct inode *inode, struct file *file)                                 \
    {                                                                                              \
        return single_open(file, #name, inode->i_private);                                         \
    }                                                                                              \
    static const struct file_operations name##_fops = {.open = name##_open, .show = name##_show}
/* The display flows pin and unpin through the logging stand-ins. */
#define psb_gem_display_pin psb_gem_display_pin_stub
#define psb_gem_display_unpin psb_gem_display_unpin_stub
void gma_pipe_set_base_prepared(struct drm_crtc *, int, int);
#include "poulsback_atomic-h.current.inc"
/* The scanout readback's copies (psb_scanout_take): a typed buffer's pages and stolen memory;
 * its buffer allocation may fail. */
static int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len);
static void memcpy_fromio(void *dst, const void *src, size_t len);
static bool kvmalloc_fail;
#define kvmalloc(size, flags) (kvmalloc_fail ? NULL : malloc(size))
#define kvfree(p) free(p)
#define scnprintf(buf, size, ...) ((size_t)snprintf((buf), (size), __VA_ARGS__))
#define check_mul_overflow(a, b, d) __builtin_mul_overflow((a), (b), (d))
static unsigned int resched_calls;
#define cond_resched() ((void)resched_calls++)
#define __user
/* fs/libfs.c simple_read_from_buffer. */
static ssize_t simple_read_from_buffer(void *to, size_t count, loff_t *ppos, const void *from,
                                       size_t available)
{
    loff_t pos = *ppos;
    if (pos < 0)
        return -EINVAL;
    if ((size_t)pos >= available || !count)
        return 0;
    if (count > available - (size_t)pos)
        count = available - (size_t)pos;
    memcpy(to, (const char *)from + pos, count);
    *ppos = pos + (loff_t)count;
    return (ssize_t)count;
}
#include "poulsback_display_psb_source-c.current.inc"
#undef psb_gem_display_pin
#undef psb_gem_display_unpin
#pragma GCC diagnostic pop

/* --- The driver's own bodies --------------------------------------------- */

/* The atomic helper the cursor's update_plane falls back to (below). */
static int drm_atomic_helper_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
                                          struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                          unsigned int crtc_w, unsigned int crtc_h, u32 src_x,
                                          u32 src_y, u32 src_w, u32 src_h,
                                          struct drm_modeset_acquire_ctx *ctx);

static void gma_backlight_set(struct drm_device *dev, int level)
{
    (void)dev;
    event("backlight", level);
}
static int check_plane_result;
static struct drm_plane_state *checked_plane;
static const struct drm_crtc_state *checked_crtc;
static int drm_atomic_helper_check_plane_state(struct drm_plane_state *ps,
                                               const struct drm_crtc_state *cs, int min_scale,
                                               int max_scale, bool can_position,
                                               bool can_update_disabled)
{
    checked_plane = ps;
    checked_crtc = cs;
    flush_palette();
    printf("check_plane_state scale %d..%d position %d update_disabled %d\n", min_scale, max_scale,
           can_position, can_update_disabled);
    return check_plane_result;
}
static int sdvo_set_result;
static struct drm_property *sdvo_set_property_seen;
static struct drm_connector *sdvo_set_connector_seen;
static int psb_intel_sdvo_set_property(struct drm_connector *connector,
                                       struct drm_property *property, u64 val)
{
    sdvo_set_connector_seen = connector;
    sdvo_set_property_seen = property;
    flush_palette();
    printf("sdvo set_property value %llu\n", (unsigned long long)val);
    return sdvo_set_result;
}
#if LINUX_SERIES >= 612
static bool restore_forced;
static void drm_fb_helper_restore_fbdev_mode_unlocked(struct drm_fb_helper *helper, bool force)
{
    (void)helper;
    restore_forced = force;
#else
static void drm_fb_helper_lastclose(struct drm_device *dev)
{
    (void)dev;
#endif
    flush_palette();
    printf("fb helper lastclose after %u modeset lock-alls\n", lock_all_calls - lock_all_base);
}

static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   const struct drm_display_mode *mode);
static struct drm_display_mode *drm_cvt_mode(struct drm_device *dev, int hdisplay, int vdisplay,
                                             int vrefresh, bool reduced, bool interlaced,
                                             bool margins);
static void drm_mode_probed_add(struct drm_connector *connector, struct drm_display_mode *mode);
static int psb_intel_ddc_get_modes(struct drm_connector *connector, void *adapter);
static int drm_add_modes_noedid(struct drm_connector *connector, int max_width, int max_height);
static struct psb_gem_object *psb_gem_create(struct drm_device *dev, u64 size, const char *name,
                                             bool stolen, u32 align);

/* The clock oaktrail_crtc_mode_set last asked its SDVO PLL for. The driver's own search runs
 * only for tnc_sdvo_divisors; the recorded sequences keep fixed divisors. */
static int mrst_sdvo_target;
static bool mrst_sdvo_search, mrst_sdvo_miss, mrst_sdvo_inexact;
/* The kernel builds without -Wsign-compare. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "mrst-sdvo-pll.current.inc"
#pragma GCC diagnostic pop
static bool mrst_sdvo_find_best_pll(const struct gma_limit_t *limit, struct drm_crtc *crtc,
                                    int target, int refclk, struct gma_clock_t *best_clock)
{
    if (mrst_sdvo_search)
        return driver_mrst_sdvo_find_best_pll(limit, crtc, target, refclk, best_clock);
    mrst_sdvo_target = target;
    memset(best_clock, 0, sizeof(*best_clock));
    best_clock->m = 80;
    best_clock->n = 1;
    best_clock->p1 = 2;
    best_clock->p2 = 10;
    if (mrst_sdvo_miss)
        memset(best_clock, 0, sizeof(*best_clock));
    return !mrst_sdvo_miss && !mrst_sdvo_inexact;
}

/* drm_atomic_state_helper.c's connector helpers, for a state that holds no reference. */
static void __drm_atomic_helper_connector_reset(struct drm_connector *connector,
                                                struct drm_connector_state *state)
{
    if (state)
        state->connector = connector;
    connector->state = state;
}
static void __drm_atomic_helper_connector_duplicate_state(struct drm_connector *connector,
                                                          struct drm_connector_state *state)
{
    *state = *connector->state;
}
static struct drm_connector_state *connector_state_destroyed;
static void __drm_atomic_helper_connector_destroy_state(struct drm_connector_state *state)
{
    connector_state_destroyed = state;
}

#include "gma_display-c.current.inc"
#include "poulsback_connector-c.current.inc"
#include "poulsback_lvds-h.current.inc"
#include "poulsback_lvds-c.current.inc"
#include "psb_intel_lvds-c.current.inc"
#include "poulsback_atomic-c.current.inc"
#include "psb_intel_display-c.current.inc"
/* Oak Trail's FIFO split and watermarks: the two pipes' (HW-GMA600-013) and the panel
 * pipe's alone (HW-GMA600-015), as oaktrail_crtc_dpms writes them. Both write all seven
 * words (DSPFW3 0 and DSPFW6 0x78 too). */
static bool fifo_two_pipes(void)
{
    return *slot(DSPARB) == 0x3fbf && *slot(DSPFW1) == 0x3f880a0a && *slot(DSPFW2) == 0x0b060808 &&
           *slot(DSPFW3) == 0 && *slot(DSPFW4) == 0x08030404 && *slot(DSPFW5) == 0x04040404 &&
           *slot(DSPFW6) == 0x78;
}
static bool fifo_panel_alone(void)
{
    return *slot(DSPARB) == 0x3fff && *slot(DSPFW1) == 0x3f88080a && *slot(DSPFW2) == 0x0b060808 &&
           *slot(DSPFW3) == 0 && *slot(DSPFW4) == 0x08030404 && *slot(DSPFW5) == 0x04040404 &&
           *slot(DSPFW6) == 0x78;
}

/* poulsback_hdmi.c's pipe B entry points, which oaktrail_crtc.c hands an HDMI pipe to: a
 * stand-in for their pipe and plane writes, by which this fixture follows gma500's own part.
 * test_hdmi.c runs the bodies of poulsback_hdmi.c and checks the order of their writes. The mode
 * set programs PIPEBSRC and DSPBPOS, then gma500's base (a typed one is
 * poulsback_display_psb_mode_base), then DSPBCNTR's gamma and pipe B select. DPMS on starts
 * the pipe, waits a vblank and turns the plane on only while it shows a framebuffer, DSPBSURF
 * written after; off turns the plane off (DSPBSURF after it) and then the pipe. Only the HDMI
 * scenario sets hdmi_model. A unit held in its reset: the mode set fails before any write
 * and DPMS on leaves everything off. */
static int poulsback_hdmi_crtc_mode_set(struct drm_crtc *crtc, struct drm_display_mode *mode,
                                        struct drm_display_mode *adjusted, int x, int y,
                                        struct drm_framebuffer *old_fb)
{
    const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
    struct drm_device *dev = crtc->dev;
    (void)adjusted;
    if (!hdmi_model) {
        fail("the HDMI pipe B mode set reached without an HDMI encoder");
        return -EINVAL;
    }
    if (hdmi_hold_at_mode_set) {
        hdmi_hold_at_mode_set = false;
        hdmi_held_model = true;
    }
    if (hdmi_held_model)
        return -EIO;
    REG_WRITE(PIPEBSRC, (u32)(mode->crtc_hdisplay - 1) << 16 | (u32)(mode->crtc_vdisplay - 1));
    REG_WRITE(DSPBPOS, 0);
    funcs->mode_set_base(crtc, x, y, old_fb);
    REG_WRITE(DSPBCNTR, REG_READ(DSPBCNTR) | DISPPLANE_GAMMA_ENABLE | DISPPLANE_SEL_PIPE_B);
    return 0;
}
static void poulsback_hdmi_crtc_dpms(struct drm_crtc *crtc, int mode)
{
    struct drm_device *dev = crtc->dev;
    u32 temp;
    if (!hdmi_model) {
        fail("the HDMI pipe B DPMS reached without an HDMI encoder");
        return;
    }
    if (mode != DRM_MODE_DPMS_ON) {
        drm_crtc_vblank_off(crtc);
        temp = REG_READ(DSPBCNTR);
        if (temp & DISPLAY_PLANE_ENABLE) {
            REG_WRITE(DSPBCNTR, temp & ~DISPLAY_PLANE_ENABLE);
            REG_WRITE(DSPBSURF, REG_READ(DSPBSURF));
        }
        temp = REG_READ(PIPEBCONF);
        if (temp & PIPEACONF_ENABLE)
            REG_WRITE(PIPEBCONF, temp & ~PIPEACONF_ENABLE);
        return;
    }
    if (hdmi_held_model)
        return;
    temp = REG_READ(PIPEBCONF);
    if (!(temp & PIPEACONF_ENABLE))
        REG_WRITE(PIPEBCONF, temp | PIPEACONF_ENABLE);
    gma_wait_for_vblank(dev);
    temp = REG_READ(DSPBCNTR);
    if (!(temp & DISPLAY_PLANE_ENABLE) && gma_crtc_plane_shown(crtc)) {
        REG_WRITE(DSPBCNTR, temp | DISPLAY_PLANE_ENABLE);
        REG_WRITE(DSPBSURF, REG_READ(DSPBSURF));
    }
    drm_crtc_vblank_on(crtc);
}
static void tnc_fifo(struct drm_device *dev)
{
    (void)dev;
    fail("tnc_fifo outside 4108");
}
static void tnc_sdvo_dpms(struct drm_crtc *crtc, int mode)
{
    (void)crtc;
    (void)mode;
    fail("tnc_sdvo_dpms outside 4108");
}
static int tnc_sdvo_mode_set(struct drm_crtc *crtc, struct drm_display_mode *mode,
                             struct drm_display_mode *adjusted_mode, int x, int y,
                             struct drm_framebuffer *old_fb)
{
    (void)crtc;
    (void)mode;
    (void)adjusted_mode;
    (void)x;
    (void)y;
    (void)old_fb;
    fail("tnc_sdvo_mode_set outside 4108");
    return 0;
}
static void oaktrail_sdvo_pll(struct drm_crtc *crtc, int target, struct gma_clock_t *best);
#include "tnc-crtc.current.inc"
#include "oaktrail_crtc-c.current.inc"
static u32 tnc_lvds_prepare(struct drm_encoder *encoder, const struct drm_display_mode *mode)
{
    (void)encoder;
    (void)mode;
    fail("tnc_lvds_prepare outside 4108");
    return 0;
}
#include "oaktrail_lvds-c.current.inc"
#define outb(value, port) event((port) == VGA_SR_INDEX ? "VGA index" : "VGA data", (value))
#define inb(port) (event("VGA read", (port)), (u8)0)
#include "cdv_device-c-defines.current.inc"
#include "cdv_device-c.current.inc"
#include "cdv_intel_crt-c.current.inc"
#include "cdv_intel_display-c.current.inc"
#include "cdv_intel_hdmi-c-defines.current.inc"
/* The InfoFrames have their own test (test_cedarview.c); this sink gets none. */
struct cdv_infoframe {
    int unused;
};
struct cdv_hdmi;
enum hdmi_quantization_range { HDMI_QUANTIZATION_RANGE_LIMITED = 1, HDMI_QUANTIZATION_RANGE_FULL };
static enum hdmi_quantization_range cdv_hdmi_range(const struct cdv_hdmi *hdmi,
                                                   const struct drm_display_mode *mode)
{
    (void)hdmi;
    (void)mode;
    return HDMI_QUANTIZATION_RANGE_FULL;
}
static void cdv_hdmi_build_infoframes(struct cdv_hdmi *hdmi, const struct drm_display_mode *mode,
                                      enum hdmi_quantization_range range)
{
    (void)hdmi;
    (void)mode;
    (void)range;
}
static void cdv_hdmi_send_infoframes(struct drm_device *dev, const struct cdv_hdmi *hdmi)
{
    (void)dev;
    (void)hdmi;
}
static void cdv_hdmi_stop_infoframes(struct drm_device *dev, const struct cdv_hdmi *hdmi)
{
    (void)dev;
    (void)hdmi;
}
#include "cdv_intel_hdmi-c.current.inc"
/* The SDVO device on its I2C bus (psb_intel_sdvo_write_cmd and
 * psb_intel_sdvo_read_response; the bus is not modelled): each command prints
 * with its argument bytes, and each answer is success with zero bytes but
 * GET_TRAINED_INPUTS's (input 0 trained) and GET_POWER_STATE's. The last clock rate and the input
 * DTD's dot clock are kept for the checks. */
#include "psb_intel_sdvo_regs.h"
struct i2c_adapter {
    int unused;
};
#define REG_READ_AUX(where) reg_read(dev, (where))
/* Tunnel Creek's SDVO port is on the second display function alone: its writes are kept apart. */
static u32 tnc_port;
static unsigned int tnc_port_writes;
static void reg_write_aux(struct drm_device *dev, u32 where, u32 value)
{
    if (model_tnc && where == SDVOB) {
        tnc_port = value;
        tnc_port_writes++;
        return;
    }
    reg_write(dev, where, value);
}
#define REG_WRITE_AUX(where, value) reg_write_aux(dev, (where), (value))
#define BUILD_BUG_ON(condition) _Static_assert(!(condition), #condition)
#define DRM_DEBUG(...) ((void)0)
#define DRM_DEBUG_KMS(...) ((void)0)
#define DRM_INFO(...) ((void)0)
struct psb_intel_sdvo;
static u8 sdvo_last_cmd, sdvo_rate;
static u16 sdvo_input_clock;
static unsigned int sdvo_commands;
/* The receiver's power: the display's half and the encoder's; stuck, it ignores what it is told. */
static u8 sdvo_power = 0x11;
static bool sdvo_power_stuck;
#define I2C_LOCK_SEGMENT 2
static bool sdvo_bus_held; /* from a command to the end of its answer */
static void i2c_lock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    (void)adapter;
    if (flags != I2C_LOCK_SEGMENT || sdvo_bus_held)
        fail("the SDVO bus is locked twice");
    sdvo_bus_held = true;
}
static void i2c_unlock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    (void)adapter;
    if (flags != I2C_LOCK_SEGMENT || !sdvo_bus_held)
        fail("the SDVO bus is not locked");
    sdvo_bus_held = false;
}
static bool sdvo_refuse; /* the device does not take the next commands (I2C failure) */
static bool psb_intel_sdvo_write_cmd(struct psb_intel_sdvo *psb_intel_sdvo, u8 cmd,
                                     const void *args, int args_len)
{
    const u8 *bytes = args;
    int i;
    if (!sdvo_bus_held)
        fail("an SDVO command without the bus");
    flush_palette();
    printf("sdvo cmd 0x%02x", cmd);
    for (i = 0; i < args_len; i++)
        printf(" %02x", bytes[i]);
    puts(sdvo_refuse ? " refused" : "");
    sdvo_last_cmd = cmd;
    sdvo_commands++;
    if (sdvo_refuse)
        return false;
    if (cmd == SDVO_CMD_SET_CLOCK_RATE_MULT)
        sdvo_rate = bytes[0];
    if (cmd == SDVO_CMD_SET_DISPLAY_POWER_STATE && !sdvo_power_stuck)
        sdvo_power = (u8)((sdvo_power & 0x0f) | bytes[0] << 4);
    if (cmd == SDVO_CMD_SET_ENCODER_POWER_STATE && !sdvo_power_stuck)
        sdvo_power = (u8)((sdvo_power & 0xf0) | bytes[0]);
    if (cmd == SDVO_CMD_SET_INPUT_TIMINGS_PART1)
        sdvo_input_clock = (u16)(bytes[0] | bytes[1] << 8);
    return true;
}
static bool psb_intel_sdvo_read_response(struct psb_intel_sdvo *psb_intel_sdvo, void *response,
                                         int response_len)
{
    if (!sdvo_bus_held)
        fail("an SDVO answer without the bus");
    if (response)
        memset(response, 0, (size_t)response_len);
    if (response && sdvo_last_cmd == SDVO_CMD_GET_TRAINED_INPUTS)
        *(u8 *)response = 1;
    if (response && sdvo_last_cmd == SDVO_CMD_GET_POWER_STATE)
        *(u8 *)response = sdvo_power;
    return true;
}
/* The property body's SDVO connector: a fixture connector's (sdvo_property_checks), which
 * carries its gma part inline instead of being embedded in it. */
#include "psb_intel_sdvo-c-defines.current.inc"
struct psb_intel_sdvo_connector;
static struct psb_intel_sdvo_connector *
to_psb_intel_sdvo_connector(struct drm_connector *connector);
#include "psb_intel_sdvo-c.current.inc"
struct sdvo_connector_model {
    struct drm_connector connector;
    struct psb_intel_sdvo_connector sdvo;
};
static struct psb_intel_sdvo_connector *to_psb_intel_sdvo_connector(struct drm_connector *connector)
{
    return &container_of(connector, struct sdvo_connector_model, connector)->sdvo;
}
#if LINUX_SERIES >= 606
struct drm_client_dev {
    struct drm_device *dev;
};
#include "fbdev-c.current.inc"
#else
#include "psb_drv-c.current.inc"
#endif
static void last_close(struct drm_device *dev)
{
#if LINUX_SERIES >= 606
    struct drm_client_dev client = {.dev = dev};
    if (psb_fbdev_client_restore(&client
#if LINUX_SERIES >= 612
                                 ,
                                 false
#endif
                                 ))
        fail("the last close's restore");
#else
    psb_lastclose(dev);
#endif
}

/* gma500's PIPExSTAT helpers and pipe event handler (psb_irq.c), on the
 * register model. */
#define PSB_RVDC32(offset) reg_read(&dev_priv->dev, (offset))
#define PSB_WVDC32(value, offset) reg_write(&dev_priv->dev, (offset), (value))
#define spin_lock(lock) ((void)++*(lock))
#define spin_unlock(lock) ((void)--*(lock))
#define BUG()                                                                                      \
    do {                                                                                           \
        fail("BUG()");                                                                             \
        exit(2);                                                                                   \
    } while (0)
static void drm_handle_vblank(struct drm_device *dev, unsigned int pipe)
{
    /* DRM's timestamp query takes it (psb_intel_crtc_get_scanout_position). */
    if (to_drm_psb_private(dev)->irqmask_lock)
        fail("a vblank handled under irqmask_lock");
    event("drm_handle_vblank", (long)pipe);
}
#include "poulsback_irq-h.current.inc"
#include "psb_irq-c.current.inc"

/* --- The device ----------------------------------------------------------- */

/* psb_device.c's psb_chip_ops: the panel on pipe B; the cursor is copied into
 * its own memory. */
static const struct psb_ops chip_ops = {.lvds_mask = 1 << 1,
                                        .cursor_needs_phys = 1,
                                        .update_wm = poulsback_display_psb_fifo,
                                        PSB_CHIP_DATA};
/* Oak Trail's CRTC functions below run gma_crtc_dpms, so they take its FIFO step too. */
#define OAKTRAIL_MODEL_OPS .update_wm = poulsback_display_psb_fifo, OAKTRAIL_CHIP_DATA
static struct drm_psb_private owner;
static struct gma_crtc crtcs[2];
static struct drm_plane planes[2], cursors[2];
static u8 vram[0x10000];
static struct page cursor_pages[4];
static struct page *cursor_page_list[4] = {&cursor_pages[0], &cursor_pages[1], &cursor_pages[2],
                                           &cursor_pages[3]};
/* Model offsets: the cursor memory's stolen base and offset, a client's cursor BO in the GTT. */
#define MODEL_STOLEN_BASE 0x7f000000U
static struct psb_gem_object cursor_memory = {.base = {.size = 4 * PAGE_SIZE}, .offset = 0x8000U};
/* psb_intel_cursor_init's stolen allocations for the typed cursor scenarios,
 * each CRTC its own: pipe A's at 0x0 and pipe B's at 0x4000, the console's
 * stolen backing after them (Oak Trail's layout; the legacy scenarios keep
 * the one shared cursor_memory above). The next allocation takes
 * cursor_memories[cursor_creates], or fails with cursor_create_error. */
static struct psb_gem_object cursor_memories[2];
static unsigned int cursor_creates;
static int cursor_create_error;
static struct psb_gem_object *psb_gem_create(struct drm_device *dev, u64 size, const char *name,
                                             bool stolen, u32 align)
{
    struct psb_gem_object *pobj = &cursor_memories[cursor_creates % 2];
    (void)dev;
    if (size != 4 * PAGE_SIZE || strcmp(name, "cursor") || !stolen || align != PAGE_SIZE)
        fail("a cursor memory allocation that is not 4 stolen pages");
    if (cursor_create_error)
        return ERR_PTR(cursor_create_error);
    *pobj = (struct psb_gem_object){.base = {.size = (size_t)size},
                                    .offset = (cursor_creates % 2) * 4 * PAGE_SIZE,
                                    .stolen = true};
    return pobj;
}
static struct psb_gem_object cursor_bo = {
    .base = {.size = 4 * PAGE_SIZE}, .offset = 0x00400000U, .pages = cursor_page_list};
/* The framebuffers drm_mode_cursor_universal makes of the client's handle. */
static struct drm_framebuffer cursor_fb = {
    .width = 64, .height = 64, .pitches = {256}, .obj = {&cursor_bo.base}};
static struct drm_framebuffer cursor_fb_32 = {.width = 32, .height = 32, .obj = {&cursor_bo.base}};

/* The SDVO encoder of the commit scenarios, a stand-in that records its DPMS
 * (sdvo_checks runs the encoder's own bodies). DPMS on needs the connector that
 * the encoder drives. */
static struct drm_connector vga_connector;
static void sdvo_dpms(struct drm_encoder *encoder, int mode)
{
    if (mode == DRM_MODE_DPMS_ON && vga_connector.encoder != encoder)
        fail("the SDVO encoder's DPMS on without its connector");
    event("sdvo-dpms", mode);
}
static const struct drm_encoder_helper_funcs sdvo_funcs = {.dpms = sdvo_dpms};
static struct gma_encoder lvds = {.type = INTEL_OUTPUT_LVDS};
static struct gma_encoder vga_encoder = {.type = INTEL_OUTPUT_SDVO};
static u32 drm_encoder_mask(const struct drm_encoder *encoder)
{
    return encoder == &lvds.base ? 1U << 0 : 1U << 1;
}
static struct drm_connector lvds_connector = {
    .name = "LVDS-1", .gma = {psb_intel_lvds_apply}, .attached = &lvds};
static struct drm_connector vga_connector = {
    .name = "VGA-1", .gma = {psb_intel_sdvo_set_property}, .attached = &vga_encoder};
/* Poulsbo's scaling mode (psb_setup_outputs), on the panel connector from
 * psb_intel_lvds_init with Full: the store a scaling commit applies to. */
static struct drm_property psb_scaling = {.name = "scaling mode"};
static struct drm_object_properties psb_lvds_props;

static const struct drm_format_info xrgb8888 = {24, {4}, DRM_FORMAT_XRGB8888, 1};
static const struct drm_format_info argb8888 = {32, {4}, DRM_FORMAT_ARGB8888, 1};
static const struct drm_format_info rgb565 = {16, {2}, DRM_FORMAT_RGB565, 1};
/* A framebuffer and its BO; a typed one's SCANOUT pages and display image
 * (poulsback_framebuffer.c's struct poulsback_framebuffer). */
struct buffer {
    struct psb_gem_object object;
    struct drm_framebuffer fb;
    struct poulsback_display_image image;
    struct page **pages;
    u32 count, display_pins;
};

static void buffer_init(struct buffer *b, const struct drm_format_info *format, u32 width,
                        u32 height, u32 offset, bool typed)
{
    memset(b, 0, sizeof(*b));
    b->object.offset = offset;
    b->object.base.dev = &owner.dev;
    b->fb.dev = &owner.dev;
    b->fb.format = format;
    b->fb.width = width;
    b->fb.height = height;
    /* framebuffer.c psbfb_probe's console pitch: ALIGN(width * cpp, 64). */
    b->fb.pitches[0] = (width * format->cpp[0] + 63) & ~63U;
    b->object.base.size = (size_t)b->fb.pitches[0] * height;
    b->fb.obj[0] = &b->object.base;
    b->fb.typed = typed;
    b->fb.funcs = typed ? &typed_fb_funcs : &psb_fb_funcs;
}

/* X's front: a SCANOUT BO of the visible mode at the DDX's 128-byte pitch
 * (poulsback_drv.c, POULSBACK_2D_STRIDE_ALIGN), whole pages. Page i of image k
 * is at pfn MODEL_BO_PFN + 2 i + k: the two images interleave, so a word
 * that skipped, repeated or swapped a page shows in the GTT runs. */
#define MODEL_BO_PFN 0x20000UL
static void typed_init(struct buffer *b, const struct drm_format_info *format, u32 width,
                       u32 height, unsigned long k)
{
    struct page *pages;
    u32 i;
    buffer_init(b, format, width, height, 0, true);
    b->fb.pitches[0] =
        (width * 4 + POULSBACK_2D_STRIDE_ALIGN - 1) & ~(POULSBACK_2D_STRIDE_ALIGN - 1);
    b->object.base.size =
        ((size_t)b->fb.pitches[0] * height + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    b->count = (u32)(b->object.base.size / PAGE_SIZE);
    b->pages = calloc(b->count, sizeof(*b->pages));
    pages = calloc(b->count, sizeof(*pages));
    if (!b->pages || !pages) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    for (i = 0; i < b->count; i++) {
        pages[i].pfn = MODEL_BO_PFN + 2 * i + k;
        b->pages[i] = &pages[i];
    }
}
static void typed_free(struct buffer *b)
{
    if (b->display_pins || b->fb.refcount)
        fail("a typed buffer freed pinned or referenced");
    free(b->pages[0]);
    free(b->pages);
}

static struct poulsback_display_image *poulsback_framebuffer_image(struct drm_framebuffer *fb)
{
    return poulsback_framebuffer_is_object(fb) ? &container_of(fb, struct buffer, fb)->image : NULL;
}
/* Packed rows of width * 4 bytes from the typed buffer's pages, one page
 * segment at a time (poulsback_bo_read): one line per copy. */
static int poulsback_framebuffer_cursor_copy(struct drm_framebuffer *fb, void *dst)
{
    struct buffer *b = container_of(fb, struct buffer, fb);
    const size_t row = (size_t)fb->width * 4;
    u32 y;
    if (!poulsback_framebuffer_is_object(fb))
        return -EINVAL;
    for (y = 0; y < fb->height; y++) {
        size_t offset = (size_t)y * fb->pitches[0], done = 0;
        while (done < row) {
            size_t at = offset + done, chunk = PAGE_SIZE - at % PAGE_SIZE;
            if (chunk > row - done)
                chunk = row - done;
            if (at / PAGE_SIZE >= b->count)
                return -EINVAL;
            memcpy((u8 *)dst + y * row + done, b->pages[at / PAGE_SIZE]->bytes + at % PAGE_SIZE,
                   chunk);
            done += chunk;
        }
    }
    event("typed-cursor-copy", (long)(row * fb->height));
    return 0;
}
/* A scenario's step at the scanout copy's first read (the frame count moving under it). */
static void (*scanout_copying)(void);
static void scanout_copy_step(void)
{
    void (*step)(void) = scanout_copying;
    unsigned int pipe;
    if (modeset_all_held)
        fail("a scanout copy under the modeset locks");
    for (pipe = 0; pipe < 2; pipe++)
        if (owner.poulsback_display_owners[pipe] &&
            owner.poulsback_display_owners[pipe]->window.lock.held)
            fail("a scanout copy under an owner's window lock");
    scanout_copying = NULL;
    if (step)
        step();
}
/* poulsback_bo_read: a typed buffer's bytes from its pages, one page segment at a time. */
static int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len)
{
    struct buffer *b = container_of(obj, struct buffer, object.base);
    u8 *out = dst;
    scanout_copy_step();
    if (!b->fb.typed || offset > obj->size || len > obj->size - offset)
        return -EINVAL;
    while (len) {
        size_t chunk = PAGE_SIZE - offset % PAGE_SIZE;
        if (chunk > len)
            chunk = len;
        if (offset / PAGE_SIZE >= b->count)
            return -EINVAL;
        memcpy(out, b->pages[offset / PAGE_SIZE]->bytes + offset % PAGE_SIZE, chunk);
        out += chunk;
        offset += chunk;
        len -= chunk;
    }
    return 0;
}
/* Stolen memory through gma500's mapping (vram_addr): inside the model only. */
static void memcpy_fromio(void *dst, const void *src, size_t len)
{
    scanout_copy_step();
    if (!stolen_model || (uintptr_t)src < (uintptr_t)stolen_model ||
        (uintptr_t)src + len > (uintptr_t)stolen_model + stolen_model_bytes) {
        fail("a stolen read outside the model");
        return;
    }
    memcpy(dst, src, len);
}
/* poulsback_bo.h's display pin: the BO's pages, recorded by its first page. */
static int poulsback_bo_display_pin(struct drm_gem_object *obj, struct page ***pages, u32 *count)
{
    struct buffer *b = container_of(obj, struct buffer, object.base);
    *pages = b->pages;
    *count = b->count;
    b->display_pins++;
    event_hex("bo-pin", (unsigned long)page_to_phys(b->pages[0]));
    return 0;
}
static void poulsback_bo_display_unpin(struct drm_gem_object *obj)
{
    struct buffer *b = container_of(obj, struct buffer, object.base);
    if (!b->display_pins--)
        fail("a BO display unpin without its pin");
    event_hex("bo-unpin", (unsigned long)page_to_phys(b->pages[0]));
}

struct panel {
    const char *name;
    struct drm_display_mode mode;
    u32 blc_pwm_ctl;
};
static const struct panel panels[] = {
    {"dell",
     {.clock = 70100,
      .hdisplay = 1280,
      .hsync_start = 1328,
      .hsync_end = 1360,
      .htotal = 1419,
      .vdisplay = 800,
      .vsync_start = 803,
      .vsync_end = 809,
      .vtotal = 823},
     0x7a120000U},
    {"loox",
     {.clock = 71100,
      .hdisplay = 1280,
      .hsync_start = 1328,
      .hsync_end = 1360,
      .htotal = 1463,
      .vdisplay = 800,
      .vsync_start = 803,
      .vsync_end = 809,
      .vtotal = 810},
     0x7a127a12U},
};
static struct drm_display_mode panel_mode;

/* User modes: only their visible size reaches the LVDS path. */
static struct drm_display_mode user_mode(int width, int height)
{
    struct drm_display_mode m = {.clock = 60 * (width + 160) * (height + 30) / 1000,
                                 .hdisplay = width,
                                 .hsync_start = width + 48,
                                 .hsync_end = width + 80,
                                 .htotal = width + 160,
                                 .vdisplay = height,
                                 .vsync_start = height + 3,
                                 .vsync_end = height + 9,
                                 .vtotal = height + 30};
    drm_mode_set_crtcinfo(&m, CRTC_INTERLACE_HALVE_V);
    return m;
}

static struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                                   const struct drm_display_mode *mode)
{
    struct drm_display_mode *m;
    (void)dev;
    m = malloc(sizeof(*m));
    if (!m)
        return NULL;
    *m = *mode;
    INIT_LIST_HEAD(&m->head);
    return m;
}

static struct drm_display_mode *drm_cvt_mode(struct drm_device *dev, int hdisplay, int vdisplay,
                                             int vrefresh, bool reduced, bool interlaced,
                                             bool margins)
{
    struct drm_display_mode m = user_mode(hdisplay, vdisplay);
    (void)vrefresh;
    (void)reduced;
    (void)interlaced;
    (void)margins;
    return drm_mode_duplicate(dev, &m);
}

static void drm_mode_probed_add(struct drm_connector *connector, struct drm_display_mode *mode)
{
    list_add_tail(&mode->head, &connector->probed_modes);
}

static int psb_intel_ddc_get_modes(struct drm_connector *connector, void *adapter)
{
    struct drm_display_mode *m;
    if (!adapter)
        return 0;
    m = drm_mode_duplicate(connector->dev, &panel_mode);
    if (!m)
        return 0;
    drm_mode_probed_add(connector, m);
    return 1;
}

static int drm_add_modes_noedid(struct drm_connector *connector, int max_width, int max_height)
{
    /* Subset of Linux drm_dmt_modes (<= 61 Hz) covering non-4:3 and interlaced modes. */
    static const struct {
        int width, height;
        unsigned int flags;
    } std[] = {
        {640, 480, 0},   {800, 600, 0},   {848, 480, 0},  {1024, 768, DRM_MODE_FLAG_INTERLACE},
        {1024, 768, 0},  {1280, 720, 0},  {1280, 768, 0}, {1280, 800, 0},
        {1400, 1050, 0}, {1600, 1200, 0},
    };
    int count = 0;
    unsigned int i;
    for (i = 0; i < sizeof(std) / sizeof(std[0]); i++) {
        if (std[i].width <= max_width && std[i].height <= max_height) {
            struct drm_display_mode m = user_mode(std[i].width, std[i].height);
            struct drm_display_mode *dup;
            m.flags = std[i].flags;
            dup = drm_mode_duplicate(connector->dev, &m);
            if (dup) {
                drm_mode_probed_add(connector, dup);
                count++;
            }
        }
    }
    return count;
}

/* The GTT as firmware and psb_gtt_init leave it (HW-FW-006): with 8 MiB
 * stolen at the model's stolen base B under the 256 MiB aperture, the table
 * (256 KiB) is at G = B + 8 MiB - 256 KiB, PGETBL_CTL = G | 1, and gma500's
 * stolen size is G - B - 4096 (gem.c psb_gem_mm_init). The scratch page is
 * psb_driver_load's alloc_page. */
#define MODEL_APERTURE_BASE 0xd0000000U
#define MODEL_STOLEN_BYTES 0x00800000U
static struct resource gtt_aperture;
static struct page scratch_page_model = {.pfn = 0x10000UL};

/* The legacy gamma size and GAMMA_LUT_SIZE that psb_intel_crtc_init declares. */
static __attribute__((unused)) void drm_mode_crtc_set_gamma_size(struct drm_crtc *crtc, int size)
{
    crtc->gamma_size = (u32)size;
}
static __attribute__((unused)) void drm_crtc_enable_color_mgmt(struct drm_crtc *crtc,
                                                               unsigned int degamma, bool ctm,
                                                               unsigned int gamma)
{
    if (degamma || ctm)
        fail("a CRTC declares a DEGAMMA_LUT or CTM that nothing programs");
    crtc->gamma_lut_size = gamma;
}
static void crtc_gamma_init(struct gma_crtc *gma_crtc)
{
#include "crtc-gamma-init.current.inc"
}

static void reset_device(const struct panel *panel)
{
    unsigned int p;
    u32 table = MODEL_STOLEN_BASE + MODEL_STOLEN_BYTES - MODEL_APERTURE_PAGES * 4;
    model_mrst = false;
    memset(reg_model, 0, sizeof(reg_model));
    *slot(BLC_PWM_CTL) = panel->blc_pwm_ctl;
    memset(&owner, 0, sizeof(owner));
    owner.regmap = psb_regmap;
    owner.ops = &chip_ops;
    owner.vram_addr = vram;
    owner.stolen_base = MODEL_STOLEN_BASE;
    stolen_model = vram;
    stolen_model_bytes = sizeof(vram);
    owner.vdc_reg = (u8 *)reg_model;
    memset(gtt_table, 0, sizeof(gtt_table));
    owner.gtt_map = gtt_table;
    gtt_aperture =
        (struct resource){.start = MODEL_APERTURE_BASE,
                          .end = MODEL_APERTURE_BASE + MODEL_APERTURE_PAGES * PAGE_SIZE - 1,
                          .name = "gtt"};
    owner.gtt_mem = &gtt_aperture;
    owner.pge_ctl = table | _PSB_PGETBL_ENABLED;
    owner.gtt.gtt_phys_start = table;
    *slot(PSB_PGETBL_CTL) = owner.pge_ctl | _PSB_PGETBL_ENABLED;
    owner.gtt.stolen_size = table - MODEL_STOLEN_BASE - PAGE_SIZE;
    owner.scratch_page = &scratch_page_model;
    memset(vblanks, 0, sizeof(vblanks));
    panel_mode = panel->mode;
    drm_mode_set_crtcinfo(&panel_mode, CRTC_INTERLACE_HALVE_V);
    owner.mode_dev.panel_fixed_mode = &panel_mode;
    owner.dev.mode_config.encoder_list.next = &owner.dev.mode_config.encoder_list;
    owner.dev.mode_config.encoder_list.prev = &owner.dev.mode_config.encoder_list;
    /* psb_output_init registers the LVDS encoder, then SDVO B. */
    lvds.base =
        (struct drm_encoder){&owner.dev, NULL, &psb_intel_lvds_helper_funcs, {NULL, NULL}, 1U << 1};
    vga_encoder.base = (struct drm_encoder){&owner.dev, NULL, &sdvo_funcs, {NULL, NULL}, 1U << 0};
    owner.dev.mode_config.encoder_list.next = &lvds.base.head;
    lvds.base.head =
        (struct list_head){&vga_encoder.base.head, &owner.dev.mode_config.encoder_list};
    vga_encoder.base.head =
        (struct list_head){&owner.dev.mode_config.encoder_list, &lvds.base.head};
    owner.dev.mode_config.encoder_list.prev = &vga_encoder.base.head;
    lvds_connector.encoder = vga_connector.encoder = NULL;
    lvds_connector.dpms = vga_connector.dpms = DRM_MODE_DPMS_ON;
    lvds_connector.ddc = NULL;
    INIT_LIST_HEAD(&lvds_connector.probed_modes);
    connectors[0] = &lvds_connector;
    connectors[1] = &vga_connector;
    /* drm_mode_config_reset: every state off and empty. */
    lvds_connector.state = vga_connector.state = NULL;
    gma_connector_reset(&lvds_connector);
    gma_connector_reset(&vga_connector);
    owner.dev.mode_config.scaling_mode_property = &psb_scaling;
    psb_lvds_props = (struct drm_object_properties){1, {&psb_scaling}, {DRM_MODE_SCALE_FULLSCREEN}};
    lvds_connector.base.properties = &psb_lvds_props;
    for (p = 0; p < 2; p++) {
        struct gma_crtc *c = &crtcs[p];
        memset(c, 0, sizeof(*c));
        planes[p] = (struct drm_plane){
            &owner.dev, DRM_PLANE_TYPE_PRIMARY, calloc(1, sizeof(*planes[p].state)), {{NULL}}};
        cursors[p] = (struct drm_plane){
            &owner.dev, DRM_PLANE_TYPE_CURSOR, calloc(1, sizeof(*cursors[p].state)), {{NULL}}};
        c->base.state = calloc(1, sizeof(*c->base.state));
        if (!planes[p].state || !cursors[p].state || !c->base.state || !lvds_connector.state ||
            !vga_connector.state) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        c->base.base.id = 31 + 2 * p;
        c->panel_dpms = DRM_MODE_DPMS_OFF;
        c->pipe = c->plane = (int)p;
        owner.plane_to_crtc_mapping[p] = owner.pipe_to_crtc_mapping[p] = &c->base;
        c->clock_funcs = &psb_clock_funcs;
        c->base.dev = &owner.dev;
        c->base.primary = &planes[p];
        c->base.cursor = &cursors[p];
        c->base.helper_private = &psb_intel_helper_funcs;
        crtc_gamma_init(c);
        /* psb_intel_display.c:474-475 */
        c->cursor_pobj = &cursor_memory;
        c->cursor_addr = MODEL_STOLEN_BASE + cursor_memory.offset;
    }
}

/* --- The core's legacy entries as atomic states, restated (see the header) - */

static struct drm_crtc *crtc_at(unsigned int index)
{
    return index < 2 ? &crtcs[index].base : NULL;
}
static void *copy(const void *from, size_t size)
{
    void *to = malloc(size);
    if (!to) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    memcpy(to, from, size);
    return to;
}
static void add_crtc(struct drm_atomic_state *s, unsigned int pipe)
{
    struct drm_crtc *crtc = &crtcs[pipe].base;
    struct drm_crtc_state *n;
    if (s->crtcs[pipe].ptr)
        return;
    n = copy(crtc->state, sizeof(*n));
    n->mode_changed = n->active_changed = n->connectors_changed = n->color_mgmt_changed = false;
    n->event = NULL;
    s->crtcs[pipe].ptr = crtc;
    s->crtcs[pipe].old_state = crtc->state;
    s->crtcs[pipe].new_state = n;
}
static void add_plane(struct drm_atomic_state *s, unsigned int pipe)
{
    struct drm_plane *plane = &planes[pipe];
    s->planes[pipe].ptr = plane;
    s->planes[pipe].old_state = plane->state;
    s->planes[pipe].new_state = copy(plane->state, sizeof(*plane->state));
}
static void add_connector(struct drm_atomic_state *s, unsigned int index)
{
    struct drm_connector *connector = connectors[index];
    if (s->connectors[index].ptr)
        return;
    s->connectors[index].ptr = connector;
    s->connectors[index].old_state = connector->state;
    s->connectors[index].new_state = gma_connector_duplicate_state(connector);
    if (!s->connectors[index].new_state) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
}
/* drm_atomic_commit: the driver's check, then its commit; the states that
 * lose are dropped, and every event the commit used must have been sent or
 * armed for a vblank.
 * TEST_ONLY (drm_mode_atomic_ioctl, drm_atomic_uapi.c:1434 in linux
 * 6.1) is the check alone; nonblock is
 * drm_atomic_nonblocking_commit's. */
static int commit_flags(struct drm_atomic_state *s, bool test_only, bool nonblock)
{
    unsigned int i;
    struct ww_acquire_ctx commit_ctx = {0};
    void *crtc_saved[2] = {NULL, NULL}, *plane_saved[4] = {NULL, NULL, NULL, NULL};
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr) {
            crtc_saved[i] = s->crtcs[i].ptr->mutex.mutex.ctx;
            if (!crtc_saved[i])
                s->crtcs[i].ptr->mutex.mutex.ctx = &commit_ctx;
        }
    for (i = 0; i < 4; i++)
        if (s->planes[i].ptr) {
            plane_saved[i] = s->planes[i].ptr->mutex.mutex.ctx;
            if (!plane_saved[i])
                s->planes[i].ptr->mutex.mutex.ctx = &commit_ctx;
        }
    int ret = psb_intel_atomic_check(&owner.dev, s);
    bool swapped;
    if (!ret && !test_only)
        ret = psb_intel_atomic_commit(&owner.dev, s, nonblock);
    for (i = 0; i < 2; i++)
        if (s->crtcs[i].ptr)
            s->crtcs[i].ptr->mutex.mutex.ctx = crtc_saved[i];
    for (i = 0; i < 4; i++)
        if (s->planes[i].ptr)
            s->planes[i].ptr->mutex.mutex.ctx = plane_saved[i];
    /* An async update writes the plane's state in place: nothing swapped. */
    swapped = !ret && !test_only && !s->async_update;
    for (i = 0; i < 4; i++) {
        if (i < 2 && s->crtcs[i].ptr) {
            if (swapped && s->crtcs[i].new_state->event)
                fail("an event not sent");
            free(swapped ? s->crtcs[i].old_state : s->crtcs[i].new_state);
        }
        if (s->planes[i].ptr)
            free(swapped ? s->planes[i].old_state : s->planes[i].new_state);
        if (i < 2 && s->connectors[i].ptr)
            gma_connector_destroy_state(s->connectors[i].ptr, swapped ? s->connectors[i].old_state
                                                                      : s->connectors[i].new_state);
    }
    for (i = 0; i < 2; i++) {
        if (swapped && used_events[i] && !used_events[i]->sent &&
            vblanks[i].armed != used_events[i])
            fail("a commit's event was neither sent nor armed");
        used_events[i] = NULL;
    }
    return ret;
}
static int commit(struct drm_atomic_state *s)
{
    return commit_flags(s, false, false);
}
/* The cursor's atomic state (drm_atomic_helper_update_plane, :3100-3134, or for
 * none drm_atomic_helper_disable_plane's, with the old CRTC); legacy_cursor_update
 * either way. */
static int cursor_commit_rect(unsigned int pipe, struct drm_framebuffer *fb, int x, int y,
                              unsigned int w, unsigned int h, u32 src_x, u32 src_y, u32 src_w,
                              u32 src_h)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    struct drm_plane_state *ps;
    add_crtc(&s, pipe);
    s.planes[2 + pipe].ptr = &cursors[pipe];
    s.planes[2 + pipe].old_state = cursors[pipe].state;
    ps = s.planes[2 + pipe].new_state = copy(cursors[pipe].state, sizeof(*ps));
    *ps = (struct drm_plane_state){.fb = NULL};
    if (fb)
        *ps = (struct drm_plane_state){.fb = fb,
                                       .crtc = &crtcs[pipe].base,
                                       .crtc_x = x,
                                       .crtc_y = y,
                                       .crtc_w = w,
                                       .crtc_h = h,
                                       .src_x = src_x,
                                       .src_y = src_y,
                                       .src_w = src_w,
                                       .src_h = src_h};
    s.legacy_cursor_update = true;
    return commit(&s);
}
static int cursor_commit(unsigned int pipe, struct drm_framebuffer *fb, int x, int y)
{
    return fb ? cursor_commit_rect(pipe, fb, x, y, fb->width, fb->height, 0, 0, fb->width << 16,
                                   fb->height << 16)
              : cursor_commit_rect(pipe, NULL, x, y, 0, 0, 0, 0, 0, 0);
}

/* The helper the fast path refuses to: its line marks a move that built a state. */
static int drm_atomic_helper_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
                                          struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                          unsigned int crtc_w, unsigned int crtc_h, u32 src_x,
                                          u32 src_y, u32 src_w, u32 src_h,
                                          struct drm_modeset_acquire_ctx *ctx)
{
    (void)plane, (void)ctx;
    event("atomic-state", 0);
    return cursor_commit_rect((unsigned int)to_gma_crtc(crtc)->pipe, fb, crtc_x, crtc_y, crtc_w,
                              crtc_h, src_x, src_y, src_w, src_h);
}

/* drm_mode_cursor_universal with __setplane_atomic (drm_plane.c:1014-1099,
 * 898-925): an image (the handle's framebuffer, or for a move the plane's own)
 * goes to the cursor plane's update_plane under the crtc and plane locks the
 * request's context holds; none is drm_atomic_helper_disable_plane's state. */
static struct drm_modeset_acquire_ctx cursor_ctx, other_ctx;
/* A commit whose hw_done has not come yet, or has. */
static struct drm_crtc_commit pending;
/* update_plane with the plane's lock in the request's context and the CRTC's
 * in it or, with OTHER, in another one. */
static int cursor_update(unsigned int pipe, struct drm_framebuffer *fb, int x, int y,
                         unsigned int w, unsigned int h, u32 src_x, u32 src_y, bool other)
{
    struct drm_modeset_lock *plane_lock = &cursors[pipe].mutex,
                            *crtc_lock = &crtcs[pipe].base.mutex;
    int ret;
    plane_lock->mutex.ctx = &cursor_ctx.ww_ctx;
    crtc_lock->mutex.ctx = other ? &other_ctx.ww_ctx : &cursor_ctx.ww_ctx;
    ret = psb_intel_cursor_update_plane(&cursors[pipe], &crtcs[pipe].base, fb, x, y, w, h, src_x,
                                        src_y, fb->width << 16, fb->height << 16, &cursor_ctx);
    plane_lock->mutex.ctx = crtc_lock->mutex.ctx = NULL;
    return ret;
}
static int cursor_ioctl(unsigned int pipe, struct drm_framebuffer *fb, int x, int y)
{
    return fb ? cursor_update(pipe, fb, x, y, fb->width, fb->height, 0, 0, false)
              : cursor_commit(pipe, NULL, x, y);
}
/* A gma500 BO's cursor is copied packed from its first byte, so the
 * legacy cursor plane refuses a padded pitch or a nonzero plane offset, which
 * ADDFB2 accepts, before any pin or cursor register write; the shown image
 * stays. A packed one at offset 0 still shows (cursor_fb, above). */
static void cursor_legacy_layout(void)
{
    static struct psb_gem_object big = {
        .base = {.size = 8 * PAGE_SIZE}, .offset = 0x00500000U, .pages = cursor_page_list};
    struct drm_framebuffer padded = {
        .width = 64, .height = 64, .pitches = {512}, .obj = {&big.base}};
    struct drm_framebuffer offset = {
        .width = 64, .height = 64, .pitches = {256}, .offsets = {256}, .obj = {&big.base}};
    const u32 cntr = *slot(CURBCNTR), base = *slot(CURBBASE), pos = *slot(CURBPOS);
    struct drm_framebuffer *shown = cursors[1].state->fb;
    const int pins = pin_calls, unpins = unpin_calls;
    if (cursor_ioctl(1, &padded, 3, 4) != -EINVAL || cursor_ioctl(1, &offset, 3, 4) != -EINVAL)
        fail("a padded or offset legacy cursor was admitted");
    if (pin_calls != pins || unpin_calls != unpins || cursors[1].state->fb != shown ||
        *slot(CURBCNTR) != cntr || *slot(CURBBASE) != base || *slot(CURBPOS) != pos)
        fail("a refused legacy cursor pinned, unpinned or changed the shown cursor");
}

/* drm_atomic_helper_set_config (drm_atomic_helper.c:3196-3221 and
 * __drm_atomic_helper_set_config, drm_atomic.c:1578-1650) for the panel's connector on a
 * pipe: the CRTC, its primary plane and the connectors on either CRTC; a pipe
 * the connector leaves goes off. No mode: the CRTC and its plane off. */
/* The plane's rotation in set_config's commits (Oak Trail's pipe A turns 180). */
static unsigned int next_rotation;
static bool set_config_test_only; /* TEST_ONLY of set_config's commit */
/* The plane's IN_FENCE_FD in set_config's commit. */
static struct dma_fence *set_config_fence;
/* A cursor image the next set_config shows on its pipe at (8, 8), in the same commit. */
static struct drm_framebuffer *set_config_cursor;
static int set_config_active(int pipe, struct buffer *front, const struct drm_display_mode *mode,
                             int x, int y, bool active, const char *name)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    struct drm_crtc *crtc = &crtcs[pipe].base, *left = lvds_connector.state->crtc;
    struct drm_crtc_state *cs;
    struct drm_plane_state *ps;
    unsigned int c;
    int ret;
    add_crtc(&s, (unsigned int)pipe);
    add_plane(&s, (unsigned int)pipe);
    for (c = 0; c < 2; c++)
        if (connectors[c]->state->crtc == crtc || connectors[c] == &lvds_connector)
            add_connector(&s, c);
    cs = s.crtcs[pipe].new_state;
    ps = s.planes[pipe].new_state;
    for (c = 0; c < 2; c++)
        if (s.connectors[c].ptr && s.connectors[c].new_state->crtc == crtc)
            s.connectors[c].new_state->crtc = NULL;
    if (!mode) {
        memset(&cs->mode, 0, sizeof(cs->mode));
        cs->enable = cs->active = false;
        *ps = (struct drm_plane_state){.fb = NULL};
    } else {
        cs->mode = *mode;
        cs->enable = true;
        cs->active = active;
        *ps = (struct drm_plane_state){.fb = &front->fb,
                                       .crtc = crtc,
                                       .src_x = (u32)x << 16,
                                       .src_y = (u32)y << 16,
                                       .rotation = next_rotation,
                                       .fence = set_config_fence};
        s.connectors[0].new_state->crtc = crtc;
        if (set_config_cursor) {
            struct drm_plane_state *cur;
            s.planes[2 + pipe].ptr = &cursors[pipe];
            s.planes[2 + pipe].old_state = cursors[pipe].state;
            cur = s.planes[2 + pipe].new_state = copy(cursors[pipe].state, sizeof(*cur));
            *cur = (struct drm_plane_state){.fb = set_config_cursor,
                                            .crtc = crtc,
                                            .crtc_x = 8,
                                            .crtc_y = 8,
                                            .crtc_w = set_config_cursor->width,
                                            .crtc_h = set_config_cursor->height,
                                            .src_w = set_config_cursor->width << 16,
                                            .src_h = set_config_cursor->height << 16};
        }
        if (left && left != crtc) {
            add_crtc(&s, (unsigned int)to_gma_crtc(left)->pipe);
            cs = s.crtcs[to_gma_crtc(left)->pipe].new_state;
            memset(&cs->mode, 0, sizeof(cs->mode));
            cs->enable = cs->active = false;
        }
    }
    s.allow_modeset = true;
    ret = commit_flags(&s, set_config_test_only, false);
    event(name, ret);
    return ret;
}

static int set_config(int pipe, struct buffer *front, const struct drm_display_mode *mode, int x,
                      int y)
{
    return set_config_active(pipe, front, mode, x, y, true, "set_config");
}

/* A second output: the VGA connector (SDVO B) on pipe A with front in the
 * panel's mode, beside whatever pipe B shows (set_config routes the panel). */
static int set_config_vga(struct buffer *front)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    int ret;
    add_crtc(&s, 0);
    add_plane(&s, 0);
    add_connector(&s, 1);
    s.crtcs[0].new_state->mode = panel_mode;
    s.crtcs[0].new_state->enable = s.crtcs[0].new_state->active = true;
    *s.planes[0].new_state = (struct drm_plane_state){.fb = &front->fb, .crtc = &crtcs[0].base};
    s.connectors[1].new_state->crtc = &crtcs[0].base;
    s.allow_modeset = true; /* drm_atomic_state_init */
    ret = commit(&s);
    event("set_config_vga", ret);
    return ret;
}

/* fbdev's blank and unblank: drm_client_modeset_dpms on an atomic driver is
 * drm_client_modeset_commit_atomic (drm_client_modeset.c:1009-1055), the
 * console's set_config with its plane and the CRTC's active forced to the
 * mode; connector->dpms is not written. */
static int fbdev_dpms(struct buffer *console, int mode)
{
    return set_config_active(1, console, &panel_mode, 0, 0, mode == DRM_MODE_DPMS_ON, "fbdev_dpms");
}

/* drm_atomic_helper_update_plane, as SETPLANE's __setplane_atomic calls it
 * for a primary plane: the plane on front at 0,0 with its CRTC's state
 * unchanged, a blocking commit. */
static int set_plane(unsigned int pipe, struct buffer *front)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    struct drm_plane_state *ps;
    int ret;
    add_crtc(&s, pipe);
    add_plane(&s, pipe);
    ps = s.planes[pipe].new_state;
    *ps = (struct drm_plane_state){.fb = &front->fb, .crtc = &crtcs[pipe].base};
    s.allow_modeset = true; /* drm_atomic_state_init */
    ret = commit(&s);
    event("set_plane", ret);
    return ret;
}

/* atomic_remove_fb (drm_framebuffer.c:953-1055) for a framebuffer on a pipe's
 * primary plane, as drm_fb_release's work runs it once the framebuffer's file
 * goes (X killed): the plane without a framebuffer or CRTC and the CRTC's state
 * as it is; -EINVAL tries again with the CRTC off (no mode, inactive, its
 * connectors off). Any other failure is the core's WARN (:1130). */
static int remove_fb(unsigned int pipe, struct buffer *fb)
{
    bool disable_crtcs = false;
    int ret;
    for (;;) {
        struct drm_atomic_state s = {.dev = &owner.dev};
        struct drm_crtc_state *cs;
        struct drm_plane_state *ps;
        unsigned int c;
        if (planes[pipe].state->fb != &fb->fb)
            return 0;
        add_crtc(&s, pipe);
        add_plane(&s, pipe);
        cs = s.crtcs[pipe].new_state;
        ps = s.planes[pipe].new_state;
        if (disable_crtcs) {
            for (c = 0; c < 2; c++)
                if (connectors[c]->state->crtc == &crtcs[pipe].base) {
                    add_connector(&s, c);
                    s.connectors[c].new_state->crtc = NULL;
                }
            memset(&cs->mode, 0, sizeof(cs->mode));
            cs->enable = cs->active = false;
        }
        ps->fb = NULL;
        ps->crtc = NULL;
        ret = commit(&s);
        event(disable_crtcs ? "remove_fb_crtc_off" : "remove_fb", ret);
        if (ret != -EINVAL || disable_crtcs)
            return ret;
        disable_crtcs = true;
    }
}

/* drm_atomic_connector_commit_dpms (drm_atomic_uapi.c:917-969) for the panel's
 * connector: every mode but on is off; its CRTC is active while any connector
 * on it is on. */
static void connector_dpms(int mode)
{
    struct drm_crtc *crtc = lvds_connector.state->crtc;
    struct drm_atomic_state s = {.dev = &owner.dev};
    int old = lvds_connector.dpms;
    bool active = false;
    unsigned int c, pipe;
    if (mode != DRM_MODE_DPMS_ON)
        mode = DRM_MODE_DPMS_OFF;
    if (lvds_connector.dpms == mode)
        return;
    lvds_connector.dpms = mode;
    if (!crtc)
        return;
    pipe = (unsigned int)to_gma_crtc(crtc)->pipe;
    for (c = 0; c < 2; c++)
        if (connectors[c]->state->crtc == crtc) {
            add_connector(&s, c);
            active |= connectors[c]->dpms == DRM_MODE_DPMS_ON;
        }
    add_crtc(&s, pipe);
    s.crtcs[pipe].new_state->active = active;
    s.allow_modeset = true; /* drm_atomic_state_init */
    if (commit(&s))
        lvds_connector.dpms = old;
}

/* drm_atomic_helper_page_flip with page_flip_common (drm_atomic_helper.c:
 * 3560-3640) for a primary plane: the CRTC with the flip's event, the plane on
 * fb, a nonblocking commit. The commit's reference keeps the state until the
 * flip's release puts it at the vblank (flip_put). */
static struct drm_pending_vblank_event flip_events[2];
/* A scenario's step in the gap: the flip swapped, its work not yet run. */
static void (*while_flip_queued)(void);
static int page_flip(struct drm_atomic_state *s, unsigned int pipe, struct buffer *next)
{
    int ret;
    unsigned int users = owner.poulsback_display_users;
    *s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(s, pipe);
    add_plane(s, pipe);
    flip_events[pipe] = (struct drm_pending_vblank_event){.sent = false};
    s->crtcs[pipe].new_state->event = &flip_events[pipe];
    s->planes[pipe].new_state->fb = &next->fb;
    s->planes[pipe].new_state->crtc = &crtcs[pipe].base;
    ret = s->crtcs[pipe].new_state->active ? psb_intel_atomic_check(&owner.dev, s) : -EINVAL;
    if (!ret)
        ret = psb_intel_atomic_commit(&owner.dev, s, true);
    if (defer_work && !ret) {
        if (owner.poulsback_display_users != users + 1 ||
            owner.poulsback_display_flips.pending[pipe].release)
            fail("a queued commit must hold display admission before arming its flip");
        if (while_flip_queued)
            while_flip_queued();
        run_deferred_work();
    }
    if (ret) {
        free(s->crtcs[pipe].new_state);
        free(s->planes[pipe].new_state);
        s->crtcs[pipe].ptr = NULL;
        s->planes[pipe].ptr = NULL;
    }
    event("page_flip", ret);
    return ret;
}
/* The state's last put (drm_atomic_state_default_clear): the replaced states go. */
static void flip_put(struct drm_atomic_state *s, unsigned int pipe)
{
    if (!s->crtcs[pipe].ptr)
        return;
    if (s->refs || !flip_events[pipe].sent)
        fail("a flip's state or event outlived its vblank");
    free(s->crtcs[pipe].old_state);
    free(s->planes[pipe].old_state);
    s->crtcs[pipe].ptr = NULL;
    s->planes[pipe].ptr = NULL;
}

/* The pipe's frame counter (HW-DISP-004): its 24 bits are PIPEBFRAMEHIGH's
 * low 16 and PIPEBFRAMEPIXEL's top byte; the pixel and line counters are 0. */
static u32 frames[2];
static void set_frame(unsigned int pipe, u32 frame)
{
    frames[pipe] = frame & 0xffffff;
    *slot(pipe ? PIPEBFRAMEHIGH : PIPEAFRAMEHIGH) = frames[pipe] >> 8;
    *slot(pipe ? PIPEBFRAMEPIXEL : PIPEAFRAMEPIXEL) = (frames[pipe] & 0xff) << PIPE_FRAME_LOW_SHIFT;
}
/* One vblank interrupt: the frame and DRM's count advance; drm_handle_vblank
 * (drm_vblank.c:1891-1960) sends the armed event that passed and puts its
 * vblank reference; gma500's handler then calls the typed path's hook. */
/* The hardware's vblank alone (its count), and its interrupt: DRM's events,
 * then gma500's hook. */
static void hw_vblank(unsigned int pipe)
{
    set_frame(pipe, frames[pipe] + 1);
    ++vblanks[pipe].count;
}
static void pipe_vblank_irq(unsigned int pipe)
{
    struct drm_pending_vblank_event *e = vblanks[pipe].armed;
    if (e && vblanks[pipe].count >= e->sequence) {
        vblanks[pipe].armed = NULL;
        drm_crtc_vblank_put(&crtcs[pipe].base);
        drm_crtc_send_vblank_event(&crtcs[pipe].base, e);
        event("flip-event", (long)e->sequence);
    }
    poulsback_display_psb_vblank(&owner.dev, pipe);
}
static void pipe_vblank(unsigned int pipe)
{
    hw_vblank(pipe);
    event("vblank", (long)vblanks[pipe].count);
    pipe_vblank_irq(pipe);
}

/* Every GTT word of b's slot: its page's address | 9 (HW-DISP-002), or the
 * scratch page's once retired. */
static void check_words(const struct buffer *b, u32 first, bool mapped)
{
    u32 i, scratch = (u32)page_to_phys(&scratch_page_model) | 9;
    for (i = 0; i < b->count; i++)
        if (gtt_table[first + i] != (mapped ? (u32)page_to_phys(b->pages[i]) | 9 : scratch))
            fail(mapped ? "an image's GTT word is not its page | 9"
                        : "a retired word is not scratch");
}

static void print_refs(const struct buffer *legacy, const struct buffer *front)
{
    flush_palette();
    printf("refs legacy %d front0 %d front1 %d vblank %d\n", legacy->fb.refcount,
           front[0].fb.refcount, front[1].fb.refcount, vblanks[1].refs);
}

/* --- Scenarios ------------------------------------------------------------ */

static void scenario(const struct panel *panel, const char *name)
{
    flush_palette();
    printf("# %s %s\n", panel->name, name);
}

static void run_panel(const struct panel *panel)
{
    static const int sizes[][2] = {{1024, 600}, {800, 600}, {640, 480}};
    struct buffer console, sized[3], tall, low, typed, other;
    struct drm_display_mode modes[3], oversize;
    unsigned int i;

    for (i = 0; i < 3; i++) {
        modes[i] = user_mode(sizes[i][0], sizes[i][1]);
        buffer_init(&sized[i], &xrgb8888, (u32)sizes[i][0], (u32)sizes[i][1], 0x01000000U * (i + 1),
                    false);
    }
    oversize = user_mode(1600, 1200);
    buffer_init(&console, &xrgb8888, 1280, 800, 0, false);
    buffer_init(&tall, &xrgb8888, 2560, 1600, 0x05000000U, false);
    buffer_init(&low, &rgb565, 1280, 800, 0x06000000U, false);
    buffer_init(&typed, &xrgb8888, 1280, 800, 0x07000000U, true);
    buffer_init(&other, &xrgb8888, 1280, 800, 0x08000000U, false);

    reset_device(panel);
    scenario(panel, "cold native");
    set_config(1, &console, &panel_mode, 0, 0);
    for (i = 0; i < 3; i++) {
        char name[64];
        snprintf(name, sizeof(name), "warm %dx%d (panel fitter)", sizes[i][0], sizes[i][1]);
        scenario(panel, name);
        set_config(1, &sized[i], &modes[i], 0, 0);
    }
    scenario(panel, "dpms off/on, scaled 640x480");
    {
        u32 pfit_before = *slot(PFIT_CONTROL);
        u32 src_before = *slot(PIPEBSRC);
        connector_dpms(DRM_MODE_DPMS_OFF);
        connector_dpms(DRM_MODE_DPMS_ON);
        if (*slot(PFIT_CONTROL) != pfit_before || *slot(PIPEBSRC) != src_before)
            fail("scaled DPMS off/on altered PFIT_CONTROL or PIPEBSRC");
    }
    scenario(panel, "warm native");
    set_config(1, &console, &panel_mode, 0, 0);
    scenario(panel, "base: 2560x1600 at 1280,800");
    set_config(1, &tall, &panel_mode, 1280, 800);
    scenario(panel, "base: back to the console");
    set_config(1, &console, &panel_mode, 0, 0);
    scenario(panel, "format: RGB565");
    set_config(1, &low, &panel_mode, 0, 0);
    scenario(panel, "format: back to XRGB8888");
    set_config(1, &console, &panel_mode, 0, 0);
    scenario(panel, "dpms off/on, console front");
    connector_dpms(DRM_MODE_DPMS_OFF);
    connector_dpms(DRM_MODE_DPMS_ON);
    scenario(panel, "dpms off: SETPLANE refused (same format, RGB565), set_config on another");
    connector_dpms(DRM_MODE_DPMS_OFF);
    set_plane(1, &other);
    set_plane(1, &low);
    set_config(1, &other, &panel_mode, 0, 0);
    scenario(panel, "base: back to the console");
    set_config(1, &console, &panel_mode, 0, 0);
    /* A new image at unchanged coordinates cannot rely on retained CURPOS. */
    for (unsigned int pipe = 0; pipe < 2; pipe++) {
        struct drm_plane_state cs = {.fb = &cursor_fb, .crtc_x = 73, .crtc_y = 29};
        u32 pos = pipe ? CURBPOS : CURAPOS;
        *slot(pos) = 0;
        gma_cursor_update(&crtcs[pipe].base, NULL, &cs, false);
        if (*slot(pos) != ((73U << CURSOR_X_SHIFT) | (29U << CURSOR_Y_SHIFT)))
            fail("new cursor image lost unchanged position");
    }
    for (unsigned int pipe = 0; pipe < 2; pipe++) {
        struct psb_intel_crtc_state saved = {0};
        u32 cntr = pipe ? CURBCNTR : CURACNTR;
        u32 base = pipe ? CURBBASE : CURABASE;
        u32 pos = pipe ? CURBPOS : CURAPOS;
        crtcs[pipe].crtc_state = &saved;
        *slot(cntr) = 0x22000027;
        *slot(base) = 0x007bf000;
        *slot(pos) = 0x001d0049;
        gma_crtc_save(&crtcs[pipe].base);
        *slot(cntr) = *slot(base) = *slot(pos) = 0;
        gma_crtc_restore(&crtcs[pipe].base);
        if (*slot(cntr) != 0x22000027 || *slot(base) != 0x007bf000 || *slot(pos) != 0x001d0049)
            fail("cursor registers lost during CRTC restore");
        crtcs[pipe].crtc_state = NULL;
    }
    scenario(panel, "cursor set, move, refuse 32x32, off");
    event("cursor_set", cursor_ioctl(1, &cursor_fb, 0, 0));
    {
        u32 position = *slot(CURBPOS), base = *slot(CURBBASE);
        int x = cursors[1].state->crtc_x, y = cursors[1].state->crtc_y;
        owner.poulsback_sleep_prepared = true;
        if (cursor_ioctl(1, &cursor_fb, 7, 9) != -EBUSY || cursors[1].state->crtc_x != x ||
            cursors[1].state->crtc_y != y || *slot(CURBPOS) != position || *slot(CURBBASE) != base)
            fail("cursor move bypassed closed display admission");
        owner.poulsback_sleep_prepared = false;
    }
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 100, 50));
    event("cursor_move", cursor_ioctl(1, &cursor_fb, -10, -20));
    event("cursor_set", cursor_ioctl(1, &cursor_fb_32, -10, -20));
    cursor_legacy_layout();
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    scenario(panel, "cursor moves: the state only while a commit is short of hw_done, the "
                    "pipe is off or the locks are not the request's");
    event("cursor_set", cursor_ioctl(1, &cursor_fb, 0, 0));
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 8, 8));
    pending.hw_done.done = false;
    cursors[1].state->commit = &pending;
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 16, 16));
    cursors[1].state->commit = NULL;
    crtcs[1].base.state->commit = &pending;
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 24, 24));
    pending.hw_done.done = true;
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 32, 32));
    crtcs[1].base.state->commit = NULL;
    event("cursor_move", psb_intel_cursor_update_plane(&cursors[1], &crtcs[1].base, &cursor_fb, 40,
                                                       40, 64, 64, 0, 0, 64 << 16, 64 << 16, NULL));
    connector_dpms(DRM_MODE_DPMS_OFF);
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 48, 48));
    connector_dpms(DRM_MODE_DPMS_ON);
    event("cursor_move", cursor_ioctl(1, &cursor_fb, 56, 56));
    /* SETPLANE-shaped requests on the shown fb: another size or source is
     * the cursor check's -EINVAL, the CRTC lock in another context the state. */
    event("cursor_move", cursor_update(1, &cursor_fb, 64, 64, 32, 32, 0, 0, false));
    event("cursor_move", cursor_update(1, &cursor_fb, 64, 64, 64, 64, 1 << 16, 0, false));
    event("cursor_move", cursor_update(1, &cursor_fb, 64, 64, 64, 64, 0, 0, true));
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    /* X's typed front is installed by the typed source path (not recorded
     * here); under it CRTC DPMS keeps the pipe and only the panel switches. */
    scenario(panel, "dpms off/on, typed front");
    planes[1].state->fb = &typed.fb;
    connector_dpms(DRM_MODE_DPMS_OFF);
    connector_dpms(DRM_MODE_DPMS_ON);
    planes[1].state->fb = &console.fb;
    /* Connector DPMS keeps a pipe running only under its own display owner:
     * an owner on the other pipe (two lit pipes) leaves this one's off to
     * stop it. */
    {
        static struct poulsback_display_owner other_pipe;
        scenario(panel, "connector dpms off/on, an owner on the other pipe");
        owner.poulsback_display_owners[0] = &other_pipe;
        connector_dpms(DRM_MODE_DPMS_OFF);
        if (crtcs[1].base.state->active || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
            fail("another pipe's display owner kept this pipe running at DPMS off");
        connector_dpms(DRM_MODE_DPMS_ON);
        owner.poulsback_display_owners[0] = NULL;
        if (!crtcs[1].base.state->active || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
            fail("connector DPMS on did not start the pipe again");
    }
    scenario(panel, "disable, then SETPLANE refused");
    set_config(1, NULL, NULL, 0, 0);
    set_plane(1, &console);
    scenario(panel, "refused: the panel on pipe A");
    set_config(0, &console, &panel_mode, 0, 0);
    scenario(panel, "refused: mode > panel_fixed_mode (1600x1200)");
    if (set_config(1, &tall, &oversize, 0, 0) != -EINVAL)
        fail("oversized mode was not refused");
    scenario(panel, "cold native, dithered panel");
    reset_device(panel);
    owner.lvds_dither = true;
    set_config(1, &console, &panel_mode, 0, 0);
}

/* X on the console's pipe B through the typed source path: the first typed
 * set_config creates the owner, a page flip moves to the second front, the
 * console returns, both fronts retire two frames after their replacement, and
 * lastclose's finish returns the owner. The console sits at a stolen offset of
 * its own, so its restored DSPBASE word is told from zero; its pitch is the
 * fronts' (5120), so no DSPSTRIDE store is due. */
#define MODEL_CONSOLE_OFFSET 0x00020000U
#define MODEL_FIRST_FRAME 0x0001feU
static void typed_console(const struct panel *panel, struct buffer *console, struct buffer *front)
{
    static struct drm_atomic_state flip;
    u32 first[2];
    unsigned int i;

    reset_device(panel);
    scenario(panel, "typed: the console on pipe B");
    set_config(1, console, &panel_mode, 0, 0);
    set_frame(1, MODEL_FIRST_FRAME);
    scenario(panel, "typed: show front 0 (the owner's first, blocking)");
    set_config(1, &front[0], &panel_mode, 0, 0);
    if (owner.poulsback_display_users != 1)
        fail("the typed owner must keep display admission after the commit");
    first[0] = poulsback_display_offset(&front[0].image) / PAGE_SIZE;
    check_words(&front[0], first[0], true);
    print_refs(console, front);
    scenario(panel, "typed: page flip to front 1 (ARGB8888)");
    defer_work = true;
    if (page_flip(&flip, 1, &front[1]))
        fail("typed nonblocking commit was refused");
    defer_work = false;
    if (owner.poulsback_display_users != 2 || !owner.poulsback_display_flips.pending[1].release)
        fail("a flip must inherit display admission from its commit");
    first[1] = poulsback_display_offset(&front[1].image) / PAGE_SIZE;
    check_words(&front[1], first[1], true);
    print_refs(console, front);
    /* set_config here has no drm_atomic_helper_wait_for_dependencies: the
     * kernel's blocking commit waits for the flip's flip_done first. */
    scenario(panel, "typed: the console refused while the flip is pending (no dependency wait)");
    set_config(1, console, &panel_mode, 0, 0);
    scenario(panel, "typed: vblank, the flip's event and release");
    defer_work = true;
    pipe_vblank(1);
    if (owner.poulsback_display_users != 2 || owner.poulsback_display_flips.pending[1].release ||
        !flip.refs)
        fail("an already-settled flip must keep admission until its release work completes");
    run_deferred_work();
    if (owner.poulsback_display_users != 1)
        fail("flip release must drop only its own admission");
    flip_put(&flip, 1);
    print_refs(console, front);
    /* X's RandR off is DPMS off under its typed front: the pipe stays, the
     * panel goes off. The console's restore, a set_config at the same mode
     * (no mode set), turns the panel on again. */
    scenario(panel, "typed: DPMS off under front 1 (the pipe stays, the panel off)");
    connector_dpms(DRM_MODE_DPMS_OFF);
    scenario(panel, "typed: the console back (blocking), the panel on");
    set_config(1, console, &panel_mode, 0, 0);
    print_refs(console, front);
    /* X's EnterVT turns its unused output off again under the console's
     * framebuffer: the owner keeps the pipe running (the replaced fronts
     * retire on its frames), the panel goes off. */
    /* fbcon's blank carries the plane: the pipe stops and restarts even
     * while the owner exists. */
    scenario(panel, "typed: fbdev blank and unblank under the console while the owner exists");
    fbdev_dpms(console, DRM_MODE_DPMS_OFF);
    fbdev_dpms(console, DRM_MODE_DPMS_ON);
    scenario(panel, "typed: DPMS off under the console while the owner exists (the pipe stays)");
    connector_dpms(DRM_MODE_DPMS_OFF);
    scenario(panel, "typed: retire front 0 and front 1, two frames after each store");
    /* fbdev's blank stopped the pipe after both stores: the witness
     * lets them retire without the frame counter. */
    for (i = 0; i < 2; i++) {
        int ret = poulsback_display_psb_retire(&front[i].image);
        event("retire", ret);
        if (ret == -EAGAIN) {
            pipe_vblank(1);
            event("retire", poulsback_display_psb_retire(&front[i].image));
        }
        check_words(&front[i], first[i], false);
    }
    scenario(panel, "typed: X's set_config with the console's framebuffer, the panel on");
    set_config(1, console, &panel_mode, 0, 0);
    scenario(panel, "typed: lastclose's finish");
    poulsback_display_psb_finish(&owner.dev);
    if (owner.poulsback_display_users)
        fail("an idle typed owner must drop admission after its last release");
    print_refs(console, front);
}

/* Then a legacy framebuffer wider than the mode (pitch 10240) on the pipe: a
 * new owner, whose front at the visible row's pitch stores DSPSTRIDE before
 * DSPBASE, and whose return stores the legacy pitch first. */
static void typed_stride(const struct panel *panel, struct buffer *wide, struct buffer *front)
{
    u32 first;

    scenario(panel, "typed: a wider legacy framebuffer (2560x1600 at 0,0)");
    set_config(1, wide, &panel_mode, 0, 0);
    scenario(panel, "typed: show front 0 at pitch 5120 (DSPSTRIDE first)");
    set_config(1, &front[0], &panel_mode, 0, 0);
    first = poulsback_display_offset(&front[0].image) / PAGE_SIZE;
    check_words(&front[0], first, true);
    scenario(panel, "typed: the wider framebuffer back (DSPSTRIDE first), retire, finish");
    set_config(1, wide, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    event("retire", poulsback_display_psb_retire(&front[0].image));
    check_words(&front[0], first, false);
    poulsback_display_psb_finish(&owner.dev);
    print_refs(wide, front);
}

/* DISPLAY_INFO's answer and its locks. */
static void display_info(struct poulsback_display_info *info)
{
    int ret = poulsback_display_info_ioctl(&owner.dev, info, NULL);
    flush_palette();
    printf("display-info %d: %ux%u stride %u format 0x%08x\n", ret, (unsigned int)info->width,
           (unsigned int)info->height, (unsigned int)info->stride, (unsigned int)info->format);
    if (deadlocks || acquired_count)
        fail("DISPLAY_INFO left a deadlock unanswered or a modeset lock held");
}

/* Debugfs and DISPLAY_INFO with front 1 shown on pipe B and gma500's 64x64 ARGB
 * cursor image there: the render node creates no file; each file of the primary
 * node reads through its show, two GTT words of the image wrong (the first bad
 * word named), with times past 2^32 ns; pipe A's cursor memory is its own, as
 * psb_intel_display.c gives each CRTC. The flip ring keeps the last 64 of 66
 * records. Pipe B's cursor hash is 0 with CURBCNTR's mode off and with CURBBASE
 * elsewhere; a failed allocation, a powered-off island, a refused admission and an
 * unplugged device show nothing more. DISPLAY_INFO refuses inputs that are not
 * zero, takes one -EDEADLK back off and retries, and reports the shown mode. The
 * model is restored afterwards. */
static const u32 fifo_words[] = {
    DSPFW1,      DSPFW2,      DSPFW3,      DSPFW4,           DSPFW5,      DSPFW6,     DSPCHICKENBIT,
    PSB_FW_BLC1, PSB_FW_BLC2, FW_BLC_SELF, PSB_MI_ARB_STATE, PSB_FW_BLC3, PSB_G_DEBUG};
static u32 reg_before[sizeof(reg_model) / sizeof(reg_model[0])];
static void typed_debugfs(const struct panel *panel)
{
    struct drm_minor render = {.type = DRM_MINOR_RENDER, .dev = &owner.dev};
    struct drm_minor primary = {.type = DRM_MINOR_PRIMARY, .dev = &owner.dev};
    struct poulsback_display_info info;
    struct psb_pipe_position at = {0};
    struct seq_file file = {&owner.dev};
    u32 cntr = *slot(CURBCNTR), base = *slot(CURBBASE), bad = *slot(DSPBBASE) / PAGE_SIZE + 5;
    u32 word = gtt_table[bad], word2 = gtt_table[bad + 2], k, cursor_a = crtcs[0].cursor_addr;
    unsigned int i;

    scenario(panel, "typed: debugfs and DISPLAY_INFO with front 1 shown");
    debugfs_count = 0;
    mark("render node");
    poulsback_display_debugfs_init(&render);
    mark("primary node");
    poulsback_display_debugfs_init(&primary);
    *slot(CURBCNTR) = CURSOR_MODE_64_ARGB_AX;
    *slot(CURBBASE) = crtcs[1].cursor_addr;
    crtcs[0].cursor_addr = cursor_a + 64 * 64 * 4;
    ktime_ns = 5000000000ULL;
    for (i = 0; i < 64 * 64 * 4; i++)
        vram[cursor_memory.offset + i] = (u8)(i * 7);
    debug_display = true;
    for (k = 0; k < 66; k++) {
        at = (struct psb_pipe_position){.scanline = k, .frame = 1000 + k, .pixel = 2 * k};
        ktime_ns += 16666667;
        psb_flips_record(&owner.dev,
                         k % 3 ? POULSBACK_DISPLAY_FLIP_VBLANK : POULSBACK_DISPLAY_FLIP_STORE,
                         k % 2, &at);
    }
    debug_display = false;
    /* The FIFO words as a boot leaves them: the show reads them, writes none. */
    for (k = 0; k < ARRAY_SIZE(fifo_words); k++)
        *slot(fifo_words[k]) = 0x01020304u * (k + 1);
    gtt_table[bad] = word ^ 0x1000;
    gtt_table[bad + 2] = word2 ^ 0x2000;
    for (i = 0; i < debugfs_count; i++) {
        if (debugfs_files[i].fops == &psb_scanout_fops) {
            if (debugfs_files[i].data !=
                &crtcs[strcmp(debugfs_files[i].name, "poulsback_scanout_a") ? 1 : 0].base)
                fail("a scanout debugfs file without its pipe's CRTC");
            continue;
        }
        if (debugfs_files[i].data != &owner.dev)
            fail("a debugfs file without its device");
        file.private = debugfs_files[i].data;
        mark(debugfs_files[i].name);
        snapshot_needs_lock = true; /* position_snapshot_serializes_pipe_stop */
        event("show", debugfs_files[i].fops->show(&file, NULL));
        snapshot_needs_lock = false;
    }
    mark("pipe B cursor mode off");
    *slot(CURBCNTR) = 0;
    memcpy(reg_before, reg_model, sizeof(reg_model));
    event("show", psb_display_show(&file, NULL));
    if (memcmp(reg_before, reg_model, sizeof(reg_model)))
        fail("poulsback_display wrote a display register");
    mark("pipe B cursor base elsewhere");
    *slot(CURBCNTR) = CURSOR_MODE_64_ARGB_AX;
    *slot(CURBBASE) = cursor_a + 64 * 64 * 4;
    event("show", psb_display_show(&file, NULL));
    *slot(CURBBASE) = crtcs[1].cursor_addr;
    kmalloc_fails = true;
    event("poulsback_flips without memory", psb_flips_show(&file, NULL));
    power_off = true;
    event("poulsback_display powered off", psb_display_show(&file, NULL));
    event("poulsback_position powered off", psb_position_show(&file, NULL));
    power_off = false;
    admission_refused = -EIO;
    psb_display_show_pipe(&file, &owner.dev, 0);
    unplugged = true;
    event("poulsback_display unplugged", psb_display_show(&file, NULL));
    unplugged = false;
    gtt_table[bad] = word;
    gtt_table[bad + 2] = word2;
    crtcs[0].cursor_addr = cursor_a;
    ktime_ns = 0;
    memset(&vram[cursor_memory.offset], 0, 64 * 64 * 4);
    *slot(CURBCNTR) = cntr;
    *slot(CURBBASE) = base;
    memset(&owner.poulsback_display_flips.record, 0, sizeof(owner.poulsback_display_flips.record));
    owner.poulsback_display_flips.count = 0;

    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI + 1};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI, .width = 1};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI, .height = 1};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI, .stride = 1};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI, .format = 1};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI, .reserved = {0, 0, 1}};
    display_info(&info);
    info = (struct poulsback_display_info){.abi = POULSBACK_BO_ABI};
    deadlocks = 1;
    display_info(&info);
}

/* X killed under its typed front: no restore of its own. The front's last file
 * reference goes (drm_fb_release), and atomic_remove_fb's first try, the plane
 * off the front with the CRTC on, brings the console's framebuffer back through
 * the blocking switch: one DSPBASE store of the console's word (same pitch: no
 * DSPSTRIDE store), the pipe running. Both fronts retire, lastclose's finish
 * returns the owner. A legacy framebuffer's removal then passes on the first
 * try: the primary plane off with the pipe running, its pin released
 * after one vblank. */
static void typed_removed(const struct panel *panel, struct buffer *console, struct buffer *front)
{
    static struct drm_atomic_state flip;
    u32 first[2];
    unsigned int i;

    scenario(panel, "typed: front 0, then a page flip to front 1");
    set_config(1, console, &panel_mode, 0, 0);
    set_config(1, &front[0], &panel_mode, 0, 0);
    first[0] = poulsback_display_offset(&front[0].image) / PAGE_SIZE;
    page_flip(&flip, 1, &front[1]);
    first[1] = poulsback_display_offset(&front[1].image) / PAGE_SIZE;
    pipe_vblank(1);
    flip_put(&flip, 1);
    typed_debugfs(panel);
    scenario(panel, "typed: X killed, front 1 removed (atomic_remove_fb): the console back");
    remove_fb(1, &front[1]);
    print_refs(console, front);
    scenario(panel, "typed: retire front 0 and front 1, lastclose's finish");
    for (i = 0; i < 2; i++) {
        event("retire", poulsback_display_psb_retire(&front[i].image));
        pipe_vblank(1);
        event("retire", poulsback_display_psb_retire(&front[i].image));
        check_words(&front[i], first[i], false);
    }
    poulsback_display_psb_finish(&owner.dev);
    print_refs(console, front);
    scenario(panel, "legacy: the console removed (atomic_remove_fb): the plane off");
    remove_fb(1, console);
}

/* The first typed show over a console the display source does not admit (alpha, an
 * offset plane, a non-LINEAR modifier, narrower or shorter than the mode at the
 * panel's pitch): refused before any owner or register word. */
static void typed_bad_console(const struct panel *panel, struct buffer *front)
{
    static const char *const kinds[] = {"ARGB8888", "at offset 64", "not LINEAR", "1200 wide",
                                        "600 high"};
    struct buffer console;
    unsigned int i;

    for (i = 0; i < 5; i++) {
        char name[96];
        buffer_init(&console, i ? &xrgb8888 : &argb8888, i == 3 ? 1200 : 1280, i == 4 ? 600 : 800,
                    MODEL_CONSOLE_OFFSET, false);
        if (i == 1)
            console.fb.offsets[0] = 64;
        if (i == 2)
            console.fb.modifier = 1;
        /* Every visible row stays inside the BO, so only the size refuses. */
        console.fb.pitches[0] = 5120;
        console.object.base.size = (size_t)5120 * 800;
        reset_device(panel);
        snprintf(name, sizeof(name), "typed: a console %s on pipe B, then show front 0", kinds[i]);
        scenario(panel, name);
        set_config(1, &console, &panel_mode, 0, 0);
        set_config(1, &front[0], &panel_mode, 0, 0);
        if (poulsback_display_psb_source_retained(&owner.dev))
            fail("a refused first show left an owner");
        scenario(panel, "legacy: the console removed (atomic_remove_fb): the plane off");
        remove_fb(1, &console);
    }
}

/* Scaled mode (800x600) on pipe B through the typed source path:
 * Frontbuffer page flips with active scaled mode layout, verifying that
 * DSPBSIZE, PIPEBSRC, stride, and pinned predecessor state operate steadily. */
static void typed_scaled(const struct panel *panel)
{
    static struct drm_atomic_state flip;
    /* Static: the scaled console stays on pipe B's plane state after this part returns, and
     * typed_stride's check reads it (a stack buffer there was a use after return). */
    static struct buffer console, front[2];
    struct drm_display_mode mode = user_mode(800, 600);
    u32 first[2];
    unsigned int i;

    buffer_init(&console, &xrgb8888, 800, 600, MODEL_CONSOLE_OFFSET, false);
    typed_init(&front[0], &xrgb8888, 800, 600, 0);
    typed_init(&front[1], &argb8888, 800, 600, 1);

    reset_device(panel);
    scenario(panel, "typed: scaled 800x600 console on pipe B");
    set_config(1, &console, &mode, 0, 0);
    set_frame(1, MODEL_FIRST_FRAME);
    scenario(panel, "typed: scaled show front 0 (blocking)");
    set_config(1, &front[0], &mode, 0, 0);
    first[0] = poulsback_display_offset(&front[0].image) / PAGE_SIZE;
    check_words(&front[0], first[0], true);
    print_refs(&console, front);
    scenario(panel, "typed: scaled page flip to front 1 (ARGB8888)");
    page_flip(&flip, 1, &front[1]);
    first[1] = poulsback_display_offset(&front[1].image) / PAGE_SIZE;
    check_words(&front[1], first[1], true);
    print_refs(&console, front);
    scenario(panel, "typed: scaled vblank, flip release");
    pipe_vblank(1);
    flip_put(&flip, 1);
    print_refs(&console, front);
    scenario(panel, "typed: scaled console back (blocking)");
    set_config(1, &console, &mode, 0, 0);
    print_refs(&console, front);
    scenario(panel, "typed: retire scaled front 0 and front 1, finish");
    for (i = 0; i < 2; i++) {
        event("retire", poulsback_display_psb_retire(&front[i].image));
        pipe_vblank(1);
        event("retire", poulsback_display_psb_retire(&front[i].image));
        check_words(&front[i], first[i], false);
    }
    poulsback_display_psb_finish(&owner.dev);
    print_refs(&console, front);
    typed_free(&front[0]);
    typed_free(&front[1]);
}

/* The legacy framebuffers stay on the plane's state across both parts. */
static void typed_console16(const struct panel *panel, struct buffer *front);
static char *disable_lines(struct buffer *front, bool test_only, int *ret);
static void atomic_primary(struct drm_atomic_state *s, unsigned int pipe, struct buffer *fb);
static void atomic_console(const struct panel *panel, struct buffer *console);
static void cursor_memory_fill(unsigned int pipe, u8 byte);
static bool cursor_memory_filled(unsigned int pipe, u8 byte);
static void atomic_finish(struct buffer *console, struct buffer *front);
/* The scaled image's primary plane state on pipe B: fb scaled over the whole 1280x800 pipe. */
static void borrow_state(struct drm_atomic_state *s, struct buffer *fb)
{
    struct drm_plane_state *ps;
    *s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(s, 1);
    add_plane(s, 1);
    ps = s->planes[1].new_state;
    *ps = (struct drm_plane_state){.fb = &fb->fb,
                                   .crtc = &crtcs[1].base,
                                   .crtc_w = 1280,
                                   .crtc_h = 800,
                                   .src_w = fb->fb.width << 16,
                                   .src_h = fb->fb.height << 16};
}
/* Scaled primary: a fullscreen game's 640x480 Wayland window image (CPU_WC, overlay only)
 * on the primary plane, scaled over the pipe (labwc's direct scanout), is
 * shown by the overlay with the primary plane off: the compositor's front,
 * then the game's image (TEST_ONLY first; a nonblocking request runs blocking
 * in the caller): DSPBCNTR's enable cleared and DSPBBASE written again, nothing
 * else, after the overlay's commit, and the plane no longer counts as shown.
 * The game's flips store nothing here, their events after the tail with the
 * vblank count of now (the interrupt off meanwhile).
 * Refused: ACTIVE 0 or a mode set keeping it, a panel-fitted mode, and one
 * over the console. The
 * plane comes on again with the compositor's front, with the console by RMFB,
 * and the CRTC's disable (wlroots' exit) stores the console first; system
 * sleep refuses while the image shows. */
static void typed_borrow(const struct panel *panel)
{
    struct drm_atomic_state s, flip;
    struct buffer console, front, game[2], whole;
    struct poulsback_display_park park;
    u32 base;
    char *hw;
    int ret;

    typed_init(&front, &xrgb8888, 1280, 800, 0);
    typed_init(&game[0], &xrgb8888, 640, 480, 1);
    typed_init(&game[1], &xrgb8888, 640, 480, 1);
    typed_init(&whole, &xrgb8888, 1280, 800, 0x40000);
    game[0].fb.overlay_only = game[1].fb.overlay_only = true;
    atomic_console(panel, &console);
    scenario(panel, "scaled primary: the compositor's front over the console");
    atomic_primary(&s, 1, &front);
    event("commit", commit(&s));
    base = *slot(DSPBBASE);
    scenario(panel,
             "scaled primary: the game's scaled image: TEST_ONLY, then the primary plane off");
    borrow_state(&s, &game[0]);
    event("test_only", commit_flags(&s, true, false));
    borrow_state(&s, &game[0]);
    defer_work = true;
    ret = commit_flags(&s, false, true);
    defer_work = false;
    event("commit", ret);
    if (ret || (*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || *slot(DSPBBASE) != base ||
        planes[1].state->fb != &game[0].fb || game[0].image.window)
        fail("scaled primary: the scaled image did not turn the plane off in the caller");
    if (!(overlay_on_cntr_b & DISPLAY_PLANE_ENABLE))
        fail(
            "scaled primary: the primary plane went off before the overlay's commit showed the image");
    if (gma_crtc_plane_shown(&crtcs[1].base))
        fail(
            "scaled primary: a scaled primary counts as shown (DPMS on or a mode set would light it)");
    scenario(
        panel,
        "scaled primary: the game's flip (nonblocking): nothing stored, the event after the tail");
    {
        /* The interrupt went off during the game: the event's count is the vblank's now. */
        const u64 count = vblanks[1].count;
        if (vblanks[1].refs)
            fail("scaled primary: a vblank reference held after the scaled image's entry");
        vblanks[1].lag = 3;
        ret = page_flip(&flip, 1, &game[1]);
        if (ret || !flip_events[1].sent || planes[1].state->fb != &game[1].fb)
            fail("scaled primary: a flip between scaled images was refused or kept its event");
        if (flip_events[1].sent_count != count + 3 || vblanks[1].refs)
            fail(
                "scaled primary: a scaled flip's event kept a stale vblank count (or its reference)");
        vblanks[1].lag = 0;
    }
    flip_put(&flip, 1);
    scenario(panel,
             "scaled primary: TEST_ONLY of ACTIVE 0 and of a mode set keeping the scaled image");
    borrow_state(&s, &game[1]);
    s.crtcs[1].new_state->active = false;
    event("active 0", commit_flags(&s, true, false));
    borrow_state(&s, &game[1]);
    s.crtcs[1].new_state->mode_changed = true;
    event("mode set", commit_flags(&s, true, false));
    /* A panel-fitted mode: the overlay's window would not follow the fitter. */
    borrow_state(&s, &game[1]);
    s.crtcs[1].new_state->adjusted_mode.vdisplay = s.crtcs[1].new_state->mode.vdisplay + 168;
    event("panel fitter", commit_flags(&s, true, false));
    event("sleep park", poulsback_display_psb_sleep_park(&owner.dev, &park));
    scenario(panel, "scaled primary: back to the compositor's front: the plane on with it");
    atomic_primary(&s, 1, &front);
    event("commit", commit(&s));
    if (!(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || *slot(DSPBBASE) != base)
        fail("scaled primary: the compositor's front did not light the plane");
    scenario(panel,
             "scaled primary: a mode-sized image scaled from a crop first, then shown whole");
    borrow_state(&s, &whole);
    s.planes[1].new_state->src_w = 960 << 16;
    s.planes[1].new_state->src_h = 600 << 16;
    event("commit", commit(&s));
    atomic_primary(&s, 1, &whole);
    event("commit", commit(&s));
    if (!(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || *slot(DSPBBASE) == base ||
        whole.image.window == NULL)
        fail("scaled primary: an image shown scaled first was not mapped when shown whole");
    atomic_primary(&s, 1, &front);
    event("commit", commit(&s));
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&whole.image);
    scenario(
        panel,
        "scaled primary: the overlay's show fails: the front stays lit, the console comes back");
    overlay_on_error = -ETIMEDOUT;
    overlay_on_pipe = 1;
    borrow_state(&s, &game[0]);
    event("commit", commit(&s));
    overlay_on_error = 0;
    if (!(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || *slot(DSPBBASE) != base)
        fail("scaled primary: a failed overlay show turned the primary plane off");
    atomic_primary(&s, 1, NULL);
    ret = commit(&s);
    event("commit", ret);
    if (ret || planes[1].state->fb != &console.fb || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("scaled primary: the console's return after a failed overlay show was refused");
    atomic_primary(&s, 1, &front);
    event("commit", commit(&s));
    pipe_vblank(1);
    pipe_vblank(1);
    scenario(panel, "scaled primary: scaled again, then RMFB: the plane on with the console");
    borrow_state(&s, &game[0]);
    event("commit", commit(&s));
    atomic_primary(&s, 1, NULL);
    event("commit", commit(&s));
    if (planes[1].state->fb != &console.fb || !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
        *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("scaled primary: the console's return did not light the plane with the console");
    scenario(panel, "scaled primary: TEST_ONLY of a scaled image over the console");
    borrow_state(&s, &game[0]);
    event("test_only", commit_flags(&s, true, false));
    scenario(panel,
             "scaled primary: scaled again, then the CRTC's disable: the console stored first");
    atomic_primary(&s, 1, &front);
    event("commit", commit(&s));
    borrow_state(&s, &game[1]);
    event("commit", commit(&s));
    hw = disable_lines(&game[1], false, &ret);
    if (ret || planes[1].state->fb || !strstr(hw, "W B.cntr 0xd9000000\n") ||
        !strstr(hw, "W B.conf 0x00000000\n") ||
        strstr(hw, "W B.conf 0x00000000\n") < strstr(hw, "W B.cntr 0xd9000000\n"))
        fail(
            "scaled primary: the CRTC's disable did not light the console before the pipe stopped");
    free(hw);
    set_config(1, &console, &panel_mode, 0, 0);
    atomic_finish(&console, &front);
    typed_free(&front);
    typed_free(&game[0]);
    typed_free(&game[1]);
    typed_free(&whole);
}

static void run_typed(const struct panel *panel)
{
    struct buffer console, wide, front[2];
    int power = power_refs;

    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    buffer_init(&wide, &xrgb8888, 2560, 1600, 0x05000000U, false);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &argb8888, 1280, 800, 1);
    typed_bad_console(panel, front);
    typed_console(panel, &console, front);
    typed_scaled(panel);
    typed_stride(panel, &wide, front);
    typed_removed(panel, &console, front);
    typed_console16(panel, front);
    typed_borrow(panel);
    if (poulsback_display_psb_source_retained(&owner.dev) || power_refs != power || admitted ||
        entered)
        fail("the typed scenarios left an owner, power or admission behind");
    typed_free(&front[0]);
    typed_free(&front[1]);
}

/* --- Atomic userspace -----------------------------------------------------
 * The atomic ioctl on the fixture's states (commit_flags). These scenarios add
 * nothing to the golden log: they capture what they print and compare it. */
struct capture {
    FILE *saved;
    char *text;
    size_t size;
};
static void capture_begin(struct capture *c)
{
    flush_palette();
    fflush(stdout);
    c->saved = stdout;
    c->text = NULL;
    stdout = open_memstream(&c->text, &c->size);
    if (!stdout) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
}
static char *capture_end(struct capture *c)
{
    flush_palette();
    fclose(stdout);
    stdout = c->saved;
    return c->text;
}
/* A log's hardware lines: register and GTT accesses, delays, pins, barriers. */
static char *hardware_lines(const char *log)
{
    static const char *const kinds[] = {"R ", "W ", "udelay", "bo-pin", "bo-unpin", "wmb"};
    char *out = calloc(1, strlen(log) + 1), *to = out;
    const char *line = log;
    if (!out) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line + 1) : strlen(line);
        unsigned int k;
        for (k = 0; k < ARRAY_SIZE(kinds); k++)
            if (!strncmp(line, kinds[k], strlen(kinds[k]))) {
                memcpy(to, line, length);
                to += length;
                break;
            }
        line += length;
    }
    return out;
}
/* The primary plane of pipe on fb at 0,0, nothing else changed. */
static void atomic_primary(struct drm_atomic_state *s, unsigned int pipe, struct buffer *fb)
{
    *s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(s, pipe);
    add_plane(s, pipe);
    *s->planes[pipe].new_state =
        (struct drm_plane_state){.fb = fb ? &fb->fb : NULL, .crtc = fb ? &crtcs[pipe].base : NULL};
}
/* The console on pipe B with front shown on it, then the console back, its
 * retirement and lastclose's finish: no owner, power or admission left. */
static void atomic_console(const struct panel *panel, struct buffer *console)
{
    reset_device(panel);
    buffer_init(console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, console, &panel_mode, 0, 0);
    set_frame(1, MODEL_FIRST_FRAME);
}
static void atomic_finish(struct buffer *console, struct buffer *front)
{
    if (planes[1].state->fb != &console->fb)
        set_config(1, console, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&front->image);
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("an atomic scenario left an owner or admission behind");
}

/* gma500's 16 bpp console (framebuffer.c psbfb_probe: RGB565 when 32 bpp does
 * not fit stolen memory; measured on the LOOX with a 1920x1080 VGA
 * monitor: RG16 1920x1080 at pitch 3840 on both pipes) under typed fronts on
 * the panel's running pipe B. A typed show's store writes DSPSTRIDE, DSPCNTR's
 * 32 bpp format (read back) and then DSPBASE, which arms both (gen3, i915
 * i9xx_plane.c:486-499); a typed flip writes no DSPCNTR; the console's return
 * (FB_ID 0, RMFB, the CRTC's disable) writes the 16 bpp format back before its
 * base. A typed mode set takes what the console covers at two bytes a pixel;
 * a typed image at the console's own pitch is refused. Each step's lines are
 * checked, then printed into the golden log. */
#define CONSOLE16_BAD 0xffffffffU
/* The pixel format of the DSPCNTR store between the stride store (NULL: the
 * log's start) and the next DSPBASE store, with its readback; CONSOLE16_BAD for
 * none. */
static u32 console16_format(const char *log, const char *stride)
{
    const char *at = stride ? strstr(log, stride) : log, *cntr, *base;
    char readback[32];
    u32 value;
    if (!at)
        return CONSOLE16_BAD;
    cntr = strstr(at, "W B.cntr ");
    base = strstr(at, "W B.base ");
    if (!cntr || !base || cntr > base)
        return CONSOLE16_BAD;
    value = (u32)strtoul(cntr + strlen("W B.cntr "), NULL, 16);
    snprintf(readback, sizeof(readback), "R B.cntr = 0x%08x\n", value);
    at = strstr(cntr, readback);
    return at && at < base ? value & DISPPLANE_PIXFORMAT_MASK : CONSOLE16_BAD;
}
static struct capture console16_capture;
static void console16_begin(void)
{
    capture_begin(&console16_capture);
}
static char *console16_end(void)
{
    char *log = capture_end(&console16_capture);
    fputs(log, stdout);
    return log;
}
static void console16_retire(struct buffer *const *fronts, unsigned int n)
{
    unsigned int i;
    pipe_vblank(1);
    pipe_vblank(1);
    for (i = 0; i < n; i++)
        event("retire", poulsback_display_psb_retire(&fronts[i]->image));
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a 16 bpp console scenario left an owner or admission behind");
}
static void typed_console16(const struct panel *panel, struct buffer *front)
{
    static const char stride16[] = "W B.stride 0x00000f00\n",
                      stride32[] = "W B.stride 0x00001400\n";
    static struct drm_atomic_state flip;
    struct drm_display_mode mode720 = user_mode(1280, 720), mode900 = user_mode(900, 600);
    struct drm_display_mode mode1024 = user_mode(1024, 600);
    struct buffer console, low, odd, small, narrow, short_row, front1024;
    struct drm_atomic_state s;
    char *log;
    int ret;

    buffer_init(&console, &rgb565, 1920, 1080, MODEL_CONSOLE_OFFSET, false);
    typed_init(&odd, &xrgb8888, 1280, 800, 2);
    odd.fb.pitches[0] = console.fb.pitches[0];
    typed_init(&small, &xrgb8888, 1280, 720, 3);
    reset_device(panel);
    scenario(panel, "typed: a 16 bpp console (RGB565 1920x1080, pitch 3840) on pipe B");
    set_config(1, &console, &panel_mode, 0, 0);
    set_frame(1, MODEL_FIRST_FRAME);
    if ((*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_16BPP ||
        *slot(DSPBSTRIDE) != 3840)
        fail("the 16 bpp console's plane is not 16 bpp at pitch 3840");
    scenario(panel, "typed: 16 bpp console, a front at its pitch (3840) refused");
    atomic_primary(&s, 1, &odd);
    ret = commit_flags(&s, false, true);
    event("atomic", ret);
    if (ret != -EINVAL || poulsback_display_psb_source_retained(&owner.dev))
        fail("a typed image at the 16 bpp console's pitch was not refused (EINVAL)");

    scenario(panel, "typed: 16 bpp console, an atomic first show of front 0 (DSPCNTR 32 bpp)");
    console16_begin();
    atomic_primary(&s, 1, &front[0]);
    ret = commit_flags(&s, false, true);
    event("atomic", ret);
    log = console16_end();
    if (ret || planes[1].state->fb != &front[0].fb)
        fail("an atomic first show over the 16 bpp console was not shown");
    if (console16_format(log, stride32) != DISPPLANE_32BPP_NO_ALPHA ||
        (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA)
        fail("a typed show over the 16 bpp console did not store DSPSTRIDE, DSPCNTR at 32 bpp, "
             "DSPBASE");
    free(log);
    pipe_vblank(1);

    scenario(panel, "typed: 16 bpp console, page flip to front 1 (no DSPCNTR store)");
    console16_begin();
    ret = page_flip(&flip, 1, &front[1]);
    log = console16_end();
    if (ret || strstr(log, "W B.cntr ") || !strstr(log, "W B.base "))
        fail("a typed flip over the 16 bpp console stored DSPCNTR or no base");
    free(log);
    pipe_vblank(1);
    flip_put(&flip, 1);

    scenario(panel, "typed: 16 bpp console back for FB_ID 0 (DSPCNTR 16 bpp before DSPBASE)");
    console16_begin();
    atomic_primary(&s, 1, NULL);
    ret = commit(&s);
    event("atomic", ret);
    log = console16_end();
    if (ret || planes[1].state->fb != &console.fb ||
        console16_format(log, stride16) != DISPPLANE_16BPP ||
        (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_16BPP ||
        *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("the 16 bpp console's return did not store its format before its base");
    free(log);

    scenario(panel, "typed: 16 bpp console, front 0, then a typed mode set to 1280x720");
    set_config(1, &front[0], &panel_mode, 0, 0);
    console16_begin();
    ret = set_config(1, &small, &mode720, 0, 0);
    log = console16_end();
    if (ret || planes[1].state->fb != &small.fb ||
        (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA ||
        *slot(DSPBSTRIDE) != small.fb.pitches[0])
        fail("a typed mode set the 16 bpp console covers was refused or not at 32 bpp");
    free(log);

    scenario(panel, "typed: 16 bpp console back by RMFB in 1280x720 (DSPCNTR 16 bpp first)");
    console16_begin();
    ret = remove_fb(1, &small);
    log = console16_end();
    if (ret || planes[1].state->fb != &console.fb ||
        console16_format(log, stride16) != DISPPLANE_16BPP)
        fail("the 16 bpp console's return by RMFB did not store its format before its base");
    free(log);
    set_config(1, &console, &panel_mode, 0, 0);
    {
        struct buffer *const fronts[] = {&front[0], &front[1], &small};
        console16_retire(fronts, 3);
    }

    scenario(panel, "typed: 16 bpp console, front 0, then the CRTC's disable (16 bpp first)");
    set_config(1, &console, &panel_mode, 0, 0);
    set_config(1, &front[0], &panel_mode, 0, 0);
    console16_begin();
    ret = set_config_active(1, &front[0], NULL, 0, 0, false, "set_config");
    log = console16_end();
    if (ret || planes[1].state->fb || console16_format(log, stride16) != DISPPLANE_16BPP ||
        !strstr(log, "W B.conf 0x00000000\n") ||
        strstr(log, "W B.base ") > strstr(log, "W B.conf 0x00000000\n"))
        fail("the CRTC's disable under a typed front did not store the 16 bpp console first");
    free(log);
    set_config(1, &console, &panel_mode, 0, 0);
    {
        struct buffer *const fronts[] = {&front[0]};
        console16_retire(fronts, 1);
    }

    scenario(panel, "typed: a 16 bpp console of 1280x720 (pitch 2560): a typed mode set to "
                    "1280x800 refused");
    buffer_init(&low, &rgb565, 1280, 720, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &low, &mode720, 0, 0);
    if (set_config(1, &small, &mode720, 0, 0) ||
        set_config(1, &front[0], &panel_mode, 0, 0) != -EINVAL || planes[1].state->fb != &small.fb)
        fail("a typed mode set the 16 bpp console does not cover was not refused");
    remove_fb(1, &small);
    {
        struct buffer *const fronts[] = {&small};
        console16_retire(fronts, 1);
    }

    /* A typed front, ACTIVE 0, the console's return on the stopped pipe (no
     * register written), then fbdev's relight: gma500's full mode set puts
     * the console's 16 bpp format back, and the next typed show stores 32. */
    scenario(panel, "typed: 16 bpp console, front 0, ACTIVE 0, the console back stopped, relight");
    set_config(1, &console, &panel_mode, 0, 0);
    set_config(1, &front[0], &panel_mode, 0, 0);
    if (set_config_active(1, &front[0], &panel_mode, 0, 0, false, "atomic_active") ||
        remove_fb(1, &front[0]) || planes[1].state->fb != &console.fb ||
        (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA)
        fail("the 16 bpp console's return on a stopped pipe was refused or wrote DSPCNTR");
    event("retire", poulsback_display_psb_retire(&front[0].image));
    if (set_config(1, &console, &panel_mode, 0, 0) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
        (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_16BPP ||
        *slot(DSPBSTRIDE) != 3840 || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("the relight after a stopped return did not show the console at 16 bpp");
    console16_begin();
    ret = set_config(1, &front[0], &panel_mode, 0, 0);
    log = console16_end();
    if (ret || console16_format(log, stride32) != DISPPLANE_32BPP_NO_ALPHA)
        fail("a typed show after the relight did not store DSPCNTR at 32 bpp");
    free(log);
    set_config(1, &console, &panel_mode, 0, 0);
    {
        struct buffer *const fronts[] = {&front[0]};
        console16_retire(fronts, 1);
    }

    /* A narrow mode (900x600): the console's pitch 3840 holds the 32-bit row
     * (3600), so a typed image at that pitch is admitted and the switch
     * stores the format alone, no DSPSTRIDE; so does the return. */
    scenario(panel, "typed: 16 bpp console at 900x600, a front at its pitch (format only)");
    typed_init(&narrow, &xrgb8888, 960, 600, 4);
    narrow.fb.width = 900;
    set_config(1, &console, &mode900, 0, 0);
    console16_begin();
    ret = set_config(1, &narrow, &mode900, 0, 0);
    log = console16_end();
    if (ret || planes[1].state->fb != &narrow.fb || strstr(log, "W B.stride ") ||
        console16_format(log, NULL) != DISPPLANE_32BPP_NO_ALPHA || *slot(DSPBSTRIDE) != 3840)
        fail("a typed image at a 16 bpp console's 32-bit-wide pitch was refused or restrided");
    free(log);
    console16_begin();
    ret = set_config(1, &console, &mode900, 0, 0);
    log = console16_end();
    if (ret || strstr(log, "W B.stride ") || console16_format(log, NULL) != DISPPLANE_16BPP)
        fail("the 16 bpp console's return at its own pitch did not store the format alone");
    free(log);
    {
        struct buffer *const fronts[] = {&narrow};
        console16_retire(fronts, 1);
    }

    /* Coverage counts two bytes a pixel: a console framebuffer recorded 1280
     * wide at pitch 2048 (2 bytes a pixel cover 1024) covers 1024x600 but
     * not 1280x720, whose size fits it and whose 16 bpp row does not. */
    scenario(panel, "typed: a 16 bpp console of pitch 2048: a typed mode set to 1280x720 refused "
                    "on its row");
    buffer_init(&short_row, &rgb565, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    short_row.fb.pitches[0] = 2048;
    short_row.object.base.size = (size_t)2048 * 800;
    typed_init(&front1024, &xrgb8888, 1024, 600, 5);
    set_config(1, &short_row, &mode1024, 0, 0);
    if (set_config(1, &front1024, &mode1024, 0, 0) ||
        set_config(1, &small, &mode720, 0, 0) != -EINVAL || planes[1].state->fb != &front1024.fb)
        fail("a typed mode set past the 16 bpp console's row was not refused");
    remove_fb(1, &front1024);
    {
        struct buffer *const fronts[] = {&front1024};
        console16_retire(fronts, 1);
    }
    typed_free(&odd);
    typed_free(&small);
    typed_free(&narrow);
    typed_free(&front1024);
}

/* TEST_ONLY is the commit's answer with nothing done: a typed framebuffer the
 * console's terms refuse is refused by the check, and an admitted one leaves
 * no hardware access, owner, power or vblank reference. */
static void atomic_test_only(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front, narrow;
    struct capture c;
    char *log, *hw;
    int power, ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    typed_init(&narrow, &xrgb8888, 1024, 800, 1);
    power = power_refs;
    atomic_primary(&s, 1, &narrow);
    ret = commit_flags(&s, true, false);
    if (ret != -EINVAL)
        fail("TEST_ONLY admitted a typed framebuffer narrower than the mode");
    atomic_primary(&s, 1, &narrow);
    if (commit_flags(&s, false, false) != ret)
        fail("the commit's refusal differs from TEST_ONLY's");
    {
        struct capture inner;
        capture_begin(&inner);
        atomic_primary(&s, 1, &front);
        ret = commit_flags(&s, true, false);
        log = capture_end(&inner);
    }
    hw = hardware_lines(log);
    if (ret || *hw || poulsback_display_psb_source_retained(&owner.dev) || power_refs != power ||
        vblanks[1].refs || planes[1].state->fb != &console.fb)
        fail("TEST_ONLY of a typed show did something");
    free(hw);
    free(log);
    atomic_primary(&s, 1, &front);
    if (commit_flags(&s, false, false))
        fail("the commit refused what TEST_ONLY admitted");
    atomic_finish(&console, &front);
    typed_free(&front);
    typed_free(&narrow);
    free(capture_end(&c));
}

/* An atomic client's first typed show is nonblocking (NONBLOCK|ALLOW_MODESET
 * with the mode unchanged): it runs in the caller, with X's SETCRTC register
 * lines. A first typed show that stops the pipe
 * (ACTIVE 0 over the running console) is refused with EOPNOTSUPP and changes
 * nothing. */
static void atomic_first_show(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front;
    struct capture c, arm;
    char *log[2], *hw[2];
    unsigned int k;
    int ret = 0;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        if (!k && (set_config_active(1, &front, &panel_mode, 0, 0, false, "atomic_active") !=
                       -EOPNOTSUPP ||
                   planes[1].state->fb != &console.fb || !crtcs[1].base.state->active ||
                   !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || front.image.window ||
                   front.display_pins || poulsback_display_psb_source_retained(&owner.dev)))
            fail("a first typed show with ACTIVE 0 over the console was not refused with "
                 "EOPNOTSUPP or changed something");
        capture_begin(&arm);
        if (k) {
            atomic_primary(&s, 1, &front);
            ret = commit_flags(&s, false, true);
        } else {
            set_config(1, &front, &panel_mode, 0, 0);
        }
        log[k] = capture_end(&arm);
        hw[k] = hardware_lines(log[k]);
        if (ret || planes[1].state->fb != &front.fb)
            fail("a nonblocking first typed show was not shown");
        atomic_finish(&console, &front);
        typed_free(&front);
    }
    if (!*hw[0] || strcmp(hw[0], hw[1]))
        fail("the atomic first typed show's register lines differ from SETCRTC's");
    for (k = 0; k < 2; k++) {
        free(log[k]);
        free(hw[k]);
    }
    free(capture_end(&c));
}

/* A pipe no console lit (sway's HDMI-A-1, which came after fbdev's last
 * restore while sway held the master): the compositor's first typed show in a mode set lights
 * the pipe with the typed image under a late owner, one without a console. TEST_ONLY answers
 * the same with nothing done. ACTIVE 0 (gma500's base on a pipe that ends off) and an image
 * off the mode stay refused (EINVAL), and a commit
 * refused after the owner's creation and prepare_fb's mapping (a failed writer) leaves no
 * owner, mapping, pin, power reference or admission. The compositor's exit, wlroots' CRTC
 * disable (k 1) or the core's remove_fb (k 0: its first try, the plane off a running pipe, is
 * EINVAL, and the retry with the CRTC off passes), stops the pipe: no console comes back where
 * none was. The image retires at the stop's witness; fbdev's console then lights the pipe,
 * its legacy change finishing the late owner after the queued retirement ran (the finish's
 * flush), and lastclose's finish leaves nothing. */
static struct poulsback_display_image *late_retire;
static void late_retire_run(struct work_struct *w)
{
    (void)w;
    if (poulsback_display_psb_retire(late_retire))
        fail("the late pipe's image did not retire at its stop's witness");
}
static struct work_struct late_retire_work = {.func = late_retire_run};
static void atomic_late_pipe(const struct panel *panel)
{
    struct buffer console, front, small;
    struct dma_fence failed = {.signaled = true, .error = -EINVAL};
    struct capture c, inner;
    char *log, *hw;
    unsigned int k;
    int refs, ret;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        reset_device(panel);
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        typed_init(&small, &xrgb8888, 1024, 600, 1);
        refs = power_refs;
        capture_begin(&inner);
        set_config_test_only = true;
        ret = set_config(1, &front, &panel_mode, 0, 0);
        set_config_test_only = false;
        log = capture_end(&inner);
        hw = hardware_lines(log);
        if (ret || *hw || crtcs[1].base.state->enable || planes[1].state->fb ||
            front.image.window || front.display_pins ||
            poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            power_refs != refs)
            fail("TEST_ONLY of a late pipe's first typed show was refused or did something");
        free(hw);
        free(log);
        if (set_config_active(1, &front, &panel_mode, 0, 0, false, "atomic_active") != -EINVAL ||
            set_config(1, &small, &panel_mode, 0, 0) != -EINVAL)
            fail("a late pipe's first show with ACTIVE 0 or off the mode was admitted");
        set_config_fence = &failed;
        ret = set_config(1, &front, &panel_mode, 0, 0);
        set_config_fence = NULL;
        if (ret != -EINVAL || *slot(PIPEBCONF) & PIPEACONF_ENABLE || crtcs[1].base.state->enable ||
            front.image.window || front.display_pins ||
            poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            power_refs != refs)
            fail("a late pipe's refused first show left an owner, mapping or reference");
        if (set_config(1, &front, &panel_mode, 0, 0) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
            !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
            (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA ||
            !front.image.window || *slot(DSPBBASE) != poulsback_display_offset(&front.image) ||
            *slot(DSPBSTRIDE) != front.fb.pitches[0] || planes[1].state->fb != &front.fb ||
            crtcs[1].scanout || !poulsback_display_psb_source_retained(&owner.dev))
            fail("a late pipe's first typed show did not light the pipe with its image");
        capture_begin(&inner);
        ret = k ? set_config_active(1, &front, NULL, 0, 0, false, "set_config")
                : remove_fb(1, &front);
        log = capture_end(&inner);
        if (ret || *slot(PIPEBCONF) & PIPEACONF_ENABLE || planes[1].state->fb ||
            crtcs[1].base.state->enable || crtcs[1].scanout || strstr(log, "W B.stride"))
            fail("a compositor's exit did not stop the late pipe with nothing stored on it");
        free(log);
        late_retire = &front.image;
        flush_runs_deferred = defer_work = true;
        queue_work(owner.poulsback_display_wq, &late_retire_work);
        ret = set_config(1, &console, &panel_mode, 0, 0);
        flush_runs_deferred = false;
        if (ret || deferred_work || front.image.window || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
            poulsback_display_psb_source_retained(&owner.dev))
            fail("fbdev's console did not light the late pipe after its image retired");
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            front.display_pins)
            fail("a late pipe left an owner, pin or admission behind");
        typed_free(&front);
        typed_free(&small);
    }
    free(capture_end(&c));
}
/* VT switches under a compositor on a late pipe, twice, with its
 * framebuffer alive throughout. fbdev's forced restore puts its console on the late pipe in a
 * mode set (psb_intel_atomic_check makes it one): its prepare stops the pipe, the typed image
 * is replaced at that witnessed stop, and gma500's legacy base shows the console; the late
 * owner stays for the mapped image. wlroots' return turns every CRTC off (a legacy change on
 * the late owner's pipe, admitted, the owner kept) and lights the pipe again. In the first
 * round fbdev's hotplug relights the stopped late pipe too. Once the compositor's framebuffer is gone, the next legacy change finishes
 * the late owner. The console holds one scanout pin while it is shown, none after. */
/* fbdev's restore as drm_client_modeset_commit_atomic makes it, one
 * commit over both CRTCs. Pipe A's console owner gets its console back (the return's store on
 * the running pipe), pipe B's late owner gets fbdev's console in the forced mode set; with the
 * late pipe running (k 0) and in ACTIVE 0 (k 1, swayidle's output power off), where the
 * restore's prepare witnesses the stopped pipe. Sleep's park then parks both owners with the
 * compositor's images mapped. After the compositor's exit both images retire and lastclose's
 * finish leaves nothing. */
static void atomic_late_fbdev_both(const struct panel *panel)
{
    struct buffer console, front_a, front_b;
    struct poulsback_display_park park;
    struct drm_atomic_state s;
    struct capture c;
    unsigned int k, stops;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        reset_device(panel);
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        console.object.stolen = true; /* fbdev's console (framebuffer.c psbfb_create) */
        typed_init(&front_a, &xrgb8888, 1280, 800, 0);
        typed_init(&front_b, &xrgb8888, 1280, 800, 1);
        if (set_config_vga(&console))
            fail("the console on pipe A's VGA output was refused");
        set_frame(0, MODEL_FIRST_FRAME);
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 0);
        add_plane(&s, 0);
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 0);
        *s.planes[0].new_state =
            (struct drm_plane_state){.fb = &front_a.fb, .crtc = &crtcs[0].base};
        s.crtcs[1].new_state->mode = panel_mode;
        s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = true;
        *s.planes[1].new_state =
            (struct drm_plane_state){.fb = &front_b.fb, .crtc = &crtcs[1].base};
        s.connectors[0].new_state->crtc = &crtcs[1].base;
        if (commit(&s) || !owner.poulsback_display_owners[1] ||
            owner.poulsback_display_owners[1]->legacy)
            fail("the compositor's outputs on a console pipe and a late pipe were refused");
        if (k && (set_config_active(1, &front_b, &panel_mode, 0, 0, false, "set_config") ||
                  *slot(PIPEBCONF) & PIPEACONF_ENABLE))
            fail("ACTIVE 0 on a late pipe did not stop it");
        stops = owner.poulsback_display_owners[1]->stops;
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 0);
        add_plane(&s, 0);
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 0);
        add_connector(&s, 1);
        s.crtcs[0].new_state->active = s.crtcs[1].new_state->active = true;
        *s.planes[0].new_state =
            (struct drm_plane_state){.fb = &console.fb, .crtc = &crtcs[0].base};
        *s.planes[1].new_state =
            (struct drm_plane_state){.fb = &console.fb, .crtc = &crtcs[1].base};
        if (commit(&s) || *slot(DSPABASE) != MODEL_CONSOLE_OFFSET ||
            *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET || !(*slot(PIPEACONF) & PIPEACONF_ENABLE) ||
            !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || !owner.poulsback_display_owners[0] ||
            owner.poulsback_display_owners[0]->shown || !owner.poulsback_display_owners[1] ||
            owner.poulsback_display_owners[1]->shown ||
            owner.poulsback_display_owners[1]->stops != stops + 1 || !front_a.image.replaced ||
            !front_b.image.replaced || front_b.image.stops != stops ||
            crtcs[1].scanout != &console.fb)
            fail("fbdev's restore over a console pipe and a late pipe did not show both consoles");
        if (poulsback_display_psb_sleep_park(&owner.dev, &park) || park.owners != 2 ||
            park.users != 2)
            fail("sleep's park refused fbdev's consoles over two owners with images mapped");
        pipe_vblank(0);
        pipe_vblank(0);
        if (poulsback_display_psb_retire(&front_a.image) ||
            poulsback_display_psb_retire(&front_b.image))
            fail("the compositor's images did not retire after fbdev's restore");
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("fbdev's restore over two owners left an owner or admission behind");
        typed_free(&front_a);
        typed_free(&front_b);
    }
    free(capture_end(&c));
}
/* debugfs poulsback_scanout_a/_b (psb_scanout_take): the header and the packed rows of what
 * each pipe's primary plane scans out. fbdev's console in stolen memory (here with a pitch
 * wider than its rows) through gma500's mapping, then a typed owner's image through its
 * pages; the frame count moves during the copy. The pipe that is off, a powered-off island,
 * a legacy framebuffer in GEM pages and a failed allocation are header-only. */
static void scanout_tick(void)
{
    set_frame(1, frames[1] + 1);
}
/* A commit flips the plane away during the copy (the
 * plane's state, the owner's shown framebuffer and the base register change);
 * scanout_unflip puts them back after the read. */
static struct drm_framebuffer *scanout_flipped_fb, *scanout_flipped_shown;
static u32 scanout_flipped_base;
static void scanout_flip(void)
{
    struct poulsback_display_owner *o = owner.poulsback_display_owners[1];
    scanout_flipped_fb = crtcs[1].base.primary->state->fb;
    scanout_flipped_base = *slot(DSPBBASE);
    crtcs[1].base.primary->state->fb = NULL;
    *slot(DSPBBASE) = 0x00100000;
    if (o) {
        scanout_flipped_shown = o->shown;
        o->shown = NULL;
    }
}
static void scanout_unflip(void)
{
    struct poulsback_display_owner *o = owner.poulsback_display_owners[1];
    crtcs[1].base.primary->state->fb = scanout_flipped_fb;
    *slot(DSPBBASE) = scanout_flipped_base;
    if (o)
        o->shown = scanout_flipped_shown;
}
/* Two commits during the copy flip the plane to the
 * console and back to the image the copy reads. */
static struct buffer *scanout_away, *scanout_back;
static void scanout_away_and_back(void)
{
    set_config(1, scanout_away, &panel_mode, 0, 0);
    set_config(1, scanout_back, &panel_mode, 0, 0);
}
static void scanout_unshow(void)
{
    owner.poulsback_display_owners[1]->shown = NULL;
}
static void scanout_header(struct drm_crtc *crtc, struct psb_scanout *s, const char *want)
{
    memset(s, 0, sizeof(*s));
    psb_scanout_take(crtc, s);
    if (strcmp(s->head, want) || s->head_len != strlen(want)) {
        fprintf(stderr, "scanout header: %s want:   %s", s->head, want);
        fail("a scanout header is not the expected one");
    }
}
static void atomic_scanout(const struct panel *panel)
{
    const u32 pitch = 1280 * 4 + 256;
    struct buffer console, front;
    struct psb_scanout s;
    struct capture c;
    char want[256];
    u8 *stolen = calloc(1, MODEL_STOLEN_BYTES);
    u32 y, x;
    if (!stolen) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    capture_begin(&c);
    reset_device(panel);
    owner.vram_addr = stolen;
    stolen_model = stolen;
    stolen_model_bytes = MODEL_STOLEN_BYTES;
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    console.object.stolen = true;
    console.fb.pitches[0] = pitch;
    console.object.base.size = (size_t)pitch * 800;
    for (x = 0, y = 1; x < pitch * 800; x++) {
        y = y * 1103515245u + 12345u;
        stolen[MODEL_CONSOLE_OFFSET + x] = (u8)(y >> 16);
    }
    set_config(1, &console, &panel_mode, 0, 0);
    set_frame(1, MODEL_FIRST_FRAME);
    scanout_header(&crtcs[0].base, &s,
                   "pipe=A enabled=0 format=0x00000000 bpp=0 width=0 height=0 stride=0 "
                   "base=0x00000000 source=none frame_before=0 frame_after=0 "
                   "base_after=0x00000000 same_fb=0 bytes=0 "
                   "note=pipe-off\n");
    if (s.rows || s.len)
        fail("an off pipe's scanout has rows");
    scanout_copying = scanout_tick;
    snprintf(
        want, sizeof(want),
        "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
        "base=0x%08x source=console frame_before=%u frame_after=%u base_after=0x%08x same_fb=1 "
        "bytes=4096000 note=ok\n",
        pitch, MODEL_CONSOLE_OFFSET, MODEL_FIRST_FRAME, MODEL_FIRST_FRAME + 1,
        MODEL_CONSOLE_OFFSET);
    scanout_header(&crtcs[1].base, &s, want);
    for (y = 0; s.rows && y < 800; y++)
        if (memcmp(s.rows + (size_t)y * 5120, stolen + MODEL_CONSOLE_OFFSET + (size_t)y * pitch,
                   5120)) {
            fail("the console's scanout rows are not its stolen rows");
            break;
        }
    free(s.rows);
    scanout_copying = scanout_flip;
    snprintf(want, sizeof(want),
             "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
             "base=0x%08x source=console frame_before=%u frame_after=%u base_after=0x00100000 "
             "same_fb=0 bytes=4096000 note=ok\n",
             pitch, MODEL_CONSOLE_OFFSET, frames[1], frames[1]);
    scanout_header(&crtcs[1].base, &s, want);
    scanout_unflip();
    free(s.rows);
    power_off = true;
    scanout_header(&crtcs[1].base, &s,
                   "pipe=B enabled=0 format=0x00000000 bpp=0 width=0 height=0 stride=0 "
                   "base=0x00000000 source=none frame_before=0 frame_after=0 "
                   "base_after=0x00000000 same_fb=0 bytes=0 "
                   "note=power-off\n");
    power_off = false;
    kvmalloc_fail = true;
    snprintf(want, sizeof(want),
             "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
             "base=0x%08x source=none frame_before=0 frame_after=0 base_after=0x00000000 same_fb=0 "
             "bytes=0 note=nomem\n",
             pitch, MODEL_CONSOLE_OFFSET);
    scanout_header(&crtcs[1].base, &s, want);
    kvmalloc_fail = false;
    console.object.stolen = false;
    snprintf(want, sizeof(want),
             "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
             "base=0x%08x source=none frame_before=0 frame_after=0 base_after=0x00000000 same_fb=0 "
             "bytes=0 note=not-stolen\n",
             pitch, MODEL_CONSOLE_OFFSET);
    scanout_header(&crtcs[1].base, &s, want);
    console.object.stolen = true;
    bo_object_model = &console.object.base;
    scanout_header(&crtcs[1].base, &s, want);
    bo_object_model = NULL;
    /* Registers or an object that do not fit the framebuffer: header only. */
    {
        /* The taller case's object holds all 1600 rows, so only the height check refuses. */
        const struct {
            u32 reg, value;
            size_t size;
            const char *what;
        } bad[] = {
            {DSPBSTRIDE, 1280 * 4, 0, "a stride that is not the pitch"},
            {PIPEBSRC, 1279U << 16 | 1599U, (size_t)pitch * 1600,
             "a PIPESRC taller than the framebuffer"},
            {PIPEBSRC, 1343U << 16 | 799U, 0, "a PIPESRC wider than the framebuffer"},
            {0, 0, (size_t)1280 * 4 * 800, "an object smaller than the plane's rows"},
            {DSPBCNTR, 0, 0, "an unknown pixel format"},
        };
        unsigned int k;
        for (k = 0; k < ARRAY_SIZE(bad); k++) {
            u32 saved = bad[k].reg ? *slot(bad[k].reg) : 0;
            u32 cntr = *slot(DSPBCNTR);
            if (bad[k].reg == DSPBCNTR)
                *slot(DSPBCNTR) = (cntr & ~DISPPLANE_PIXFORMAT_MASK) | (0x3U << 26);
            else if (bad[k].reg)
                *slot(bad[k].reg) = bad[k].value;
            if (bad[k].size)
                console.object.base.size = bad[k].size;
            memset(&s, 0, sizeof(s));
            psb_scanout_take(&crtcs[1].base, &s);
            if (s.rows || s.len ||
                !strstr(s.head, bad[k].reg == DSPBCNTR ? " bytes=0 note=format\n"
                                                       : " bytes=0 note=layout\n")) {
                fprintf(stderr, "scanout header: %s", s.head);
                fail(bad[k].what);
            }
            if (bad[k].reg)
                *slot(bad[k].reg) = saved;
            console.object.base.size = (size_t)pitch * 800;
        }
    }
    /* A plane over PSB_SCANOUT_MAX (2048x2049 at 32 bpp, 16 MiB and
     * 32 KiB) that fits its framebuffer and object refuses before any allocation. */
    {
        u32 src = *slot(PIPEBSRC), stride = *slot(DSPBSTRIDE);
        unsigned int width = console.fb.width, height = console.fb.height;
        console.fb.width = 2048;
        console.fb.height = 2049;
        console.fb.pitches[0] = 2048 * 4;
        console.object.base.size = (size_t)2048 * 4 * 2049;
        *slot(PIPEBSRC) = 2047U << 16 | 2048U;
        *slot(DSPBSTRIDE) = 2048 * 4;
        kvmalloc_fail = true;
        memset(&s, 0, sizeof(s));
        psb_scanout_take(&crtcs[1].base, &s);
        kvmalloc_fail = false;
        if (s.rows || s.len || !strstr(s.head, " width=2048 height=2049 stride=8192 ") ||
            !strstr(s.head, " bytes=0 note=too-large\n")) {
            fprintf(stderr, "scanout header: %s", s.head);
            fail("a plane over the scanout bound was not refused as too-large");
        }
        console.fb.width = width;
        console.fb.height = height;
        console.fb.pitches[0] = pitch;
        console.object.base.size = (size_t)pitch * 800;
        *slot(PIPEBSRC) = src;
        *slot(DSPBSTRIDE) = stride;
    }
    /* The file: open, reads across the header's end, release; refusals at open. */
    {
        struct inode inode = {.i_private = &crtcs[1].base};
        struct file file = {0};
        struct psb_scanout *f;
        static char got[4096 + 256];
        loff_t pos = 0;
        size_t have = 0;
        ssize_t n;
        int users = (int)owner.poulsback_display_users, depth = entered;
        if (psb_scanout_open(&inode, &file) || !(f = file.private_data))
            fail("the scanout file did not open");
        else {
            n = psb_scanout_read(&file, got, f->head_len - 5, &pos);
            have += n > 0 ? (size_t)n : 0;
            n = psb_scanout_read(&file, got + have, 100, &pos);
            have += n > 0 ? (size_t)n : 0;
            if (have != f->head_len)
                fail("a scanout read across the header's end did not stop at it");
            n = psb_scanout_read(&file, got + have, 4096, &pos);
            have += n > 0 ? (size_t)n : 0;
            if (have != f->head_len + 4096 || memcmp(got, f->head, f->head_len) ||
                memcmp(got + f->head_len, stolen + MODEL_CONSOLE_OFFSET, 4096) ||
                strncmp(f->head, "pipe=B enabled=1 ", 17))
                fail("the scanout file's bytes are not its header and rows");
            pos = (loff_t)(f->head_len + f->len);
            if (psb_scanout_read(&file, got, 16, &pos))
                fail("a scanout read past the rows returned bytes");
            psb_scanout_release(&inode, &file);
        }
        if ((int)owner.poulsback_display_users != users || entered != depth)
            fail("the scanout open left a display user or drm_dev_enter behind");
        owner.poulsback_sleep_prepared = true;
        if (psb_scanout_open(&inode, &file) != -EBUSY)
            fail("the scanout file opened with the display gate closed");
        owner.poulsback_sleep_prepared = false;
        unplugged = true;
        if (psb_scanout_open(&inode, &file) != -ENODEV)
            fail("the scanout file opened on an unplugged device");
        unplugged = false;
        if ((int)owner.poulsback_display_users != users || entered != depth)
            fail("a refused scanout open left a display user or drm_dev_enter behind");
    }
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    for (x = 0; x < front.count; x++)
        for (y = 0; y < PAGE_SIZE; y++)
            front.pages[x]->bytes[y] = (u8)(x * 31 + y * 7 + 1);
    set_config(1, &front, &panel_mode, 0, 0);
    scanout_copying = scanout_tick;
    snprintf(want, sizeof(want),
             "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
             "base=0x%08x source=typed frame_before=%u frame_after=%u base_after=0x%08x same_fb=1 "
             "bytes=4096000 note=ok\n",
             front.fb.pitches[0], poulsback_display_offset(&front.image), frames[1], frames[1] + 1,
             poulsback_display_offset(&front.image));
    {
        int refs = front.fb.refcount;
        unsigned int granted = admissions;
        scanout_header(&crtcs[1].base, &s, want);
        if (front.fb.refcount != refs)
            fail("the scanout left a framebuffer reference behind");
        /* The registers, and the frame count before and after the copy. */
        if (admissions - granted != 3)
            fail("a scanout register read without the SGX source's admission");
    }
    if (resched_calls < 800)
        fail("the scanout copy did not yield between rows");
    for (y = 0; s.rows && y < 800 * 5120; y++) {
        size_t at = (size_t)(y / 5120) * front.fb.pitches[0] + y % 5120;
        if (s.rows[y] != front.pages[at / PAGE_SIZE]->bytes[at % PAGE_SIZE]) {
            fail("the typed image's scanout rows are not its pages' rows");
            break;
        }
    }
    free(s.rows);
    {
        int refs = front.fb.refcount;
        scanout_copying = scanout_flip;
        snprintf(want, sizeof(want),
                 "pipe=B enabled=1 format=0x18000000 bpp=32 width=1280 height=800 stride=%u "
                 "base=0x%08x source=typed frame_before=%u frame_after=%u base_after=0x00100000 "
                 "same_fb=0 bytes=4096000 note=ok\n",
                 front.fb.pitches[0], poulsback_display_offset(&front.image), frames[1], frames[1]);
        scanout_header(&crtcs[1].base, &s, want);
        scanout_unflip();
        free(s.rows);
        if (front.fb.refcount != refs)
            fail("a scanout across a flip left a framebuffer reference behind");
        /* Flipped away and back during the copy: the plane shows the image again, but its
         * client may have drawn into it meanwhile. */
        {
            u32 swaps = to_gma_crtc(&crtcs[1].base)->primary_swaps;
            scanout_away = &console;
            scanout_back = &front;
            scanout_copying = scanout_away_and_back;
            memset(&s, 0, sizeof(s));
            psb_scanout_take(&crtcs[1].base, &s);
            if (to_gma_crtc(&crtcs[1].base)->primary_swaps != swaps + 2 ||
                owner.poulsback_display_owners[1]->shown != &front.fb ||
                !strstr(s.head, " same_fb=0 bytes=4096000 note=ok\n")) {
                fprintf(stderr, "scanout header: %s", s.head);
                fail("a typed image flipped away and back during the copy read as unchanged");
            }
            free(s.rows);
        }
        /* The plane's state keeps the image, but its owner no longer shows it. */
        scanout_copying = scanout_unshow;
        memset(&s, 0, sizeof(s));
        psb_scanout_take(&crtcs[1].base, &s);
        owner.poulsback_display_owners[1]->shown = &front.fb;
        if (!s.len || !strstr(s.head, " same_fb=0 bytes=4096000 note=ok\n")) {
            fprintf(stderr, "scanout header: %s", s.head);
            fail("a typed image its owner stopped showing during the copy read as still shown");
        }
        free(s.rows);
    }
    {
        struct drm_framebuffer *shown = owner.poulsback_display_owners[1]->shown;
        int refs = front.fb.refcount;
        owner.poulsback_display_owners[1]->shown = NULL;
        memset(&s, 0, sizeof(s));
        psb_scanout_take(&crtcs[1].base, &s);
        owner.poulsback_display_owners[1]->shown = shown;
        if (s.rows || !strstr(s.head, " source=none ") || !strstr(s.head, " note=not-shown\n"))
            fail("a typed framebuffer its owner does not show was read");
        if (front.fb.refcount != refs)
            fail("a refused scanout left a framebuffer reference behind");
    }
    set_config(1, &console, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&front.image);
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("the scanout reads left an owner or admission behind");
    typed_free(&front);
    owner.vram_addr = vram;
    stolen_model = vram;
    stolen_model_bytes = sizeof(vram);
    free(stolen);
    free(capture_end(&c));
}
static int crtc_only(bool on);
static int pin_balance(const char *log, u32 offset);
static void atomic_late_vt(const struct panel *panel)
{
    struct buffer console, front;
    struct poulsback_display_owner *o;
    struct capture c, inner;
    unsigned int round, stops;
    char *log;
    capture_begin(&c);
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    console.object.stolen = true; /* fbdev's console (framebuffer.c psbfb_create) */
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    capture_begin(&inner);
    if (set_config(1, &front, &panel_mode, 0, 0) || !(o = owner.poulsback_display_owners[1]))
        fail("the late pipe's first typed show was refused");
    for (round = 0; round < 2; round++) {
        stops = o->stops;
        if (set_config(1, &console, &panel_mode, 0, 0) || owner.poulsback_display_owners[1] != o ||
            !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
            *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET || *slot(DSPBSTRIDE) != console.fb.pitches[0] ||
            planes[1].state->fb != &console.fb || crtcs[1].scanout != &console.fb || o->shown ||
            o->stops != stops + 1 || !front.image.window || !front.image.replaced ||
            front.image.stops != stops)
            fail("fbdev's restore did not show its console on the late pipe after a stop");
        if (set_config_active(1, &console, NULL, 0, 0, false, "set_config") ||
            owner.poulsback_display_owners[1] != o || *slot(PIPEBCONF) & PIPEACONF_ENABLE ||
            crtcs[1].scanout)
            fail("the compositor's disable under fbdev's console on a late pipe was refused");
        if (!round &&
            (set_config(1, &console, &panel_mode, 0, 0) || owner.poulsback_display_owners[1] != o ||
             *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET || !front.image.window ||
             set_config_active(1, &console, NULL, 0, 0, false, "set_config")))
            fail("fbdev's relight of a stopped late pipe was refused while its image was mapped");
        if (set_config(1, &front, &panel_mode, 0, 0) || o->shown != &front.fb ||
            front.image.replaced || *slot(DSPBBASE) != poulsback_display_offset(&front.image))
            fail("the compositor's return did not light the late pipe again");
    }
    if (set_config_active(1, &front, NULL, 0, 0, false, "set_config") ||
        poulsback_display_psb_retire(&front.image) || set_config(1, &console, &panel_mode, 0, 0) ||
        owner.poulsback_display_owners[1])
        fail("the legacy change after the compositor's exit kept the late owner");
    log = capture_end(&inner);
    if (pin_balance(log, MODEL_CONSOLE_OFFSET) != 1 || crtcs[1].scanout != &console.fb)
        fail("the console's pins on a late pipe are unbalanced");
    free(log);
    if (set_config_active(1, &console, NULL, 0, 0, false, "set_config") || crtcs[1].scanout ||
        poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a late pipe's VT switches left an owner, pin or admission behind");
    typed_free(&front);
    free(capture_end(&c));
}
/* A late owner's other shows. A typed flip on the running late pipe
 * (no console, the 128-byte row), a mode change there, a typed show over fbdev's console
 * without the compositor's disable first (a compositor that does not turn its CRTCs off on its
 * return, Weston's or Mutter's full state), in fbdev's mode (made a mode set) and
 * in another, and a second first show after the compositor's exit, each lighting the image
 * asked for; the replaced images retire, and lastclose's finish leaves nothing. A CRTC-only enable
 * beside the idle late owner passes. */
static void atomic_late_shows(const struct panel *panel)
{
    struct buffer console, front[2], small;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    struct drm_atomic_state flip;
    struct capture c;
    unsigned int i;
    capture_begin(&c);
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    for (i = 0; i < 2; i++)
        typed_init(&front[i], &xrgb8888, 1280, 800, i);
    typed_init(&small, &xrgb8888, 1024, 600, 2);
    if (set_config(1, &front[0], &panel_mode, 0, 0) || page_flip(&flip, 1, &front[1]))
        fail("a typed flip on a late pipe was refused");
    pipe_vblank(1);
    flip_put(&flip, 1);
    if (*slot(DSPBBASE) != poulsback_display_offset(&front[1].image) ||
        planes[1].state->fb != &front[1].fb)
        fail("a typed flip on a late pipe did not show its image");
    /* The store's vblank passes while the tail runs on (an overlay
     * load's wait): the event goes out at the arm, not a frame later, and nothing stays
     * armed. */
    overlay_wait_vblank = 1;
    if (page_flip(&flip, 1, &front[0]) || !flip_events[1].sent || vblanks[1].armed)
        fail("a flip whose latch passed in the tail did not send its event at once");
    overlay_wait_vblank = -1;
    flip_put(&flip, 1);
    if (page_flip(&flip, 1, &front[1]) || flip_events[1].sent)
        fail("a typed flip on a late pipe sent its event before its vblank");
    pipe_vblank(1);
    flip_put(&flip, 1);
    /* A typed show in a mode set that stops the pipe is refused: its
     * store would come before the stop, in the old mode. */
    if (set_config_active(1, &small, &small_mode, 0, 0, false, "set_config") != -EINVAL ||
        planes[1].state->fb != &front[1].fb || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a typed mode set that stops a late pipe was admitted");
    if (set_config(1, &small, &small_mode, 0, 0) ||
        *slot(DSPBBASE) != poulsback_display_offset(&small.image) ||
        *slot(DSPBSTRIDE) != small.fb.pitches[0] || *slot(PIPEBSRC) != (1023U << 16 | 599U))
        fail("a mode change on a running late pipe did not show its image");
    pipe_vblank(1);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image) ||
        poulsback_display_psb_retire(&front[1].image))
        fail("the images a late pipe replaced did not retire");
    if (set_config(1, &console, &panel_mode, 0, 0) || crtcs[1].scanout != &console.fb)
        fail("fbdev's restore on a late pipe did not pin its console");
    if (set_config_active(1, &front[0], &panel_mode, 0, 0, false, "set_config") != -EINVAL ||
        planes[1].state->fb != &console.fb || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a typed show over the console in a mode set that stops a late pipe was admitted");
    /* The console's scanout pin goes with the mode set's stop. */
    if (set_config(1, &front[0], &panel_mode, 0, 0) || planes[1].state->fb != &front[0].fb ||
        !crtcs[1].base.state->mode_changed ||
        *slot(DSPBBASE) != poulsback_display_offset(&front[0].image) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || crtcs[1].scanout)
        fail("a typed show over fbdev's console in its mode on a late pipe did not show its image");
    if (set_config(1, &front[0], &small_mode, 0, 0) != -EINVAL)
        fail("a typed mode set off its mode on a late pipe was admitted");
    if (set_config(1, &console, &panel_mode, 0, 0) || planes[1].state->fb != &console.fb)
        fail("fbdev's restore over a late pipe's typed front was refused");
    {
        struct drm_display_mode other = panel_mode;
        other.clock += 1000;
        drm_mode_set_crtcinfo(&other, CRTC_INTERLACE_HALVE_V);
        if (set_config(1, &front[0], &other, 0, 0) || planes[1].state->fb != &front[0].fb ||
            *slot(DSPBBASE) != poulsback_display_offset(&front[0].image) || crtcs[1].scanout)
            fail("a typed mode set over fbdev's console on a late pipe did not show its image");
    }
    if (remove_fb(1, &front[0]) || *slot(PIPEBCONF) & PIPEACONF_ENABLE || crtcs[1].scanout ||
        poulsback_display_psb_retire(&small.image) || poulsback_display_psb_retire(&front[0].image))
        fail(
            "the compositor's exit after a typed mode set over the console left the pipe or an image");
    if (crtc_only(true) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || crtc_only(false))
        fail("a CRTC-only enable beside an idle late owner was refused");
    if (set_config(1, &front[1], &panel_mode, 0, 0) || planes[1].state->fb != &front[1].fb ||
        *slot(DSPBBASE) != poulsback_display_offset(&front[1].image) ||
        set_config_active(1, &front[1], NULL, 0, 0, false, "set_config") ||
        poulsback_display_psb_retire(&front[1].image))
        fail("a late owner's second first show after the exit did not light the pipe");
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a late owner's shows left an owner or admission behind");
    for (i = 0; i < 2; i++)
        typed_free(&front[i]);
    typed_free(&small);
    free(capture_end(&c));
}
/* A late owner beside a console's owner, in one commit. Pipe A runs
 * fbdev's console on the VGA output with a typed show over it (the console's owner); pipe B
 * is lit by its first typed show in a mode set (the late owner). A failed writer on pipe A's
 * plane, after both owners exist, undoes both provisional owners (see
 * atomic_first_show_abort_over_console: the console's owner too, with the typed image
 * prepare_fb mapped, its console pin, reference and power), so a changed legacy commit
 * then passes; the same commit then passes and each pipe shows its image. */
static void atomic_late_two_pipes(const struct panel *panel)
{
    struct buffer console, other, front_a, front_b;
    int pins, refs, power;
    unsigned int users;
    struct dma_fence failed = {.signaled = true, .error = -EINVAL};
    struct drm_atomic_state s;
    struct capture c;
    unsigned int k;
    int ret;
    capture_begin(&c);
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    typed_init(&front_a, &xrgb8888, 1280, 800, 0);
    typed_init(&front_b, &xrgb8888, 1280, 800, 1);
    if (set_config_vga(&console) || !(*slot(PIPEACONF) & PIPEACONF_ENABLE))
        fail("the console on pipe A's VGA output was refused");
    pins = console.object.poulsback_display_pins, refs = console.fb.refcount, power = power_refs;
    users = owner.poulsback_display_users;
    for (k = 0; k < 2; k++) {
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 0);
        add_plane(&s, 0);
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 0);
        *s.planes[0].new_state = (struct drm_plane_state){
            .fb = &front_a.fb, .crtc = &crtcs[0].base, .fence = k ? NULL : &failed};
        s.crtcs[1].new_state->mode = panel_mode;
        s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = true;
        *s.planes[1].new_state =
            (struct drm_plane_state){.fb = &front_b.fb, .crtc = &crtcs[1].base};
        s.connectors[0].new_state->crtc = &crtcs[1].base;
        ret = commit(&s);
        event("two_pipes", ret);
        if (!k && (ret != -EINVAL || owner.poulsback_display_owners[1] || front_b.image.window ||
                   *slot(PIPEBCONF) & PIPEACONF_ENABLE || *slot(DSPABASE) != MODEL_CONSOLE_OFFSET))
            fail("a failed writer on pipe A left pipe B's late owner or changed a pipe");
        if (!k && (owner.poulsback_display_owners[0] || front_a.image.window ||
                   console.object.poulsback_display_pins != pins || console.fb.refcount != refs ||
                   power_refs != power || owner.poulsback_display_users != users))
            fail("a failed first typed show kept its console owner, mapping, pin or power");
        if (!k) {
            /* The console's mode or base may change again (the owner window is gone). */
            buffer_init(&other, &xrgb8888, 1280, 800, 0x04000000U, false);
            if (set_config_vga(&other) || *slot(DSPABASE) != 0x04000000U ||
                set_config_vga(&console) || *slot(DSPABASE) != MODEL_CONSOLE_OFFSET)
                fail("a changed legacy commit after a failed first typed show was refused");
        }
    }
    if (ret || !owner.poulsback_display_owners[0] || !owner.poulsback_display_owners[1] ||
        !owner.poulsback_display_owners[0]->legacy ||
        console.object.poulsback_display_pins != pins + 1 ||
        owner.poulsback_display_owners[1]->legacy ||
        *slot(DSPABASE) != poulsback_display_offset(&front_a.image) ||
        *slot(DSPBBASE) != poulsback_display_offset(&front_b.image) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a console's owner and a late owner in one commit did not show their images");
    if (remove_fb(1, &front_b) || remove_fb(0, &front_a) ||
        *slot(DSPABASE) != MODEL_CONSOLE_OFFSET || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("the compositor's exit did not return pipe A's console and stop pipe B");
    pipe_vblank(0);
    pipe_vblank(0);
    if (poulsback_display_psb_retire(&front_a.image) ||
        poulsback_display_psb_retire(&front_b.image))
        fail("the two pipes' images did not retire");
    poulsback_display_psb_finish(&owner.dev);
    if (console.object.poulsback_display_pins != pins)
        fail("the console's owner went without giving its pin back");
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("two pipes' owners left an owner or admission behind");
    typed_free(&front_a);
    typed_free(&front_b);
    free(capture_end(&c));
}

/* IN_FENCE_FD: a client's fence on a typed show replaces the BO's implicit
 * WRITE fence, and a blocking commit waits for a fence on a legacy
 * framebuffer too. */
static void atomic_in_fences(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, other, front;
    struct dma_fence client = {0}, implicit = {0}, legacy = {0};
    struct capture c;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    resv_write_fence = &implicit;
    atomic_primary(&s, 1, &front);
    s.planes[1].new_state->fence = &client;
    if (commit_flags(&s, false, false) || planes[1].state->fb != &front.fb)
        fail("a typed show with an IN_FENCE_FD was refused");
    resv_write_fence = NULL;
    if (client.waits != 1 || implicit.waits)
        fail("a typed show waited for the implicit fence instead of the client's");
    atomic_finish(&console, &front);
    typed_free(&front);
    buffer_init(&other, &xrgb8888, 1280, 800, 0x04000000U, false);
    atomic_primary(&s, 1, &other);
    s.planes[1].new_state->fence = &legacy;
    if (commit_flags(&s, false, false) || planes[1].state->fb != &other.fb)
        fail("a legacy plane change with an IN_FENCE_FD was refused");
    if (legacy.waits != 1)
        fail("a blocking commit did not wait for a legacy framebuffer's IN_FENCE_FD");
    set_config(1, &console, &panel_mode, 0, 0);
    free(capture_end(&c));
}

/* A typed show whose BO has two writers: dma-resv.c's singleton is a
 * dma_fence_array, which carries a failed writer's error only with its
 * signalling enabled. A nonblocking flip only looks at it, so prepare_fb
 * enables it: a writer killed with its client (-ESRCH) refuses the show
 * from a nonblocking and a blocking commit; one lost with the GPU (-EIO) is
 * shown (the loss rule). Otherwise the nonblocking flip would show the
 * half-written buffer. */
static void atomic_writer_array(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2];
    struct dma_fence done = {.signaled = true}, killed = {0}, lost = {0};
    struct capture c;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    dma_fence_set_error(&killed, -ESRCH);
    dma_fence_signal(&killed);
    resv_writers[0] = &done;
    resv_writers[1] = &killed;
    resv_writers_array.enabled = false;
    atomic_primary(&s, 1, &front[1]);
    ret = commit_flags(&s, false, true);
    if (ret != -ESRCH || planes[1].state->fb != &front[0].fb)
        fail("a nonblocking flip showed a buffer whose second writer was killed");
    resv_writers_array.enabled = false;
    atomic_primary(&s, 1, &front[1]);
    if (commit_flags(&s, false, false) != -ESRCH || planes[1].state->fb != &front[0].fb)
        fail("a blocking show took a buffer whose second writer was killed");
    dma_fence_set_error(&lost, -EIO);
    dma_fence_signal(&lost);
    resv_writers[1] = &lost;
    resv_writers_array.enabled = false;
    atomic_primary(&s, 1, &front[1]);
    if (commit_flags(&s, false, false) || planes[1].state->fb != &front[1].fb)
        fail("a buffer whose writer was lost with the GPU was not shown");
    resv_writers[0] = resv_writers[1] = NULL;
    pipe_vblank(1);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the front replaced after the refused shows did not retire");
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}

/* OUT_FENCE_PTR: a typed store that found the pipe off (its record
 * consistent, the new framebuffer the front at the next pipe-on; the owner is
 * not held): the event is sent and the client's fence signals with -ENOLINK
 * (-EIO is kept for a front that is not the new framebuffer or unknown). */
static void atomic_out_fence_unknown(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2];
    struct dma_fence out = {0};
    struct drm_pending_vblank_event e = {.base = {.fence = &out}};
    struct capture c;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    pipe_found_off = true;
    *slot(PIPEBCONF) &= ~PIPEACONF_ENABLE;
    atomic_primary(&s, 1, &front[1]);
    s.crtcs[1].new_state->event = &e;
    commit_flags(&s, false, false);
    pipe_found_off = false;
    if (!e.sent || !out.signaled || out.error != -ENOLINK)
        fail("a pipe-off store's out-fence did not signal -ENOLINK");
    /* The next scenario's reset drops the model, and the buffers stay pinned. */
    free(capture_end(&c));
}

/* A held owner (a store of unknown outcome; HOLD) takes no legacy change
 * either: a late owner under fbdev's console, held, refuses a legacy page
 * flip and a legacy mode change with nothing written, as it refuses a typed
 * show. */
static void atomic_held_legacy(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front, other;
    struct poulsback_display_owner *o = NULL;
    struct capture c;
    u32 base;
    capture_begin(&c);
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    console.object.stolen = true;
    buffer_init(&other, &xrgb8888, 1280, 800, 0x04000000U, false);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    if (set_config(1, &front, &panel_mode, 0, 0) || !(o = owner.poulsback_display_owners[1]) ||
        set_config(1, &console, &panel_mode, 0, 0) || owner.poulsback_display_owners[1] != o)
        fail("the late owner under fbdev's console was not set up");
    if (o)
        o->held = true;
    base = *slot(DSPBBASE);
    if (!page_flip(&s, 1, &other))
        fail("a legacy page flip passed on a held owner's pipe");
    if (!set_config(1, &other, &panel_mode, 0, 0))
        fail("a legacy mode change passed on a held owner's pipe");
    if (*slot(DSPBBASE) != base || planes[1].state->fb != &console.fb)
        fail("a held owner's pipe got a legacy base");
    /* The owner stays held for the boot: the next scenario's reset drops the
     * model, and the buffers stay pinned. */
    free(capture_end(&c));
}

/* A blocking typed commit with a client's event completes at the latching
 * vblank, as a page flip: the event and its out-fence come with the vblank
 * after the store, and the replaced framebuffer's reference goes then.
 * setup_commit's own event stays as it was. */
static void atomic_blocking_latch(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2];
    struct dma_fence out = {0};
    struct drm_pending_vblank_event e = {.base = {.fence = &out}};
    struct capture c;
    int refs;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    refs = front[0].fb.refcount;
    atomic_primary(&s, 1, &front[1]);
    s.crtcs[1].new_state->event = &e;
    if (commit_flags(&s, false, false) || planes[1].state->fb != &front[1].fb)
        fail("a blocking typed commit with an out-fence was refused");
    if (e.sent || out.signaled || front[0].fb.refcount != refs || !s.refs)
        fail("a blocking typed commit completed before its latch");
    pipe_vblank(1);
    if (!e.sent || !out.signaled || out.error || front[0].fb.refcount != refs - 1 || s.refs ||
        vblanks[1].refs)
        fail("a blocking typed commit did not complete at its latch");
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the replaced front did not retire two frames after its successor's store");
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}

/* An overlay load that failed (poulsback_overlay_commit_on's
 * result), or an off that did (poulsback_overlay_commit_off's), reports on its
 * CRTC's out-fence, signalled once with the error: an overlay-only update's
 * event, which the tail sends, and the event a simultaneous typed primary
 * flip's latch took, sent at that latch. A load that completes keeps a
 * successful fence. */
static void atomic_overlay_out_fence_result(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2];
    struct dma_fence out;
    struct drm_pending_vblank_event e;
    struct capture c;
    unsigned int k;
    capture_begin(&c);
    atomic_console(panel, &console);
    for (k = 0; k < 3; k++) {
        out = (struct dma_fence){0};
        e = (struct drm_pending_vblank_event){.base = {.fence = &out}};
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 1);
        s.crtcs[1].new_state->event = &e;
        overlay_on_error = k == 0 ? -EIO : 0;
        overlay_off_error = k == 2 ? -EIO : 0;
        overlay_on_pipe = overlay_off_pipe = 1;
        if (commit_flags(&s, false, false))
            fail("an overlay-only update was refused");
        overlay_on_error = overlay_off_error = 0;
        /* A client's event on an active CRTC waits for the next vblank. */
        if (e.sent || out.signaled || vblanks[1].refs != 1)
            fail("an overlay-only update's event went before the next vblank");
        pipe_vblank(1);
        if (!e.sent || out.signals != 1 || out.error != (k == 1 ? 0 : -EIO))
            fail(k == 0   ? "a failed overlay load signalled its out-fence as a success"
                 : k == 1 ? "a loaded overlay's out-fence did not signal success once"
                          : "a failed overlay off signalled its out-fence as a success");
    }
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    out = (struct dma_fence){0};
    e = (struct drm_pending_vblank_event){.base = {.fence = &out}};
    atomic_primary(&s, 1, &front[1]);
    s.crtcs[1].new_state->event = &e;
    overlay_on_error = -EIO;
    overlay_on_pipe = 1;
    if (commit_flags(&s, false, false) || planes[1].state->fb != &front[1].fb)
        fail("a typed flip beside a failed overlay load was refused");
    overlay_on_error = 0;
    if (e.sent || out.signaled)
        fail("a typed flip's event went before its latch");
    pipe_vblank(1);
    if (!e.sent || out.signals != 1 || out.error != -EIO)
        fail("a typed flip's latch signalled a failed overlay load as a success");
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the replaced front did not retire");
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}

/* A blocking legacy base change or full mode set pins its new
 * framebuffer before the swap. A refused pin (GTT space, backing pages) fails
 * the commit with the old plane state, scanout pin, power and every display
 * register unchanged; success keeps the programmed addresses and moves the
 * scanout pin to the new framebuffer (two pins, the preparation's and the
 * scanout's; two unpins, the preparation's and the replaced scanout's). */
static void blocking_legacy_pin_failure_is_atomic(const struct panel *panel)
{
    struct buffer console, other;
    struct drm_display_mode small = user_mode(1024, 600);
    struct capture c;
    unsigned int k;
    capture_begin(&c);
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 800, 0, false);
    buffer_init(&other, &xrgb8888, 1280, 800, 0x08000000U, false);
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("legacy pin setup: the console was refused");
    for (k = 0; k < 2; k++) {
        const struct drm_display_mode *mode = k ? &small : &panel_mode;
        const int pins = pin_calls, unpins = unpin_calls, power = power_refs;
        struct drm_framebuffer *scanout = crtcs[1].scanout;
        memcpy(reg_before, reg_model, sizeof(reg_model));
        pin_error = -ENOSPC;
        if (set_config(1, &other, mode, 0, 0) != -ENOSPC)
            fail(k ? "a full legacy mode set ignored a refused framebuffer pin"
                   : "a legacy base change ignored a refused framebuffer pin");
        pin_error = 0;
        if (planes[1].state->fb != &console.fb || crtcs[1].scanout != scanout ||
            pin_calls != pins + 1 || unpin_calls != unpins || power_refs != power ||
            memcmp(reg_before, reg_model, sizeof(reg_model)))
            fail("a refused legacy pin swapped the state, moved a pin or wrote the display");
    }
    for (k = 0; k < 2; k++) {
        const int pins = pin_calls, unpins = unpin_calls, power = power_refs;
        if (set_config(1, k ? &console : &other, k ? &panel_mode : &small, 0, 0) ||
            *slot(DSPBBASE) != (k ? 0 : 0x08000000U) ||
            crtcs[1].scanout != (k ? &console.fb : &other.fb) || pin_calls - pins != 2 ||
            unpin_calls - unpins != 2 || power_refs != power)
            fail("a legacy commit did not move one scanout pin to its framebuffer");
    }
    free(capture_end(&c));
}

/* A store's event, out-fence and release share one latch target.
 * The hardware passing that vblank between psb_flip_arm's own count test and
 * drm_crtc_arm_vblank_event's sample armed the event a frame late while the
 * release (and the commit's cleanup) ran at the target. Now the event goes at
 * the target, before the cleanup; also when the target was already reached
 * before the arm (the tail ran past it), and with two pipes' releases under
 * one holder, whose cleanup runs once, after both events. */
static void atomic_latch_single_target(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[3];
    struct dma_fence out = {0};
    struct drm_pending_vblank_event e = {.base = {.fence = &out}};
    struct capture c;
    unsigned int done, k;
    u64 target;
    capture_begin(&c);
    atomic_console(panel, &console);
    for (k = 0; k < 3; k++)
        typed_init(&front[k], &xrgb8888, 1280, 800, k);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    for (k = 1; k < 3; k++) {
        e = (struct drm_pending_vblank_event){.base = {.fence = &out}};
        out = (struct dma_fence){0};
        target = vblanks[1].count + 1;
        done = cleanup_done_calls;
        atomic_primary(&s, 1, &front[k]);
        s.crtcs[1].new_state->event = &e;
        if (k == 1)
            arm_hw_vblank[1] = true; /* between the arm's two samples */
        else
            overlay_wait_vblank = 1; /* the tail runs past the latch */
        if (commit_flags(&s, false, false) || planes[1].state->fb != &front[k].fb)
            fail("a blocking typed commit with an out-fence was refused");
        overlay_wait_vblank = -1;
        if (vblanks[1].count != target)
            fail("latch model: the hardware did not reach the target");
        pipe_vblank_irq(1); /* the vblank's interrupt, after the event lock */
        if (!e.sent || e.sent_count != target || !out.signaled || out.error ||
            e.sent_cleanups != done || cleanup_done_calls != done + 1 || vblanks[1].armed ||
            vblanks[1].refs || s.refs)
            fail(k == 1 ? "a vblank between the arm's samples sent the event late or after cleanup"
                        : "a latch reached before the arm sent the event late or after cleanup");
    }
    pipe_vblank(1);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image) ||
        poulsback_display_psb_retire(&front[1].image))
        fail("the replaced fronts did not retire");
    atomic_finish(&console, &front[2]);
    for (k = 0; k < 3; k++)
        typed_free(&front[k]);
    free(capture_end(&c));

    /* Two pipes, one holder: gma500's flips of both pipes (VGA on A, the panel
     * on B), pipe A's hardware passing its target between the arm's samples. */
    capture_begin(&c);
    {
        struct buffer a0, a1, b0, b1;
        struct drm_pending_vblank_event *ev = flip_events;
        struct drm_atomic_state flip = {.dev = &owner.dev};
        unsigned int p;
        int ret;
        reset_device(panel);
        buffer_init(&b0, &xrgb8888, 1280, 800, 0x20000, false);
        buffer_init(&b1, &xrgb8888, 1280, 800, 0x40000, false);
        buffer_init(&a0, &xrgb8888, 1280, 800, 0x60000, false);
        buffer_init(&a1, &xrgb8888, 1280, 800, 0x80000, false);
        if (set_config(1, &b0, &panel_mode, 0, 0) || set_config_vga(&a0))
            fail("two-pipe latch setup refused");
        for (p = 0; p < 2; p++) {
            add_crtc(&flip, p);
            add_plane(&flip, p);
            ev[p] = (struct drm_pending_vblank_event){.sent = false};
            flip.crtcs[p].new_state->event = &ev[p];
            flip.planes[p].new_state->fb = p ? &b1.fb : &a1.fb;
            flip.planes[p].new_state->crtc = &crtcs[p].base;
        }
        done = cleanup_done_calls;
        target = vblanks[0].count + 1;
        arm_hw_vblank[0] = true;
        ret = psb_intel_atomic_check(&owner.dev, &flip);
        if (!ret)
            ret = psb_intel_atomic_commit(&owner.dev, &flip, true);
        if (ret)
            fail("a flip of both pipes was refused");
        pipe_vblank_irq(0);
        if (!ev[0].sent || ev[0].sent_count != target || ev[1].sent || cleanup_done_calls != done)
            fail("two-pipe latch: pipe A's event late, or the holder's cleanup before pipe B's");
        pipe_vblank(1);
        if (!ev[1].sent || ev[1].sent_cleanups != done || cleanup_done_calls != done + 1 ||
            vblanks[0].refs || vblanks[1].refs || vblanks[0].armed || vblanks[1].armed)
            fail("two-pipe latch: the holder's cleanup not once after both events");
        flip_put(&flip, 0);
        flip_put(&flip, 1);
        set_config(0, NULL, NULL, 0, 0);
    }
    free(capture_end(&c));
}

/* A connector property in TEST_ONLY or a refused commit changes nothing; the
 * commit's tail applies it. */
static void atomic_properties(const struct panel *panel)
{
    static struct drm_property backlight = {.name = "backlight"};
    static struct drm_object_properties props = {1, {&backlight}, {40}};
    struct drm_atomic_state s;
    struct capture c, inner;
    char *log;
    int ret;
    capture_begin(&c);
    reset_device(panel);
    props.values[0] = 40;
    lvds_connector.dev = &owner.dev;
    lvds_connector.base.properties = &props;
    owner.backlight_property = &backlight;
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_connector(&s, 0);
    capture_begin(&inner);
    ret = psb_intel_lvds_atomic_set_property(&lvds_connector, s.connectors[0].new_state, &backlight,
                                             66);
    if (!ret)
        ret = commit_flags(&s, true, false);
    log = capture_end(&inner);
    if (ret || strstr(log, "backlight") || props.values[0] != 40)
        fail("a TEST_ONLY backlight property reached the panel or the store");
    free(log);
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_connector(&s, 0);
    capture_begin(&inner);
    ret = psb_intel_lvds_atomic_set_property(&lvds_connector, s.connectors[0].new_state, &backlight,
                                             66);
    if (!ret)
        ret = commit_flags(&s, false, false);
    log = capture_end(&inner);
    if (ret || !strstr(log, "backlight 66") || props.values[0] != 66)
        fail("a committed backlight property was not applied");
    free(log);
    /* A property the hardware refuses fails the commit, and the store keeps
     * the value that was sent. */
    s = (struct drm_atomic_state){.dev = &owner.dev};
    vga_connector.base.properties = &props;
    add_connector(&s, 1);
    sdvo_set_result = -EIO;
    ret = psb_intel_sdvo_atomic_set_property(&vga_connector, s.connectors[1].new_state, &backlight,
                                             77);
    if (!ret)
        ret = commit_flags(&s, false, false);
    sdvo_set_result = 0;
    if (ret != -EIO || props.values[0] != 66)
        fail("an SDVO property the hardware refused did not fail the commit");
    vga_connector.base.properties = NULL;
    lvds_connector.base.properties = &psb_lvds_props;
    owner.backlight_property = NULL;
    free(capture_end(&c));
}

/* The legacy back while a nonblocking typed flip is swapped but its work has
 * not run: the check answers from the states, not from the owner's shown
 * framebuffer, which only the tail updates (refusing with EOPNOTSUPP there
 * would make fb_release's remove_fb WARN). TEST_ONLY of the primary
 * disable and RMFB's legacy back pass; the commit waits for the flip. */
static int back_during_flip, back_commit_during_flip;
static void test_only_back(void)
{
    struct drm_atomic_state s;
    atomic_primary(&s, 1, NULL);
    back_during_flip = commit_flags(&s, true, false);
    /* The fixture's commit has no dependency wait (the kernel's waits for
     * the flip first): the commit's own check of the shown framebuffer
     * refuses the back before its swap. */
    atomic_primary(&s, 1, NULL);
    back_commit_during_flip = commit_flags(&s, false, false);
    /* Admitted, it would swap the state under the queued flip's work: stop
     * here, on the assertion, rather than in that work. */
    if (back_commit_during_flip != -EBUSY) {
        fail(
            "the commit's check of the shown framebuffer admitted the console's return during a flip");
        fprintf(stderr, "%u failures\n", failures);
        exit(1);
    }
}
static void atomic_back_during_flip(const struct panel *panel)
{
    struct drm_atomic_state s, flip;
    struct buffer console, front[2];
    struct capture c;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    defer_work = true;
    back_during_flip = 1;
    while_flip_queued = test_only_back;
    if (page_flip(&flip, 1, &front[1]))
        fail("a nonblocking typed flip was refused");
    while_flip_queued = NULL;
    defer_work = false;
    if (back_during_flip)
        fail("TEST_ONLY of the console's return refused while a flip's work is pending");
    if (back_commit_during_flip != -EBUSY || planes[1].state->fb != &front[1].fb)
        fail("a legacy back before the flip's store was not refused by its commit");
    pipe_vblank(1);
    flip_put(&flip, 1);
    atomic_primary(&s, 1, NULL);
    if (commit_flags(&s, false, false) || planes[1].state->fb != &console.fb)
        fail("an atomic primary disable did not show the console");
    pipe_vblank(1);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the flip's replaced front did not retire");
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}

/* A nonblocking flip to the typed framebuffer already shown (an atomic client re-committing its
 * buffer: wlroots as fullscreen scan-out starts) is a flip without a store: no register line, the
 * event at the next vblank and both vblank references back, the image kept. A
 * second one before that vblank waits (EBUSY), and a real flip after it shows and retires as
 * ever. */
static void atomic_same_flip(const struct panel *panel)
{
    struct drm_atomic_state s, flip;
    struct buffer console, front[2];
    struct dma_fence writer = {0};
    struct capture c, inner;
    char *log, *hw;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    /* The shown BO's writer: the no-op flip's event follows it. */
    resv_write_fence = &writer;
    capture_begin(&inner);
    if (page_flip(&flip, 1, &front[0]))
        fail("a nonblocking flip to the shown typed framebuffer was refused");
    log = capture_end(&inner);
    resv_write_fence = NULL;
    if (writer.waits != 1)
        fail("a flip to the shown framebuffer did not wait for its writer");
    hw = hardware_lines(log);
    if (*hw || flip_events[1].sent || planes[1].state->fb != &front[0].fb)
        fail("a flip to the shown framebuffer stored or completed before its vblank");
    free(hw);
    free(log);
    {
        struct drm_atomic_state again;
        if (page_flip(&again, 1, &front[0]) != -EBUSY)
            fail("a second flip before the first's vblank did not wait");
    }
    pipe_vblank(1);
    flip_put(&flip, 1);
    if (vblanks[1].refs || !poulsback_display_psb_retire(&front[0].image))
        fail("a flip to the shown framebuffer kept a vblank reference or retired its image");
    if (page_flip(&flip, 1, &front[1]) || planes[1].state->fb != &front[1].fb)
        fail("a flip after the no-op flip was refused");
    pipe_vblank(1);
    flip_put(&flip, 1);
    pipe_vblank(1);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the front replaced after the no-op flip did not retire");
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}

/* An atomic ACTIVE 0 under a typed front stops the pipe with gma500's
 * own DPMS-off sequence; the images replaced before the stop retire at its
 * witness (PIPECONF only), ACTIVE 1 starts it again, a primary disable with
 * ACTIVE 0 stores the console first, and a typed mode set shows its image in
 * the new mode. */
/* The panel a legacy DPMS off blanked under a typed front (the CRTC stays
 * active): an atomic commit without ALLOW_MODESET that carries the primary
 * plane and the panel's connector (a property change) leaves it off;
 * X's wake by SETCRTC of its front still
 * turns it on, without a mode set. */
static void atomic_dpms_wake(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front;
    struct capture c;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    set_config(1, &front, &panel_mode, 0, 0);
    connector_dpms(DRM_MODE_DPMS_OFF);
    if (crtcs[1].panel_dpms != DRM_MODE_DPMS_OFF || !crtcs[1].base.state->active)
        fail("DPMS off under a typed front did not blank the panel with the pipe running");
    atomic_primary(&s, 1, &front);
    add_connector(&s, 0);
    ret = commit_flags(&s, false, false);
    if (ret || lvds_connector.dpms != DRM_MODE_DPMS_OFF || crtcs[1].panel_dpms != DRM_MODE_DPMS_OFF)
        fail("an atomic plane commit with the panel's connector turned the blanked panel on");
    if (set_config(1, &front, &panel_mode, 0, 0) || lvds_connector.dpms != DRM_MODE_DPMS_ON ||
        crtcs[1].panel_dpms != DRM_MODE_DPMS_ON)
        fail("X's SETCRTC of its front did not wake the blanked panel");
    atomic_finish(&console, &front);
    typed_free(&front);
    free(capture_end(&c));
}

static void atomic_dpms_idle(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2], small;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    unsigned int i;
    int ret;
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    typed_init(&small, &xrgb8888, 1024, 600, 2);
    scenario(panel, "dpms idle: front 0, then front 1 (front 0 replaced)");
    set_config(1, &front[0], &panel_mode, 0, 0);
    set_config(1, &front[1], &panel_mode, 0, 0);
    scenario(panel, "dpms idle: atomic ACTIVE 0 under front 1 (the pipe stops, the witness)");
    ret = set_config_active(1, &front[1], &panel_mode, 0, 0, false, "atomic_active");
    if (ret || crtcs[1].base.state->active || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("an atomic ACTIVE 0 under a typed front did not stop the pipe");
    scenario(panel, "dpms idle: front 0 retires at the stop");
    ret = poulsback_display_psb_retire(&front[0].image);
    event("retire", ret);
    if (ret)
        fail("an image replaced before the stop did not retire at its witness");
    {
        /* A nonblocking commit of the front already shown on the stopped pipe (no event: the
         * CRTC is off) changes nothing. */
        struct capture quiet;
        char *log, *hw;
        capture_begin(&quiet);
        atomic_primary(&s, 1, &front[1]);
        ret = commit_flags(&s, false, true);
        log = capture_end(&quiet);
        hw = hardware_lines(log);
        if (ret || *hw || crtcs[1].base.state->active || planes[1].state->fb != &front[1].fb)
            fail("a nonblocking same-front commit on the stopped pipe was refused or stored");
        free(hw);
        free(log);
    }
    scenario(panel, "dpms idle: atomic ACTIVE 1 under front 1");
    ret = set_config_active(1, &front[1], &panel_mode, 0, 0, true, "atomic_active");
    if (ret || !crtcs[1].base.state->active ||
        *slot(DSPBBASE) != poulsback_display_offset(&front[1].image))
        fail("an atomic ACTIVE 1 under a typed front did not show it");
    scenario(panel, "dpms idle: ACTIVE 0 with FB_ID 0 (the console stored, then the stop)");
    atomic_primary(&s, 1, NULL);
    s.crtcs[1].new_state->active = false;
    ret = commit(&s);
    event("atomic_commit", ret);
    if (ret || crtcs[1].base.state->active || planes[1].state->fb != &console.fb)
        fail("ACTIVE 0 with the primary plane off did not stop the pipe on the console");
    ret = poulsback_display_psb_retire(&front[1].image);
    event("retire", ret);
    if (ret)
        fail("the front the console replaced before the stop did not retire");
    scenario(panel, "dpms idle: typed front 0 on the stopped pipe (refused)");
    atomic_primary(&s, 1, &front[0]);
    ret = commit(&s);
    event("atomic_commit", ret);
    if (ret != -EINVAL)
        fail("a typed store on a stopped pipe was admitted");
    scenario(panel, "dpms idle: ACTIVE 1 with typed front 0");
    atomic_primary(&s, 1, &front[0]);
    s.crtcs[1].new_state->active = true;
    ret = commit(&s);
    event("atomic_commit", ret);
    if (ret || !crtcs[1].base.state->active || planes[1].state->fb != &front[0].fb ||
        *slot(DSPBBASE) != poulsback_display_offset(&front[0].image))
        fail("ACTIVE 1 with a typed front did not show it");
    scenario(panel, "dpms idle: typed mode set to 1024x600");
    ret = set_config(1, &small, &small_mode, 0, 0);
    if (ret || *slot(DSPBBASE) != poulsback_display_offset(&small.image) ||
        *slot(PIPEBSRC) != (1023U << 16 | 599U))
        fail("a typed mode set did not show its image in the new mode");
    scenario(panel, "dpms idle: typed mode set back to the panel's mode");
    ret = set_config(1, &front[1], &panel_mode, 0, 0);
    if (ret || *slot(DSPBBASE) != poulsback_display_offset(&front[1].image))
        fail("a typed mode set back did not show its image");
    scenario(panel, "dpms idle: the console back, the replaced images retire");
    set_config(1, &console, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    for (i = 0; i < 2; i++)
        event("retire", poulsback_display_psb_retire(&front[i].image));
    event("retire", poulsback_display_psb_retire(&small.image));
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("the dpms idle scenarios left an owner or admission behind");
    typed_free(&front[0]);
    typed_free(&front[1]);
    typed_free(&small);
}

/* Weston's first commit sets MODE_ID: a first typed show in a mode set
 * over the console on a running pipe takes the console as its owner's legacy framebuffer, as
 * an owner's remode does, and shows its image in the new mode. fbdev's restore at a switch to a
 * text VT shows the console in its own mode while the compositor runs, the compositor relights, a
 * primary disable brings the console back in the new mode, and fbdev's restore sets the console's
 * mode. */
static void atomic_first_show_remode(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, small;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    int ret;
    atomic_console(panel, &console);
    typed_init(&small, &xrgb8888, 1024, 600, 0);
    scenario(panel, "first show remode: 1024x600 over the console");
    ret = set_config(1, &small, &small_mode, 0, 0);
    event("set_config", ret);
    if (ret || !owner.poulsback_display_owners[1] ||
        owner.poulsback_display_owners[1]->legacy != &console.fb ||
        *slot(DSPBBASE) != poulsback_display_offset(&small.image) ||
        *slot(PIPEBSRC) != (1023U << 16 | 599U) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a first typed show in a mode set over the console did not show it in the new mode");
    /* The console's return in a mode set that stops the pipe is refused, nothing written. */
    {
        struct capture c;
        char *log, *hw;
        int stop;
        scenario(panel, "first show remode: the console back in a stop (refused)");
        capture_begin(&c);
        stop = set_config_active(1, &console, &panel_mode, 0, 0, false, "atomic_active");
        log = capture_end(&c);
        hw = hardware_lines(log);
        event("atomic_active", stop);
        if (stop != -EOPNOTSUPP || *hw || planes[1].state->fb != &small.fb ||
            *slot(DSPBBASE) != poulsback_display_offset(&small.image))
            fail("the console's return in a mode set that stops the pipe was admitted or wrote");
        free(log);
        free(hw);
    }
    scenario(panel, "first show remode: fbdev's restore at a text VT, the console's mode");
    ret = set_config(1, &console, &panel_mode, 0, 0);
    event("set_config", ret);
    if (ret || planes[1].state->fb != &console.fb || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
        *slot(PIPEBSRC) != (1279U << 16 | 799U) || !owner.poulsback_display_owners[1])
        fail("fbdev's restore after a first typed mode set did not show the console in its mode");
    ret = poulsback_display_psb_retire(&small.image);
    event("retire", ret);
    if (ret)
        fail("the image fbdev's restore replaced did not retire at the mode set's stop");
    scenario(panel, "first show remode: the compositor's relight in its mode");
    ret = set_config(1, &small, &small_mode, 0, 0);
    event("set_config", ret);
    if (ret || *slot(DSPBBASE) != poulsback_display_offset(&small.image) ||
        *slot(PIPEBSRC) != (1023U << 16 | 599U))
        fail("the compositor's relight after fbdev's restore did not show its image");
    scenario(panel, "first show remode: the primary off brings the console back");
    atomic_primary(&s, 1, NULL);
    ret = commit(&s);
    event("atomic_commit", ret);
    if (ret || planes[1].state->fb != &console.fb ||
        *slot(DSPBBASE) == poulsback_display_offset(&small.image))
        fail("the primary off after a first typed mode set did not bring the console back");
    scenario(panel, "first show remode: fbdev's restore after the exit");
    ret = set_config(1, &console, &panel_mode, 0, 0);
    event("set_config", ret);
    if (ret || *slot(PIPEBSRC) != (1279U << 16 | 799U))
        fail("fbdev's restore after the compositor's exit did not set the console's mode");
    atomic_finish(&console, &small);
    typed_free(&small);
}

/* A console that must cover each mode set of its pipe (psb_fb_covers): one of 1280x600 in a
 * 1024x600 mode. The panel's own 1280x800 is then refused (EINVAL), with nothing written, for the
 * first typed show, for a typed show under the owner that took the console, and for the console's
 * return. The core itself refuses a framebuffer smaller than its source rectangle, so the console
 * returns as the driver brings it back: the primary plane goes off in the commit that sets the
 * mode. Only the console's height refuses: the panel and the pitch take the mode. */
static void atomic_uncovered_remode(const struct panel *panel)
{
    struct buffer console, small, big;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    unsigned int step;
    reset_device(panel);
    buffer_init(&console, &xrgb8888, 1280, 600, MODEL_CONSOLE_OFFSET, false);
    typed_init(&small, &xrgb8888, 1024, 600, 0);
    typed_init(&big, &xrgb8888, 1280, 800, 1);
    if (set_config(1, &console, &small_mode, 0, 0))
        fail("a 1280x600 console in a 1024x600 mode was refused");
    set_frame(1, MODEL_FIRST_FRAME);
    for (step = 0; step < 3; step++) {
        static const char *const names[] = {"the first typed show", "the owner's typed show",
                                            "the console's return"};
        struct buffer *shown = step ? &small : &console;
        struct capture c;
        char title[96], *log, *hw;
        int ret;
        if (step == 1 &&
            (set_config(1, &small, &small_mode, 0, 0) || !owner.poulsback_display_owners[1] ||
             owner.poulsback_display_owners[1]->legacy != &console.fb))
            fail("a typed show in the console's mode did not take the console");
        snprintf(title, sizeof(title), "uncovered remode: %s at 1280x800 (refused)", names[step]);
        scenario(panel, title);
        capture_begin(&c);
        if (step == 2) {
            struct drm_atomic_state s;
            atomic_primary(&s, 1, NULL);
            s.crtcs[1].new_state->mode = panel_mode;
            s.allow_modeset = true;
            ret = commit(&s);
        } else {
            ret = set_config(1, &big, &panel_mode, 0, 0);
        }
        log = capture_end(&c);
        hw = hardware_lines(log);
        event(step == 2 ? "atomic_commit" : "set_config", ret);
        if (ret != -EINVAL || *hw || !owner.poulsback_display_owners[1] != !step ||
            planes[1].state->fb != &shown->fb || *slot(PIPEBSRC) != (1023U << 16 | 599U))
            fail("a mode set the console does not cover was admitted or wrote");
        free(log);
        free(hw);
    }
    if (set_config(1, &console, &small_mode, 0, 0))
        fail("the console's return in its own mode was refused");
    atomic_finish(&console, &small);
    typed_free(&small);
    typed_free(&big);
}

/* The VGA BIOS's text mode on running pipe B (VAIO P: X's
 * vesa fallback, started before the module bound, restored it at its exit):
 * plane words that are not the driver's. */
static void foreign_plane(void)
{
    *slot(DSPBCNTR) = 0x99000000U;
    *slot(DSPBBASE) = 0;
    *slot(DSPBSTRIDE) = 2560;
    *slot(DSPBSIZE) = 399U << 16 | 719U;
    *slot(PIPEBSRC) = 639U << 16 | 399U;
}

/* poulsback_display_psb_plane_audit (a new master, lastclose) marks a running
 * pipe whose plane is not the state's and nothing else; a TEST_ONLY commit
 * reads the mark only; X's first typed show and fbdev's restore over a marked
 * pipe are full mode sets that clear it, and so is DPMS on after a DPMS off
 * that kept the mark; DPMS on of a pipe lit outside the
 * driver while the state had it off stops it first (VGACNTRL) and shows the
 * console with the driver's words. */
static void atomic_foreign_plane(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, wide, front;
    struct capture c;
    char *log, *hw;
    int ret;
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    buffer_init(&wide, &xrgb8888, 1344, 832, MODEL_CONSOLE_OFFSET, false);
    scenario(panel, "foreign plane: the audit of a panned framebuffer marks nothing");
    ret = set_config(1, &wide, &panel_mode, 64, 32);
    poulsback_display_psb_plane_audit(&owner.dev);
    if (ret || owner.poulsback_display_plane_lost[1])
        fail("the audit marked a pipe that shows a framebuffer from its pan");
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("the console did not replace the panned framebuffer");
    scenario(panel, "foreign plane: the audit of the driver's console marks nothing");
    poulsback_display_psb_plane_audit(&owner.dev);
    if (owner.poulsback_display_plane_lost[0] || owner.poulsback_display_plane_lost[1])
        fail("the audit marked a pipe that shows the driver's console");
    scenario(panel, "foreign plane: another base alone is marked, and no owner records it");
    *slot(DSPBBASE) = MODEL_CONSOLE_OFFSET + 0x100000;
    poulsback_display_psb_plane_audit(&owner.dev);
    if (!owner.poulsback_display_plane_lost[1] || owner.poulsback_display_plane_lost[0])
        fail("the audit did not mark a pipe that shows another base");
    owner.poulsback_display_plane_lost[1] = false;
    atomic_primary(&s, 1, &front);
    ret = commit_flags(&s, false, false);
    event("typed show", ret);
    if (ret != -ESTALE || owner.poulsback_display_owners[1])
        fail("a typed show took over a plane that shows another base");
    *slot(DSPBBASE) = MODEL_CONSOLE_OFFSET;
    scenario(panel, "foreign plane: the VGA BIOS's text mode is marked");
    foreign_plane();
    poulsback_display_psb_plane_audit(&owner.dev);
    if (!owner.poulsback_display_plane_lost[1] || owner.poulsback_display_plane_lost[0])
        fail("the audit did not mark the pipe the VGA BIOS reprogrammed");
    scenario(panel, "foreign plane: TEST_ONLY of a typed show touches no hardware");
    capture_begin(&c);
    atomic_primary(&s, 1, &front);
    ret = commit_flags(&s, true, false);
    log = capture_end(&c);
    hw = hardware_lines(log);
    event("test_only", ret);
    if (ret || *hw || owner.poulsback_display_owners[1] || !owner.poulsback_display_plane_lost[1])
        fail("TEST_ONLY of a typed show over a marked pipe did something");
    free(log);
    free(hw);
    scenario(panel, "foreign plane: X's first typed show is a full mode set");
    ret = set_config(1, &front, &panel_mode, 0, 0);
    if (ret || !owner.poulsback_display_owners[1] || owner.poulsback_display_plane_lost[1] ||
        *slot(DSPBBASE) != poulsback_display_offset(&front.image) ||
        *slot(DSPBSTRIDE) != front.fb.pitches[0] || *slot(PIPEBSRC) != (1279U << 16 | 799U) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("X's first typed show over the VGA BIOS's plane was refused or not shown");
    atomic_finish(&console, &front);
    scenario(panel, "foreign plane: fbdev's restore over a marked pipe is a full mode set");
    foreign_plane();
    poulsback_display_psb_plane_audit(&owner.dev);
    ret = set_config(1, &console, &panel_mode, 0, 0);
    if (ret || owner.poulsback_display_plane_lost[1] || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
        *slot(DSPBSTRIDE) != console.fb.pitches[0] || *slot(PIPEBSRC) != (1279U << 16 | 799U))
        fail("fbdev's restore over the VGA BIOS's plane did not show the console");
    scenario(panel, "foreign plane: DPMS off and on of a marked pipe is a full mode set");
    foreign_plane();
    poulsback_display_psb_plane_audit(&owner.dev);
    ret = set_config_active(1, &console, &panel_mode, 0, 0, false, "atomic_active");
    if (ret || !owner.poulsback_display_plane_lost[1] || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("DPMS off of a marked pipe cleared its mark or left it running");
    ret = set_config(1, &console, &panel_mode, 0, 0);
    if (ret || owner.poulsback_display_plane_lost[1] || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
        *slot(DSPBSTRIDE) != console.fb.pitches[0] || *slot(PIPEBSRC) != (1279U << 16 | 799U) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("DPMS on of a marked pipe did not show the console with the driver's words");
    scenario(panel, "foreign plane: DPMS on of a marked pipe lit outside the driver");
    foreign_plane();
    poulsback_display_psb_plane_audit(&owner.dev);
    ret = set_config_active(1, &console, &panel_mode, 0, 0, false, "atomic_active");
    if (ret || !owner.poulsback_display_plane_lost[1])
        fail("DPMS off of a marked pipe cleared its mark");
    *slot(PIPEBCONF) |= PIPEACONF_ENABLE;
    foreign_plane();
    capture_begin(&c);
    ret = set_config(1, &console, &panel_mode, 0, 0);
    log = capture_end(&c);
    hw = hardware_lines(log);
    if (ret || !strstr(hw, "W VGACNTRL") || !strstr(hw, "W B.conf 0x00000000") ||
        strstr(hw, "W B.dpll") < strstr(hw, "W B.conf 0x00000000") ||
        owner.poulsback_display_plane_lost[1] || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
        *slot(DSPBSTRIDE) != console.fb.pitches[0] || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("DPMS on of a marked pipe lit outside the driver did not stop it before its DPLL");
    free(log);
    free(hw);
    scenario(panel, "foreign plane: DPMS on of a pipe lit outside the driver");
    ret = set_config_active(1, &console, &panel_mode, 0, 0, false, "atomic_active");
    if (ret || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("DPMS off did not stop the pipe");
    *slot(PIPEBCONF) |= PIPEACONF_ENABLE;
    foreign_plane();
    capture_begin(&c);
    ret = set_config(1, &console, &panel_mode, 0, 0);
    log = capture_end(&c);
    hw = hardware_lines(log);
    if (ret || !strstr(hw, "W VGACNTRL") || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET ||
        *slot(DSPBSTRIDE) != console.fb.pitches[0] || *slot(PIPEBSRC) != (1279U << 16 | 799U) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("DPMS on of a pipe lit outside the driver did not stop it and show the console");
    free(log);
    free(hw);
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("the foreign plane scenarios left an owner or admission behind");
    typed_free(&front);
}

/* The typed pipe-off writes and reads gma500's own sequence: the hardware
 * lines of an atomic ACTIVE 0 under a typed front are the console front's,
 * plus only the witness's PIPECONF read when images await retirement. */
static char *pipe_off_lines(const struct panel *panel, int typed, bool awaiting)
{
    struct buffer console, front[2];
    struct capture c, inner;
    char *log, *hw;
    unsigned int k;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    if (typed) {
        set_config(1, &front[0], &panel_mode, 0, 0);
        if (awaiting)
            set_config(1, &front[1], &panel_mode, 0, 0);
    }
    capture_begin(&inner);
    set_config_active(1, typed ? &front[awaiting] : &console, &panel_mode, 0, 0, false,
                      "atomic_active");
    log = capture_end(&inner);
    hw = hardware_lines(log);
    free(log);
    set_config_active(1, typed ? &front[awaiting] : &console, &panel_mode, 0, 0, true,
                      "atomic_active");
    set_config(1, &console, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    for (k = 0; k < 2; k++)
        if (front[k].image.window)
            poulsback_display_psb_retire(&front[k].image);
    poulsback_display_psb_finish(&owner.dev);
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
    return hw;
}
/* DSPBASE's value is the image's: the lines compare without it. */
static void base_values_out(char *hw)
{
    char *at = hw;
    while ((at = strstr(at, "B.base"))) {
        char *v = strstr(at, "0x"), *end = strchr(at, '\n');
        if (v && end && v < end)
            memset(v + 2, 'x', 8);
        at += 6;
    }
}
static void atomic_pipe_off_lines(const struct panel *panel)
{
    static const char witness[] = "R B.conf = 0x00000000\n";
    char *legacy = pipe_off_lines(panel, 0, false), *typed = pipe_off_lines(panel, 1, false),
         *awaiting = pipe_off_lines(panel, 1, true), *a = legacy, *b;
    unsigned int extra = 0;
    base_values_out(legacy);
    base_values_out(typed);
    base_values_out(awaiting);
    if (!*legacy || strcmp(legacy, typed))
        fail("a typed pipe-off's register lines differ from the console front's");
    for (b = awaiting; *b;) {
        size_t n = strcspn(b, "\n") + 1;
        if (!strncmp(a, b, n)) {
            a += n;
        } else if (!strncmp(b, witness, strlen(witness))) {
            extra++;
        } else {
            fail("a typed pipe-off with images to retire differs from gma500's sequence");
            break;
        }
        b += n;
    }
    if (*a || extra != 1)
        fail("a typed pipe-off with images to retire adds more than its PIPECONF read");
    free(legacy);
    free(typed);
    free(awaiting);
}

/* The witness where PIPECONF's state bit works (Oak Trail's records: set while
 * the pipe runs, clear after it stops), and where it stays set: the owner is
 * held, nothing is unmapped. TEST_ONLY of the
 * stop answers as the commit, with nothing written. */
static void atomic_pipe_state_witness(const struct panel *panel)
{
    struct buffer console, front[2];
    struct capture c, inner;
    unsigned int k;
    char *log, *hw;
    int ret;
    capture_begin(&c);
    for (k = 1; k <= 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front[0], &xrgb8888, 1280, 800, 0);
        typed_init(&front[1], &xrgb8888, 1280, 800, 1);
        model_pipe_state = k;
        *slot(PIPEBCONF) |= PIPEACONF_PIPE_STATE; /* the running pipe's */
        set_config(1, &front[0], &panel_mode, 0, 0);
        set_config(1, &front[1], &panel_mode, 0, 0);
        {
            struct drm_atomic_state s = {.dev = &owner.dev};
            add_crtc(&s, 1);
            s.crtcs[1].new_state->active = false;
            capture_begin(&inner);
            ret = commit_flags(&s, true, false);
            log = capture_end(&inner);
            hw = hardware_lines(log);
            if (ret || *hw)
                fail("TEST_ONLY of a typed pipe-off refused it or did something");
            free(hw);
            free(log);
        }
        ret = set_config_active(1, &front[1], &panel_mode, 0, 0, false, "atomic_active");
        model_pipe_state = 0;
        if (ret)
            fail("a typed pipe-off was refused");
        ret = poulsback_display_psb_retire(&front[0].image);
        if (k == 1 && ret)
            fail("PIPECONF's state bit clear after the stop did not retire the image");
        if (k == 2 && (ret != -EIO || !front[0].image.window))
            fail("PIPECONF's state bit still set after the stop unmapped an image");
        /* The dump of an enabled pipe with a sticky FIFO
         * underrun clears it (W1C) for a live owner (k 1) and only reads it
         * for the held one (k 2). */
        {
            struct seq_file file = {&owner.dev};
            u32 conf = *slot(PIPEBCONF), stat = *slot(PIPEBSTAT);
            bool cleared;
            *slot(PIPEBCONF) = conf | PIPEACONF_ENABLE;
            *slot(PIPEBSTAT) = stat | PIPE_FIFO_UNDERRUN;
            capture_begin(&inner);
            file.private = &owner.dev;
            psb_display_show(&file, NULL);
            log = capture_end(&inner);
            cleared = strstr(log, "W B.status") != NULL;
            if (!strstr(log, "R B.status") || cleared != (k == 1))
                fail(k == 1 ? "the dump left a live pipe's underrun"
                            : "the dump cleared a held owner's underrun");
            free(log);
            *slot(PIPEBCONF) = conf;
            *slot(PIPEBSTAT) = stat;
        }
        if (k == 1) {
            set_config_active(1, &front[1], &panel_mode, 0, 0, true, "atomic_active");
            set_config(1, &console, &panel_mode, 0, 0);
            pipe_vblank(1);
            pipe_vblank(1);
            poulsback_display_psb_retire(&front[1].image);
            poulsback_display_psb_finish(&owner.dev);
            typed_free(&front[0]);
            typed_free(&front[1]);
        }
        /* k == 2: the owner stays held for the boot; the next reset drops
         * the model, and the buffers stay pinned. */
    }
    free(capture_end(&c));
}

/* A mode set (another mode, a new typed front) while a replaced front awaits
 * its stop's witness, on a Poulsbo pipe whose stop does not take (PIPECONF's
 * ENABLE stays set, no state bit): the witness holds the owner, and the tail
 * stores nothing on that pipe after it, no DSPSTRIDE, DSPCNTR or DSPBASE of
 * the new image; the shown image stays the owner's. */
static void atomic_unstopped_enable_store(const struct panel *panel)
{
    struct drm_display_mode other = user_mode(1024, 600);
    struct buffer console, front[3];
    struct capture c, inner;
    char *log, *tail;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    typed_init(&front[2], &xrgb8888, 1024, 600, 2);
    set_config(1, &front[0], &panel_mode, 0, 0);
    set_config(1, &front[1], &panel_mode, 0, 0);
    model_enable_stuck = PIPEBCONF;
    capture_begin(&inner);
    set_config(1, &front[2], &other, 0, 0);
    log = capture_end(&inner);
    model_enable_stuck = 0;
    tail = strstr(log, "pipe 1 not stopped");
    if (!tail || strstr(tail, "W B.stride") || strstr(tail, "W B.cntr") ||
        strstr(tail, "W B.base") || !owner.poulsback_display_owners[1] ||
        !owner.poulsback_display_owners[1]->held ||
        owner.poulsback_display_owners[1]->shown != &front[1].fb || !front[0].image.window)
        fail("a mode set stored a typed image on a pipe whose stop no witness confirmed");
    free(log);
    /* The owner stays held for the boot; the next reset drops the model. */
    free(capture_end(&c));
}

static const struct psb_ops oaktrail_cursor_ops;
/* The tail after a mode set whose stop no witness confirmed: the
 * owner is held and its pipe in an unknown state, so nothing more of the
 * commit reaches that pipe. A cursor shown in the same commit (k 0) writes no
 * CURBCNTR, CURBBASE or CURBPOS; a panel that legacy DPMS turned off (k 1),
 * its pipe kept, is not powered on again (no PP_CONTROL, no LVDS port write)
 * by the commit's connector DPMS. The shown image stays the owner's. */
static void atomic_unstopped_tail_writes(const struct panel *panel)
{
    struct drm_display_mode other = user_mode(1024, 600);
    struct buffer console, front[3];
    struct capture c, inner;
    unsigned int k;
    char *log, *tail;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front[0], &xrgb8888, 1280, 800, 0);
        typed_init(&front[1], &xrgb8888, 1280, 800, 1);
        typed_init(&front[2], &xrgb8888, 1024, 600, 2);
        set_config(1, &front[0], &panel_mode, 0, 0);
        set_config(1, &front[1], &panel_mode, 0, 0);
        if (k)
            connector_dpms(DRM_MODE_DPMS_OFF);
        model_enable_stuck = PIPEBCONF;
        set_config_cursor = k ? NULL : &cursor_fb;
        capture_begin(&inner);
        set_config(1, &front[2], &other, 0, 0);
        log = capture_end(&inner);
        set_config_cursor = NULL;
        model_enable_stuck = 0;
        tail = strstr(log, "pipe 1 not stopped");
        if (!tail || !owner.poulsback_display_owners[1] ||
            !owner.poulsback_display_owners[1]->held ||
            owner.poulsback_display_owners[1]->shown != &front[1].fb)
            fail("the stop no witness confirmed did not hold the owner");
        else if (strstr(tail, "W CURBCNTR") || strstr(tail, "W CURBBASE") ||
                 strstr(tail, "W CURBPOS"))
            fail("a cursor reached a held owner's pipe after its failed stop");
        else if (strstr(tail, "W PP_CONTROL") || strstr(tail, "W LVDS"))
            fail("the panel's DPMS reached a held owner's pipe after its failed stop");
        else if (!vblank_clock[1])
            fail("a failed stop left the held owner's pipe without its vblank clock");
        free(log);
        if (!k) {
            /* Later cursor requests on the held pipe: X's legacy move (the
             * fast path), a new image (the async update) and a hide. None
             * writes the cursor or its memory, which the pipe may still
             * fetch; the images themselves keep no pin. */
            struct psb_gem_object c2_bo = cursor_bo;
            struct drm_framebuffer c2 = cursor_fb;
            const struct psb_ops *ops = owner.ops;
            c2_bo.offset = 0x00500000U;
            c2.obj[0] = &c2_bo.base;
            owner.ops = &oaktrail_cursor_ops;
            cursor_memory_fill(1, 0x3c);
            capture_begin(&inner);
            cursor_ioctl(1, &cursor_fb, 20, 20);
            cursor_ioctl(1, &c2, 24, 24);
            cursor_commit(1, NULL, 0, 0);
            log = capture_end(&inner);
            owner.ops = ops;
            if (strstr(log, "W CURBCNTR") || strstr(log, "W CURBBASE") || strstr(log, "W CURBPOS"))
                fail("a later cursor request wrote a held owner's pipe");
            if (!cursor_memory_filled(1, 0x3c))
                fail("a later cursor request wrote the memory a held owner's pipe may fetch");
            if (pin_balance(log, 0x00400000U) != -1 || pin_balance(log, 0x00500000U))
                fail("a cursor image that a held owner's pipe does not fetch kept its pin");
            free(log);
        }
        {
            /* A CRTC-only ACTIVE 0 (no plane in the commit) on the held
             * pipe is refused before its encoders' or pipe's DPMS. */
            struct drm_atomic_state s = {.dev = &owner.dev};
            int ret;
            capture_begin(&inner);
            add_crtc(&s, 1);
            s.crtcs[1].new_state->active = false;
            ret = commit(&s);
            log = capture_end(&inner);
            if (ret != -EBUSY || strstr(log, "W PP_CONTROL") || strstr(log, "W LVDS") ||
                strstr(log, "W B.conf") || !crtcs[1].base.state->active)
                fail("a CRTC-only DPMS change reached a held owner's pipe");
            free(log);
        }
        {
            /* Its TEST_ONLY gets the same answer: the check refuses it,
             * not only the commit's typed switch. */
            struct drm_atomic_state s = {.dev = &owner.dev};
            add_crtc(&s, 1);
            s.crtcs[1].new_state->active = false;
            if (commit_flags(&s, true, false) != -EBUSY)
                fail("a TEST_ONLY DPMS change on a held owner's pipe passed");
        }
        /* The owner stays held for the boot; the next reset drops the model. */
    }
    /* A DPMS off that also switches the typed front, whose store (made while
     * the pipe runs) misses its readback: the store holds the owner, and the
     * commit writes neither the encoders' DPMS nor the pipe's stop. */
    atomic_console(panel, &console);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    set_config(1, &front[0], &panel_mode, 0, 0);
    lost_write_at = DSPBBASE;
    capture_begin(&inner);
    set_config_active(1, &front[1], &panel_mode, 0, 0, false, "dpms_off");
    log = capture_end(&inner);
    lost_write_at = 0;
    if (!owner.poulsback_display_owners[1] || !owner.poulsback_display_owners[1]->held)
        fail("a missed store in a DPMS off did not hold the owner");
    else if (strstr(log, "W PP_CONTROL") || strstr(log, "W LVDS") || strstr(log, "W B.conf"))
        fail("a DPMS off reached the pipe its own failed store held");
    free(log);
    free(capture_end(&c));
}

/* A source loss commits between the window's admission and
 * its GTT words: before the first gated group (k 0) the map stores nothing
 * and gives the pin back; after one group (k 1) the 16 words stored keep the
 * pages pinned. Either way the show is refused with the console still up. */
static void atomic_map_source_loss(const struct panel *panel)
{
    struct buffer console, front;
    struct capture c, inner;
    unsigned int k;
    char *log;
    int ret;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        store_groups_left = (int)k;
        capture_begin(&inner);
        ret = set_config(1, &front, &panel_mode, 0, 0);
        log = capture_end(&inner);
        store_groups_left = -1;
        if (ret != -ESTALE || planes[1].state->fb != &console.fb || front.image.window ||
            front.display_pins != k || !strstr(log, "W gtt[") != !k ||
            (k && !strstr(log, "W gtt[0x007c0..0x007cf]")))
            fail("a GTT map stored past a source loss or lost its pages' pin");
        free(log);
        pipe_vblank(1);
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("a refused map left an owner or admission behind");
        if (!k)
            typed_free(&front);
        /* k 1: the partly mapped pages stay pinned for the boot. */
    }
    free(capture_end(&c));
}

/* A mode set (another mode) while a replaced typed front
 * awaits its stop's witness. PIPECONF's state bit clears at the stop (k 1):
 * the image retires and the new mode is programmed (PIPESRC, the PLL). It
 * stays set (k 2): the owner is held and the tail programs nothing more on
 * that pipe: no timing, source, PLL or plane write after the witness. */
static void atomic_unstopped_mode_set(const struct panel *panel)
{
    struct drm_display_mode other = user_mode(1024, 600);
    struct buffer console, front[3];
    struct capture c, inner;
    unsigned int k;
    char *log, *tail;
    capture_begin(&c);
    for (k = 1; k <= 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front[0], &xrgb8888, 1280, 800, 0);
        typed_init(&front[1], &xrgb8888, 1280, 800, 1);
        typed_init(&front[2], &xrgb8888, 1024, 600, 2);
        model_pipe_state = k;
        *slot(PIPEBCONF) |= PIPEACONF_PIPE_STATE;
        set_config(1, &front[0], &panel_mode, 0, 0);
        set_config(1, &front[1], &panel_mode, 0, 0);
        capture_begin(&inner);
        set_config(1, &front[2], &other, 0, 0);
        log = capture_end(&inner);
        tail = strstr(log, "pipe 1 not stopped");
        if (!tail)
            tail = strrchr(log, '\0');
        if (k == 1 && (!strstr(log, "W B.src") || !strstr(log, "W B.dpll")))
            fail("a witnessed stop's mode set did not program the new mode");
        if (k == 2 && (strstr(log, "pipe 1 not stopped") == NULL || strstr(tail, "W B.") ||
                       !front[0].image.window))
            fail("a mode set programmed a pipe whose stop no witness confirmed");
        free(log);
        if (k == 1) {
            set_config(1, &console, &panel_mode, 0, 0);
            pipe_vblank(1);
            pipe_vblank(1);
            poulsback_display_psb_retire(&front[0].image);
            poulsback_display_psb_retire(&front[1].image);
            poulsback_display_psb_retire(&front[2].image);
            poulsback_display_psb_finish(&owner.dev);
            typed_free(&front[0]);
            typed_free(&front[1]);
            typed_free(&front[2]);
        }
        /* k == 2: the owner stays held for the boot, as in
         * atomic_pipe_state_witness. */
        model_pipe_state = 0;
    }
    free(capture_end(&c));
}

/* A mode whose clock is too low for any PLL setting, on a pipe that shows the console (k 0) or a
 * typed front (k 1): the pipe, its PLL and the panel stay off instead of running on the mode before, the
 * plane-lost mark stays, the commit's event is sent, and a typed owner is not held. A commit of
 * the CRTC alone lights nothing. The next commit with the plane, in the same mode once its clock
 * is in range, is a full mode set that shows it. */
static void atomic_refused_pll(const struct panel *panel)
{
    struct drm_display_mode slow = panel_mode, other = user_mode(1024, 600);
    struct buffer console, front[2];
    struct drm_atomic_state s;
    struct capture c;
    unsigned int k;
    int ret;
    slow.clock = 4000;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front[0], &xrgb8888, 1280, 800, 0);
        typed_init(&front[1], &xrgb8888, 1024, 600, 1);
        if (k)
            set_config(1, &front[0], &panel_mode, 0, 0);
        owner.poulsback_display_plane_lost[1] = true;
        owner.mode_dev.panel_fixed_mode = &slow;
        ret = set_config(1, k ? &front[1] : &console, &other, 0, 0);
        if (ret || !crtcs[1].base.state->active)
            fail("a mode set without a PLL setting did not complete");
        if (*slot(PIPEBCONF) & PIPEACONF_ENABLE || *slot(DPLL_B) & DPLL_VCO_ENABLE ||
            *slot(PP_CONTROL) & POWER_TARGET_ON || crtcs[1].panel_dpms != DRM_MODE_DPMS_OFF)
            fail("a mode without a PLL setting ran the pipe or its panel on the old one");
        if (crtcs[1].programmed || !owner.poulsback_display_plane_lost[1] ||
            poulsback_display_psb_pipe_held(&crtcs[1].base))
            fail("a refused mode counted as programmed, or held the typed owner");
        s = (struct drm_atomic_state){.dev = &owner.dev, .allow_modeset = true};
        add_crtc(&s, 1);
        if (commit(&s) || *slot(PIPEBCONF) & PIPEACONF_ENABLE ||
            *slot(PP_CONTROL) & POWER_TARGET_ON)
            fail("a commit of the CRTC alone lit a pipe or panel that a refused mode left off");
        owner.mode_dev.panel_fixed_mode = &panel_mode;
        owner.poulsback_display_plane_lost[1] = false;
        ret = set_config(1, k ? &front[1] : &console, &other, 0, 0);
        if (ret || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || !(*slot(DPLL_B) & DPLL_VCO_ENABLE) ||
            !(*slot(PP_CONTROL) & POWER_TARGET_ON) || !crtcs[1].programmed ||
            *slot(PIPEBSRC) != (1023U << 16 | 599U))
            fail("the commit after a refused mode was not a full mode set");
        set_config(1, &console, &panel_mode, 0, 0);
        pipe_vblank(1);
        pipe_vblank(1);
        poulsback_display_psb_retire(&front[0].image);
        poulsback_display_psb_retire(&front[1].image);
        poulsback_display_psb_finish(&owner.dev);
        typed_free(&front[0]);
        typed_free(&front[1]);
    }
    free(capture_end(&c));
}

/* Legacy DPMS off keeps the pipe (X's Present); an atomic
 * ACTIVE 0 after it, the panel already off, stops the pipe, and ACTIVE reads
 * 0. Legacy DPMS on starts it again. */
static void atomic_active_after_dpms(const struct panel *panel)
{
    struct buffer console, front;
    struct capture c;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    set_config(1, &front, &panel_mode, 0, 0);
    connector_dpms(DRM_MODE_DPMS_OFF);
    if (!crtcs[1].base.state->active || lvds_connector.dpms != DRM_MODE_DPMS_OFF)
        fail("legacy DPMS off under a typed front did not keep the pipe");
    {
        struct drm_atomic_state s = {.dev = &owner.dev};
        add_crtc(&s, 1);
        s.crtcs[1].new_state->active = false;
        if (commit(&s) || crtcs[1].base.state->active)
            fail("an atomic ACTIVE 0 after legacy DPMS off did not stop the pipe");
    }
    connector_dpms(DRM_MODE_DPMS_ON);
    if (!crtcs[1].base.state->active || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("legacy DPMS on did not start the stopped pipe");
    atomic_finish(&console, &front);
    typed_free(&front);
    free(capture_end(&c));
}

/* Only the witness's PIPECONF reads (and its delay is no hardware line). */
static bool only_conf_reads(const char *hw)
{
    const char *line = hw;
    bool read = false;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line + 1) : strlen(line);
        if (strncmp(line, "R B.conf = ", 11))
            return false;
        read = true;
        line += length;
    }
    return read;
}
/* A compositor's exit during DPMS idle: ACTIVE 0 under its
 * typed front, then drm_fb_release's remove_fb. The console comes back in
 * the state alone (no plane register written, the shown image replaced at a
 * witness of PIPECONF only), and fbdev's restore is a full mode set on it. */
static void atomic_close_pipe_off(const struct panel *panel)
{
    struct buffer console, front;
    struct capture c, inner;
    u32 base, stride;
    char *log, *hw;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    base = *slot(DSPBBASE);
    stride = *slot(DSPBSTRIDE);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    set_config(1, &front, &panel_mode, 0, 0);
    if (set_config_active(1, &front, &panel_mode, 0, 0, false, "atomic_active"))
        fail("ACTIVE 0 under a typed front was refused");
    capture_begin(&inner);
    ret = remove_fb(1, &front);
    log = capture_end(&inner);
    hw = hardware_lines(log);
    if (ret || planes[1].state->fb != &console.fb || !crtcs[1].base.state->enable ||
        crtcs[1].base.state->active)
        fail("a compositor's exit with the pipe off did not give the console back");
    if (!only_conf_reads(hw))
        fail("the console's return on a stopped pipe touched more than PIPECONF");
    free(hw);
    free(log);
    if (poulsback_display_psb_retire(&front.image) || front.image.window)
        fail("the typed front did not retire at the stopped return's witness");
    ret = set_config(1, &console, &panel_mode, 0, 0);
    if (ret || !crtcs[1].base.state->active || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
        *slot(DSPBBASE) != base || *slot(DSPBSTRIDE) != stride)
        fail("fbdev's restore after a stopped return did not show the console");
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a stopped return left an owner or admission behind");
    typed_free(&front);
    free(capture_end(&c));
}
/* Of pipe B's own registers only PIPECONF, read (the witness): the panel's
 * power registers and DSPARB, which gma_crtc_dpms writes after its OFF case
 * even on a stopped pipe, are no pipe register. */
static bool only_pipe_conf(const char *hw)
{
    const char *line = hw;
    bool read = false;
    while (*line) {
        size_t length = strcspn(line, "\n") + (line[strcspn(line, "\n")] != 0);
        bool pipe = !strncmp(line + 2, "B.", 2) || !strncmp(line + 2, "PIPEB", 5);
        if (pipe && strncmp(line, "R B.conf = ", 11))
            return false;
        read |= pipe;
        line += length;
    }
    return read;
}
/* Pins less unpins of the buffer at OFFSET in a captured log (gma500's
 * scanout pins and the owner's display pins print alike). */
static int pin_balance(const char *log, u32 offset)
{
    char pin[32], unpin[32];
    const char *line = log;
    int net = 0;
    snprintf(pin, sizeof(pin), "pin 0x%08x\n", offset);
    snprintf(unpin, sizeof(unpin), "unpin 0x%08x\n", offset);
    while (*line) {
        net += !strncmp(line, pin, strlen(pin)) - !strncmp(line, unpin, strlen(unpin));
        line += strcspn(line, "\n") + (line[strcspn(line, "\n")] != 0);
    }
    return net;
}
/* The lines of a commit, with DSPBASE's value out; the console's net pins
 * in it. */
static int disable_console_pins;
static char *disable_lines(struct buffer *front, bool test_only, int *ret)
{
    struct capture inner;
    char *log, *hw;
    capture_begin(&inner);
    set_config_test_only = test_only;
    *ret = set_config_active(1, front, NULL, 0, 0, false, "set_config");
    set_config_test_only = false;
    log = capture_end(&inner);
    hw = hardware_lines(log);
    disable_console_pins = pin_balance(log, MODEL_CONSOLE_OFFSET);
    free(log);
    base_values_out(hw);
    return hw;
}
/* An atomic client's exit that disables the CRTC under its typed
 * front (wlroots' CRTC de-allocation: CRTC enable 0, the plane's FB_ID and
 * CRTC_ID 0), from a running pipe and from DPMS idle. TEST_ONLY answers as
 * the commit with nothing done. Running: the console's base is stored while
 * the pipe runs, then gma500's own disable as for the console front (the
 * legacy golden's "disable"), the stop's PIPECONF witness and the unpin of
 * the console's scanout pin. Idle: PIPECONF alone among the pipe's
 * registers. Either way the front retires, fbdev's restore shows the console
 * and the owner finishes, also before any restore (the idle case). */
static void atomic_crtc_disable(const struct panel *panel)
{
    struct buffer console, front;
    struct capture c;
    char *legacy, *hw, *at;
    unsigned int idle;
    u32 base, stride;
    int ret, unpins;
    capture_begin(&c);
    atomic_console(panel, &console);
    legacy = disable_lines(&console, false, &ret);
    if (ret)
        fail("the console front's CRTC disable was refused");
    free(capture_end(&c));
    for (idle = 0; idle < 2; idle++) {
        capture_begin(&c);
        atomic_console(panel, &console);
        base = *slot(DSPBBASE);
        stride = *slot(DSPBSTRIDE);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        set_config(1, &front, &panel_mode, 0, 0);
        if (idle && set_config_active(1, &front, &panel_mode, 0, 0, false, "atomic_active"))
            fail("ACTIVE 0 under a typed front was refused");
        hw = disable_lines(&front, true, &ret);
        if (ret || *hw || planes[1].state->fb != &front.fb)
            fail("TEST_ONLY of a typed CRTC disable refused it or did something");
        free(hw);
        unpins = unpin_calls;
        hw = disable_lines(&front, false, &ret);
        if (ret || planes[1].state->fb || crtcs[1].base.state->enable)
            fail("a typed CRTC disable was refused");
        if (unpin_calls != unpins + 1 || disable_console_pins != -1)
            fail("a typed CRTC disable did not return the console's scanout pin once");
        if (idle && !only_pipe_conf(hw))
            fail("a typed CRTC disable on a stopped pipe touched more than PIPECONF");
        /* Running: the console's store, then the legacy lines in order, the
         * witness's PIPECONF read before the unpin. */
        at = idle ? NULL : strstr(hw, "W B.base ");
        at = at ? strstr(at, legacy) : NULL;
        if (!idle && (!at || strcmp(at + strlen(legacy), "R B.conf = 0x00000000\n")))
            fail("a typed CRTC disable's pipe-off differs from the console front's");
        free(hw);
        if (poulsback_display_psb_retire(&front.image) || front.image.window)
            fail("the typed front did not retire at the disable's witness");
        /* Idle: lastclose's finish before any restore (no fbdev client)
         * finds the owner idle with the CRTC off and returns it. */
        if (idle) {
            poulsback_display_psb_finish(&owner.dev);
            if (poulsback_display_psb_source_retained(&owner.dev))
                fail("a disabled CRTC's owner was not idle for the finish");
        }
        ret = set_config(1, &console, &panel_mode, 0, 0);
        if (ret || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || *slot(DSPBBASE) != base ||
            *slot(DSPBSTRIDE) != stride)
            fail("fbdev's restore after a typed CRTC disable did not show the console");
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("a typed CRTC disable left an owner or admission behind");
        typed_free(&front);
        free(capture_end(&c));
    }
    free(legacy);
}
/* The owner outlives a typed CRTC disable, and a
 * compositor's output on again is a typed mode set on the disabled CRTC
 * (sway's output power off and on). gma500's typed base takes no pin, so
 * the switch takes the console's scanout pin that the next disable returns:
 * over disable, enable, disable, fbdev's restore and the finish every pin of
 * the console is returned. */
static void atomic_crtc_reenable(const struct panel *panel)
{
    struct buffer console, front;
    struct capture c, inner;
    char *log;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    capture_begin(&inner);
    set_config(1, &front, &panel_mode, 0, 0);
    if (set_config_active(1, &front, NULL, 0, 0, false, "set_config"))
        fail("a typed CRTC disable was refused");
    if (set_config(1, &front, &panel_mode, 0, 0) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
        planes[1].state->fb != &front.fb)
        fail("a typed front did not enable the CRTC a disable left off");
    if (set_config_active(1, &front, NULL, 0, 0, false, "set_config"))
        fail("a second typed CRTC disable was refused");
    poulsback_display_psb_retire(&front.image);
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("fbdev's restore after a typed re-enable was refused");
    poulsback_display_psb_finish(&owner.dev);
    log = capture_end(&inner);
    if (pin_balance(log, MODEL_CONSOLE_OFFSET))
        fail("a typed re-enable left the console's pins unbalanced");
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a typed re-enable left an owner or admission behind");
    free(log);
    typed_free(&front);
    free(capture_end(&c));
}
/* IGT 057, kms_vblank pipe-B-ts-continuation-modeset: a CRTC-only commit (the CRTC
 * and its connector, no plane) turns the pipe off and on while the plane keeps the legacy front.
 * gma500 took the plane's framebuffer as the one to unpin, so the off returned the pin, and the
 * on pinned and unpinned the same buffer: the front was scanned without a pin. The CRTC's
 * record returns only the pin it holds: over off, on and a full disable every pin of the front
 * the pipe took is returned once, and while it is shown again it holds one. */
static int crtc_only(bool on)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    struct drm_crtc_state *cs;
    int ret;
    add_crtc(&s, 1);
    add_connector(&s, 0);
    cs = s.crtcs[1].new_state;
    if (on) {
        cs->mode = panel_mode;
        cs->enable = cs->active = true;
        s.connectors[0].new_state->crtc = &crtcs[1].base;
    } else {
        memset(&cs->mode, 0, sizeof(cs->mode));
        cs->enable = cs->active = false;
        s.connectors[0].new_state->crtc = NULL;
    }
    ret = commit(&s);
    event("crtc_only", ret);
    return ret;
}
static void atomic_crtc_only_off_on(const struct panel *panel)
{
    struct buffer console;
    struct capture c, inner;
    char *log;
    int shown;
    capture_begin(&c);
    atomic_console(panel, &console);
    capture_begin(&inner);
    if (crtc_only(false) || crtcs[1].base.state->enable || planes[1].state->fb != &console.fb)
        fail("a CRTC-only disable was refused or took the plane off");
    if (crtc_only(true) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a CRTC-only enable did not start the pipe");
    log = capture_end(&inner);
    shown = pin_balance(log, MODEL_CONSOLE_OFFSET);
    free(log);
    if (shown || crtcs[1].scanout != &console.fb)
        fail("a CRTC-only off and on left the shown front without its one scanout pin");
    capture_begin(&inner);
    set_config(1, NULL, NULL, 0, 0);
    log = capture_end(&inner);
    if (pin_balance(log, MODEL_CONSOLE_OFFSET) != -1 || crtcs[1].scanout)
        fail("the disable after a CRTC-only off and on did not return the front's pin once");
    free(log);
    free(capture_end(&c));
    /* Under a typed front a CRTC-only disable is refused with nothing done, so no
     * typed framebuffer stays on a disabled CRTC for a CRTC-only enable to show unpinned. */
    {
        struct buffer front;
        char *hw;
        capture_begin(&c);
        atomic_console(panel, &console);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        set_config(1, &front, &panel_mode, 0, 0);
        capture_begin(&inner);
        shown = crtc_only(false);
        log = capture_end(&inner);
        hw = hardware_lines(log);
        if (shown != -EOPNOTSUPP || *hw || !crtcs[1].base.state->enable ||
            planes[1].state->fb != &front.fb || crtcs[1].scanout != &console.fb)
            fail("a CRTC-only disable under a typed front was not refused with nothing done");
        free(hw);
        free(log);
        atomic_finish(&console, &front);
        typed_free(&front);
        free(capture_end(&c));
    }
}
/* IGT kms_atomic_transition: an enabled pipe with its primary plane off. The plane's
 * enable bit goes off with a base write and the console's pin returns after one vblank; a typed
 * show over it is refused; the next legacy framebuffer turns it on with its base, a nonblocking
 * commit on the blocking path; a pipe enabled again without a primary plane and its DPMS on keep
 * the plane off; every pin is returned. */
#define A1G_OTHER_OFFSET 0x06000000U
static void atomic_primary_off(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, other, front;
    struct capture c, inner;
    char *log, *unpin, *wait;
    char line[32];
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    buffer_init(&other, &xrgb8888, 1280, 800, A1G_OTHER_OFFSET, false);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    capture_begin(&inner);
    atomic_primary(&s, 1, NULL);
    ret = commit(&s);
    if (ret || !crtcs[1].base.state->enable || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
        *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE || planes[1].state->fb)
        fail("the primary plane off on a running pipe was refused or left on");
    /* A late owner's first show there (atomic_dark_first_show): TEST_ONLY admits it. */
    atomic_primary(&s, 1, &front);
    if (commit_flags(&s, true, false) || planes[1].state->fb)
        fail("TEST_ONLY of a typed show over the primary plane off was refused or did something");
    atomic_primary(&s, 1, &other);
    ret = commit_flags(&s, false, true);
    if (ret || !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || *slot(DSPBBASE) != A1G_OTHER_OFFSET ||
        planes[1].state->fb != &other.fb)
        fail("a nonblocking primary on after the plane off did not show it at once");
    if (crtc_only(false) || crtc_only(true) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
        fail("a CRTC-only disable and enable around the plane was refused");
    atomic_primary(&s, 1, NULL);
    if (commit(&s) || crtc_only(false))
        fail("the primary plane off and the CRTC disable were refused");
    if (crtc_only(true) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
        *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("a pipe enabled without a primary plane did not run with the plane off");
    connector_dpms(DRM_MODE_DPMS_OFF);
    connector_dpms(DRM_MODE_DPMS_ON);
    if (!(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("DPMS on without a primary framebuffer turned the plane on");
    if (set_config(1, &console, &panel_mode, 0, 0) || !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
        *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("fbdev's restore after the plane off did not show the console");
    /* IGT's exit after a CRTC disable that kept its plane's framebuffer (seen on the Q550,
     * plane-toggle-modeset-transition): atomic_remove_fb takes the legacy framebuffer off
     * the plane of the pipe that is off, and passes on the first try. */
    atomic_primary(&s, 1, &other);
    add_connector(&s, 0);
    s.connectors[0].new_state->crtc = NULL;
    memset(&s.crtcs[1].new_state->mode, 0, sizeof(s.crtcs[1].new_state->mode));
    s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = false;
    if (commit(&s) || crtcs[1].base.state->enable || planes[1].state->fb != &other.fb)
        fail("a CRTC disable that keeps its plane's framebuffer was refused");
    if (remove_fb(1, &other) || planes[1].state->fb || crtcs[1].base.state->enable)
        fail(
            "a legacy framebuffer on the plane of a disabled pipe was not removed on the first try");
    if (set_config(1, &console, &panel_mode, 0, 0) || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("fbdev's restore after the disabled pipe's removal did not show the console");
    poulsback_display_psb_finish(&owner.dev);
    /* Under a display owner (a typed front's pipe disabled with its plane off,
     * the owner kept) a CRTC-only enable without a primary plane is refused, and the
     * owner's own re-enable shows its front. */
    if (set_config(1, &front, &panel_mode, 0, 0) ||
        set_config_active(1, &front, NULL, 0, 0, false, "set_config"))
        fail("a typed front and its CRTC disable were refused");
    if (crtc_only(true) != -EOPNOTSUPP || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("a CRTC-only enable without a primary plane was admitted under a display owner");
    if (set_config(1, &front, &panel_mode, 0, 0) || planes[1].state->fb != &front.fb)
        fail("the owner's re-enable after a refused CRTC-only enable did not show its front");
    /* The owner's console removed while the owner lives (drm_fb_release runs
     * before lastclose): atomic_remove_fb's first try, the plane off with the CRTC on,
     * runs the idle owner's finish and passes; the pipe runs with the plane off. */
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("the console's return over the typed front was refused");
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&front.image);
    if (remove_fb(1, &console) || poulsback_display_psb_source_retained(&owner.dev) ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("the owner's console removed before its finish did not pass on the first try");
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("fbdev's restore after the console's removal was refused");
    poulsback_display_psb_finish(&owner.dev);
    log = capture_end(&inner);
    /* One search position: DSPBCNTR, then DSPBBASE, then the vblank, then the unpin. */
    snprintf(line, sizeof(line), "unpin 0x%08x\n", MODEL_CONSOLE_OFFSET);
    wait = strstr(log, "W B.cntr 0x5");
    wait = wait ? strstr(wait, "W B.base ") : NULL;
    wait = wait ? strstr(wait, "mdelay 20\n") : NULL;
    unpin = wait ? strstr(wait, line) : NULL;
    if (!unpin)
        fail("the plane off was not DSPBCNTR, DSPBBASE, a vblank, then the console's unpin");
    if (pin_balance(log, MODEL_CONSOLE_OFFSET) || pin_balance(log, A1G_OTHER_OFFSET))
        fail("the primary plane off left a pin unbalanced");
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("the primary plane off left an owner or admission behind");
    free(log);
    typed_free(&front);
    free(capture_end(&c));
}
/* Weston's start (15.0.1 and 16.0.0): its
 * black curtain commits no plane, so
 * the console's primary plane goes off on the running pipe, and its first rendered
 * frame is a nonblocking typed show there, no mode set, with a client's event. It is a late
 * owner's first show: DSPSTRIDE, then DSPCNTR with the plane's enable and 32 bpp, then DSPBASE,
 * which latches both; the event and the plane's first image come with the next vblank, and a
 * flip follows as on any owner. The exit
 * is a late pipe's (atomic_late_pipe): remove_fb's retry with the CRTC off (k 0) or wlroots'
 * CRTC disable (k 1) stops the pipe, the images retire and fbdev's console lights it again. */
static void atomic_dark_first_show(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front[2];
    struct dma_fence out;
    struct drm_pending_vblank_event e;
    struct capture c, inner;
    const char *at;
    char *log;
    unsigned int k, i;
    int ret;
    capture_begin(&c);
    for (k = 0; k < 2; k++) {
        atomic_console(panel, &console);
        typed_init(&front[0], &xrgb8888, 1280, 800, 0);
        typed_init(&front[1], &xrgb8888, 1280, 800, 1);
        /* The curtain's commit: the plane off, its client's event for the next vblank. */
        e = (struct drm_pending_vblank_event){0};
        e.base.file_priv = (void *)&console;
        atomic_primary(&s, 1, NULL);
        s.crtcs[1].new_state->event = &e;
        if (commit(&s) || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE || crtcs[1].scanout)
            fail("the console's primary plane did not go off on the running pipe");
        if (e.sent || vblanks[1].armed != &e)
            fail("the plane-off commit's event was not armed for the next vblank");
        pipe_vblank(1);
        if (!e.sent || e.sent_count != vblanks[1].count || vblanks[1].refs)
            fail("the plane-off commit's event did not come with the next vblank");
        out = (struct dma_fence){0};
        e = (struct drm_pending_vblank_event){.base = {.fence = &out}};
        atomic_primary(&s, 1, &front[0]);
        s.crtcs[1].new_state->event = &e;
        capture_begin(&inner);
        ret = commit_flags(&s, false, true);
        log = capture_end(&inner);
        if (ret) {
            fail("a typed show over the primary plane off was refused");
            free(log);
            break;
        }
        at = strstr(log, "W B.stride ");
        at = at ? strstr(at, "W B.cntr ") : NULL;
        at = at ? strstr(at, "W B.base ") : NULL;
        if (!at || planes[1].state->fb != &front[0].fb ||
            !poulsback_display_psb_late(&crtcs[1].base) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
            !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
            (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA ||
            *slot(DSPBSTRIDE) != front[0].fb.pitches[0] ||
            *slot(DSPBBASE) != poulsback_display_offset(&front[0].image) || crtcs[1].scanout)
            fail(
                "a typed show over the primary plane off did not turn the plane on with its image");
        free(log);
        if (e.sent || out.signaled)
            fail("the first show's event went before the vblank that latches it");
        pipe_vblank(1);
        if (!e.sent || !out.signaled || out.error || vblanks[1].refs)
            fail("the first show's event did not come with the latching vblank");
        atomic_primary(&s, 1, &front[1]);
        if (commit_flags(&s, false, true) ||
            *slot(DSPBBASE) != poulsback_display_offset(&front[1].image))
            fail("a flip after the first show over the plane off was refused");
        for (i = 0; i < 2; i++)
            pipe_vblank(1);
        if (poulsback_display_psb_retire(&front[0].image))
            fail("the first image did not retire two frames after its successor");
        if (k ? set_config_active(1, &front[1], NULL, 0, 0, false, "set_config")
              : remove_fb(1, &front[1]))
            fail("the compositor's exit from a late owner's running pipe was refused");
        if (*slot(PIPEBCONF) & PIPEACONF_ENABLE || planes[1].state->fb ||
            crtcs[1].base.state->enable)
            fail("the compositor's exit did not stop the pipe");
        flush_workqueue(owner.poulsback_display_wq);
        poulsback_display_psb_retire(&front[1].image);
        if (set_config(1, &console, &panel_mode, 0, 0) || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
            fail("fbdev's console did not light the pipe after the late owner's exit");
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            front[0].display_pins || front[1].display_pins)
            fail("the late owner over the plane off left an owner, pin or admission behind");
        typed_free(&front[0]);
        typed_free(&front[1]);
    }
    free(capture_end(&c));
}

/* Weston's first typed show over its curtain (a running pipe, the primary
 * off, no owner) whose commit fails before its swap (a failed writer): the
 * late owner it created is undone: no owner, mapping or admission is
 * left, and the same show then passes and turns the plane on with its image. */
static void atomic_dark_first_show_abort(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front;
    struct dma_fence failed = {.signaled = true, .error = -EINVAL};
    struct capture c;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    atomic_primary(&s, 1, NULL);
    if (commit(&s) || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("the console's primary plane did not go off on the running pipe");
    pipe_vblank(1);
    atomic_primary(&s, 1, &front);
    s.planes[1].new_state->fence = &failed;
    ret = commit(&s);
    if (ret != -EINVAL || owner.poulsback_display_owners[1] || front.image.window ||
        planes[1].state->fb || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("a failed first show over the primary plane off kept its late owner or mapping");
    atomic_primary(&s, 1, &front);
    if (commit(&s) || planes[1].state->fb != &front.fb ||
        !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
        *slot(DSPBBASE) != poulsback_display_offset(&front.image))
        fail("the first show over the primary plane off after a failed one was refused");
    if (remove_fb(1, &front) || *slot(PIPEBCONF) & PIPEACONF_ENABLE)
        fail("the compositor's exit from the late owner's running pipe was refused");
    flush_workqueue(owner.poulsback_display_wq);
    poulsback_display_psb_retire(&front.image);
    if (set_config(1, &console, &panel_mode, 0, 0) || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("fbdev's console did not light the pipe after the late owner's exit");
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
        front.display_pins)
        fail("the late owner after a failed first show left an owner, pin or admission behind");
    typed_free(&front);
    free(capture_end(&c));
}

/* A compositor that keeps more live framebuffers than the window holds:
 * nine typed images flipped in turn on one owner, each replaced
 * one past its two frames, beside an image a failed commit mapped and never
 * stored. A show that finds the window full unmaps an image no longer
 * fetched, the failed commit's too; the first image, unmapped so, maps again
 * at its next show. Every image then retires and nothing stays pinned. */
static void atomic_window_reclaim(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, stray, front[POULSBACK_DISPLAY_IMAGES + 1];
    struct dma_fence failed = {.signaled = true, .error = -EINVAL};
    struct capture c;
    unsigned int i;
    capture_begin(&c);
    atomic_console(panel, &console);
    for (i = 0; i <= POULSBACK_DISPLAY_IMAGES; i++)
        typed_init(&front[i], &xrgb8888, 1280, 800, i);
    typed_init(&stray, &xrgb8888, 1280, 800, POULSBACK_DISPLAY_IMAGES + 1);
    if (set_config(1, &front[0], &panel_mode, 0, 0))
        fail("the first typed show was refused");
    atomic_primary(&s, 1, &stray);
    s.planes[1].new_state->fence = &failed;
    if (commit_flags(&s, false, true) != -EINVAL || !stray.image.window)
        fail("a flip with a failed writer did not leave its image mapped");
    for (i = 1; i <= POULSBACK_DISPLAY_IMAGES + 1; i++) {
        struct buffer *next = &front[i % (POULSBACK_DISPLAY_IMAGES + 1)];
        pipe_vblank(1);
        pipe_vblank(1);
        atomic_primary(&s, 1, next);
        if (commit_flags(&s, false, true) ||
            *slot(DSPBBASE) != poulsback_display_offset(&next->image))
            fail("a typed show past the window's images was refused");
    }
    if (stray.image.window || !front[POULSBACK_DISPLAY_IMAGES].image.window)
        fail("the window reclaimed other than the images no longer fetched");
    pipe_vblank(1);
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("the console's return over a reclaiming window was refused");
    pipe_vblank(1);
    pipe_vblank(1);
    for (i = 0; i <= POULSBACK_DISPLAY_IMAGES; i++)
        if (poulsback_display_psb_retire(&front[i].image))
            fail("an image of a reclaiming window did not retire");
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("a reclaiming window left an owner or admission behind");
    for (i = 0; i <= POULSBACK_DISPLAY_IMAGES; i++) {
        if (front[i].display_pins)
            fail("a reclaiming window left an image pinned");
        typed_free(&front[i]);
    }
    if (poulsback_display_psb_retire(&stray.image) || stray.display_pins)
        fail("a reclaimed image of a failed commit stayed mapped or pinned");
    typed_free(&stray);
    free(capture_end(&c));
}

/* The light store's readback that misses (its DSPCNTR write lost): the stride and DSPCNTR
 * the pipe had before go back, the plane off, never stride 0 or a reserved format with the
 * enable armed. The owner is held for the boot: the next scenario's reset drops the model. */
static void atomic_dark_store_missed(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, front;
    struct capture c;
    u32 stride, cntr;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    atomic_primary(&s, 1, NULL);
    if (commit(&s) || *slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE)
        fail("the console's primary plane did not go off on the running pipe");
    stride = *slot(DSPBSTRIDE);
    cntr = *slot(DSPBCNTR);
    atomic_primary(&s, 1, &front);
    lost_write_at = DSPBCNTR;
    commit_flags(&s, false, true);
    lost_write_at = 0;
    if (*slot(DSPBSTRIDE) != stride || *slot(DSPBCNTR) != cntr)
        fail("a missed light store did not restore the pipe's stride and DSPCNTR");
    free(capture_end(&c));
}

/* Weston's black curtain frames: a commit with only the CRTC (no plane changes) and a
 * client's event. On an active CRTC the event is armed for the next vblank under one
 * vblank reference, which the vblank returns as it sends the event with that vblank's
 * count, never at once with the count cached before (stale while the pipe's interrupt is
 * off). A refused reference sends it at once; setup_commit's own event goes at once. */
static void atomic_event_no_plane(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console;
    struct drm_pending_vblank_event e;
    struct capture c;
    u64 before;
    capture_begin(&c);
    atomic_console(panel, &console);
    before = vblanks[1].count;
    e = (struct drm_pending_vblank_event){0};
    e.base.file_priv = (void *)&console;
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(&s, 1);
    s.crtcs[1].new_state->event = &e;
    if (commit_flags(&s, false, true) || e.sent || vblanks[1].refs != 1 || vblanks[1].armed != &e)
        fail("a no-plane commit's event was not armed for the next vblank");
    pipe_vblank(1);
    if (!e.sent || e.sent_count != before + 1 || vblanks[1].refs || vblanks[1].armed)
        fail("a no-plane commit's event did not come with the next vblank's count");
    e = (struct drm_pending_vblank_event){0};
    e.base.file_priv = (void *)&console;
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(&s, 1);
    s.crtcs[1].new_state->event = &e;
    vblank_fail_at = 1;
    if (commit_flags(&s, false, true) || !e.sent || vblanks[1].refs || vblanks[1].armed)
        fail("a no-plane commit whose vblank reference was refused did not send at once");
    vblank_fail_at = 0;
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(&s, 1);
    if (commit(&s) || vblanks[1].refs || vblanks[1].armed)
        fail("setup_commit's own event on a no-plane commit was armed");
    free(capture_end(&c));
}

/* A commit of the CRTC alone with BLOB as its GAMMA_LUT
 * (drm_atomic_crtc_set_property). */
static int gamma_commit(unsigned int pipe, struct drm_property_blob *blob, bool test_only,
                        bool nonblock)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    struct drm_crtc_state *cs;
    add_crtc(&s, pipe);
    cs = s.crtcs[pipe].new_state;
    cs->color_mgmt_changed = cs->gamma_lut != blob;
    cs->gamma_lut = blob;
    return commit_flags(&s, test_only, nonblock);
}
/* The legacy gamma ioctl with BLOB's ramps: refused without a gamma size or the
 * property, or at another size, then the blocking commit the core makes for a
 * CRTC without .gamma_set (drm_mode_gamma_set_ioctl, drm_crtc_legacy_gamma_set,
 * drm_color_mgmt.c in linux 6.1). */
static int gamma_legacy(unsigned int pipe, struct drm_property_blob *blob)
{
    const struct drm_crtc *crtc = &crtcs[pipe].base;
    if (!crtc->gamma_size || !crtc->gamma_lut_size)
        return -ENOSYS;
    if ((u32)drm_color_lut_size(blob) != crtc->gamma_size)
        return -EINVAL;
    return gamma_commit(pipe, blob, false, false);
}
/* Whether the pipe's palette holds LUT, or the linear table for none. */
static bool gamma_loaded(unsigned int pipe, const struct drm_color_lut *lut)
{
    unsigned int i;
    for (i = 0; i < 256; i++) {
        u32 r = lut ? lut[i].red >> 8 : i, g = lut ? lut[i].green >> 8 : i;
        u32 b = lut ? lut[i].blue >> 8 : i;
        if (*slot(psb_regmap[pipe].palette + 4 * i) != (r << 16 | g << 8 | b))
            return false;
    }
    return true;
}
/* The hardware lines of a gamma_commit or gamma_legacy that must pass: LOADS
 * palettes of 256 words and no other register. */
static void gamma_lines(unsigned int pipe, struct drm_property_blob *blob, bool legacy,
                        unsigned int loads, const char *what)
{
    struct capture c;
    char *log, *hw, *line;
    int ret;
    capture_begin(&c);
    ret = legacy ? gamma_legacy(pipe, blob) : gamma_commit(pipe, blob, false, true);
    log = capture_end(&c);
    hw = hardware_lines(log);
    line = strchr(hw, '\n');
    if (ret || (loads ? !line || line[1] || !strstr(hw, ".palette[256] ") || strncmp(hw, "W ", 2)
                      : *hw != 0))
        fail(what);
    free(hw);
    free(log);
}
/* GAMMA_LUT: a table of 256 entries only; loaded once by a commit that changes
 * it on a running pipe, with no mode set, by every mode set and DPMS on
 * otherwise, never on a stopped or held pipe; the linear table without one;
 * each pipe its own. */
static void atomic_gamma(const struct panel *panel)
{
    static struct drm_color_lut warm[256], dim[256];
    struct drm_property_blob table = {sizeof(warm), warm}, other = {sizeof(dim), dim};
    struct drm_property_blob small = {sizeof(warm) - sizeof(warm[0]), warm};
    struct drm_property_blob large = {2 * sizeof(warm), warm};
    struct poulsback_display_owner *o;
    struct buffer console, vga, front;
    struct capture c;
    unsigned int i;
    for (i = 0; i < 256; i++) {
        warm[i] = (struct drm_color_lut){
            .red = (u16)(i << 8 | 0xff), .green = (u16)(i * 0xc0), .blue = (u16)(i * 0x80)};
        dim[i] = (struct drm_color_lut){
            .red = (u16)(i * 0x40), .green = (u16)(0xffff - i * 0x101), .blue = (u16)(i * 0x101)};
    }
    capture_begin(&c);
    atomic_console(panel, &console);
    if (crtcs[0].base.gamma_lut_size != 256 || crtcs[1].base.gamma_lut_size != 256)
        fail("a CRTC does not declare a GAMMA_LUT of 256 entries");
    if (!gamma_loaded(1, NULL))
        fail("a mode set without a gamma table did not load the linear one");
    if (gamma_commit(1, &small, true, false) != -EINVAL ||
        gamma_commit(1, &small, false, false) != -EINVAL ||
        gamma_commit(1, &large, false, true) != -EINVAL || !gamma_loaded(1, NULL) ||
        crtcs[1].base.state->gamma_lut)
        fail("a gamma table of another size than 256 was not refused");
    gamma_lines(1, &table, false, 1, "a new gamma table was not one palette load alone");
    if (!gamma_loaded(1, warm))
        fail("the palette does not hold the committed gamma table");
    gamma_lines(1, &table, false, 0, "a commit that keeps the gamma table wrote the hardware");
    gamma_lines(1, &other, true, 1, "a legacy gamma table was not one palette load alone");
    if (!gamma_loaded(1, dim))
        fail("the palette does not hold the legacy gamma table");
    owner.poulsback_sleep_prepared = true;
    if (gamma_commit(1, &table, false, false) != -EBUSY || !gamma_loaded(1, dim))
        fail("the closed display gate let a gamma table through");
    owner.poulsback_sleep_prepared = false;
    /* The console's blank stops the pipe. */
    fbdev_dpms(&console, DRM_MODE_DPMS_OFF);
    gamma_lines(1, &table, true, 0, "a gamma table on a stopped pipe wrote the hardware");
    fbdev_dpms(&console, DRM_MODE_DPMS_ON);
    if (!gamma_loaded(1, warm))
        fail("DPMS on did not load the gamma table set while the pipe was off");
    buffer_init(&vga, &xrgb8888, 1280, 800, 0x04000000U, false);
    if (set_config_vga(&vga) || !gamma_loaded(0, NULL))
        fail("a second pipe did not start with its own linear table");
    gamma_lines(0, &other, true, 1, "pipe A's gamma table was not one palette load alone");
    if (!gamma_loaded(0, dim) || !gamma_loaded(1, warm))
        fail("the two pipes do not keep their own gamma tables");
    memset(slot(psb_regmap[1].palette), 0, 4 * 256);
    if (crtc_only(false) || crtc_only(true) || !gamma_loaded(1, warm))
        fail("a mode set did not load the CRTC's gamma table");
    gamma_lines(1, NULL, false, 1, "dropping the gamma table was not one palette load alone");
    if (!gamma_loaded(1, NULL))
        fail("no gamma table did not bring the linear one back");
    /* Under a typed front DPMS off keeps the pipe, whose palette still loads. */
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    set_config(1, &front, &panel_mode, 0, 0);
    connector_dpms(DRM_MODE_DPMS_OFF);
    gamma_lines(1, &table, true, 1, "a gamma table under a typed front was not one load alone");
    o = owner.poulsback_display_owners[1];
    if (!o || !gamma_loaded(1, warm))
        fail("the palette under a typed front does not hold the gamma table");
    if (o) {
        o->held = true;
        gamma_lines(1, &other, true, 0, "a gamma table on a held pipe wrote the hardware");
        o->held = false;
    }
    atomic_finish(&console, &front);
    typed_free(&front);
    free(capture_end(&c));
}

/* Under an owner gma500's scanout pin is on the owner's
 * console; a gma500 flip may move it to another legacy framebuffer, and a
 * typed show over that one is refused (the disable returns the console's). */
static void atomic_typed_over_other_legacy(const struct panel *panel)
{
    struct drm_atomic_state s;
    struct buffer console, other, front[2];
    struct capture c;
    capture_begin(&c);
    atomic_console(panel, &console);
    buffer_init(&other, &xrgb8888, 1280, 800, 0x04000000U, false);
    typed_init(&front[0], &xrgb8888, 1280, 800, 0);
    typed_init(&front[1], &xrgb8888, 1280, 800, 1);
    set_config(1, &front[0], &panel_mode, 0, 0);
    atomic_primary(&s, 1, &console);
    if (commit(&s))
        fail("the console's return was refused");
    atomic_primary(&s, 1, &other);
    if (commit_flags(&s, false, true))
        fail("a gma500 flip under an owner was refused");
    pipe_vblank(1);
    pipe_vblank(1);
    atomic_primary(&s, 1, &front[1]);
    if (commit_flags(&s, true, false) != -EOPNOTSUPP)
        fail("a typed show over a legacy framebuffer not the owner's was admitted");
    atomic_primary(&s, 1, &console);
    commit_flags(&s, false, true);
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&front[0].image);
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev))
        fail("an owner stayed after the console's return");
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}
/* An idle owner (its typed front retired) whose pipe a gma500
 * flip moved to another legacy framebuffer still finishes before a blocking
 * legacy commit: a SETCRTC of that framebuffer (setcrtc) is not refused, and
 * its atomic_remove_fb, with the owner still alive without the SETCRTC, passes
 * on the first try (the plane off, the CRTC on) and finishes the owner. */
static void atomic_other_legacy_finish(const struct panel *panel, bool setcrtc)
{
    struct drm_atomic_state s;
    struct buffer console, other, front;
    struct capture c;
    char *log;
    capture_begin(&c);
    atomic_console(panel, &console);
    buffer_init(&other, &xrgb8888, 1280, 800, A1G_OTHER_OFFSET, false);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    set_config(1, &front, &panel_mode, 0, 0);
    atomic_primary(&s, 1, &console);
    if (commit(&s))
        fail("the console's return was refused");
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&front.image);
    atomic_primary(&s, 1, &other);
    if (commit_flags(&s, false, true))
        fail("a gma500 flip under an idle owner was refused");
    pipe_vblank(1);
    pipe_vblank(1);
    if (setcrtc && set_config(1, &other, &panel_mode, 0, 0))
        fail("a SETCRTC of the flipped legacy framebuffer under an idle owner was refused");
    if (setcrtc && poulsback_display_psb_source_retained(&owner.dev))
        fail("an idle owner stayed after a blocking legacy commit");
    if (remove_fb(1, &other) || planes[1].state->fb || !crtcs[1].base.state->enable ||
        poulsback_display_psb_source_retained(&owner.dev))
        fail("the flipped legacy framebuffer was not removed on the first try");
    if (set_config(1, &console, &panel_mode, 0, 0) || *slot(DSPBBASE) != MODEL_CONSOLE_OFFSET)
        fail("fbdev's restore after the removal did not show the console");
    poulsback_display_psb_finish(&owner.dev);
    log = capture_end(&c);
    if (pin_balance(log, A1G_OTHER_OFFSET))
        fail("the flipped legacy framebuffer's removal left its pin");
    free(log);
    typed_free(&front);
}
/* A typed mode set writes the new image's stride and base where gma500
 * writes a legacy one's, before the panel is lit: the lit plane
 * never reads past the image with the old stride. */
static void atomic_mode_base_order(const struct panel *panel)
{
    struct buffer console, front, small;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    struct capture c, inner;
    char *log, *stride, *base, *lit;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    typed_init(&small, &xrgb8888, 1024, 600, 1);
    set_config(1, &front, &panel_mode, 0, 0);
    capture_begin(&inner);
    if (set_config(1, &small, &small_mode, 0, 0))
        fail("a typed mode set was refused");
    log = capture_end(&inner);
    stride = strstr(log, "W B.stride 0x00001000\n");
    base = strstr(log, "W B.base ");
    lit = strstr(log, "W PP_CONTROL 0x00000001\n");
    if (!stride || !base || !lit || stride > lit || base > lit)
        fail("a typed mode set lit the panel before the image's stride and base");
    free(log);
    remove_fb(1, &small);
    set_config(1, &console, &panel_mode, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&small.image);
    atomic_finish(&console, &front);
    typed_free(&front);
    typed_free(&small);
    free(capture_end(&c));
}
/* The witness's extra frame is the scanned timing's: under
 * the panel fitter a 75 Hz user mode on the 60 Hz panel scans the panel's
 * frame (17 ms here), never the user mode's (14 ms), and the console's own
 * recorded mode is that user mode too. */
static void atomic_witness_scanned(const struct panel *panel)
{
    struct buffer console, front[2];
    struct drm_display_mode fast = user_mode(1024, 768);
    struct capture c, inner;
    char *log;
    unsigned int k;
    fast.htotal = 1344;
    fast.vtotal = 806;
    fast.clock = 81250; /* 13.4 ms a frame: msleep 14 */
    capture_begin(&c);
    atomic_console(panel, &console);
    set_config(1, &console, &fast, 0, 0);
    typed_init(&front[0], &xrgb8888, 1024, 768, 0);
    typed_init(&front[1], &xrgb8888, 1024, 768, 1);
    set_config(1, &front[0], &fast, 0, 0);
    set_config(1, &front[1], &fast, 0, 0);
    capture_begin(&inner);
    if (set_config_active(1, &front[1], &fast, 0, 0, false, "atomic_active"))
        fail("ACTIVE 0 in a 75 Hz user mode was refused");
    log = capture_end(&inner);
    if (!strstr(log, "msleep 17\nR B.conf = 0x00000000\n") || strstr(log, "msleep 14\n"))
        fail("the stop's witness waited for the user mode's frame, not the scanned one");
    free(log);
    set_config_active(1, &front[1], &fast, 0, 0, true, "atomic_active");
    set_config(1, &console, &fast, 0, 0);
    pipe_vblank(1);
    pipe_vblank(1);
    for (k = 0; k < 2; k++)
        poulsback_display_psb_retire(&front[k].image);
    poulsback_display_psb_finish(&owner.dev);
    if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
        fail("the scanned-witness scenario left an owner or admission behind");
    typed_free(&front[0]);
    typed_free(&front[1]);
    free(capture_end(&c));
}
/* A compositor's exit after a typed mode set: the console comes
 * back in the typed mode, and fbdev's restore of the console's own mode
 * passes: the owner keeps the console's recorded mode. */
static void atomic_close_after_mode(const struct panel *panel)
{
    struct buffer console, front, small;
    struct drm_display_mode small_mode = user_mode(1024, 600);
    struct capture c;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    typed_init(&small, &xrgb8888, 1024, 600, 1);
    set_config(1, &front, &panel_mode, 0, 0);
    if (set_config(1, &small, &small_mode, 0, 0))
        fail("a typed mode set was refused");
    ret = remove_fb(1, &small);
    if (ret || planes[1].state->fb != &console.fb)
        fail("a compositor's exit in a typed mode did not give the console back");
    ret = set_config(1, &console, &panel_mode, 0, 0);
    if (ret || *slot(PIPEBSRC) != (1279U << 16 | 799U))
        fail("fbdev's restore after a typed mode set did not return to the console's mode");
    pipe_vblank(1);
    pipe_vblank(1);
    poulsback_display_psb_retire(&small.image);
    atomic_finish(&console, &front);
    typed_free(&front);
    typed_free(&small);
    free(capture_end(&c));
}

/* The same rule on Oak Trail, whose DSPBSURF names the framebuffer and whose DSPBLINOFF holds the
 * pan: a panned framebuffer passes, and either register moved alone marks the pipe and refuses the
 * first typed show. */
static void atomic_foreign_plane_oaktrail(const struct panel *panel)
{
    static const u32 pan = 32 * 1344 * 4 + 64 * 4;
    static const struct {
        u32 surf, linoff;
        bool lost;
    } rows[] = {{0, 0, false}, {pan, 0, true}, {0x100000, 0, true}, {0, 0x1000, true}};
    static const struct psb_ops ops = {.lvds_mask = 1 << 1, OAKTRAIL_MODEL_OPS};
    struct buffer console, wide, front;
    struct drm_atomic_state s;
    struct capture c;
    unsigned int i;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    buffer_init(&wide, &xrgb8888, 1344, 832, MODEL_CONSOLE_OFFSET, false);
    model_mrst = true;
    owner.ops = &ops;
    owner.regmap = oaktrail_regmap;
    if (set_config(1, &wide, &panel_mode, 64, 32) || *slot(DSPBSURF) != MODEL_CONSOLE_OFFSET ||
        *slot(DSPBLINOFF) != pan)
        fail("oaktrail: a panned framebuffer's surface and offset");
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        *slot(DSPBSURF) = MODEL_CONSOLE_OFFSET + rows[i].surf;
        *slot(DSPBLINOFF) = pan + rows[i].linoff;
        poulsback_display_psb_plane_audit(&owner.dev);
        if (owner.poulsback_display_plane_lost[1] != rows[i].lost)
            fail(rows[i].lost ? "oaktrail: the audit did not mark a plane moved by one register"
                              : "oaktrail: the audit marked a panned framebuffer");
        owner.poulsback_display_plane_lost[1] = false;
    }
    *slot(DSPBSURF) = MODEL_CONSOLE_OFFSET;
    *slot(DSPBLINOFF) = pan;
    if (set_config(1, &console, &panel_mode, 0, 0) || *slot(DSPBLINOFF))
        fail("oaktrail: the console did not replace the panned framebuffer");
    for (i = 1; i < ARRAY_SIZE(rows); i++) {
        *slot(DSPBSURF) = MODEL_CONSOLE_OFFSET + rows[i].surf;
        *slot(DSPBLINOFF) = rows[i].linoff;
        atomic_primary(&s, 1, &front);
        if (commit_flags(&s, false, false) != -ESTALE || owner.poulsback_display_owners[1])
            fail("oaktrail: a typed show took over a plane moved by one register");
    }
    typed_free(&front);
    reset_device(panel);
    free(capture_end(&c));
}

/* A client left a legacy framebuffer shown from another line or column on: the first typed show
 * over it is refused as a client's request, not logged as a driver fault, and nothing changes. At
 * position 0 the same show passes. */
static void atomic_first_show_over_panned(const struct panel *panel)
{
    static const int at[][2] = {{0, 32}, {64, 0}};
    struct buffer console, wide, front;
    struct drm_atomic_state s;
    struct capture c;
    unsigned int i, faults, refusals;
    u32 base;
    capture_begin(&c);
    atomic_console(panel, &console);
    typed_init(&front, &xrgb8888, 1280, 800, 0);
    buffer_init(&wide, &xrgb8888, 1344, 832, MODEL_CONSOLE_OFFSET, false);
    for (i = 0; i < ARRAY_SIZE(at); i++) {
        if (set_config(1, &wide, &panel_mode, at[i][0], at[i][1]))
            fail("a legacy client's panned framebuffer was refused");
        base = *slot(DSPBBASE);
        faults = driver_faults;
        refusals = client_refusals;
        atomic_primary(&s, 1, &front);
        if (commit_flags(&s, false, false) != -EOPNOTSUPP || owner.poulsback_display_owners[1] ||
            *slot(DSPBBASE) != base || planes[1].state->fb != &wide.fb)
            fail("a first typed show over a panned framebuffer was not refused unchanged");
        if (driver_faults != faults || client_refusals == refusals)
            fail("a first typed show over a panned framebuffer was logged as a driver fault");
    }
    if (set_config(1, &console, &panel_mode, 0, 0))
        fail("the console did not replace the panned framebuffer");
    atomic_primary(&s, 1, &front);
    if (commit_flags(&s, false, false) || planes[1].state->fb != &front.fb)
        fail("the first typed show over the console at position 0 was refused");
    atomic_finish(&console, &front);
    typed_free(&front);
    free(capture_end(&c));
}

/* Each chip's regmap names the plane and pipe registers that the typed path writes. */
static void regmaps(void)
{
    const struct psb_offset *const maps[3] = {psb_regmap, oaktrail_regmap, cdv_regmap};
    unsigned int chip, p;
    for (chip = 0; chip < 3; chip++)
        for (p = 0; p < 2; p++) {
            const struct psb_offset *map = &maps[chip][p];
            const u32 surface = p ? DSPBSURF : DSPASURF, linear = p ? DSPBBASE : DSPABASE;
            if (map->cntr != (p ? DSPBCNTR : DSPACNTR) || map->base != (chip ? surface : linear) ||
                map->surf != surface || map->linoff != (p ? DSPBLINOFF : DSPALINOFF) ||
                map->stride != (p ? DSPBSTRIDE : DSPASTRIDE) ||
                map->size != (p ? DSPBSIZE : DSPASIZE) || map->src != (p ? PIPEBSRC : PIPEASRC) ||
                map->conf != (p ? PIPEBCONF : PIPEACONF))
                fail("a chip's regmap names another register");
        }
}

static void atomic_checks(void)
{
    unsigned int i;
    regmaps();
    for (i = 0; i < ARRAY_SIZE(panels); i++) {
        atomic_test_only(&panels[i]);
        atomic_first_show(&panels[i]);
        atomic_first_show_over_panned(&panels[i]);
        atomic_late_pipe(&panels[i]);
        atomic_late_vt(&panels[i]);
        atomic_late_shows(&panels[i]);
        atomic_late_two_pipes(&panels[i]);
        atomic_late_fbdev_both(&panels[i]);
        atomic_scanout(&panels[i]);
        atomic_in_fences(&panels[i]);
        atomic_writer_array(&panels[i]);
        atomic_out_fence_unknown(&panels[i]);
        atomic_held_legacy(&panels[i]);
        atomic_blocking_latch(&panels[i]);
        atomic_latch_single_target(&panels[i]);
        blocking_legacy_pin_failure_is_atomic(&panels[i]);
        atomic_overlay_out_fence_result(&panels[i]);
        atomic_properties(&panels[i]);
        atomic_back_during_flip(&panels[i]);
        atomic_same_flip(&panels[i]);
        atomic_dpms_idle(&panels[i]);
        atomic_dpms_wake(&panels[i]);
        atomic_first_show_remode(&panels[i]);
        atomic_uncovered_remode(&panels[i]);
        atomic_foreign_plane(&panels[i]);
        atomic_foreign_plane_oaktrail(&panels[i]);
        atomic_pipe_off_lines(&panels[i]);
        atomic_pipe_state_witness(&panels[i]);
        atomic_unstopped_mode_set(&panels[i]);
        atomic_refused_pll(&panels[i]);
        atomic_unstopped_enable_store(&panels[i]);
        atomic_unstopped_tail_writes(&panels[i]);
        atomic_map_source_loss(&panels[i]);
        atomic_active_after_dpms(&panels[i]);
        atomic_close_pipe_off(&panels[i]);
        atomic_crtc_disable(&panels[i]);
        atomic_crtc_reenable(&panels[i]);
        atomic_crtc_only_off_on(&panels[i]);
        atomic_primary_off(&panels[i]);
        atomic_dark_first_show(&panels[i]);
        atomic_dark_first_show_abort(&panels[i]);
        atomic_window_reclaim(&panels[i]);
        atomic_event_no_plane(&panels[i]);
        atomic_gamma(&panels[i]);
        atomic_dark_store_missed(&panels[i]);
        atomic_typed_over_other_legacy(&panels[i]);
        atomic_other_legacy_finish(&panels[i], true);
        atomic_other_legacy_finish(&panels[i], false);
        atomic_close_after_mode(&panels[i]);
        atomic_mode_base_order(&panels[i]);
        atomic_witness_scanned(&panels[i]);
    }
}

/* framebuffer.c's legacy create over drm_framebuffer.c's fill and init: the
 * core has checked the format, the pitch against the width and that a
 * modifier comes only with DRM_MODE_FB_MODIFIERS. */
#define DRM_MODE_FB_MODIFIERS (1 << 1)
struct drm_mode_fb_cmd2 {
    u32 width, height, pixel_format, flags;
    u32 handles[4], pitches[4], offsets[4];
    u64 modifier[4];
};
static const struct drm_format_info *drm_get_format_info(struct drm_device *dev,
                                                         const struct drm_mode_fb_cmd2 *cmd)
{
    (void)dev;
    static const struct drm_format_info xbgr8888 = {24, {4}, DRM_FORMAT_XBGR8888, 1};
    return cmd->pixel_format == DRM_FORMAT_XRGB8888   ? &xrgb8888
           : cmd->pixel_format == DRM_FORMAT_XBGR8888 ? &xbgr8888
                                                      : NULL;
}
static void drm_helper_mode_fill_fb_struct(struct drm_device *dev, struct drm_framebuffer *fb,
                                           const struct drm_format_info *info,
                                           const struct drm_mode_fb_cmd2 *cmd)
{
    fb->dev = dev;
    fb->format = drm_get_format_info(dev, cmd);
    fb->width = cmd->width;
    fb->height = cmd->height;
    memcpy(fb->pitches, cmd->pitches, sizeof(fb->pitches));
    memcpy(fb->offsets, cmd->offsets, sizeof(fb->offsets));
    fb->modifier = cmd->modifier[0];
}
/* From here on any commit can name the framebuffer. */
static struct drm_gem_object *addfb_object;
static int addfb_refs, addfb_init_ret;
static int drm_framebuffer_init(struct drm_device *dev, struct drm_framebuffer *fb,
                                const struct drm_framebuffer_funcs *funcs)
{
    (void)dev;
    if (funcs != &psb_fb_funcs)
        fail("a legacy framebuffer without psb_fb_funcs");
    if (fb->obj[0] != addfb_object || addfb_refs < 1)
        fail("a legacy framebuffer findable over an object that was not checked or referenced");
    if (addfb_init_ret)
        return addfb_init_ret;
    return 0;
}
/* drm_property.c and drm_connector.c: the "scaling mode" property
 * psb_create_scaling_property creates, recorded for scaling_property_checks. */
struct drm_prop_enum_list {
    int type;
    const char *name;
};
static const struct drm_prop_enum_list *created_enum;
static int created_enum_count;
static struct drm_property created_scaling = {.name = "scaling mode"};
static struct drm_property *drm_property_create_enum(struct drm_device *dev, u32 flags,
                                                     const char *name,
                                                     const struct drm_prop_enum_list *props,
                                                     int num_values)
{
    (void)dev;
    if (flags || strcmp(name, "scaling mode"))
        fail("scaling mode enum with other flags or name");
    created_enum = props;
    created_enum_count = num_values;
    return &created_scaling;
}
/* The object of the client's handle, which names it for one lookup only: another thread's
 * GEM_CLOSE can give the handle to another object at once. */
static struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, u32 handle)
{
    static struct drm_gem_object other;
    (void)file, (void)handle;
    if (addfb_refs)
        return &other;
    addfb_refs = 1;
    return addfb_object;
}
static void drm_gem_object_get(struct drm_gem_object *obj)
{
    if (obj != addfb_object || !addfb_refs)
        fail("another object's reference taken");
    addfb_refs++;
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
    if (obj != addfb_object || !addfb_refs)
        fail("another object's reference put");
    addfb_refs--;
}
static bool poulsback_framebuffer_yuv(u32 format)
{
    return format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_XBGR8888;
}
#if LINUX_SERIES >= 703
/* The planes' lists: XRGB8888 stands for the primary's, which has no XBGR8888. */
static bool drm_any_plane_has_format(struct drm_device *dev, u32 format, u64 modifier)
{
    (void)dev;
    return format == DRM_FORMAT_XRGB8888 && modifier == DRM_FORMAT_MOD_LINEAR;
}
#endif
static struct drm_framebuffer *poulsback_framebuffer_create(struct drm_device *dev,
                                                            struct drm_gem_object *obj,
                                                            const struct drm_mode_fb_cmd2 *cmd)
{
    (void)dev, (void)obj, (void)cmd;
    fail("a legacy framebuffer made a typed one");
    return NULL;
}
#include "framebuffer-c.current.inc"

/* The legacy ADDFB2 of CMD over OBJECT into FB. */
static int addfb(struct drm_framebuffer *fb, const struct drm_mode_fb_cmd2 *cmd,
                 struct drm_gem_object *object)
{
    addfb_object = object;
    int ret;
    addfb_refs = 0;
    struct drm_framebuffer *made =
        psb_user_framebuffer_create(&owner.dev, NULL, drm_get_format_info(&owner.dev, cmd), cmd);
    ret = IS_ERR(made) ? (int)PTR_ERR(made) : 0;
    if (addfb_refs != !ret)
        fail("ADDFB2 left the object without the framebuffer's reference, or with one too many");
    if (!ret) {
        *fb = *made;
        kfree(made);
    }
    return ret;
}

/* IGT kms_addfb_basic's refusals on a 1024x768 XRGB8888 dumb object of
 * exactly 768 lines at pitch 4096, and kms_invalid_mode's clocks on pipe B. */
static void legacy_addfb(const char *name, u32 height, u32 pitch, u32 offset, u32 flags,
                         u64 modifier, size_t bytes)
{
    struct drm_gem_object object = {.size = bytes, .dev = &owner.dev};
    struct drm_mode_fb_cmd2 cmd = {.width = 1024,
                                   .height = height,
                                   .flags = flags,
                                   .pixel_format = DRM_FORMAT_XRGB8888,
                                   .pitches = {pitch},
                                   .offsets = {offset},
                                   .modifier = {modifier}};
    struct drm_framebuffer fb = {0};
    flush_palette();
    printf("addfb %s: %d\n", name, addfb(&fb, &cmd, &object));
}
/* On Poulsbo the legacy primary's DSPBASE is the object's GTT offset plus
 * the framebuffer's plane offset plus the pan, so the plane's first pixel is shown;
 * zero offset keeps the object's offset. */
static void legacy_plane_offset(const char *name, u32 at, int x, int y)
{
    struct buffer fb;
    const u32 object = 0x00400000U;
    u32 expected;
    reset_device(&panels[0]);
    buffer_init(&fb, &xrgb8888, (u32)panel_mode.hdisplay + 16, (u32)panel_mode.vdisplay + 4, object,
                false);
    fb.fb.offsets[0] = at;
    fb.object.base.size += at;
    expected = object + at + (u32)y * fb.fb.pitches[0] + (u32)x * 4;
    if (set_config(1, &fb, &panel_mode, x, y) != 0 || *slot(DSPBBASE) != expected)
        fail("poulsbo legacy primary did not scan out from the plane offset");
    printf("poulsbo legacy plane %s DSPBBASE 0x%08x\n", name, *slot(DSPBBASE));
}
static void legacy_checks(void)
{
    static const int clocks[] = {68900, 400000, 400001, 0x7fffffff};
    struct drm_display_mode mode = {0};
    unsigned int i;
    flush_palette();
    printf("=== legacy ADDFB2 and mode clocks\n");
    legacy_addfb("exact", 768, 4096, 0, 0, 0, 4096 * 768);
    legacy_addfb("too-high", 769, 4096, 0, 0, 0, 4096 * 768);
    legacy_addfb("bo-too-small", 768, 4096, 0, 0, 0, 4096 * 767);
    legacy_addfb("bad-pitch-65536", 768, 65536, 0, 0, 0, 4096 * 768);
    legacy_addfb("offset-64", 768, 4096, 64, 0, 0, 4096 * 768);
    legacy_addfb("offset-64-room", 768, 4096, 64, 0, 0, 4096 * 768 + 64);
    legacy_addfb("linear-modifier", 768, 4096, 0, DRM_MODE_FB_MODIFIERS, DRM_FORMAT_MOD_LINEAR,
                 4096 * 768);
    legacy_addfb("bad-modifier", 768, 4096, 0, DRM_MODE_FB_MODIFIERS, ~0ULL, 4096 * 768);
    /* A plane offset starts a pixel or is refused at ADDFB2, before any commit. */
    legacy_addfb("offset-4-pixel", 768, 4096, 4, 0, 0, 4096 * 768 + 4);
    legacy_addfb("offset-2-mid-pixel", 768, 4096, 2, 0, 0, 4096 * 768 + 64);
    legacy_addfb("offset-8190-mid-pixel", 768, 4096, 8190, 0, 0, 4096 * 768 + 8192);
#if LINUX_SERIES >= 703
    {
        /* A format that no plane shows. The other series leave it to the commit's check. */
        struct drm_gem_object object = {.size = 4096 * 768, .dev = &owner.dev};
        struct drm_mode_fb_cmd2 cmd = {
            .width = 1024, .height = 768, .pixel_format = DRM_FORMAT_XBGR8888, .pitches = {4096}};
        struct drm_framebuffer fb = {0};
        if (addfb(&fb, &cmd, &object) != -EINVAL)
            fail("ADDFB2 took a format that no plane shows");
    }
#endif
    /* An init that fails gives the reference and the framebuffer back. */
    addfb_init_ret = -ENOMEM;
    legacy_addfb("init-refused", 768, 4096, 0, 0, 0, 4096 * 768);
    addfb_init_ret = 0;
    printf("=== legacy primary plane offset (Poulsbo)\n");
    legacy_plane_offset("offset-0", 0, 0, 0);
    legacy_plane_offset("offset-8192", 8192, 0, 0);
    legacy_plane_offset("offset-64-pan", 64, 16, 4);
    reset_device(&panels[0]);
    for (i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        mode.clock = clocks[i];
        printf("mode_valid clock %d: %d\n", clocks[i],
               (int)psb_intel_helper_funcs.mode_valid(&crtcs[1].base, &mode));
    }

    /* SDVO B on Poulsbo pipe A: the mode keeps the dot clock; the DPLL
     * runs at it times the link's pixel multiplier and says so in its
     * multiplier field, which the encoder's DTD never sees (i915
     * intel_sdvo.c, EMGD). 65 MHz doubles, 108 MHz does not. */
    {
        static const int sdvo_clocks[] = {65000, 108000};
        for (i = 0; i < sizeof(sdvo_clocks) / sizeof(sdvo_clocks[0]); i++) {
            struct drm_display_mode m = panel_mode;
            struct gma_clock_t clock = {0};
            int mult = gma_sdvo_pixel_multiplier(sdvo_clocks[i]);
            u32 dpll;
            m.clock = sdvo_clocks[i];
            if (!psb_intel_crtc_pll(&crtcs[0].base, &m, mult, &clock))
                fail("no PLL for an SDVO dot clock");
            psb_intel_crtc_program(&crtcs[0].base, &m, &m, &clock, false, mult, false);
            dpll = *slot(DPLL_A);
            if (m.clock != sdvo_clocks[i] || !(dpll & DPLL_DVO_HIGH_SPEED) ||
                ((dpll >> SDVO_MULTIPLIER_SHIFT_HIRES) & 0xf) != (u32)(mult - 1) ||
                clock.dot < sdvo_clocks[i] * mult * 99 / 100 ||
                clock.dot > sdvo_clocks[i] * mult * 101 / 100)
                fail("SDVO pipe A DPLL does not carry the pixel multiplier");
            printf("sdvo pipe A clock %d: multiplier %d, PLL dot %d, DPLL_A 0x%08x\n",
                   sdvo_clocks[i], mult, clock.dot, dpll);
        }
        *slot(PIPEACONF) = 0;
        *slot(DPLL_A) = 0;
    }
}

static void framebuffer_identity(void)
{
    struct drm_framebuffer fb = {.funcs = &psb_fb_funcs};
    puts("framebuffer identity: null, legacy, typed, foreign, no funcs");
    if (psb_framebuffer_is_legacy(NULL) || !psb_framebuffer_is_legacy(&fb))
        fail("legacy framebuffer identity");
    fb.funcs = &typed_fb_funcs;
    if (psb_framebuffer_is_legacy(&fb))
        fail("typed framebuffer identity");
    {
        const struct drm_framebuffer_funcs foreign = {1};
        fb.funcs = &foreign;
        if (psb_framebuffer_is_legacy(&fb))
            fail("foreign framebuffer identity");
    }
    fb.funcs = NULL;
    if (psb_framebuffer_is_legacy(&fb))
        fail("missing framebuffer funcs");
}

/* drm_vblank.c's scanout query (drm_crtc_vblank_helper_get_vblank_timestamp)
 * on pipe B, 1440 pixels a line, vblank lines 800-822 of 823: lines and pixels
 * from the end of vblank, negative from the count's boundary. The counter's top byte is
 * the frame's low byte, which the query masks off. The pixel count runs in the
 * pipe's HTOTAL width, scanout_width, which an Oak Trail HDMI pipe scales to its
 * 200 MHz clock: hpos stays in the mode's pixels. */
static u32 scanout_width;
static void scanout_at(const char *name, u32 conf, u32 pixel, bool clocks,
                       const struct drm_display_mode *mode)
{
    int vpos = 7777, hpos = 7777, refs = power_refs, forced = power_forced;
    ktime_t stime = -1, etime = -1;
    bool ok;
    u32 width = scanout_width ? scanout_width : (u32)mode->crtc_htotal;
    *slot(PIPEBCONF) = conf;
    *slot(PIPEBFRAMEPIXEL) = 0xab000000 | pixel;
    *slot(HTOTAL_B) = ((width - 1) << 16) | (1280 - 1);
    flush_palette();
    printf("=== scanout %s\n", name);
    ok = psb_intel_helper_funcs.get_scanout_position(
        &crtcs[1].base, false, &vpos, &hpos, clocks ? &stime : NULL, clocks ? &etime : NULL, mode);
    flush_palette();
    printf("scanout %s: %d, vpos %d hpos %d, clocks %s\n", name, ok, vpos, hpos,
           stime == -1 && etime == -1           ? "unset"
           : stime > 0 && etime == stime + 1000 ? "in order"
                                                : "wrong");
    if (ok) {
        u32 count = poulsback_display_vblank_count(
            5, pixel, ((width - 1) << 16) | (1280 - 1),
            ((mode->crtc_vblank_end - 1) << 16) | (mode->crtc_vblank_start - 1), 0);
        bool in_vblank = vpos < 0 || hpos < 0;
        if ((count == 6) != (pixel >= (u32)(mode->crtc_vblank_start - 1) * width) ||
            (count == 6) != in_vblank)
            fail("scanout position and vblank count disagree");
        if (hpos <= -mode->crtc_htotal || hpos >= mode->crtc_htotal)
            fail("scanout hpos outside the mode's line");
    }
    /* IRQ context: the query may only take a reference that is already held. */
    if (power_refs != refs || irqs_off || power_forced != forced)
        fail("scanout power reference, forced power or interrupts left off");
}
static void scanout_checks(void)
{
    struct drm_display_mode mode = {.crtc_hsync_start = 1328,
                                    .crtc_htotal = 1440,
                                    .crtc_vblank_start = 800,
                                    .crtc_vblank_end = 823,
                                    .crtc_vtotal = 823};
    const u32 on = PIPEACONF_ENABLE, frame = 1440 * 823;
    scanout_at("first pixel", on, 0, true, &mode);
    scanout_at("last pixel before boundary", on, 798 * 1440 + 1439, true, &mode);
    scanout_at("vblank boundary", on, 799 * 1440, true, &mode);
    scanout_at("before the last line's hsync", on, 799 * 1440 + 1327, true, &mode);
    scanout_at("the last line's hsync", on, 799 * 1440 + 1328, true, &mode);
    scanout_at("inside vblank", on, 811 * 1440, true, &mode);
    scanout_at("last pixel", on, frame - 1, true, &mode);
    scanout_at("past the frame", on, 0xffffff, true, &mode);
    scanout_at("no clocks asked", on, 400 * 1440, false, &mode);
    mode.crtc_vblank_end = 820; /* vblank ends 3 lines before the frame does */
    scanout_at("short vblank, inside it", on, 811 * 1440, true, &mode);
    scanout_at("short vblank, first pixel", on, 0, true, &mode);
    mode.crtc_vblank_end = 823;
    scanout_width = 3 * 1440; /* the pipe's clock three times the pixel clock */
    scanout_at("scaled width, mid frame past the mode's total", on, 500 * 3 * 1440 + 9, true,
               &mode);
    scanout_at("scaled width, last pixel before boundary", on, 798 * 3 * 1440 + 3 * 1440 - 1, true,
               &mode);
    scanout_at("scaled width, vblank boundary", on, 799 * 3 * 1440, true, &mode);
    scanout_at("scaled width, last pixel", on, 3 * frame - 1, true, &mode);
    scanout_width = 0;
    scanout_at("disabled pipe", 0, 0, true, &mode);
    power_off = true;
    scanout_at("island off", on, 0, true, &mode);
    power_off = false;
    mode.crtc_htotal = 0;
    scanout_at("no timings", on, 0, true, &mode);
    *slot(PIPEBCONF) = *slot(PIPEBFRAMEPIXEL) = 0;
}

static void drain_release(struct work_struct *work)
{
    (void)work;
    puts("drain release");
}

/* --- GEM objects, the connector properties, the encoder and pipe helpers, lastclose --- */

static struct page gem_page_model[2] = {{.pfn = 0x1234}, {.pfn = 0x1235}};
static struct page *gem_page_list[2] = {&gem_page_model[0], &gem_page_model[1]};

/* A BO of two pages in the model aperture; in_gart pins, mapped: its pages and module reference. */
static void gem_reset(struct psb_gem_object *o, int in_gart, bool mapped)
{
    memset(o, 0, sizeof(*o));
    o->base.dev = &owner.dev;
    o->base.size = 2 * PAGE_SIZE;
    o->resource.start = MODEL_APERTURE_BASE + 0x100000U;
    o->resource.end = o->resource.start + 2 * PAGE_SIZE - 1;
    o->in_gart = in_gart;
    owner.poulsback_display_users = owner.poulsback_display_bindings = mapped && in_gart > 0;
    if (mapped) {
        o->pages = gem_page_list;
        o->poulsback_pages_module_ref = true;
    }
    resv_lock_error = pages_wc_error = pages_wb_error = 0;
    resv_sets_held = NULL;
    module_get_refused = false;
    gem_pages_result = gem_page_list;
}
static void gem_show(const char *what, int ret, const struct psb_gem_object *o)
{
    flush_palette();
    printf(
        "%s: ret %d in_gart %d display_pins %d held %d pages %d module_ref %d free_put %d admitted %d\n",
        what, ret, o->in_gart, o->poulsback_display_pins, o->poulsback_held, o->pages != NULL,
        o->poulsback_pages_module_ref, o->poulsback_put_after_free, admitted);
}
#define GEM_PIN(name, setup, display)                                                              \
    do {                                                                                           \
        printf("=== gem pin %s\n", name);                                                          \
        setup;                                                                                     \
        gem_show("pin", psb_gem_pin_for(&gem, display), &gem);                                     \
    } while (0)
#define GEM_UNPIN(name, setup, display)                                                            \
    do {                                                                                           \
        printf("=== gem unpin %s\n", name);                                                        \
        setup;                                                                                     \
        psb_gem_unpin_for(&gem, display);                                                          \
        gem_show("unpin", 0, &gem);                                                                \
    } while (0)

/* The object's mmap: a shared map at the object's fake offset only (the dumb map
 * offset, or a dma-buf map at offset 0); copy-on-write and shifted maps refused. */
static void gem_mmap_checks(struct psb_gem_object *gem)
{
    static const struct {
        const char *name;
        unsigned long flags, pgoff;
    } rows[] = {
        {"shared", VM_SHARED | VM_MAYWRITE, 0x100},
        {"shared read-only", VM_SHARED, 0x100},
        {"shared of a read-only file", 0, 0x100},
        {"private (copy-on-write)", VM_MAYWRITE, 0x100},
        {"shared, page offset 1", VM_SHARED | VM_MAYWRITE, 0x101},
    };
    gem->base.vma_node.start = 0x100;
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        struct vm_area_struct vma = {.vm_flags = rows[i].flags, .vm_pgoff = rows[i].pgoff};
        int ret = psb_gem_mmap(&gem->base, &vma);
        printf("=== gem mmap %s\nmmap: %d flags %#lx prot %#lx\n", rows[i].name, ret, vma.vm_flags,
               vma.vm_page_prot);
    }
    gem->base.vma_node.start = 0;
}

/* gem.c's first CPU fault on a mapping pins the object: while the Oak Trail
 * overlay's display cycle holds the gate the fault waits for the cycle's end
 * and resumes the client, which faults again and gets its page; a signal while
 * waiting resumes it too. A gate the cycle left closed (display island of
 * unknown state) or a held object still refuses (SIGBUS). */
static void gem_fault_show(struct psb_gem_object *gem)
{
    struct vm_area_struct vma = {.vm_start = 0x40000000UL, .vm_private_data = &gem->base};
    struct vm_fault vmf = {.vma = &vma, .address = 0x40001000UL, .pgoff = 1};
    vm_fault_t ret = psb_gem_fault(&vmf);
    printf("fault: %#x mmapping %d in_gart %d users %u\n", ret, gem->mmapping, gem->in_gart,
           owner.poulsback_display_users);
}
static void gem_fault_checks(struct psb_gem_object *gem)
{
    use_real_gem = true;
    printf("=== gem fault, gate open\n");
    gem_reset(gem, 0, false);
    gem_fault_show(gem);
    printf("=== gem fault, display cycle running\n");
    gem_reset(gem, 0, false);
    owner.poulsback_display_cycling = true;
    gem_fault_show(gem);
    gem_fault_show(gem);
    printf("=== gem fault, display cycle running, signal while waiting\n");
    gem_reset(gem, 0, false);
    owner.poulsback_display_cycling = true;
    cycle_wait_signal = true;
    gem_fault_show(gem);
    cycle_wait_signal = false;
    owner.poulsback_display_cycling = false;
    printf("=== gem fault, display cycle leaves the island unknown\n");
    gem_reset(gem, 0, false);
    owner.poulsback_display_cycling = true;
    cycle_wait_unknown = true;
    gem_fault_show(gem);
    gem_fault_show(gem);
    cycle_wait_unknown = false;
    owner.poulsback_display_cycling = owner.poulsback_display_island_unknown = false;
    printf("=== gem fault, held object\n");
    gem_reset(gem, 0, false);
    gem->poulsback_held = -EIO;
    gem_fault_show(gem);
    printf("=== gem fault, display cycle ends between the refusal and the wait\n");
    gem_reset(gem, 0, false);
    owner.poulsback_display_cycling = true;
    cycle_end_lock = &owner.mmap_mutex;
    cycle_end_flag = &owner.poulsback_display_cycling;
    gem_fault_show(gem);
    if (cycle_end_lock || owner.poulsback_display_cycling)
        fail("the fault never dropped its lock for the wait");
    gem_fault_show(gem);
    printf("=== gem fault, system sleep\n");
    gem_reset(gem, 0, false);
    owner.poulsback_sleep_prepared = true;
    gem_fault_show(gem);
    owner.poulsback_sleep_prepared = false;
    use_real_gem = false;
}

/* Each fault inserts the page of the object that its address maps, of its stolen pages (the
 * console's framebuffer) as of its own; also in what a client left of a map whose first page it
 * unmapped, where the VMA starts at page 1. */
static void gem_fault_pages(struct psb_gem_object *gem)
{
    const u32 stolen_base = owner.stolen_base;
    struct capture c;
    use_real_gem = true;
    owner.stolen_base = MODEL_STOLEN_BASE;
    capture_begin(&c);
    for (unsigned int k = 0; k < 6; k++) {
        const unsigned int page = k % 3 > 0, cut = k % 3 == 2, stolen = k / 3;
        struct vm_area_struct vma = {.vm_start = 0x40000000UL + cut * PAGE_SIZE,
                                     .vm_pgoff = 0x100 + cut,
                                     .vm_private_data = &gem->base};
        struct vm_fault vmf = {
            .vma = &vma, .address = 0x40000000UL + page * PAGE_SIZE, .pgoff = 0x100 + page};
        gem_reset(gem, 1, !stolen);
        gem->base.vma_node.start = 0x100;
        gem->stolen = stolen;
        gem->mmapping = 1;
        gem->offset = 3 * PAGE_SIZE;
        if (psb_gem_fault(&vmf) != VM_FAULT_NOPAGE ||
            inserted_pfn !=
                (stolen ? MODEL_STOLEN_BASE / PAGE_SIZE + 3 + page : gem_page_model[page].pfn))
            fail(stolen ? "a fault mapped another page of a stolen object"
                        : "a fault mapped another page of an object");
    }
    free(capture_end(&c));
    owner.stolen_base = stolen_base;
    use_real_gem = false;
}

#undef psb_gem_pin
#undef psb_gem_unpin
/* psb_gem_pin and psb_gem_unpin over an object's whole life. Only the first pin maps the pages and
 * only the last unpin takes them back: out of the GTT first, then their caching, then the pages,
 * and the module reference last. A display owner's pin counts apart, so a plain unpin never takes
 * it. */
static void gem_pin_life(struct psb_gem_object *gem)
{
    static const char *const again = "resv lock\nresv unlock\n";
    const u32 scratch = 0x10000009U, at = 0x100;
    struct capture c;
    char *log;
    int i;
    capture_begin(&c);
    gem_reset(gem, 0, false);
    if (psb_gem_pin(gem) || gem->in_gart != 1 || gem->poulsback_display_pins ||
        gem->pages != gem_page_list || !gem->poulsback_pages_module_ref ||
        gtt_table[at] != 0x01234009U || gtt_table[at + 1] != 0x01235009U ||
        owner.poulsback_display_bindings != 1 || owner.poulsback_display_users != 1)
        fail("the first pin did not map the object and count itself once");
    free(capture_end(&c));
    capture_begin(&c);
    if (psb_gem_pin(gem) || gem->in_gart != 2 || psb_gem_display_pin(gem) || gem->in_gart != 3 ||
        gem->poulsback_display_pins != 1)
        fail("a further pin was refused or miscounted");
    for (i = 2; i > 0; i--) {
        psb_gem_unpin(gem);
        if (gem->in_gart != i || gem->poulsback_display_pins != 1 || gem->poulsback_held)
            fail("an unpin with pins left miscounted");
    }
    log = capture_end(&c);
    for (i = 0; !strncmp(log + i * strlen(again), again, strlen(again)); i++)
        ;
    if (i != 4 || log[i * strlen(again)] || gtt_table[at] != 0x01234009U ||
        owner.poulsback_display_bindings != 1 || owner.poulsback_display_users != 1)
        fail("a pin or unpin between the first and the last touched the mapping");
    free(log);
    capture_begin(&c);
    psb_gem_display_unpin(gem);
    log = capture_end(&c);
    if (strcmp(log, "resv lock\n"
                    "W gtt[0x00100..0x00101] 0x10000009..0x10000009 step 0x0\n"
                    "R gtt[0x00101] = 0x10000009\n"
                    "set wb 2\nput pages\nresv unlock\nmodule_put\n"))
        fail("the last unpin took the pages back in another order");
    free(log);
    if (gem->in_gart || gem->poulsback_display_pins || gem->pages || gem->poulsback_held ||
        gem->poulsback_pages_module_ref || gtt_table[at] != scratch ||
        gtt_table[at + 1] != scratch || owner.poulsback_display_bindings ||
        owner.poulsback_display_users)
        fail("the last unpin left a mapping, page or count behind");
    /* The plain last unpin, and one that would take a display owner's pin. */
    capture_begin(&c);
    if (psb_gem_pin(gem) || gem->in_gart != 1)
        fail("an object was not pinned again after its last unpin");
    gem->in_gart = INT_MAX;
    if (psb_gem_pin(gem) != -EOVERFLOW || gem->in_gart != INT_MAX || gem->poulsback_held ||
        owner.poulsback_display_bindings != 1 || owner.poulsback_display_users != 1)
        fail("a pin past the last count was taken or left something behind");
    gem->in_gart = 1;
    psb_gem_unpin(gem);
    if (gem->in_gart || gem->pages || gem->poulsback_held || gtt_table[at] != scratch ||
        owner.poulsback_display_bindings || owner.poulsback_display_users)
        fail("the plain last unpin left a mapping, page or count behind");
    if (psb_gem_display_pin(gem))
        fail("a display pin was refused");
    psb_gem_unpin(gem);
    if (gem->in_gart != 1 || gem->poulsback_display_pins != 1 || gem->poulsback_held != -EBUSY ||
        gtt_table[at] != 0x01234009U)
        fail("a plain unpin took a display owner's pin");
    if (psb_gem_pin(gem) != -EBUSY || gem->in_gart != 1)
        fail("a held object was pinned");
    /* Refused before it has the pages: nothing is left. After that: the pages stay, and with them
     * the hold. */
    gem_reset(gem, 0, false);
    gtt_table[at] = gtt_table[at + 1] = scratch;
    module_get_refused = true;
    if (psb_gem_pin(gem) != -ENODEV || gem->in_gart || gem->pages || gem->poulsback_held ||
        gem->poulsback_pages_module_ref || owner.poulsback_display_bindings ||
        owner.poulsback_display_users || gtt_table[at] != scratch)
        fail("a pin without the module reference left something behind");
    gem_reset(gem, 0, false);
    gem_pages_result = ERR_PTR(-ENOMEM);
    if (psb_gem_pin(gem) != -ENOMEM || gem->in_gart || gem->pages || gem->poulsback_held ||
        gem->poulsback_pages_module_ref || owner.poulsback_display_bindings ||
        owner.poulsback_display_users || gtt_table[at] != scratch)
        fail("a pin without pages left something behind");
    gem_reset(gem, 0, false);
    pages_wc_error = -EINVAL;
    if (psb_gem_pin(gem) != -EINVAL || gem->in_gart || gem->pages != gem_page_list ||
        gem->poulsback_held != -EINVAL || !gem->poulsback_pages_module_ref ||
        owner.poulsback_display_bindings || owner.poulsback_display_users ||
        gtt_table[at] != scratch)
        fail("a pin that failed half-way gave its pages back or counted");
    gem_reset(gem, 0, false);
    store_groups_left = 0;
    if (psb_gem_pin(gem) != -ESTALE || gem->in_gart || gem->pages != gem_page_list ||
        gem->poulsback_held != -ESTALE || !gem->poulsback_pages_module_ref ||
        owner.poulsback_display_bindings || owner.poulsback_display_users ||
        gtt_table[at] != scratch)
        fail("a pin whose GTT store was refused gave its pages back or counted");
    store_groups_left = -1;
    /* The GTT still maps the pages of an unpin whose store was refused: none may be freed. */
    gem_reset(gem, 0, false);
    if (psb_gem_pin(gem))
        fail("a pin was refused");
    free(capture_end(&c));
    capture_begin(&c);
    store_groups_left = 0;
    psb_gem_unpin(gem);
    store_groups_left = -1;
    log = capture_end(&c);
    if (strcmp(log, "resv lock\ngem hold (locked) -116\nresv unlock\n") ||
        gem->pages != gem_page_list || gem->poulsback_held != -ESTALE ||
        !gem->poulsback_pages_module_ref || owner.poulsback_display_bindings != 1 ||
        owner.poulsback_display_users != 1 || gtt_table[at] != 0x01234009U)
        fail("an unpin whose GTT store was refused gave mapped pages back");
    free(log);
    gtt_table[at] = gtt_table[at + 1] = scratch;
    gem_reset(gem, 0, false);
}

static void gem_checks(void)
{
    static struct psb_gem_object gem;
    struct dma_buf *buffer;
    entered = 1; /* the GTT words go under drm_dev_enter */
    printf("=== gem export stolen\n");
    gem.stolen = true;
    buffer = psb_gem_export(&gem.base, 0);
    printf("export: %d legacy %d\n", IS_ERR(buffer) ? (int)PTR_ERR(buffer) : 0, legacy_exports);
    printf("=== gem export pages\n");
    gem.stolen = false;
    buffer = psb_gem_export(&gem.base, 0);
    printf("export: %d legacy %d\n", IS_ERR(buffer) ? (int)PTR_ERR(buffer) : 0, legacy_exports);
    gem_mmap_checks(&gem);
    gem_fault_checks(&gem);
    gem_fault_pages(&gem);

    GEM_PIN("held", (gem_reset(&gem, 0, false), gem.poulsback_held = -EIO), false);
    GEM_PIN("admission refused", (gem_reset(&gem, 0, false), admission_refused = -ENODEV), false);
    GEM_PIN("reservation refused", (gem_reset(&gem, 0, false), resv_lock_error = -EINTR), false);
    GEM_PIN("held while locking", (gem_reset(&gem, 0, false), resv_sets_held = &gem.poulsback_held),
            false);
    GEM_PIN("already mapped, display", gem_reset(&gem, 1, true), true);
    GEM_PIN("already mapped, plain", gem_reset(&gem, 1, true), false);
    GEM_PIN("already mapped, no pages", gem_reset(&gem, 1, false), false);
    GEM_PIN("already mapped, pages lost, module reference kept",
            (gem_reset(&gem, 1, true), gem.pages = NULL), false);
    GEM_PIN("already mapped, no module reference",
            (gem_reset(&gem, 1, true), gem.poulsback_pages_module_ref = false), false);
    GEM_PIN("stolen", (gem_reset(&gem, 0, false), gem.stolen = true), false);
    GEM_PIN("pin count overflow", gem_reset(&gem, INT_MAX, true), false);
    GEM_PIN("module reference refused", (gem_reset(&gem, 0, false), module_get_refused = true),
            false);
    GEM_PIN("pages refused", (gem_reset(&gem, 0, false), gem_pages_result = ERR_PTR(-ENOMEM)),
            false);
    GEM_PIN("cache change refused", (gem_reset(&gem, 0, false), pages_wc_error = -EINVAL), false);
    GEM_PIN("first pin, display", gem_reset(&gem, 0, false), true);
    GEM_PIN("first pin, plain", gem_reset(&gem, 0, false), false);

    GEM_UNPIN("held", (gem_reset(&gem, 1, true), gem.poulsback_held = -EIO), false);
    GEM_UNPIN("admission refused", (gem_reset(&gem, 1, true), admission_refused = -ENODEV), false);
    GEM_UNPIN("reservation refused", (gem_reset(&gem, 1, true), resv_lock_error = -EINTR), false);
    GEM_UNPIN("held while locking",
              (gem_reset(&gem, 1, true), resv_sets_held = &gem.poulsback_held), false);
    GEM_UNPIN("never pinned", (gem_reset(&gem, 0, true), warn_expected = true), false);
    warn_expected = false;
    GEM_UNPIN("no pages", gem_reset(&gem, 1, false), false);
    GEM_UNPIN("pages lost, module reference kept", (gem_reset(&gem, 1, true), gem.pages = NULL),
              false);
    GEM_UNPIN("display without its pin", gem_reset(&gem, 1, true), true);
    GEM_UNPIN("plain on a display pin", (gem_reset(&gem, 1, true), gem.poulsback_display_pins = 1),
              false);
    GEM_UNPIN("display, pins remain", (gem_reset(&gem, 2, true), gem.poulsback_display_pins = 1),
              true);
    GEM_UNPIN("plain, pins remain", gem_reset(&gem, 2, true), false);
    GEM_UNPIN("stolen", (gem_reset(&gem, 1, false), gem.stolen = true), false);
    GEM_UNPIN("cache restore refused", (gem_reset(&gem, 1, true), pages_wb_error = -EINVAL), false);
    GEM_UNPIN("last, display", (gem_reset(&gem, 1, true), gem.poulsback_display_pins = 1), true);
    GEM_UNPIN("last, plain", gem_reset(&gem, 1, true), false);
    GEM_UNPIN("last, object being freed", (gem_reset(&gem, 1, true), gem.poulsback_freeing = true),
              false);

    printf("=== gem display wrappers\n");
    gem_reset(&gem, 0, false);
    gem_show("display pin", psb_gem_display_pin(&gem), &gem);
    psb_gem_display_unpin(&gem);
    gem_show("display unpin", 0, &gem);
    gem_pin_life(&gem);
    entered = 0;
}

static void print_probed_modes(struct drm_connector *connector, int ret)
{
    struct drm_display_mode *m;
    printf("get_modes: ret %d\n", ret);
    list_for_each_entry(m, &connector->probed_modes, head)
    {
        printf("mode %dx%d flags 0x%x valid %d\n", m->hdisplay, m->vdisplay, m->flags,
               (int)psb_intel_lvds_mode_valid(connector, m));
    }
}

/* psb_intel_sdvo_set_property_body's margin rule on a TV/LVDS output: a
 * margin's cached left and right values and its partner's store follow a value
 * the SDVO device took only; a refused SET_OVERSCAN_H returns -EIO and keeps
 * them (gma_connector_apply restores the set property's own store). */
static void sdvo_property_checks(void)
{
    static struct drm_property left = {.name = "left_margin"}, right = {.name = "right_margin"};
    static struct drm_object_properties props = {2, {&left, &right}, {5, 5}};
    struct psb_intel_sdvo port = {0};
    struct sdvo_connector_model model = {.connector = {.dev = &owner.dev,
                                                       .name = "LVDS-2",
                                                       .base = {&props},
                                                       .attached = &port.base},
                                         .sdvo = {.output_flag = SDVO_OUTPUT_LVDS0,
                                                  .left = &left,
                                                  .right = &right,
                                                  .max_hscan = 32,
                                                  .left_margin = 5,
                                                  .right_margin = 5}};
    struct psb_intel_sdvo_connector *c = &model.sdvo;
    int ret;
    port.base.type = INTEL_OUTPUT_SDVO;
    puts("=== sdvo margin taken");
    sdvo_last_cmd = 0;
    ret = psb_intel_sdvo_set_property_body(&model.connector, &left, 10);
    printf("set left 10: ret %d margins %u %u right store %llu\n", ret, c->left_margin,
           c->right_margin, props.values[1]);
    if (ret || sdvo_last_cmd != SDVO_CMD_SET_OVERSCAN_H || c->left_margin != 10 ||
        c->right_margin != 10 || props.values[1] != 10)
        fail("SDVO margin: a taken SET_OVERSCAN_H did not update the margins and partner store");
    puts("=== sdvo margin refused");
    sdvo_refuse = true;
    ret = psb_intel_sdvo_set_property_body(&model.connector, &left, 20);
    sdvo_refuse = false;
    printf("set left 20: ret %d margins %u %u right store %llu\n", ret, c->left_margin,
           c->right_margin, props.values[1]);
    if (ret != -EIO)
        fail("SDVO margin: a refused SET_OVERSCAN_H did not return -EIO");
    if (c->left_margin != 10 || c->right_margin != 10)
        fail("SDVO margin: a refused SET_OVERSCAN_H changed the cached margins");
    if (props.values[1] != 10)
        fail("SDVO margin: a refused SET_OVERSCAN_H changed the partner store");
}

static void connector_checks(void)
{
    static struct drm_property scaling = {.name = "scaling mode"},
                               backlight = {.name = "backlight"}, other = {.name = "other"},
                               foreign = {.name = "foreign"};
    struct gma_connector_state state = {0};
    static struct drm_object_properties props = {3, {&scaling, &backlight, &other}, {1, 2, 3}};
    struct drm_connector *connector = &lvds_connector;
    u64 *stored, value = 0x77;
    struct drm_property *all[] = {&scaling, &backlight, &other, &foreign};
    unsigned int i;
    int ret;
    connector->dev = &owner.dev;
    connector->base.properties = &props;
    owner.dev.mode_config.scaling_mode_property = &scaling;
    owner.backlight_property = &backlight;
    for (i = 0; i < 4; i++) {
        printf("=== connector property %u\n", i);
        stored = gma_connector_property(connector, all[i]);
        printf("slot %d\n", stored ? (int)(stored - props.values) : -1);
    }
    for (i = 0; i < 4; i += 3) {
        printf("=== connector get %s\n", i ? "unknown" : "known");
        value = 0x77;
        ret = gma_connector_atomic_get_property(connector, &state.base, all[i], &value);
        printf("get: ret %d value %llu\n", ret, value);
    }
    printf("=== connector get slot 2\n");
    props.values[2] = 0xabc; /* a value no other slot or default holds */
    value = 0x77;
    ret = gma_connector_atomic_get_property(connector, &state.base, &other, &value);
    printf("get: ret %d value 0x%llx\n", ret, value);
    props.values[2] = 3;
    printf("=== lvds set unknown property\n");
    printf("set: ret %d\n",
           psb_intel_lvds_atomic_set_property(connector, &state.base, &foreign, 5));
    for (i = 0; i < 5; i++) {
        printf("=== lvds set scaling mode %u\n", i);
        bitmap_zero(state.set, DRM_OBJECT_MAX_PROPERTY);
        ret = psb_intel_lvds_atomic_set_property(connector, &state.base, &scaling, i);
        printf("set: ret %d staged %d stored %llu\n", ret,
               test_bit(0, state.set) ? (int)state.values[0] : -1, props.values[0]);
    }
    printf("=== lvds set backlight, then the commit's apply\n");
    bitmap_zero(state.set, DRM_OBJECT_MAX_PROPERTY);
    ret = psb_intel_lvds_atomic_set_property(connector, &state.base, &backlight, 55);
    value = 0x77;
    gma_connector_atomic_get_property(connector, &state.base, &backlight, &value);
    printf("set: ret %d get %llu stored %llu\n", ret, value, props.values[1]);
    {
        struct drm_atomic_state commit = {.dev = &owner.dev};
        commit.connectors[0].ptr = connector;
        commit.connectors[0].new_state = &state.base;
        ret = gma_connector_apply(&commit);
        printf("applied: ret %d stored %llu\n", ret, props.values[1]);
    }
    printf("=== lvds set other stored property\n");
    bitmap_zero(state.set, DRM_OBJECT_MAX_PROPERTY);
    ret = psb_intel_lvds_atomic_set_property(connector, &state.base, &other, 9);
    printf("set: ret %d stored %llu\n", ret, props.values[2]);
    for (i = 0; i < 2; i++) {
        struct drm_atomic_state commit = {.dev = &owner.dev};
        printf("=== sdvo set %s\n", i ? "refused" : "accepted");
        sdvo_set_result = i ? -EIO : 0;
        sdvo_set_property_seen = NULL;
        sdvo_set_connector_seen = NULL;
        vga_connector.base.properties = &props;
        bitmap_zero(state.set, DRM_OBJECT_MAX_PROPERTY);
        ret = psb_intel_sdvo_atomic_set_property(&vga_connector, &state.base, &backlight, 1234 + i);
        printf("sdvo set: ret %d sent %s\n", ret, sdvo_set_property_seen ? "now" : "not yet");
        commit.connectors[1].ptr = &vga_connector;
        commit.connectors[1].new_state = &state.base;
        props.values[1] = 7;
        ret = gma_connector_apply(&commit);
        printf("sdvo apply: ret %d stored %llu property %s\n", ret, props.values[1],
               sdvo_set_property_seen == &backlight ? "passed" : "lost");
        printf("sdvo connector %s\n",
               sdvo_set_connector_seen == &vga_connector ? "passed" : "lost");
    }
    printf("=== a commit's panel backlight, then an SDVO value refused: both stores back\n");
    {
        static struct drm_object_properties vga_props = {1, {&other}, {5}};
        struct gma_connector_state vga_state = {0};
        struct drm_atomic_state commit = {.dev = &owner.dev};
        props.values[1] = 40;
        bitmap_zero(state.set, DRM_OBJECT_MAX_PROPERTY);
        psb_intel_lvds_atomic_set_property(connector, &state.base, &backlight, 60);
        vga_connector.base.properties = &vga_props;
        gma_connector_atomic_set_value(&vga_connector, &vga_state.base, &other, 9);
        sdvo_set_result = -EIO;
        commit.connectors[0].ptr = connector;
        commit.connectors[0].new_state = &state.base;
        commit.connectors[1].ptr = &vga_connector;
        commit.connectors[1].new_state = &vga_state.base;
        ret = gma_connector_apply(&commit);
        printf("apply: ret %d backlight stored %llu sdvo stored %llu\n", ret, props.values[1],
               vga_props.values[0]);
        if (!ret || props.values[1] != 40 || vga_props.values[0] != 5)
            fail("a refused connector value left another connector's value applied");
        sdvo_set_result = 0;
    }
    /* A commit applies the slots it set and no other, those past an i386 word's bits included. */
    {
        static struct drm_property first = {.name = "first"}, last = {.name = "last"};
        static struct drm_object_properties many = {.count = DRM_OBJECT_MAX_PROPERTY};
        struct gma_connector_state vga_state = {0};
        struct drm_atomic_state commit = {.dev = &owner.dev};
        many.properties[0] = &first;
        many.properties[DRM_OBJECT_MAX_PROPERTY - 1] = &last;
        many.values[0] = 3;
        vga_connector.base.properties = &many;
        commit.connectors[1].ptr = &vga_connector;
        commit.connectors[1].new_state = &vga_state.base;
        sdvo_set_property_seen = NULL;
        if (gma_connector_apply(&commit) || sdvo_set_property_seen)
            fail("a commit that sets no connector property applied one");
        if (gma_connector_atomic_set_value(&vga_connector, &vga_state.base, &first, 8) ||
            gma_connector_atomic_set_value(&vga_connector, &vga_state.base, &last, 9) ||
            gma_connector_apply(&commit) || sdvo_set_property_seen != &last ||
            many.values[0] != 8 || many.values[DRM_OBJECT_MAX_PROPERTY - 1] != 9)
            fail("the first or the last property slot was not applied");
        gma_connector_unapply(&commit);
        if (many.values[0] != 3 || many.values[DRM_OBJECT_MAX_PROPERTY - 1])
            fail("the first or the last property slot was not put back");
        sdvo_set_property_seen = NULL;
        gma_connector_unapply(&commit);
        if (sdvo_set_property_seen)
            fail("a second roll-back sent a property again");
    }
    /* A reset frees the state it replaces. */
    {
        struct drm_connector_state *old = vga_connector.state;
        connector_state_destroyed = NULL;
        gma_connector_reset(&vga_connector);
        if (!old || connector_state_destroyed != old || !vga_connector.state ||
            vga_connector.state->connector != &vga_connector)
            fail("a connector's reset");
    }
    vga_connector.base.properties = NULL;
    sdvo_property_checks();
    printf("=== lvds get_modes: Dell EDID\n");
    INIT_LIST_HEAD(&connector->probed_modes);
    connector->ddc = (void *)0x1234;
    owner.mode_dev.panel_fixed_mode = &panel_mode;
    ret = psb_intel_lvds_get_modes(connector);
    print_probed_modes(connector, ret);
    printf("=== lvds get_modes: LOOX fallback (no EDID)\n");
    INIT_LIST_HEAD(&connector->probed_modes);
    connector->ddc = NULL;
    ret = psb_intel_lvds_get_modes(connector);
    print_probed_modes(connector, ret);
    printf("=== lvds get_modes: Oak Trail (no DDC read, fixed mode and scaled modes)\n");
    INIT_LIST_HEAD(&connector->probed_modes);
    connector->ddc = (void *)0x1234;
    model_mrst = true;
    ret = psb_intel_lvds_get_modes(connector);
    print_probed_modes(connector, ret);
    model_mrst = false;
    printf("=== lvds mode_valid and bounds fixup\n");
    {
        static const struct {
            const char *label;
            int w, h;
            unsigned int flags;
            enum drm_mode_status want_valid;
            bool want_fixup;
        } cases[] = {
            {"native 1280x800", 1280, 800, 0, MODE_OK, true},
            {"scaled 800x600", 800, 600, 0, MODE_OK, true},
            {"interlaced 1024x768i", 1024, 768, DRM_MODE_FLAG_INTERLACE, MODE_NO_INTERLACE, false},
            {"doublescan 800x600", 800, 600, DRM_MODE_FLAG_DBLSCAN, MODE_NO_DBLESCAN, false},
            {"wider 1281x800", 1281, 800, 0, MODE_PANEL, false},
            {"taller 1280x801", 1280, 801, 0, MODE_PANEL, false},
            {"oversize 1600x1200", 1600, 1200, 0, MODE_PANEL, false},
            {"zero width 0x600", 0, 600, 0, MODE_BAD, false},
            {"zero height 800x0", 800, 0, 0, MODE_BAD, false},
        };
        struct drm_crtc *saved_crtc = lvds.base.crtc;
        unsigned int c;
        lvds.base.crtc = &crtcs[1].base;
        for (c = 0; c < ARRAY_SIZE(cases); c++) {
            struct drm_display_mode req = user_mode(cases[c].w, cases[c].h);
            struct drm_display_mode adj = req;
            struct drm_crtc_state cs = {.mode = req, .adjusted_mode = req};
            struct gma_connector_state conn_s = {
                .base = {.crtc = &crtcs[1].base, .connector = connector}};
            enum drm_mode_status status;
            bool fixed;
            int ac_ret;
            req.flags = cases[c].flags;
            cs.mode.flags = cases[c].flags;
            status = psb_intel_lvds_mode_valid(connector, &req);
            fixed = psb_intel_lvds_mode_fixup(&lvds.base, &req, &adj);
            ac_ret = psb_intel_lvds_atomic_check(&lvds.base, &cs, &conn_s.base);
            if (status != cases[c].want_valid || fixed != cases[c].want_fixup ||
                (ac_ret == 0) != cases[c].want_fixup)
                fail("lvds mode bounds check mismatch");
            printf("%s: valid %d fixup %d atomic %d\n", cases[c].label, (int)status, (int)fixed,
                   ac_ret);
        }
        lvds.base.crtc = saved_crtc;
    }
}

static void helper_event_disable(struct drm_encoder *encoder)
{
    event("encoder disable", encoder == &lvds.base ? 0 : 1);
}
static void helper_event_dpms(struct drm_encoder *encoder, int mode)
{
    event(encoder == &lvds.base ? "encoder 0 dpms" : "encoder 1 dpms", mode);
}
static void helper_crtc_disable(struct drm_crtc *crtc)
{
    event("crtc disable", crtc == &crtcs[0].base ? 0 : 1);
}
static void helper_crtc_dpms(struct drm_crtc *crtc, int mode)
{
    event(crtc == &crtcs[0].base ? "crtc 0 dpms" : "crtc 1 dpms", mode);
}

static void display_checks(void)
{
    static const struct drm_encoder_helper_funcs lvds_helpers = {.disable = helper_event_disable,
                                                                 .dpms = helper_event_dpms};
    static const struct drm_encoder_helper_funcs sdvo_helpers = {.dpms = helper_event_dpms};
    static const struct drm_encoder_helper_funcs no_helpers = {0};
    static const struct drm_crtc_helper_funcs crtc0_helpers = {.disable = helper_crtc_disable,
                                                               .dpms = helper_crtc_dpms};
    static const struct drm_crtc_helper_funcs crtc1_helpers = {.dpms = helper_crtc_dpms};
    const struct drm_encoder_helper_funcs *saved_encoders[2] = {lvds.base.helper_private,
                                                                vga_encoder.base.helper_private};
    const struct drm_crtc_helper_funcs *saved_crtcs[2] = {crtcs[0].base.helper_private,
                                                          crtcs[1].base.helper_private};
    struct drm_crtc *saved_encoder_crtc[2] = {lvds.base.crtc, vga_encoder.base.crtc};
    unsigned int i;
    struct drm_plane_state plane_new = {0}, plane_old = {0};
    struct drm_crtc_state crtc_new = {0}, crtc_old = {0};
    struct drm_atomic_state state = {0};
    int ret;

    printf("=== disable unused: disable preferred, else dpms off\n");
    lvds.base.helper_private = &lvds_helpers;
    vga_encoder.base.helper_private = &sdvo_helpers;
    crtcs[0].base.helper_private = &crtc0_helpers;
    crtcs[1].base.helper_private = &crtc1_helpers;
    lvds.base.crtc = vga_encoder.base.crtc = &crtcs[0].base;
    for (i = 0; i < 2; i++) {
        crtcs[i].base.enabled = true;
        crtcs[i].panel_dpms = DRM_MODE_DPMS_ON;
        crtcs[i].programmed = true;
    }
    psb_intel_disable_unused(&owner.dev);
    printf("encoders crtc %d %d\n", lvds.base.crtc != NULL, vga_encoder.base.crtc != NULL);
    for (i = 0; i < 2; i++)
        printf("crtc %u enabled %d panel_dpms %d programmed %d\n", i, crtcs[i].base.enabled,
               crtcs[i].panel_dpms, crtcs[i].programmed);
    printf("=== disable unused: an encoder with neither disable nor dpms\n");
    vga_encoder.base.helper_private = &no_helpers;
    lvds.base.crtc = vga_encoder.base.crtc = &crtcs[0].base;
    psb_intel_disable_unused(&owner.dev);
    printf("encoders crtc %d %d\n", lvds.base.crtc != NULL, vga_encoder.base.crtc != NULL);
    lvds.base.helper_private = saved_encoders[0];
    vga_encoder.base.helper_private = saved_encoders[1];
    crtcs[0].base.helper_private = saved_crtcs[0];
    crtcs[1].base.helper_private = saved_crtcs[1];
    lvds.base.crtc = saved_encoder_crtc[0];
    vga_encoder.base.crtc = saved_encoder_crtc[1];

    state.planes[0].ptr = &planes[0];
    state.planes[0].new_state = &plane_new;
    state.planes[0].old_state = &plane_old;
    printf("=== primary check: no crtc\n");
    printf("check: ret %d\n", psb_intel_primary_atomic_check(&planes[0], &state));
    printf("=== primary check: crtc not in the state\n");
    plane_new.crtc = &crtcs[0].base;
    printf("check: ret %d\n", psb_intel_primary_atomic_check(&planes[0], &state));
    state.crtcs[0].ptr = &crtcs[0].base;
    state.crtcs[0].new_state = &crtc_new;
    state.crtcs[0].old_state = &crtc_old;
    for (i = 0; i < 2; i++) {
        printf("=== primary check: crtc in the state, helper %s\n", i ? "refuses" : "accepts");
        check_plane_result = i ? -EINVAL : 0;
        checked_plane = NULL;
        checked_crtc = NULL;
        ret = psb_intel_primary_atomic_check(&planes[0], &state);
        printf("check: ret %d plane %s crtc %s\n", ret,
               checked_plane == &plane_new ? "new" : "other",
               checked_crtc == &crtc_new ? "new" : "other");
    }
    check_plane_result = 0;
    checked_plane = NULL; /* no pointer to this frame outlives it */
    checked_crtc = NULL;

    printf("=== lastclose: fbdev first, then the display finish\n");
    lock_all_base = lock_all_calls;
    last_close(&owner.dev);
    printf("lastclose done after %u modeset lock-alls\n", lock_all_calls - lock_all_base);
#if LINUX_SERIES >= 612
    /* A forced restore (SysRq-v) finishes nothing: the owners are a running master's. */
    {
        struct drm_client_dev client = {.dev = &owner.dev};
        struct capture c;
        lock_all_base = lock_all_calls;
        capture_begin(&c);
        ret = psb_fbdev_client_restore(&client, true);
        free(capture_end(&c));
        if (ret || !restore_forced || lock_all_calls != lock_all_base)
            fail("a forced restore was not forced, or ran the last close's finish");
    }
#endif
}

/* A mode set on Oak Trail's HDMI pipe B with FRONT in MODE, through the HDMI connector
 * (set_config routes the panel's). */
static int hdmi_set_config(struct buffer *front, const struct drm_display_mode *mode)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    add_crtc(&s, 1);
    add_plane(&s, 1);
    add_connector(&s, 1);
    s.crtcs[1].new_state->mode = *mode;
    s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = true;
    *s.planes[1].new_state = (struct drm_plane_state){.fb = &front->fb, .crtc = &crtcs[1].base};
    s.connectors[1].new_state->crtc = &crtcs[1].base;
    return commit(&s);
}

static void oaktrail_checks(void)
{
    static const struct psb_ops mrst_ops = {.lvds_mask = 1 << 0, OAKTRAIL_MODEL_OPS};
    static const struct drm_encoder_helper_funcs oaktrail_lvds_funcs = {
        .mode_fixup = psb_intel_lvds_mode_fixup,
        .atomic_check = psb_intel_lvds_atomic_check,
        .mode_set = oaktrail_lvds_mode_set,
    };
    static const struct drm_crtc_helper_funcs oaktrail_crtc_funcs = {
        .dpms = gma_crtc_dpms,
        .mode_set = oaktrail_crtc_mode_set,
        .mode_set_base = gma_pipe_set_base,
        .prepare = gma_crtc_prepare,
        .commit = gma_crtc_commit,
    };
    static struct drm_property scaling;
    static struct drm_object_properties lvds_props = {1, {&scaling}, {DRM_MODE_SCALE_FULLSCREEN}};
    static struct drm_object_properties sdvo_props = {1, {&scaling}, {DRM_MODE_SCALE_FULLSCREEN}};
    struct buffer scaled_fb;
    struct drm_display_mode mode_800 = user_mode(800, 600);
    struct drm_display_mode adj_800;
    unsigned int rot;

    printf("=== oaktrail pipe A LVDS PFIT_CONTROL preservation\n");
    reset_device(&panels[0]);
    model_mrst = true;
    owner.ops = &mrst_ops;
    owner.core_freq = 200;
    owner.dev.mode_config.scaling_mode_property = &scaling;
    lvds_connector.base.properties = &lvds_props;
    vga_connector.base.properties = &sdvo_props;
    lvds.base.possible_crtcs = 1U << 0;
    vga_encoder.base.possible_crtcs = 1U << 0;
    lvds.base.helper_private = &oaktrail_lvds_funcs;
    crtcs[0].base.helper_private = &oaktrail_crtc_funcs;
    buffer_init(&scaled_fb, &xrgb8888, 800, 600, 0x01000000U, false);
    if (set_config(0, &scaled_fb, &mode_800, 0, 0) != 0)
        fail("oaktrail pipe A LVDS modeset failed");
    if (*slot(PFIT_CONTROL) != PFIT_ENABLE)
        fail("oaktrail_crtc_mode_set cleared PFIT_CONTROL for LVDS");
    if (*slot(PIPEASRC) != ((799U << 16) | 599U))
        fail("oaktrail_crtc_mode_set did not program PIPEASRC");
    printf("oaktrail LVDS PFIT_CONTROL 0x%08x PIPEASRC 0x%08x\n", *slot(PFIT_CONTROL),
           *slot(PIPEASRC));

    /* On pipe A: the primary plane off on the running pipe (bit 31 off, DSPASURF
     * written again after it, then one vblank before the pin returns), then on again with
     * its surface. */
    printf("=== oaktrail pipe A primary plane off and on\n");
    {
        struct drm_atomic_state s;
        struct capture c;
        char *log, *cntr, *surf, *wait;
        const struct psb_offset *saved = owner.regmap;
        /* Oak Trail's own map: DSPASURF is the plane's base register. */
        owner.regmap = oaktrail_regmap;
        atomic_primary(&s, 0, &scaled_fb);
        if (commit(&s) || !(*slot(DSPACNTR) & DISPLAY_PLANE_ENABLE))
            fail("oaktrail pipe A primary plane not on before its off");
        capture_begin(&c);
        atomic_primary(&s, 0, NULL);
        if (commit(&s) || !(*slot(PIPEACONF) & PIPEACONF_ENABLE) ||
            *slot(DSPACNTR) & DISPLAY_PLANE_ENABLE)
            fail("oaktrail pipe A primary off was refused or left the plane on");
        log = capture_end(&c);
        cntr = strstr(log, "W A.cntr ");
        surf = cntr ? strstr(cntr, "W A.surf ") : NULL;
        wait = surf ? strstr(surf, "mdelay 20\n") : NULL;
        if (!wait || !strstr(wait, "unpin 0x01000000\n"))
            fail("oaktrail pipe A primary off: not DSPACNTR, DSPASURF, a vblank, then the unpin");
        free(log);
        atomic_primary(&s, 0, &scaled_fb);
        if (commit(&s) || !(*slot(DSPACNTR) & DISPLAY_PLANE_ENABLE) ||
            *slot(MRST_DSPABASE) != scaled_fb.object.offset)
            fail("oaktrail pipe A primary on did not show its surface");
        owner.regmap = saved;
    }

    printf("=== oaktrail pipe A non-LVDS PFIT_CONTROL clearing\n");
    *slot(PIPEACONF) = 0;
    lvds_connector.encoder = NULL;
    lvds.base.crtc = NULL;
    vga_connector.encoder = &vga_encoder.base;
    vga_encoder.base.crtc = &crtcs[0].base;
    planes[0].state->fb = &scaled_fb.fb;
    adj_800 = panel_mode;
    oaktrail_crtc_mode_set(&crtcs[0].base, &mode_800, &adj_800, 0, 0, NULL);
    if (*slot(PFIT_CONTROL) != 0)
        fail("oaktrail_crtc_mode_set did not clear PFIT_CONTROL for non-LVDS");
    printf("oaktrail non-LVDS PFIT_CONTROL 0x%08x\n", *slot(PFIT_CONTROL));

    /* The SDVO output routed alone reads its scaling mode only when the
     * connector has the property: NO_SCALE centres the mode in the adjusted timings and
     * FULLSCREEN takes them; a connector without it (SDVO VGA attaches none), or with
     * only another property, keeps the fullscreen default. */
    printf("=== oaktrail SDVO scaling property present and absent\n");
    {
        static struct drm_property margin = {.name = "left_margin"};
        static struct drm_object_properties none = {0, {NULL}, {0}};
        static struct drm_object_properties other = {1, {&margin}, {DRM_MODE_SCALE_NO_SCALE}};
        static struct drm_object_properties no_scale = {1, {&scaling}, {DRM_MODE_SCALE_NO_SCALE}};
        static const struct {
            const char *name;
            struct drm_object_properties *props;
            int hdisplay;
        } rows[] = {
            {"no-scale", &no_scale, 800},
            {"fullscreen", &sdvo_props, 0},
            {"absent", &none, 0},
            {"other-only", &other, 0},
        };
        u32 htotal;
        for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
            vga_connector.base.properties = rows[r].props;
            *slot(owner.regmap[0].htotal) = 0;
            oaktrail_crtc_mode_set(&crtcs[0].base, &mode_800, &adj_800, 0, 0, NULL);
            htotal = *slot(owner.regmap[0].htotal);
            printf("oaktrail SDVO scaling %s HTOTAL 0x%08x\n", rows[r].name, htotal);
            if ((htotal & 0xffffU) !=
                    (u32)((rows[r].hdisplay ? rows[r].hdisplay : adj_800.crtc_hdisplay) - 1) ||
                htotal >> 16 != (u32)(adj_800.crtc_htotal - 1))
                fail("oaktrail SDVO mode set did not follow the connector's scaling mode");
        }
        vga_connector.base.properties = &sdvo_props;
    }

    /* As on Poulsbo, the PLL runs at the dot clock times the link's pixel multiplier, which its
     * multiplier field and the encoder's clock rate name too. */
    {
        static const struct {
            int clock, mult;
        } rows[] = {{25175, 4}, {65000, 2}, {108000, 1}};
        struct drm_display_mode m = panel_mode;
        struct capture c;
        capture_begin(&c);
        for (size_t r = 0; r < ARRAY_SIZE(rows); r++) {
            u32 dpll;
            m.clock = rows[r].clock;
            oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL);
            dpll = *slot(owner.regmap[0].dpll);
            if (gma_sdvo_pixel_multiplier(m.clock) != rows[r].mult ||
                mrst_sdvo_target != rows[r].clock * rows[r].mult || !(dpll & DPLL_DVO_HIGH_SPEED) ||
                ((dpll >> SDVO_MULTIPLIER_SHIFT_HIRES) & 0xf) != (u32)(rows[r].mult - 1))
                fail("oaktrail SDVO PLL does not carry the pixel multiplier");
        }
        /* The driver's own search: common clocks that no divisors meet exactly. */
        {
            static const struct {
                int clock;
                u32 fp, dpll;
            } words[] = {{65000, 0x0004004fU, 0xd4020010U},
                         {74250, 0x0020005bU, 0xd4010010U},
                         {148500, 0x0020005bU, 0xd4010000U},
                         {108000, 0x00080058U, 0xd4020000U}};
            mrst_sdvo_search = true;
            for (size_t r = 0; r < ARRAY_SIZE(words); r++) {
                m.clock = words[r].clock;
                if (oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL) ||
                    *slot(owner.regmap[0].fp0) != words[r].fp ||
                    *slot(owner.regmap[0].dpll) != words[r].dpll)
                    fail("oaktrail SDVO PLL words of a common clock");
            }
            mrst_sdvo_search = false;
            m.clock = 108000;
            oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL);
        }
        /* Divisors near the clock, not on it (the search says no to both that and none at all): they
         * are programmed. None at all: an error, and neither they nor the PLL's word are written. */
        {
            int power = power_refs;
            u32 dpll = *slot(owner.regmap[0].dpll), fp = *slot(owner.regmap[0].fp0);
            *slot(owner.regmap[0].dpll) = *slot(owner.regmap[0].fp0) = 0x5a5a5a5aU;
            mrst_sdvo_inexact = true;
            if (oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL) ||
                *slot(owner.regmap[0].dpll) != dpll || *slot(owner.regmap[0].fp0) != fp)
                fail("oaktrail mode set refused a clock near its divisors");
            mrst_sdvo_inexact = false;
            *slot(owner.regmap[0].dpll) = *slot(owner.regmap[0].fp0) = 0x5a5a5a5aU;
            mrst_sdvo_miss = true;
            if (oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL) != -EINVAL ||
                *slot(owner.regmap[0].dpll) != 0x5a5a5a5aU ||
                *slot(owner.regmap[0].fp0) != 0x5a5a5a5aU || power_refs != power)
                fail("oaktrail mode set went on without divisors");
            mrst_sdvo_miss = false;
            /* The panel's search finds none for a clock no divisor comes near. */
            vga_connector.encoder = NULL;
            lvds_connector.encoder = &lvds.base;
            lvds.base.crtc = &crtcs[0].base;
            m.clock = 1;
            if (oaktrail_crtc_mode_set(&crtcs[0].base, &m, &m, 0, 0, NULL) != -EINVAL ||
                *slot(owner.regmap[0].dpll) != 0x5a5a5a5aU || power_refs != power)
                fail("oaktrail panel mode set went on without divisors");
            lvds_connector.encoder = NULL;
            lvds.base.crtc = NULL;
            vga_connector.encoder = &vga_encoder.base;
        }
        free(capture_end(&c));
    }

    /* A cold boot through gma500's own Oak Trail table and register map: the
     * Q550's EFI firmware leaves pipe A on efifb 1024x768 (stride 4096, surface
     * at GTT 0) with the panel fitter on (these words read
     * on entry). The first commit and a later mode change must
     * program stride, surface, source size and fitter from the new framebuffer
     * and mode; the stock oaktrail_pipe_set_base read the legacy primary fb,
     * still NULL in the commit, and kept the firmware's stride. */
    /* On Oak Trail DSPxSURF keeps the object's GTT offset and LINOFF takes
     * the framebuffer's plane offset plus the pan (HW-GMA600-007), so the plane's first
     * pixel is shown; offset 0 keeps LINOFF 0. */
    printf("=== oaktrail legacy primary plane offset\n");
    reset_device(&panels[0]);
    model_mrst = true;
    owner.ops = &mrst_ops;
    owner.regmap = oaktrail_regmap;
    owner.core_freq = 200;
    owner.dev.mode_config.scaling_mode_property = &scaling;
    lvds_connector.base.properties = &lvds_props;
    vga_connector.base.properties = &sdvo_props;
    lvds.base.possible_crtcs = 1U << 0;
    vga_encoder.base.possible_crtcs = 1U << 0;
    lvds.base.helper_private = &oaktrail_lvds_funcs;
    crtcs[0].base.helper_private = &oaktrail_helper_funcs;
    {
        static const struct {
            u32 at;
            int x, y;
        } rows[] = {{0, 0, 0}, {8192, 0, 0}, {64, 16, 4}};
        static struct buffer offset_frames[3];
        u32 expected;
        for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
            struct buffer *f = &offset_frames[r];
            buffer_init(f, &xrgb8888, (u32)panel_mode.hdisplay + 16, (u32)panel_mode.vdisplay + 4,
                        0x02000000U + (u32)r * 0x00800000U, false);
            f->fb.offsets[0] = rows[r].at;
            f->object.base.size += rows[r].at;
            expected = rows[r].at + (u32)rows[r].y * f->fb.pitches[0] + (u32)rows[r].x * 4;
            *slot(DSPALINOFF) = 0xdeadbeefU;
            if (set_config(0, f, &panel_mode, rows[r].x, rows[r].y) != 0 ||
                *slot(DSPALINOFF) != expected || *slot(DSPASURF) != f->object.offset)
                fail("oaktrail legacy primary did not scan out from the plane offset");
            printf("oaktrail plane offset %u pan %d,%d DSPALINOFF 0x%08x DSPASURF 0x%08x\n",
                   rows[r].at, rows[r].x, rows[r].y, *slot(DSPALINOFF), *slot(DSPASURF));
        }
    }

    printf("=== oaktrail cold boot: efifb 1024x768 stride 4096, PFIT on\n");
    reset_device(&panels[0]);
    model_mrst = true;
    owner.ops = &mrst_ops;
    owner.regmap = oaktrail_regmap;
    owner.core_freq = 200;
    owner.dev.mode_config.scaling_mode_property = &scaling;
    lvds_connector.base.properties = &lvds_props;
    vga_connector.base.properties = &sdvo_props;
    lvds.base.possible_crtcs = 1U << 0;
    vga_encoder.base.possible_crtcs = 1U << 0;
    lvds.base.helper_private = &oaktrail_lvds_funcs;
    crtcs[0].base.helper_private = &oaktrail_helper_funcs;
    *slot(PIPEACONF) = 0xe0000000U;
    *slot(DSPACNTR) = 0x98000000U;
    *slot(MRST_DPLL_A) = 0x98040000U;
    *slot(DSPASTRIDE) = 4096;
    *slot(MRST_DSPABASE) = 0;
    *slot(PIPEASRC) = (1023U << 16) | 767U;
    *slot(PFIT_CONTROL) = PFIT_ENABLE;
    {
        struct buffer cold_fb, small_fb;
        const struct {
            struct buffer *fb;
            const struct drm_display_mode *mode;
        } steps[] = {{&cold_fb, &panel_mode}, {&small_fb, &mode_800}};
        unsigned int i;
        buffer_init(&cold_fb, &xrgb8888, 1280, 800, 0x00800000U, false);
        buffer_init(&small_fb, &xrgb8888, 800, 600, 0x01000000U, false);
        for (i = 0; i < 2; i++) {
            const struct drm_display_mode *m = steps[i].mode;
            if (set_config(0, steps[i].fb, m, 0, 0) != 0)
                fail("oaktrail cold boot modeset failed");
            if (*slot(DSPASTRIDE) != steps[i].fb->fb.pitches[0])
                fail("oaktrail modeset kept another plane stride");
            if (*slot(MRST_DSPABASE) != steps[i].fb->object.offset)
                fail("oaktrail modeset kept another plane surface");
            if (*slot(PIPEASRC) != ((u32)(m->hdisplay - 1) << 16 | (u32)(m->vdisplay - 1)))
                fail("oaktrail modeset kept another pipe source size");
            if (*slot(PFIT_CONTROL) != PFIT_ENABLE)
                fail("oaktrail LVDS modeset left the panel fitter off");
            printf("oaktrail %ux%u DSPASTRIDE %u DSPASURF 0x%08x PIPEASRC 0x%08x PFIT_CONTROL "
                   "0x%08x\n",
                   (unsigned int)m->hdisplay, (unsigned int)m->vdisplay, *slot(DSPASTRIDE),
                   *slot(MRST_DSPABASE), *slot(PIPEASRC), *slot(PFIT_CONTROL));
        }
    }

    /* Both Oak Trail pipes latch at their surface register and pan through
     * LINOFF: set_base writes the offset there and the surface last,
     * on pipe B as on pipe A. */
    {
        struct buffer pan_fb;
        buffer_init(&pan_fb, &xrgb8888, 1280, 800, 0x01000000U, false);
        *slot(DSPALINOFF) = 0xdeadbeefU;
        if (set_config(0, &pan_fb, &panel_mode, 0, 0) != 0 || *slot(DSPALINOFF) != 0 ||
            *slot(DSPASURF) != pan_fb.object.offset)
            fail("oaktrail set_base left LINOFF or the surface stale");
        printf("oaktrail pan DSPALINOFF 0x%08x DSPASURF 0x%08x\n", *slot(DSPALINOFF),
               *slot(DSPASURF));
    }

    /* A pipe qualifies when a registered encoder can drive it, one rule for
     * every output (HW-DISP-001, HW-GMA600-013): Oak Trail's pipe B only with
     * the bound HDMI function's encoder, Poulsbo's pipe A with SDVO B's. A
     * TEST_ONLY state that enables a pipe no encoder drives is refused as
     * unqualified; with the second encoder on it, not for that (the fixture
     * routes no connector there, so a later check may still refuse it). */
    {
        static const char unqualified[] = "[CRTC:%d] pipe is not qualified\n";
        struct buffer q_fb;
        bool refused[2][2];
        unsigned int pipe, driven;
        buffer_init(&q_fb, &xrgb8888, 1280, 800, 0x01000000U, false);
        set_config_test_only = true;
        for (pipe = 0; pipe < 2; pipe++)
            for (driven = 0; driven < 2; driven++) {
                lvds.base.possible_crtcs = 1U << (pipe ^ 1);
                vga_encoder.base.possible_crtcs = driven ? 1U << pipe : 1U << (pipe ^ 1);
                last_dbg_kms = NULL;
                set_config(pipe, &q_fb, &panel_mode, 0, 0);
                refused[pipe][driven] = last_dbg_kms && !strcmp(last_dbg_kms, unqualified);
            }
        set_config_test_only = false;
        lvds.base.possible_crtcs = 1U << 0;
        vga_encoder.base.possible_crtcs = 1U << 0;
        if (!refused[0][0] || refused[0][1] || !refused[1][0] || refused[1][1])
            fail("pipe qualification does not follow the encoders' pipes");
        printf("pipe unqualified without/with an encoder: A %d/%d, B %d/%d\n", refused[0][0],
               refused[0][1], refused[1][0], refused[1][1]);
    }

    /* A typed front turned 180 on pipe A (HW-GMA600-009):
     * 0, the compositor's exit with the pipe off gives the console back in
     * the state alone and the relight shows it unturned; 1, a typed mode set
     * writes the new mode's LINOFF, surface and the turned plane before the
     * panel is lit; 4, over gma500's 16 bpp console (RGB565)
     * the turned show stores DSPCNTR at 32 bpp and the
     * running return the console's 16 bpp, unturned from the live DSPCNTR. */
    for (rot = 0; rot < 5; rot++) {
        struct buffer console, front, small, xfb;
        struct drm_display_mode small_mode = user_mode(1024, 600);
        struct capture c, inner;
        char *log;
        int ret;
        capture_begin(&c);
        reset_device(&panels[0]);
        model_mrst = true;
        owner.ops = &mrst_ops;
        owner.regmap = oaktrail_regmap;
        owner.core_freq = 200;
        owner.dev.mode_config.scaling_mode_property = &scaling;
        lvds_connector.base.properties = &lvds_props;
        vga_connector.base.properties = &sdvo_props;
        lvds.base.possible_crtcs = 1U << 0;
        vga_encoder.base.possible_crtcs = 1U << 0;
        lvds.base.helper_private = &oaktrail_lvds_funcs;
        crtcs[0].base.helper_private = &oaktrail_helper_funcs;
        model_pipe_state = 1;
        buffer_init(&console, rot == 4 ? &rgb565 : &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET,
                    false);
        if (set_config(0, &console, &panel_mode, 0, 0))
            fail("oaktrail console modeset failed");
        set_frame(0, MODEL_FIRST_FRAME);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        typed_init(&small, &xrgb8888, 1024, 600, 1);
        next_rotation = DRM_MODE_ROTATE_180;
        if (set_config(0, &front, &panel_mode, 0, 0) || !(*slot(DSPACNTR) & BIT(15)) ||
            (*slot(DSPACNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA ||
            *slot(DSPALINOFF) != 799U * front.fb.pitches[0] + 1279U * 4)
            fail("oaktrail turned typed front not shown turned");
        if (rot == 0 || rot == 2) {
            if (set_config_active(0, &front, &panel_mode, 0, 0, false, "atomic_active"))
                fail("oaktrail ACTIVE 0 under a turned typed front was refused");
            ret = remove_fb(0, &front);
            if (ret || planes[0].state->fb != &console.fb)
                fail("oaktrail compositor exit with the pipe off did not give the console back");
            if (poulsback_display_psb_retire(&front.image))
                fail("oaktrail turned front did not retire at the stopped return's witness");
            next_rotation = 0;
            /* 2: X or a greeter's SETCRTC with its own framebuffer while
             * another file keeps the device open (no lastclose restore):
             * the legacy change finishes the owner, and the plane must
             * still come up unturned. */
            buffer_init(&xfb, &xrgb8888, 1280, 800, 0x01000000U, false);
            if (set_config(0, rot == 2 ? &xfb : &console, &panel_mode, 0, 0) ||
                *slot(DSPACNTR) & BIT(15) || *slot(DSPALINOFF) ||
                *slot(MRST_DSPABASE) != (rot == 2 ? xfb.object.offset : MODEL_CONSOLE_OFFSET) ||
                !(*slot(PIPEACONF) & PIPEACONF_ENABLE))
                fail(
                    "oaktrail relight after a stopped return did not show its framebuffer unturned");
            if (rot == 2 && poulsback_display_psb_source_retained(&owner.dev))
                fail("oaktrail legacy change after a stopped return kept the owner");
        } else if (rot == 4) {
            next_rotation = 0;
            if (remove_fb(0, &front) || planes[0].state->fb != &console.fb ||
                *slot(DSPACNTR) & BIT(15) ||
                (*slot(DSPACNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_16BPP ||
                *slot(DSPALINOFF) || *slot(DSPASTRIDE) != console.fb.pitches[0] ||
                *slot(MRST_DSPABASE) != MODEL_CONSOLE_OFFSET)
                fail("oaktrail 16 bpp console's return was not unturned at 16 bpp");
            pipe_vblank(0);
            pipe_vblank(0);
            poulsback_display_psb_retire(&front.image);
        } else if (rot == 3) {
            /* The same turned front and another MODE_ID: a
             * typed image has its mode's size, so a smaller mode is refused
             * with the plane unchanged, and a mode of the same size with
             * another timing keeps the turned plane and its LINOFF. */
            struct drm_display_mode smaller = user_mode(1024, 600), retimed = panel_mode;
            u32 linoff = 799U * front.fb.pitches[0] + 1279U * 4;
            retimed.htotal += 64;
            retimed.clock += 3000;
            if (set_config(0, &front, &smaller, 0, 0) != -EINVAL || !(*slot(DSPACNTR) & BIT(15)) ||
                *slot(DSPALINOFF) != linoff)
                fail("oaktrail same-front turned smaller mode was not refused untouched");
            if (set_config(0, &front, &retimed, 0, 0) || !(*slot(DSPACNTR) & BIT(15)) ||
                *slot(DSPALINOFF) != linoff ||
                *slot(MRST_DSPABASE) != poulsback_display_offset(&front.image))
                fail("oaktrail same-front turned retimed mode lost the turned plane words");
            next_rotation = 0;
            remove_fb(0, &front);
            set_config(0, &console, &panel_mode, 0, 0);
            pipe_vblank(0);
            pipe_vblank(0);
            poulsback_display_psb_retire(&front.image);
        } else {
            capture_begin(&inner);
            ret = set_config(0, &small, &small_mode, 0, 0);
            log = capture_end(&inner);
            {
                char want[48];
                const char *linoff, *lit = strstr(log, "W A.conf 0x80000000\n");
                snprintf(want, sizeof(want), "W A.base 0x%08x\n",
                         599U * small.fb.pitches[0] + 1023U * 4);
                linoff = strstr(log, want);
                if (ret || *slot(DSPALINOFF) != 599U * small.fb.pitches[0] + 1023U * 4 ||
                    !(*slot(DSPACNTR) & BIT(15)) ||
                    *slot(MRST_DSPABASE) != poulsback_display_offset(&small.image))
                    fail("oaktrail turned typed mode set left the old mode's plane words");
                if (!linoff || !lit || linoff > lit)
                    fail("oaktrail turned typed mode set lit the plane before the new LINOFF");
            }
            free(log);
            next_rotation = 0;
            remove_fb(0, &small);
            set_config(0, &console, &panel_mode, 0, 0);
            pipe_vblank(0);
            pipe_vblank(0);
            poulsback_display_psb_retire(&front.image);
            poulsback_display_psb_retire(&small.image);
        }
        next_rotation = 0;
        model_pipe_state = 0;
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("an oaktrail turned scenario left an owner or admission behind");
        typed_free(&front);
        typed_free(&small);
        free(capture_end(&c));
    }

    /* Weston's path on Oak Trail: a first typed show in a
     * mode set over the console, on pipe A turned 180 (the new mode's LINOFF) and on HDMI
     * pipe B, takes the console as its owner's; fbdev's restore at a switch to a text VT, the
     * console in its own mode while the compositor runs, shows it back unturned in that mode,
     * and the compositor's relight and exit follow. */
    for (int pipe = 0; pipe < 2; pipe++) {
        static const struct psb_ops weston_ops = {
            .lvds_mask = 1 << 0, .hdmi_mask = 1 << 1, OAKTRAIL_MODEL_OPS};
        static const struct drm_encoder_helper_funcs weston_hdmi_funcs = {0};
        struct buffer console, small;
        struct drm_display_mode small_mode = user_mode(1024, 600);
        const u32 src = pipe ? PIPEBSRC : PIPEASRC, cntr = pipe ? DSPBCNTR : DSPACNTR;
        const u32 base = pipe ? DSPBSURF : MRST_DSPABASE, linoff = pipe ? DSPBLINOFF : DSPALINOFF;
        const void *encoder_helpers = vga_encoder.base.helper_private;
        struct capture c;
#define set(p, fb, mode, x, y)                                                                     \
    ((p) ? hdmi_set_config((fb), (mode)) : set_config(0, (fb), (mode), 0, 0))
        capture_begin(&c);
        reset_device(&panels[0]);
        model_mrst = true;
        hdmi_model = pipe == 1;
        owner.ops = pipe ? &weston_ops : &mrst_ops;
        owner.regmap = oaktrail_regmap;
        owner.core_freq = 200;
        owner.dev.mode_config.scaling_mode_property = &scaling;
        lvds_connector.base.properties = &lvds_props;
        vga_connector.base.properties = &sdvo_props;
        lvds.base.possible_crtcs = 1U << 0;
        lvds.base.helper_private = &oaktrail_lvds_funcs;
        if (pipe) {
            vga_encoder.type = INTEL_OUTPUT_HDMI;
            vga_encoder.base.possible_crtcs = 1U << 1;
            vga_encoder.base.helper_private = &weston_hdmi_funcs;
        } else {
            vga_encoder.base.possible_crtcs = 1U << 0;
        }
        crtcs[0].base.helper_private = &oaktrail_helper_funcs;
        crtcs[1].base.helper_private = &oaktrail_helper_funcs;
        model_pipe_state = 1;
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        if (set(pipe, &console, &panel_mode, 0, 0))
            fail("oaktrail Weston path: the console's mode set failed");
        set_frame(pipe, MODEL_FIRST_FRAME);
        typed_init(&small, &xrgb8888, 1024, 600, 0);
        next_rotation = pipe ? 0 : DRM_MODE_ROTATE_180;
        if (set(pipe, &small, &small_mode, 0, 0) || !owner.poulsback_display_owners[pipe] ||
            owner.poulsback_display_owners[pipe]->legacy != &console.fb ||
            *slot(base) != poulsback_display_offset(&small.image) ||
            *slot(src) != (1023U << 16 | 599U) ||
            (pipe == 0 &&
             (!(*slot(cntr) & BIT(15)) || *slot(linoff) != 599U * small.fb.pitches[0] + 1023U * 4)))
            fail(pipe ? "oaktrail HDMI pipe B: a first typed mode set over the console failed"
                      : "oaktrail pipe A: a turned first typed mode set over the console failed");
        next_rotation = 0;
        /* fbdev's restore while the compositor runs (KD_TEXT). */
        if (set(pipe, &console, &panel_mode, 0, 0) || planes[pipe].state->fb != &console.fb ||
            *slot(base) != MODEL_CONSOLE_OFFSET || *slot(src) != (1279U << 16 | 799U) ||
            *slot(cntr) & BIT(15) || *slot(linoff))
            fail(pipe ? "oaktrail HDMI pipe B: fbdev's restore did not show the console back"
                      : "oaktrail pipe A: fbdev's restore did not show the console back unturned");
        if (poulsback_display_psb_retire(&small.image))
            fail("oaktrail Weston path: the image fbdev's restore replaced did not retire");
        /* The compositor's relight in its own mode, then its exit. */
        if (set(pipe, &small, &small_mode, 0, 0) ||
            *slot(base) != poulsback_display_offset(&small.image))
            fail("oaktrail Weston path: the compositor's relight after fbdev's restore failed");
        if (remove_fb(pipe, &small) || planes[pipe].state->fb != &console.fb ||
            set(pipe, &console, &panel_mode, 0, 0) || *slot(src) != (1279U << 16 | 799U))
            fail("oaktrail Weston path: the compositor's exit did not give the console back");
        pipe_vblank(pipe);
        pipe_vblank(pipe);
        poulsback_display_psb_retire(&small.image);
        model_pipe_state = 0;
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("oaktrail Weston path left an owner or admission behind");
        typed_free(&small);
        vga_encoder.type = INTEL_OUTPUT_SDVO;
        vga_encoder.base.possible_crtcs = 1U << 0;
        vga_encoder.base.helper_private = encoder_helpers;
        hdmi_model = false;
        model_mrst = false;
        free(capture_end(&c));
#undef set
    }

    /* sway's path, a late pipe B on Oak Trail's HDMI
     * output (the encoder modelled above). The first typed show's mode set writes LINOFF 0 and
     * then the surface in gma500's base; the store follows on the running pipe. fbdev's restore
     * puts its console there in a mode set, its exit stops the pipe, and nothing is left. */
    {
        static const struct psb_ops hdmi_ops = {
            .lvds_mask = 1 << 0, .hdmi_mask = 1 << 1, OAKTRAIL_MODEL_OPS};
        static const struct drm_encoder_helper_funcs hdmi_encoder_funcs = {0};
        struct drm_atomic_state s;
        struct buffer console, front;
        struct capture c, inner;
        char *log;
        const char *linoff;
        int ret;
        capture_begin(&c);
        reset_device(&panels[0]);
        model_mrst = true;
        hdmi_model = true;
        owner.ops = &hdmi_ops;
        owner.regmap = oaktrail_regmap;
        owner.core_freq = 200;
        owner.dev.mode_config.scaling_mode_property = &scaling;
        lvds_connector.base.properties = &lvds_props;
        vga_connector.base.properties = &sdvo_props;
        lvds.base.possible_crtcs = 1U << 0;
        lvds.base.helper_private = &oaktrail_lvds_funcs;
        vga_encoder.type = INTEL_OUTPUT_HDMI;
        vga_encoder.base.possible_crtcs = 1U << 1;
        vga_encoder.base.helper_private = &hdmi_encoder_funcs;
        crtcs[0].base.helper_private = &oaktrail_helper_funcs;
        crtcs[1].base.helper_private = &oaktrail_helper_funcs;
        model_pipe_state = 1;
        *slot(DSPBLINOFF) = 0x1000;
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 1);
        s.crtcs[1].new_state->mode = panel_mode;
        s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = true;
        *s.planes[1].new_state = (struct drm_plane_state){.fb = &front.fb, .crtc = &crtcs[1].base};
        s.connectors[1].new_state->crtc = &crtcs[1].base;
        capture_begin(&inner);
        ret = commit(&s);
        log = capture_end(&inner);
        /* The log names Oak Trail's DSPBLINOFF B.base (Poulsbo's base register). */
        linoff = strstr(log, "W B.base 0x00000000\n");
        if (ret || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) ||
            !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) ||
            (*slot(DSPBCNTR) & DISPPLANE_SEL_PIPE_MASK) != DISPPLANE_SEL_PIPE_B ||
            (*slot(DSPBCNTR) & DISPPLANE_PIXFORMAT_MASK) != DISPPLANE_32BPP_NO_ALPHA ||
            *slot(DSPBLINOFF) || *slot(DSPBSURF) != poulsback_display_offset(&front.image) ||
            *slot(DSPBSTRIDE) != front.fb.pitches[0] || !owner.poulsback_display_owners[1] ||
            owner.poulsback_display_owners[1]->legacy)
            fail("oaktrail late HDMI pipe B's first typed show did not light the plane");
        if (!linoff || !strstr(linoff, "W B.surf "))
            fail("oaktrail late HDMI pipe B: the surface not written after LINOFF");
        free(log);
        /* While pipe B runs, the two-pipe FIFO set
         * (HW-GMA600-013), also after the panel pipe's DPMS off and on; pipe B's off below
         * leaves the panel's own set (HW-GMA600-015). */
        if (!fifo_two_pipes())
            fail("oaktrail HDMI pipe B on: not the two-pipe FIFO set");
        /* The two-pipe set writes DSPFW3 and DSPFW6 itself: values another writer left
         * (the firmware, before any single-pipe DPMS) do not survive it. */
        *slot(DSPFW3) = 0xdeadbeef;
        *slot(DSPFW6) = 0x1ff;
        for (int up = 0; up < 2; up++) {
            oaktrail_crtc_dpms(&crtcs[0].base, up ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF);
            if (!fifo_two_pipes())
                fail(up ? "oaktrail pipe A DPMS on with HDMI on: not the two-pipe FIFO set"
                        : "oaktrail pipe A DPMS off with HDMI on: not the two-pipe FIFO set");
        }
        /* X's DPMS off on the HDMI connector under the typed front
         * stops pipe B (its output off would stop the pipe's frame counter with the pipe
         * running, HW-GMA600-013); DPMS on shows the same image again. */
        for (int up = 0; up < 2; up++) {
            vga_connector.dpms = up ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
            s = (struct drm_atomic_state){.dev = &owner.dev};
            add_connector(&s, 1);
            add_crtc(&s, 1);
            s.crtcs[1].new_state->active = up;
            ret = commit(&s);
            if (up ? !fifo_two_pipes() : !fifo_panel_alone())
                fail(up ? "oaktrail HDMI pipe B: DPMS on did not write the two-pipe FIFO set"
                        : "oaktrail HDMI pipe B: DPMS off did not leave the panel's FIFO set");
            if (ret || crtcs[1].base.state->active != up ||
                !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) != !up ||
                !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) != !up ||
                *slot(DSPBSURF) != poulsback_display_offset(&front.image))
                fail(up ? "oaktrail HDMI pipe B: DPMS on did not show the typed front again"
                        : "oaktrail HDMI pipe B: DPMS off under a typed front kept the pipe");
        }
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 1);
        s.crtcs[1].new_state->mode = panel_mode;
        *s.planes[1].new_state =
            (struct drm_plane_state){.fb = &console.fb, .crtc = &crtcs[1].base};
        s.connectors[1].new_state->crtc = &crtcs[1].base;
        if (commit(&s) || *slot(DSPBSURF) != MODEL_CONSOLE_OFFSET ||
            !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || !front.image.replaced ||
            owner.poulsback_display_owners[1]->shown)
            fail("oaktrail late HDMI pipe B: fbdev's restore did not show its console");
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 1);
        memset(&s.crtcs[1].new_state->mode, 0, sizeof(s.crtcs[1].new_state->mode));
        s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = false;
        *s.planes[1].new_state = (struct drm_plane_state){.fb = NULL};
        s.connectors[1].new_state->crtc = NULL;
        if (commit(&s) || *slot(PIPEBCONF) & PIPEACONF_ENABLE ||
            poulsback_display_psb_retire(&front.image))
            fail("oaktrail late HDMI pipe B: the stop did not retire the image");
        model_pipe_state = 0;
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            crtcs[1].scanout)
            fail("oaktrail late HDMI pipe B left an owner, pin or admission behind");
        /* An HDMI unit held in its reset. No commit starts pipe B
         * then; a mode set that holds it leaves the pipe off, and the typed store reads
         * nothing there: the commit's image is not shown, and the
         * owner is not held, so its images retire and system sleep parks it. */
        for (int k = 0; k < 2; k++) {
            hdmi_held_model = k == 0;
            hdmi_hold_at_mode_set = k == 1;
            s = (struct drm_atomic_state){.dev = &owner.dev};
            add_crtc(&s, 1);
            add_plane(&s, 1);
            add_connector(&s, 1);
            s.crtcs[1].new_state->mode = panel_mode;
            s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = true;
            *s.planes[1].new_state =
                (struct drm_plane_state){.fb = &front.fb, .crtc = &crtcs[1].base};
            s.connectors[1].new_state->crtc = &crtcs[1].base;
            ret = commit(&s);
            if (k == 0 && (ret != -EIO || owner.poulsback_display_owners[1]))
                fail("oaktrail HDMI pipe B: a commit started the pipe of a unit held in reset");
            if (k == 1 && (ret || !owner.poulsback_display_owners[1] ||
                           owner.poulsback_display_owners[1]->held ||
                           owner.poulsback_display_owners[1]->shown != &front.fb ||
                           *slot(DSPBSURF) == poulsback_display_offset(&front.image)))
                fail("oaktrail HDMI pipe B: a mode set that held the unit stored the image or "
                     "held its owner");
            if (*slot(PIPEBCONF) & PIPEACONF_ENABLE)
                fail("oaktrail HDMI pipe B: a unit held in reset got its pipe started");
        }
        /* The compositor takes pipe B off and its image goes: the idle owner parks for
         * system sleep and lastclose finishes it. */
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, 1);
        add_plane(&s, 1);
        add_connector(&s, 1);
        memset(&s.crtcs[1].new_state->mode, 0, sizeof(s.crtcs[1].new_state->mode));
        s.crtcs[1].new_state->enable = s.crtcs[1].new_state->active = false;
        *s.planes[1].new_state = (struct drm_plane_state){.fb = NULL};
        s.connectors[1].new_state->crtc = NULL;
        ret = commit(&s);
        if (ret || poulsback_display_psb_retire(&front.image))
            fail("oaktrail HDMI pipe B: a pipe left off by a held unit kept its image");
        {
            struct poulsback_display_park park = {0};
            ret = poulsback_display_psb_sleep_park(&owner.dev, &park);
            if (ret || park.owners != 1)
                fail("oaktrail HDMI pipe B: the owner of a pipe left off refused system sleep");
        }
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users)
            fail("oaktrail HDMI pipe B: a pipe left off by a held unit left its owner behind");
        hdmi_held_model = false;
        typed_free(&front);
        vga_encoder.type = INTEL_OUTPUT_SDVO;
        hdmi_model = false;
        model_mrst = false;
        free(capture_end(&c));
    }

    /* A late pipe on Oak Trail (pipe A, the panel no console lit): the first typed show's
     * mode set writes the plane's LINOFF, never read, as 0 with the surface (HW-GMA600-007);
     * the compositor's exit stops the pipe and leaves nothing. */
    {
        struct buffer front;
        struct capture c;
        int ret;
        capture_begin(&c);
        reset_device(&panels[0]);
        model_mrst = true;
        owner.ops = &mrst_ops;
        owner.regmap = oaktrail_regmap;
        owner.core_freq = 200;
        owner.dev.mode_config.scaling_mode_property = &scaling;
        lvds_connector.base.properties = &lvds_props;
        vga_connector.base.properties = &sdvo_props;
        lvds.base.possible_crtcs = 1U << 0;
        vga_encoder.base.possible_crtcs = 1U << 0;
        lvds.base.helper_private = &oaktrail_lvds_funcs;
        crtcs[0].base.helper_private = &oaktrail_helper_funcs;
        model_pipe_state = 1;
        *slot(DSPALINOFF) = 0x1000;
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        ret = set_config(0, &front, &panel_mode, 0, 0);
        if (ret || !(*slot(PIPEACONF) & PIPEACONF_ENABLE) || *slot(DSPALINOFF) ||
            *slot(DSPACNTR) & BIT(15) ||
            *slot(MRST_DSPABASE) != poulsback_display_offset(&front.image) ||
            planes[0].state->fb != &front.fb)
            fail("oaktrail late pipe A's first typed show left LINOFF or did not show the image");
        if (remove_fb(0, &front) || *slot(PIPEACONF) & PIPEACONF_ENABLE ||
            poulsback_display_psb_retire(&front.image))
            fail("oaktrail late pipe A's exit did not stop the pipe and retire the image");
        model_pipe_state = 0;
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            front.display_pins)
            fail("oaktrail late pipe A left an owner, pin or admission behind");
        typed_free(&front);
        free(capture_end(&c));
    }

    /* Weston's start on Oak Trail pipe A: the console's primary plane off on the
     * running pipe keeps the last legacy pan in LINOFF (preset here), since the plane-off
     * store rewrites only the surface. The late owner's first show writes LINOFF 0 before
     * DSPSURF, so the image is not shown shifted or scanned past its BO. The log names Oak
     * Trail's DSPALINOFF A.base and its DSPASURF A.surf. */
    {
        struct drm_atomic_state s;
        struct buffer console, front;
        struct capture c, inner;
        const char *at;
        char *log;
        int ret;
        capture_begin(&c);
        reset_device(&panels[0]);
        model_mrst = true;
        owner.ops = &mrst_ops;
        owner.regmap = oaktrail_regmap;
        owner.core_freq = 200;
        owner.dev.mode_config.scaling_mode_property = &scaling;
        lvds_connector.base.properties = &lvds_props;
        vga_connector.base.properties = &sdvo_props;
        lvds.base.possible_crtcs = 1U << 0;
        vga_encoder.base.possible_crtcs = 1U << 0;
        lvds.base.helper_private = &oaktrail_lvds_funcs;
        crtcs[0].base.helper_private = &oaktrail_helper_funcs;
        model_pipe_state = 1;
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        if (set_config(0, &console, &panel_mode, 0, 0))
            fail("oaktrail console modeset failed");
        set_frame(0, MODEL_FIRST_FRAME);
        atomic_primary(&s, 0, NULL);
        if (commit(&s) || *slot(DSPACNTR) & DISPLAY_PLANE_ENABLE)
            fail("oaktrail pipe A: the console's primary plane did not go off");
        *slot(DSPALINOFF) = 0x5000;
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        atomic_primary(&s, 0, &front);
        capture_begin(&inner);
        ret = commit_flags(&s, false, true);
        log = capture_end(&inner);
        at = strstr(log, "W A.cntr ");
        at = at ? strstr(at, "W A.base 0x00000000\n") : NULL;
        at = at ? strstr(at, "W A.surf ") : NULL;
        if (ret || *slot(DSPALINOFF) || !(*slot(DSPACNTR) & DISPLAY_PLANE_ENABLE) ||
            *slot(MRST_DSPABASE) != poulsback_display_offset(&front.image) ||
            planes[0].state->fb != &front.fb)
            fail("oaktrail pipe A: a typed show over the plane off left LINOFF or no image");
        if (!at)
            fail("oaktrail pipe A: a typed show over the plane off did not write LINOFF 0 "
                 "before DSPSURF");
        free(log);
        pipe_vblank(0);
        if (set_config_active(0, &front, NULL, 0, 0, false, "set_config") ||
            *slot(PIPEACONF) & PIPEACONF_ENABLE || poulsback_display_psb_retire(&front.image))
            fail("oaktrail pipe A: the late owner's exit did not stop the pipe and retire");
        model_pipe_state = 0;
        poulsback_display_psb_finish(&owner.dev);
        if (poulsback_display_psb_source_retained(&owner.dev) || owner.poulsback_display_users ||
            front.display_pins)
            fail("oaktrail pipe A: the late owner over the plane off left something behind");
        typed_free(&front);
        free(capture_end(&c));
    }

    printf("=== oaktrail lvds pll clock: dot = core * m / (14 * p1)\n");
    {
        /* The Q550's GCT/EDID panel (68.94 MHz, 1408x816) and the GMA500 panels' clocks; core 0
         * has no PLL limits. */
        static const int cores[] = {100, 166, 200, 0};
        static const int targets[] = {68940, 66666, 70100, 71100};
        struct drm_display_mode panel = user_mode(1280, 800);
        unsigned int c, t;
        for (c = 0; c < ARRAY_SIZE(cores); c++) {
            owner.core_freq = cores[c];
            for (t = 0; t < ARRAY_SIZE(targets); t++)
                printf("core %d target %d dot %d\n", cores[c], targets[t],
                       oaktrail_lvds_pll_clock(&owner.dev, targets[t]));
        }
        owner.core_freq = 200;
        panel.htotal = 1408;
        panel.vtotal = 816;
        panel.clock = 68940;
        oaktrail_lvds_panel_clock(&owner.dev, &panel);
        printf("panel 1280x800 htotal %d vtotal %d clock %d crtc_clock %d refresh_mHz %lld\n",
               panel.htotal, panel.vtotal, panel.clock, panel.crtc_clock,
               (long long)panel.clock * 1000000 / (panel.htotal * panel.vtotal));
        if (panel.clock != 66666 || panel.crtc_clock != 66666)
            fail("oaktrail panel mode not at the PLL's clock");
    }

    lvds_connector.base.properties = &psb_lvds_props;
    owner.dev.mode_config.scaling_mode_property = &psb_scaling;
    vga_connector.base.properties = NULL;
    model_mrst = false;
}

/* --- The typed cursor (a wlroots hardware cursor) -------------------------
 * A 64x64 ARGB typed framebuffer on the cursor plane is copied, packed, into
 * the CRTC's cursor memory whenever it becomes the plane's image; CURBASE is
 * that memory's own address: stolen_base + offset where the chip reads it
 * physically (Poulsbo, cursor_needs_phys), its GTT offset otherwise (Oak
 * Trail's rule, modelled on pipe B by the chip ops alone). Each scenario runs
 * psb_intel_cursor_init itself: one cursor memory per CRTC. */
static const struct psb_ops oaktrail_cursor_ops = {
    .lvds_mask = 1 << 1, .update_wm = poulsback_display_psb_fifo, PSB_CHIP_DATA};

static u32 cursor_base(unsigned int pipe)
{
    return (owner.ops->cursor_needs_phys ? MODEL_STOLEN_BASE : 0) + cursor_memories[pipe].offset;
}
/* psb_intel_cursor_init on both CRTCs under OPS, as psb_intel_crtc_init calls
 * it at load: each CRTC its own memory, its address by chip from load, both
 * cursor registers cleared, and mode_config's cursor size 64 x 64 (HW-DISP-003),
 * the DRM_CAP_CURSOR_WIDTH x HEIGHT that sizes a compositor's cursor buffers. */
static void cursor_memories_init(const struct psb_ops *ops)
{
    unsigned int p;
    owner.ops = ops;
    owner.dev.mode_config.cursor_width = owner.dev.mode_config.cursor_height = 0;
    for (p = 0; p < 2; p++) {
        cursor_creates = p;
        crtcs[p].cursor_addr = 0;
        *slot(p ? CURBCNTR : CURACNTR) = *slot(p ? CURBBASE : CURABASE) = 1;
        psb_intel_cursor_init(&owner.dev, &crtcs[p]);
        if (crtcs[p].cursor_pobj != &cursor_memories[p] || crtcs[p].cursor_addr != cursor_base(p) ||
            *slot(p ? CURBCNTR : CURACNTR) || *slot(p ? CURBBASE : CURABASE))
            fail("cursor init: a CRTC's own memory, its address by chip, cleared registers");
    }
    if (owner.dev.mode_config.cursor_width != 64 || owner.dev.mode_config.cursor_height != 64)
        fail("mode_config's cursor size is not the 64x64 cursor mode");
}

/* A 64x64 ARGB typed framebuffer at PITCH over whole pages, its bytes a pattern of K. */
static void cursor_typed_init(struct buffer *b, u32 pitch, unsigned long k)
{
    struct page *pages;
    u32 i, j;
    buffer_init(b, &argb8888, 64, 64, 0, true);
    b->fb.pitches[0] = pitch;
    b->object.base.size = ((size_t)pitch * 64 + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    b->count = (u32)(b->object.base.size / PAGE_SIZE);
    b->pages = calloc(b->count, sizeof(*b->pages));
    pages = calloc(b->count, sizeof(*pages));
    if (!b->pages || !pages) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    for (i = 0; i < b->count; i++) {
        pages[i].pfn = MODEL_BO_PFN + 2 * i + k;
        for (j = 0; j < PAGE_SIZE; j++)
            pages[i].bytes[j] = (u8)(k * 31 + i * 7 + j * 3);
        b->pages[i] = &pages[i];
    }
}
/* Whether pipe's cursor memory holds B's packed rows. */
static bool cursor_memory_holds(unsigned int pipe, const struct buffer *b)
{
    u32 y, x;
    for (y = 0; y < 64; y++)
        for (x = 0; x < 256; x++) {
            size_t at = (size_t)y * b->fb.pitches[0] + x;
            if (vram[cursor_memories[pipe].offset + y * 256 + x] !=
                b->pages[at / PAGE_SIZE]->bytes[at % PAGE_SIZE])
                return false;
        }
    return true;
}
/* Fill pipe's cursor memory with BYTE, or whether it still holds only BYTE. */
static void cursor_memory_fill(unsigned int pipe, u8 byte)
{
    memset(&vram[cursor_memories[pipe].offset], byte, 4 * PAGE_SIZE);
}
static bool cursor_memory_filled(unsigned int pipe, u8 byte)
{
    u32 i;
    for (i = 0; i < 4 * PAGE_SIZE; i++)
        if (vram[cursor_memories[pipe].offset + i] != byte)
            return false;
    return true;
}
/* An atomic client's cursor plane on pipe at x, y (no legacy_cursor_update),
 * added to the state S. */
static void add_cursor(struct drm_atomic_state *s, unsigned int pipe, struct drm_framebuffer *fb,
                       int x, int y)
{
    struct drm_plane_state *ps;
    s->planes[2 + pipe].ptr = &cursors[pipe];
    s->planes[2 + pipe].old_state = cursors[pipe].state;
    ps = s->planes[2 + pipe].new_state = copy(cursors[pipe].state, sizeof(*ps));
    *ps = (struct drm_plane_state){.fb = NULL};
    if (fb)
        *ps = (struct drm_plane_state){.fb = fb,
                                       .crtc = &crtcs[pipe].base,
                                       .crtc_x = x,
                                       .crtc_y = y,
                                       .crtc_w = fb->width,
                                       .crtc_h = fb->height,
                                       .src_w = fb->width << 16,
                                       .src_h = fb->height << 16};
}
/* A state with the cursor plane alone. */
static void atomic_cursor(struct drm_atomic_state *s, unsigned int pipe, struct drm_framebuffer *fb,
                          int x, int y)
{
    *s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(s, pipe);
    add_cursor(s, pipe, fb, x, y);
}
/* Set, a negative and an off-mode move (no copy), a new image (one copy),
 * a redraw of the shown image (not copied: an FB change copies), a hide;
 * then dumb and typed images in turn, whose pins stay balanced. Golden. */
static void cursor_typed_sequence(const struct panel *panel, const struct psb_ops *ops,
                                  const char *chip)
{
    struct buffer console, cur[2];
    unsigned int p;
    bool other = false;
    int pins, unpins;
    char name[96];
    u8 saved;
    snprintf(name, sizeof(name), "typed cursor (%s): set, moves, new image, redraw, hide", chip);
    scenario(panel, name);
    reset_device(panel);
    cursor_memories_init(ops);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &console, &panel_mode, 0, 0);
    cursor_typed_init(&cur[0], 256, 0);
    cursor_typed_init(&cur[1], 256, 1);
    pins = pin_calls;
    unpins = unpin_calls;
    cursor_memory_fill(0, 0xa5);
    event("cursor_set", cursor_ioctl(1, &cur[0].fb, 0, 0));
    if (!cursor_memory_holds(1, &cur[0]) || *slot(CURBBASE) != cursor_base(1) ||
        *slot(CURBCNTR) != ((1U << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE))
        fail("a typed cursor image was not copied, or CURBCNTR/CURBBASE miss the cursor memory");
    if (crtcs[1].cursor_addr != cursor_base(1) || !cursor_memory_filled(0, 0xa5))
        fail("the typed cursor left cursor_addr off pipe B's memory or wrote pipe A's");
    event("cursor_move", cursor_ioctl(1, &cur[0].fb, -10, -20));
    event("cursor_move", cursor_ioctl(1, &cur[0].fb, 2000, 1500));
    if (*slot(CURBPOS) != ((2000U << CURSOR_X_SHIFT) | (1500U << CURSOR_Y_SHIFT)))
        fail("an off-mode typed cursor position was not written");
    event("cursor_set", cursor_ioctl(1, &cur[1].fb, -10, -20));
    if (!cursor_memory_holds(1, &cur[1]))
        fail("a new typed cursor image was not copied");
    saved = cur[1].pages[0]->bytes[0];
    cur[1].pages[0]->bytes[0] ^= 0xff;
    event("cursor_move", cursor_ioctl(1, &cur[1].fb, 5, 6));
    if (vram[cursor_memories[1].offset] != saved)
        fail("a redraw of the shown typed cursor was copied");
    cur[1].pages[0]->bytes[0] = saved;
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    if (pin_calls != pins || unpin_calls != unpins)
        fail("a typed cursor pinned or unpinned a gma500 object");
    snprintf(name, sizeof(name), "typed cursor (%s): dumb to typed to dumb, hide", chip);
    scenario(panel, name);
    event("cursor_set", cursor_ioctl(1, &cursor_fb, 1, 2));
    event("cursor_set", cursor_ioctl(1, &cur[0].fb, 1, 2));
    if (unpin_calls != unpins + 1 || !cursor_memory_holds(1, &cur[0]) ||
        *slot(CURBBASE) != cursor_base(1))
        fail("dumb to typed: the dumb image stayed pinned or the typed one was not shown");
    event("cursor_set", cursor_ioctl(1, &cursor_fb, 1, 2));
    if (pin_calls != pins + 2 || unpin_calls != unpins + 1)
        fail("typed to dumb: the typed image was unpinned or the dumb one not pinned");
    for (p = 0; p < 4; p++)
        other |= memcmp(&vram[cursor_memories[1].offset + p * PAGE_SIZE],
                        cursor_page_list[p]->bytes, PAGE_SIZE) != 0;
    if (*slot(CURBBASE) != cursor_base(1) || other)
        fail("a dumb cursor after a typed one is not shown from the cursor memory");
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    if (pin_calls != unpin_calls - unpins + pins)
        fail("dumb and typed cursors left a pin behind");
    set_config(1, &console, &panel_mode, 0, 0);
    typed_free(&cur[0]);
    typed_free(&cur[1]);
}

/* FNV-1a as psb_display_cursor_hash takes it over pipe's cursor memory. */
static u32 cursor_memory_hash(unsigned int pipe)
{
    u32 hash = 2166136261u, i, word;
    for (i = 0; i < 64 * 64; i++) {
        memcpy(&word, &vram[cursor_memories[pipe].offset + 4 * i], 4);
        hash = (hash ^ word) * 16777619u;
    }
    return hash;
}

/* Pipe A through the cursor update itself, both chips' CURBASE: one copy,
 * the position sign-magnitude (pipe A runs no mode in this model). */
static void cursor_typed_pipe_a(void)
{
    struct buffer cur;
    const struct psb_ops *ops[] = {&chip_ops, &oaktrail_cursor_ops};
    unsigned int k;
    for (k = 0; k < 2; k++) {
        struct drm_plane_state ps = {.fb = NULL, .crtc_x = -3, .crtc_y = 4};
        cursor_memories_init(ops[k]);
        cursor_typed_init(&cur, 256, 2 + k);
        ps.fb = &cur.fb;
        cursor_memory_fill(1, 0x5a);
        gma_cursor_update(&crtcs[0].base, NULL, &ps, false);
        if (!cursor_memory_filled(1, 0x5a))
            fail("pipe A's typed cursor wrote pipe B's cursor memory");
        if (!cursor_memory_holds(0, &cur) || *slot(CURABASE) != cursor_base(0) ||
            *slot(CURACNTR) != (CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE) ||
            *slot(CURAPOS) != ((CURSOR_POS_SIGN << CURSOR_X_SHIFT) | (3U << CURSOR_X_SHIFT) |
                               (4U << CURSOR_Y_SHIFT)))
            fail("pipe A's typed cursor: copy, CURACNTR, CURABASE or CURAPOS wrong");
        ps.fb = NULL;
        gma_cursor_update(&crtcs[0].base, &cur.fb, &ps, false);
        typed_free(&cur);
    }
    owner.ops = &chip_ops;
}

/* A gma500 object longer than the cursor's four pages: pipe A gets the first four,
 * and pipe B's memory behind them keeps its image. */
static void cursor_long_object(void)
{
    static struct page pages[5];
    struct page *list[5];
    struct psb_gem_object object = {.base = {.size = 5 * PAGE_SIZE}, .pages = list};
    struct drm_framebuffer image = cursor_fb;
    unsigned int i;
    cursor_memories_init(&chip_ops);
    for (i = 0; i < 5; i++) {
        list[i] = &pages[i];
        memset(pages[i].bytes, (int)i + 1, PAGE_SIZE);
    }
    image.obj[0] = &object.base;
    cursor_memory_fill(1, 0x5a);
    gma_cursor_load(&crtcs[0].base, &image);
    for (i = 0; i < 4; i++)
        if (memcmp(&vram[cursor_memories[0].offset + i * PAGE_SIZE], pages[i].bytes, PAGE_SIZE))
            fail("a long cursor object: not its first four pages");
    if (!cursor_memory_filled(1, 0x5a))
        fail("a long cursor object wrote pipe B's cursor memory");
}

/* The console's object lies in stolen memory and has no pages: as a cursor image it is refused
 * before anything is prepared, whichever way it comes: an atomic commit and its TEST_ONLY, the
 * legacy ioctl for a hidden and for a shown cursor, and either while the pipe is off. */
static void cursor_stolen_image(const struct panel *panel)
{
    const struct psb_ops *ops[] = {&chip_ops, &oaktrail_cursor_ops};
    struct psb_gem_object stolen = {
        .base = {.size = 4 * PAGE_SIZE}, .offset = MODEL_CONSOLE_OFFSET, .stolen = true};
    struct drm_framebuffer image = cursor_fb;
    struct buffer console;
    struct capture c;
    unsigned int k, off;
    image.obj[0] = &stolen.base;
    capture_begin(&c);
    for (k = 0; k < 2; k++)
        for (off = 0; off < 2; off++) {
            struct drm_atomic_state s;
            atomic_console(panel, &console);
            cursor_memories_init(ops[k]);
            if (off && set_config_active(1, &console, &panel_mode, 0, 0, false, "atomic_active"))
                fail("the pipe did not go off before a stolen cursor image");
            atomic_cursor(&s, 1, &image, 1, 2);
            if (commit_flags(&s, true, false) != -EINVAL)
                fail("TEST_ONLY of a stolen cursor image passed");
            atomic_cursor(&s, 1, &image, 1, 2);
            if (commit_flags(&s, false, false) != -EINVAL ||
                cursor_ioctl(1, &image, 1, 2) != -EINVAL)
                fail("a stolen cursor image was not refused");
            if (cursor_ioctl(1, &cursor_fb, 1, 2) || cursor_ioctl(1, &image, 1, 2) != -EINVAL ||
                cursors[1].state->fb != &cursor_fb)
                fail("a stolen image for a shown cursor was not refused, or the shown one left");
            cursor_ioctl(1, NULL, 0, 0);
            if (off && set_config(1, &console, &panel_mode, 0, 0))
                fail("the pipe did not come on after a stolen cursor image");
            poulsback_display_psb_finish(&owner.dev);
        }
    owner.ops = &chip_ops;
    free(capture_end(&c));
}

/* Writers: a new image for a shown typed cursor whose writer still runs takes
 * the blocking commit (async_check refuses), which waits for it and copies; one whose writer
 * failed is shown, new or unchanged; an unchanged cursor in a nonblocking
 * typed flip carries no fence (the flip's work waits for nothing of it);
 * TEST_ONLY of a new typed cursor touches nothing; no cursor memory refuses. */
static void cursor_typed_writers(const struct panel *panel)
{
    static struct drm_property margin = {.name = "left_margin"};
    static struct drm_object_properties props = {1, {&margin}, {10}};
    struct drm_atomic_state s;
    struct buffer console, front[2], cur[3], dumb;
    struct dma_fence running = {0}, failed = {0}, client = {.signaled = true}, late = {0};
    struct capture c, inner;
    char *log, *hw;
    int ret;
    capture_begin(&c);
    atomic_console(panel, &console);
    cursor_memories_init(&chip_ops);
    cursor_typed_init(&cur[0], 256, 0);
    cursor_typed_init(&cur[1], 256, 1);
    cursor_typed_init(&cur[2], 256, 2);
    if (cursor_ioctl(1, &cur[2].fb, 0, 0))
        fail("the first typed cursor was refused");
    /* A shown cursor's image change is async unless its writer still runs. */
    resv_write_fence = &running;
    if (cursor_ioctl(1, &cur[0].fb, 0, 0) || running.waits != 1 || !cursor_memory_holds(1, &cur[0]))
        fail("a typed cursor with a running writer was not waited for and shown");
    dma_fence_set_error(&failed, -EINVAL);
    dma_fence_signal(&failed);
    resv_write_fence = &failed;
    atomic_cursor(&s, 1, &cur[1].fb, 0, 0);
    if (commit_flags(&s, false, false) || !cursor_memory_holds(1, &cur[1]))
        fail("a new typed cursor whose writer failed was not shown");
    atomic_cursor(&s, 1, &cur[1].fb, 9, 9);
    if (commit_flags(&s, false, false) || cursors[1].state->crtc_x != 9)
        fail("an unchanged typed cursor whose writer failed refused a commit");
    atomic_cursor(&s, 1, &cur[1].fb, 9, 9);
    if (commit_flags(&s, false, true))
        fail("a nonblocking commit with an unchanged failed cursor was refused");
    resv_write_fence = NULL;
    capture_begin(&inner);
    atomic_cursor(&s, 1, &cur[2].fb, 1, 1);
    ret = commit_flags(&s, true, false);
    log = capture_end(&inner);
    hw = hardware_lines(log);
    if (ret || *hw || strstr(log, "cursor-copy") || cursors[1].state->fb != &cur[1].fb)
        fail("TEST_ONLY of a typed cursor did something");
    free(hw);
    free(log);
    /* No cursor memory at load: the error with its errsite, then refusals. */
    capture_begin(&inner);
    cursor_creates = 1;
    cursor_create_error = -ENOMEM;
    psb_intel_cursor_init(&owner.dev, &crtcs[1]);
    cursor_create_error = 0;
    log = capture_end(&inner);
    atomic_cursor(&s, 1, &cur[2].fb, 1, 1);
    if (!strstr(log, "message pipe 1: no cursor memory (-12)\n") || crtcs[1].cursor_pobj ||
        commit_flags(&s, true, false) != -ENOMEM)
        fail("a failed cursor memory allocation was not loud, or its typed cursor not refused");
    free(log);
    owner.ops = &oaktrail_cursor_ops;
    atomic_cursor(&s, 1, &cursor_fb, 1, 1);
    if (commit_flags(&s, true, false) != -ENOMEM)
        fail("a dumb cursor without cursor memory to copy it into was not refused");
    owner.ops = &chip_ops;
    crtcs[1].cursor_pobj = &cursor_memories[1];
    /* A nonblocking typed flip carrying the unchanged cursor, its BO's writer
     * still running: the flip's work waits only for the client's fence. */
    typed_init(&front[0], &xrgb8888, 1280, 800, 4);
    typed_init(&front[1], &xrgb8888, 1280, 800, 5);
    atomic_primary(&s, 1, &front[0]);
    if (commit_flags(&s, false, false))
        fail("the first typed show was refused");
    resv_write_fence = &late;
    atomic_primary(&s, 1, &front[1]);
    s.planes[1].new_state->fence = &client;
    add_cursor(&s, 1, &cur[1].fb, 9, 9);
    flip_events[1] = (struct drm_pending_vblank_event){.sent = false};
    s.crtcs[1].new_state->event = &flip_events[1];
    if (psb_intel_atomic_check(&owner.dev, &s) || psb_intel_atomic_commit(&owner.dev, &s, true) ||
        planes[1].state->fb != &front[1].fb || late.waits || late.signaled)
        fail("a nonblocking flip waited for an unchanged cursor's writer");
    resv_write_fence = NULL;
    pipe_vblank(1);
    flip_put(&s, 1);
    free(s.planes[3].old_state);
    pipe_vblank(1);
    if (poulsback_display_psb_retire(&front[0].image))
        fail("the flipped-out front did not retire");
    /* A commit that a connector's property refuses, after its planes were prepared, drops the new
     * image's pin and keeps the shown one's. */
    buffer_init(&dumb, &argb8888, 64, 64, 0x00700000, false);
    event("cursor_set", cursor_ioctl(1, &cursor_fb, 1, 2));
    vga_connector.base.properties = &props;
    capture_begin(&inner);
    atomic_cursor(&s, 1, &dumb.fb, 1, 2);
    add_connector(&s, 1);
    __set_bit(0, to_gma_connector_state(s.connectors[1].new_state)->set);
    to_gma_connector_state(s.connectors[1].new_state)->values[0] = 12;
    sdvo_set_result = -EIO;
    ret = commit_flags(&s, false, false);
    sdvo_set_result = 0;
    vga_connector.base.properties = NULL;
    log = capture_end(&inner);
    if (ret != -EIO ||
        strcmp(log, "pin 0x00700000\nsdvo set_property value 12\n"
                    "message connector VGA-1: left_margin not applied (-5)\n"
                    "unpin 0x00700000\n") ||
        cursors[1].state->fb != &cursor_fb || props.values[0] != 10)
        fail("a refused cursor commit kept its image's pin or dropped the shown one's");
    free(log);
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    atomic_finish(&console, &front[1]);
    typed_free(&front[0]);
    typed_free(&front[1]);
    for (unsigned int k = 0; k < 3; k++)
        typed_free(&cur[k]);
    free(capture_end(&c));
}

/* The invariant: every typed framebuffer ADDFB2 accepts (poulsback_framebuffer.c
 * command_matches: XRGB8888 or ARGB8888, LINEAR, poulsback_vm_scanout_view_ok)
 * that the core lets onto the cursor plane (its one format, ARGB8888) passes
 * the cursor check at the cursor's 64x64 and is copied row by row, whatever
 * its pitch (a row may cross a page); any other size is refused. The
 * hardware hash is the copy's, on both chips, a dumb image's too. */
static void cursor_typed_matrix(const struct panel *panel)
{
    static const u32 sides[] = {1, 63, 64, 65, 128};
    struct drm_atomic_state s;
    struct buffer console, cur;
    struct capture c;
    u32 w, h, pitch, extra, checked = 0, crossing = 0;
    capture_begin(&c);
    reset_device(panel);
    cursor_memories_init(&chip_ops);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &console, &panel_mode, 0, 0);
    for (w = 0; w < ARRAY_SIZE(sides); w++)
        for (h = 0; h < ARRAY_SIZE(sides); h++)
            for (pitch = 64; pitch <= 64 * 40; pitch += 64)
                for (extra = 0; extra < 2; extra++) {
                    u64 size = (((u64)pitch * sides[h] + PAGE_SIZE - 1) & ~(u64)(PAGE_SIZE - 1)) +
                               extra * PAGE_SIZE;
                    int ret;
                    if (!poulsback_vm_scanout_view_ok(sides[w], sides[h], pitch, size))
                        continue;
                    cursor_typed_init(&cur, pitch, checked % 5);
                    cur.fb.width = sides[w];
                    cur.fb.height = sides[h];
                    cur.object.base.size = (size_t)size;
                    atomic_cursor(&s, 1, &cur.fb, 0, 0);
                    ret = commit_flags(&s, true, false);
                    if (ret != (sides[w] == 64 && sides[h] == 64 ? 0 : -EINVAL))
                        fail("the cursor check's answer on an ADDFB2-accepted typed framebuffer");
                    if (!ret) {
                        struct drm_plane_state ps = {.fb = &cur.fb};
                        gma_cursor_update(&crtcs[1].base, NULL, &ps, false);
                        if (!cursor_memory_holds(1, &cur))
                            fail("a typed cursor at an accepted pitch was not copied row by row");
                        crossing += pitch % 256 != 0;
                        ps.fb = NULL;
                        gma_cursor_update(&crtcs[1].base, &cur.fb, &ps, false);
                    }
                    checked++;
                    typed_free(&cur);
                }
    if (!crossing)
        fail("no accepted pitch put a cursor row across a page");
    for (unsigned int k = 0; k < 2; k++) {
        u32 regs[3];
        cursor_memories_init(k ? &oaktrail_cursor_ops : &chip_ops);
        cursor_typed_init(&cur, 384, 3);
        if (cursor_ioctl(1, &cur.fb, 0, 0))
            fail("a typed cursor at pitch 384 was refused");
        regs[0] = *slot(CURBCNTR);
        regs[1] = *slot(CURBBASE);
        regs[2] = *slot(CURBPOS);
        if (psb_display_cursor_hash(&owner.dev, 1, regs) != cursor_memory_hash(1) ||
            !cursor_memory_hash(1))
            fail("the cursor hash is not the typed cursor's copy");
        if (cursor_ioctl(1, &cursor_fb, 0, 0))
            fail("a dumb cursor after a typed one was refused");
        regs[1] = *slot(CURBBASE);
        if (psb_display_cursor_hash(&owner.dev, 1, regs) != cursor_memory_hash(1))
            fail("the cursor hash is not the dumb cursor's copy");
        cursor_ioctl(1, NULL, 0, 0);
        typed_free(&cur);
    }
    owner.ops = &chip_ops;
    printf("cursor matrix %u framebuffers\n", checked);
    free(capture_end(&c));
}

/* DPMS as wlroots drives it: ACTIVE 0 with the cursor off, then ACTIVE 1
 * with the same typed image, which the plane no longer had: one copy, then
 * CURBCNTR and CURBBASE. Between them an image set and taken off the
 * inactive CRTC touches nothing (docs/internals/kernel/display.md). Golden. */
static void cursor_typed_dpms(const struct panel *panel, const struct psb_ops *ops,
                              const char *chip)
{
    struct drm_atomic_state s;
    struct buffer console, cur;
    struct capture c;
    char name[96], *log, *hw;
    const char *at;
    unsigned int copies = 0, k;
    int ret;
    snprintf(name, sizeof(name), "typed cursor (%s): ACTIVE 0 with it off, ACTIVE 1 with it", chip);
    scenario(panel, name);
    reset_device(panel);
    cursor_memories_init(ops);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &console, &panel_mode, 0, 0);
    cursor_typed_init(&cur, 256, 4);
    event("cursor_set", cursor_ioctl(1, &cur.fb, 7, 8));
    atomic_cursor(&s, 1, NULL, 0, 0);
    s.crtcs[1].new_state->active = false;
    ret = commit_flags(&s, false, false);
    event("atomic_commit", ret);
    if (ret || crtcs[1].base.state->active || cursors[1].state->fb)
        fail("ACTIVE 0 with the cursor off left the pipe active or the cursor on");
    cursor_memory_fill(1, 0x5a);
    for (k = 0; k < 2; k++) {
        atomic_cursor(&s, 1, k ? NULL : &cur.fb, 1, 2);
        capture_begin(&c);
        ret = commit_flags(&s, false, false);
        log = capture_end(&c);
        hw = hardware_lines(log);
        if (ret || *hw || strstr(log, "typed-cursor-copy") || !cursor_memory_filled(1, 0x5a))
            fail("a typed cursor set or taken off on an inactive CRTC touched the hardware");
        free(hw);
        free(log);
    }
    atomic_cursor(&s, 1, &cur.fb, 7, 8);
    s.crtcs[1].new_state->active = true;
    capture_begin(&c);
    ret = commit_flags(&s, false, false);
    log = capture_end(&c);
    fputs(log, stdout);
    event("atomic_commit", ret);
    for (at = log; (at = strstr(at, "typed-cursor-copy ")); at++)
        copies++;
    if (ret || !crtcs[1].base.state->active || copies != 1 || !cursor_memory_holds(1, &cur) ||
        !strstr(log, "W CURBCNTR") || !strstr(log, "W CURBBASE") ||
        *slot(CURBCNTR) != ((1U << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE) ||
        *slot(CURBBASE) != cursor_base(1))
        fail("ACTIVE 1 with the same typed cursor: not one copy, CURBCNTR and CURBBASE");
    free(log);
    event("cursor_set", cursor_ioctl(1, NULL, 0, 0));
    set_config(1, &console, &panel_mode, 0, 0);
    typed_free(&cur);
}

/* A cursor on a pipe that slept while off, its registers lost: DPMS on after the sleep, a full
 * mode set, writes the plane's unchanged image, position, control and base again, once. */
static void cursor_after_sleep(const struct panel *panel, const struct psb_ops *ops)
{
    static const u32 lost[] = {CURBCNTR, CURBBASE, CURBPOS};
    struct drm_atomic_state s;
    struct buffer console, cur;
    struct drm_framebuffer *fb;
    struct capture c;
    char *log;
    unsigned int k, i;
    capture_begin(&c);
    reset_device(panel);
    cursor_memories_init(ops);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &console, &panel_mode, 0, 0);
    cursor_typed_init(&cur, 256, 4);
    for (k = 0; k < 2; k++) {
        fb = k ? &cursor_fb : &cur.fb;
        cursor_ioctl(1, fb, 7, 8);
        atomic_cursor(&s, 1, fb, 7, 8);
        s.crtcs[1].new_state->active = false;
        if (commit_flags(&s, false, false))
            fail("ACTIVE 0 with a cursor was refused");
        /* What poulsback_sleep_leave marks and the power cut clears. */
        crtcs[1].programmed = false;
        crtcs[1].cursor_lost = true;
        for (i = 0; i < ARRAY_SIZE(lost); i++)
            *slot(lost[i]) = 0;
        cursor_memory_fill(1, 0);
        atomic_cursor(&s, 1, fb, 7, 8);
        s.crtcs[1].new_state->active = true;
        if (commit_flags(&s, false, false) || !crtcs[1].base.state->active)
            fail("ACTIVE 1 after a sleep was refused");
        if (*slot(CURBCNTR) != ((1U << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE) ||
            *slot(CURBBASE) != crtcs[1].cursor_addr || *slot(CURBPOS) != (8U << 16 | 7) ||
            (!k && !cursor_memory_holds(1, &cur)))
            fail("a cursor did not come back with its pipe after a sleep");
        free(capture_end(&c));
        capture_begin(&c);
        atomic_cursor(&s, 1, fb, 7, 8);
        if (commit_flags(&s, false, false))
            fail("an unchanged cursor was refused");
        log = capture_end(&c);
        if (strstr(log, "W CURB"))
            fail("an unchanged cursor was written again");
        free(log);
        capture_begin(&c);
    }
    cursor_ioctl(1, NULL, 0, 0);
    typed_free(&cur);
    free(capture_end(&c));
}

/* Whether every start of PIPE in LOG finds its cursor off. RUNNING and SHOWN: the pipe's and the
 * cursor's state before the log. */
static bool cursor_off_at_starts(const char *log, unsigned int pipe, bool running, bool shown)
{
    const char *conf = pipe ? "W B.conf 0x" : "W A.conf 0x";
    const char *control = pipe ? "W CURBCNTR 0x" : "W CURACNTR 0x";
    const char *line;
    for (line = log; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (!strncmp(line, control, strlen(control))) {
            shown = strtoul(line + strlen(control), NULL, 16) != 0;
        } else if (!strncmp(line, conf, strlen(conf))) {
            const bool on = strtoul(line + strlen(conf), NULL, 16) >> 31;
            if (on && !running && shown)
                return false;
            running = on;
        }
    }
    return true;
}

/* A cursor on a pipe that a refused mode left off: nothing changed there, by the refused commit
 * itself (a new image, or registers lost before) or after it (a move, a new image, a hide), is
 * written while the pipe is off. The next good mode set writes what the plane then has,
 * a hide too, once. */
static void cursor_after_refused_mode(const struct panel *panel, const struct psb_ops *ops)
{
    enum { MOVE, IMAGE, HIDE, UNCHANGED, WITH_REFUSED, LOST_BEFORE, CASES };
    struct drm_display_mode slow = panel_mode, other = user_mode(1024, 600);
    struct buffer console, cur;
    struct drm_framebuffer *shown;
    struct capture c, inner;
    unsigned int k;
    char *log;
    slow.clock = 4000;
    capture_begin(&c);
    for (k = 0; k < CASES; k++) {
        reset_device(panel);
        cursor_memories_init(ops);
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        set_config(1, &console, &panel_mode, 0, 0);
        cursor_typed_init(&cur, 256, 4);
        cursor_ioctl(1, &cursor_fb, 7, 8);
        crtcs[1].cursor_lost = k == LOST_BEFORE;
        owner.mode_dev.panel_fixed_mode = &slow;
        set_config_cursor = k == WITH_REFUSED ? &cur.fb : NULL;
        capture_begin(&inner);
        if (set_config(1, &console, &other, 0, 0) || !crtcs[1].mode_failed)
            fail("the mode was not refused");
        set_config_cursor = NULL;
        free(capture_end(&inner));
        if (*slot(CURBCNTR) || *slot(CURBBASE))
            fail("a refused mode left its stopped pipe's cursor shown");
        capture_begin(&inner);
        if (k == MOVE && cursor_ioctl(1, &cursor_fb, 20, 30))
            fail("a move on a pipe that a refused mode left off was refused");
        if (k == IMAGE && cursor_ioctl(1, &cur.fb, 7, 8))
            fail("an image on a pipe that a refused mode left off was refused");
        if (k == HIDE && cursor_ioctl(1, NULL, 0, 0))
            fail("a hide on a pipe that a refused mode left off was refused");
        log = capture_end(&inner);
        if (strstr(log, "W CURB") || !crtcs[1].cursor_lost)
            fail("a cursor was written on a pipe that a refused mode left off");
        free(log);
        shown = cursors[1].state->fb;
        owner.mode_dev.panel_fixed_mode = &panel_mode;
        capture_begin(&inner);
        if (set_config(1, &console, &other, 0, 0) || crtcs[1].mode_failed || crtcs[1].cursor_lost)
            fail("the mode set after a refused mode failed or left the cursor unwritten");
        log = capture_end(&inner);
        if (!strstr(log, "W B.conf 0x8") || !strstr(log, "W CURBCNTR") ||
            strstr(log, "W CURBCNTR") < strstr(log, "W B.conf 0x8"))
            fail("the cursor was not written after its pipe went on");
        free(log);
        if (shown != (k == HIDE ? NULL : k == IMAGE || k == WITH_REFUSED ? &cur.fb : &cursor_fb))
            fail("the cursor plane does not hold the client's last image");
        if (!shown
                ? *slot(CURBCNTR) != CURSOR_MODE_DISABLE || *slot(CURBBASE)
                : *slot(CURBCNTR) != ((1U << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE) ||
                      *slot(CURBBASE) != crtcs[1].cursor_addr ||
                      *slot(CURBPOS) !=
                          ((u32)cursors[1].state->crtc_y << 16 | (u32)cursors[1].state->crtc_x) ||
                      (shown == &cur.fb && !cursor_memory_holds(1, &cur)))
            fail("the mode set after a refused mode did not write the cursor the plane has");
        capture_begin(&inner);
        set_config(1, &console, &panel_mode, 0, 0);
        log = capture_end(&inner);
        if (!cursor_off_at_starts(log, 1, true, shown))
            fail("a mode set started its pipe with the cursor shown");
        if (shown ? *slot(CURBCNTR) != ((1U << 28) | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE)
                  : strstr(log, "W CURB") != NULL)
            fail("a mode set did not bring the cursor back, or wrote a hidden one");
        free(log);
        cursor_ioctl(1, NULL, 0, 0);
        typed_free(&cur);
    }
    free(capture_end(&c));
}

/* A cursor and its pipe's stop and start: hidden, moved, given a new image, left alone or shown, in
 * the commit that stops the pipe or while it is off, there by an atomic commit and by the legacy
 * request. The stop turns the cursor off, a stopped pipe is written nothing, and the commit that
 * turns the pipe on, with the plane or without it, writes what the plane then has, once; so it does
 * after a TEST_ONLY commit and after a sleep in between. The sleep is simulated: its mark is set and
 * the registers cleared, the resume code does not run. */
static void cursor_over_stop(const struct panel *panel, const struct psb_ops *ops,
                             unsigned int pipe)
{
    enum { HIDE, MOVE, IMAGE, NONE, SHOW, CHANGES };
    enum { IN_STOP, ATOMIC, LEGACY, WAYS };
    enum { NOTHING, TEST_ONLY, SLEEP, MEANWHILES };
    const u32 control = pipe ? CURBCNTR : CURACNTR, base = pipe ? CURBBASE : CURABASE;
    const u32 pos = pipe ? CURBPOS : CURAPOS, conf = pipe ? PIPEBCONF : PIPEACONF;
    const u32 enabled = pipe << 28 | CURSOR_MODE_64_ARGB_AX | MCURSOR_GAMMA_ENABLE;
    struct gma_crtc *crtc = &crtcs[pipe];
    struct drm_atomic_state s;
    struct buffer console, cur;
    struct drm_framebuffer *fb, *before;
    struct capture c, inner;
    unsigned int k, x, y;
    char *log, *hw;
    int ret;
    capture_begin(&c);
    for (k = 0; k < CHANGES * WAYS * MEANWHILES * 2; k++) {
        const unsigned int change = k % CHANGES, way = k / CHANGES % WAYS;
        const unsigned int meanwhile = k / (CHANGES * WAYS) % MEANWHILES;
        const bool with_plane = k / (CHANGES * WAYS * MEANWHILES);
        reset_device(panel);
        cursor_memories_init(ops);
        buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
        if (pipe ? set_config(1, &console, &panel_mode, 0, 0) : set_config_vga(&console))
            fail("the pipe did not come on");
        cursor_typed_init(&cur, 256, 4);
        cursor_ioctl(pipe, &cursor_fb, 7, 8);
        if (*slot(control) != enabled || !(*slot(conf) >> 31))
            fail("the cursor is not shown on a running pipe");
        before = change == SHOW ? NULL : &cursor_fb;
        if (!before)
            cursor_ioctl(pipe, NULL, 0, 0);
        fb = change == HIDE ? NULL : change == IMAGE ? &cur.fb : &cursor_fb;
        x = change == MOVE ? 20 : 7;
        y = change == MOVE ? 30 : 8;

        capture_begin(&inner);
        atomic_cursor(&s, pipe, way == IN_STOP ? fb : before, way == IN_STOP ? (int)x : 7,
                      way == IN_STOP ? (int)y : 8);
        s.crtcs[pipe].new_state->active = false;
        ret = commit_flags(&s, false, false);
        log = capture_end(&inner);
        hw = strstr(log, pipe ? "W CURBCNTR 0x00000000" : "W CURACNTR 0x00000000");
        if (ret || *slot(conf) >> 31 || *slot(control) || *slot(base) ||
            (before && (!hw || strstr(log, pipe ? "W B.conf 0x0" : "W A.conf 0x0") < hw)))
            fail("a pipe stopped with its cursor shown");
        free(log);

        cursor_memory_fill(pipe, 0x5a);
        capture_begin(&inner);
        ret = 0;
        if (way == LEGACY) {
            ret = cursor_ioctl(pipe, fb, (int)x, (int)y);
        } else if (way == ATOMIC) {
            atomic_cursor(&s, pipe, fb, (int)x, (int)y);
            ret = commit_flags(&s, false, false);
        }
        if (meanwhile == TEST_ONLY) {
            atomic_cursor(&s, pipe, change == HIDE ? &cur.fb : NULL, 1, 2);
            s.crtcs[pipe].new_state->active = true;
            ret |= commit_flags(&s, true, false);
        }
        log = capture_end(&inner);
        hw = hardware_lines(log);
        if (ret || *hw || strstr(log, "typed-cursor-copy") || !cursor_memory_filled(pipe, 0x5a))
            fail("a cursor changed while its pipe is off was refused or reached the hardware");
        free(hw);
        free(log);
        if (meanwhile == SLEEP) {
            /* What poulsback_sleep_leave marks and the power cut clears. */
            crtc->programmed = false;
            crtc->cursor_lost = true;
            *slot(control) = *slot(base) = *slot(pos) = 0;
        }

        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_crtc(&s, pipe);
        if (with_plane)
            add_cursor(&s, pipe, fb, (int)x, (int)y);
        s.crtcs[pipe].new_state->active = true;
        capture_begin(&inner);
        ret = commit_flags(&s, false, false);
        log = capture_end(&inner);
        if (ret || !(*slot(conf) >> 31) || crtc->cursor_lost)
            fail("ACTIVE 1 was refused or left the cursor unwritten");
        if (!cursor_off_at_starts(log, pipe, false, false))
            fail("a pipe came on with a cursor shown");
        free(log);
        if (!fb ? *slot(control) || *slot(base)
                : *slot(control) != enabled || *slot(base) != crtc->cursor_addr ||
                      *slot(pos) != (y << 16 | x) ||
                      (fb == &cur.fb && !cursor_memory_holds(pipe, &cur)))
            fail("the pipe came on without the cursor the plane has");
        capture_begin(&inner);
        atomic_cursor(&s, pipe, fb, (int)x, (int)y);
        if (commit_flags(&s, false, false))
            fail("an unchanged cursor was refused");
        log = capture_end(&inner);
        if (strstr(log, pipe ? "W CURB" : "W CURA"))
            fail("an unchanged cursor was written again");
        free(log);
        cursor_ioctl(pipe, NULL, 0, 0);
        typed_free(&cur);
    }
    free(capture_end(&c));
}

static bool cursor_shown(unsigned int pipe)
{
    return *slot(pipe ? CURBCNTR : CURACNTR) &&
           *slot(pipe ? CURBBASE : CURABASE) == crtcs[pipe].cursor_addr;
}
static bool cursor_hidden(unsigned int pipe)
{
    return !*slot(pipe ? CURBCNTR : CURACNTR) && !*slot(pipe ? CURBBASE : CURABASE);
}

/* The CRTCs in PIPES (a bit each) to ACTIVE as in ON, in one commit without their planes. */
static void crtcs_active(unsigned int pipes, unsigned int on)
{
    struct drm_atomic_state s = {.dev = &owner.dev};
    unsigned int pipe;
    for (pipe = 0; pipe < 2; pipe++)
        if (pipes >> pipe & 1) {
            add_crtc(&s, pipe);
            s.crtcs[pipe].new_state->active = on >> pipe & 1;
        }
    if (commit_flags(&s, false, false))
        fail("ACTIVE on one or both CRTCs was refused");
}

/* A disable turns a shown cursor off before the pipe, and the next mode set shows it again. Two pipes
 * keep their cursors apart: both off in one commit, then one on alone, one off as the other comes on,
 * and a mode set of one. */
static void cursor_disable_and_two_pipes(const struct panel *panel, const struct psb_ops *ops)
{
    struct drm_atomic_state s;
    struct buffer console, vga;
    struct capture c, inner;
    const char *off;
    char *log;
    capture_begin(&c);
    reset_device(panel);
    cursor_memories_init(ops);
    buffer_init(&console, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    buffer_init(&vga, &xrgb8888, 1280, 800, MODEL_CONSOLE_OFFSET, false);
    set_config(1, &console, &panel_mode, 0, 0);
    cursor_ioctl(1, &cursor_fb, 7, 8);
    capture_begin(&inner);
    set_config(1, NULL, NULL, 0, 0);
    log = capture_end(&inner);
    off = strstr(log, "W CURBCNTR 0x00000000");
    if (!cursor_hidden(1) || *slot(PIPEBCONF) >> 31 || !off || strstr(log, "W B.conf 0x0") < off)
        fail("a disable stopped the pipe with its cursor shown");
    free(log);
    capture_begin(&inner);
    set_config(1, &console, &panel_mode, 0, 0);
    log = capture_end(&inner);
    if (!cursor_off_at_starts(log, 1, false, false) || !cursors[1].state->fb || !cursor_shown(1))
        fail("the mode set after a disable did not show the plane's cursor");
    free(log);

    if (set_config_vga(&vga) || cursor_ioctl(0, &cursor_fb, 9, 9) || !cursor_shown(0) ||
        !cursor_shown(1))
        fail("two pipes do not show their cursors");
    crtcs_active(3, 0);
    if (!cursor_hidden(0) || !cursor_hidden(1) || *slot(PIPEACONF) >> 31 || *slot(PIPEBCONF) >> 31)
        fail("two pipes stopped with a cursor shown");
    crtcs_active(1, 1);
    if (!cursor_shown(0) || crtcs[0].cursor_lost || !cursor_hidden(1) || !crtcs[1].cursor_lost)
        fail("pipe A alone on: its cursor is not back, or pipe B's was written");
    crtcs_active(3, 2);
    if (!cursor_hidden(0) || !crtcs[0].cursor_lost || !cursor_shown(1) || crtcs[1].cursor_lost)
        fail("pipe A off as pipe B comes on: a cursor is wrong");
    crtcs_active(1, 1);
    s = (struct drm_atomic_state){.dev = &owner.dev};
    add_crtc(&s, 1);
    s.crtcs[1].new_state->mode_changed = true;
    s.allow_modeset = true;
    capture_begin(&inner);
    if (commit_flags(&s, false, false))
        fail("a mode set of pipe B was refused");
    log = capture_end(&inner);
    if (strstr(log, "W CURA") || !cursor_shown(0) || !cursor_shown(1) ||
        !cursor_off_at_starts(log, 1, true, true))
        fail("a mode set of pipe B wrote pipe A's cursor or started with its own shown");
    free(log);
    cursor_ioctl(0, NULL, 0, 0);
    cursor_ioctl(1, NULL, 0, 0);
    free(capture_end(&c));
}

static void cursor_typed_checks(void)
{
    unsigned int i, pipe;
    for (i = 0; i < ARRAY_SIZE(panels); i++) {
        cursor_typed_sequence(&panels[i], &chip_ops, "Poulsbo");
        cursor_typed_sequence(&panels[i], &oaktrail_cursor_ops, "Oak Trail");
        cursor_typed_dpms(&panels[i], &chip_ops, "Poulsbo");
        cursor_typed_dpms(&panels[i], &oaktrail_cursor_ops, "Oak Trail");
        cursor_after_sleep(&panels[i], &chip_ops);
        cursor_after_sleep(&panels[i], &oaktrail_cursor_ops);
        cursor_after_refused_mode(&panels[i], &chip_ops);
        cursor_after_refused_mode(&panels[i], &oaktrail_cursor_ops);
        for (pipe = 0; pipe < 2; pipe++) {
            cursor_over_stop(&panels[i], &chip_ops, pipe);
            cursor_over_stop(&panels[i], &oaktrail_cursor_ops, pipe);
        }
        cursor_disable_and_two_pipes(&panels[i], &chip_ops);
        cursor_disable_and_two_pipes(&panels[i], &oaktrail_cursor_ops);
        cursor_typed_pipe_a();
        cursor_long_object();
        cursor_stolen_image(&panels[i]);
        cursor_typed_writers(&panels[i]);
        cursor_typed_matrix(&panels[i]);
    }
}

/* The SDVO B encoder's own bodies on Poulsbo pipe A (a VGA sink), over the
 * recording command model: mode_set sends the adjusted mode's DTD at its dot
 * clock and the link's clock rate multiplier (4x below 50 MHz, 2x below
 * 100 MHz, else 1x); restore on a running pipe writes the saved port word,
 * then the encoder's mode set and DPMS on for the pipe's mode, and nothing
 * more on a pipe that is off, by its state or a refused mode, or with no sink; the connector check makes the
 * commit a mode set of its pipe only for a property set to another value. */
static void sdvo_mode(struct drm_display_mode *m, int clock, int h, int hs, int he, int ht, int v,
                      int vs, int ve, int vt, unsigned int flags)
{
    *m = (struct drm_display_mode){.clock = clock,
                                   .hdisplay = h,
                                   .hsync_start = hs,
                                   .hsync_end = he,
                                   .htotal = ht,
                                   .vdisplay = v,
                                   .vsync_start = vs,
                                   .vsync_end = ve,
                                   .vtotal = vt,
                                   .flags = flags};
    drm_mode_set_crtcinfo(m, 0);
}
/* PORT, the encoder on SDVO B, drives a connector with OUTPUT from PIPE, in the VGA connector's place. */
static struct sdvo_connector_model sdvo_sink;
static void sdvo_drive(struct psb_intel_sdvo *port, u16 output, unsigned int pipe)
{
    port->base.type = INTEL_OUTPUT_SDVO;
    port->base.base =
        (struct drm_encoder){&owner.dev, &crtcs[pipe].base, NULL, {NULL, NULL}, 1U << pipe};
    port->sdvo_reg = SDVOB;
    sdvo_sink = (struct sdvo_connector_model){.connector = {.dev = &owner.dev,
                                                            .name = "VGA-1",
                                                            .status = connector_status_connected,
                                                            .encoder = &port->base.base,
                                                            .attached = &port->base},
                                              .sdvo = {.output_flag = output}};
    connectors[1] = &sdvo_sink.connector;
}
static void sdvo_checks(void)
{
    static struct drm_property margin = {.name = "left_margin"};
    static struct drm_object_properties props = {1, {&margin}, {10}};
    static const u8 rates[] = {SDVO_CLOCK_RATE_MULT_4X, SDVO_CLOCK_RATE_MULT_2X,
                               SDVO_CLOCK_RATE_MULT_1X};
    struct psb_intel_sdvo port = {0};
    struct drm_display_mode modes[3];
    struct gma_connector_state *gs;
    struct drm_atomic_state s;
    struct capture c;
    const unsigned int last = DRM_OBJECT_MAX_PROPERTY - 1;
    unsigned int i, before;
    int ret;
    puts("=== sdvo encoder");
    reset_device(&panels[0]);
    sdvo_mode(&modes[0], 25175, 640, 656, 752, 800, 480, 490, 492, 525, 0);
    sdvo_mode(&modes[1], 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0);
    sdvo_mode(&modes[2], 108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066,
              DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC);
    sdvo_drive(&port, SDVO_OUTPUT_RGB0, 0);
    for (i = 0; i < 3; i++) {
        printf("sdvo mode_set clock %d\n", modes[i].clock);
        sdvo_rate = 0;
        psb_intel_sdvo_mode_set(&port.base.base, &modes[i], &modes[i]);
        if (sdvo_rate != rates[i] || sdvo_input_clock != modes[i].clock / 10 ||
            (*slot(SDVOB) & (SDVO_PIPE_B_SELECT | SDVO_ENABLE)))
            fail("SDVO mode_set: wrong clock rate, input DTD clock or port word");
    }
    /* Restore after a sleep, pipe A running 1024x768. */
    crtcs[0].base.state->active = true;
    crtcs[0].base.state->mode = crtcs[0].base.state->adjusted_mode = modes[1];
    port.saveSDVO = SDVO_ENABLE | (9U << 19) | SDVO_BORDER_ENABLE;
    *slot(SDVOB) = 0;
    puts("sdvo restore pipe A on");
    sdvo_rate = 0;
    psb_intel_sdvo_restore(&sdvo_sink.connector);
    if (sdvo_rate != SDVO_CLOCK_RATE_MULT_2X || sdvo_last_cmd != SDVO_CMD_SET_ACTIVE_OUTPUTS ||
        !(*slot(SDVOB) & SDVO_ENABLE))
        fail("SDVO restore on a running pipe did not set the mode and enable the port");
    puts("sdvo restore pipe A off");
    crtcs[0].base.state->active = false;
    before = sdvo_commands;
    psb_intel_sdvo_restore(&sdvo_sink.connector);
    /* A pipe that a refused mode left off under an active state. */
    crtcs[0].base.state->active = crtcs[0].mode_failed = true;
    capture_begin(&c);
    psb_intel_sdvo_restore(&sdvo_sink.connector);
    free(capture_end(&c));
    if (sdvo_commands != before)
        fail("SDVO restore lit the port of a pipe that a refused mode left off");
    crtcs[0].mode_failed = false;
    sdvo_sink.connector.status = connector_status_disconnected;
    puts("sdvo restore no sink");
    psb_intel_sdvo_restore(&sdvo_sink.connector);
    if (sdvo_commands != before || *slot(SDVOB) != port.saveSDVO)
        fail("SDVO restore without a running pipe and sink sent a command");
    crtcs[0].base.state->active = false;
    /* A connector property set, in the last slot: the committed value again, then another. */
    connectors[1] = &vga_connector;
    vga_connector.dev = &owner.dev;
    props.count = DRM_OBJECT_MAX_PROPERTY;
    props.values[last] = 10;
    vga_connector.base.properties = &props;
    for (i = 0; i < 3; i++) {
        s = (struct drm_atomic_state){.dev = &owner.dev};
        add_connector(&s, 1);
        s.connectors[1].new_state->crtc = i < 2 ? &crtcs[0].base : NULL;
        gs = to_gma_connector_state(s.connectors[1].new_state);
        __set_bit(last, gs->set);
        gs->values[last] = i == 0 ? 10 : 12;
        ret = psb_intel_sdvo_connector_atomic_check(&vga_connector, &s);
        printf("sdvo connector check value %llu crtc %d: %d, mode set %d\n", gs->values[last],
               s.connectors[1].new_state->crtc != NULL, ret,
               s.crtcs[0].ptr && s.crtcs[0].new_state->mode_changed);
        if (ret || (s.crtcs[0].ptr != NULL) != (i == 1) ||
            (s.crtcs[0].ptr && !s.crtcs[0].new_state->mode_changed))
            fail("SDVO connector check: a mode set not exactly for a changed value");
    }
    vga_connector.base.properties = NULL;
}

/* PIPEBSTAT's FIFO underrun bit on a running pipe B: an event's write-back
 * and a vblank interrupt turned on and off clear the status bits they handle
 * and leave bit 31; poulsback_display reports it and clears it, so its next
 * read shows only a new underrun. Then Oak Trail's pipe enable. */
static void underrun_checks(void)
{
    struct seq_file file = {&owner.dev};
    puts("=== FIFO underrun");
    reset_device(&panels[0]);
    *slot(PIPEBCONF) = PIPEACONF_ENABLE;
    *slot(PIPEBSTAT) =
        PIPE_FIFO_UNDERRUN | PIPE_LEGACY_BLC_EVENT_ENABLE | PIPE_VSYNC_STATUS | PIPE_VBLANK_STATUS;
    gma_pipe_event_handler(&owner.dev, 1);
    owner.irqmask_lock = 1;
    gma_enable_pipestat(&owner, 1, PIPE_VBLANK_INTERRUPT_ENABLE);
    owner.irqmask_lock = 0;
    *slot(PIPEBSTAT) |= PIPE_VBLANK_STATUS;
    gma_pipe_event_handler(&owner.dev, 1);
    owner.irqmask_lock = 1;
    gma_disable_pipestat(&owner, 1, PIPE_VBLANK_INTERRUPT_ENABLE);
    owner.irqmask_lock = 0;
    if (*slot(PIPEBSTAT) != (PIPE_FIFO_UNDERRUN | PIPE_LEGACY_BLC_EVENT_ENABLE))
        fail("the interrupt code cleared FIFO underrun or kept another status bit");
    mark("show with an underrun");
    psb_display_show_pipe(&file, &owner.dev, 1);
    if (*slot(PIPEBSTAT) != PIPE_LEGACY_BLC_EVENT_ENABLE)
        fail("poulsback_display left FIFO underrun set or changed an enable");
    mark("show again");
    psb_display_show_pipe(&file, &owner.dev, 1);
    *slot(PIPEBCONF) = 0;

    /* Oak Trail's pipe enable clears it as Poulsbo's does; a DPMS on of a
     * pipe already running leaves it. */
    static const struct psb_ops mrst_ops = {.lvds_mask = 1 << 0, OAKTRAIL_MODEL_OPS};
    puts("=== FIFO underrun: oaktrail pipe enable");
    reset_device(&panels[0]);
    model_mrst = true;
    owner.ops = &mrst_ops;
    owner.regmap = oaktrail_regmap;
    owner.core_freq = 200;
    *slot(PIPEASTAT) = PIPE_FIFO_UNDERRUN | PIPE_LEGACY_BLC_EVENT_ENABLE;
    oaktrail_helper_funcs.dpms(&crtcs[0].base, DRM_MODE_DPMS_ON);
    if (*slot(PIPEASTAT) != PIPE_LEGACY_BLC_EVENT_ENABLE || !(*slot(PIPEACONF) & PIPEACONF_ENABLE))
        fail("Oak Trail's pipe enable left FIFO underrun set or changed an enable");
    *slot(PIPEASTAT) |= PIPE_FIFO_UNDERRUN;
    oaktrail_helper_funcs.dpms(&crtcs[0].base, DRM_MODE_DPMS_ON);
    if (!(*slot(PIPEASTAT) & PIPE_FIFO_UNDERRUN))
        fail("a DPMS on of a running Oak Trail pipe cleared FIFO underrun");
    oaktrail_helper_funcs.dpms(&crtcs[0].base, DRM_MODE_DPMS_OFF);
    model_mrst = false;
}

/* A primary plane is the lowest one, and only Oak Trail's pipe A turns: 0 or 180 degrees. */
static void plane_property_checks(void)
{
    static const struct psb_ops chips[] = {{PSB_CHIP_DATA}, {OAKTRAIL_CHIP_DATA}, {TNC_CHIP_DATA}};
    static const struct {
        int chip, pipe;
        unsigned int turns;
    } rows[] = {{0, 0, 0}, {0, 1, 0}, {1, 0, 1}, {1, 1, 0}, {2, 0, 0}, {2, 1, 0}};
    struct drm_plane plane = {.dev = &owner.dev};
    for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
        const struct plane_properties *got = &plane_properties;
        owner.ops = &chips[rows[i].chip];
        plane_properties = (struct plane_properties){.zpos = 9};
        if (poulsback_display_psb_plane_init(&plane, rows[i].pipe) || got->zpos_calls != 1 ||
            got->zpos || got->rotation_calls != rows[i].turns)
            fail("a primary plane's properties");
        if (rows[i].turns && (got->rotation != DRM_MODE_ROTATE_0 ||
                              got->supported != (DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_180)))
            fail("Oak Trail's pipe A turns otherwise than 0 or 180 degrees");
        plane_property_error = -ENOMEM;
        if (poulsback_display_psb_plane_init(&plane, rows[i].pipe) != -ENOMEM)
            fail("a primary plane without its properties");
        plane_property_error = 0;
    }
    owner.ops = &chip_ops;
}

/* A pipe's primary and cursor plane, the cursor topmost; whichever of the calls is refused, none
 * is left. */
static void plane_creation_checks(void)
{
    struct drm_plane *primary = NULL, *cursor = NULL;
    unsigned int refused, calls = 6;
    for (refused = 1; refused <= calls; refused++) {
        plane_refusal = refused;
        if (psb_intel_planes_create(&owner.dev, 0, &primary, &cursor) != -ENOMEM || plane_refusal ||
            planes_live || primary || cursor)
            fail("a pipe's planes after a refusal");
    }
    kzalloc_fail = true;
    if (psb_intel_planes_create(&owner.dev, 0, &primary, &cursor) != -ENOMEM || planes_live)
        fail("a pipe's planes without memory");
    kzalloc_fail = false;
    plane_refusal = calls + 1;
    if (psb_intel_planes_create(&owner.dev, 0, &primary, &cursor) || plane_refusal != 1 ||
        planes_live != 2 || primary->type != DRM_PLANE_TYPE_PRIMARY ||
        cursor->type != DRM_PLANE_TYPE_CURSOR || plane_properties.zpos != 2)
        fail("a pipe's planes");
    plane_refusal = 0;
    psb_intel_plane_free(cursor);
    psb_intel_plane_free(primary);
    if (planes_live)
        fail("a freed plane is live");
    /* HW-TNC-016: Tunnel Creek's primary offers no XRGB1555, and all that the others do beside it. */
    static const struct psb_ops tnc_ops = {TNC_CHIP_DATA};
    const struct psb_ops *ops = owner.ops;
    for (int tnc = 0; tnc < 2; tnc++) {
        unsigned int rest = 0, x1555 = 0;
        owner.ops = tnc ? &tnc_ops : ops;
        if (psb_intel_planes_create(&owner.dev, 1, &primary, &cursor)) {
            fail("a pipe's planes");
            continue;
        }
        for (unsigned int i = 0; i < primary_format_count; i++) {
            x1555 += primary_formats[i] == DRM_FORMAT_XRGB1555;
            rest += primary_formats[i] == DRM_FORMAT_C8 ||
                    primary_formats[i] == DRM_FORMAT_RGB565 ||
                    primary_formats[i] == DRM_FORMAT_XRGB8888 ||
                    primary_formats[i] == DRM_FORMAT_ARGB8888;
        }
        if (x1555 != (tnc ? 0 : 1) || rest != 4 || primary_format_count != rest + x1555)
            fail("the primary plane's formats");
        psb_intel_plane_free(cursor);
        psb_intel_plane_free(primary);
    }
    owner.ops = ops;
}

/* HW-OVL-007: the unload clears G_DEBUG bit 11 only where this driver found it
 * clear and set it; a bit already set (an earlier module that kept it) stays. */
static void priority_checks(void)
{
    struct drm_device *dev = &owner.dev;
    puts("=== display priority unload");
    model_mrst = false;
    for (u32 found = 0; found <= PSB_G_DEBUG_DISPLAY_FIRST; found += PSB_G_DEBUG_DISPLAY_FIRST) {
        *slot(PSB_G_DEBUG) = 0x1000020f | found;
        owner.poulsback_display_priority_set = false;
        poulsback_display_psb_fifo(dev, NULL);
        poulsback_display_psb_fifo(dev, NULL);
        poulsback_display_psb_priority_fini(dev);
        if (*slot(PSB_G_DEBUG) != (0x1000020f | found))
            fail("unload left G_DEBUG other than the driver found it");
        if (owner.poulsback_display_priority_set)
            fail("unload kept the priority mark");
        poulsback_display_psb_priority_fini(dev);
    }
}

/* The panel connector's check (psb_intel_lvds_connector_atomic_check): a
 * changed scaling value makes a mode set of the pipe only on a scaled mode. */
static void lvds_connector_checks(void)
{
    static struct drm_property backlight = {.name = "backlight"};
    static struct drm_object_properties props = {2, {&psb_scaling, &backlight}, {1, 100}};
    static const struct {
        const char *label;
        int w, h;
        bool crtc, enable;
        unsigned int slot;
        u64 value;
        bool want;
    } cases[] = {
        {"same value, scaled", 640, 480, true, true, 0, DRM_MODE_SCALE_FULLSCREEN, false},
        {"full aspect, scaled", 640, 480, true, true, 0, DRM_MODE_SCALE_ASPECT, true},
        {"full aspect, native", 1280, 800, true, true, 0, DRM_MODE_SCALE_ASPECT, false},
        {"full aspect, disabled crtc", 640, 480, true, false, 0, DRM_MODE_SCALE_ASPECT, false},
        {"full aspect, no crtc", 640, 480, false, true, 0, DRM_MODE_SCALE_ASPECT, false},
        {"backlight, scaled", 640, 480, true, true, 1, 50, false},
        {"full aspect, the panel's width", 1280, 720, true, true, 0, DRM_MODE_SCALE_ASPECT, true},
        {"full aspect, no panel mode", 640, 480, true, true, 0, DRM_MODE_SCALE_ASPECT, false},
    };
    struct drm_object_properties *saved;
    unsigned int i;
    puts("=== lvds connector check");
    reset_device(&panels[0]);
    saved = lvds_connector.base.properties;
    lvds_connector.dev = &owner.dev;
    lvds_connector.base.properties = &props;
    owner.dev.mode_config.scaling_mode_property = &psb_scaling;
    owner.backlight_property = &backlight;
    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        struct drm_atomic_state s = {.dev = &owner.dev};
        struct gma_connector_state *gs;
        struct drm_crtc_state *cs;
        int ret;
        crtcs[1].base.state->enable = cases[i].enable;
        crtcs[1].base.state->mode = user_mode(cases[i].w, cases[i].h);
        add_connector(&s, 0);
        s.connectors[0].new_state->crtc = cases[i].crtc ? &crtcs[1].base : NULL;
        gs = to_gma_connector_state(s.connectors[0].new_state);
        __set_bit(cases[i].slot, gs->set);
        gs->values[cases[i].slot] = cases[i].value;
        /* The last case's panel mode is not known. */
        owner.mode_dev.panel_fixed_mode = i + 1 == ARRAY_SIZE(cases) ? NULL : &panel_mode;
        ret = psb_intel_lvds_connector_atomic_check(&lvds_connector, &s);
        cs = s.crtcs[1].ptr ? s.crtcs[1].new_state : NULL;
        printf("lvds connector check %s: %d, mode set %d\n", cases[i].label, ret,
               cs && cs->mode_changed);
        if (ret || (cs && cs->mode_changed) != cases[i].want)
            fail("LVDS connector check: a mode set not exactly for a scaled mode's change");
    }
    crtcs[1].base.state->enable = false;
    lvds_connector.base.properties = saved;
    owner.mode_dev.panel_fixed_mode = &panel_mode;
    owner.backlight_property = NULL;
}

/* The "scaling mode" lists exactly the modes the chip's panel has a path for: Full and Full aspect,
 * and Center on Oak Trail and Tunnel Creek. Every listed value is one that the set takes: KWin sets the core's None
 * when it is listed, and leaves the panel off when the commit is refused. */
static void scaling_property_checks(void)
{
    static const struct drm_prop_enum_list want[] = {{DRM_MODE_SCALE_FULLSCREEN, "Full"},
                                                     {DRM_MODE_SCALE_ASPECT, "Full aspect"},
                                                     {DRM_MODE_SCALE_CENTER, "Center"}};
    static const struct psb_ops chips[] = {{PSB_CHIP_DATA}, {OAKTRAIL_CHIP_DATA}, {TNC_CHIP_DATA}};
    puts("=== scaling mode property");
    for (int chip = 0; chip < 3; chip++) {
        const char *name = chip == 2 ? "tunnel creek" : chip ? "oak trail" : "poulsbo";
        const int count = chip ? 3 : 2;
        struct drm_object_properties props = {1, {&created_scaling}, {DRM_MODE_SCALE_FULLSCREEN}};
        struct gma_connector_state state = {0};
        reset_device(&panels[0]);
        model_mrst = chip;
        owner.ops = &chips[chip];
        created_enum = NULL;
        created_enum_count = 0;
        owner.dev.mode_config.scaling_mode_property = NULL;
        psb_create_scaling_property(&owner.dev);
        lvds_connector.dev = &owner.dev;
        lvds_connector.base.properties = &props;
        if (owner.dev.mode_config.scaling_mode_property != &created_scaling ||
            created_enum_count != count)
            fail("scaling mode property not the driver's own list");
        for (int i = 0; i < created_enum_count; i++) {
            printf("%s scaling mode %d %s\n", name, created_enum[i].type, created_enum[i].name);
            if (i < count && (created_enum[i].type != want[i].type ||
                              strcmp(created_enum[i].name, want[i].name)))
                fail("scaling mode list");
            if (psb_intel_lvds_atomic_set_property(&lvds_connector, &state.base, &created_scaling,
                                                   (u64)created_enum[i].type))
                fail("a listed scaling mode is refused");
        }
    }
    lvds_connector.base.properties = &psb_lvds_props;
    reset_device(&panels[0]);
}

/* Full aspect on Poulsbo's panel (psb_intel_lvds_keep_aspect): a mode narrower
 * than the panel's aspect gets centred horizontal timings (pillarbox), a wider
 * one centred vertical timings (letterbox), both with the LVDS border bit
 * and the auto-scaling PFIT word; the native mode keeps Full's registers; Full
 * again clears the border. */
static void aspect_checks(void)
{
    static const int sizes[][2] = {{640, 480}, {800, 600}, {1024, 600}, {1280, 720}};
    unsigned int p, i;
    for (p = 0; p < sizeof(panels) / sizeof(panels[0]); p++) {
        const struct panel *panel = &panels[p];
        struct buffer console, sized[4];
        struct drm_display_mode modes[4];
        char name[64];
        reset_device(panel);
        buffer_init(&console, &xrgb8888, 1280, 800, 0, false);
        for (i = 0; i < 4; i++) {
            modes[i] = user_mode(sizes[i][0], sizes[i][1]);
            buffer_init(&sized[i], &xrgb8888, (u32)sizes[i][0], (u32)sizes[i][1],
                        0x01000000U * (i + 1), false);
        }
        scenario(panel, "full aspect: cold native");
        set_config(1, &console, &panel_mode, 0, 0);
        psb_lvds_props.values[0] = DRM_MODE_SCALE_ASPECT;
        for (i = 0; i < 4; i++) {
            /* Letterbox: the picture's height at the panel's width, centred;
             * the vertical blank and sync keep their widths, the total stays. */
            int height = sizes[i][1] * panel_mode.hdisplay / sizes[i][0];
            int border = (panel_mode.vdisplay - height + 1) / 2;
            int blank = panel_mode.vtotal - panel_mode.vdisplay;
            int sync = panel_mode.vsync_end - panel_mode.vsync_start;
            int vbs = height + border, vss = vbs + (blank - sync + 1) / 2;
            snprintf(name, sizeof(name), "full aspect: warm %dx%d", sizes[i][0], sizes[i][1]);
            scenario(panel, name);
            set_config(1, &sized[i], &modes[i], 0, 0);
            if (*slot(PFIT_CONTROL) != 0x80000660U || !(*slot(LVDS) & LVDS_BORDER_EN))
                fail("full aspect without the auto-scaling fitter or the border");
            if (*slot(PIPEBSRC) != ((u32)(sizes[i][0] - 1) << 16 | (u32)(sizes[i][1] - 1)))
                fail("full aspect: the pipe source is not the mode");
            if (i < 2 && (*slot(VTOTAL_B) !=
                          ((u32)(panel_mode.vtotal - 1) << 16 | (u32)(panel_mode.vdisplay - 1))))
                fail("full aspect pillarbox moved the vertical timings");
            if (i >= 2 &&
                (*slot(VTOTAL_B) != ((u32)(panel_mode.vtotal - 1) << 16 | (u32)(height - 1)) ||
                 *slot(VBLANK_B) != ((u32)(vbs + blank - 1) << 16 | (u32)(vbs - 1)) ||
                 *slot(VSYNC_B) != ((u32)(vss + sync - 1) << 16 | (u32)(vss - 1)) ||
                 *slot(HTOTAL_B) !=
                     ((u32)(panel_mode.htotal - 1) << 16 | (u32)(panel_mode.hdisplay - 1))))
                fail("full aspect letterbox: not the centred vertical timings");
        }
        /* The expected words for 1280x720: Dell and LOOX. */
        if (*slot(VTOTAL_B) != (p ? 0x032902cfU : 0x033602cfU) ||
            *slot(VBLANK_B) != (p ? 0x030102f7U : 0x030e02f7U) ||
            *slot(VSYNC_B) != (p ? 0x02ff02f9U : 0x03060300U))
            fail("full aspect 1280x720: not the predicted VTOTAL/VBLANK/VSYNC words");
        /* One pixel under the panel's width leaves no room for the even left
         * border: Full; two pixels under centres inside the total. */
        for (i = 1; i <= 2; i++) {
            struct drm_display_mode req =
                user_mode(panel_mode.hdisplay - (int)i, panel_mode.vdisplay);
            struct drm_display_mode adj = panel_mode;
            psb_intel_lvds_keep_aspect(&req, &adj);
            printf("full aspect %dx%d: active %d blank %d-%d total %d\n", req.hdisplay,
                   req.vdisplay, adj.crtc_hdisplay, adj.crtc_hblank_start, adj.crtc_hblank_end,
                   adj.crtc_htotal);
            if (adj.crtc_hblank_end > adj.crtc_htotal ||
                (i == 1 && adj.crtc_hdisplay != panel_mode.crtc_hdisplay))
                fail("full aspect border past the total");
        }
        /* One line under the panel's height keeps Full; two lines under centre
         * inside the total. */
        for (i = 1; i <= 2; i++) {
            struct drm_display_mode req =
                user_mode(panel_mode.hdisplay, panel_mode.vdisplay - (int)i);
            struct drm_display_mode adj = panel_mode;
            psb_intel_lvds_keep_aspect(&req, &adj);
            printf("full aspect %dx%d: active %d blank %d-%d total %d\n", req.hdisplay,
                   req.vdisplay, adj.crtc_vdisplay, adj.crtc_vblank_start, adj.crtc_vblank_end,
                   adj.crtc_vtotal);
            if (adj.crtc_vblank_end > adj.crtc_vtotal ||
                (i == 1 && adj.crtc_vdisplay != panel_mode.crtc_vdisplay) ||
                (i == 2 && adj.crtc_vdisplay == panel_mode.crtc_vdisplay))
                fail("full aspect letterbox guard");
        }
        scenario(panel, "full aspect: warm native");
        set_config(1, &console, &panel_mode, 0, 0);
        scenario(panel, "full aspect: back to Full, warm 640x480");
        psb_lvds_props.values[0] = DRM_MODE_SCALE_FULLSCREEN;
        set_config(1, &sized[0], &modes[0], 0, 0);
        if (*slot(LVDS) & LVDS_BORDER_EN)
            fail("Full kept the border");
    }
}

/* HW-TNC-009: the divisors of Tunnel Creek's pipe B. 1080p60 gets the ones the
 * firmware runs it with; a clock over the PLL range is refused. */
static void tnc_sdvo_divisors(void)
{
    static const struct {
        int clock, m, n, p1;
    } known[] = {
        {148500, 93, 6, 1},
    };
    /* 1280x1024 at 75 Hz (135000), 1280x720 at 50 and 1366x768 among them. */
    static const int modes[] = {25175,  40000,  65000,  67500,  69300,  74250, 85500,
                                108000, 133800, 135000, 138600, 148500, 154000};
    static const struct {
        int pipe, clock;
        bool tnc, taken;
    } rows[] = {{1, 135000, true, true},  {1, 200000, true, true}, {1, 200001, true, false},
                {1, 300000, true, false}, {0, 300000, true, true}, {1, 300000, false, true}};
    unsigned int i;
    struct gma_clock_t clock;

    mrst_sdvo_search = true;
    for (i = 0; i < ARRAY_SIZE(known); i++)
        if (!tnc_sdvo_find_pll(NULL, known[i].clock, &clock) || clock.m != known[i].m ||
            clock.n != known[i].n || clock.p1 != known[i].p1)
            fail("tnc_sdvo_find_pll: the firmware's divisors");
    for (i = 0; i < ARRAY_SIZE(modes); i++)
        if (!tnc_sdvo_find_pll(NULL, modes[i], &clock))
            fail("tnc_sdvo_find_pll: a common mode");
    if (tnc_sdvo_find_pll(NULL, 300000, &clock))
        fail("tnc_sdvo_find_pll: over the PLL's range");
    /* The CRTCs' mode_valid, which the other chips share: pipe B of 4108 alone refuses clocks. */
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        struct gma_crtc crtc = {.base.dev = &owner.dev, .pipe = rows[i].pipe};
        const struct drm_display_mode mode = {.clock = rows[i].clock};

        model_tnc = rows[i].tnc;
        if ((oaktrail_helper_funcs.mode_valid(&crtc.base, &mode) == MODE_OK) != rows[i].taken)
            fail("tnc_crtc_mode_valid: pipe B's clocks");
    }
    model_tnc = false;
    mrst_sdvo_search = false;
}

/* HW-TNC-009: a mode set writes Tunnel Creek's port word once: pipe B, stall and border, nothing kept
 * of the word before, and nothing to the graphics function. */
static void tnc_sdvo_port(void)
{
    struct psb_intel_sdvo port = {0};
    struct drm_display_mode mode;
    struct capture c;

    reset_device(&panels[0]);
    sdvo_mode(&mode, 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0);
    sdvo_drive(&port, SDVO_OUTPUT_TMDS0, 1);
    *slot(SDVOB) = 0xffffffffU;
    model_tnc = true;
    tnc_port_writes = 0;
    capture_begin(&c);
    psb_intel_sdvo_mode_set(&port.base.base, &mode, &mode);
    free(capture_end(&c));
    model_tnc = false;
    if (tnc_port_writes != 1 || tnc_port != 0x60000080U)
        fail("tnc_sdvo_port: the port's word on the second function");
    if (*slot(SDVOB) != 0xffffffffU)
        fail("tnc_sdvo_port: the graphics function's port written");
    if (sdvo_rate != SDVO_CLOCK_RATE_MULT_2X)
        fail("tnc_sdvo_port: the link's clock rate");
}

/* HW-TNC-015: a mode set wakes Tunnel Creek's receiver before it tells it anything, and only one
 * that sleeps; another chip's receiver is not even asked. */
static void tnc_sdvo_wake(void)
{
    static const char wake[] = "sdvo cmd 0x7d 01\nsdvo cmd 0x2c 01\n";
    static const struct {
        u8 power;
        bool tunnel_creek, stuck, sent;
    } cases[] = {{0x88, true, false, true},  {0x18, true, false, true},
                 {0x81, true, false, true},  {0x88, true, true, true},
                 {0x11, true, false, false}, {0x88, false, false, false}};
    struct drm_display_mode mode;

    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct psb_intel_sdvo port = {0};
        unsigned int warned = drm_warnings;
        const char *sent, *map;
        struct capture c;
        char *text;

        reset_device(&panels[0]);
        sdvo_mode(&mode, 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0);
        sdvo_drive(&port, SDVO_OUTPUT_TMDS0, 1);
        model_tnc = cases[i].tunnel_creek;
        sdvo_power = cases[i].power;
        sdvo_power_stuck = cases[i].stuck;
        capture_begin(&c);
        psb_intel_sdvo_mode_set(&port.base.base, &mode, &mode);
        text = capture_end(&c);
        model_tnc = sdvo_power_stuck = false;
        sent = strstr(text, wake);
        map = strstr(text, "sdvo cmd 0x07");
        if (!map || !!sent != cases[i].sent || (sent && sent > map))
            fail("tnc_sdvo_wake: when the receiver is told to wake");
        if (!!strstr(text, "sdvo cmd 0x2b") != cases[i].tunnel_creek)
            fail("tnc_sdvo_wake: who is asked for its power");
        if (sdvo_power != (cases[i].stuck || !cases[i].tunnel_creek ? cases[i].power : 0x11))
            fail("tnc_sdvo_wake: the receiver's power after it");
        if (drm_warnings - warned != cases[i].stuck)
            fail("tnc_sdvo_wake: the warning");
        free(text);
    }
    sdvo_power = 0x11;
}

/* --- Cedarview ------------------------------------------------------------ */

/* Its writes come from Linux's gma500; no hardware has confirmed the sequence.
 * What is checked beside the log: the PLL words make the mode's clock from the
 * reference, a start that fails once is repeated, and one that fails twice
 * leaves the pipe and its output off until the next mode set. */
static bool cdv_clock_near(unsigned int pipe, int refclk, int target)
{
    static const int p2[] = {[SB_P2_10] = 10, [SB_P2_5] = 5, [SB_P2_14] = 14, [SB_P2_7] = 7};
    u32 m = sideband[SB_M(pipe) / 4], n = sideband[SB_N_VCO(pipe) / 4],
        p = sideband[SB_P(pipe) / 4];
    long long dot = (long long)refclk * (GET_FIELD(m, SB_M_DIVIDER) + 2) /
                    GET_FIELD(n, SB_N_DIVIDER) / GET_FIELD(p, SB_P1_DIVIDER) /
                    p2[GET_FIELD(p, SB_P2_DIVIDER)];
    printf("pipe %u clock %lld for %d\n", pipe, dot, target);
    return dot > target - target / 50 && dot < target + target / 50;
}

static bool cdv_off(unsigned int pipe)
{
    return !((*slot(cdv_regmap[pipe].conf)) & PIPEACONF_ENABLE) &&
           !((*slot(cdv_regmap[pipe].dpll)) & DPLL_VCO_ENABLE) && !crtcs[pipe].active;
}

static void cdv_reset(const struct drm_encoder_helper_funcs *output, struct cdv_hdmi *hdmi)
{
    static const struct psb_ops cdv_ops = {
        .lvds_mask = 1 << 1, .hdmi_mask = 1 << 0, .update_wm = cdv_update_wm, CDV_CHIP_DATA};
    unsigned int p;
    reset_device(&panels[0]);
    memset(sideband, 0, sizeof(sideband));
    owner.ops = &cdv_ops;
    owner.regmap = cdv_regmap;
    owner.dplla_96mhz = !hdmi;
    owner.lvds_use_ssc = true;
    owner.lvds_ssc_freq = 100;
    vga_encoder.base.helper_private = output;
    vga_encoder.ddi_select = hdmi ? DDI1_SELECT : 0;
    vga_encoder.dev_priv = hdmi;
    for (p = 0; p < 2; p++) {
        crtcs[p].clock_funcs = &cdv_clock_funcs;
        crtcs[p].base.helper_private = &cdv_intel_helper_funcs;
        crtcs[p].cursor_addr = cursor_memory.offset;
    }
}

/* 1366x768 as a firmware sets it, then a pipe that is off, broken words and a clock out of range. */
static void lit_panel(void)
{
    static const struct {
        u32 conf, htotal, hsync, vtotal, vsync;
        int clock;
    } lit[] = {
        {PIPEACONF_ENABLE, 1499U << 16 | 1365, 1435U << 16 | 1403, 799U << 16 | 767,
         775U << 16 | 770, 72000},
        {0, 1499U << 16 | 1365, 1435U << 16 | 1403, 799U << 16 | 767, 775U << 16 | 770, 0},
        {PIPEACONF_ENABLE, 0, 0, 0, 0, 0},
        {PIPEACONF_ENABLE, 1499U << 16 | 1365, 1300U << 16 | 1200, 799U << 16 | 767,
         775U << 16 | 770, 0},
        {PIPEACONF_ENABLE, 2199U << 16 | 1919, 2051U << 16 | 2007, 1124U << 16 | 1079,
         1088U << 16 | 1083, 0},
    };
    for (size_t i = 0; i < sizeof(lit) / sizeof(lit[0]); i++) {
        struct drm_display_mode *mode;
        *slot(PIPEBCONF) = lit[i].conf;
        *slot(HTOTAL_B) = lit[i].htotal, *slot(HSYNC_B) = lit[i].hsync;
        *slot(VTOTAL_B) = lit[i].vtotal, *slot(VSYNC_B) = lit[i].vsync;
        mode = cdv_lit_panel_mode(&owner.dev, &crtcs[1].base);
        if (!mode != !lit[i].clock ||
            (mode &&
             (mode->clock != lit[i].clock || mode->hdisplay != 1366 || mode->htotal != 1500 ||
              mode->hsync_start != 1404 || mode->hsync_end != 1436 || mode->vdisplay != 768 ||
              mode->vtotal != 800 || mode->vsync_start != 771 || mode->vsync_end != 776)))
            fail("cedarview: the firmware's panel mode was read wrong");
        if (mode)
            drm_mode_destroy(&owner.dev, mode);
    }
}

/* PGETBL_CTL reads back without its enable bit. The first owner on the panel's pipe takes the
 * plane as FB's mode set left it with the driver's own table, and with no other one. */
static void owner_table(struct drm_framebuffer *fb)
{
    const u32 table = owner.gtt.gtt_phys_start;
    const struct {
        u32 live;
        int ret;
    } rows[] = {{table, 0},
                {table | _PSB_PGETBL_ENABLED, 0},
                {table - 0x40000, -ESTALE},
                {0, -ESTALE},
                {U32_MAX, -ESTALE}};
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        struct poulsback_display_owner o = {
            .crtc = &crtcs[1].base, .pipe = 1, .legacy = fb, .mode = crtcs[1].base.mode};
        if (poulsback_display_window_init(&o.window, &owner.dev, MODEL_EPOCH)) {
            fail("cedarview: no window for the owner's test");
            return;
        }
        *slot(PSB_PGETBL_CTL) = rows[i].live;
        if (psb_owner_words(&o, false) != rows[i].ret)
            fail("cedarview: the display page table's root was judged wrong");
        poulsback_display_window_fini(&o.window);
    }
    *slot(PSB_PGETBL_CTL) = table;
}

/* The scaling modes on a tablet's panel: the fitter, the pipe's source, the timings and the border
 * bit. Center leaves the fitter off and shrinks the timings, but keeps a side one pixel or line
 * short of the panel's and scales then; the others keep the panel's. The driver only sets the border
 * bit, so each row starts without it. */
static void cedarview_scaling(void)
{
    static const struct drm_display_mode tablet = {.clock = 69300,
                                                   .hdisplay = 1280,
                                                   .hsync_start = 1328,
                                                   .hsync_end = 1360,
                                                   .htotal = 1408,
                                                   .vdisplay = 800,
                                                   .vsync_start = 804,
                                                   .vsync_end = 811,
                                                   .vtotal = 822};
    static const struct {
        int w, h, form;
        u32 pfit, htotal, hblank, hsync, vtotal, vblank, vsync;
    } rows[] = {
        {1024, 768, DRM_MODE_SCALE_CENTER, 0x20000000, 0x057f03ff, 0x04ff047f, 0x04cf04af,
         0x033502ff, 0x0325030f, 0x031e0317},
        {1280, 720, DRM_MODE_SCALE_CENTER, 0x20000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x033502cf, 0x030d02f7, 0x030602ff},
        {640, 480, DRM_MODE_SCALE_CENTER, 0x20000000, 0x057f027f, 0x043f03bf, 0x040f03ef,
         0x033501df, 0x0295027f, 0x028e0287},
        {1279, 800, DRM_MODE_SCALE_CENTER, 0xa0000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
        {1280, 799, DRM_MODE_SCALE_CENTER, 0xa0000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
        {1279, 700, DRM_MODE_SCALE_CENTER, 0xa0000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x033502bb, 0x030302ed, 0x02fc02f5},
        {1024, 768, DRM_MODE_SCALE_ASPECT, 0xa8000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
        {1280, 720, DRM_MODE_SCALE_ASPECT, 0xac000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
        {640, 400, DRM_MODE_SCALE_ASPECT, 0xa0000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
        {640, 480, DRM_MODE_SCALE_FULLSCREEN, 0xa0000000, 0x057f04ff, 0x057f04ff, 0x054f052f,
         0x0335031f, 0x0335031f, 0x032a0323},
    };
    struct drm_property *scaling = owner.dev.mode_config.scaling_mode_property;
    struct buffer pictures[ARRAY_SIZE(rows)];

    panel_mode = tablet;
    drm_mode_set_crtcinfo(&panel_mode, 0);
    created_enum_count = 0;
    psb_create_scaling_property(&owner.dev);
    if (created_enum_count != 3 || created_enum[2].type != DRM_MODE_SCALE_CENTER)
        fail("cedarview: the panel does not list Center");
    owner.dev.mode_config.scaling_mode_property = scaling;
    for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
        struct drm_display_mode mode = user_mode(rows[i].w, rows[i].h);
        const bool border = (u16)rows[i].hblank != (u16)rows[i].htotal ||
                            (u16)rows[i].vblank != (u16)rows[i].vtotal;
        *slot(LVDS) &= ~LVDS_BORDER_EN;
        psb_lvds_props.values[0] = (u64)rows[i].form;
        buffer_init(&pictures[i], &xrgb8888, (u32)rows[i].w, (u32)rows[i].h, 0x01000000U, false);
        if (set_config(1, &pictures[i], &mode, 0, 0) || *slot(PFIT_CONTROL) != rows[i].pfit ||
            *slot(PIPEBSRC) != ((u32)(rows[i].w - 1) << 16 | (u32)(rows[i].h - 1)))
            fail("cedarview: a scaling mode's fitter word or source");
        if (*slot(HTOTAL_B) != rows[i].htotal || *slot(HBLANK_B) != rows[i].hblank ||
            *slot(HSYNC_B) != rows[i].hsync || *slot(VTOTAL_B) != rows[i].vtotal ||
            *slot(VBLANK_B) != rows[i].vblank || *slot(VSYNC_B) != rows[i].vsync)
            fail("cedarview: a scaling mode's timings");
        if (!!(*slot(LVDS) & LVDS_BORDER_EN) != border)
            fail("cedarview: the border bit without a border, or a border without it");
    }
    psb_lvds_props.values[0] = DRM_MODE_SCALE_FULLSCREEN;
}

static void cedarview_checks(void)
{
    static const struct drm_encoder_helper_funcs crt = {
        .dpms = cdv_intel_crt_dpms,
        .prepare = gma_encoder_prepare,
        .commit = gma_encoder_commit,
        .mode_set = cdv_intel_crt_mode_set,
    };
    static const struct drm_encoder_helper_funcs port = {
        .dpms = cdv_hdmi_dpms,
        .prepare = gma_encoder_prepare,
        .commit = gma_encoder_commit,
        .mode_set = cdv_hdmi_mode_set,
    };
    struct cdv_hdmi hdmi = {.reg = SDVOC, .sink = true, .audio = true};
    struct drm_display_mode small = user_mode(800, 600);
    struct buffer front, scaled, second;
    struct capture silent;

    model_cdv = true;
    buffer_init(&front, &xrgb8888, 1280, 800, 0x00800000U, false);
    buffer_init(&scaled, &xrgb8888, 800, 600, 0x01000000U, false);
    buffer_init(&second, &xrgb8888, 1280, 800, 0x01800000U, false);

    puts("=== the firmware's self-refresh and console plane off");
    cdv_reset(&crt, NULL);
    *slot(FW_BLC_SELF) = FW_BLC_SELF_EN;
    *slot(0x30000) = 0x1000; /* OVADD: any write would load the overlay's registers */
    cdv_firmware_off(&owner.dev);
    if (*slot(FW_BLC_SELF) || *slot(VGACNTRL) != VGA_DISP_DISABLE)
        fail("cedarview: the firmware's self-refresh or console plane stayed on");
    if (*slot(0x30000) != 0x1000)
        fail("cedarview: the overlay's address was written");

    puts("=== the panel's pipe and PLL as the firmware left them");
    cdv_reset(&crt, NULL);
    cdv_lit_panel_report(&owner.dev);

    puts("=== the panel's mode as the firmware left it");
    cdv_reset(&crt, NULL);
    lit_panel();
    /* A 24-bit panel is not dithered; the 18-bit one below is, by the port and not by the fitter. */
    cdv_reset(&crt, NULL);
    *slot(LVDS) = LVDS_A3_POWER_UP;
    capture_begin(&silent);
    if (set_config(1, &front, &panel_mode, 0, 0) || *slot(PIPEBCONF) & PIPE_6BPC ||
        *slot(LVDS) & MRST_PANEL_8TO6_DITHER_ENABLE)
        fail("cedarview: a 24-bit panel's depth");
    free(capture_end(&silent));
    puts("=== the panel on pipe B, native, then scaled");
    cdv_reset(&crt, NULL);
    owner.lvds_dither = true;
    if (set_config(1, &front, &panel_mode, 0, 0) || !(*slot(PIPEBCONF) & PIPEACONF_PIPE_STATE) ||
        !cdv_clock_near(1, 100000, panel_mode.clock) || *slot(DSPBSURF) != front.object.offset ||
        !(*slot(DSPBCNTR) & DISPLAY_PLANE_ENABLE) || !(*slot(PP_CONTROL) & POWER_TARGET_ON) ||
        !(*slot(PIPEBCONF) & PIPE_6BPC) || !(*slot(LVDS) & MRST_PANEL_8TO6_DITHER_ENABLE))
        fail("cedarview: the panel's mode set did not show its framebuffer");
    capture_begin(&silent);
    owner_table(&front.fb);
    free(capture_end(&silent));
    if (set_config(1, &scaled, &small, 0, 0) ||
        *slot(PFIT_CONTROL) != (PFIT_ENABLE | 1U << PFIT_PIPE_SHIFT) ||
        *slot(PIPEBSRC) != (799U << 16 | 599U))
        fail("cedarview: the panel's fitter does not scale on pipe B");
    puts("=== the panel's DPMS off and on: a mode set");
    connector_dpms(DRM_MODE_DPMS_OFF);
    if (!cdv_off(1) || *slot(PP_CONTROL) & POWER_TARGET_ON)
        fail("cedarview: DPMS off left the panel's pipe on");
    connector_dpms(DRM_MODE_DPMS_ON);
    if (cdv_off(1) || !(*slot(PP_CONTROL) & POWER_TARGET_ON))
        fail("cedarview: DPMS on did not light the panel");
    puts("=== VGA on pipe A beside it");
    if (set_config_vga(&front) || !cdv_clock_near(0, 96000, panel_mode.clock) ||
        !(*slot(ADPA) & ADPA_DAC_ENABLE) || *slot(DSPFW3) != 0x24000000U ||
        *slot(PFIT_CONTROL) != (PFIT_ENABLE | 1U << PFIT_PIPE_SHIFT))
        fail("cedarview: VGA beside the panel");
    puts("=== the panel off, VGA stays");
    if (set_config(1, NULL, NULL, 0, 0) || !cdv_off(1) || cdv_off(0) ||
        *slot(DSPFW3) != 0x36000000U)
        fail("cedarview: the panel's disable");

    puts("=== HDMI on pipe A from the second port, 27 MHz reference");
    cdv_reset(&port, &hdmi);
    if (set_config_vga(&front) || !cdv_clock_near(0, 27000, panel_mode.clock) ||
        !(*slot(SDVOC) & HDMIB_PORT_EN) ||
        sideband[PSB_LANE2 / 4] != (LANE_PLL_ENABLE | LANE_PLL_PIPE(0)) ||
        sideband[PSB_LANE0 / 4] || sideband[SB_ALT_REF(0) / 4] != 0x10100300U ||
        sideband[SB_REF_AMP(0) / 4] != 0x1ffb0010U || sideband[SB_ALT_REF(1) / 4])
        fail("cedarview: HDMI on the second port");

    puts("=== a clock above the panel's PLL");
    cdv_reset(&crt, NULL);
    panel_mode.clock = 400000;
    if (set_config(1, &front, &panel_mode, 0, 0) != -EINVAL || crtcs[1].programmed)
        fail("cedarview: a mode that the PLL cannot make was not refused");

    puts("=== one lost lock and one lost pipe start: tried again");
    cdv_reset(&crt, NULL);
    model_no_lock = 1;
    if (set_config(1, &front, &panel_mode, 0, 0) || cdv_off(1) || crtcs[1].mode_failed)
        fail("cedarview: a lost lock was not tried again");
    model_no_start = 1;
    if (set_config_vga(&second) || cdv_off(0) || crtcs[0].mode_failed)
        fail("cedarview: a lost pipe start was not tried again");
    puts("=== a lock but no state bit twice: the pipe and the panel are on");
    cdv_reset(&crt, NULL);
    model_no_start = 2;
    if (set_config(1, &front, &panel_mode, 0, 0) || crtcs[1].mode_failed || model_no_start ||
        !(*slot(PIPEBCONF) & PIPEACONF_ENABLE) || !(*slot(DPLL_B) & DPLL_VCO_ENABLE) ||
        *slot(DSPARB) != 0x3f3eU || !(*slot(PP_CONTROL) & POWER_TARGET_ON))
        fail("cedarview: a pipe with a locked clock was turned off");
    puts("=== no lock twice: the pipe and the panel stay off");
    cdv_reset(&crt, NULL);
    model_no_lock = 2;
    set_config(1, &front, &panel_mode, 0, 0);
    if (!crtcs[1].mode_failed || !cdv_off(1) || *slot(PP_CONTROL) & POWER_TARGET_ON)
        fail("cedarview: a pipe without a clock was turned on");
    puts("=== and the next DPMS on is a mode set");
    connector_dpms(DRM_MODE_DPMS_OFF);
    connector_dpms(DRM_MODE_DPMS_ON);
    if (crtcs[1].mode_failed || cdv_off(1) || !(*slot(PP_CONTROL) & POWER_TARGET_ON))
        fail("cedarview: DPMS on after a failed mode set did not light the panel");
    puts("=== VGA without a lock beside the panel: the panel keeps its watermarks");
    model_no_lock = 2;
    set_config_vga(&second);
    if (!crtcs[0].mode_failed || !cdv_off(0) || cdv_off(1) || *slot(DSPFW3) != 0x36000000U ||
        *slot(0x70070) != 0x08030202U || *slot(0x70074) != 0x00040330U)
        fail("cedarview: a failed mode set took the other pipe's watermarks");
    puts("=== the FIFO words in debugfs");
    psb_display_show_fifo(&(struct seq_file){&owner.dev}, &owner.dev);

    cdv_reset(&crt, NULL);
    capture_begin(&silent);
    cedarview_scaling();
    free(capture_end(&silent));
}

int main(int argc, char **argv)
{
    tnc_sdvo_divisors();
    unsigned int i;
    if (argc == 2 && !strcmp(argv[1], "cedarview")) {
        puts("=== UNVERIFIED ON HARDWARE: what the code writes, after Linux's gma500");
        cedarview_checks();
        if (failures)
            fprintf(stderr, "%u failures\n", failures);
        return failures != 0;
    }
    for (i = 0; i < sizeof(panels) / sizeof(panels[0]); i++)
        run_panel(&panels[i]);
    for (i = 0; i < sizeof(panels) / sizeof(panels[0]); i++)
        run_typed(&panels[i]);
    atomic_checks();
    {
        /* The primary refuses the overlay's typed XRGB8888 over a CPU_WC BO at
         * its atomic_check (TEST_ONLY too), turned or not; a SCANOUT one passes. */
        struct buffer rgb;
        struct drm_plane_state ps = {.rotation = DRM_MODE_ROTATE_0};
        buffer_init(&rgb, &xrgb8888, 640, 480, 0, true);
        ps.fb = &rgb.fb;
        if (poulsback_display_psb_plane_check(&ps))
            fail("primary refused a SCANOUT typed framebuffer");
        rgb.fb.overlay_only = true;
        if (poulsback_display_psb_plane_check(&ps) != -EINVAL)
            fail("primary took the overlay's CPU_WC XRGB8888 framebuffer");
        ps.rotation = DRM_MODE_ROTATE_180;
        if (poulsback_display_psb_plane_check(&ps) != -EINVAL)
            fail("turned primary took the overlay's CPU_WC XRGB8888 framebuffer");
    }
    puts("=== legacy flip pin regression begin");
    {
        struct buffer first, next;
        struct drm_atomic_state flip;
        struct drm_plane_state *old_plane;
        struct drm_crtc_state *old_crtc;
        int u, refs;
        reset_device(&panels[0]);
        buffer_init(&first, &xrgb8888, 1280, 800, 0x20000, false);
        buffer_init(&next, &xrgb8888, 1280, 800, 0x40000, false);
        if (set_config(1, &first, &panel_mode, 0, 0))
            fail("legacy flip setup failed");
        old_plane = planes[1].state;
        old_crtc = crtcs[1].base.state;
        u = unpin_calls;
        refs = power_refs;
        pin_calls = 0;
        memcpy(reg_before, reg_model, sizeof(reg_model));
        pin_error = -ENOMEM;
        if (page_flip(&flip, 1, &next) != -ENOMEM)
            fail("legacy flip pin error was not returned");
        pin_error = 0;
        if (old_plane != planes[1].state || old_crtc != crtcs[1].base.state ||
            memcmp(reg_before, reg_model, sizeof(reg_model)) || unpin_calls != u ||
            power_refs != refs)
            fail("legacy flip pin error changed ownership or state");
        pin_calls = 0;
        fail_pin_after = 1;
        defer_work = true;
        if (page_flip(&flip, 1, &next))
            fail("legacy prepared flip refused");
        defer_work = false;
        if (pin_calls != 1 || unpin_calls != u || *slot(DSPBBASE) != 0x40000 || power_refs != refs)
            fail("legacy flip failed to transfer one pin while retaining old pin");
        fail_pin_after = 0;
        pipe_vblank(1);
        flip_put(&flip, 1);
        if (unpin_calls != u + 1 || power_refs != refs)
            fail("legacy flip did not retire old pin at vblank");
    }
    {
        struct buffer first, next;
        struct drm_atomic_state flip;
        const u32 first_page = 0x100000U / PAGE_SIZE;
        const u32 next_page = 0x110000U / PAGE_SIZE;
        const u32 scratch = (u32)(scratch_page_model.pfn << PAGE_SHIFT) | 9;
        reset_device(&panels[0]);
        buffer_init(&first, &xrgb8888, 1280, 800, 0x100000, false);
        buffer_init(&next, &xrgb8888, 1280, 800, 0x110000, false);
        if (set_config(1, &first, &panel_mode, 0, 0))
            fail("real GTT flip setup failed");
        first.object.base.size = next.object.base.size = 2 * PAGE_SIZE;
        first.object.resource.start = MODEL_APERTURE_BASE + 0x100000U;
        first.object.resource.end = first.object.resource.start + 2 * PAGE_SIZE - 1;
        next.object.resource.start = MODEL_APERTURE_BASE + 0x110000U;
        next.object.resource.end = next.object.resource.start + 2 * PAGE_SIZE - 1;
        first.object.in_gart = 1;
        first.object.pages = gem_page_list;
        first.object.poulsback_pages_module_ref = true;
        owner.poulsback_display_users++;
        owner.poulsback_display_bindings++; /* the published binding's user */
        gem_pages_result = gem_page_list;
        gtt_table[first_page] = ((u32)gem_page_model[0].pfn << PAGE_SHIFT) | 9;
        gtt_table[first_page + 1] = ((u32)gem_page_model[1].pfn << PAGE_SHIFT) | 9;
        gtt_table[next_page] = gtt_table[next_page + 1] = scratch;
        use_real_gem = true;
        entered = 1;
        {
            struct drm_plane_state *before = planes[1].state;
            unsigned int users = owner.poulsback_display_users;
            int refs = power_refs;
            power_off = true;
            if (page_flip(&flip, 1, &next) != -EIO)
                fail("legacy flip power failure was not returned");
            power_off = false;
            if (planes[1].state != before || first.object.in_gart != 1 || next.object.in_gart ||
                gtt_table[first_page] == scratch || gtt_table[next_page] != scratch ||
                users != owner.poulsback_display_users || refs != power_refs)
                fail("legacy flip power failure did not roll back GTT and ownership");
        }
        {
            /* A first typed owner without display power: -EBUSY (never -EAGAIN, which
             * drmIoctl repeats at once), nothing taken. */
            struct poulsback_display_owner *o = NULL;
            unsigned int users = owner.poulsback_display_users;
            int refs = power_refs;
            power_off = true;
            if (psb_owner_create(&crtcs[0].base, NULL, false, &o) != -EBUSY || o ||
                users != owner.poulsback_display_users || refs != power_refs)
                fail("owner without display power was not refused with -EBUSY and nothing taken");
            power_off = false;
        }
        {
            struct drm_plane_state *before = planes[1].state;
            unsigned int users = owner.poulsback_display_users;
            int refs = power_refs;
            vblank_fail_at = 2;
            if (page_flip(&flip, 1, &next) != -EINVAL)
                fail("second vblank reference failure was not returned");
            vblank_fail_at = 0;
            if (planes[1].state != before || first.object.in_gart != 1 || next.object.in_gart ||
                gtt_table[first_page] == scratch || gtt_table[next_page] != scratch ||
                users != owner.poulsback_display_users || refs != power_refs || vblanks[1].refs)
                fail("failed second vblank reference did not roll back GTT and ownership");
        }
        if (page_flip(&flip, 1, &next) || first.object.in_gart != 1 || next.object.in_gart != 1 ||
            gtt_table[first_page] == scratch || gtt_table[next_page] == scratch)
            fail("first flip did not retain both real GTT mappings");
        pipe_vblank(1);
        flip_put(&flip, 1);
        if (first.object.in_gart || gtt_table[first_page] != scratch || next.object.in_gart != 1 ||
            gtt_table[next_page] == scratch)
            fail("first vblank did not retire exactly the old GTT mapping");
        if (page_flip(&flip, 1, &first) || first.object.in_gart != 1 || next.object.in_gart != 1 ||
            gtt_table[first_page] == scratch || gtt_table[next_page] == scratch)
            fail("second flip did not retain both real GTT mappings");
        pipe_vblank(1);
        flip_put(&flip, 1);
        if (next.object.in_gart || gtt_table[next_page] != scratch || first.object.in_gart != 1 ||
            gtt_table[first_page] == scratch)
            fail("second vblank did not retire exactly the old GTT mapping");
        if (remove_fb(1, &first) || first.object.in_gart || gtt_table[first_page] != scratch)
            fail("legacy cleanup did not release the final GTT mapping");
        if (owner.poulsback_display_bindings)
            fail("a removed GTT binding stayed counted");
        use_real_gem = false;
        entered = 0;
    }
    puts("=== legacy flip pin regression end");
    /* One nonblocking commit flipping both pipes (VGA on A, the panel on B):
     * each pipe's replaced framebuffer goes at its own vblank, and the
     * commit's cleanup only after the second. */
    puts("=== two-pipe flip release begin");
    {
        struct buffer a0, a1, b0, b1;
        struct drm_atomic_state flip = {.dev = &owner.dev};
        unsigned int p, done;
        int u, ret;
        reset_device(&panels[0]);
        buffer_init(&b0, &xrgb8888, 1280, 800, 0x20000, false);
        buffer_init(&b1, &xrgb8888, 1280, 800, 0x40000, false);
        buffer_init(&a0, &xrgb8888, 1280, 800, 0x60000, false);
        buffer_init(&a1, &xrgb8888, 1280, 800, 0x80000, false);
        if (set_config(1, &b0, &panel_mode, 0, 0))
            fail("two-pipe setup: the panel's pipe");
        ret = set_config_vga(&a0);
        if (ret || !(*slot(PIPEACONF) & PIPEACONF_ENABLE) || !(*slot(PIPEBCONF) & PIPEACONF_ENABLE))
            fail("two-pipe setup: VGA on pipe A beside the panel");
        for (p = 0; p < 2; p++) {
            add_crtc(&flip, p);
            add_plane(&flip, p);
            flip_events[p] = (struct drm_pending_vblank_event){.sent = false};
            flip.crtcs[p].new_state->event = &flip_events[p];
            flip.planes[p].new_state->fb = p ? &b1.fb : &a1.fb;
            flip.planes[p].new_state->crtc = &crtcs[p].base;
        }
        u = unpin_calls;
        done = cleanup_done_calls;
        ret = psb_intel_atomic_check(&owner.dev, &flip);
        if (!ret)
            ret = psb_intel_atomic_commit(&owner.dev, &flip, true);
        event("page_flip_both", ret);
        if (ret || *slot(DSPABASE) != 0x80000 || *slot(DSPBBASE) != 0x40000)
            fail("a flip of both pipes was refused or not stored");
        pipe_vblank(0);
        pipe_vblank(0);
        if (cleanup_done_calls != done || unpin_calls != u + 1 || !flip_events[0].sent)
            fail("pipe A's vblank ended both pipes' flip");
        pipe_vblank(1);
        if (cleanup_done_calls != done + 1 || unpin_calls != u + 2 || !flip_events[1].sent)
            fail("the last pipe's vblank did not end the flip once");
        printf("two-pipe flip: cleanup after pipe A %u, after pipe B %u\n", 0U,
               cleanup_done_calls - done);
        flip_put(&flip, 0);
        flip_put(&flip, 1);
        set_config(0, NULL, NULL, 0, 0);
    }
    puts("=== two-pipe flip release end");
    /* A nonblocking flip that also moves a gma500 cursor C1 -> C2
     * defers its plane cleanup to the release after its vblank; a cursor
     * commit C2 -> C1 swaps before that release runs. Each state's cleanup
     * unpins the pin its own prepare took: neither image keeps a pin. */
    {
        struct capture outer;
        struct buffer p0, p1;
        struct psb_gem_object c2_bo = cursor_bo;
        struct drm_framebuffer c1 = cursor_fb, c2 = cursor_fb;
        struct drm_atomic_state flip = {.dev = &owner.dev}, move;
        struct capture inner;
        char *log;
        int ret;
        capture_begin(&outer);
        reset_device(&panels[0]);
        cursor_memories_init(&chip_ops);
        c2_bo.offset = 0x00500000U;
        c2.obj[0] = &c2_bo.base;
        buffer_init(&p0, &xrgb8888, 1280, 800, 0x20000, false);
        buffer_init(&p1, &xrgb8888, 1280, 800, 0x40000, false);
        if (set_config(1, &p0, &panel_mode, 0, 0))
            fail("deferred cursor cleanup setup: the panel's pipe");
        atomic_cursor(&move, 1, &c1, 10, 10);
        if (commit(&move))
            fail("deferred cursor cleanup setup: the first cursor image");
        capture_begin(&inner);
        add_crtc(&flip, 1);
        add_plane(&flip, 1);
        flip_events[1] = (struct drm_pending_vblank_event){.sent = false};
        flip.crtcs[1].new_state->event = &flip_events[1];
        flip.planes[1].new_state->fb = &p1.fb;
        flip.planes[1].new_state->crtc = &crtcs[1].base;
        add_cursor(&flip, 1, &c2, 10, 10);
        ret = psb_intel_atomic_check(&owner.dev, &flip);
        if (!ret)
            ret = psb_intel_atomic_commit(&owner.dev, &flip, true);
        defer_work = true;
        pipe_vblank(1);
        atomic_cursor(&move, 1, &c1, 10, 10);
        if (ret || commit(&move))
            fail("a cursor commit after a flip's vblank, before its release, was refused");
        run_deferred_work();
        log = capture_end(&inner);
        if (pin_balance(log, cursor_bo.offset) || pin_balance(log, c2_bo.offset))
            fail("a deferred cursor cleanup left a cursor image pinned");
        free(log);
        flip_put(&flip, 1);
        set_config(0, NULL, NULL, 0, 0);
        free(capture_end(&outer));
    }
    /* A typed image on pipe B does not hold pipe A: VGA's mode set beside
     * it passes and writes nothing of pipe B's plane. */
    puts("=== typed pipe B beside a VGA mode set begin");
    {
        struct buffer console, front, a0;
        u32 cntr, base;
        int ret;
        atomic_console(&panels[0], &console);
        typed_init(&front, &xrgb8888, 1280, 800, 0);
        if (set_config(1, &front, &panel_mode, 0, 0))
            fail("typed front on the panel's pipe");
        buffer_init(&a0, &xrgb8888, 1280, 800, 0x60000, false);
        cntr = *slot(DSPBCNTR);
        base = *slot(DSPBBASE);
        ret = set_config_vga(&a0);
        if (ret || !(*slot(PIPEACONF) & PIPEACONF_ENABLE) || *slot(DSPBCNTR) != cntr ||
            *slot(DSPBBASE) != base || planes[1].state->fb != &front.fb)
            fail("a VGA mode set beside a typed pipe B was refused or touched pipe B");
        set_config(0, NULL, NULL, 0, 0);
        atomic_finish(&console, &front);
        typed_free(&front);
    }
    puts("=== typed pipe B beside a VGA mode set end");
    legacy_checks();
    flush_palette();
    framebuffer_identity();
    scanout_checks();
    puts("=== drain absent pipes");
    owner.pipe_to_crtc_mapping[0] = NULL;
    owner.pipe_to_crtc_mapping[1] = NULL;
    poulsback_display_psb_drain(&owner.dev);
    puts("drain complete");
    {
        struct drm_crtc_state state = {0}, *saved_state = crtcs[0].base.state;
        struct work_struct work = {.func = drain_release};
        u64 saved_target = owner.poulsback_display_flips.pending[0].target;
        crtcs[0].pipe = 0;
        crtcs[0].base.dev = &owner.dev;
        crtcs[0].base.state = &state;
        owner.pipe_to_crtc_mapping[0] = &crtcs[0].base;
        owner.poulsback_display_flips.pending[0].release = &work;
        vblanks[0].refs = 1;
        puts("=== drain off pipe with release");
        poulsback_display_psb_drain(&owner.dev);
        printf("drain refs %d pending %d\n", vblanks[0].refs,
               owner.poulsback_display_flips.pending[0].release != NULL);
        /* An off pipe never waits, even for a flip whose vblank is still ahead. */
        owner.poulsback_display_flips.pending[0].release = &work;
        owner.poulsback_display_flips.pending[0].target = vblanks[0].count + 10;
        vblanks[0].refs = 1;
        puts("=== drain off pipe with pending flip");
        poulsback_display_psb_drain(&owner.dev);
        printf("drain refs %d pending %d\n", vblanks[0].refs,
               owner.poulsback_display_flips.pending[0].release != NULL);
        owner.poulsback_display_flips.pending[0].target = saved_target;
        state.active = true;
        owner.poulsback_display_flips.pending[0].release = &work;
        vblanks[0].refs = 1;
        puts("=== drain active pipe with pending release");
        poulsback_display_psb_drain(&owner.dev);
        printf("drain refs %d pending %d\n", vblanks[0].refs,
               owner.poulsback_display_flips.pending[0].release != NULL);
        crtcs[0].base.state = saved_state;
    }
    {
        /* Coverage only: the opens are the fixture's DEFINE_SHOW_ATTRIBUTE. */
        struct inode inode = {&owner.dev};
        struct file file = {0};
        psb_display_open(&inode, &file);
        if (file.private_data != &owner.dev)
            fail("debugfs display open data");
        file.private_data = NULL;
        psb_position_open(&inode, &file);
        if (file.private_data != &owner.dev)
            fail("debugfs position open data");
        file.private_data = NULL;
        psb_flips_open(&inode, &file);
        if (file.private_data != &owner.dev)
            fail("debugfs flips open data");
    }
    {
        struct drm_crtc_state state = {.active = true}, *saved_state = crtcs[0].base.state;
        const struct drm_crtc_helper_funcs *saved_helpers = crtcs[0].base.helper_private;
        struct work_struct work = {.func = drain_release};
        struct psb_commit_pipe entry = {0};
        struct drm_framebuffer typed = {.typed = true};
        struct drm_crtc_helper_funcs helpers = {0};
        crtcs[0].base.state = &state;
        crtcs[0].base.helper_private = &helpers;
        owner.poulsback_display_flips.pending[0].release = &work;
        owner.poulsback_display_flips.pending[0].target = vblanks[0].count + 10;
        vblanks[0].refs = 1;
        puts("=== drain active pending waits three times");
        poulsback_display_psb_drain(&owner.dev);
        printf("drain refs %d pending %d\n", vblanks[0].refs,
               owner.poulsback_display_flips.pending[0].release != NULL);
        puts("=== flip missing base");
        printf("flip result %d\n", psb_commit_flip(&crtcs[0].base, &typed, &typed, &entry));
        helpers.mode_set_base = gma_pipe_set_base;
        puts("=== flip missing old framebuffer");
        printf("flip result %d\n", psb_commit_flip(&crtcs[0].base, NULL, &typed, &entry));
        puts("=== flip missing new framebuffer");
        printf("flip result %d\n", psb_commit_flip(&crtcs[0].base, &typed, NULL, &entry));
        crtcs[0].base.state = saved_state;
        crtcs[0].base.helper_private = saved_helpers;
    }
    {
        static struct drm_crtc_helper_funcs helpers = {.mode_set_base = gma_pipe_set_base};
        struct buffer old, next;
        struct psb_commit_pipe entry = {0};
        int n, ret;
        buffer_init(&old, &xrgb8888, 64, 64, 0x1000, false);
        buffer_init(&next, &xrgb8888, 64, 64, 0x2000, false);
        crtcs[0].base.helper_private = &helpers;
        for (n = 0; n < 5; n++) {
            printf("=== flip %s\n",
                   (const char *[]){"allocation refused", "pin refused", "first vblank refused",
                                    "second vblank refused", "success"}[n]);
            kzalloc_fail = n == 0;
            pin_error = n == 1 ? -ENOMEM : 0;
            vblank_fail_at = n == 2 ? 1 : n == 3 ? 2 : 0;
            ret = psb_commit_flip(&crtcs[0].base, &old.fb, &next.fb, &entry);
            printf("flip result %d refs %u kind %d\n", ret, entry.refs, entry.kind);
            kzalloc_fail = false;
            pin_error = vblank_fail_at = 0;
            psb_commit_pipe_release(&entry);
        }
    }
    {
        struct buffer old, next;
        struct psb_commit_pipe entry = {0};
        struct work_struct work = {.func = drain_release};
        buffer_init(&old, &xrgb8888, 64, 64, 0x1000, false);
        buffer_init(&next, &xrgb8888, 64, 64, 0x2000, false);
        owner.poulsback_display_flips.pending[0].release = &work;
        owner.poulsback_display_flips.pending[0].target = vblanks[0].count + 10;
        vblanks[0].refs = 1;
        puts("=== flip pending refusal");
        printf("flip result %d\n", psb_commit_flip(&crtcs[0].base, &old.fb, &next.fb, &entry));
        owner.poulsback_display_flips.pending[0].release = NULL;
        vblanks[0].refs = 0;
    }
    gem_checks();
    connector_checks();
    display_checks();
    oaktrail_checks();
    cursor_typed_checks();
    sdvo_checks();
    tnc_sdvo_port();
    tnc_sdvo_wake();
    underrun_checks();
    lvds_connector_checks();
    scaling_property_checks();
    aspect_checks();
    priority_checks();
    plane_property_checks();
    plane_creation_checks();
    if (failures) {
        fprintf(stderr, "%u failures\n", failures);
        return 1;
    }
    return 0;
}
