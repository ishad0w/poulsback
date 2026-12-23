// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_TASK_LAUNCH_PREFIX_INTERNAL_H
#define SGX535_TASK_LAUNCH_PREFIX_INTERNAL_H
/* The TA and raster register writes of a launch. The caller has validated every input. */
static void sgx535_launch_prefix_write(struct sgx535_task_launch_stage_plan *s, uint32_t offset,
                                       uint32_t value, uint32_t unknown)
{
    uint32_t i = s->count++;
    s->actions[i] = (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, offset, value, 0};
    s->unknown_value_masks[i] = unknown;
}
/* The raster tuple register 0x800 takes the normal single-sample tuple (the matched Win7 tuple
 * 1/88/1) in every convention. */
enum { SGX535_LAUNCH_PREFIX_SINGLE_SAMPLE_TUPLE = 1 };
enum sgx535_launch_prefix_convention {
    SGX535_LAUNCH_PREFIX_WIN7_GL_WINDOW = 1,
    /* The GL window with clip-space draws: the MTE clamps W, as EMGD's 0xa2. */
    SGX535_LAUNCH_PREFIX_WIN7_GL_CLIP = 2
};
static int sgx535_launch_prefix_build_convention(struct sgx535_task_launch_stage_plan *ta,
                                                 struct sgx535_task_launch_stage_plan *r,
                                                 uint32_t ta_stream, uint32_t event_pds, int dri,
                                                 uint32_t background_policy,
                                                 const struct sgx535_background_bound *background,
                                                 enum sgx535_launch_prefix_convention convention)
{
    if (convention != SGX535_LAUNCH_PREFIX_WIN7_GL_WINDOW &&
        convention != SGX535_LAUNCH_PREFIX_WIN7_GL_CLIP)
        return 0;
    /* 0x238 takes the TA stream's full byte address, unlike pointers inside the TA stream
     * itself. */
    sgx535_launch_prefix_write(ta, 0x204, 0, 0);
    sgx535_launch_prefix_write(ta, 0x218, 0x400000, 0);
    sgx535_launch_prefix_write(ta, 0x23c,
                               convention == SGX535_LAUNCH_PREFIX_WIN7_GL_CLIP ? 0xa2u : 0x82u, 0);
    sgx535_launch_prefix_write(ta, 0x240, 0x358637bd, 0);
    sgx535_launch_prefix_write(ta, 0x244, 0x358637bd, 0);
    sgx535_launch_prefix_write(ta, 0x250, 0x88, 0);
    sgx535_launch_prefix_write(ta, 0x238, ta_stream, 0);
    /* No-depth branch, no background load program. With DRI the background is a fresh context's
     * clear state, depth 1.0 and stencil 0, though no clear was drawn. Without DRI, BGOBJ and
     * BGOBJDEPTH stay unresolved. */
    sgx535_launch_prefix_write(r, 0x400, 0xffff80, 0);
    sgx535_launch_prefix_write(r, 0x404, 0, 0);
    sgx535_launch_prefix_write(r, 0x40c, 0, 0);
    /* RENDBOX1/2 stay 0 with ISP_RENDER type 0, as EMGD runs
     * (docs/re/findings/runtime-render-state.md#render-state-and-memory). */
    sgx535_launch_prefix_write(r, 0x410, 0, 0);
    /* 0x414: field 19:16, 15 here, is the pass-spawn control before a tile's first object, so
     * a first object that masks colour starts no pass of its own; PROCESSEMPTY (bit 8) stays clear.
     * EMGD writes exactly 0xf0000 (every render starts from a clear or a background object). The
     * SPM chain steps still set PROCESSEMPTY, as EMGD does there. */
    sgx535_launch_prefix_write(r, 0x414, 0xf0000, 0);
    sgx535_launch_prefix_write(r, 0x418, 1, 0);
    sgx535_launch_prefix_write(r, 0x41c, 0x1e3ce508, 0);
    sgx535_launch_prefix_write(r, 0x420, 0x1e3ce508, 0);
    /* 0x424: the units exponent (7:0): one polygon-offset unit is
     * 2^(that + an exponent of the depth), on flat planes the fragment's. -15 makes
     * GL's r 2^-16 at depths from 0.5: the r of the coarsest depth format the driver
     * exposes (Z16, whose planes are Z24's), 2^8 float32 steps. The -23 that EMGD
     * writes (one float32 step) leaves sloped polygons with identical
     * vertices and units +-1 equal, which GL's r forbids. The factor adjustment (15:8) is 0, as
     * EMGD leaves it: an ISPB factor field F offsets depth by F x
     * (|dz/dx| + |dz/dy|), and sgx535_isp_words.c writes GL's factor cast toward zero. */
    sgx535_launch_prefix_write(r, 0x424, 0xf1, 0);
    sgx535_launch_prefix_write(r, 0x42c, 0, 0);
    sgx535_launch_prefix_write(r, 0x480, 0xf0000, 0);
    sgx535_launch_prefix_write(r, 0xcb0, 0, 0);
    sgx535_launch_prefix_write(r, 0x484, 0, 0);
    sgx535_launch_prefix_write(r, 0x488, 0, 0);
    sgx535_launch_prefix_write(r, 0x48c, 0, 0);
    sgx535_launch_prefix_write(r, 0x490, 0, 0);
    sgx535_launch_prefix_write(r, 0x494, 0xff, 0);
    sgx535_launch_prefix_write(r, 0x4c4, background ? background->bgobjtag_word : 0, 0);
    sgx535_launch_prefix_write(r, 0x4bc,
                               background ? background->bgobj_word
                               : background_policy == SGX535_PAIR_BACKGROUND_DISABLED_FIXED16
                                   ? 0u
                                   : 0x200u,
                               dri ? 0u : 0xffu);
    sgx535_launch_prefix_write(r, 0x4b8,
                               background ? background->bgdepth_word
                               : dri      ? 0x3f800000u
                                          : 0u,
                               dri ? 0u : 0xffffffffu);
    sgx535_launch_prefix_write(r, 0x4c8, 0x88, 0);
    sgx535_launch_prefix_write(r, 0x4dc, 0, 0);
    /* The normal single-sample tuple (1/88/1). TSP bit 0's edge equation is not established. */
    sgx535_launch_prefix_write(r, 0x800, SGX535_LAUNCH_PREFIX_SINGLE_SAMPLE_TUPLE, 0);
    sgx535_launch_prefix_write(r, 0xa5c, event_pds, 0);
    /* The event program's data is 16 dwords; the register consumes groups of four. The kernel's
     * register table admits only 4 here and only 0x4fff in the task word below. */
    sgx535_launch_prefix_write(r, 0xa60, dri ? 4u : 0u, dri ? 0u : 0x3fu);
    sgx535_launch_prefix_write(r, 0xa64, 0x4fff, 0);
    return 1;
}
#endif
