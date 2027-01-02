// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* Executes the making of the display from kernel/gma500: psb_modeset_init and psb_setup_outputs of
 * framebuffer.c, with each CRTC of psb_intel_display.c's psb_intel_crtc_init, over each chip's own
 * number of pipes and masks. An output gets the pipes its chip has wired to it, and a compositor that
 * reads them never lights another. Each step that can fail fails once on each pipe: the load gets its
 * error, what the step took goes back, and the display never counts as made. Then which outputs
 * oaktrail_device.c makes, and where its setup takes the panel's data from. Neither that setup nor
 * psb_device.c's ends the load when it gets no GMBUS. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUG_ON(condition) assert(!(condition))
#define DRM_MODE_DPMS_OFF 3
#define PSB_NUM_PIPE 3
#define INTELFB_CONN_LIMIT 4
#define GFP_KERNEL 0
#define PCI_DEVFN(slot, func) ((slot) << 3 | (func))
#define dev_err(d, ...) ((void)(d))
static int warned;
#define drm_warn(d, ...) ((void)(d), warned++)

struct list_head {
    struct list_head *next, *prev;
};
#define list_for_each_entry(p, h, m)                                                               \
    for ((p) = container_of((h)->next, __typeof__(*(p)), m); &(p)->m != (h);                       \
         (p) = container_of((p)->m.next, __typeof__(*(p)), m))
struct pci_bus {
    int domain;
};
struct device {
    int unused;
};
struct pci_dev {
    struct pci_bus *bus;
    struct device dev;
};
struct drm_mode_config_funcs {
    int unused;
};
struct drm_property {
    unsigned int low, high;
};
struct drm_device {
    struct device *dev;
    struct {
        int min_width, min_height, max_width, max_height;
        const struct drm_mode_config_funcs *funcs;
        struct drm_property *scaling_mode_property;
        struct list_head crtc_list;
    } mode_config;
};
struct drm_plane {
    int pipe;
};
struct drm_crtc_funcs {
    int unused;
};
struct drm_crtc_helper_funcs {
    int unused;
};
struct gma_clock_funcs {
    int unused;
};
struct drm_crtc {
    struct list_head head;
    const struct drm_crtc_helper_funcs *helper;
    struct drm_plane *primary, *cursor;
    unsigned int gamma;
};
struct drm_encoder {
    u32 possible_crtcs, possible_clones;
};
struct drm_connector {
    int unused;
};
struct psb_intel_mode_device {
    int unused;
};
struct psb_intel_crtc_state {
    int unused;
};
struct gma_crtc {
    struct drm_crtc base;
    int pipe, plane;
    u32 cursor_addr;
    struct {
        struct drm_crtc *crtc;
        struct drm_connector **connectors;
        int num_connectors;
    } mode_set;
    struct psb_intel_mode_device *mode_dev;
    bool active;
    struct psb_intel_crtc_state *crtc_state;
    const struct gma_clock_funcs *clock_funcs;
    int panel_dpms;
};
struct gma_encoder {
    struct drm_encoder base;
    int type;
};
struct gma_connector {
    struct drm_connector base;
    struct gma_encoder *encoder;
};
#define to_gma_crtc(x) container_of(x, struct gma_crtc, base)
#define to_gma_connector(x) container_of(x, struct gma_connector, base)
struct psb_offset {
    int unused;
};
struct psb_ops {
    int pipes, hdmi_mask, lvds_mask, sdvo_mask;
    const struct gma_clock_funcs *clock_funcs;
    const struct drm_crtc_helper_funcs *crtc_helper;
    int (*output_init)(struct drm_device *dev);
    void (*errata)(struct drm_device *dev);
};
struct drm_psb_private {
    struct drm_device dev;
    const struct psb_ops *ops;
    const struct psb_offset *regmap;
    struct psb_intel_mode_device mode_dev;
    struct drm_property *backlight_property;
    struct drm_crtc *plane_to_crtc_mapping[PSB_NUM_PIPE], *pipe_to_crtc_mapping[PSB_NUM_PIPE];
    u32 num_pipe, iLVDS_enable;
    bool modeset, use_msi, has_gct;
};
#define to_drm_psb_private(d) container_of(d, struct drm_psb_private, dev)
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)
#define pci_domain_nr(bus) ((bus)->domain)

/* What can fail, counted: the FAILS-th of them does. */
static int steps, fails;
static bool step_fails(void)
{
    return ++steps == fails;
}
static int allocated;
static size_t last_bytes;
static void *kzalloc(size_t bytes, int flags)
{
    void *p;

    (void)flags;
    if (step_fails())
        return NULL;
    p = calloc(1, bytes);
    assert(p);
    allocated++;
    last_bytes = bytes;
    return p;
}
#define kzalloc_obj(type) kzalloc(sizeof(type), GFP_KERNEL)
static void kfree(void *p)
{
    allocated -= p != NULL;
    free(p);
}

/* The order of the making: each step's letter. */
static char trail[64];
static void mark(char step)
{
    const size_t n = strlen(trail);

    assert(n + 1 < sizeof(trail));
    trail[n] = step;
}
static int drmm_mode_config_init(struct drm_device *dev)
{
    mark('i');
    if (step_fails())
        return -ENOSPC;
    dev->mode_config.crtc_list.next = dev->mode_config.crtc_list.prev = &dev->mode_config.crtc_list;
    return 0;
}
static int psb_intel_planes_create(struct drm_device *dev, int pipe, struct drm_plane **primary,
                                   struct drm_plane **cursor)
{
    (void)dev;
    if (step_fails())
        return -ENOMEM;
    allocated += 2;
    *primary = calloc(1, sizeof(**primary));
    *cursor = calloc(1, sizeof(**cursor));
    assert(*primary && *cursor);
    (*primary)->pipe = (*cursor)->pipe = pipe;
    return 0;
}
static void psb_intel_plane_free(struct drm_plane *plane)
{
    kfree(plane);
}
static const struct drm_crtc_funcs gma_crtc_funcs;
static int drm_crtc_init_with_planes(struct drm_device *dev, struct drm_crtc *crtc,
                                     struct drm_plane *primary, struct drm_plane *cursor,
                                     const struct drm_crtc_funcs *funcs, const char *name)
{
    struct list_head *list = &dev->mode_config.crtc_list;

    assert(funcs == &gma_crtc_funcs && !name && primary != cursor);
    if (step_fails())
        return -ENOMEM;
    mark('c');
    crtc->primary = primary;
    crtc->cursor = cursor;
    crtc->head = (struct list_head){.next = list, .prev = list->prev};
    list->prev->next = &crtc->head;
    list->prev = &crtc->head;
    return 0;
}
static int drm_mode_crtc_set_gamma_size(struct drm_crtc *crtc, int size)
{
    crtc->gamma = (unsigned int)size;
    return 0;
}
static void drm_crtc_enable_color_mgmt(struct drm_crtc *crtc, unsigned int degamma, bool ctm,
                                       unsigned int gamma)
{
    assert(!degamma && !ctm && gamma == crtc->gamma);
}
static void drm_crtc_helper_add(struct drm_crtc *crtc, const struct drm_crtc_helper_funcs *helper)
{
    crtc->helper = helper;
}
static void psb_intel_cursor_init(struct drm_device *dev, struct gma_crtc *crtc)
{
    assert(to_drm_psb_private(dev)->pipe_to_crtc_mapping[crtc->pipe] == &crtc->base);
}
static void poulsback_overlay_init(struct drm_device *dev)
{
    assert(dev->mode_config.funcs);
    mark('v');
}
static struct drm_property scaling, backlight;
static void psb_create_scaling_property(struct drm_device *dev)
{
    dev->mode_config.scaling_mode_property = &scaling;
    mark('s');
}
static struct drm_property *drm_property_create_range(struct drm_device *dev, u32 flags,
                                                      const char *name, u32 low, u32 high)
{
    (void)dev;
    assert(!flags && !strcmp(name, "backlight"));
    backlight = (struct drm_property){low, high};
    return &backlight;
}

/* The outputs: one of each kind that the chip has. */
static struct gma_encoder encoders[8];
static struct gma_connector connectors[8];
static int connector_count;
struct drm_connector_list_iter {
    int open;
};
static void drm_connector_list_iter_begin(struct drm_device *dev,
                                          struct drm_connector_list_iter *iter)
{
    (void)dev;
    iter->open = 1;
}
static void drm_connector_list_iter_end(struct drm_connector_list_iter *iter)
{
    assert(iter->open);
    iter->open = 0;
}
#define drm_for_each_connector_iter(connector, iter)                                               \
    for (int at_ = 0; assert((iter)->open),                                                        \
             at_ < connector_count && ((connector) = &connectors[at_].base, true);                 \
         at_++)
static void drm_mode_config_reset(struct drm_device *dev)
{
    (void)dev;
    mark('r');
    for (int i = 0; i < connector_count; i++)
        assert(encoders[i].base.possible_crtcs);
}
static const struct drm_mode_config_funcs psb_mode_funcs;

/* Oak Trail's outputs and the parts of its setup. */
#define SDVOB 0x61140
static void oaktrail_lvds_init(struct drm_device *dev, struct psb_intel_mode_device *mode_dev)
{
    assert(mode_dev == &to_drm_psb_private(dev)->mode_dev);
    mark('L');
}
static void poulsback_hdmi_output_init(struct drm_device *dev)
{
    (void)dev;
    mark('H');
}
static bool psb_intel_sdvo_init(struct drm_device *dev, int port)
{
    (void)dev;
    assert(port == SDVOB);
    mark('S');
    return true;
}
static struct pci_bus bus = {2};
static struct pci_dev graphics = {.bus = &bus}, display;
static const struct psb_offset oaktrail_regmap[2], psb_regmap[2];
static bool firmware_table;
static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int number,
                                                   unsigned int devfn)
{
    assert(domain == 2 && !number && devfn == PCI_DEVFN(3, 0));
    return &display;
}
static int oaktrail_aux_setup(struct drm_device *dev, struct pci_dev *aux)
{
    assert(aux == &display && to_drm_psb_private(dev)->regmap == oaktrail_regmap);
    mark('a');
    return step_fails() ? -ENOMEM : 0;
}
static int mid_chip_setup(struct drm_device *dev)
{
    mark('t');
    to_drm_psb_private(dev)->has_gct = firmware_table;
    return step_fails() ? -EIO : 0;
}
static void psb_intel_opregion_init(struct drm_device *dev)
{
    (void)dev;
    mark('o');
}
static void psb_intel_init_bios(struct drm_device *dev)
{
    (void)dev;
    mark('b');
}
static int gma_intel_setup_gmbus(struct drm_device *dev)
{
    (void)dev;
    mark('g');
    return step_fails() ? -ENOMEM : 0;
}
static void gma_get_core_freq(struct drm_device *dev)
{
    assert(to_drm_psb_private(dev)->regmap == psb_regmap);
    mark('f');
}
static int poulsback_hdmi_setup(struct drm_device *dev)
{
    (void)dev;
    mark('h');
    return step_fails() ? -ENODEV : 0;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare" /* the kernel builds without it */
#include "modeset-init.current.inc"
#pragma GCC diagnostic pop

/* The chips as their tables have them, and the outputs they can have with the pipes that carry each:
 * on Poulsbo and Cedarview the panel hangs on pipe B, on Oak Trail and Tunnel Creek on pipe A. */
#define PIPE_A 1
#define PIPE_B 2
static const struct drm_crtc_helper_funcs crtc_helper;
static const struct gma_clock_funcs clock_funcs;
static int make_outputs(struct drm_device *dev);
static void chip_errata(struct drm_device *dev)
{
    assert(!to_drm_psb_private(dev)->modeset);
    mark('e');
}
#define CHIP(data)                                                                                 \
    {.crtc_helper = &crtc_helper,                                                                  \
     .clock_funcs = &clock_funcs,                                                                  \
     .output_init = make_outputs,                                                                  \
     .errata = chip_errata,                                                                        \
     data}
static const struct {
    const char *name;
    struct psb_ops ops;
    struct {
        int type;
        u32 pipes;
    } output[6];
} chips[] = {
    {"Poulsbo", CHIP(PSB_CHIP_DATA), {{INTEL_OUTPUT_LVDS, PIPE_B}, {INTEL_OUTPUT_SDVO, PIPE_A}}},
    {"Oak Trail",
     CHIP(OAKTRAIL_CHIP_DATA),
     {{INTEL_OUTPUT_LVDS, PIPE_A}, {INTEL_OUTPUT_HDMI, PIPE_B}, {INTEL_OUTPUT_SDVO, PIPE_B}}},
    {"Tunnel Creek",
     CHIP(TNC_CHIP_DATA),
     {{INTEL_OUTPUT_LVDS, PIPE_A}, {INTEL_OUTPUT_SDVO, PIPE_B}}},
    {"Cedarview",
     CHIP(CDV_CHIP_DATA),
     {{INTEL_OUTPUT_ANALOG, PIPE_A},
      {INTEL_OUTPUT_LVDS, PIPE_B},
      {INTEL_OUTPUT_HDMI, PIPE_A},
      {INTEL_OUTPUT_HDMI, PIPE_A},
      {INTEL_OUTPUT_DISPLAYPORT, PIPE_A | PIPE_B},
      {INTEL_OUTPUT_EDP, PIPE_B}}},
};
static unsigned int chip;
static int make_outputs(struct drm_device *dev)
{
    /* the outputs take both properties along */
    assert(dev->mode_config.scaling_mode_property == &scaling);
    assert(to_drm_psb_private(dev)->backlight_property == &backlight);
    assert(backlight.low == 0 && backlight.high == 100);
    for (connector_count = 0; connector_count < 6; connector_count++) {
        const int n = connector_count, type = chips[chip].output[n].type;

        if (!type)
            break;
        encoders[n] = (struct gma_encoder){.type = type};
        connectors[n].encoder = &encoders[n];
    }
    mark('o');
    return 0;
}

static void release(struct drm_psb_private *p)
{
    for (int pipe = 0; pipe < PSB_NUM_PIPE; pipe++) {
        struct drm_crtc *crtc = p->pipe_to_crtc_mapping[pipe];

        if (!crtc)
            continue;
        kfree(crtc->primary);
        kfree(crtc->cursor);
        kfree(to_gma_crtc(crtc)->crtc_state);
        kfree(to_gma_crtc(crtc));
    }
    assert(!allocated);
}
static struct drm_psb_private start(int fail)
{
    connector_count = steps = warned = 0;
    fails = fail;
    memset(trail, 0, sizeof(trail));
    return (struct drm_psb_private){
        .dev.dev = &graphics.dev, .ops = &chips[chip].ops, .num_pipe = (u32)chips[chip].ops.pipes};
}
static void made(void)
{
    struct drm_psb_private p = start(0);

    assert(!psb_modeset_init(&p.dev) && p.modeset);
    /* CRTCs before the outputs that name them, the states of all of them after */
    assert(!strcmp(trail, "iccvsore"));
    assert(p.dev.mode_config.funcs == &psb_mode_funcs);
    assert(!p.dev.mode_config.min_width && !p.dev.mode_config.min_height);
    assert(p.dev.mode_config.max_width == 4096 && p.dev.mode_config.max_height == 4096);
    for (int pipe = 0; pipe < 2; pipe++) {
        struct drm_crtc *crtc = p.pipe_to_crtc_mapping[pipe];
        const struct gma_crtc *own = to_gma_crtc(crtc);

        assert(p.plane_to_crtc_mapping[pipe] == crtc && own->pipe == pipe && own->plane == pipe);
        assert(psb_intel_get_crtc_from_pipe(&p.dev, pipe) == crtc);
        assert(crtc->primary->pipe == pipe && crtc->cursor->pipe == pipe && crtc->gamma == 256);
        assert(crtc->helper == &crtc_helper && own->clock_funcs == &clock_funcs);
        assert(own->mode_dev == &p.mode_dev && own->mode_set.crtc == crtc && own->crtc_state);
        /* what the firmware lit counts as running, so the first commit turns it off */
        assert(own->active && own->panel_dpms == DRM_MODE_DPMS_OFF);
        for (int i = 0; i < INTELFB_CONN_LIMIT; i++)
            own->mode_set.connectors[i] = &connectors[i].base;
        assert((char *)&own->mode_set.connectors[INTELFB_CONN_LIMIT] <=
               (const char *)own + sizeof(*own) + INTELFB_CONN_LIMIT * sizeof(void *));
    }
    assert(!p.pipe_to_crtc_mapping[2] && !psb_intel_get_crtc_from_pipe(&p.dev, 2));
    assert(connector_count >= 2);
    for (int i = 0; i < connector_count; i++) {
        const struct drm_encoder *encoder = &encoders[i].base;

        assert(encoder->possible_crtcs == chips[chip].output[i].pipes);
        /* An output clones none but its own kind, and each clone names the other. VGA and HDMI alone
         * have clones, and count as their own. */
        assert((encoder->possible_clones >> i & 1) == (encoders[i].type == INTEL_OUTPUT_ANALOG ||
                                                       encoders[i].type == INTEL_OUTPUT_HDMI));
        for (int j = 0; j < connector_count; j++) {
            const bool clones = encoder->possible_clones >> j & 1;

            assert(clones == (encoders[j].base.possible_clones >> i & 1));
            assert(!clones || encoders[i].type == encoders[j].type);
        }
    }
    release(&p);
}
static void refused(void)
{
    /* the mode configuration, then the CRTC, its state, its planes and its registration on each pipe */
    for (int fail = 1; fail <= 9; fail++) {
        struct drm_psb_private p = start(fail);

        assert(psb_modeset_init(&p.dev) == (fail == 1 ? -ENOSPC : -ENOMEM) && steps == fail);
        assert(!p.modeset && !connector_count && !strpbrk(trail, "vsore"));
        assert(!p.pipe_to_crtc_mapping[0] == (fail <= 5) && !p.pipe_to_crtc_mapping[1]);
        assert(allocated == (fail <= 5 ? 0 : 4));
        release(&p);
    }
}
static void oak_trail(void)
{
    struct drm_psb_private p;

    for (u32 lvds = 0; lvds < 2; lvds++) {
        p = start(0);
        p.iLVDS_enable = lvds << 11;
        assert(!oaktrail_output_init(&p.dev) && !strcmp(trail, lvds ? "LHS" : "HS"));
    }
    for (int table = 0; table < 2; table++) {
        firmware_table = table;
        p = start(0);
        assert(!oaktrail_chip_setup(&p.dev) && p.use_msi && !warned);
        /* without the firmware's table the video BIOS has the panel's data */
        assert(!strcmp(trail, table ? "atgh" : "atobgh"));
        p = start(1);
        assert(oaktrail_chip_setup(&p.dev) == -ENOMEM && !strcmp(trail, "a"));
        p = start(2);
        assert(oaktrail_chip_setup(&p.dev) == -EIO && !strcmp(trail, "at"));
        /* no GMBUS, which psb_intel_sdvo_init answers for, or no HDMI function: the panel goes on
         * without */
        for (int fail = 3; fail <= 4; fail++) {
            p = start(fail);
            assert(!oaktrail_chip_setup(&p.dev) && warned == fail - 3);
            assert(!strcmp(trail, table ? "atgh" : "atobgh"));
        }
    }
}
static void poulsbo(void)
{
    for (int fail = 0; fail < 2; fail++) {
        struct drm_psb_private p = start(fail);

        assert(!psb_chip_setup(&p.dev) && !strcmp(trail, "fgob") && steps == 1);
    }
}
int main(void)
{
    for (chip = 0; chip < ARRAY_SIZE(chips); chip++) {
        made();
        refused();
    }
    chip = 1;
    oak_trail();
    poulsbo();
    printf("PASS: the CRTCs and outputs of %zu chips, and each failed step of their making\n",
           ARRAY_SIZE(chips));
    return 0;
}
