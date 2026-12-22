// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_video_draw.h"

#include "sgx535_engine121.h"
#include "sgx535_isp_words.h"
#include "sgx535_pixel_pds.h"
#include <errno.h>
#include <string.h>

bool poulsback_video_pds_fits(const struct sgx535_fs_variant *v)
{
    uint32_t texture_mask = 0;
    for (uint32_t i = 0; i < v->iteration_count; i++)
        if (v->iteration[i].texture)
            texture_mask |= UINT32_C(1) << i;
    return sgx535_pixel_pds_outputs(v->iteration_count, texture_mask) <=
           SGX535_PIXEL_PDS_MAX_OUTPUTS;
}

bool poulsback_video_program(const struct sgx535_render_key *key,
                             const struct sgx535_fs_epilogue_key *epilogue,
                             struct sgx535_fs_variant *out)
{
    struct sgx535_render_ir ir;
    if (sgx535_render_ir(key, &ir) != SGX535_FS_OK)
        return false;
    ir.epilogue = *epilogue;
    return poulsback_video_program_ir(&ir, out);
}

bool poulsback_video_program_ir(const struct sgx535_render_ir *ir, struct sgx535_fs_variant *out)
{
    struct sgx535_fs_program body;
    return sgx535_fs_compile(ir->instruction, ir->count, &ir->key, &body) == SGX535_FS_OK &&
           sgx535_fs_link(&body, &ir->epilogue, out) == SGX535_FS_OK &&
           out->iteration_count <= POULSBACK_FRAME_FRAGMENT_ITERATIONS &&
           poulsback_video_pds_fits(out) && out->constant_count <= SGX535_FS_MAX_CONSTANTS &&
           !out->phase2 && !out->no_color;
}

void poulsback_video_shape(uint32_t width, uint32_t height, poulsback_frame_shape *s)
{
    static const uint32_t black[4] = {0, 0, 0, 0x3f800000};
    const float scale[3] = {(float)width * .5f, (float)height * -.5f, .5f};
    const float translate[3] = {(float)width * .5f, (float)height * .5f, .5f};
    memset(s, 0, sizeof(*s));
    s->mesh.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    s->mesh.format = SGX535_DEPTH_D24S8;
    s->mesh.no_depth = true;
    s->mesh.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    s->mesh.scene.foreground =
        (struct sgx535_window_mesh_request){.version = SGX535_WINDOW_MESH_CLIP_VERSION,
                                            .profile = SGX535_WINDOW_MESH_PROFILE,
                                            .core_id = SGX535_ENGINE121_CORE_ID,
                                            .revision = SGX535_ENGINE121_REVISION,
                                            .width = width,
                                            .height = height,
                                            .order = SGX535_WINDOW_MESH_DEINDEXED,
                                            .interpolation = SGX535_WINDOW_MESH_NO_INPUT,
                                            .window = {.origin = 1,
                                                       .half_pixel_center = 1,
                                                       .bottom_edge_rule = 1,
                                                       .sample_mask = UINT32_MAX},
                                            .uniforms = black,
                                            .uniform_word_count = 4};
    memcpy(s->mesh.scene.foreground.window.viewport_scale_f32, scale, sizeof(scale));
    memcpy(s->mesh.scene.foreground.window.viewport_translate_f32, translate, sizeof(translate));
    s->samples = (struct sgx535_single_sample_source){
        .version = SGX535_SINGLE_SAMPLE_SOURCE_VERSION, .effective_framebuffer_samples = 1};
}

bool poulsback_video_fragment(const struct sgx535_fs_variant *v, uint64_t id, uint32_t generation,
                              const struct poulsback_video_sources *src, uint32_t *constants,
                              struct poulsback_frame_fragment *f)
{
    struct sgx535_isp_words isp;
    const struct sgx535_isp_state state = {
        .front_ccw = 1, .colormask = 15, .pass_type = v->pass_type};
    (void)sgx535_isp_words(&state, &isp);
    poulsback_frame_fragment_init(v, id, constants, f);
    f->isp_groups = isp.has_ispc ? 7 : 3;
    f->isp[0] = isp.ispa, f->isp[1] = isp.ispb, f->isp[2] = isp.ispc;
    f->generation = generation;
    if (src->bo_count > POULSBACK_FRAME_FRAGMENT_TEXTURES)
        return false;
    for (uint32_t i = 0; i < src->bo_count; i++)
        f->texture_bo[f->texture_bo_count++] = src->bos[i];
    for (uint32_t i = 0; i < v->iteration_count; i++) {
        const struct sgx535_fs_iteration *it = &v->iteration[i];
        f->iteration[i] = it->douti;
        if (it->texture) {
            if (it->sampler >= src->samplers)
                return false;
            f->texture_mask |= 1u << i;
            memcpy(f->texture[i], src->words[it->sampler], sizeof(src->words[0]));
        }
    }
    memset(constants, 0, SGX535_FS_MAX_CONSTANTS * sizeof(*constants));
    for (uint32_t i = 1; i < v->constant_count; i++) {
        const struct sgx535_fs_constant *c = &v->constant[i];
        if (c->kind == SGX535_FS_CONSTANT_LITERAL) {
            constants[i] = c->value;
        } else if (c->kind == SGX535_FS_CONSTANT_TEXTURE) {
            if (c->value >> 4 >= src->samplers)
                return false;
            constants[i] = src->words[c->value >> 4][c->value & 3u];
        } else if (!src->constant || !src->constant(src->user, c, &constants[i])) {
            return false;
        }
    }
    return true;
}

void poulsback_video_draw_init(const struct poulsback_frame_gpu_program *vertex,
                               const struct poulsback_frame_fragment *fragment,
                               struct poulsback_frame_gpu_draw *draw)
{
    static const uint32_t constants[1] = {0};
    *draw = (struct poulsback_frame_gpu_draw){.program = vertex,
                                              .fragment = fragment,
                                              .element_count = 1,
                                              .element = {{0, 0, POULSBACK_VIDEO_DRAW_FLOATS, 32}},
                                              .constants = constants,
                                              .constant_count = 1,
                                              .count = 6,
                                              .tc_count = 2,
                                              .tc = {2, 2}};
}

int poulsback_video_prepare(struct poulsback_engine *engine, const poulsback_frame_shape *s,
                            const struct poulsback_frame_gpu_draw *draw, uint32_t count)
{
    struct poulsback_frame_prepare items[POULSBACK_FRAME_WINDOW_DRAWS];
    if (!count || count > POULSBACK_FRAME_WINDOW_DRAWS)
        return -EINVAL;
    for (uint32_t i = 0; i < count; i++)
        items[i] = (struct poulsback_frame_prepare){.shape = s, .gpu = draw};
    const struct poulsback_frame_space space = {
        .items = items,
        .item_count = count,
        .objects = count,
        .stream_bytes = count * (6u * POULSBACK_VIDEO_DRAW_FLOATS * 4u + 15u)};
    return poulsback_engine_prepare(engine, &space, items, count);
}

static int draws(struct poulsback_engine *engine, const poulsback_frame_shape *s,
                 struct poulsback_frame_gpu_draw *draw, uint32_t count,
                 poulsback_video_vertices_fn vertices, void *user, bool load)
{
    int error = load ? poulsback_engine_load(engine, true) : 0;
    for (uint32_t i = 0; !error && i < count; i++) {
        float data[6][POULSBACK_VIDEO_DRAW_FLOATS];
        void *cpu;
        uint64_t address;
        uint32_t handle;
        vertices(user, i, data);
        error = poulsback_engine_stream(engine, sizeof(data), 16, &cpu, &address, &handle);
        if (!error) {
            memcpy(cpu, data, sizeof(data));
            draw->element[0].handle = handle;
            draw->element[0].address = address;
            poulsback_engine_sequence(engine, &draw->index_address, &draw->index_handle);
            error = poulsback_engine_draw_gpu(engine, s, draw);
        }
    }
    return error;
}

int poulsback_video_draws(struct poulsback_engine *engine, const poulsback_frame_shape *s,
                          struct poulsback_frame_gpu_draw *draw, uint32_t count,
                          poulsback_video_vertices_fn vertices, void *user)
{
    return draws(engine, s, draw, count, vertices, user, true);
}

int poulsback_video_draws_covered(struct poulsback_engine *engine, const poulsback_frame_shape *s,
                                  struct poulsback_frame_gpu_draw *draw, uint32_t count,
                                  poulsback_video_vertices_fn vertices, void *user)
{
    return draws(engine, s, draw, count, vertices, user, false);
}
