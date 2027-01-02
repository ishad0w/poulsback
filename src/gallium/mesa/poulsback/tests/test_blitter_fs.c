// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* util_blitter shaders and fragment sampler binding, CPU only.
 *
 * Gallium's utility shaders reach create_fs_state and create_vs_state as
 * TGSI. Here the blitter's own builders (u_simple_shaders) make its colour
 * fetch for 2D textures, nearest and linear (TEX, no perspective), and its
 * position and generic passthrough; poulsback_nir_from_tgsi turns them into
 * NIR, as create_fs does; the fragment backend and the vertex backend must
 * take them.
 * Gamma variants use the Gallium texture layout and actual fragment binding.
 * Includes poulsback_vertex.c for the scratch area's file-local helpers and
 * poulsback_context.c for the draw's checks of a program's scratch area.
 *
 * usage: poulsback-blitter-shaders */
/* The stream the frame's copies are made in: this fixture's, for the calls of the files included
 * below (the program's memory copy is made by poulsback_vertex.c's code). */
#define poulsback_ws_render_stream fixture_ws_render_stream
#define poulsback_ws_render_local fixture_ws_render_local
#include "poulsback_fragment.h"
#include "poulsback_context_private.h"
#include "poulsback_nir.h"
#include "poulsback_texture.h"
#include "poulsback_vertex.c"
#include "poulsback_context.c"
#define flush sgx_sim_flush
#define read sgx_sim_read
#define write sgx_sim_write
#include "sgx535_use_sim.c"
#undef read
#undef write
#undef flush
#include "nir_builder.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "nir_arrays.h"
#include "sgx535_fs_nir.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_texture_words.h"
#include "tgsi/tgsi_parse.h"
#include "util/u_simple_shaders.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the rounds the vertex programs run here may take: no draw caps them */
#define VERTEX_ROUNDS 20000u
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)
static unsigned checks;

/* One stream buffer, refilled with a stale pattern at each request, the last size kept. */
static uint32_t stream_store[SGX535_FS_MAX_MEMORY_WORDS + SGX535_FS_UNIFORM_DWORDS + 4];
static uint32_t stream_bytes_last;
static unsigned stream_calls;
int fixture_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes, uint32_t alignment,
                             void **cpu, uint64_t *address, uint32_t *handle)
{
    (void)render;
    CHECK(bytes <= sizeof(stream_store) && alignment == 16u);
    memset(stream_store, 0xa5, sizeof(stream_store));
    stream_bytes_last = bytes;
    stream_calls++;
    *cpu = stream_store;
    *address = 0x50010000u;
    *handle = 9;
    return 0;
}

/* The scratch area the frame gives: this fixture's, for poulsback_local_area_take. */
static struct {
    unsigned calls;
    enum poulsback_local_stage stage;
    uint32_t stride, bytes;
    uint64_t address;
    int error;
} local_fixture;
int fixture_ws_render_local(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                            uint32_t stride, uint32_t bytes, uint64_t *address)
{
    (void)render;
    local_fixture.calls++, local_fixture.stage = stage, local_fixture.stride = stride;
    local_fixture.bytes = bytes;
    if (local_fixture.error)
        return local_fixture.error;
    *address = local_fixture.address;
    return 0;
}

/* The truncation witness dword the frame gives (poulsback_ws_render_witness, wrapped). */
static struct {
    unsigned calls;
    char name[64];
    uint32_t address;
    int error;
} witness_fixture;
int __wrap_poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                       uint32_t *address);
int __wrap_poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                       uint32_t *address)
{
    (void)render;
    witness_fixture.calls++;
    snprintf(witness_fixture.name, sizeof(witness_fixture.name), "%s", name);
    if (witness_fixture.error < 0)
        return witness_fixture.error;
    *address = witness_fixture.address; /* 1: the frame's sink, the witness dropped */
    return witness_fixture.error;
}

/* The builders' shader: its tokens, kept. */
static void *keep(struct pipe_context *p, const struct pipe_shader_state *s)
{
    (void)p;
    return tgsi_dup_tokens(s->tokens);
}

enum gamma_coords { GAMMA_DIRECT, GAMMA_UNIFORM_SCALE, GAMMA_VARYING_SCALE };
enum { GAMMA_UNIT = 3 };

static struct poulsback_fragment *gamma_fragment(enum gamma_coords form)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "gamma-read");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    if (form == GAMMA_UNIFORM_SCALE)
        uv = nir_fmul(&b, uv,
                      nir_load_uniform(&b, 2, 32, zero, .range = 2, .dest_type = nir_type_float32));
    else if (form == GAMMA_VARYING_SCALE)
        uv = nir_fmul(&b, uv, uv);
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = GAMMA_UNIT;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_output(&b, &tex->def, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "gamma read");
    const char *refusal;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal && poulsback_fragment_samplers(f) == (1u << GAMMA_UNIT));
    ralloc_free(b.shader);
    return f;
}

/* The linked sampler receives the full-view words and both changing LOD bounds. */
static void color_lod_constants(void)
{
    struct poulsback_fragment *f = gamma_fragment(GAMMA_DIRECT);
    struct poulsback_fragment_texture t = {.form = {.fractional_lod_clamp = 1},
                                           .words = {{0x11221122u, 0x22332233u, 0x33443344u}},
                                           .lod_words = {{0x44554455u, 0x55665566u, 0x66776677u}},
                                           .lod = {0, 0x3f000000u, 0x40200000u},
                                           .width = 32,
                                           .height = 32,
                                           .handle = 77};
    struct poulsback_fragment_state state = {.height = 64,
                                             .key = {.colormask = 15},
                                             .isp = {.colormask = 15},
                                             .texture = {[GAMMA_UNIT] = &t}};
    const char *why = NULL;
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why && !bound->texture_mask);
    const uint32_t expected[] = {0x44554455u, 0x55665566u, 0x66776677u, 0x3f000000u, 0x40200000u};
    for (unsigned k = 0; k < sizeof(expected) / sizeof(expected[0]); k++) {
        bool found = false;
        for (unsigned j = 0; j < bound->constant_count; j++)
            found |= bound->constants[j] == expected[k];
        CHECK(found);
    }
    t.lod[1] = 0x3fc00000u;
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    bool changed = false;
    for (unsigned j = 0; j < bound->constant_count; j++)
        changed |= bound->constants[j] == 0x3fc00000u;
    CHECK(changed);
    poulsback_fragment_destroy(f);
}

/* A unit read at the quad's own level and at an explicit LOD under a MIN_LOD that moved the words'
 * first level by two: the first read keeps the words, the second one's bias is less by the two
 * levels. Three words are the field's end, where the draw is refused. */
static void explicit_level_constants(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "two-levels");
    nir_def *zero = nir_imm_int(&b, 0), *sum = NULL;
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH), zero,
        .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    for (unsigned k = 0; k < 2; k++) {
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, k ? 2 : 1);
        tex->op = k ? nir_texop_txl : nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        if (k)
            tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_channel(&b, uv, 0));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        sum = k ? nir_fadd(&b, sum, &tex->def) : &tex->def;
    }
    nir_store_output(&b, sum, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "a unit read both ways");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    CHECK(f && !why);
    ralloc_free(b.shader);
    const uint32_t bias = UINT32_C(63) << 21;
    struct poulsback_fragment_texture t = {.words = {{31u << 21 | 0x90u, 0x0c050005u, 0x33443344u}},
                                           .width = 32,
                                           .height = 32,
                                           .handle = 77};
    struct poulsback_fragment_state state = {
        .height = 64, .key = {.colormask = 15}, .isp = {.colormask = 15}, .texture = {&t}};
    for (unsigned rebase = 0; rebase < 5; rebase++) {
        t.lod_rebase = (uint8_t)rebase;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        if (rebase > 3) {
            CHECK(!bound && why && strstr(why, "an explicit texture level"));
            break;
        }
        CHECK(bound && !why);
        /* the read at the quad's level has its words from the PDS or the constants */
        unsigned plain = 0, lowered = 0;
        for (unsigned j = 0; j < bound->constant_count; j++) {
            const uint32_t word = bound->constants[j];
            plain += word == t.words.word[0];
            lowered += word == ((t.words.word[0] & ~bias) | (31u - 8u * rebase) << 21);
        }
        CHECK(lowered && (!rebase || plain + bound->texture_mask != 0));
        if (bound->texture_mask)
            CHECK(bound->texture[__builtin_ctz(bound->texture_mask)].word[0] == t.words.word[0]);
    }
    /* a resampled copy's words hold seven eighths less than the sampler's bias, for the gradients
     * alone: the read at a LOD takes them back, before the levels come off */
    t.words.word[0] = 24u << 21 | 0x90u, t.lod_copy = 7;
    for (unsigned rebase = 0; rebase < 4; rebase++) {
        t.lod_rebase = (uint8_t)rebase;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        bool lowered = false;
        CHECK(bound);
        for (unsigned j = 0; j < bound->constant_count; j++)
            lowered |= bound->constants[j] == ((31u - 8u * rebase) << 21 | 0x90u);
        CHECK(lowered);
    }
    t.lod_copy = 0;
    /* a word that no draw of these states supplies, whatever the levels */
    t.lod_rebase = 0;
    t.form.result = SGX535_FS_RESULT_F16X4;
    CHECK(!poulsback_fragment_draw(f, &state, &why) &&
          !strcmp(why, "a constant a draw cannot supply"));
    poulsback_fragment_destroy(f);
}

/* Mesa's fixed-function GL_MODULATE with the colour a current attribute (a glColor before
 * glBegin: a vec4 uniform, ff_fragment_shader.c get_gl_Color), and a compositor's texel x a
 * scalar alpha uniform (wlroots' RGBA shader; SCALAR_RGBX: vec4(texel.rgb, 1.0) x alpha), the
 * scalar the constant buffer's last dword: with the draw's values in [0, 1] one SOP2 against the
 * texel and the bytes as one constant word (the scalar's byte four times); a value out of range
 * keeps the F32 program and its uniform words. */
enum { UNIFORM_VEC4, UNIFORM_SCALAR, UNIFORM_SCALAR_RGBX };
static void uniform_colour_bytes(unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "ff-uniform");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = GAMMA_UNIT;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *out;
    if (form == UNIFORM_VEC4)
        out = nir_fmul(&b, &tex->def,
                       nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4,
                                        .dest_type = nir_type_float32));
    else {
        nir_def *alpha =
            nir_load_uniform(&b, 1, 32, zero, .base = 7, .range = 1, .dest_type = nir_type_float32);
        out = form == UNIFORM_SCALAR
                  ? nir_fmul(&b, &tex->def, nir_replicate(&b, alpha, 4))
                  : nir_vec4(&b, nir_fmul(&b, nir_channel(&b, &tex->def, 0), alpha),
                             nir_fmul(&b, nir_channel(&b, &tex->def, 1), alpha),
                             nir_fmul(&b, nir_channel(&b, &tex->def, 2), alpha), alpha);
    }
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "uniform colour");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    if (!f)
        return;
    struct poulsback_fragment_texture t = {.words = {{0x11221122u, 0x22332233u, 0x33443344u}},
                                           .width = 32,
                                           .height = 32,
                                           .handle = 77};
    float cb[8] = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.5f, 0.25f, 0.75f};
    struct poulsback_fragment_state state = {.height = 64,
                                             .key = {.colormask = 15},
                                             .isp = {.colormask = 15},
                                             .cb0 = cb,
                                             .bytes = sizeof(cb),
                                             .texture = {[GAMMA_UNIT] = &t}};
    /* Draws under the one program (Doom's walls, piglit texenv's quads, sway's windows): each
     * colour's packed word with a new generation, out of range the F32 product, and back (the
     * last draw's record must hold the colour's dwords). The scalar reads A alone, so a change
     * of R, G or B alone is no new generation there. */
    enum { F32_FORM = 1u }; /* the F32 program, with G (the scalar: A) among its words */
    static const struct {
        float rgba[4];
        uint32_t word, scalar;
    } draws[] = {
        {{1.0f, 0.5f, 0.25f, 0.75f}, 0xbfff8040u, 0xbfbfbfbfu}, /* A 191, R 255, G 128, B 64 */
        {{1.0f, 0.5f, 0.25f, 0.75f}, 0xbfff8040u, 0xbfbfbfbfu}, /* the same: no new generation */
        {{0.8f, 0.4f, 0.2f, 0.6f}, 0x99cc6633u, 0x99999999u},
        {{0.8f, 1.5f, 0.2f, 0.6f}, F32_FORM, 0x99999999u},
        {{0.8f, 1.5f, 0.2f, 0.6f}, F32_FORM, 0x99999999u},
        {{0.8f, 0.4f, 0.2f, 0.6f}, 0x99cc6633u, 0x99999999u},
        {{0.8f, 0.4f, 0.2f, -0.0f}, 0x00cc6633u, 0u},
        {{0.8f, 0.4f, 0.2f, NAN}, F32_FORM, F32_FORM},
    };
    uint32_t generation = 0, last = 0;
    for (unsigned d = 0; d < sizeof(draws) / sizeof(draws[0]); d++) {
        const uint32_t want = form == UNIFORM_VEC4 ? draws[d].word : draws[d].scalar;
        memcpy(cb + 4, draws[d].rgba, sizeof(draws[d].rgba));
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        bool found = false;
        CHECK(bound && !why);
        if (!bound)
            break;
        CHECK(want != F32_FORM ? bound->instruction_count == 1u : bound->instruction_count > 1u);
        for (unsigned j = 0; j < bound->constant_count; j++) {
            uint32_t g;
            memcpy(&g, &draws[d].rgba[form == UNIFORM_VEC4 ? 1 : 3], 4);
            found |= bound->constants[j] == (want != F32_FORM ? want : g);
        }
        CHECK(found);
        CHECK(!d || bound->generation == generation + (want != last));
        generation = bound->generation, last = want;
    }
    poulsback_fragment_destroy(f);
}

/* The draw cache (fragment_last_matches) against fresh draws: each fixed-function and copy form
 * (texture alone, texture x uniform colour, texture x COL0, an F32 uniform product, a uniform
 * colour alone, the scene load) is drawn with one input changed at a time and back, and must
 * give what a new program object gives for that state; a changed program state or word must
 * also change the generation: a word the program consumes and the cache does
 * not compare shows here as a stale constant. */
enum {
    CACHE_REPLACE,
    CACHE_UNIFORM,
    CACHE_COL0,
    CACHE_F32_UNIFORM,
    CACHE_UNIFORM_ALONE,
    CACHE_COL0_ALONE,
    CACHE_COL0_F32,
    CACHE_COL0_KILL,
    CACHE_LOAD
};
static struct poulsback_fragment *cache_program(unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    if (form == CACHE_LOAD)
        return poulsback_fragment_create_load(SGX_USE_SGX535);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "cache");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *colour =
        nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4, .dest_type = nir_type_float32);
    nir_def *texel = NULL, *out;
    if (form != CACHE_F32_UNIFORM && form != CACHE_UNIFORM_ALONE && form != CACHE_COL0_ALONE &&
        form != CACHE_COL0_F32) {
        nir_def *uv = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = 0;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        texel = &tex->def;
    }
    if (form == CACHE_COL0 || form == CACHE_COL0_ALONE || form == CACHE_COL0_F32 ||
        form == CACHE_COL0_KILL)
        colour = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    /* CACHE_COL0_KILL also discards by an F32 varying (TEX1), an issue after COL0 that is not a
     * texture read */
    if (form == CACHE_COL0_KILL)
        nir_terminate_if(
            &b, nir_flt_imm(&b,
                            nir_load_interpolated_input(
                                &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                                .io_semantics = {.location = VARYING_SLOT_TEX1, .num_slots = 1}),
                            0.0));
    out = form == CACHE_REPLACE                                     ? texel
          : form == CACHE_F32_UNIFORM || form == CACHE_COL0_F32     ? nir_fmul_imm(&b, colour, 0.5)
          : form == CACHE_UNIFORM_ALONE || form == CACHE_COL0_ALONE ? colour
                                                                    : nir_fmul(&b, texel, colour);
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "cache");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
struct cache_frame {
    bool drawn;
    struct poulsback_frame_fragment frame;
    uint32_t constants[SGX535_FS_MAX_CONSTANTS];
    uint32_t words[sizeof(((struct sgx535_fs_variant *)0)->words) / 4u];
};
static void cache_take(const struct poulsback_frame_fragment *bound, struct cache_frame *out)
{
    memset(out, 0, sizeof(*out));
    if (!bound)
        return;
    out->drawn = true;
    out->frame = *bound;
    memcpy(out->constants, bound->constants, bound->constant_count * 4u);
    memcpy(out->words, bound->words, bound->instruction_count * 8u);
}
/* the same program state and words (the ids and pointers apart) */
static bool cache_same(const struct cache_frame *a, const struct cache_frame *b)
{
    const struct poulsback_frame_fragment *x = &a->frame, *y = &b->frame;
    if (a->drawn != b->drawn)
        return false;
    return !a->drawn ||
           (x->instruction_count == y->instruction_count && x->temps == y->temps &&
            x->phase2 == y->phase2 && x->primary == y->primary &&
            x->iteration_count == y->iteration_count &&
            !memcmp(x->iteration, y->iteration, sizeof(x->iteration)) &&
            x->constant_count == y->constant_count &&
            !memcmp(a->constants, b->constants, x->constant_count * 4u) &&
            !memcmp(a->words, b->words, x->instruction_count * 8u) &&
            x->texture_mask == y->texture_mask &&
            !memcmp(x->texture, y->texture, sizeof(x->texture)) &&
            x->texture_bo_count == y->texture_bo_count &&
            !memcmp(x->texture_bo, y->texture_bo, sizeof(x->texture_bo)) &&
            x->isp_groups == y->isp_groups && !memcmp(x->isp, y->isp, sizeof(x->isp)) &&
            x->per_instance == y->per_instance && x->base == y->base);
}
enum {
    CHANGE_RED,
    CHANGE_ALPHA,
    CHANGE_RANGE,
    CHANGE_NAN,
    CHANGE_CLAMPED,
    CHANGE_FLAT,
    CHANGE_BLEND,
    CHANGE_BLEND_COLOR,
    CHANGE_ALPHA_TEST,
    CHANGE_ALPHA_REF,
    CHANGE_MASK,
    CHANGE_TEXTURE,
    CHANGE_HEIGHT,
    CHANGE_SWAP_RB,
    CHANGES
};
/* The run metrics' compile counts as a client's file reports them: fs_body_compiles in
 * COUNT[0], vs_links in COUNT[1]. A call turns the metrics on (the first with a file of this
 * process, POULSBACK_METRICS, removed at exit), writes a sample and reads it back;
 * compile_counts_end turns them off again for the cases that run unmeasured. */
static char counts_directory[] = "/tmp/poulsback-blitter-metrics-XXXXXX", counts_file[96];
/* The layouts that VS remembers as refused. */
static unsigned refused_layouts(const struct poulsback_vertex_shader *vs)
{
    unsigned count = 0;
    for (unsigned i = 0; vs->refused && i < REFUSED; i++)
        count += vs->refused[i].used;
    return count;
}
static void compile_counts_remove(void)
{
    unlink(counts_file);
    rmdir(counts_directory);
}
static void compile_counts(uint64_t count[2])
{
    static const char *const keys[2] = {"\"fs_body_compiles\":", "\"vs_links\":"};
    static char line[16384], last[16384];
    poulsback_metrics_state = 1;
    if (!counts_file[0]) {
        char base[64];
        CHECK(mkdtemp(counts_directory));
        CHECK(snprintf(base, sizeof(base), "%s/metrics", counts_directory) < (int)sizeof(base));
        CHECK(snprintf(counts_file, sizeof(counts_file), "%s.%ld", base, (long)getpid()) <
              (int)sizeof(counts_file));
        CHECK(!setenv("POULSBACK_METRICS", base, 1) && !atexit(compile_counts_remove));
        poulsback_metrics_bind(NULL, true);
    }
    poulsback_metrics_sample(NULL);
    FILE *samples = fopen(counts_file, "r");
    CHECK(samples);
    last[0] = 0;
    while (samples && fgets(line, sizeof(line), samples))
        memcpy(last, line, sizeof(last));
    CHECK(samples && !fclose(samples));
    for (unsigned k = 0; k < 2; k++) {
        const char *at = strstr(last, keys[k]);
        CHECK(at);
        count[k] = at ? strtoull(at + strlen(keys[k]), NULL, 10) : 0;
    }
}
static void compile_counts_end(void)
{
    poulsback_metrics_state = 0;
}
static void cache_state(unsigned change, float cb[8], struct poulsback_fragment_texture *t,
                        struct poulsback_fragment_state *s)
{
    static const float base[8] = {0, 0, 0, 0, 1.0f, 0.5f, 0.25f, 0.75f};
    memcpy(cb, base, sizeof(base));
    *t = (struct poulsback_fragment_texture){.words = {{0x11221122u, 0x22332233u, 0x33443344u}},
                                             .width = 32,
                                             .height = 32,
                                             .handle = 77};
    *s = (struct poulsback_fragment_state){
        .height = 64,
        .clamped = true,
        .key = {.colormask = 15},
        .isp = {.colormask = 15},
        .feedback = {.depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 7},
        .cb0 = cb,
        .bytes = 8u * 4u,
        .texture = {[0] = t}};
    switch (change) {
    case CHANGE_RED:
        cb[4] = 0.8f;
        break;
    case CHANGE_ALPHA:
        cb[7] = 0.6f;
        break;
    case CHANGE_RANGE:
        cb[5] = 1.5f;
        break;
    case CHANGE_NAN:
        cb[6] = NAN;
        break;
    case CHANGE_CLAMPED:
        s->clamped = false;
        break;
    case CHANGE_FLAT:
        s->flat = true;
        break;
    case CHANGE_BLEND:
    case CHANGE_BLEND_COLOR:
        s->key.blend = 1;
        s->key.rgb_src = s->key.alpha_src = SGX535_FS_CONSTANT_COLOR;
        s->key.rgb_dst = s->key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        s->blend_color = change == CHANGE_BLEND ? 0x80402010u : 0x10204080u;
        break;
    case CHANGE_ALPHA_TEST:
    case CHANGE_ALPHA_REF:
        s->key.alpha_test = 1;
        s->feedback.alpha_func = 4;
        s->feedback.alpha_ref = change == CHANGE_ALPHA_TEST ? 128 : 64;
        break;
    case CHANGE_MASK:
        s->key.colormask = 7;
        s->isp.colormask = 7;
        break;
    case CHANGE_TEXTURE:
        t->words.word[0] = 0x44554455u, t->words.word[2] = 0x55665566u, t->handle = 78;
        break;
    case CHANGE_HEIGHT:
        s->height = 48;
        break;
    case CHANGE_SWAP_RB:
        s->swap_rb = true;
        break;
    }
}
/* An R8G8 target's tile holds R where B is (MONO16 SRCSEL 1 stores the tile word's bits 7:0 and
 * 15:8, as device probes showed): its fragment state swaps the colour mask's and the blend colour's
 * R and B, and every cache form's body puts COLOR0's R in byte 0 and B in byte 2, its pixel
 * otherwise the plain body's. A byte form whose sources keep R in byte 2 (a texel passed through,
 * texel x uniform) has no swapped byte form: that body is the F32 product, one step apart at most
 * in a byte (a uniform's byte beside a texel, fragment.md#rounding), and longer (REPLACE 1 -> 6,
 * texel x uniform 1 -> 10 instructions): the cost of an RG8 target only. */
static uint32_t swap_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                            unsigned dim)
{
    (void)data, (void)sampler, (void)plane, (void)c, (void)dim;
    return UINT32_C(0x815a39c7);
}
static bool swap_pixel(const struct poulsback_frame_fragment *bound, uint32_t *out, bool *discarded)
{
    struct sgx535_sim sim = {0};
    if (!bound || bound->constant_count > 128)
        return false;
    memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
    sim.sample = swap_sample;
    for (unsigned k = 0; k < 16; k++)
        sim.pixel[0].pa[k] = sgx535_sim_bits(0.3f + 0.04f * (float)k);
    if (!sgx535_sim_run(&sim, bound->words,
                        bound->phase2 ? bound->phase2 : bound->instruction_count) ||
        (bound->phase2 && !sim.pixel[0].discarded &&
         !sgx535_sim_run(&sim, bound->words + 2u * bound->phase2,
                         bound->instruction_count - bound->phase2)))
        return false;
    *out = sim.pixel[0].o[0], *discarded = sim.pixel[0].discarded;
    return true;
}
static void rg8_swap(void)
{
    struct poulsback_fragment_state plain, swapped;
    struct pipe_resource target = {.target = PIPE_TEXTURE_2D,
                                   .format = PIPE_FORMAT_R8G8_UNORM,
                                   .width0 = 64,
                                   .height0 = 32,
                                   .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW};
    struct pipe_framebuffer_state fb = {
        .width = 64,
        .height = 32,
        .nr_cbufs = 1,
        .cbufs = {{.texture = &target, .format = PIPE_FORMAT_R8G8_UNORM}}};
    const struct pipe_rasterizer_state raster = {0};
    const struct pipe_depth_stencil_alpha_state depth = {0};
    const struct pipe_blend_state blend = {.rt = {{.colormask = PIPE_MASK_R | PIPE_MASK_A,
                                                   .blend_enable = 1,
                                                   .rgb_func = PIPE_BLEND_ADD,
                                                   .alpha_func = PIPE_BLEND_ADD,
                                                   .rgb_src_factor = PIPE_BLENDFACTOR_CONST_COLOR,
                                                   .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
                                                   .rgb_dst_factor = PIPE_BLENDFACTOR_ZERO,
                                                   .alpha_dst_factor = PIPE_BLENDFACTOR_ZERO}}};
    const struct pipe_blend_color colour = {{0.0f, 0.5f, 1.0f, 0.25f}};
    CHECK(poulsback_fragment_state(&raster, &depth, &blend, &colour,
                                   &(const struct pipe_stencil_ref){0}, &fb, false, &swapped));
    fb.cbufs[0].format = target.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    CHECK(poulsback_fragment_state(&raster, &depth, &blend, &colour,
                                   &(const struct pipe_stencil_ref){0}, &fb, false, &plain));
    CHECK(swapped.swap_rb && !plain.swap_rb);
    CHECK(plain.key.colormask == (PIPE_MASK_R | PIPE_MASK_A) &&
          swapped.key.colormask == (PIPE_MASK_B | PIPE_MASK_A) &&
          swapped.isp.colormask == swapped.key.colormask);
    CHECK(plain.blend_color == 0x400080ffu && swapped.blend_color == 0x40ff8000u);
    CHECK(swapped.key.target == SGX535_FS_TARGET_RGB8);
    CHECK(poulsback_scene_color_swap_rb(PIPE_FORMAT_R8G8_UNORM) &&
          !poulsback_scene_color_swap_rb(PIPE_FORMAT_R8_UNORM) &&
          !poulsback_scene_color_swap_rb(PIPE_FORMAT_B8G8R8A8_UNORM));
    unsigned differing = 0;
    /* the load program too: an R8G8 frame that loads its target writes R where the tile's B is */
    for (unsigned form = 0; form <= CACHE_LOAD; form++) {
        struct poulsback_fragment *f = cache_program(form);
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        struct cache_frame a, b;
        const char *why = NULL;
        uint32_t pa = 0, pb = 0;
        bool da = false, db = false;
        CHECK(f);
        if (!f)
            continue;
        /* clamped, the plain body may iterate COL0 packed (body_packed) where the swapped one,
         * an F32 product, does not: both must draw; their pixels compare unclamped, where both
         * iterate it alike */
        cache_state(CHANGE_SWAP_RB, cb, &t, &s);
        cache_take(poulsback_fragment_draw(f, &s, &why), &b);
        CHECK(b.drawn);
        cache_state(CHANGES, cb, &t, &s);
        s.clamped = false;
        cache_take(poulsback_fragment_draw(f, &s, &why), &a);
        CHECK(a.drawn && swap_pixel(&a.frame, &pa, &da));
        cache_state(CHANGE_SWAP_RB, cb, &t, &s);
        s.clamped = false;
        cache_take(poulsback_fragment_draw(f, &s, &why), &b);
        CHECK(b.drawn && swap_pixel(&b.frame, &pb, &db));
        const uint32_t want = (pa & 0xff00ff00u) | (pa & 0xffu) << 16 | (pa >> 16 & 0xffu);
        /* a texel passed through (REPLACE, the load) is exact; a product one step at most */
        const int slack = form == CACHE_REPLACE || form == CACHE_LOAD ? 0 : 1;
        bool near = true;
        for (unsigned k = 0; k < 32; k += 8) {
            const int d = (int)(pb >> k & 0xffu) - (int)(want >> k & 0xffu);
            near &= d >= -slack && d <= slack;
        }
        if (!near || a.frame.instruction_count != b.frame.instruction_count)
            printf("rg8 swap: form %u: %u instructions %08x, swapped %u instructions %08x\n", form,
                   a.frame.instruction_count, pa, b.frame.instruction_count, pb);
        CHECK(da == db && near);
        differing += pa != pb;
        poulsback_fragment_destroy(f);
    }
    CHECK(differing >= 5u);
    puts("rg8 swap: colour mask, blend colour, and every cache form's and the load's pixel with R "
         "and B exchanged");
}
/* A product of a uniform holding +0.0 folds (sgx535_fs_key zero_uniforms): R = G x u + R of one
 * texel, u at dword 4. Drawn with u +0.0, 0.5, +0.0, -0.0, NaN, +0.0 under one program object,
 * each draw must give what a new object gives for its state (a cached variant of another u is
 * stale), and only +0.0 drops the MAD. */
static struct poulsback_fragment *zero_program(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "zero");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *u =
        nir_load_uniform(&b, 1, 32, zero, .base = 4, .range = 1, .dest_type = nir_type_float32);
    nir_def *out = nir_vec4(
        &b, nir_ffma(&b, nir_channel(&b, &tex->def, 1), u, nir_channel(&b, &tex->def, 0)),
        nir_channel(&b, &tex->def, 1), nir_channel(&b, &tex->def, 2), nir_imm_float(&b, 1.0f));
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "zero uniform");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
static void zero_uniform_draws(void)
{
    static const uint32_t values[] = {0u, 0x3f000000u, 0u, 0x80000000u, 0x7fc00000u, 0u};
    static struct cache_frame got, want;
    struct poulsback_fragment *cached = zero_program();
    uint32_t counts[sizeof(values) / sizeof(values[0])] = {0};
    for (unsigned d = 0; cached && d < sizeof(values) / sizeof(values[0]); d++) {
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        cache_state(CHANGES, cb, &t, &s);
        memcpy(&cb[4], &values[d], 4);
        cache_take(poulsback_fragment_draw(cached, &s, &why), &got);
        struct poulsback_fragment *fresh = zero_program();
        cache_state(CHANGES, cb, &t, &s);
        memcpy(&cb[4], &values[d], 4);
        cache_take(fresh ? poulsback_fragment_draw(fresh, &s, &why) : NULL, &want);
        poulsback_fragment_destroy(fresh);
        CHECK(got.drawn && cache_same(&got, &want));
        counts[d] = got.frame.instruction_count;
    }
    poulsback_fragment_destroy(cached);
    CHECK(counts[0] + 1u == counts[1] && counts[2] == counts[0] && counts[5] == counts[0] &&
          counts[3] == counts[1] && counts[4] == counts[1]);
    printf("zero uniform draws: %u instructions with u +0.0, %u otherwise (-0.0, NaN, 0.5)\n",
           counts[0], counts[1]);
}

/* A colour matrix of one texel's R, G, B by uniforms (sgx535_fs_key color_matrix_f16): mpv's
 * form, the coefficients column-major at dwords 0-8, the offsets at 9-11. */
static struct poulsback_fragment *matrix_program(bool fill)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "matrix");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *rgb[3];
    for (unsigned c = 0; c < 3; c++) {
        nir_def *m[4];
        for (unsigned k = 0; k < 4; k++)
            m[k] = nir_load_uniform(&b, 1, 32, zero, .base = (int)(3u * k + c), .range = 1,
                                    .dest_type = nir_type_float32);
        rgb[c] = m[3];
        for (unsigned k = 0; k < 3; k++)
            rgb[c] = nir_ffma(&b, nir_channel(&b, &tex->def, k), m[k], rgb[c]);
    }
    nir_def *colour = nir_vec4(&b, rgb[0], rgb[1], rgb[2], nir_imm_float(&b, 1.0f));
    if (fill)
        colour = nir_fmul(&b, colour,
                          nir_load_uniform(&b, 4, 32, zero, .base = 12, .range = 4,
                                           .dest_type = nir_type_float32));
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "colour matrix");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
/* Drawn with BT.709's limited-range matrix, the same x 8, BT.709 again and with a NaN offset
 * under one program object: each draw gives what a new object gives for its state, and only the
 * matrices within the F16x2 bound take the shorter body. */
static void color_matrix_draws(void)
{
    static const float bt709[12] = {1.16438356f,  1.16438356f,  1.16438356f, 0.0f,
                                    -0.21324861f, 2.11240179f,  1.79274107f, -0.53290933f,
                                    0.0f,         -0.97294508f, 0.30148267f, -1.13340222f};
    static struct cache_frame got, want;
    struct poulsback_fragment *cached = matrix_program(false);
    uint32_t counts[4] = {0};
    for (unsigned d = 0; cached && d < 4; d++) {
        float cb[8], m[12];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        for (unsigned k = 0; k < 12; k++)
            m[k] = bt709[k] * (d == 1 ? 8.0f : 1.0f);
        if (d == 3)
            m[10] = NAN;
        cache_state(CHANGES, cb, &t, &s);
        s.cb0 = m, s.bytes = sizeof(m);
        cache_take(poulsback_fragment_draw(cached, &s, &why), &got);
        struct poulsback_fragment *fresh = matrix_program(false);
        cache_state(CHANGES, cb, &t, &s);
        s.cb0 = m, s.bytes = sizeof(m);
        cache_take(fresh ? poulsback_fragment_draw(fresh, &s, &why) : NULL, &want);
        poulsback_fragment_destroy(fresh);
        CHECK(got.drawn && cache_same(&got, &want));
        counts[d] = got.frame.instruction_count;
    }
    poulsback_fragment_destroy(cached);
    CHECK(counts[0] < counts[1] && counts[2] == counts[0] && counts[3] == counts[1]);
    printf("colour matrix draws: %u instructions in F16x2 (BT.709), %u in F32 (x 8, NaN)\n",
           counts[0], counts[1]);
}

/* A video player's dithered output (tests/compiler/fs-dither-x8.frag): the colour read at TEX0
 * with alpha one, unit 1's red as the threshold, floor(c * 255 + t + 1/8192) / 255. On an RGB8
 * target (sgx535_fs_alpha_dead) the draw takes the alpha-dead body, which skips the alpha's four
 * instructions and writes the same R, G and B as the BGRA8 target's body, and 1.0's byte in X. */
static struct poulsback_fragment *dither_program(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "dither");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_def *read[2];
    for (unsigned unit = 0; unit < 2; unit++) {
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = unit;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        read[unit] = &tex->def;
    }
    nir_def *c = nir_vector_insert_imm(&b, read[0], nir_imm_float(&b, 1.0f), 3);
    nir_def *t = nir_fadd_imm(&b, nir_channel(&b, read[1], 0), 1.0 / 8192.0);
    nir_def *sum = nir_fadd(&b, nir_fmul_imm(&b, c, 255.0), nir_replicate(&b, t, 4));
    nir_def *v = nir_fmul_imm(&b, nir_ffloor(&b, sum), 1.0 / 255.0);
    nir_store_output(&b, v, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "dither");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
static void dither_alpha_dead(void)
{
    struct poulsback_fragment *f = dither_program();
    uint32_t count[2] = {0}, pixel[2] = {0};
    for (unsigned rgb8 = 0; f && rgb8 < 2; rgb8++) {
        static struct cache_frame got;
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        bool discarded = true;
        cache_state(CHANGES, cb, &t, &s);
        s.texture[1] = &t;
        s.key.target = rgb8 ? SGX535_FS_TARGET_RGB8 : SGX535_FS_TARGET_B8G8R8A8;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        cache_take(bound, &got);
        CHECK(got.drawn && swap_pixel(bound, &pixel[rgb8], &discarded) && !discarded);
        count[rgb8] = got.frame.instruction_count;
    }
    poulsback_fragment_destroy(f);
    CHECK(count[1] + 3u <= count[0] && (pixel[0] & 0xffffffu) == (pixel[1] & 0xffffffu) &&
          pixel[1] >> 24 == 0xffu);
    printf("dither alpha-dead: %u instructions on BGRA8, %u on RGB8, RGB %06x\n", count[0],
           count[1], pixel[0] & 0xffffffu);
}

/* A texel x a uniform colour drawn in four colours in turn on an RGB8 target, one without a +0.0
 * channel and three with one: four bodies (struct reduction), as many as the cache holds, and none
 * for the red that is 1.0 in three of them. All are compiled in the first frame and none after it:
 * the form without the alpha that each was compared with pushes none of them out. */
static void uniform_colour_turns(void)
{
    struct poulsback_fragment *f = cache_program(CACHE_UNIFORM);
    uint64_t start[2], first[2], last[2];
    compile_counts(start);
    for (unsigned frame = 0; frame < 5; frame++) {
        for (unsigned colour = 0; colour < 4; colour++) {
            float cb[8];
            struct poulsback_fragment_texture t;
            struct poulsback_fragment_state s;
            const char *why = NULL;
            cache_state(CHANGES, cb, &t, &s);
            s.key.target = SGX535_FS_TARGET_RGB8;
            if (colour)
                cb[3u + colour] = 0.0f;
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
            CHECK(bound && !why && bound->instruction_count == 1u);
        }
        compile_counts(frame ? last : first);
    }
    compile_counts_end();
    poulsback_fragment_destroy(f);
    CHECK(first[0] > start[0] && last[0] == first[0]);
    printf("uniform colour in turns: %u compiles for four bodies, none after the first frame\n",
           (unsigned)(first[0] - start[0]));
}

/* A colour from a mipmapped texture whose level the program picks, copying its words to
 * temporaries, at an implicit or an explicit LOD, and an alpha of all four channels of a texel at
 * coordinates of the shader's own. An opaque target's program has no use for that texel: it must
 * not land in what the other read holds. */
static uint32_t chain_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                             unsigned dim)
{
    (void)data, (void)plane, (void)c, (void)dim;
    return sampler ? UINT32_C(0x40306080) : UINT32_C(0x815a39c7);
}
static void dead_read_before_chain(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned lod = 0; lod < 2; lod++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "dead read");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *uv = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
        nir_def *scale =
            nir_load_uniform(&b, 2, 32, zero, .base = 4, .range = 2, .dest_type = nir_type_float32);
        nir_def *texel[2];
        for (unsigned unit = 0; unit < 2; unit++) {
            const bool level = unit && lod;
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, level ? 2 : 1);
            tex->op = level ? nir_texop_txl : nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->coord_components = 2;
            tex->dest_type = nir_type_float32;
            tex->texture_index = tex->sampler_index = unit;
            tex->src[0] =
                nir_tex_src_for_ssa(nir_tex_src_coord, unit ? uv : nir_fmul(&b, uv, scale));
            if (level)
                tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_channel(&b, uv, 0));
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            texel[unit] = &tex->def;
        }
        nir_def *out = nir_vector_insert_imm(
            &b, texel[1], nir_fdot4(&b, texel[0], nir_imm_vec4(&b, 0.25f, 0.125f, 0.5f, 0.0625f)),
            3);
        nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "dead read");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        for (unsigned opaque = 0; opaque < 2; opaque++) {
            float cb[8];
            struct poulsback_fragment_texture t, chain;
            struct poulsback_fragment_state s;
            cache_state(CHANGES, cb, &t, &s);
            for (uint32_t w = 0; w < 3; w++)
                t.words.word[w] = 0x7e000000u | w;
            chain = t;
            chain.form.linear = chain.form.stride_mip_linear = 1;
            chain.form.stride_levels = 5;
            chain.lod[3] = 4.0f;
            for (uint32_t k = 0; k < 5u; k++)
                for (uint32_t w = 0; w < 3; w++)
                    chain.level_words[k][0].word[w] = 0x7e000010u | w;
            s.texture[1] = &chain;
            s.key.target = opaque ? SGX535_FS_TARGET_RGB8 : SGX535_FS_TARGET_B8G8R8A8;
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
            CHECK(bound && !why && !bound->phase2);
            struct sgx535_sim sim = {.sample = chain_sample};
            memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
            for (unsigned p = 0; p < 4; p++)
                for (unsigned k = 0; k < 16; k++)
                    sim.pixel[p].pa[k] =
                        sgx535_sim_bits(0.3f + 0.04f * (float)k + 0.01f * (float)p);
            CHECK(sgx535_sim_run(&sim, bound->words, bound->instruction_count));
            for (unsigned p = 0; p < 4; p++)
                CHECK((sim.pixel[p].o[0] & 0xffffffu) == 0x306080u);
        }
        poulsback_fragment_destroy(f);
    }
}

/* A page's pass, a texel through a mat4 at dwords 4 to 19 and an opacity at 20, both uniform. */
static struct poulsback_fragment *matrix_pass(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "matrix pass");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *sum = NULL;
    for (unsigned c = 0; c < 4; c++) {
        nir_def *column = nir_load_uniform(&b, 4, 32, zero, .base = (int)(4u + 4u * c), .range = 4,
                                           .dest_type = nir_type_float32);
        nir_def *term = nir_fmul(&b, column, nir_channel(&b, &tex->def, c));
        sum = c ? nir_fadd(&b, sum, term) : term;
    }
    nir_def *out = nir_fmul(
        &b, sum,
        nir_load_uniform(&b, 1, 32, zero, .base = 20, .range = 1, .dest_type = nir_type_float32));
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "matrix pass");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
/* Draws F's pass with the 0s and 1s in ONES (bit 4 c + r: 1.0) but for one of 0.5 at HALF (16:
 * none). Its instructions, and its pixel. */
static uint32_t matrix_draw(struct poulsback_fragment *f, unsigned ones, unsigned half,
                            float opacity, uint32_t *pixel)
{
    float cb[24] = {0}, unused[8];
    struct poulsback_fragment_texture t;
    struct poulsback_fragment_state s;
    const char *why = NULL;
    bool discarded = true;
    cache_state(CHANGES, unused, &t, &s);
    s.cb0 = cb, s.bytes = sizeof(cb);
    for (unsigned k = 0; k < 16; k++)
        cb[4u + k] = k == half ? 0.5f : (float)(ones >> k & 1u);
    cb[20] = opacity;
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
    CHECK(bound && !why && swap_pixel(bound, pixel, &discarded) && !discarded);
    return bound ? bound->instruction_count : 0;
}
/* The compiles that draws of many uniform values cost one program (struct reduction). Every pixel
 * is within a step of the one a new program draws. */
static void colour_matrix_turns(void)
{
    enum { IDENTITY = 0x8421, RED_BLUE = 0x8124, FADE = 65, OTHERS = 96 };
    static uint32_t pixel[2][OTHERS];
    uint64_t start[2], first[2], last[2];
    uint32_t most[2] = {0}, fresh;
    /* two layers of a page, each with its matrix, fade in and out: the opacity passes 0 and 1 */
    struct poulsback_fragment *f = matrix_pass(), *n;
    compile_counts(start);
    for (unsigned k = 0; k < FADE; k++) {
        for (unsigned m = 0; m < 2; m++) {
            const uint32_t count = matrix_draw(f, m ? RED_BLUE : IDENTITY, 16,
                                               (float)(k > 32 ? 64 - k : k) / 32.0f, &pixel[m][k]);
            most[m] = count > most[m] ? count : most[m];
        }
        if (!k)
            compile_counts(first);
    }
    compile_counts(last);
    poulsback_fragment_destroy(f);
    for (unsigned k = 0; k < 2 * FADE; k++) {
        n = matrix_pass();
        matrix_draw(n, k & 1u ? RED_BLUE : IDENTITY, 16,
                    (float)(k / 2 > 32 ? 64 - k / 2 : k / 2) / 32.0f, &fresh);
        poulsback_fragment_destroy(n);
        CHECK(fresh == pixel[k & 1u][k / 2]);
    }
    CHECK(most[0] == 1u && most[1] <= 10u && first[0] > start[0] && last[0] == first[0]);
    printf("colour matrix in turns: %u and %u instructions, %u compiles in the first frame of a "
           "fade and %u after it\n",
           most[0], most[1], (unsigned)(first[0] - start[0]), (unsigned)(last[0] - first[0]));

    /* a matrix that is another one in every draw */
    f = matrix_pass();
    compile_counts(start);
    for (unsigned round = 0; round < 2; round++) {
        for (unsigned k = 0; k < OTHERS; k++)
            matrix_draw(f, k * 40503u & 0xffffu, k % 17u, 0.75f, &pixel[round][k]);
        compile_counts(round ? last : first);
    }
    compile_counts_end();
    poulsback_fragment_destroy(f);
    /* the whole program and three reductions */
    CHECK(first[0] - start[0] <= 4u && last[0] == first[0]);
    for (unsigned k = 0; k < OTHERS; k++) {
        n = matrix_pass();
        matrix_draw(n, k * 40503u & 0xffffu, k % 17u, 0.75f, &fresh);
        poulsback_fragment_destroy(n);
        for (unsigned c = 0; c < 32; c += 8) {
            const int d = (int)(pixel[0][k] >> c & 0xffu) - (int)(fresh >> c & 0xffu);
            CHECK(d >= -1 && d <= 1);
        }
        CHECK(pixel[0][k] == pixel[1][k]);
    }
    printf("colour matrix, new in every draw: %u compiles for %u draws, %u for them again\n",
           (unsigned)(first[0] - start[0]), OTHERS, (unsigned)(last[0] - first[0]));
}

/* GL_FOG after the colour, as Mesa 26.2.4's st_nir_lower_fog gives it (fog_result): FOGC an F32
 * varying, f = sat(FOGC p.x + p.y) (LINEAR), sat(exp2(-(FOGC p.z))) (EXP) or
 * sat(exp2(-(FOGC p.w)^2)) (EXP2), RGB = ffma(C, f, F (1 - f)), the alpha C's. Mode 3 is
 * LINEAR as a GLSL program writes it, RGB = mix(F, C, f). */
static nir_def *fog_colour(nir_builder *b, nir_def *bary, nir_def *color, unsigned mode)
{
    nir_def *zero = nir_imm_int(b, 0);
    nir_def *fogc = nir_load_interpolated_input(
        b, 1, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_FOGC, .num_slots = 1});
    nir_def *params =
        nir_load_uniform(b, 4, 32, zero, .base = 8, .range = 4, .dest_type = nir_type_float32);
    nir_def *fog =
        nir_load_uniform(b, 4, 32, zero, .base = 12, .range = 4, .dest_type = nir_type_float32);
    nir_def *f;
    if (mode % 3u == 0)
        f = nir_ffma_weak(b, fogc, nir_channel(b, params, 0), nir_channel(b, params, 1));
    else {
        f = nir_fmul(b, fogc, nir_channel(b, params, mode == 1 ? 2 : 3));
        if (mode == 2)
            f = nir_fmul(b, f, f);
        f = nir_fexp2(b, nir_fneg(b, f));
    }
    f = nir_fsat(b, f);
    nir_def *rgb = mode == 3
                       ? nir_flrp(b, fog, color, nir_replicate(b, f, 4))
                       : nir_ffma_weak(b, color, f, nir_fmul(b, fog, nir_fsub_imm(b, 1.0, f)));
    return nir_vector_insert_imm(b, rgb, nir_channel(b, color, 3), 3);
}

/* A lit wall: texel (ambient + light map x diffuse), with GLOW a third texel x its own colour on
 * top, and an alpha of the texel's x a scalar. LIT is without the light map: texel x diffuse +
 * ambient, and TINT with the glow in place of the ambient, texel x diffuse + glow x its colour;
 * FILL is (texel x diffuse + ambient) x the glow's colour. BIAS is texel x diffuse and adds the
 * dword after the ambient to the alpha, 1.0.
 * Three vec3 uniforms at dwords 4, 8 and 12; the scalar is the fourth dword of the last one, where
 * a linker packs it. FOG and LIGHT_FOG are texel x a light, and x the light map too, under a
 * GLSL program's linear fog, with the texel's alpha. */
enum wall { WALL, GLOW, LIT, TINT, FILL, BIAS, FOG, LIGHT_FOG };
static const uint8_t wall_units[] = {3, 7, 1, 5, 1, 1, 1, 3};
static struct poulsback_fragment *wall_program(enum wall wall)
{
    static const nir_shader_compiler_options options = {0};
    const bool glow = wall == GLOW;
    const uint8_t units = wall_units[wall];
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "wall");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *texel[3] = {NULL}, *colour[3];
    for (unsigned unit = 0; unit < 3; unit++) {
        if (!(units >> unit & 1u))
            continue;
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = unit;
        tex->src[0] = nir_tex_src_for_ssa(
            nir_tex_src_coord,
            nir_load_interpolated_input(
                &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
                .io_semantics = {.location = VARYING_SLOT_TEX0 + unit, .num_slots = 1}));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        texel[unit] = &tex->def;
    }
    for (unsigned c = 0; c < 3; c++)
        colour[c] = nir_load_uniform(&b, 3, 32, zero, .base = (int)(4u + 4u * c), .range = 3,
                                     .dest_type = nir_type_float32);
    nir_def *scalar = nir_load_uniform(&b, 1, 32, zero, .base = glow || wall == FILL ? 15 : 11,
                                       .range = 1, .dest_type = nir_type_float32);
    nir_def *surface = nir_trim_vector(&b, texel[0], 3), *rgb;
    if (wall == LIT)
        rgb = nir_fadd(&b, nir_fmul(&b, surface, colour[1]), colour[0]);
    else if (wall == TINT)
        rgb = nir_ffma_weak(&b, surface, colour[1],
                            nir_fmul(&b, nir_trim_vector(&b, texel[2], 3), colour[2]));
    else if (wall == BIAS)
        rgb = nir_fmul(&b, surface, colour[1]);
    else if (wall == FILL)
        rgb = nir_fmul(&b, nir_fadd(&b, nir_fmul(&b, surface, colour[1]), colour[0]), colour[2]);
    else if (wall >= FOG)
        rgb = nir_fmul(
            &b, wall == FOG ? surface : nir_fmul(&b, surface, nir_trim_vector(&b, texel[1], 3)),
            colour[0]);
    else
        rgb = nir_fmul(
            &b, surface,
            nir_fadd(&b, nir_fmul(&b, nir_trim_vector(&b, texel[1], 3), colour[1]), colour[0]));
    if (glow)
        rgb = nir_fadd(&b, rgb, nir_fmul(&b, nir_trim_vector(&b, texel[2], 3), colour[2]));
    nir_def *alpha = nir_channel(&b, texel[0], 3);
    if (wall < FOG)
        alpha = nir_fmul(&b, alpha, scalar);
    if (wall == BIAS)
        alpha = nir_fadd(&b, alpha,
                         nir_load_uniform(&b, 1, 32, zero, .base = 7, .range = 1,
                                          .dest_type = nir_type_float32));
    nir_def *out = nir_vector_insert_imm(&b, nir_pad_vector(&b, rgb, 4), alpha, 3);
    nir_store_output(&b, wall < FOG ? out : fog_colour(&b, bary, out, 3), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "wall");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
/* Draws F's wall with the values AMBIENT, DIFFUSE and GLOW and with ALPHA over random texels, into
 * a WINDOW without alpha. In the walls under fog the values are the light, the fog's parameters and
 * its colour. Its instructions; *WORST: the largest distance of a byte from the exact value, in
 * steps. */
static uint32_t wall_draw(struct poulsback_fragment *f, enum wall wall, const float value[3][3],
                          float alpha, bool window, unsigned *worst)
{
    static uint32_t seed = 1;
    const bool glow = wall == GLOW;
    float cb[16] = {0}, unused[8];
    struct poulsback_fragment_texture t[3];
    struct poulsback_fragment_state s;
    const char *why = NULL;
    cache_state(CHANGES, unused, &t[0], &s);
    s.key.target = window ? SGX535_FS_TARGET_RGB8 : s.key.target;
    s.cb0 = cb, s.bytes = sizeof(cb);
    for (unsigned k = 0; k < 3; k++) { /* told apart by their first word */
        t[k] = t[0], t[k].words.word[0] = 0x11221122u + k;
        s.texture[k] = &t[k];
    }
    for (unsigned k = 0; k < 9; k++)
        cb[4u + k / 3u * 4u + k % 3u] = value[k / 3u][k % 3u];
    cb[glow || wall == FILL ? 15 : 11] = alpha;
    if (wall == BIAS)
        cb[7] = 1.0f;
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
    CHECK(bound && !why && !bound->phase2);
    for (unsigned round = 0; bound && round < 64; round++) {
        struct sgx535_sim sim = {0};
        uint32_t texel[3];
        const float fogc = (float)(round % 16u) / 16.0f;
        for (unsigned k = 0; k < 12; k++) {
            seed = seed * 1103515245u + 12345u;
            const uint32_t x = seed >> 16;
            const uint8_t byte = (uint8_t)(x & 7u ? x >> 4 : x & 8u ? 255u : 0u);
            memcpy((uint8_t *)texel + k, &byte, 1);
        }
        memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
        for (uint32_t k = 0, pa = 0; k < bound->iteration_count; k++) {
            const bool read = bound->texture_mask >> k & 1u;
            CHECK(read || wall >= FOG);
            sim.pixel[0].pa[pa] = read ? texel[(bound->texture[k].word[0] - 0x11221122u) % 3u]
                                       : sgx535_sim_bits(fogc);
            pa += read ? 1u : (bound->iteration[k] >> 22 & 3u) + 1u; /* the fog's dwords */
        }
        CHECK(sgx535_sim_run(&sim, bound->words, bound->instruction_count));
        for (unsigned c = 0; c < (window ? 3u : 4u); c++) { /* R is byte 2 */
            const unsigned at = c == 3 ? 24u : 16u - 8u * c;
            double v = (texel[0] >> at & 0xffu) / 255.0;
            if (c == 3)
                v = v * (wall < FOG ? (double)alpha : 1.0) + (wall == BIAS ? 1.0 : 0.0);
            else if (wall >= FOG) {
                const double x = (double)fogc * (double)value[1][0] + (double)value[1][1],
                             f = fmin(fmax(x, 0.0), 1.0);
                v *= (wall == FOG ? 1.0 : (texel[1] >> at & 0xffu) / 255.0) * (double)value[0][c];
                v = v * f + (double)value[2][c] * (1.0 - f);
            } else if (wall == BIAS)
                v *= (double)value[1][c];
            else if (wall == FILL)
                v = (v * (double)value[1][c] + (double)value[0][c]) * (double)value[2][c];
            else if (wall == TINT)
                v = v * (double)value[1][c] +
                    (texel[2] >> at & 0xffu) / 255.0 * (double)value[2][c];
            else if (wall == LIT)
                v = v * (double)value[1][c] + (double)value[0][c];
            else
                v = v * ((double)value[0][c] +
                         (texel[1] >> at & 0xffu) / 255.0 * (double)value[1][c]) +
                    (glow ? (texel[2] >> at & 0xffu) / 255.0 * (double)value[2][c] : 0.0);
            v = v > 0.0 ? fmin(v, 1.0) : 0.0; /* a NaN packs to 0 */
            const long d = (long)(sim.pixel[0].o[0] >> at & 0xffu) - lrint(v * 255.0);
            *worst = MAX2(*worst, (unsigned)labs(d));
        }
    }
    return bound ? bound->instruction_count : 0;
}
/* A light colour of 1.0 in front of a scalar that is a colour's alpha: the wall takes bytes, also
 * where the colour fades, and a fade that passes 1.0 channel by channel costs no program for each
 * mix of 1.0 and less. */
static void wall_colours(void)
{
    enum { FADE = 64 };
    static const float level[] = {1.0f, 0.75f, 0.0f, 1.5f, -0.5f, NAN};
    for (enum wall glow = WALL; glow <= GLOW; glow++) {
        float value[3][3] = {{0, 0, 0}, {1, 1, 1}, {1, 1, 1}};
        struct poulsback_fragment *f = wall_program(glow);
        unsigned worst = 0, exact = 0;
        uint64_t start[2], first[2], last[2];
        CHECK(wall_draw(f, glow, value, 1.0f, true, &exact) == 1u + glow && exact <= glow);
        value[1][0] = 0.9f, value[1][1] = 0.8f, value[1][2] = 0.7f;
        const uint32_t dim = wall_draw(f, glow, value, 1.0f, true, &worst);
        CHECK(glow ? dim <= 17u : dim == 2u);
        CHECK(worst <= 2);
        poulsback_fragment_destroy(f);

        /* A colour in range and then one with two channels past 1.0, on one program. The whole
         * program's uniform colour is the alpha alone, which stays in range. */
        f = wall_program(glow);
        for (unsigned c = 0; c < 3; c++)
            value[1][c] = 0.5f;
        wall_draw(f, glow, value, 0.5f, false, &worst);
        value[1][0] = value[1][1] = 4.0f;
        wall_draw(f, glow, value, 0.5f, false, &worst);
        CHECK(worst <= 2);
        poulsback_fragment_destroy(f);

        /* the fade: down channel by channel and up again, twice */
        f = wall_program(glow);
        for (unsigned round = 0; round < 2; round++) {
            compile_counts(round ? first : start);
            for (unsigned k = 0; k < FADE; k++) {
                for (unsigned c = 0; c < 3; c++) {
                    const int down = (int)(k < FADE / 2 ? k : FADE - k) - 8 * (int)c;
                    value[1][c] = 1.0f - (float)MAX2(down, 0) / 40.0f;
                }
                const uint32_t n = wall_draw(f, glow, value, 1.0f, true, &worst);
                CHECK(glow || n <= 2u);
            }
        }
        compile_counts(last);
        printf("wall%s, a fade: %u compiles in its first turn, %u in the second, %u steps off\n",
               glow ? " with glow" : "", (unsigned)(first[0] - start[0]),
               (unsigned)(last[0] - first[0]), worst);
        /* two forms, each with the alpha and without */
        CHECK(worst <= 2 && last[0] == first[0] && (glow || first[0] - start[0] <= 4u));
        poulsback_fragment_destroy(f);

        /* every mix of values, on one program in turns: no form left over from other values */
        f = wall_program(glow);
        worst = 0;
        for (unsigned k = 0; k < 6 * 6 * 6 * 2 * 3; k++) {
            const unsigned ambient = k / 216u % 2u, a = k / 432u;
            for (unsigned c = 0; c < 3; c++) {
                value[0][c] = ambient ? 0.25f : 0.0f;
                value[1][c] = level[(k / (c == 0 ? 1u : c == 1 ? 6u : 36u)) % 6u];
                value[2][c] = level[(k * 7u + c * 5u) % 11u % 6u];
            }
            wall_draw(f, glow, value, a == 0 ? 1.0f : a == 1 ? 0.5f : 0.0f, k & 1u, &worst);
        }
        CHECK(worst <= 2);
        printf("wall%s, 1296 mixes of values: %u steps off\n", glow ? " with glow" : "", worst);
        poulsback_fragment_destroy(f);
    }
    compile_counts_end();
}

/* Draws F, a matrix_program(), with the colour matrix M and the fill colour FILL. Its instructions;
 * *WORST: the largest distance of a byte from the exact value, in steps. */
static uint32_t filled_matrix_draw(struct poulsback_fragment *f, const float m[12],
                                   const float fill[4], unsigned *worst)
{
    static uint32_t seed = 1;
    float cb[16], unused[8];
    struct poulsback_fragment_texture t;
    struct poulsback_fragment_state s;
    const char *why = NULL;
    cache_state(CHANGES, unused, &t, &s);
    memcpy(cb, m, 12 * sizeof(float));
    memcpy(cb + 12, fill, 4 * sizeof(float));
    s.cb0 = cb, s.bytes = sizeof(cb);
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
    CHECK(bound && !why && !bound->phase2 && bound->iteration_count == 1 &&
          bound->texture_mask == 1);
    for (unsigned round = 0; bound && round < 32; round++) {
        struct sgx535_sim sim = {0};
        seed = seed * 1103515245u + 12345u;
        const uint32_t texel = seed ^ seed >> 13;
        memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
        sim.pixel[0].pa[0] = texel;
        CHECK(sgx535_sim_run(&sim, bound->words, bound->instruction_count));
        for (unsigned c = 0; c < 4; c++) { /* R is byte 2 */
            double v = c == 3 ? 1.0 : (double)m[9 + c];
            for (unsigned k = 0; c < 3 && k < 3; k++)
                v += (texel >> (16u - 8u * k) & 0xffu) / 255.0 * (double)m[3u * k + c];
            v = fmin(fmax(v * (double)fill[c], 0.0), 1.0);
            const unsigned at = c == 3 ? 24u : 16u - 8u * c;
            const long d = (long)(sim.pixel[0].o[0] >> at & 0xffu) - lrint(v * 255.0);
            *worst = MAX2(*worst, (unsigned)labs(d));
        }
    }
    return bound ? bound->instruction_count : 0;
}
/* Video through its matrix and a fill colour, which bytes cannot take as the matrix in front of it
 * is none: a fill of 1.0 leaves the matrix alone, and a fade of all channels together costs one
 * form more, once. */
static void filled_matrix(void)
{
    enum { FADE = 64 };
    static const float matrix[12] = {1.164f, 1.164f,  1.164f, 0.0f,    -0.392f, 2.017f,
                                     1.596f, -0.813f, 0.0f,   -0.874f, 0.532f,  -1.086f};
    static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    struct poulsback_fragment *f = matrix_program(false);
    unsigned worst = 0;
    uint64_t start[2], first[2], last[2];
    const uint32_t alone = filled_matrix_draw(f, matrix, white, &worst);
    poulsback_fragment_destroy(f);
    f = matrix_program(true);
    CHECK(filled_matrix_draw(f, matrix, white, &worst) == alone);
    poulsback_fragment_destroy(f);
    f = matrix_program(true);
    for (unsigned round = 0; round < 2; round++) {
        compile_counts(round ? first : start);
        for (unsigned k = 0; k < FADE; k++) {
            const float x = 1.0f - (float)(k < FADE / 2 ? k : FADE - k) / (float)FADE;
            const uint32_t n = filled_matrix_draw(f, matrix, (const float[4]){x, x, x, x}, &worst);
            CHECK(k ? n > alone : n == alone);
        }
    }
    compile_counts(last);
    printf("matrix x fill: %u instructions as without the fill, a fade: %u compiles in its first "
           "turn, %u in the second, %u steps off\n",
           alone, (unsigned)(first[0] - start[0]), (unsigned)(last[0] - first[0]), worst);
    CHECK(worst <= 1 && last[0] == first[0] && first[0] - start[0] <= 3u);
    poulsback_fragment_destroy(f);
    compile_counts_end();
}

/* A colour that leaves 1.0 as the factor in a sum: x * 1.0 + y takes the instruction that x * u + y
 * does, so its 1.0 asks for no program, and the fade compiles nothing after its first draw. */
static void summed_ones(void)
{
    /* too large for the F16x2 matrix; the third column is the colour */
    static const float matrix[12] = {40.0f, -2.0f, 3.0f, 5.0f, 30.0f, -2.0f,
                                     0.0f,  0.0f,  0.0f, 0.5f, 0.25f, -0.125f};
    struct poulsback_fragment *f = matrix_program(false);
    unsigned worst = 0;
    uint32_t length = 0;
    uint64_t first[2], last[2];
    for (unsigned k = 0; k < 32; k++) {
        const float x = 1.0f - (float)k / 40.0f;
        float m[12];
        memcpy(m, matrix, sizeof(m));
        m[6] = x, m[7] = k & 1u ? 1.0f : x, m[8] = k & 2u ? 1.0f : x;
        const uint32_t n =
            filled_matrix_draw(f, m, (const float[4]){1.0f, 1.0f, 1.0f, 1.0f}, &worst);
        CHECK(!k || n == length);
        length = n;
        compile_counts(k ? last : first);
    }
    printf("a summed colour that leaves 1.0: %u compiles after the first draw, %u steps off\n",
           (unsigned)(last[0] - first[0]), worst);
    CHECK(worst <= 1 && last[0] == first[0]);
    poulsback_fragment_destroy(f);
    compile_counts_end();
}

/* A light that bytes cannot take, as one channel is above 1.0 or adds an ambient: in the F32
 * program each 1.0 alone saves its product. */
static void lit_ones(void)
{
    static const float ambient[2][3] = {{0, 0, 0}, {0, 0.25f, 0}}, blue[2] = {1.5f, 0.8f};
    for (unsigned k = 0; k < 2; k++) {
        struct poulsback_fragment *f = wall_program(LIT);
        float value[3][3] = {{ambient[k][0], ambient[k][1], ambient[k][2]}, {0.9f, 0.9f, blue[k]}};
        unsigned worst = 0;
        const uint32_t dim = wall_draw(f, LIT, value, 1.0f, true, &worst);
        value[1][0] = 1.0f;
        CHECK(wall_draw(f, LIT, value, 1.0f, true, &worst) < dim && worst <= 1);
        poulsback_fragment_destroy(f);
    }
}

/* A new program WALL takes no more instructions for VALUE than for PLAIN, the same state with less
 * than 1.0 in place of each 1.0, into a WINDOW without alpha or a target with it. Where each 1.0
 * SAVES its product, fewer. Those of PLAIN. */
static uint32_t wall_no_longer(enum wall wall, const float value[3][3], const float plain[3][3],
                               float alpha, bool window, bool saves, const char *what)
{
    uint32_t n[2];
    unsigned worst = 0;
    for (unsigned k = 0; k < 2; k++) {
        struct poulsback_fragment *f = wall_program(wall);
        n[k] = wall_draw(f, wall, k ? plain : value, alpha, window, &worst);
        poulsback_fragment_destroy(f);
    }
    printf("wall, %s: %u instructions, without the 1.0 %u, %u steps off\n", what, n[0], n[1],
           worst);
    CHECK(n[0] + saves <= n[1] && worst <= 2);
    return n[1];
}
/* A folded 1.0 or 0 leaves a colour its byte form. */
static void wall_folds(void)
{
    /* a fog channel or a light channel of 0 or 1.0 is folded, and the fog's shape is gone: the form
     * then finds a uniform colour in the fog's dwords */
    static const float fogs[][3] = {{0.5f, 0.31f, 1.0f}, {0, 0, 0}, {1, 1, 1}, {0, 1, 1}},
                       lights[][3] = {{1, 1, 1}, {0.5f, 1.0f, 0.5f}, {0.5f, 0.0f, 0.5f}};
    for (enum wall wall = FOG; wall <= LIGHT_FOG; wall++)
        for (unsigned k = 0; k < ARRAY_SIZE(fogs) * ARRAY_SIZE(lights); k++) {
            float value[3][3] = {{0}, {-1.25f, 1.125f, 0}}, plain[3][3];
            memcpy(value[0], lights[k / ARRAY_SIZE(fogs)], sizeof(value[0]));
            memcpy(value[2], fogs[k % ARRAY_SIZE(fogs)], sizeof(value[2]));
            memcpy(plain, value, sizeof(plain));
            for (unsigned c = 0; c < 3; c++)
                plain[0][c] = 0.5f, plain[2][c] = 0.31f;
            /* the light in one instruction or two, and the fog in four */
            CHECK(wall_no_longer(wall, value, plain, 1.0f, true, false,
                                 wall == FOG ? "fog" : "light map and fog") ==
                  5u + (wall == LIGHT_FOG));
        }
    /* two uniform colours, where the 1.0 of one leaves bytes to the other */
    wall_no_longer(TINT, (const float[3][3]){{0}, {1, 1, 0.75f}, {1, 1, 1}},
                   (const float[3][3]){{0}, {0.9f, 0.9f, 0.75f}, {1, 1, 1}}, 1.0f, true, false,
                   "a tint beside glow");
    wall_no_longer(TINT, (const float[3][3]){{0}, {1, 1, 0.75f}, {0, 0, 0}},
                   (const float[3][3]){{0}, {0.9f, 0.9f, 0.75f}, {0, 0, 0}}, 1.0f, true, false,
                   "a tint, no glow");
    /* an alpha of 0 that the window does not read changes nothing in that */
    wall_no_longer(TINT, (const float[3][3]){{0}, {1, 1, 0.75f}, {1, 1, 1}},
                   (const float[3][3]){{0}, {0.9f, 0.9f, 0.75f}, {1, 1, 1}}, 0.0f, true, false,
                   "a tint, alpha 0");
    wall_no_longer(FILL, (const float[3][3]){{0}, {1, 1, 1}, {1, 1, 0.75f}},
                   (const float[3][3]){{0}, {1, 1, 1}, {0.9f, 0.9f, 0.75f}}, 1.0f, true, false,
                   "a tint behind a light");
    /* The whole program has no uniform colour, as two add up to the alpha. The form has one, though
     * its alpha is no byte sum: the window does not read that. */
    struct poulsback_fragment *f = wall_program(BIAS);
    unsigned worst = 0;
    CHECK(wall_draw(f, BIAS, (const float[3][3]){{0}, {0.5f, 0.5f, 0.5f}, {0}}, 0.5f, true,
                    &worst) == 1 &&
          worst <= 1);
    poulsback_fragment_destroy(f);
    /* the glow's colour is the one that the form looks at: past 1.0 it leaves bytes, on the same
     * program too */
    f = wall_program(TINT);
    float value[3][3] = {{0}, {1, 1, 1}, {0.5f, 0.5f, 0.5f}};
    worst = 0;
    const uint32_t bytes = wall_draw(f, TINT, value, 1.0f, true, &worst);
    value[2][0] = 1.5f;
    CHECK(wall_draw(f, TINT, value, 1.0f, true, &worst) > bytes && worst <= 2);
    poulsback_fragment_destroy(f);
    /* A colour out of range is F32, where each 1.0 saves a product. One of 0 in every channel
     * leaves no uniform colour, and the whole program is the shortest. */
    uint32_t n[3];
    for (unsigned k = 0; k < 3; k++) {
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        f = cache_program(CACHE_UNIFORM);
        cache_state(CHANGE_RANGE, cb, &t, &s);
        cb[4] = k ? 0.9f : 1.0f;
        if (k == 2)
            memset(cb + 4, 0, 4 * sizeof(float));
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why);
        n[k] = bound->instruction_count;
        poulsback_fragment_destroy(f);
    }
    CHECK(n[0] < n[1] && n[2] == 1);
    /* a channel of 0 is folded and leaves F32, where each 1.0 saves a product */
    for (enum wall wall = WALL; wall <= LIT; wall += LIT)
        wall_no_longer(wall, (const float[3][3]){{0}, {1, 0, 1}, {0}},
                       (const float[3][3]){{0}, {0.9f, 0, 0.9f}, {0}}, 1.0f, true, true,
                       "a light with a 0");
    /* so does an alpha of 0 that the target has */
    wall_no_longer(LIT, (const float[3][3]){{0}, {1, 1, 1}, {0}},
                   (const float[3][3]){{0}, {0.9f, 0.9f, 0.9f}, {0}}, 0.0f, false, true,
                   "a light, alpha 0");
    /* beside a glow that keeps its colour the 1.0s of a tint make room for that one in bytes */
    wall_no_longer(TINT, (const float[3][3]){{0}, {1, 1, 1}, {0.5f, 0.5f, 0.5f}},
                   (const float[3][3]){{0}, {0.9f, 0.9f, 0.9f}, {0.5f, 0.5f, 0.5f}}, 0.0f, true,
                   true, "a tint of 1.0, alpha 0, dim glow");
}

static void fragment_cache_one_change(void)
{
    unsigned checked = 0;
    for (unsigned form = 0; form <= CACHE_LOAD; form++) {
        struct poulsback_fragment *cached = cache_program(form);
        struct cache_frame before = {.drawn = false};
        for (unsigned change = 0; cached && change < CHANGES; change++) {
            /* base, the change, base again, the change again: each against a fresh program */
            for (unsigned step = 0; step < 4; step++) {
                const unsigned at = step & 1u ? change : CHANGES;
                float cb[8];
                struct poulsback_fragment_texture t;
                struct poulsback_fragment_state s;
                struct cache_frame got, want;
                const char *why = NULL;
                cache_state(at, cb, &t, &s);
                cache_take(poulsback_fragment_draw(cached, &s, &why), &got);
                struct poulsback_fragment *fresh = cache_program(form);
                cache_state(at, cb, &t, &s);
                cache_take(poulsback_fragment_draw(fresh, &s, &why), &want);
                poulsback_fragment_destroy(fresh);
                if (!cache_same(&got, &want))
                    fprintf(stderr, "fragment cache: form %u change %u step %u differs\n", form,
                            change, step);
                CHECK(cache_same(&got, &want));
                /* a new state or word is a new generation */
                CHECK(!got.drawn || !before.drawn || cache_same(&got, &before) ||
                      got.frame.generation != before.frame.generation);
                before = got;
                checked++;
            }
        }
        poulsback_fragment_destroy(cached);
    }
    CHECK(checked == 4u * CHANGES * (CACHE_LOAD + 1u));
}

/* COL0 as one U8 dword from the vertex's BASE colour (V0): a clamped smooth colour that is the
 * first varying and is combined with the texel through the byte forms (a SOP2) iterates packed,
 * and the texture coordinate after it is TC0; unclamped, alone (a MOV), with arithmetic on it or
 * followed by an issue other than a texture read (a varying it discards by), it stays four F32
 * words in TC0: only the smooth V0 + texture reads layout is proven on the devices. A FLAT one
 * packs the other way round: alone, of filled triangles, with no issue after it (a texel, the alpha
 * test's or the stencil punch-through's ZABS). */
static void packed_col0_draws(void)
{
    static const struct {
        unsigned form, change;
        bool base;
        uint32_t instructions, texel_tc;
        bool flat, stencil_pt;
        uint8_t object;
    } cases[] = {
        {CACHE_COL0, CHANGES, true, 1, 0},
        {CACHE_COL0, CHANGE_FLAT, false, 0, 1},
        {CACHE_COL0, CHANGE_CLAMPED, false, 0, 1},
        {CACHE_COL0, CHANGE_ALPHA_TEST, true, 5, 0},
        {CACHE_COL0_ALONE, CHANGES, false, 2, 0},
        {CACHE_COL0_F32, CHANGES, false, 0, 0},
        {CACHE_COL0_KILL, CHANGES, false, 0, 1},
        {CACHE_COL0_ALONE, CHANGES, true, 1, 0, .flat = true},
        {CACHE_COL0_ALONE, CHANGE_BLEND, true, 0, 0, .flat = true},
        {CACHE_COL0_ALONE, CHANGE_CLAMPED, false, 2, 0, .flat = true},
        {CACHE_COL0_ALONE, CHANGE_ALPHA_TEST, false, 0, 0, .flat = true},
        {CACHE_COL0_ALONE, CHANGES, false, 0, 0, .flat = true, .stencil_pt = true},
        {CACHE_COL0_ALONE, CHANGES, false, 2, 0, .flat = true, .object = SGX535_ISP_LINES},
        {CACHE_COL0_F32, CHANGES, false, 0, 0, .flat = true},
        {CACHE_COL0_KILL, CHANGES, false, 0, 1, .flat = true},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct poulsback_fragment *f = cache_program(cases[i].form);
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        cache_state(cases[i].change, cb, &t, &s);
        s.flat |= cases[i].flat, s.key.stencil_pt = cases[i].stencil_pt;
        s.isp.object = cases[i].object;
        uint64_t before[2], miss[2], hit[2];
        compile_counts(before);
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        compile_counts(miss);
        CHECK(poulsback_fragment_draw(f, &s, &why) == bound);
        compile_counts(hit);
        /* a body's miss compiles once, and once more for the packed form that a clamped COL0
         * tries, a flat one only as the draw's one issue; the same state again takes the cached
         * body and compiles nothing */
        const bool one_issue = cases[i].form == CACHE_COL0_ALONE || cases[i].form == CACHE_COL0_F32;
        const bool tried =
            s.clamped &&
            (!s.flat || (one_issue && !s.key.alpha_test && !s.key.stencil_pt && !s.isp.object));
        CHECK(miss[0] - before[0] == (tried ? 2u : 1u) && hit[0] == miss[0] && hit[1] == before[1]);
        CHECK(bound && !why && bound->base == cases[i].base);
        if (!bound) {
            poulsback_fragment_destroy(f);
            continue;
        }
        if (cases[i].instructions)
            CHECK(bound->instruction_count == cases[i].instructions);
        unsigned colours = 0;
        for (uint32_t k = 0; k < bound->iteration_count; k++) {
            const uint32_t douti = bound->iteration[k], issue = douti >> 12 & 15u;
            if (bound->texture_mask >> k & 1u)
                CHECK((douti & 15u) == cases[i].texel_tc);
            else if (issue == 10u || issue == 0u) {
                colours++;
                /* V0 in bytes: USECOLFLOAT (bit 20) clear; the F32 colour sets it */
                CHECK(issue == (cases[i].base ? 10u : 0u) &&
                      !!(douti & 1u << 20) == !cases[i].base &&
                      (douti >> 26 & 3u) == (s.flat ? 2u : 3u));
            }
        }
        CHECK(colours == 1);
        poulsback_fragment_destroy(f);
    }
    compile_counts_end();
}

/* A varying that is a vertex attribute of four normalized bytes (poulsback_fragment_state.unorm)
 * combines in bytes as COL0 does: the texel x VAR0. The attribute's format is the draw's:
 * F32, bytes and F32 again each take their own body, an unchanged state the cached draw. A program
 * drawn from both kinds of array in two states has a body for each of the four and compiles no
 * more; a fifth evicts the oldest like any other. GUEST: VAR0's fourth dword
 * carries another output (invariant_routing_slots), which bytes would clamp: the draw is the cached
 * one. */
static struct poulsback_fragment *byte_attribute_program(bool guest)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "bytes");
    nir_def *zero = nir_imm_int(&b, 0), *in[11], *out;
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    for (unsigned k = 0; k < (guest ? 11u : 2u); k++)
        in[k] = nir_load_interpolated_input(
            &b,
            guest && !k ? 3
            : k == 10u  ? 1
                        : 4,
            32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, in[1], 3));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    if (guest) {
        for (unsigned k = 3; k < 10; k++)
            in[2] = nir_fadd(&b, in[2], in[k]);
        nir_terminate_if(&b, nir_flt_imm(&b, nir_fdot(&b, in[2], in[2]), 0.5));
        in[0] = nir_vec4(&b, nir_channel(&b, in[0], 0), nir_channel(&b, in[0], 1),
                         nir_channel(&b, in[0], 2), in[10]);
    }
    out = nir_fmul(&b, &tex->def, in[0]);
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "byte attribute");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
static void byte_attribute_draws(void)
{
    static const uint64_t bytes = UINT64_C(1) << VARYING_SLOT_VAR0;
    static const struct {
        uint64_t unorm;
        unsigned compiled;
    } draws[] = {{0, 1}, {0, 0}, {bytes, 1}, {bytes, 0}, {0, 0}, {bytes << 1, 0}, {bytes, 0}};
    float cb[8];
    struct poulsback_fragment_texture t;
    struct poulsback_fragment_state s;
    const char *why = NULL;
    uint64_t before[2], after[2];
    cache_state(CHANGES, cb, &t, &s);
    struct poulsback_fragment *f = byte_attribute_program(false);
    uint32_t f32 = 0;
    for (unsigned d = 0; f && d < ARRAY_SIZE(draws); d++) {
        s.unorm = draws[d].unorm;
        compile_counts(before);
        const struct poulsback_frame_fragment *v = poulsback_fragment_draw(f, &s, &why);
        compile_counts(after);
        CHECK(v && !why && after[0] - before[0] == draws[d].compiled);
        if (!d)
            f32 = v ? v->instruction_count : 0;
        /* four words packed, then one sop2 */
        CHECK(v && f32 > 3u && v->instruction_count == (s.unorm & bytes ? 3u : f32));
    }
    poulsback_fragment_destroy(f);

    f = byte_attribute_program(false);
    for (unsigned k = 0; f && k < 14; k++) {
        s.flat = k & 1u, s.unorm = k == 12u || k >> 1 & 1u ? bytes : 0;
        s.frag_x = k == 12u ? 64 : 0;
        compile_counts(before);
        const struct poulsback_frame_fragment *v = poulsback_fragment_draw(f, &s, &why);
        compile_counts(after);
        /* 12 evicts state 0 of 8 to 11, which 13 does not draw */
        CHECK(v && !why && after[0] - before[0] == (k < 4u || k == 12u) &&
              v->instruction_count == (s.unorm ? 3u : f32));
    }
    poulsback_fragment_destroy(f);

    f = byte_attribute_program(true);
    if (!f)
        return;
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    cache_state(CHANGES, cb, &t, &s);
    poulsback_fragment_tcs(f, tc);
    CHECK(tc[0].location == VARYING_SLOT_VAR0 && tc[0].guest == VARYING_SLOT_VAR0 + 10 &&
          tc[0].guest_component == 3u);
    const struct poulsback_frame_fragment *plain = poulsback_fragment_draw(f, &s, &why);
    s.unorm = bytes;
    compile_counts(before);
    CHECK(plain && !why && poulsback_fragment_draw(f, &s, &why) == plain);
    compile_counts(after);
    CHECK(after[0] == before[0]);
    poulsback_fragment_destroy(f);
    compile_counts_end();
}

/* poulsback_vertex_shader_passed: VAR0 is input 1 whole, and so is VAR1 of input 2; a component
 * out of place, negated, a constant or another input's (VAR2 to VAR5) is no copy, and an input not
 * asked for gives none. And the name the truncated-loop report gives the program: its first 16
 * characters and its source's first four bytes. */
static void vertex_passed_inputs(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "passed");
    nir_def *in[3], *out[7];
    for (unsigned k = 0; k < 3u; k++) {
        nir_variable *v = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        v->data.location = VERT_ATTRIB_GENERIC0 + k;
        v->data.driver_location = k;
        in[k] = nir_load_var(&b, v);
    }
    nir_def *x = nir_channel(&b, in[1], 0), *y = nir_channel(&b, in[1], 1),
            *z = nir_channel(&b, in[1], 2), *w = nir_channel(&b, in[1], 3);
    out[0] = in[0];
    out[1] = nir_vec4(&b, x, y, z, w);
    out[2] = in[2];
    out[3] = nir_vec4(&b, z, y, x, w);
    out[4] = nir_vec4(&b, x, y, z, nir_fneg(&b, w));
    out[5] = nir_vec4(&b, x, y, z, nir_imm_float(&b, 1.0f));
    out[6] = nir_vec4(&b, x, y, z, nir_channel(&b, in[2], 3));
    for (unsigned k = 0; k < ARRAY_SIZE(out); k++) {
        nir_variable *v =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        v->data.location = k ? VARYING_SLOT_VAR0 + (int)k - 1 : VARYING_SLOT_POS;
        nir_store_var(&b, v, out[k], 0xf);
    }
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
    b.shader->info.name = "sixteen of these and not these";
    static const uint8_t source[] = {0x0a, 0xb1, 0xc2, 0xd3, 0xe4};
    memcpy(b.shader->info.source_blake3, source, sizeof(source));
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal);
    if (!vs)
        return;
    CHECK(!strcmp(poulsback_vertex_shader_name(vs),
                  "vertex program sixteen of these (source 0ab1c2d3)"));
    static const uint64_t var0 = UINT64_C(1) << VARYING_SLOT_VAR0;
    CHECK(poulsback_vertex_shader_passed(vs, 7u) == var0 * 3u);
    CHECK(poulsback_vertex_shader_passed(vs, 2u) == var0);
    CHECK(poulsback_vertex_shader_passed(vs, 4u) == var0 << 1);
    CHECK(!poulsback_vertex_shader_passed(vs, 1u) && !poulsback_vertex_shader_passed(vs, 0));
    CHECK(!poulsback_vertex_shader_passed(NULL, 7u));
    poulsback_vertex_shader_destroy(vs);
}

/* UNIT's read at components COMPONENT and COMPONENT + 1 of LOCATION. */
static nir_def *pair_texel(nir_builder *b, nir_def *bary, unsigned unit, unsigned location,
                           unsigned component)
{
    nir_def *uv = nir_load_interpolated_input(
        b, 2, 32, bary, nir_imm_int(b, 0), .component = component, .dest_type = nir_type_float32,
        .io_semantics = {.location = location, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
static nir_def *unit_texel(nir_builder *b, nir_def *bary, unsigned unit, unsigned location)
{
    return pair_texel(b, bary, unit, location, 0);
}
static nir_def *combine_texel(nir_builder *b, nir_def *bary, unsigned unit)
{
    return unit_texel(b, bary, unit, VARYING_SLOT_TEX0 + unit);
}
/* The box route's fragment side (docs/internals/mesa/resources.md#npot-repeat-inside-the-box): the varying a
 * unit's reads take unchanged and the units that share it. Units 0 and 1 read TEX0 and TEX1;
 * both read TEX0; TEX0's s also enters the colour, which keeps unit 0 off; unit 0 reads TEX0
 * and TEX1 (a blur's taps); unit 0 reads TEX0's s t and its p q (two taps the linker packed into
 * one slot, iterated as two). The bias route's side (docs/internals/mesa/resources.md#linear-coordinate-bias): each varying's
 * readers and pairs, none for a varying with another use. */
static void fragment_unit_varying(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 5; form++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "units");
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *other = form == 4 ? pair_texel(&b, bary, 0, VARYING_SLOT_TEX0, 2)
                                   : unit_texel(&b, bary, form == 3 ? 0u : 1u,
                                                form == 1 ? VARYING_SLOT_TEX0 : VARYING_SLOT_TEX1);
        nir_def *c = nir_fmul(&b, unit_texel(&b, bary, 0, VARYING_SLOT_TEX0), other);
        if (form == 2)
            c = nir_fadd(&b, c,
                         nir_load_interpolated_input(
                             &b, 4, 32, bary, nir_imm_int(&b, 0), .dest_type = nir_type_float32,
                             .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1}));
        nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "units");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        uint32_t readers[2] = {0, 0};
        const int v0 = poulsback_fragment_unit_varying(f, 0, &readers[0]),
                  v1 = poulsback_fragment_unit_varying(f, 1, &readers[1]);
        if (form == 0)
            CHECK(v0 == VARYING_SLOT_TEX0 && readers[0] == 1u && v1 == VARYING_SLOT_TEX1 &&
                  readers[1] == 2u);
        else if (form == 1)
            CHECK(v0 == VARYING_SLOT_TEX0 && v1 == VARYING_SLOT_TEX0 && readers[0] == 3u &&
                  readers[1] == 3u);
        else if (form == 2)
            CHECK(v0 == -1 && v1 == VARYING_SLOT_TEX1 && readers[1] == 2u);
        else
            CHECK(v0 == -1 && v1 == -1);
        /* by slot: TEX0 and TEX1 (form 1 reads TEX0 alone; form 4's TEX0 splits into s t and
         * p q, the second slot from its z) */
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        const uint32_t tcs = poulsback_fragment_tcs(f, tc);
        CHECK(tcs == (form == 1 ? 1u : 2u));
        CHECK(form != 4 || (tc[0].location == VARYING_SLOT_TEX0 &&
                            tc[1].location == (VARYING_SLOT_TEX0 | SGX535_VERTEX_FROM_Z)));
        for (uint32_t s = 0; s < tcs; s++) {
            const bool tex0 = tc[s].location == VARYING_SLOT_TEX0;
            uint32_t r = 0, pairs = 0;
            const bool only = poulsback_fragment_varying_readers(f, s, &r, &pairs);
            CHECK(form == 2 && tex0 ? !only
                  : form == 1       ? only && r == 3u && pairs == 1u
                  : form == 3       ? only && r == 1u && pairs == 1u
                  : form == 4       ? only && r == 1u && pairs == 1u
                                    : only && r == (tex0 ? 1u : 2u) && pairs == 1u);
        }
        poulsback_fragment_destroy(f);
    }
}
/* Invariant vertex outputs (draw-state.md#constants-flat-shading-and-ownership): VAR0
 * (arithmetic only), VAR1 (also unit 0's coordinate) and VAR2 (flat, as Mesa makes a convergent
 * varying), each four dwords. With VAR0 and VAR1 invariant, a filled triangle draw iterates VAR0
 * at vertex 2 with the colour class (0x09d0k00f) and VAR1, a texture source, Gouraud
 * (0x0dc0k00f); VAR2 takes the class in any triangle draw. A line draw keeps every word as it was
 * (VAR2 0x09c0k00f); a program with derivatives keeps VAR0 Gouraud in every draw. */
static void invariant_routing(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 2; form++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "invariant");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *in[3], *c;
        for (unsigned k = 0; k < 3; k++)
            in[k] = k == 2
                        ? nir_load_input(
                              &b, 4, 32, zero, .dest_type = nir_type_float32,
                              .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1})
                        : nir_load_interpolated_input(
                              &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                              .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1});
        if (form == 0) {
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->coord_components = 2;
            tex->dest_type = nir_type_float32;
            tex->texture_index = tex->sampler_index = 0;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, in[1], 3));
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            c = nir_fadd(&b, nir_fmul(&b, &tex->def, in[0]), nir_fadd(&b, in[1], in[2]));
        } else
            c = nir_fadd(&b, in[0], nir_ddx(&b, in[0]));
        nir_store_output(&b, c, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "invariant");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        const uint32_t tcs = poulsback_fragment_tcs(f, tc);
        for (unsigned draw = 0; draw < 3; draw++) {
            float cb[8];
            struct poulsback_fragment_texture t;
            struct poulsback_fragment_state s;
            cache_state(CHANGES, cb, &t, &s);
            s.invariant = draw == 2 ? 0 : UINT64_C(3) << VARYING_SLOT_VAR0;
            if (draw == 1)
                s.isp.object = SGX535_ISP_LINES;
            const struct poulsback_frame_fragment *v = poulsback_fragment_draw(f, &s, &why);
            CHECK(v && !why);
            if (!v)
                continue;
            unsigned seen = 0;
            for (uint32_t i = 0; i < v->iteration_count; i++) {
                const uint32_t slot = v->iteration[i] >> 12 & 15u;
                if (v->texture_mask >> i & 1u || slot >= tcs)
                    continue;
                const uint32_t var = tc[slot].location - VARYING_SLOT_VAR0, at = slot << 12 | 0xfu;
                const bool routed = var == 0 && form == 0 && draw == 0;
                seen |= 1u << var;
                CHECK(v->iteration[i] == (var == 2 ? (draw == 1 ? 0x09c00000u : 0x09d00000u) | at
                                          : routed ? (0x09d00000u | at)
                                                   : (0x0dc00000u | at)));
            }
            CHECK(seen == (form == 0 ? 7u : 1u));
        }
        poulsback_fragment_destroy(f);
    }
}
/* Routing and the slots it may not take (draw-state.md#constants-flat-shading-and-ownership).
 * Forms 0 and 1: eleven varyings, VAR0 a vec3 and VAR1-VAR9 vec4s, all smooth, and a smooth float guest
 * (FOGC, then VAR10) the adapter iterates in VAR0's unread dword 3 (fs_nir.c varyings: more than
 * ten slots). The vertex stage fills that dword from the guest's own output, so a slot with a
 * guest iterates smooth whatever the vertex program writes: with VAR0 invariant and the guest not,
 * flat would hold the guest at vertex 2's value per triangle; with both invariant it stays smooth
 * too (one rule: a host is never routed). VAR1, invariant and without a guest, is routed beside it
 * (0x09d0k00f). Form 2: a two-component VAR0, invariant, keeps its plain form (no FLATSHADE 2, no
 * colour class): routing takes four-dword varyings alone. */
static void invariant_routing_slots(void)
{
    static const nir_shader_compiler_options options = {0};
    static const unsigned guests[] = {VARYING_SLOT_FOGC, VARYING_SLOT_VAR0 + 10};
    for (unsigned form = 0; form < 3; form++) {
        const bool two = form == 2;
        const unsigned guest = two ? 0u : guests[form];
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "slots");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *c;
        if (two) {
            nir_def *in = nir_load_interpolated_input(
                &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
                .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
            c = nir_vec4(&b, nir_channel(&b, in, 0), nir_channel(&b, in, 1), nir_channel(&b, in, 0),
                         nir_channel(&b, in, 1));
        } else {
            nir_def *g =
                nir_load_interpolated_input(&b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                                            .io_semantics = {.location = guest, .num_slots = 1});
            nir_def *host = nir_load_interpolated_input(
                &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
                .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
            c = nir_vec4(&b, nir_channel(&b, host, 0), nir_channel(&b, host, 1),
                         nir_channel(&b, host, 2), g);
            for (unsigned k = 1; k < 10; k++)
                c = nir_fadd(
                    &b, c,
                    nir_load_interpolated_input(
                        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                        .io_semantics = {.location = VARYING_SLOT_VAR0 + k, .num_slots = 1}));
        }
        nir_store_output(&b, c, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "slots");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        const uint32_t tcs = poulsback_fragment_tcs(f, tc);
        CHECK(tcs == (two ? 1u : 10u));
        CHECK(two || (tc[0].location == VARYING_SLOT_VAR0 && tc[0].guest == guest &&
                      tc[0].guest_component == 3u));
        /* the host alone invariant (the guest varies), then the host, the guest and VAR1 */
        for (unsigned draw = 0; draw < 2; draw++) {
            float cb[8];
            struct poulsback_fragment_texture t;
            struct poulsback_fragment_state s;
            cache_state(CHANGES, cb, &t, &s);
            s.texture[0] = NULL;
            s.invariant = UINT64_C(1) << VARYING_SLOT_VAR0;
            if (draw == 1 && !two)
                s.invariant |= UINT64_C(1) << guest | UINT64_C(1) << (VARYING_SLOT_VAR0 + 1);
            const struct poulsback_frame_fragment *v = poulsback_fragment_draw(f, &s, &why);
            CHECK(v && !why);
            if (!v)
                continue;
            unsigned seen = 0;
            for (uint32_t i = 0; i < v->iteration_count; i++) {
                const uint32_t slot = v->iteration[i] >> 12 & 15u;
                if (v->texture_mask >> i & 1u || slot >= tcs)
                    continue;
                seen |= 1u << slot;
                if (two)
                    CHECK((v->iteration[i] >> 26 & 3u) == 3u && !(v->iteration[i] >> 20 & 1u));
                else if (tc[slot].location == VARYING_SLOT_VAR0 + 1 && draw == 1)
                    CHECK(v->iteration[i] == (0x09d00000u | slot << 12 | 0xfu));
                else
                    CHECK(v->iteration[i] == (0x0dc00000u | slot << 12 | 0xfu));
            }
            CHECK(seen == (1u << tcs) - 1u);
        }
        poulsback_fragment_destroy(f);
    }
}
/* GL_COMBINE MODULATE with RGB_SCALE 2 as Mesa's fixed-function program gives it (the texel scaled
 * first, then times the other factor, each channel clamped): Quake's world (unit 0's GL_RGB texel
 * x unit 1's lightmap x 2, the alpha the lightmap's x the uniform colour's) takes the chained
 * colour word, two SOP2s, while the uniform lies in [0, 1], and the F32 program outside it; its
 * alias models (the texel x a smooth clamped COL0 x 2) pack COL0 and take one SOP2. */
static void combine_scale_draws(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned alias = 0; alias < 2; alias++) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "ff-combine");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *texel = combine_texel(&b, bary, 0), *other, *alpha, *c[4];
        if (alias) {
            other = nir_load_interpolated_input(
                &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
            alpha = nir_fmul(&b, nir_channel(&b, texel, 3), nir_channel(&b, other, 3));
        } else {
            other = combine_texel(&b, bary, 1);
            alpha = nir_fmul(&b, nir_channel(&b, other, 3),
                             nir_channel(&b,
                                         nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4,
                                                          .dest_type = nir_type_float32),
                                         3));
        }
        for (unsigned k = 0; k < 4; k++)
            c[k] = k < 3 ? nir_fmul(&b, nir_fmul_imm(&b, nir_channel(&b, texel, k), 2.0),
                                    nir_channel(&b, other, k))
                         : alpha;
        for (unsigned k = 0; k < 4; k++)
            c[k] =
                nir_fmin(&b, nir_fmax(&b, c[k], nir_imm_float(&b, 0.0f)), nir_imm_float(&b, 1.0f));
        nir_store_output(&b, nir_vec(&b, c, 4), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "combine");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        cache_state(CHANGES, cb, &t, &s);
        s.texture[1] = &t;
        for (unsigned draw = 0; draw < 2; draw++) {
            cb[7] = draw ? 1.5f : 1.0f; /* the uniform's alpha out of [0, 1]: the F32 program */
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
            CHECK(bound && !why);
            if (!bound)
                break;
            if (alias)
                CHECK(bound->base && bound->instruction_count == 1u);
            else
                CHECK(!bound->base &&
                      (draw ? bound->instruction_count > 2u : bound->instruction_count == 2u));
        }
        poulsback_fragment_destroy(f);
    }
}

/* Quake's view model as Mesa 26.2.4's fixed-function program gives it (ff_fragment_shader.c):
 * unit 0 MODULATE, RGB_SCALE 2, clamped after the scale; unit 1 GL_ADD, RGB clamped, the alpha
 * multiplied. The colour word chains two SOP2s on V0 packed and both texels, each the dword after
 * the one before; with an outer MAX in place of the ADD it stays F32. Form 2 is two MODULATE units
 * (t0 x COL0 x t1, Quake 3's lightmapped surfaces): the same layout under a chained product. Form 4
 * is GL_COMBINE MODULATE with RGB_SCALE 4 (t0 x COL0 x 4): a chain without doublings whose scale
 * would multiply V0's rounding step, so it stays F32. Form 3 is Quake's own: RGB skins
 * (B8G8R8X8, the alpha swizzle 1), whose GL_ADD unit keeps the alpha before it, t0's 1 x COL0's. */
static void viewmodel_draws(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 5; form++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "ff-add");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *t0 = combine_texel(&b, bary, 0), *t1 = combine_texel(&b, bary, 1);
        nir_def *colour = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
        nir_def *unit0 = nir_fsat(
            &b, nir_fmul(&b, nir_fmul(&b, t0, colour), nir_imm_vec4(&b, 2.0f, 2.0f, 2.0f, 1.0f)));
        nir_def *rgb0 = nir_trim_vector(&b, unit0, 3), *rgb1 = nir_trim_vector(&b, t1, 3);
        nir_def *rgb = form == 1 ? nir_fmax(&b, rgb0, rgb1)
                       : form == 2
                           ? nir_fmul(&b, nir_trim_vector(&b, nir_fmul(&b, t0, colour), 3), rgb1)
                           : nir_fsat(&b, nir_fadd(&b, rgb0, rgb1));
        nir_def *c = form == 4 ? nir_fsat(&b, nir_fmul(&b, nir_fmul(&b, t0, colour),
                                                       nir_imm_vec4(&b, 4.0f, 4.0f, 4.0f, 2.0f)))
                               : nir_vec4(&b, nir_channel(&b, rgb, 0), nir_channel(&b, rgb, 1),
                                          nir_channel(&b, rgb, 2),
                                          form == 3 ? nir_channel(&b, unit0, 3)
                                                    : nir_fmul(&b, nir_channel(&b, unit0, 3),
                                                               nir_channel(&b, t1, 3)));
        nir_store_output(&b, c, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "ff-add");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        cache_state(CHANGES, cb, &t, &s);
        s.texture[1] = &t;
        if (form == 3)
            t.form.swizzle[3] = SGX535_FS_SWIZZLE_ONE;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        const bool chained = form != 1 && form != 4;
        CHECK(bound && !why);
        CHECK(poulsback_fragment_chained(f) == (bound && chained));
        if (bound && chained) {
            CHECK(bound->base && bound->instruction_count == 2u && bound->iteration_count == 3u &&
                  bound->texture_mask == 6u);
            for (uint32_t k = 1; k < 3; k++) /* TC0 and TC1: V0 takes no TC slot */
                CHECK((bound->iteration[k] & 15u) == k - 1u);
        } else if (bound)
            CHECK(!bound->base && bound->instruction_count > 2u);
        poulsback_fragment_destroy(f);
    }
}

/* COL0 packed is rounded to bytes as the F32 colour's pack rounds it, so the byte forms' bound (two
 * steps of 255, fragment.md#rounding) holds for the packed body too. The products of up to three of
 * the texels T and L, the uniform U and COL0 (C) by SCALE, alone or plus a source, and the blends X
 * W + Y (1 - W) of W's alpha (scale 0), drawn clamped, between two bytes. */
struct col0_shape {
    char factor[4];
    unsigned scale;
    char plus; /* 0: none */
};
static struct poulsback_fragment *col0_shape_program(const struct col0_shape *shape)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "col0");
    nir_def *zero = nir_imm_int(&b, 0), *source[4] = {0}, *f[3], *c;
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    const char used[] = {shape->factor[0], shape->factor[1], shape->factor[2], shape->plus, 0};
    for (unsigned k = 0; k < 4; k++) {
        const unsigned at = used[k] ? (unsigned)(strchr("TLUC", used[k]) - "TLUC") : 4u;
        if (at < 4 && !source[at])
            source[at] = at < 2 ? combine_texel(&b, bary, at)
                         : at == 2
                             ? nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4,
                                                .dest_type = nir_type_float32)
                             : nir_load_interpolated_input(
                                   &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                                   .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
        if (k < 3)
            f[k] = at < 4 ? source[at] : NULL;
    }
    if (shape->scale) {
        c = nir_fmul_imm(&b, f[0], shape->scale);
        for (unsigned k = 1; k < 3 && f[k]; k++)
            c = nir_fmul(&b, c, f[k]);
        if (shape->plus)
            c = nir_fadd(&b, c, source[strchr("TLUC", shape->plus) - "TLUC"]);
    } else {
        nir_def *w = nir_channel(&b, f[2], 3);
        c = nir_fadd(&b, nir_fmul(&b, f[0], w),
                     nir_fmul(&b, f[1], nir_fsub(&b, nir_imm_float(&b, 1.0f), w)));
    }
    nir_store_output(&b, nir_fsat(&b, c), zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "col0 shape");
    const char *why = NULL;
    struct poulsback_fragment *program = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(program && !why);
    return program;
}
/* The largest error of SHAPE's draw, in steps of 255, over random sources near the middle of two
 * bytes. *BASE: COL0 iterates packed. */
static unsigned col0_shape_error(const struct col0_shape *shape, bool flat, unsigned draws,
                                 bool *base)
{
    struct poulsback_fragment *f = col0_shape_program(shape);
    struct poulsback_fragment_texture t, l;
    struct poulsback_fragment_state s;
    float cb[8];
    unsigned worst = 0;
    uint32_t seed = 1;
    *base = false;
    for (unsigned draw = 0; f && draw < draws; draw++) {
        struct sgx535_sim sim = {0};
        float v[4][4]; /* T, L, U and C */
        uint32_t packed[4] = {0};
        const char *why = NULL;
        cache_state(CHANGES, cb, &t, &s);
        l = t, l.words.word[0] = 0x55665566u, l.handle = 78;
        s.texture[1] = &l, s.flat = flat;
        for (unsigned i = 0; i < 16; i++) {
            seed = seed * 1664525u + 1013904223u;
            unsigned byte = seed >> 24;
            if (i < 8 && draw & 1u << i / 4)
                byte |= 0xf0u; /* a light texel hides the least */
            v[i / 4][i % 4] =
                i < 8 ? (float)byte / 255.0f
                      : ((float)(byte % 255u) + (seed & 1u << 20 ? 0.49f : 0.51f)) / 255.0f;
            /* R in byte 2, B in byte 0 */
            packed[i / 4] |= (uint32_t)lrintf(v[i / 4][i % 4] * 255.0f)
                             << 8u * (i % 4 == 3 ? 3u : 2u - i % 4);
        }
        memcpy(&cb[4], v[2], sizeof(v[2]));
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why && bound->constant_count <= ARRAY_SIZE(sim.sa) && !bound->phase2);
        if (!bound)
            break;
        *base = bound->base;
        memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
        for (uint32_t k = 0, pa = 0; k < bound->iteration_count; k++) {
            const bool texel = bound->texture_mask >> k & 1u;
            if (texel || (bound->iteration[k] >> 12 & 15u) == SGX535_FS_PACKED_V0)
                sim.pixel[0].pa[pa++] = packed[!texel                                         ? 3
                                               : bound->texture[k].word[0] == l.words.word[0] ? 1
                                                                                              : 0];
            else
                for (unsigned i = 0; i < 4; i++)
                    sim.pixel[0].pa[pa++] = sgx535_sim_bits(v[3][i]);
        }
        CHECK(sgx535_sim_run(&sim, bound->words, bound->instruction_count));
        for (unsigned i = 0; i < 4; i++) {
            double x = shape->scale, y[3] = {1, 1, 1};
            for (unsigned k = 0; k < 3 && shape->factor[k]; k++)
                y[k] =
                    v[strchr("TLUC", shape->factor[k]) - "TLUC"][!shape->scale && k == 2 ? 3 : i];
            x = shape->scale ? x * y[0] * y[1] * y[2] : y[0] * y[2] + y[1] * (1.0 - y[2]);
            if (shape->plus)
                x += v[strchr("TLUC", shape->plus) - "TLUC"][i];
            const long want = lrint(fmin(x, 1.0) * 255.0),
                       got = sim.pixel[0].o[0] >> 8u * (i == 3 ? 3u : 2u - i) & 0xffu;
            worst = MAX2(worst, (unsigned)labs(got - want));
        }
    }
    poulsback_fragment_destroy(f);
    return worst;
}
static void packed_col0_rounding(void)
{
    static const struct {
        struct col0_shape shape;
        bool base;
    } named[] = {
        {{"TC", 1, 0}, true},   {{"TC", 2, 0}, true},   {{"TC", 4, 0}, false},
        {{"UC", 2, 0}, true},   {{"TC", 2, 'L'}, true}, {{"TLC", 1, 0}, true},
        {{"TLC", 2, 0}, true},  {{"TUC", 1, 0}, true},  {{"TUC", 2, 0}, false},
        {{"TU", 2, 'C'}, true}, {{"CC", 2, 0}, true},   {{"CTT", 0, 0}, true},
    };
    unsigned packed = 0, worst = 0;
    bool base;
    for (unsigned i = 0; i < ARRAY_SIZE(named); i++) {
        const unsigned error = col0_shape_error(&named[i].shape, false, 4000, &base);
        CHECK(base == named[i].base && error <= 2);
    }
    for (unsigned i = 0; i < 125u * 5u * 5u; i++) {
        static const unsigned scales[] = {0, 1, 2, 4, 8};
        const unsigned k[3] = {i % 5u, i / 5u % 5u, i / 25u % 5u}; /* 0: none */
        struct col0_shape shape = {.scale = scales[i / 125u % 5u], .plus = "\0TLUC"[i / 625u]};
        if (!k[0] || (!k[1] && k[2]) || (!shape.scale && (!k[2] || shape.plus)) ||
            (shape.scale && ((k[1] && k[1] < k[0]) || (k[2] && k[2] < k[1]))))
            continue;
        for (unsigned n = 0; n < 3 && k[n]; n++)
            shape.factor[n] = "TLUC"[k[n] - 1u];
        if (!strchr(shape.factor, 'C') && shape.plus != 'C')
            continue;
        const unsigned error = col0_shape_error(&shape, false, 200, &base);
        packed += base, worst = MAX2(worst, error);
    }
    CHECK(packed == 56u && worst <= 2u);
    printf("packed COL0: %u products and blends iterate it packed, at most %u steps of 255 off\n",
           packed, worst);
}

/* C of fog_colour() is AssaultCube's world colour: unit 0 COMBINE MODULATE(TEXTURE, PRIMARY)
 * RGB_SCALE 2. */
static void fog_draws(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned mode = 0; mode < 3; mode++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "ff-fog");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *t0 = combine_texel(&b, bary, 0);
        nir_def *colour = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
        nir_def *c = nir_fsat(
            &b, nir_fmul(&b, nir_fmul(&b, t0, nir_imm_vec4(&b, 2.0f, 2.0f, 2.0f, 1.0f)), colour));
        nir_store_output(&b, fog_colour(&b, bary, c, mode), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "ff-fog");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        if (!f)
            continue;
        float cb[16];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        cache_state(CHANGES, cb, &t, &s);
        memcpy(cb + 8, (const float[8]){-1.25f, 1.125f, 2.885f, 2.402f, 0.5f, 0.6f, 0.7f, 1.0f},
               32);
        s.bytes = 16u * 4u;
        /* the F32 COL0 packed (the colour word's pair and SOP2), f's statements (LINEAR one
         * FMAD), the fog colour's pair and the blend: 7, 8 and 9 */
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why && poulsback_fragment_fog(f) == POULSBACK_FRAGMENT_FOG_BYTES);
        CHECK(bound && !bound->base && bound->instruction_count == 7u + mode);
        /* a vec3's three values are the fog colour: whatever follows them, or nothing at the
         * buffer's end, the program and its constants are the same, so no alpha comes from there */
        static struct cache_frame whole, vec3;
        cache_take(bound, &whole);
        for (unsigned k = 0; k < 3; k++) {
            cb[15] = k ? NAN : 500.0f;
            s.bytes = k < 2 ? 64u : 60u;
            cache_take(poulsback_fragment_draw(f, &s, &why), &vec3);
            CHECK(!why && poulsback_fragment_fog(f) == POULSBACK_FRAGMENT_FOG_BYTES &&
                  cache_same(&whole, &vec3) && whole.frame.constant_count &&
                  !memcmp(whole.constants, vec3.constants, sizeof(whole.constants)));
        }
        s.bytes = 64u;
        /* a fog colour past 1: f in F32 with the rest */
        cb[13] = 1.5f;
        bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why && poulsback_fragment_fog(f) == POULSBACK_FRAGMENT_FOG_PROGRAM &&
              bound->instruction_count > 9u);
        poulsback_fragment_destroy(f);
    }
}

/* QuakeSpasm 0.96.3's world program (r_world.c) as glsl_to_nir and st's IO lowering give it:
 *   result = texture2D(Tex, gl_TexCoord[0].xy);
 *   if (UseLightmapOnly) result = vec4(0.5, 0.5, 0.5, 1.0);
 *   if (UseAlphaTest && result.a < 0.666) discard;
 *   result *= texture2D(LMTex, gl_TexCoord[1].xy);
 *   if (UseLightmapWide) result.rgb *= 4.0;
 *   if (UseOverbright) result.rgb *= 2.0;
 *   if (UseFullbrightTex) result += texture2D(FullbrightTex, gl_TexCoord[0].xy);
 *   result = clamp(result, 0.0, 1.0);
 *   float fog = clamp(exp(-gl_Fog.density * gl_Fog.density * FogFragCoord * FogFragCoord), 0.0, 1.0);
 *   result = mix(gl_Fog.color, result, fog); result.a = Alpha;
 * Its dwords, st's packed layout of the literal GLSL: the linker's user uniforms in declaration
 * order (gl_nir_link_uniforms.c, samplers and builtins skipped), then the state variables
 * st_glsl_to_nir_post_opts adds (gl_Fog.color, then STATE_FOG_PARAMS, its x the density): the
 * bools UseFullbrightTex 0, UseOverbright 1, UseAlphaTest 2, UseLightmapWide 3 and
 * UseLightmapOnly 4 (a 32-bit load and b2b1), the float Alpha 5, gl_Fog.color 6-9,
 * gl_Fog.density 10. QW_GLSL is that program; the other forms are written without the guards,
 * the fullbright read and the fog, and add each unguarded: QW_KILL an unconditional alpha test,
 * QW_WIDE the scale by 4, QW_OVER the scale by 2, QW_FULL the fullbright read, QW_FOG the fog
 * (the programs the folded ones must equal). */
enum { QW_GLSL = 1, QW_KILL = 2, QW_OVER = 4, QW_FULL = 8, QW_FOG = 16, QW_WIDE = 32 };
enum {
    QW_FULLBRIGHT,
    QW_OVERBRIGHT,
    QW_ALPHA_TEST,
    QW_LIGHTMAP_WIDE,
    QW_LIGHTMAP_ONLY,
    QW_ALPHA,
    QW_FOG_COLOUR,
    QW_DENSITY = QW_FOG_COLOUR + 4,
    QW_DWORDS
};
static nir_def *qw_bool(nir_builder *b, unsigned dword)
{
    return nir_b2b1(b, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = (int)dword, .range = 1,
                                        .dest_type = nir_type_bool32));
}
static nir_def *qw_float(nir_builder *b, unsigned dword, unsigned components)
{
    return nir_load_uniform(b, components, 32, nir_imm_int(b, 0), .base = (int)dword,
                            .range = components, .dest_type = nir_type_float32);
}
/* The statement the bool at DWORD guards (UseLightmapWide, UseOverbright, UseFullbrightTex) on
 * RESULT, inside its branch for QW_GLSL, unguarded otherwise. */
static nir_def *qw_guarded(nir_builder *b, unsigned form, unsigned dword, nir_def *result,
                           nir_def *bary)
{
    nir_if *nif = form & QW_GLSL ? nir_push_if(b, qw_bool(b, dword)) : NULL;
    nir_def *then;
    if (dword == QW_FULLBRIGHT)
        then = nir_fadd(b, result, unit_texel(b, bary, 2, VARYING_SLOT_TEX0));
    else {
        const float k = dword == QW_LIGHTMAP_WIDE ? 4.0f : 2.0f;
        then = nir_fmul(b, result, nir_imm_vec4(b, k, k, k, 1.0f));
    }
    if (!nif)
        return then;
    nir_push_else(b, nif);
    nir_pop_if(b, nif);
    return nir_if_phi(b, then, result);
}
static nir_shader *quake_world(unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "quake-world");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *result = unit_texel(&b, bary, 0, VARYING_SLOT_TEX0);
    if (form & QW_GLSL) {
        nir_if *nif = nir_push_if(&b, qw_bool(&b, QW_LIGHTMAP_ONLY));
        nir_def *grey = nir_imm_vec4(&b, 0.5f, 0.5f, 0.5f, 1.0f);
        nir_push_else(&b, nif);
        nir_pop_if(&b, nif);
        result = nir_if_phi(&b, grey, result);
    }
    if (form & (QW_GLSL | QW_KILL)) {
        nir_def *test = nir_flt_imm(&b, nir_channel(&b, result, 3), 0.666);
        nir_if *nif =
            nir_push_if(&b, form & QW_GLSL ? nir_iand(&b, qw_bool(&b, QW_ALPHA_TEST), test) : test);
        nir_demote(&b);
        nir_pop_if(&b, nif);
    }
    result = nir_fmul(&b, result, unit_texel(&b, bary, 1, VARYING_SLOT_TEX1));
    if (form & (QW_GLSL | QW_WIDE))
        result = qw_guarded(&b, form, QW_LIGHTMAP_WIDE, result, bary);
    if (form & (QW_GLSL | QW_OVER))
        result = qw_guarded(&b, form, QW_OVERBRIGHT, result, bary);
    if (form & (QW_GLSL | QW_FULL))
        result = qw_guarded(&b, form, QW_FULLBRIGHT, result, bary);
    result = nir_fsat(&b, result);
    if (form & (QW_GLSL | QW_FOG)) {
        nir_def *density = qw_float(&b, QW_DENSITY, 1);
        nir_def *z = nir_load_interpolated_input(
            &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *x = nir_fmul(&b, nir_fmul(&b, nir_fmul(&b, nir_fneg(&b, density), density), z), z);
        nir_def *fog = nir_fsat(&b, nir_fexp2(&b, nir_fmul_imm(&b, x, M_LOG2E)));
        result = nir_flrp(&b, qw_float(&b, QW_FOG_COLOUR, 4), result, nir_replicate(&b, fog, 4));
    }
    result = nir_vector_insert_imm(&b, result, qw_float(&b, QW_ALPHA, 1), 3);
    nir_store_output(&b, result, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "quake-world");
    return b.shader;
}
/* The world program folded for VALUE (one per dword above, the key of its candidate): its IR, and
 * the draw of it under S (NULL: none) into OUT. */
static void qw_fold(const nir_shader *world, const struct sgx535_fs_fold *fold, uint32_t folds,
                    const uint32_t value[QW_DWORDS], struct sgx535_fs_nir *ir,
                    const struct poulsback_fragment_state *s, struct cache_frame *out)
{
    uint32_t key[SGX535_FS_FOLDS];
    for (uint32_t k = 0; k < folds; k++)
        key[k] = value[fold[k].dword];
    nir_shader *n = nir_shader_clone(NULL, world);
    sgx535_fs_nir_fold(n, fold, key, folds);
    nir_validate_shader(n, "quake-world folded");
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, n, 0, ir) == SGX535_FS_OK);
    if (s) {
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, n, &why);
        CHECK(f && !why);
        cache_take(f ? poulsback_fragment_draw(f, s, &why) : NULL, out);
        CHECK(out->drawn && !why);
        poulsback_fragment_destroy(f);
    }
    ralloc_free(n);
}
static void qw_reference(unsigned form, const struct poulsback_fragment_state *s,
                         struct cache_frame *out)
{
    nir_shader *n = quake_world(form);
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, n, &why);
    CHECK(f && !why);
    cache_take(f ? poulsback_fragment_draw(f, s, &why) : NULL, out);
    CHECK(out->drawn && !why);
    poulsback_fragment_destroy(f);
    ralloc_free(n);
}
static unsigned ir_ops(const struct sgx535_fs_nir *ir, uint8_t op)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < ir->count; i++)
        n += ir->ir[i].op == op;
    return n;
}
/* ISPA 27:25 */
static unsigned pass_type(const struct cache_frame *f)
{
    return f->frame.isp[0] >> 25 & 7u;
}
/* Uniform-value variants of QuakeSpasm's world program (docs/internals/compiler/fragment.md#library-contracts): all
 * six dwords its guards and fog read are candidates, the discard's guard first; folded with every
 * guard false, no discard is left and the draw is opaque (pass type 0, one phase), word for word
 * the program written without guards, fullbright read and fog (safe on the hardware as
 * every word is one the unguarded program already sends), under the stencil erratum's key too; the
 * guard true by ~0 or 1 is one program, word for word the unconditional alpha test (pass type 4,
 * as the generic program); a frame's key mix (alpha test and fullbright on and off with
 * overbright on, the fog at +0.0 and on) is word for word the program written with what each
 * key keeps; UseLightmapWide is the program scaled by 4 after the lightmap; UseLightmapOnly drops
 * unit 0's read and with it the alpha test; gl_Fog.density at +0.0 folds the fog away, varying
 * and EXP2 included; a key that does not vouch for +0.0 keeps the fog. */
static void uniform_fold_world(void)
{
    static struct sgx535_fs_nir ir, other;
    static struct cache_frame got, want;
    struct sgx535_fs_fold fold[SGX535_FS_FOLDS];
    nir_shader *world = quake_world(QW_GLSL);
    float cb[QW_DWORDS] = {0};
    struct poulsback_fragment_texture t[3];
    struct poulsback_fragment_state s;
    cache_state(CHANGES, cb, &t[0], &s);
    t[1] = t[2] = t[0];
    t[1].handle = 78, t[1].words.word[2] = 0x55665566u;
    t[2].handle = 79, t[2].words.word[2] = 0x66776677u;
    s.texture[1] = &t[1], s.texture[2] = &t[2];
    s.bytes = sizeof(cb);
    memset(cb, 0, sizeof(cb));
    cb[QW_ALPHA] = 1.0f, cb[QW_DENSITY] = 0.25f;
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, world, 0, &ir) == SGX535_FS_OK);
    const uint32_t folds = sgx535_fs_fold_candidates(ir.ir, ir.count, fold);
    CHECK(folds == 6u && fold[0].dword == QW_ALPHA_TEST && fold[0].kind == 2);
    unsigned seen = 0;
    for (uint32_t k = 0; k < folds; k++) {
        CHECK(fold[k].kind == (fold[k].dword == QW_DENSITY ? 0 : 2));
        seen |= 1u << fold[k].dword;
    }
    CHECK(seen == (1u << QW_FULLBRIGHT | 1u << QW_OVERBRIGHT | 1u << QW_ALPHA_TEST |
                   1u << QW_DENSITY | 1u << QW_LIGHTMAP_WIDE | 1u << QW_LIGHTMAP_ONLY));
    CHECK(ir_ops(&ir, SGX535_FS_KILL) == 1 && ir_ops(&ir, SGX535_FS_EXP2) == 1 &&
          ir.sampler_mask == 7u);
    {
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, world, &why);
        CHECK(f && !why);
        cache_take(f ? poulsback_fragment_draw(f, &s, &why) : NULL, &got);
        CHECK(got.drawn && pass_type(&got) == 4u && got.frame.phase2);
        poulsback_fragment_destroy(f);
    }
    const uint32_t generic = got.frame.instruction_count,
                   generic_iterations = got.frame.iteration_count;
    /* every guard false, no fog */
    uint32_t value[QW_DWORDS] = {[QW_DENSITY] = 1};
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    CHECK(!ir_ops(&ir, SGX535_FS_KILL) && !ir_ops(&ir, SGX535_FS_EXP2) && ir.sampler_mask == 3u);
    for (uint32_t i = 0; i < ir.count; i++)
        CHECK(ir.ir[i].op != SGX535_FS_UNIFORM || ir.ir[i].index == QW_ALPHA);
    for (unsigned v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
        CHECK(!ir.key.varying[v].components || ir.varying_location[v] != VARYING_SLOT_VAR0);
    qw_reference(0, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 0u && !got.frame.phase2);
    printf(
        "uniform fold: QuakeSpasm world %u -> %u instructions, %u -> %u issues, pass type 4 -> 0\n",
        generic, got.frame.instruction_count, generic_iterations, got.frame.iteration_count);
    /* the stencil-update erratum's key: the same punch-through form as the unguarded program's */
    s.key.stencil_pt = 1;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    qw_reference(0, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 4u && got.frame.phase2);
    s.key.stencil_pt = 0;
    /* the guard true, by Mesa's ~0 and by 1 */
    value[QW_ALPHA_TEST] = ~0u;
    qw_fold(world, fold, folds, value, &other, NULL, NULL);
    value[QW_ALPHA_TEST] = 1u;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    CHECK(ir.count == other.count && !memcmp(ir.ir, other.ir, ir.count * sizeof(ir.ir[0])));
    CHECK(ir_ops(&ir, SGX535_FS_KILL) == 1);
    qw_reference(QW_KILL, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 4u && got.frame.phase2);
    /* a frame's key mix: alpha test x fullbright, overbright on, the fog off (+0.0) and on (a key
     * that does not vouch for +0.0: any other value, -0.0 too) */
    value[QW_OVERBRIGHT] = 1;
    for (unsigned k = 0; k < 8; k++) {
        const unsigned form =
            QW_OVER | (k & 1 ? QW_KILL : 0) | (k & 2 ? QW_FULL : 0) | (k & 4 ? QW_FOG : 0);
        value[QW_ALPHA_TEST] = k & 1, value[QW_FULLBRIGHT] = k >> 1 & 1;
        value[QW_DENSITY] = !(k & 4);
        qw_fold(world, fold, folds, value, &ir, &s, &got);
        CHECK(ir_ops(&ir, SGX535_FS_KILL) == (k & 1) && ir_ops(&ir, SGX535_FS_EXP2) == k >> 2 &&
              ir.sampler_mask == (k & 2 ? 7u : 3u) && !ir_ops(&ir, SGX535_FS_IF));
        qw_reference(form, &s, &want);
        CHECK(cache_same(&got, &want) && pass_type(&got) == (k & 1 ? 4u : 0u));
    }
    value[QW_ALPHA_TEST] = value[QW_FULLBRIGHT] = value[QW_OVERBRIGHT] = 0;
    value[QW_DENSITY] = 1;
    /* UseLightmapWide: the scale by 4, opaque */
    value[QW_LIGHTMAP_WIDE] = 1;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    qw_reference(QW_WIDE, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 0u);
    /* GLSL mode as QuakeSpasm runs it: wide lightmaps and overbright on, the texels x 8, with
     * Mesa's true (~0, a NaN as F32) in the bools' dwords. COLOR0 reads Alpha (5) alone of the
     * vec4 at 2 (sgx535_fs_color_uniform), so the bools at 2-4 do not keep the F32 program:
     * a colour of bytes, the doubled chain's four SOP2s, word for word the unguarded x 8 program */
    for (unsigned d = QW_FULLBRIGHT; d < QW_ALPHA; d++) {
        const uint32_t bits = d == QW_OVERBRIGHT || d == QW_LIGHTMAP_WIDE ? ~0u : 0u;
        memcpy(&cb[d], &bits, sizeof(bits));
    }
    value[QW_LIGHTMAP_WIDE] = value[QW_OVERBRIGHT] = ~0u;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    qw_reference(QW_WIDE | QW_OVER, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 0u && !got.frame.phase2 &&
          got.frame.instruction_count == 4u);
    printf("uniform fold: QuakeSpasm wide-lightmap world %u -> %u instructions, %u temps\n",
           generic, got.frame.instruction_count, got.frame.temps);
    /* the same under GL's fog (a density the key does not vouch for as +0.0): the shader's own
     * mix() with gl_Fog.color is the epilogue's byte fog over that chain, word for word the
     * unguarded fogged program; color_word_fog (test_sgx535_fs.c) pins its values */
    value[QW_DENSITY] = 0;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    CHECK(ir_ops(&ir, SGX535_FS_EXP2) == 1);
    qw_reference(QW_WIDE | QW_OVER | QW_FOG, &s, &want);
    CHECK(cache_same(&got, &want) && pass_type(&got) == 0u);
    printf("uniform fold: QuakeSpasm wide-lightmap world under fog: %u instructions\n",
           got.frame.instruction_count);
    CHECK(got.frame.instruction_count <= 13u);
    value[QW_DENSITY] = 1;
    /* its fullbright surfaces: Alpha is a fourth source, the F32 program on a target with
     * alpha; on the window's RGB8 target (no blend, alpha test or erratum object:
     * sgx535_fs_alpha_dead) the alpha-dead body, the chained ADD form, doubled twice (x 8) or
     * not (x 2, overbright alone), word for word the unguarded program's */
    for (unsigned wide = 0; wide < 2; wide++) {
        const uint32_t on = ~0u, off = 0;
        memcpy(&cb[QW_FULLBRIGHT], &on, sizeof(on));
        memcpy(&cb[QW_LIGHTMAP_WIDE], wide ? &on : &off, sizeof(on));
        value[QW_FULLBRIGHT] = ~0u, value[QW_LIGHTMAP_WIDE] = wide ? ~0u : 0u;
        const unsigned form = QW_OVER | QW_FULL | (wide ? QW_WIDE : 0u);
        qw_fold(world, fold, folds, value, &ir, &s, &got);
        qw_reference(form, &s, &want);
        CHECK(cache_same(&got, &want) && got.frame.instruction_count > 20u);
        const uint32_t f32 = got.frame.instruction_count;
        s.key.target = SGX535_FS_TARGET_RGB8;
        qw_fold(world, fold, folds, value, &ir, &s, &got);
        qw_reference(form, &s, &want);
        CHECK(cache_same(&got, &want) && pass_type(&got) == 0u &&
              got.frame.instruction_count == (wide ? 4u : 2u));
        printf("uniform fold: QuakeSpasm fullbright world%s on RGB8 %u -> %u instructions\n",
               wide ? " (wide lightmaps)" : "", f32, got.frame.instruction_count);
        /* a blend, an alpha test or the stencil erratum's object on RGB8: the alpha may be
         * read, the F32 body, word for word the unguarded program's (LESS: Alpha is 1.0, which
         * GREATER 128 passes everywhere, a test the draw drops) */
        for (unsigned g = 0; g < 3; g++) {
            struct poulsback_fragment_state t = s;
            if (g == 0) {
                t.key.blend = 1, t.blend_color = 0x80402010u;
                t.key.rgb_src = t.key.alpha_src = SGX535_FS_CONSTANT_COLOR;
                t.key.rgb_dst = t.key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
            } else if (g == 1)
                t.key.alpha_test = 1, t.feedback.alpha_func = 1, t.feedback.alpha_ref = 128;
            else
                t.key.stencil_pt = 1;
            qw_fold(world, fold, folds, value, &ir, &t, &got);
            qw_reference(form, &t, &want);
            CHECK(cache_same(&got, &want) && got.frame.instruction_count > 20u);
        }
        s.key.target = SGX535_FS_TARGET_B8G8R8A8;
    }
    value[QW_FULLBRIGHT] = 0;
    memset(&cb[QW_FULLBRIGHT], 0, (QW_ALPHA - QW_FULLBRIGHT) * sizeof(cb[0]));
    value[QW_OVERBRIGHT] = 0;
    value[QW_LIGHTMAP_WIDE] = 0;
    /* UseLightmapOnly with the alpha test on: unit 0 unread, 1.0 < 0.666 never discards */
    value[QW_LIGHTMAP_ONLY] = value[QW_ALPHA_TEST] = 1;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    CHECK(!ir_ops(&ir, SGX535_FS_KILL) && ir.sampler_mask == 2u && pass_type(&got) == 0u);
    value[QW_LIGHTMAP_ONLY] = value[QW_ALPHA_TEST] = 0;
    /* a density the key does not vouch for as +0.0, every guard false: the fog stays */
    value[QW_DENSITY] = 0;
    qw_fold(world, fold, folds, value, &ir, &s, &got);
    CHECK(ir_ops(&ir, SGX535_FS_EXP2) == 1 && !ir_ops(&ir, SGX535_FS_KILL));
    qw_reference(QW_FOG, &s, &want);
    CHECK(cache_same(&got, &want));
    ralloc_free(world);
}

/* The production constant binder supplies the captured volume depth to a USE read. */
static void volume_texsize(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "volume-size");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uvw = nir_load_interpolated_input(
        &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
    tex->coord_components = 3;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = GAMMA_UNIT;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uvw);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_output(&b, &tex->def, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "volume size");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    CHECK(f && !why);
    struct poulsback_fragment_texture t = {
        .form = {.result = SGX535_FS_RESULT_U8X4,
                 .linear = 1,
                 .wrap = {SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_HW, SGX535_FS_WRAP_HW}},
        .width = 32,
        .height = 16,
        .depth = 8,
        .handle = 77};
    struct poulsback_fragment_state state = {.height = 64,
                                             .key = {.colormask = 15},
                                             .isp = {.colormask = 15},
                                             .texture = {[GAMMA_UNIT] = &t}};
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    unsigned at = bound->constant_count;
    for (unsigned k = 0; k < bound->constant_count; k++)
        if (bound->constants[k] == 0x41000000u) {
            at = k;
            break;
        }
    CHECK(at < bound->constant_count);
    t.depth = 4;
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why && bound->constants[at] == 0x40800000u);
    t.depth = 0;
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why && bound->constants[at] == 0x3f800000u);
    t.form.linear = 0;
    t.form.padded_volume = SGX535_FS_VOLUME_ALIKE;
    t.width = 9;
    t.height = 7;
    t.depth = 3;
    t.stored_size[0] = 16;
    t.stored_size[1] = 8;
    t.stored_size[2] = 4;
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    const uint32_t expected[] = {0x3f100000u, 0x3d000000u, 0x3f080000u, 0x3f600000u, 0x3d800000u,
                                 0x3f500000u, 0x3f400000u, 0x3e000000u, 0x3f200000u};
    for (unsigned k = 0; k < sizeof(expected) / sizeof(expected[0]); k++) {
        bool found = false;
        for (unsigned j = 0; j < bound->constant_count; j++)
            found |= bound->constants[j] == expected[k];
        CHECK(found);
    }
    t.form.linear = 1;
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    const uint32_t logical[] = {0x41100000u, 0x40e00000u, 0x40400000u};
    for (unsigned k = 0; k < sizeof(expected) / sizeof(expected[0]); k++) {
        bool found = false;
        for (unsigned j = 0; j < bound->constant_count; j++)
            found |= bound->constants[j] == expected[k];
        CHECK(found);
    }
    for (unsigned k = 0; k < sizeof(logical) / sizeof(logical[0]); k++) {
        bool found = false;
        for (unsigned j = 0; j < bound->constant_count; j++)
            found |= bound->constants[j] == logical[k];
        CHECK(found);
    }
    /* mixed filters draw with the same logical sizes and volume scales beside the choice */
    for (uint8_t form = SGX535_FS_VOLUME_MIN_LINEAR; form <= SGX535_FS_VOLUME_MAG_LINEAR; form++) {
        t.form.padded_volume = form;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why);
        for (unsigned k = 0; bound && k < sizeof(expected) / sizeof(expected[0]); k++) {
            bool found = false;
            for (unsigned j = 0; j < bound->constant_count; j++)
                found |= bound->constants[j] == expected[k];
            CHECK(found);
        }
        for (unsigned k = 0; bound && k < sizeof(logical) / sizeof(logical[0]); k++) {
            bool found = false;
            for (unsigned j = 0; j < bound->constant_count; j++)
                found |= bound->constants[j] == logical[k];
            CHECK(found);
        }
    }
    /* a mip filter draws with each level's words (level 0's the sampler's own triple), the
     * logical sizes, 1 / P per axis and the LOD words, and none of VOLUME_SCALE's map */
    t.form.padded_volume = SGX535_FS_VOLUME_MIP;
    t.form.volume_levels = 3;
    t.form.volume_filter = SGX535_FS_VOLUME_FILTER_MIN_LINEAR | SGX535_FS_VOLUME_FILTER_MAG_LINEAR |
                           SGX535_FS_VOLUME_FILTER_MIP_LINEAR;
    t.form.wrap[0] = SGX535_FS_WRAP_MIRRORED;
    for (unsigned k = 0; k < 3; k++)
        for (unsigned w = 0; w < 3; w++)
            t.level_words[k][0].word[w] = 0x10000000u * (w + 1u) + 0x100u * k + 0x55u;
    t.words = t.level_words[0][0];
    const float lod[4] = {0.25f, -2.5f, 6.5f, 3.875f};
    memcpy(t.lod, lod, sizeof(lod));
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    unsigned triple = 0;
    for (unsigned j = 0; bound && j + 2u < bound->constant_count; j++)
        triple += !memcmp(&bound->constants[j], t.words.word, 3u * sizeof(uint32_t));
    CHECK(triple == 1);
    const uint32_t inverse[] = {0x3d800000u, 0x3e000000u, 0x3e800000u},
                   mip[] = {0x3e800000u,
                            0xc0200000u,
                            0x40d00000u,
                            0x40780000u,
                            t.level_words[1][0].word[2],
                            t.level_words[2][0].word[1]};
    for (unsigned k = 0; bound && k < 12; k++) {
        const uint32_t word = k < 3 ? inverse[k] : k < 6 ? logical[k - 3u] : mip[k - 6u];
        bool found = false;
        for (unsigned j = 0; j < bound->constant_count; j++)
            found |= bound->constants[j] == word;
        CHECK(found);
    }
    for (unsigned j = 0; bound && j < bound->constant_count; j++)
        CHECK(bound->constants[j] != expected[2]); /* (N - 0.5) / P of S: no map constant */
    /* one word of the last level alone is another: the next draw has it in its constants */
    const uint32_t last_word = t.level_words[2][0].word[1] ^= 0x1000u;
    bool renewed = false;
    bound = poulsback_fragment_draw(f, &state, &why);
    for (unsigned j = 0; bound && j < bound->constant_count; j++)
        renewed |= bound->constants[j] == last_word;
    CHECK(renewed);
    t.form.volume_levels = SGX535_FS_MAX_VOLUME_LEVELS + 1u;
    CHECK(!poulsback_fragment_draw(f, &state, &why));
    t.form.volume_levels = 0;
    t.form.volume_filter = 0;
    t.form.wrap[0] = SGX535_FS_WRAP_BORDER;
    t.form.padded_volume = SGX535_FS_VOLUME_ALIKE;
    t.stored_size[2] = 0;
    CHECK(!poulsback_fragment_draw(f, &state, &why));
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

/* The varying sizes the vertex stage writes (docs/re/register.md, HW-TEX-003): a varying the
 * program reads as three components takes four, as one component two, two and four stay. */
static void varying_sizes(void)
{
    static const nir_shader_compiler_options options = {0};
    static const struct {
        unsigned read, written;
    } sizes[] = {{1, 2}, {2, 2}, {3, 4}, {4, 4}};
    for (unsigned size = 0; size < sizeof(sizes) / sizeof(sizes[0]); ++size) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "varying-size");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *var = nir_load_interpolated_input(
            &b, sizes[size].read, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *last = nir_channel(&b, var, sizes[size].read - 1u);
        nir_def *y = sizes[size].read > 1 ? nir_channel(&b, var, 1) : last;
        nir_def *z = sizes[size].read > 2 ? nir_channel(&b, var, 2) : last;
        nir_store_output(&b, nir_vec4(&b, nir_channel(&b, var, 0), y, z, last), zero,
                         .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "varying size");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        CHECK(f && !why);
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        CHECK(poulsback_fragment_tcs(f, tc) == 1 && tc[0].location == VARYING_SLOT_VAR0 &&
              tc[0].components == sizes[size].written);
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* A generic or gl_PointCoord varying of COMPONENTS components, smooth, read from LOCATION. */
static nir_def *varying_read(nir_builder *b, unsigned location, unsigned components)
{
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    return nir_load_interpolated_input(b, components, 32, bary, nir_imm_int(b, 0),
                                       .dest_type = nir_type_float32,
                                       .io_semantics = {.location = location, .num_slots = 1});
}

/* A core with flat_colours has them in the first slots, of four components each, and the other
 * inputs behind them in the same order. */
static void colour_slots(void)
{
    static const nir_shader_compiler_options options = {0};
    static const uint16_t slots[SGX_USE_CORES][4] = {
        [SGX_USE_SGX535] = {VARYING_SLOT_COL0, VARYING_SLOT_FOGC, VARYING_SLOT_TEX0,
                            VARYING_SLOT_BFC0},
        [SGX_USE_SGX545] = {VARYING_SLOT_COL0, VARYING_SLOT_BFC0, VARYING_SLOT_FOGC,
                            VARYING_SLOT_TEX0}};
    for (unsigned core = 0; core < SGX_USE_CORES; ++core) {
        static struct sgx535_fs_nir ir;
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "colour-slots");
        nir_def *sum = nir_imm_float(&b, 0.0f);
        for (unsigned k = 0; k < 4; ++k)
            sum = nir_fadd(&b, sum, varying_read(&b, slots[0][k], 1));
        nir_store_output(&b, nir_replicate(&b, sum, 4), nir_imm_int(&b, 0), .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "colour slots");
        CHECK(sgx535_fs_from_nir_reserved((uint8_t)core, b.shader, 0, &ir) == SGX535_FS_OK);
        for (unsigned k = 0; k < 4; ++k)
            CHECK(ir.varying_location[k] == slots[core][k] &&
                  ir.key.varying[k].components == (core == SGX_USE_SGX545 && k < 2 ? 4u : 2u));
        ralloc_free(b.shader);
    }
}

/* gl_PointCoord is the sprite's TC0 (HW-PNT-001): the slot of the fragment program before the
 * colour and every generic varying, two components however much of it is read (the coordinate
 * the hardware fills is UV), iterated as TC0; the others follow at TC1 on, and the colour keeps
 * its F32 form there. A direct texture read at gl_PointCoord is TEXISSUE TC0 with the
 * projective RHW form. Eleven slots are refused by name. */
static void point_coord_fragments(void)
{
    static const nir_shader_compiler_options options = {0};
    enum { ONLY, X_ONLY, VARYINGS, COLOUR, TEXTURE, ELEVEN };
    static const struct {
        unsigned count;
        struct {
            unsigned location, components;
        } tc[3];
    } want[] = {
        [ONLY] = {1, {{VARYING_SLOT_PNTC, 2}}},
        [X_ONLY] = {1, {{VARYING_SLOT_PNTC, 2}}},
        /* a vec4 and a vec3 (four, UVST) behind it */
        [VARYINGS] = {3,
                      {{VARYING_SLOT_PNTC, 2}, {VARYING_SLOT_VAR0, 4}, {VARYING_SLOT_VAR0 + 1, 4}}},
        [COLOUR] = {2, {{VARYING_SLOT_PNTC, 2}, {VARYING_SLOT_COL0, 4}}},
        [TEXTURE] = {1, {{VARYING_SLOT_PNTC, 2}}},
    };
    for (unsigned form = 0; form <= ELEVEN; ++form) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "point-coord");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *pc = varying_read(&b, VARYING_SLOT_PNTC, form == X_ONLY ? 1 : 2);
        nir_def *value = nir_vec4(&b, nir_channel(&b, pc, 0),
                                  nir_channel(&b, pc, form == X_ONLY ? 0 : 1), zero, zero);
        if (form == VARYINGS) {
            nir_def *v3 = varying_read(&b, VARYING_SLOT_VAR0 + 1, 3);
            value = nir_fadd(&b, value, varying_read(&b, VARYING_SLOT_VAR0, 4));
            value = nir_fadd(&b, value,
                             nir_vec4(&b, nir_channel(&b, v3, 0), nir_channel(&b, v3, 1),
                                      nir_channel(&b, v3, 2), zero));
        } else if (form == COLOUR)
            value = nir_fmul(&b, value, varying_read(&b, VARYING_SLOT_COL0, 4));
        else if (form == TEXTURE) {
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->coord_components = 2;
            tex->dest_type = nir_type_float32;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, pc);
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            value = &tex->def;
        } else if (form == ELEVEN)
            for (unsigned k = 0; k < SGX535_FS_MAX_VARYINGS; ++k)
                value = nir_fadd(&b, value, varying_read(&b, VARYING_SLOT_VAR0 + k, 4));
        nir_store_output(&b, value, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "point coord");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        if (form == ELEVEN) {
            CHECK(!f && why && strstr(why, "10 varyings"));
            ralloc_free(b.shader);
            continue;
        }
        CHECK(f && !why && poulsback_fragment_reads_point_coord(f) &&
              poulsback_fragment_reads_color(f) == (form == COLOUR));
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        CHECK(poulsback_fragment_tcs(f, tc) == want[form].count);
        for (unsigned k = 0; k < want[form].count; ++k)
            CHECK(tc[k].location == want[form].tc[k].location &&
                  tc[k].components == want[form].tc[k].components);
        struct sgx535_texture_layout layout;
        const struct sgx535_texture_sampler sampler = {
            .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
        const struct sgx535_texture_view view = {0};
        struct poulsback_fragment_texture source = {
            .form = {.result = SGX535_FS_RESULT_U8X4}, .handle = 42, .width = 4, .height = 4};
        CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 4,
                                         4, 1, 0, false) == SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x50000000, &source.words) ==
              SGX535_TEXTURE_OK);
        struct poulsback_fragment_state state = {
            .height = 32,
            .texture = {&source},
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15}};
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && bound->iteration_count == want[form].count);
        for (unsigned k = 0; k < bound->iteration_count; ++k) {
            const uint32_t douti = bound->iteration[k];
            if (form == TEXTURE) {
                /* TEXISSUE TC0, TEXPROJ RHW, no USE issue (the form of EMGD's texture reads) */
                CHECK(douti == 0x0c00f100u);
                continue;
            }
            /* USEISSUE TCk with the component field of the key; the colour in F32 */
            CHECK((douti >> 12 & 15u) == k &&
                  (douti >> 22 & 3u) + 1u == want[form].tc[k].components);
            CHECK(!!(douti & UINT32_C(1) << 20) ==
                  (want[form].tc[k].location == VARYING_SLOT_COL0));
        }
        if (form == TEXTURE)
            /* a read at the coordinate is SGX545's program's own */
            for (unsigned core = 0; core < SGX_USE_CORES; ++core) {
                static struct sgx535_fs_nir ir;
                static struct sgx535_fs_program program;
                CHECK(sgx535_fs_from_nir_reserved((uint8_t)core, b.shader, 0, &ir) == SGX535_FS_OK);
                CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &program) == SGX535_FS_OK);
                CHECK(program.iteration_count == 1 &&
                      program.iteration[0].texture == (core == SGX_USE_SGX535));
            }
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* The pixel PDS program takes twelve iterations and 24 outputs: a DOUTU, a DOUTI per iteration and a
 * DOUTT per texture read. A direct read is an iteration of its own (its coordinate varying is not
 * iterated), so the reads past either limit are the USE's, and one more where an alpha test's ZABS
 * needs the issue; the draw is taken, and one without the test keeps its words. A packed row is a
 * blur whose varyings hold two coordinates each. The units share one texture, so the draw's BO list
 * does not refuse first. */
static void pixel_pds_outputs(void)
{
    static const nir_shader_compiler_options options = {0};
    static const struct {
        unsigned reads;
        bool packed, varying;
        unsigned direct[2]; /* without and with the alpha test */
    } rows[] = {
        {11, false, false, {11, 11}}, {11, false, true, {11, 9}}, {12, false, false, {11, 10}},
        {12, false, true, {10, 9}},   {12, true, false, {10, 9}}, {14, true, false, {8, 7}},
        {14, true, true, {6, 5}},
    };
    struct sgx535_texture_layout layout;
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    struct poulsback_fragment_texture source = {
        .form = {.result = SGX535_FS_RESULT_U8X4}, .handle = 42, .width = 4, .height = 4};
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 4, 4,
                                     1, 0, false) == SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x50000000, &source.words) ==
          SGX535_TEXTURE_OK);
    for (unsigned row = 0; row < sizeof(rows) / sizeof(rows[0]); ++row) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "pixel-pds-outputs");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *uv = rows[row].packed ? NULL : varying_read(&b, VARYING_SLOT_VAR0, 2),
                *value = NULL;
        for (unsigned read = 0; read < rows[row].reads; ++read) {
            const unsigned unit = rows[row].packed ? 0 : read;
            if (rows[row].packed)
                uv = nir_channels(&b, varying_read(&b, VARYING_SLOT_VAR0 + read / 2u, 4),
                                  read & 1u ? 12u : 3u);
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->coord_components = 2;
            tex->dest_type = nir_type_float32;
            tex->texture_index = tex->sampler_index = unit;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            value = value ? nir_fadd(&b, value, &tex->def) : &tex->def;
        }
        if (rows[row].varying)
            value = nir_fadd(&b, value, varying_read(&b, VARYING_SLOT_VAR0 + 9, 4));
        nir_store_output(&b, value, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "pixel pds outputs");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        CHECK(f && !why);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15}};
        for (unsigned unit = 0; unit < rows[row].reads; ++unit)
            state.texture[unit] = &source;
        uint32_t instructions = 0;
        for (unsigned draw = 0; draw < 4; ++draw) {
            const unsigned test = draw & 1u;
            state.key.alpha_test = (uint8_t)test;
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
            CHECK(bound && !why);
            const uint32_t iterations = bound->iteration_count,
                           direct = (uint32_t)__builtin_popcount(bound->texture_mask);
            if (direct != rows[row].direct[test])
                fprintf(stderr, "pixel PDS row %u, test %u: %u direct reads\n", row, test, direct);
            CHECK(direct == rows[row].direct[test] && iterations <= 12u &&
                  1u + iterations + direct <= 24u);
            /* nothing left over for one more: a read left to the USE saves an issue at most */
            CHECK(direct == rows[row].reads || iterations == 12u);
            CHECK(test || !draw || bound->instruction_count == instructions);
            instructions = test ? instructions : bound->instruction_count;
            /* what the writer hands the pixel PDS builder is built */
            struct sgx535_pixel_pds_request request = {.temps = bound->temps,
                                                       .phase2 = bound->phase2,
                                                       .iteration_count = bound->iteration_count,
                                                       .texture_mask = bound->texture_mask,
                                                       .per_instance = bound->per_instance};
            struct sgx535_pixel_pds pds;
            memcpy(request.iteration, bound->iteration, bound->iteration_count * 4u);
            memcpy(request.texture, bound->texture, sizeof(request.texture));
            CHECK(sgx535_pixel_pds_build(&request, &pds));
        }
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

static void volume_border_draws(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "volume-read");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uvw = nir_load_interpolated_input(
        &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
    tex->coord_components = 3;
    tex->dest_type = nir_type_float32;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uvw);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_output(&b, &tex->def, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "volume read");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    CHECK(f && !why);
    /* the three-component coordinate is a UVST one: four components in the vertex output */
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    CHECK(poulsback_fragment_tcs(f, tc) == 1 && tc[0].components == 4);
    static const struct {
        enum sgx535_texel_format format;
        uint8_t result;
    } forms[] = {{SGX535_TEXEL_B8G8R8A8_UNORM, SGX535_FS_RESULT_U8X4},
                 {SGX535_TEXEL_U8, SGX535_FS_RESULT_U8},
                 {SGX535_TEXEL_U8U8, SGX535_FS_RESULT_U88},
                 {SGX535_TEXEL_R16G16B16A16_FLOAT, SGX535_FS_RESULT_F16X4},
                 {SGX535_TEXEL_R32G32B32A32_FLOAT, SGX535_FS_RESULT_F32X4}};
    for (unsigned form = 0; form < sizeof(forms) / sizeof(forms[0]); ++form) {
        struct sgx535_texture_layout layout;
        const struct sgx535_texture_sampler sampler = {.wrap = {SGX535_WRAP_CLAMP_TO_EDGE,
                                                                SGX535_WRAP_CLAMP_TO_EDGE,
                                                                SGX535_WRAP_CLAMP_TO_EDGE}};
        const struct sgx535_texture_view view = {0};
        struct poulsback_fragment_texture source = {
            .form = {.result = forms[form].result},
            .handle = 42,
            .width = 8,
            .height = 4,
            .border = {0x3e000000, 0x3e800000, 0x3f000000, 0x3f800000}};
        CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_3D, forms[form].format, 8, 4, 2, 0,
                                         false) == SGX535_TEXTURE_OK);
        source.plane_bytes = layout.planes > 1 ? layout.plane_bytes : 0;
        CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x50000000, &source.words) ==
              SGX535_TEXTURE_OK);
        struct poulsback_fragment_state state = {
            .height = 32,
            .texture = {&source},
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15}};
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why);
        /* its third component is iterated whole: TC0 (issue 0) with the component field 3 */
        CHECK(bound->iteration_count && (bound->iteration[0] >> 12 & 15u) == 0 &&
              (bound->iteration[0] >> 22 & 3u) == 3u);
        const uint64_t unwrapped = bound->id;
        source.form.wrap[2] = SGX535_FS_WRAP_BORDER;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && bound->id != unwrapped && bound->texture_bo_count == 1 &&
              bound->texture_bo[0] == source.handle);
        source.form.wrap[2] = SGX535_FS_WRAP_HW;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && bound->id == unwrapped);
        for (unsigned mask = 1; mask < 8; ++mask) {
            for (unsigned k = 0; k < 3; ++k)
                source.form.wrap[k] = mask >> k & 1u ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
            bound = poulsback_fragment_draw(f, &state, &why);
            CHECK(bound && !why && bound->texture_bo_count == 1 &&
                  bound->texture_bo[0] == source.handle);
        }
    }
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

/* Bind production sampler words to compiled Gallium NIR and inspect the
 * linked program's DOUTT/SA sources, including when the cached body is reused. */
static void gamma_draws(void)
{
    static const unsigned word[4] = {1, 0, 0, 1}, lane[4] = {0, 2, 0, 2};
    struct pipe_resource r = {.target = PIPE_TEXTURE_2D,
                              .format = PIPE_FORMAT_B8G8R8A8_SRGB,
                              .width0 = 4,
                              .height0 = 4,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}, .srgb = true};
    const struct sgx535_texture_view view = {0};
    struct sgx535_texture_layout layout;
    struct poulsback_fragment_texture t = {
        .form = {.result = SGX535_FS_RESULT_U16X4}, .width = 4, .height = 4, .handle = 77};
    const float scale[2] = {1.0f, 1.0f};
    struct poulsback_fragment_state s = {.height = 64,
                                         .cb0 = scale,
                                         .bytes = sizeof(scale),
                                         .key = {.colormask = 15},
                                         .isp = {.colormask = 15},
                                         .texture = {[GAMMA_UNIT] = &t}};
    struct poulsback_fragment *direct = gamma_fragment(GAMMA_DIRECT);
    struct poulsback_fragment *scaled = gamma_fragment(GAMMA_UNIFORM_SCALE);
    struct poulsback_fragment *varying = gamma_fragment(GAMMA_VARYING_SCALE);
    const struct poulsback_frame_fragment *bound;
    const char *refusal;
    struct sgx_texture_words stride_words;
    unsigned reads = 0, waits = 0, channels = 0, dest = 0, samplers = 0;

    CHECK(poulsback_texture_layout(SGX_USE_SGX535, &r, &layout) &&
          layout.type == SGX535_TEXTYPE_STRIDE);
    CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x100000u, &t.words) == SGX535_TEXTURE_OK);
    stride_words = t.words;
    bound = poulsback_fragment_draw(scaled, &s, &refusal);
    CHECK(bound && !refusal && !bound->texture_mask && bound->texture_bo_count == 1 &&
          bound->texture_bo[0] == t.handle);
    for (uint32_t i = 0; i < bound->instruction_count; i++) {
        const uint32_t lo = bound->words[2u * i], hi = bound->words[2u * i + 1u];
        if (hi >> 27 == 28) {
            const uint32_t sa = lo >> 7 & 127u;
            CHECK((hi & 0x00900f83u) == 0x400u && sa + 3u <= bound->constant_count &&
                  !memcmp(&bound->constants[sa], t.words.word, 3u * sizeof(uint32_t)));
            dest = lo >> 21 & 127u;
            reads++;
        } else if (hi == 0xf9200000u) {
            CHECK(reads == 1);
            waits++;
        } else if (hi >> 27 == 8 && (hi >> 9 & 7u) == 3 && (hi >> 6 & 7u) == 6) {
            CHECK(waits == 1 && channels < 4 && (lo >> 7 & 127u) == dest + word[channels] &&
                  (lo >> 16 & 3u) == lane[channels] && (lo & (1u << 18)));
            channels++;
        }
    }
    CHECK(reads == 1 && waits == 1 && channels == 4);
    const uint64_t id = bound->id;
    CHECK(poulsback_fragment_draw(varying, &s, &refusal));

    static const unsigned dimensions[][2] = {
        {1, 1},   {8, 4},    {17, 31},
        {63, 65}, {127, 95}, {SGX535_TEXTURE_MAX_SIZE, SGX535_TEXTURE_MAX_SIZE}};
    for (unsigned i = 0; i < ARRAY_SIZE(dimensions); ++i) {
        r.width0 = t.width = dimensions[i][0];
        r.height0 = t.height = dimensions[i][1];
        CHECK(poulsback_texture_layout(SGX_USE_SGX535, &r, &layout) &&
              layout.type == SGX535_TEXTYPE_STRIDE);
        CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x100000u, &t.words) ==
              SGX535_TEXTURE_OK);
        bound = poulsback_fragment_draw(scaled, &s, &refusal);
        CHECK(bound && !refusal && bound->id == id);
        /* Find the SMP's actual SA triple; preceding ALU may scale coordinates. */
        unsigned triples = 0;
        for (unsigned k = 0; k < bound->instruction_count; ++k)
            if (bound->words[2u * k + 1u] >> 27 == 28) {
                const unsigned at = bound->words[2u * k] >> 7 & 127u;
                CHECK(at + 3u <= bound->constant_count &&
                      !memcmp(&bound->constants[at], t.words.word, 3u * sizeof(uint32_t)));
                ++triples;
            }
        CHECK(triples == 1);
    }

    r.width0 = t.width = 4;
    r.height0 = t.height = 4;
    r.bind = PIPE_BIND_SAMPLER_VIEW;
    CHECK(poulsback_texture_layout(SGX_USE_SGX535, &r, &layout) &&
          layout.type == SGX535_TEXTYPE_2D);
    CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x100000u, &t.words) == SGX535_TEXTURE_OK);
    bound = poulsback_fragment_draw(direct, &s, &refusal);
    CHECK(bound && !refusal);
    for (uint32_t i = 0; i < bound->iteration_count; i++)
        if (bound->texture_mask >> i & 1u) {
            CHECK(!memcmp(&bound->texture[i], &t.words, sizeof(t.words)));
            samplers++;
        }
    CHECK(samplers == 1);
    bound = poulsback_fragment_draw(scaled, &s, &refusal); /* the same body reads twiddled texels */
    CHECK(bound && !refusal && bound->id == id);
    t.words = stride_words;
    bound = poulsback_fragment_draw(scaled, &s, &refusal);
    CHECK(bound && !refusal && bound->id == id);
    s.bytes = sizeof(float);
    CHECK(!poulsback_fragment_draw(scaled, &s, &refusal) && refusal);
    poulsback_fragment_destroy(varying);
    poulsback_fragment_destroy(scaled);
    poulsback_fragment_destroy(direct);
}

/* The draw's viewport as the MTE's words. */
static const uint32_t derivative_viewport[6] = {0x3f800000u, 0x3f000000u, 0x3f800000u,
                                                0x3f000000u, 0x3f000000u, 0x3f000000u};

/* The state of a draw with DEPTH and BLEND to a window (shared) or an FBO texture (not) of FORMAT,
 * with a depth attachment where a depth or stencil test is on. */
static void derivative_tested_state(enum pipe_format format, unsigned width, unsigned height,
                                    bool window, const struct pipe_depth_stencil_alpha_state *depth,
                                    const struct pipe_blend_state *blend,
                                    struct poulsback_fragment_state *state)
{
    struct pipe_resource zs = {.target = PIPE_TEXTURE_2D,
                               .format = PIPE_FORMAT_S8_UINT_Z24_UNORM,
                               .width0 = width,
                               .height0 = height,
                               .bind = PIPE_BIND_DEPTH_STENCIL};
    struct pipe_resource target = {.target = PIPE_TEXTURE_2D,
                                   .format = format,
                                   .width0 = width,
                                   .height0 = height,
                                   .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                                           (window ? PIPE_BIND_SHARED : 0)};
    struct pipe_framebuffer_state fb = {.width = width,
                                        .height = height,
                                        .nr_cbufs = 1,
                                        .cbufs = {{.texture = &target, .format = format}}};
    const struct pipe_rasterizer_state raster = {0};
    if (depth->depth_enabled || depth->stencil[0].enabled)
        fb.zsbuf = (struct pipe_surface){.texture = &zs, .format = zs.format};
    CHECK(poulsback_fragment_state(&raster, depth, blend, &(const struct pipe_blend_color){0},
                                   &(const struct pipe_stencil_ref){0}, &fb, false, state));
}

static void derivative_state(enum pipe_format format, unsigned width, unsigned height, bool window,
                             struct poulsback_fragment_state *state)
{
    derivative_tested_state(
        format, width, height, window, &(const struct pipe_depth_stencil_alpha_state){0},
        &(const struct pipe_blend_state){.rt = {{.colormask = PIPE_MASK_RGBA}}}, state);
}

/* A bound program kept past the next draw. */
struct bound_copy {
    struct poulsback_frame_fragment frame;
    uint32_t words[SGX535_FS_MAX_WORDS], constants[SGX535_FS_MAX_CONSTANTS];
};

static void bound_keep(struct bound_copy *copy, const struct poulsback_frame_fragment *bound)
{
    CHECK(2u * bound->instruction_count <= ARRAY_SIZE(copy->words) &&
          bound->constant_count <= ARRAY_SIZE(copy->constants));
    copy->frame = *bound;
    memcpy(copy->words, bound->words, 2u * bound->instruction_count * sizeof(copy->words[0]));
    memcpy(copy->constants, bound->constants, bound->constant_count * sizeof(copy->constants[0]));
}

/* Whether BOUND is the kept program: the USE words, iterations, constants and ISP words. */
static bool bound_same(const struct bound_copy *copy, const struct poulsback_frame_fragment *bound)
{
    const struct poulsback_frame_fragment *a = &copy->frame;
    return a->instruction_count == bound->instruction_count && a->temps == bound->temps &&
           a->phase2 == bound->phase2 && a->primary == bound->primary &&
           a->iteration_count == bound->iteration_count &&
           a->constant_count == bound->constant_count && a->isp_groups == bound->isp_groups &&
           !memcmp(copy->words, bound->words, 2u * a->instruction_count * sizeof(copy->words[0])) &&
           !memcmp(a->iteration, bound->iteration, sizeof(a->iteration)) &&
           !memcmp(copy->constants, bound->constants,
                   a->constant_count * sizeof(copy->constants[0])) &&
           !memcmp(a->isp, bound->isp, sizeof(a->isp));
}

static const enum pipe_format derivative_formats[] = {
    PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B5G6R5_UNORM,
    PIPE_FORMAT_A8_UNORM,       PIPE_FORMAT_B4G4R4A4_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM,
    PIPE_FORMAT_B5G5R5X1_UNORM, PIPE_FORMAT_R8_UNORM,       PIPE_FORMAT_R8G8_UNORM};
/* Every colour target takes a derivative draw: those whose tile is BGRA8, packed from the same four
 * bytes. They bind the same program, those without an alpha (no epilogue reads it) a shorter
 * alpha-dead body, and R8G8 one that exchanges red and blue. */
static void derivative_targets(struct poulsback_fragment *f)
{
    static struct bound_copy first;
    for (unsigned window = 0; window < 2; ++window)
        for (unsigned t = 0; t < ARRAY_SIZE(derivative_formats); ++t) {
            const float cb[9] = {7, 6, 5, 4, 3, window ? -1.0f : 1.0f, 2, 9, 8};
            const char *refusal = NULL;
            struct poulsback_fragment_state state;
            derivative_state(derivative_formats[t], 17, 31, window, &state);
            state.cb0 = cb;
            state.bytes = sizeof(cb);
            state.viewport = derivative_viewport;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal);
            if (!t)
                bound_keep(&first, bound);
            else if (!state.swap_rb)
                CHECK(bound_same(&first, bound) ||
                      (state.key.target == SGX535_FS_TARGET_RGB8 &&
                       bound->instruction_count < first.frame.instruction_count));
        }
}

/* Every test and colour operation takes a derivative draw, on a window and on an FBO alike. The
 * program's alpha is 1, so the alpha test is one that it fails. */
static void derivative_tests(struct poulsback_fragment *f)
{
    static const struct pipe_rt_blend_state replace = {.colormask = PIPE_MASK_RGBA},
                                            over = {
                                                .blend_enable = 1,
                                                .rgb_func = PIPE_BLEND_ADD,
                                                .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
                                                .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                                                .alpha_func = PIPE_BLEND_ADD,
                                                .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
                                                .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                                                .colormask = PIPE_MASK_RGBA};
    static const struct {
        struct pipe_depth_stencil_alpha_state depth;
        struct pipe_blend_state blend;
    } draws[] = {
        {.blend = {.rt = {over}}},
        {.depth = {.depth_enabled = 1, .depth_func = PIPE_FUNC_LESS}, .blend = {.rt = {over}}},
        {.depth = {.depth_enabled = 1, .depth_writemask = 1, .depth_func = PIPE_FUNC_LESS},
         .blend = {.rt = {replace}}},
        {.depth = {.stencil = {{.enabled = 1, .func = PIPE_FUNC_EQUAL, .valuemask = 0xff}}},
         .blend = {.rt = {over}}},
        /* a write mask without an operation, an operation without a write mask */
        {.depth = {.stencil = {{.enabled = 1,
                                .func = PIPE_FUNC_EQUAL,
                                .valuemask = 0xff,
                                .writemask = 0xff},
                               {.enabled = 1,
                                .func = PIPE_FUNC_NOTEQUAL,
                                .zpass_op = PIPE_STENCIL_OP_INCR,
                                .valuemask = 0xff}}},
         .blend = {.rt = {over}}},
        {.depth = {.stencil = {{.enabled = 1,
                                .func = PIPE_FUNC_EQUAL,
                                .zpass_op = PIPE_STENCIL_OP_INCR,
                                .valuemask = 0xff,
                                .writemask = 0xff}}},
         .blend = {.rt = {over}}},
        {.depth = {.stencil = {{.enabled = 1, .func = PIPE_FUNC_EQUAL, .valuemask = 0xff},
                               {.enabled = 1,
                                .func = PIPE_FUNC_EQUAL,
                                .fail_op = PIPE_STENCIL_OP_ZERO,
                                .valuemask = 0xff,
                                .writemask = 1}}},
         .blend = {.rt = {over}}},
        {.depth = {.alpha_enabled = 1, .alpha_func = PIPE_FUNC_LESS, .alpha_ref_value = .5f},
         .blend = {.rt = {replace}}},
        {.blend = {.logicop_enable = 1, .logicop_func = PIPE_LOGICOP_XOR, .rt = {replace}}},
        {.blend = {.rt = {{.colormask = PIPE_MASK_RGB}}}},
    };
    for (unsigned window = 0; window < 2; ++window)
        for (unsigned d = 0; d < ARRAY_SIZE(draws); ++d) {
            const float cb[9] = {7, 6, 5, 4, 3, window ? -1.0f : 1.0f, 2, 9, 8};
            const char *refusal = NULL;
            struct poulsback_fragment_state state;
            derivative_tested_state(PIPE_FORMAT_B8G8R8A8_UNORM, 17, 31, window, &draws[d].depth,
                                    &draws[d].blend, &state);
            state.cb0 = cb;
            state.bytes = sizeof(cb);
            state.viewport = derivative_viewport;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal && (bound->phase2 != 0) == draws[d].depth.alpha_enabled);
        }
}

static void derivative_bind(struct poulsback_fragment *f, unsigned axes)
{
    static const unsigned dimensions[][2] = {
        {1, 1}, {17, 31}, {65, 63}, {127, 95}, {SGX535_TEXTURE_MAX_SIZE, SGX535_TEXTURE_MAX_SIZE}};
    derivative_targets(f);
    derivative_tests(f);
    for (unsigned i = 0; i < ARRAY_SIZE(dimensions); ++i)
        for (unsigned window = 0; window < 2; ++window) {
            struct poulsback_fragment_state state;
            derivative_state(PIPE_FORMAT_B8G8R8A8_UNORM, dimensions[i][0], dimensions[i][1], window,
                             &state);
            float cb[9] = {7, 6, 5, 4, 3, window ? -1.0f : 1.0f, 2, 9, 8};
            const char *refusal = NULL;
            state.cb0 = cb;
            state.bytes = sizeof(cb);
            state.viewport = derivative_viewport;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal && bound->has_viewport);
            if (axes & 2) {
                uint32_t previous[SGX535_FS_MAX_CONSTANTS];
                const uint32_t count = bound->constant_count;
                const uint64_t id = bound->id;
                CHECK(count <= ARRAY_SIZE(previous));
                memcpy(previous, bound->constants, count * sizeof(previous[0]));
                cb[5] = -cb[5];
                bound = poulsback_fragment_draw(f, &state, &refusal);
                CHECK(bound && !refusal && bound->id == id && bound->constant_count == count);
                unsigned changed = 0;
                for (unsigned k = 0; k < count; ++k)
                    if (previous[k] != bound->constants[k]) {
                        CHECK((previous[k] ^ bound->constants[k]) == 0x80000000u);
                        ++changed;
                    }
                CHECK(changed == 1);
                cb[5] = -cb[5];
                state.bytes = 5 * sizeof(float);
                CHECK(!poulsback_fragment_draw(f, &state, &refusal) && refusal);
                state.bytes = sizeof(cb);
            }
        }
}

static void derivative_draws(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned axes = 1; axes <= 3; ++axes) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "derivative");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *varying = nir_load_interpolated_input(
            &b, axes == 3 ? 2 : 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *dx = nir_imm_float(&b, 0), *dy = dx, *one = nir_imm_float(&b, 1);
        if (axes & 1)
            dx = nir_ddx(&b, nir_channel(&b, varying, 0));
        if (axes & 2) {
            nir_def *transform = nir_load_uniform(&b, 4, 32, zero, .base = 5, .range = 4,
                                                  .dest_type = nir_type_float32);
            dy = nir_ddy(&b, nir_fmul(&b, nir_channel(&b, varying, axes == 3 ? 1 : 0),
                                      nir_channel(&b, transform, 0)));
        }
        nir_store_output(&b, nir_vec4(&b, dx, dy, one, one), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "derivative draw");
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        CHECK(f && !refusal);
        derivative_bind(f, axes);
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* Signed/absolute expressions, multiple varying slots and repeated/vector
 * gradients share one admission rule. The orientation word is not CB0[0],
 * and an unrelated user uniform participates in the derivative expression. */
static void derivative_expressions(void)
{
    static const nir_shader_compiler_options options = {0};
    static const unsigned swizzle[4] = {1, 3, 0, 2};
    for (unsigned form = 0; form < 5; ++form) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "derivative-expression");
        nir_def *zero = nir_imm_int(&b, 0), *one = nir_imm_float(&b, 1);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *vector = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *y = nir_load_interpolated_input(
            &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR1, .num_slots = 1});
        nir_def *scale =
            nir_load_uniform(&b, 1, 32, zero, .base = 2, .range = 1, .dest_type = nir_type_float32);
        nir_def *x = nir_fmul(&b, nir_channel(&b, vector, 0), scale), *color;
        if (form == 3) {
            color = nir_ddx(&b, nir_swizzle(&b, nir_fmul(&b, vector, scale), swizzle, 4));
        } else {
            nir_def *orientation = nir_load_uniform(&b, 4, 32, zero, .base = 5, .range = 4,
                                                    .dest_type = nir_type_float32);
            nir_def *sign = nir_channel(&b, orientation, 0), *dx, *dy, *blue, *alpha;
            if (form == 0)
                x = nir_fneg(&b, x), y = nir_fneg(&b, y);
            else if (form == 1 || form == 2)
                x = nir_fabs(&b, x), y = nir_fabs(&b, y);
            dx = nir_ddx(&b, x);
            dy = nir_ddy(&b, nir_fmul(&b, form == 4 ? scale : y, sign));
            blue = nir_imm_float(&b, 0), alpha = one;
            if (form == 1) {
                nir_def *condition = nir_flt(&b, nir_channel(&b, vector, 0), nir_imm_float(&b, 0));
                dx = nir_fmul(&b, dx, nir_bcsel(&b, condition, nir_imm_float(&b, -1), one));
            } else if (form == 2) {
                blue = nir_ddx(&b, nir_fneg(&b, x));
                alpha = nir_ddy(&b, nir_fmul(&b, nir_fneg(&b, y), sign));
            }
            color = nir_vec4(&b, dx, dy, blue, alpha);
        }
        nir_store_output(&b, color, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "derivative expressions");
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        CHECK(f && !refusal);
        derivative_bind(f, form == 3 ? 1u : 3u);
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* A derivative stays admitted when per-pixel conditionals around it flatten into selects, and in
 * flow that every pixel runs alike (the backend IR, not the NIR's block count, decides). Form 0:
 * over gl_FragCoord, as in fs-dfdx-accuracy, which only a window draw takes (its Y constants are
 * the window's); 1: a value merged from a branch, differentiated after the merge; 2: the derivative
 * in the branch; 3: a uniform branch the IR keeps (more instructions than the flatten limit); 4: a
 * derivative of what a loop sums and another in its body, two rounds that unroll; 5, refused: a
 * derivative of 16 bits; 6: one behind a discard in a loop to a uniform's bound; 7 and 8, refused:
 * one in such a loop that a pixel may also leave by itself, there in a uniform's branch (8). */
static void derivative_flow(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 9; ++form) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "derivative-flow");
        nir_def *zero = nir_imm_int(&b, 0), *color;
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *v = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        if (form == 0) {
            /* fs-dfdx-accuracy and fs-dfdy-accuracy: dFdx(x * y) against y, then a conditional */
            nir_def *coord = nir_load_frag_coord(&b);
            nir_def *x = nir_channel(&b, coord, 0), *y = nir_channel(&b, coord, 1);
            nir_def *xy = nir_fmul(&b, x, y);
            nir_def *orientation = nir_load_uniform(&b, 4, 32, zero, .base = 5, .range = 4,
                                                    .dest_type = nir_type_float32);
            nir_def *dx = nir_ddx(&b, xy);
            nir_def *dy = nir_ddy(&b, nir_fmul(&b, xy, nir_channel(&b, orientation, 0)));
            nir_def *off_x =
                nir_flt(&b, nir_imm_float(&b, 1e-3f), nir_fabs(&b, nir_fsub(&b, dx, y)));
            nir_def *off_y =
                nir_flt(&b, nir_imm_float(&b, 1e-3f), nir_fabs(&b, nir_fsub(&b, dy, x)));
            nir_if *nif = nir_push_if(&b, nir_ior(&b, off_x, off_y));
            nir_def *red = nir_imm_vec4(&b, 1, 0, 0, 1);
            nir_push_else(&b, nif);
            nir_def *green = nir_imm_vec4(&b, 0, 1, 0, 1);
            nir_pop_if(&b, nif);
            color = nir_if_phi(&b, red, green);
        } else if (form == 4) {
            nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
            nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
            nir_store_var(&b, i, zero, 1);
            nir_store_var(&b, sum, nir_channel(&b, v, 0), 1);
            nir_loop *loop = nir_push_loop(&b);
            nir_if *stop = nir_push_if(&b, nir_ige_imm(&b, nir_load_var(&b, i), 2));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, stop);
            nir_def *x = nir_load_var(&b, sum);
            nir_store_var(&b, sum, nir_fmul(&b, x, nir_fadd(&b, x, nir_ddx(&b, x))), 1);
            nir_store_var(&b, i, nir_iadd_imm(&b, nir_load_var(&b, i), 1), 1);
            nir_pop_loop(&b, loop);
            nir_def *d = nir_ddx(&b, nir_load_var(&b, sum));
            color = nir_vec4(&b, d, d, d, nir_imm_float(&b, 1));
        } else if (form == 5) {
            nir_def *d = nir_f2f32(&b, nir_ddx(&b, nir_f2f16(&b, nir_channel(&b, v, 0))));
            color = nir_vec4(&b, d, d, d, nir_imm_float(&b, 1));
        } else if (form >= 6) {
            nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
            nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
            nir_def *bound = nir_load_uniform(&b, 1, 32, zero, .base = 2, .range = 1,
                                              .dest_type = nir_type_float32),
                    *way = nir_load_uniform(&b, 1, 32, zero, .base = 3, .range = 1,
                                            .dest_type = nir_type_float32);
            nir_store_var(&b, i, nir_imm_float(&b, 0), 1);
            nir_store_var(&b, sum, nir_channel(&b, v, 0), 1);
            if (form == 6)
                nir_terminate_if(&b, nir_flt(&b, nir_channel(&b, v, 1), nir_imm_float(&b, .5f)));
            nir_loop *loop = nir_push_loop(&b);
            nir_def *x = nir_load_var(&b, sum);
            nir_def *leave = nir_fge(&b, nir_load_var(&b, i), bound);
            if (form > 6)
                leave = nir_ior(&b, leave, nir_flt(&b, nir_imm_float(&b, 9), x));
            nir_if *stop = nir_push_if(&b, leave);
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, stop);
            nir_if *some =
                form == 8 ? nir_push_if(&b, nir_flt(&b, way, nir_imm_float(&b, 0))) : NULL;
            nir_store_var(&b, sum, nir_fmul(&b, x, nir_fadd(&b, x, nir_ddx(&b, x))), 1);
            if (some)
                nir_pop_if(&b, some);
            nir_store_var(&b, i, nir_fadd_imm(&b, nir_load_var(&b, i), 1), 1);
            nir_pop_loop(&b, loop);
            nir_def *d = nir_load_var(&b, sum);
            color = nir_vec4(&b, d, d, d, nir_imm_float(&b, 1));
        } else {
            nir_def *condition =
                form == 3 ? nir_flt(&b,
                                    nir_load_uniform(&b, 1, 32, zero, .base = 2, .range = 1,
                                                     .dest_type = nir_type_float32),
                                    nir_imm_float(&b, 0))
                          : nir_flt(&b, nir_channel(&b, v, 0), nir_imm_float(&b, .5f));
            nir_def *first, *second;
            nir_if *nif = nir_push_if(&b, condition);
            if (form == 2) /* the derivative itself in the branch */
                first = nir_ddx(&b, nir_channel(&b, v, 1));
            else
                first = nir_fmul(&b, nir_channel(&b, v, 1), nir_imm_float(&b, 2));
            for (unsigned k = 0; form == 3 && k < 20; ++k)
                first = nir_fmul(&b, first, nir_channel(&b, v, k & 1u));
            nir_push_else(&b, nif);
            second = nir_fadd(&b, nir_channel(&b, v, 1), nir_imm_float(&b, 1));
            nir_pop_if(&b, nif);
            nir_def *merged = nir_if_phi(&b, first, second);
            nir_def *d = form == 2 ? merged : nir_ddx(&b, merged);
            color = nir_vec4(&b, d, d, d, nir_imm_float(&b, 1));
        }
        nir_store_output(&b, color, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "derivative flow");
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        if (form == 5 || form > 6) {
            CHECK(!f && refusal && (form == 5 || !strcmp(refusal, "derivatives")));
            ralloc_free(b.shader);
            continue;
        }
        CHECK(f && !refusal);
        if (form == 6) { /* its discard gives it a second phase, whatever the draw tests */
            struct poulsback_fragment_state state;
            const float cb[4] = {0, 0, 2, 0};
            derivative_state(PIPE_FORMAT_B8G8R8A8_UNORM, 17, 31, true, &state);
            state.cb0 = cb, state.bytes = sizeof(cb), state.viewport = derivative_viewport;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal && !bound->per_instance);
        } else if (form) {
            derivative_bind(f, 1);
        } else {
            struct poulsback_fragment_state state;
            const float cb[9] = {7, 6, 5, 4, 3, 3, 2, 9, 8};
            derivative_state(PIPE_FORMAT_B8G8R8X8_UNORM, 17, 31, true, &state);
            state.cb0 = cb, state.bytes = sizeof(cb), state.viewport = derivative_viewport;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal);
            /* the window's Y words: the height 31 and the sign -1 (cb0 holds neither) */
            unsigned height = 0, sign = 0;
            for (uint32_t k = 0; k < bound->constant_count; ++k) {
                height += bound->constants[k] == 0x41f80000u;
                sign += bound->constants[k] == 0xbf800000u;
            }
            CHECK(height == 1 && sign == 1);
            derivative_state(PIPE_FORMAT_B8G8R8A8_UNORM, 17, 31, false, &state);
            state.cb0 = cb, state.bytes = sizeof(cb), state.viewport = derivative_viewport;
            /* a colour-only FBO draws it, with the window's Y words: its height 31 and -1 */
            bound = poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal);
            height = sign = 0;
            for (uint32_t k = 0; k < bound->constant_count; ++k) {
                height += bound->constants[k] == 0x41f80000u;
                sign += bound->constants[k] == 0xbf800000u;
            }
            CHECK(height == 1 && sign == 1);
        }
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* A derivative beside a texture read: with every varying dead before the read (0), with one the
 * output reads after it (3) and with an integer uniform (5), where the gradient is the texel's (1),
 * the coordinate a gradient's (2) or the program reads gl_FragCoord (4). */
static void derivative_texture(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 6; form++) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "mixed-derivative");
        nir_def *zero = nir_imm_int(&b, 0), *quarter = nir_imm_float(&b, .25f);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *uv = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *q = nir_fadd(&b, uv, nir_fmul(&b, nir_fmul(&b, uv, uv), quarter));
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        nir_def *coords = nir_fadd(&b, quarter, nir_fmul(&b, quarter, q));
        if (form == 2)
            coords = nir_fadd(&b, coords, nir_ddx(&b, q));
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coords);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        nir_store_output(
            &b,
            nir_vec4(&b,
                     nir_ddx(&b, form == 1 ? nir_channel(&b, &tex->def, 0) : nir_channel(&b, q, 0)),
                     nir_ddy(&b, nir_channel(&b, q, 1)), nir_channel(&b, &tex->def, 0),
                     form == 3   ? nir_channel(&b, uv, 0)
                     : form == 4 ? nir_ddx(&b, nir_channel(&b, nir_load_frag_coord(&b), 0))
                     : form == 5 ? nir_i2f32(&b, nir_load_uniform(&b, 1, 32, zero, .range = 1,
                                                                  .dest_type = nir_type_int32))
                                 : nir_imm_float(&b, 1)),
            zero, .write_mask = 15, .src_type = nir_type_float32,
            .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "mixed derivative texture");
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        CHECK(f && !why);
        const int32_t cb[4] = {3};
        struct pipe_resource resource = {.target = PIPE_TEXTURE_2D,
                                         .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                         .width0 = 8,
                                         .height0 = 8,
                                         .depth0 = 1,
                                         .array_size = 1,
                                         .last_level = 1,
                                         .bind = PIPE_BIND_SAMPLER_VIEW};
        struct sgx535_texture_layout layout;
        const struct sgx535_texture_sampler sampler = {
            .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
        struct poulsback_fragment_texture texture = {.width = 8, .height = 8, .handle = 17};
        CHECK(poulsback_texture_layout(SGX_USE_SGX535, &resource, &layout));
        CHECK(sgx535_texture_words(&layout, &sampler, &(const struct sgx535_texture_view){0},
                                   0x100000u, &texture.words) == SGX535_TEXTURE_OK);
        struct poulsback_fragment_state state = {.cb0 = cb,
                                                 .bytes = sizeof(cb),
                                                 .key = {.colormask = 15},
                                                 .isp = {.object = SGX535_ISP_TRIANGLES},
                                                 .texture = {[0] = &texture}};
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && !bound->per_instance);
        unsigned samples = 0;
        for (uint32_t i = 0; i < bound->instruction_count; i++)
            if (bound->words[2u * i + 1u] >> 27 == 28) {
                /* no .skipinv, .syncs or wide bank; coordinates in primaries unless the output reads
                 * the varying they would replace */
                CHECK((bound->words[2u * i + 1u] & 0x00940004u) == (form == 3 ? 0u : 4u));
                samples++;
            }
        CHECK(samples == 1);
        /* biased coordinates (an NPOT LINEAR texture under CLAMP_TO_EDGE): a longer program with the
         * same sample */
        const uint32_t unbiased = bound->instruction_count;
        texture.form.apron = SGX535_FS_APRON_BIAS;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && !bound->per_instance && bound->instruction_count > unbiased);
        samples = 0;
        for (uint32_t i = 0; i < bound->instruction_count; i++)
            if (bound->words[2u * i + 1u] >> 27 == 28) {
                CHECK((bound->words[2u * i + 1u] & 0x00940004u) == (form == 3 ? 0u : 4u));
                samples++;
            }
        CHECK(samples == 1);
        texture.form.apron = SGX535_FS_APRON_NONE;
        texture.form.linear = true; /* USE's filter: four taps, in the invalid pixels too */
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && !bound->per_instance);
        samples = 0;
        for (uint32_t i = 0; i < bound->instruction_count; i++)
            if (bound->words[2u * i + 1u] >> 27 == 28) {
                CHECK(!(bound->words[2u * i + 1u] & 0x00800000u));
                samples++;
            }
        CHECK(samples == 4);
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* What a program may not hold beside a derivative. */
enum derivative_refusal {
    REFUSED_DDX_FINE,
    REFUSED_DDX_COARSE,
    REFUSED_DDY_FINE,
    REFUSED_DDY_COARSE,
    REFUSED_PARTIAL_OUTPUT, /* a colour written under a per-pixel condition */
    REFUSED_FLAT,
    REFUSED_IN_PIXEL_LOOP, /* the loop has an exit by pixel and no bound */
    REFUSED_BEHIND_PIXEL_LOOP,
    DERIVATIVE_REFUSALS
};

/* Reads unit UNIT of DIM at COORDS; EXTRA: a level, a bias or a reference of one half beside them,
 * or nir_tex_src_coord for none. */
static nir_def *derivative_read(nir_builder *b, unsigned unit, nir_def *coords,
                                enum glsl_sampler_dim dim, nir_tex_src_type extra)
{
    nir_def *half = nir_imm_float(b, .5f);
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, extra == nir_tex_src_coord ? 1 : 2);
    tex->op = extra == nir_tex_src_lod    ? nir_texop_txl
              : extra == nir_tex_src_bias ? nir_texop_txb
                                          : nir_texop_tex;
    tex->sampler_dim = dim;
    tex->coord_components = dim == GLSL_SAMPLER_DIM_2D ? 2 : 3;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->is_shadow = extra == nir_tex_src_comparator;
    coords = nir_vec3(b, nir_channel(b, coords, 0), nir_channel(b, coords, 1), half);
    tex->src[0] =
        nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, coords, tex->coord_components));
    if (tex->num_srcs == 2)
        tex->src[1] = nir_tex_src_for_ssa(extra, half);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
static nir_def *derivative_read_2d(nir_builder *b, unsigned unit, nir_def *coords)
{
    return derivative_read(b, unit, coords, GLSL_SAMPLER_DIM_2D, nir_tex_src_coord);
}

static void derivative_refusals(void)
{
    static const nir_shader_compiler_options options = {0};
    for (enum derivative_refusal form = 0; form < DERIVATIVE_REFUSALS; ++form) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "derivative-refusal");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *v = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *x = nir_channel(&b, v, 0);
        if (form == REFUSED_IN_PIXEL_LOOP || form == REFUSED_BEHIND_PIXEL_LOOP) {
            nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
            nir_store_var(&b, sum, x, 1);
            nir_loop *loop = nir_push_loop(&b);
            nir_def *at = nir_load_var(&b, sum);
            nir_break_if(&b, nir_fge(&b, at, nir_channel(&b, v, 1)));
            if (form == REFUSED_IN_PIXEL_LOOP)
                at = nir_fadd(&b, at, nir_ddx(&b, at));
            nir_store_var(&b, sum, nir_fadd_imm(&b, at, .125f), 1);
            nir_pop_loop(&b, loop);
            x = nir_load_var(&b, sum);
        }
        nir_def *d = form == REFUSED_DDX_FINE        ? nir_ddx_fine(&b, x)
                     : form == REFUSED_DDX_COARSE    ? nir_ddx_coarse(&b, x)
                     : form == REFUSED_DDY_FINE      ? nir_ddy_fine(&b, x)
                     : form == REFUSED_DDY_COARSE    ? nir_ddy_coarse(&b, x)
                     : form == REFUSED_IN_PIXEL_LOOP ? x
                                                     : nir_ddx(&b, x);
        if (form == REFUSED_PARTIAL_OUTPUT) {
            nir_push_if(&b, nir_flt(&b, x, nir_imm_float(&b, 0)));
            nir_store_output(&b, d, zero, .write_mask = 1, .src_type = nir_type_float32,
                             .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
            nir_pop_if(&b, NULL);
        } else if (form == REFUSED_FLAT) {
            d = nir_fadd(
                &b, d,
                nir_load_input(&b, 1, 32, zero, .dest_type = nir_type_float32,
                               .io_semantics = {.location = VARYING_SLOT_VAR1, .num_slots = 1}));
        }
        nir_store_output(&b, nir_vec4(&b, d, d, d, d), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "derivative refusals");
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        CHECK(!f && refusal && *refusal);
        ralloc_free(b.shader);
    }
}

/* What a word reads and writes: r0-127, pa0-127, i0-3 and p0-3. SA words and constants are the same
 * in every pixel. */
enum { TOUCH_PA = 128, TOUCH_I = 256, TOUCH_P = 260, TOUCHES = 264 };
struct touched {
    BITSET_DECLARE(reads, TOUCHES);
    BITSET_DECLARE(writes, TOUCHES);
    bool keeps; /* what it writes may keep its old value or bytes of it */
};
static void touch(BITSET_WORD *set, struct operand o, unsigned count)
{
    const unsigned first = o.kind == K_PA ? TOUCH_PA : o.kind == K_I ? TOUCH_I : 0;
    if (o.kind != K_R && o.kind != K_PA && o.kind != K_I)
        return;
    CHECK(first + o.number + count <= TOUCH_P);
    for (unsigned k = 0; k < count; k++)
        BITSET_SET(set, first + o.number + k);
}
static void word_touches(uint32_t w0, uint32_t w1, struct touched *t)
{
    static const uint8_t predicate[8] = {0, 1, 2, 3, 4, 1, 2, 0}, brief[4] = {0, 1, 2, 1};
    const struct operand temporary = {K_R, BITS(w0, 20, 14), 0}, data = {K_R, BITS(w0, 6, 0), 0};
    const unsigned op = w1 >> 27, flow = BITS(w1, 21, 20),
                   n = op <= 6 && w1 >> 21 & 1u ? BITS(w1, 15, 12) + 1u : 1u;
    unsigned p = predicate[BITS(w1, 26, 24)];
    char text[160];
    *t = (struct touched){0};
    CHECK(sgx535_sim_text(w0, w1, text, sizeof(text)));
    if (op == 16u || op == 18u)
        p = brief[BITS(w1, 26, 25)];
    else if (op == 31u)
        p = flow == 0 ? p : flow == 3u ? brief[BITS(w1, 10, 9)] : 0;
    if (p)
        BITSET_SET(t->reads, TOUCH_P + p - 1u);
    t->keeps = p != 0;
    if (op == 31u) {
        if (flow == 2u && BITS(w1, 26, 24) == 4u) /* a literal */
            touch(t->writes, dst(w0, w1, false), 1);
        else if (flow == 3u) {
            touch(t->reads, src0(w0, w1, 19), 1), touch(t->reads, src1(w0, w1), 1);
            touch(t->reads, src2(w0, w1), 1);
            if (BITS(w1, 26, 24) == 1u && w1 >> 6 & 1u)
                BITSET_SET(t->writes, TOUCH_P + BITS(w1, 8, 7));
        }
        return;
    }
    if (op == 28u) {
        touch(t->reads, src0(w0, w1, 18), BITS(w1, 11, 10) + 1u);
        if (BITS(w1, 9, 8))
            touch(t->reads, src2(w0, w1), BITS(w1, 9, 8) == 3u ? 4 : 1);
        touch(t->writes, (struct operand){w1 >> 7 & 1u ? K_PA : K_R, BITS(w0, 27, 21), 0}, 1);
        return;
    }
    /* imae, the loads and the stores: an address or factors, and what a store writes */
    if (op == 21u || op == 29u || op == 30u) {
        touch(t->reads, op == 21u || fetch4_word(w0, w1) ? temporary : src0(w0, w1, 18), 1);
        if (!fetch4_word(w0, w1) && !absolute_store_word(w0, w1))
            touch(t->reads, src1(w0, w1), 1);
        if (op == 30u)
            touch(t->reads, data, 1);
        else
            touch(t->writes,
                  op == 29u && !fetch4_word(w0, w1) ? (struct operand){K_R, BITS(w0, 27, 21), 0}
                                                    : dst(w0, w1, true),
                  fetch4_word(w0, w1) ? 4 : 1);
        return;
    }
    const bool conditional = op == 5u && BITS(w1, 10, 8);
    if ((op == 0u && !BITS(w1, 10, 9)) || op == 6u || conditional)
        touch(t->reads, src0(w0, w1, 99), n);
    touch(t->reads, src1(w0, w1), n);
    if (op != 1u && (op != 5u || conditional))
        touch(t->reads, src2(w0, w1), n);
    if (op == 9u) {
        BITSET_SET(t->writes, TOUCH_P + BITS(w1, 3, 2));
        if (!(w0 >> 20 & 1u))
            return;
    }
    touch(t->writes, dst(w0, w1, true), n);
    t->keeps |= (op == 8u && BITS(w1, 5, 2) != 15u) || op == 18u;
}

/* The first of COUNT words that computes, also through others, what a gradient, a read whose level
 * the unit takes from the quad or a branch takes, and that runs only in the quad's valid pixels
 * (.skipinv, w1 bit 23) as SKIPS says; -1: none. What is needed ahead of each word is found
 * backwards, over the branches, until nothing changes. */
static int quad_feeder(const uint32_t *words, uint32_t count, bool skips)
{
    static BITSET_DECLARE(needed[SGX535_FS_MAX_WORDS / 2u + 1u], TOUCHES);
    int found = -1;
    CHECK(count < ARRAY_SIZE(needed));
    memset(needed, 0, sizeof(needed));
    for (bool changed = true; changed;) {
        changed = false, found = -1;
        for (uint32_t k = count; k-- > 0;) {
            const uint32_t w0 = words[2u * k], w1 = words[2u * k + 1u], op = w1 >> 27;
            const bool branch = op == 31u && !BITS(w1, 21, 20) && BITS(w1, 8, 6) == 1u,
                       end = op == 31u && !BITS(w1, 21, 20) && !branch && w1 >> 18 & 1u;
            BITSET_DECLARE(now, TOUCHES) = {0};
            struct touched t;
            word_touches(w0, w1, &t);
            if (!end && !(branch && !BITS(w1, 26, 24)))
                BITSET_COPY(now, needed[k + 1u]);
            if (branch) {
                const int32_t to = (int32_t)k + (int32_t)(w0 & 0xfffu) - (w0 & 0x800u ? 0x1000 : 0);
                CHECK(to >= 0 && (uint32_t)to <= count);
                BITSET_OR(now, now, needed[to]);
            }
            BITSET_DECLARE(taken, TOUCHES);
            BITSET_AND(taken, now, t.writes);
            const bool feeds = !BITSET_IS_EMPTY(taken);
            if (feeds && (w1 >> 23 & 1u) == skips)
                found = (int)k;
            if (!t.keeps)
                BITSET_ANDNOT(now, now, t.writes);
            if (feeds || branch || op == 4u || (op == 28u && BITS(w1, 9, 8) != 2u))
                BITSET_OR(now, now, t.reads);
            if (!BITSET_EQUAL(now, needed[k])) {
                BITSET_COPY(needed[k], now);
                changed = true;
            }
        }
    }
    return found;
}
/* BOUND's gradients get their operands from every pixel of the quad; the bit set on one word that
 * feeds them is found. */
static void quad_feeders(const struct poulsback_frame_fragment *bound)
{
    static uint32_t words[SGX535_FS_MAX_WORDS];
    const uint32_t count = bound->instruction_count;
    CHECK(2u * count <= ARRAY_SIZE(words));
    memcpy(words, bound->words, 2u * count * sizeof(words[0]));
    CHECK(quad_feeder(words, count, true) == -1);
    const int at = quad_feeder(words, count, false);
    CHECK(at >= 0);
    words[2 * at + 1] |= 1u << 23;
    CHECK(quad_feeder(words, count, true) == at);
}

/* What a program with derivatives may take beside a smooth generic varying. */
enum derivative_shape {
    SHAPE_GENERIC,
    SHAPE_TEXCOORD,
    SHAPE_COLOR,
    SHAPE_SECONDARY_COLOR,
    SHAPE_POINT_COORD,
    SHAPE_FACING,
    SHAPE_POSITION_READ,
    SHAPE_OF_TEXEL,
    SHAPE_OF_COMPUTED_TEXEL,
    SHAPE_TEXEL_AT_TEXEL,
    SHAPE_TEXEL_AT_GRADIENT,
    SHAPE_TEXEL_AT_LEVEL,
    SHAPE_OF_TEXEL_AT_LEVEL,
    SHAPE_BIAS,
    SHAPE_CUBE,
    SHAPE_CUBE_LEVEL, /* at an explicit level */
    SHAPE_VOLUME,
    SHAPE_VOLUME_LEVEL,
    SHAPE_SHADOW,
    SHAPE_SHADOW_LEVEL,
    SHAPE_OWN_GRADIENTS, /* a read with gradients of its own, those of its coordinate */
    SHAPE_LOOP,
    SHAPE_LOOP_ARRAY, /* and a uniform array by the loop's counter */
    SHAPE_BRANCH,     /* a gradient in a branch that every pixel takes alike */
    SHAPE_RGB_ONLY,
    SHAPE_TABLE,   /* of a uniform array that is fetched from memory, at an integer uniform */
    SHAPE_SPILLED, /* of more uniforms than the registers hold: fetches at constant indexes */
    SHAPE_DISCARD, /* ahead of the gradients, which are the discarded pixels' too */
    SHAPE_DISCARD_BY_GRADIENT,
    SHAPE_DEPTH, /* a gradient written as the depth */
    DERIVATIVE_SHAPES
};
static nir_def *shape_input(nir_builder *b, unsigned location, unsigned components)
{
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    return nir_load_interpolated_input(b, components, 32, bary, nir_imm_int(b, 0),
                                       .dest_type = nir_type_float32,
                                       .io_semantics = {.location = location, .num_slots = 1});
}
/* dFdx, dFdy, fwidth and 1 */
static nir_def *shape_gradients(nir_builder *b, nir_def *v)
{
    nir_def *x = nir_channel(b, v, 0), *y = nir_channel(b, v, 1);
    return nir_vec4(b, nir_ddx(b, x), nir_ddy(b, y),
                    nir_fadd(b, nir_fabs(b, nir_ddx(b, y)), nir_fabs(b, nir_ddy(b, x))),
                    nir_imm_float(b, 1));
}
enum { SHAPE_UNIFORMS = 1024 }; /* dwords */
static struct poulsback_fragment *shape_fragment(enum derivative_shape shape)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "shape");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *v = shape_input(&b,
                             shape == SHAPE_TEXCOORD          ? VARYING_SLOT_TEX0
                             : shape == SHAPE_COLOR           ? VARYING_SLOT_COL0
                             : shape == SHAPE_SECONDARY_COLOR ? VARYING_SLOT_COL1
                             : shape == SHAPE_POINT_COORD     ? VARYING_SLOT_PNTC
                                                              : VARYING_SLOT_VAR0,
                             shape == SHAPE_COLOR || shape == SHAPE_SECONDARY_COLOR ? 4 : 2);
    v = nir_trim_vector(&b, v, 2);
    /* computed, so that a word feeds the gradient */
    nir_def *w = nir_fadd(&b, nir_fmul(&b, v, v),
                          nir_vec2(&b, nir_channel(&b, v, 1), nir_channel(&b, v, 0)));
    nir_def *c;
    if (shape == SHAPE_FACING) {
        nir_def *front = nir_load_front_face(&b, 1);
        c = nir_fmul(&b, shape_gradients(&b, w),
                     nir_bcsel(&b, front, nir_imm_float(&b, 1), nir_imm_float(&b, .5f)));
    } else if (shape == SHAPE_POSITION_READ) {
        nir_def *at = nir_fmul(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2), v);
        c = nir_fadd(&b, shape_gradients(&b, at), derivative_read_2d(&b, 0, w));
    } else if (shape == SHAPE_OF_TEXEL) {
        c = shape_gradients(&b, derivative_read_2d(&b, 0, v));
    } else if (shape == SHAPE_OF_COMPUTED_TEXEL) {
        c = shape_gradients(&b, derivative_read_2d(&b, 0, w));
    } else if (shape == SHAPE_TEXEL_AT_TEXEL) {
        c = nir_fadd(&b, derivative_read_2d(&b, 1, derivative_read_2d(&b, 0, w)),
                     shape_gradients(&b, w));
    } else if (shape == SHAPE_TEXEL_AT_GRADIENT) {
        nir_def *g = shape_gradients(&b, w);
        c = nir_fadd(&b, derivative_read_2d(&b, 0, nir_fadd(&b, w, nir_trim_vector(&b, g, 2))), g);
    } else if (shape == SHAPE_TEXEL_AT_LEVEL || shape == SHAPE_OF_TEXEL_AT_LEVEL) {
        c = derivative_read(&b, 0, w, GLSL_SAMPLER_DIM_2D, nir_tex_src_lod);
        c = shape == SHAPE_TEXEL_AT_LEVEL ? nir_fadd(&b, c, shape_gradients(&b, w))
                                          : shape_gradients(&b, c);
    } else if (shape >= SHAPE_BIAS && shape <= SHAPE_SHADOW_LEVEL) {
        const bool level =
            shape == SHAPE_CUBE_LEVEL || shape == SHAPE_VOLUME_LEVEL || shape == SHAPE_SHADOW_LEVEL;
        c = derivative_read(&b, 0, w,
                            shape == SHAPE_CUBE || shape == SHAPE_CUBE_LEVEL ? GLSL_SAMPLER_DIM_CUBE
                            : shape == SHAPE_VOLUME || shape == SHAPE_VOLUME_LEVEL
                                ? GLSL_SAMPLER_DIM_3D
                                : GLSL_SAMPLER_DIM_2D,
                            level                   ? nir_tex_src_lod
                            : shape == SHAPE_BIAS   ? nir_tex_src_bias
                            : shape == SHAPE_SHADOW ? nir_tex_src_comparator
                                                    : nir_tex_src_coord);
        if (shape == SHAPE_SHADOW_LEVEL) {
            nir_tex_instr *tex = nir_def_as_tex(c);
            b.cursor = nir_before_instr(&tex->instr);
            nir_tex_instr_add_src(tex, nir_tex_src_comparator, nir_channel(&b, w, 0));
            tex->is_shadow = true;
            b.cursor = nir_after_instr(&tex->instr);
        }
        c = nir_fadd(&b, shape_gradients(&b, c), shape_gradients(&b, w));
    } else if (shape == SHAPE_OWN_GRADIENTS) {
        c = derivative_read_2d(&b, 0, nir_ffract(&b, w));
        nir_tex_instr *tex = nir_def_as_tex(c);
        b.cursor = nir_before_instr(&tex->instr);
        tex->op = nir_texop_txd;
        nir_tex_instr_add_src(tex, nir_tex_src_ddx, nir_ddx(&b, w));
        nir_tex_instr_add_src(tex, nir_tex_src_ddy, nir_ddy(&b, w));
        b.cursor = nir_after_instr(&tex->instr);
    } else if (shape == SHAPE_LOOP || shape == SHAPE_LOOP_ARRAY) {
        nir_variable *n = nir_local_variable_create(b.impl, glsl_int_type(), "n");
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
        nir_def *rounds =
            nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
        nir_store_var(&b, n, zero, 1);
        nir_store_var(&b, sum,
                      nir_vec4(&b, nir_channel(&b, w, 0), nir_channel(&b, w, 1),
                               nir_channel(&b, w, 0), nir_channel(&b, w, 1)),
                      15);
        nir_push_loop(&b);
        nir_def *i = nir_load_var(&b, n), *at = nir_load_var(&b, sum);
        nir_break_if(&b, nir_ige(&b, i, rounds));
        nir_def *next = nir_fmul(&b, at, nir_fadd(&b, at, shape_gradients(&b, at)));
        if (shape == SHAPE_LOOP_ARRAY)
            next = nir_fadd(&b, next,
                            nir_load_uniform(&b, 4, 32, nir_imul_imm(&b, i, 4), .base = 4,
                                             .range = 32, .dest_type = nir_type_float32));
        nir_store_var(&b, sum, next, 15);
        nir_store_var(&b, n, nir_iadd_imm(&b, i, 1), 1);
        nir_pop_loop(&b, NULL);
        /* in SHAPE_LOOP the words behind the last gradient feed the next round's */
        c = nir_load_var(&b, sum);
        if (shape == SHAPE_LOOP_ARRAY)
            c = shape_gradients(&b, c);
    } else if (shape == SHAPE_BRANCH) {
        nir_def *on =
            nir_load_uniform(&b, 1, 32, zero, .base = 1, .range = 1, .dest_type = nir_type_float32);
        nir_if *nif = nir_push_if(&b, nir_flt(&b, on, nir_imm_float(&b, 0)));
        nir_def *far = w;
        for (unsigned k = 0; k < 20; ++k) /* too long to flatten */
            far = nir_fmul(&b, far, k & 1u ? v : w);
        far = shape_gradients(&b, far);
        nir_push_else(&b, nif);
        nir_def *near = nir_vec4(&b, on, on, on, on);
        nir_pop_if(&b, nif);
        c = nir_if_phi(&b, far, near);
    } else if (shape == SHAPE_TABLE) {
        nir_def *at =
            nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
        nir_def *entry = nir_load_uniform(&b, 2, 32, nir_imul_imm(&b, at, 4), .base = 4,
                                          .range = 1000, .dest_type = nir_type_float32);
        c = shape_gradients(&b, nir_fmul(&b, w, entry));
    } else if (shape == SHAPE_SPILLED) {
        for (unsigned k = 1; k < 80u; k++)
            w = nir_fadd(&b, nir_fmul(&b, w, v),
                         nir_load_uniform(&b, 2, 32, zero, .base = (int)(4u * k), .range = 2,
                                          .dest_type = nir_type_float32));
        c = shape_gradients(&b, w);
    } else {
        if (shape == SHAPE_DISCARD)
            nir_terminate_if(&b, nir_flt(&b, nir_channel(&b, v, 0), nir_channel(&b, v, 1)));
        c = shape_gradients(&b, w);
        if (shape == SHAPE_DISCARD_BY_GRADIENT)
            nir_terminate_if(&b, nir_flt(&b, nir_channel(&b, c, 2), nir_imm_float(&b, .5f)));
        if (shape == SHAPE_DEPTH)
            nir_store_output(&b, nir_channel(&b, c, 2), zero, .write_mask = 1,
                             .src_type = nir_type_float32,
                             .io_semantics = {.location = FRAG_RESULT_DEPTH, .num_slots = 1});
    }
    nir_store_output(&b, shape == SHAPE_RGB_ONLY ? nir_trim_vector(&b, c, 3) : c, zero,
                     .write_mask = shape == SHAPE_RGB_ONLY ? 7 : 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "derivative shape");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    if (!f)
        fprintf(stderr, "shape %u: %s\n", shape, refusal);
    CHECK(f && !refusal);
    ralloc_free(b.shader);
    return f;
}

/* Every shape into every target, under every test and colour operation, over triangles, lines and
 * points and with every sampled form that a derivative program takes: what feeds a gradient or a
 * read's level runs in the quad's invalid pixels, too. */
static void derivative_shapes(void)
{
    enum { FORMATS = ARRAY_SIZE(derivative_formats) };
    static const uint8_t objects[] = {SGX535_ISP_TRIANGLES, SGX535_ISP_LINES, SGX535_ISP_SPRITES};
    static const struct pipe_blend_state colours[] = {
        {.rt = {{.colormask = PIPE_MASK_RGBA}}},
        {.rt = {{.colormask = PIPE_MASK_RGB}}},
        {.logicop_enable = 1,
         .logicop_func = PIPE_LOGICOP_XOR,
         .rt = {{.colormask = PIPE_MASK_RGBA}}},
        {.rt = {{.blend_enable = 1,
                 .rgb_func = PIPE_BLEND_ADD,
                 .rgb_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA,
                 .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                 .alpha_func = PIPE_BLEND_ADD,
                 .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
                 .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                 .colormask = PIPE_MASK_RGBA}}}};
    static const struct pipe_depth_stencil_alpha_state tests[] = {
        {.depth_enabled = 0},
        {.alpha_enabled = 1, .alpha_func = PIPE_FUNC_LESS, .alpha_ref_value = .5f},
        {.depth_enabled = 1,
         .depth_writemask = 1,
         .depth_func = PIPE_FUNC_LESS,
         .stencil = {{.enabled = 1,
                      .func = PIPE_FUNC_EQUAL,
                      .zpass_op = PIPE_STENCIL_OP_INCR,
                      .valuemask = 0xff,
                      .writemask = 0xff}}}};
    enum {
        LEVEL = 1u << SHAPE_TEXEL_AT_LEVEL | 1u << SHAPE_OF_TEXEL_AT_LEVEL,
        CUBE = 1u << SHAPE_CUBE | 1u << SHAPE_CUBE_LEVEL,
        VOLUME = 1u << SHAPE_VOLUME | 1u << SHAPE_VOLUME_LEVEL,
        SHADOW = 1u << SHAPE_SHADOW | 1u << SHAPE_SHADOW_LEVEL,
        /* the forms that only a 2D colour read takes whose level the unit or USE chooses */
        IMPLICIT = LEVEL | CUBE | VOLUME | SHADOW | 1u << SHAPE_OWN_GRADIENTS,
    };
    /* What a program may read: the texel of every format, its wraps, and what else USE makes of a
     * read. WITHOUT has the shapes whose reads have no such form; all others must draw. */
    static const struct {
        struct sgx535_fs_sampler form;
        uint32_t without;
    } taken[] = {
        {{.result = SGX535_FS_RESULT_U8X4}},
        {{.result = SGX535_FS_RESULT_U8}},
        {{.wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}}},
        {{.result = SGX535_FS_RESULT_U8, .wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}}},
        {{.result = SGX535_FS_RESULT_U88}},
        {{.result = SGX535_FS_RESULT_U16}},
        {{.result = SGX535_FS_RESULT_F32}},
        {{.result = SGX535_FS_RESULT_F16X4}},
        {{.result = SGX535_FS_RESULT_F32X4}},
        {{.result = SGX535_FS_RESULT_D24S8}},
        {{.result = SGX535_FS_RESULT_U16X4, .storage = SGX535_FS_RESULT_U8X4}},
        {{.wrap = {SGX535_FS_WRAP_MIRRORED}}},
        {{.wrap = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER}}},
        {{.apron = SGX535_FS_APRON_BIAS}},
        {{.apron = SGX535_FS_APRON_COPY, .wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}}},
        {{.apron = SGX535_FS_APRON_CONTAINER}, IMPLICIT},
        {{.apron = SGX535_FS_APRON_CONTAINER, .container_unit_lod = 3}, IMPLICIT},
        {{.apron = SGX535_FS_APRON_CONTAINER,
          .container_unit_lod = 3,
          .wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}},
         IMPLICIT},
        {{.stride_levels = 3}, IMPLICIT},
        {{.fractional_lod_clamp = 1}},
        {{.linear = 1}},
        {{.linear = 1, .result = SGX535_FS_RESULT_F32X4}, CUBE | VOLUME},
        {{.linear = 1, .wrap = {SGX535_FS_WRAP_CLAMP}}},
        {{.linear = 1, .stride_levels = 3, .stride_mip_linear = 1}, CUBE | VOLUME | SHADOW},
        {{.result = SGX535_FS_RESULT_U16X4,
          .storage = SGX535_FS_RESULT_U8X4,
          .decode = SGX535_FS_DECODE_ALWAYS,
          .decode_linear = 1}},
        {{.padded_cube = SGX535_FS_PADDED_REMAP, .padded_levels = 1}, ~(uint32_t)CUBE},
        {{.padded_cube = SGX535_FS_PADDED_POT_CHAIN}, ~(uint32_t)CUBE},
        {{.linear = 1, .padded_volume = SGX535_FS_VOLUME_ALIKE}, ~(1u << SHAPE_VOLUME)},
    };
    static float cb[SHAPE_UNIFORMS] = {0, -1};
    const int32_t rounds = 3;
    memcpy(cb, &rounds, sizeof(rounds));
    for (enum derivative_shape shape = 0; shape < DERIVATIVE_SHAPES; shape++) {
        struct poulsback_fragment *f = shape_fragment(shape);
        const uint32_t units = poulsback_fragment_samplers(f);
        const bool other = shape >= SHAPE_BIAS && shape <= SHAPE_SHADOW_LEVEL,
                   shadow = shape == SHAPE_SHADOW || shape == SHAPE_SHADOW_LEVEL;
        const char *refusal = NULL;
        const struct poulsback_fragment_texture texture = {.width = 32,
                                                           .height = 32,
                                                           .depth = 32,
                                                           .stored_size = {32, 32, 32},
                                                           .plane_bytes = 4096,
                                                           .handle = 77};
        struct poulsback_fragment_texture t[2] = {texture, texture};
        t[1].handle = 78;
        struct poulsback_fragment_state s;
        for (unsigned form = 0; form < (units ? ARRAY_SIZE(taken) : 1u); form++)
            for (unsigned k = 0;
                 k < 4u * FORMATS * ARRAY_SIZE(tests) * ARRAY_SIZE(colours) * ARRAY_SIZE(objects);
                 k += form < 4u && !other ? 1u : 13u) {
                const unsigned at = k / (4u * FORMATS), test = at % ARRAY_SIZE(tests);
                derivative_tested_state(derivative_formats[k / 4u % FORMATS], 32, 32, false,
                                        &tests[test],
                                        &colours[at / ARRAY_SIZE(tests) % ARRAY_SIZE(colours)], &s);
                s.isp.object = objects[at / (ARRAY_SIZE(tests) * ARRAY_SIZE(colours))];
                s.flat = k & 1u, s.clamped = k >> 1 & 1u;
                s.cb0 = cb, s.bytes = sizeof(cb), s.viewport = derivative_viewport;
                for (unsigned u = 0; u < 2; u++) {
                    t[u].form = taken[form].form;
                    if (shadow)
                        t[u].form.result = SGX535_FS_RESULT_D24S8, t[u].form.compare = 4;
                    s.texture[u] = units >> u & 1u ? &t[u] : NULL;
                }
                const struct poulsback_frame_fragment *bound =
                    poulsback_fragment_draw(f, &s, &refusal);
                if (!bound && taken[form].without >> shape & 1u)
                    continue;
                if (!bound)
                    fprintf(stderr, "shape %u form %u state %u: %s\n", shape, form, k, refusal);
                CHECK(bound && !refusal && !bound->per_instance);
                quad_feeders(bound);
            }
        poulsback_fragment_destroy(f);
    }
}

/* Two units read one varying: one of them moves to a coordinate of its own, unless the program
 * takes a gradient. */
static void derivative_twins(void)
{
    static const nir_shader_compiler_options options = {0};
    static const uint8_t group[SGX535_FS_MAX_SAMPLERS] = {[1] = 1};
    for (unsigned gradient = 0; gradient < 2; gradient++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "twins");
        nir_def *v = shape_input(&b, VARYING_SLOT_VAR0, 2);
        nir_def *c = nir_fadd(&b, derivative_read_2d(&b, 0, v), derivative_read_2d(&b, 1, v));
        if (gradient)
            c = nir_fadd(&b, c, shape_gradients(&b, v));
        nir_store_output(&b, c, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        CHECK(f && !refusal && poulsback_fragment_twin_candidates(f) == 3u);
        struct poulsback_fragment *twins = poulsback_fragment_create_twins(f, group);
        CHECK((twins == NULL) == (gradient == 1u));
        if (twins)
            poulsback_fragment_destroy(twins);
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* An alpha test that passes for every pixel is none (poulsback_fragment.c tested_state). An
 * ALWAYS test, whatever the alpha (an RGBA texel, a varying, any uniform, a border read), or a draw
 * whose alpha is an RGB view's, the constant 1.0 or a float uniform at 1.0 (QuakeSpasm's warp:
 * Mesa's GL_REPLACE of an RGB texture takes the current colour's alpha; GL_MODULATE multiplies
 * the two), under a function that passes 255 against the byte reference, has the words of the
 * same draw with the test off: opaque, blended (pass type 1), masked, stencilled, or the
 * punch-through object a discard or the stencil erratum makes anyway. Under other functions, an
 * RGBA texel, a varying, a uniform not exactly 1.0 (0.75, -0.0, 1.0000001, NaN), an int or bool
 * uniform, a border read (CLAMP_TO_BORDER, linear GL_CLAMP) and the byte boundaries keep the
 * test; under every function, a depth output, which the alpha test's link refuses, stays
 * refused. Each tested draw runs twice (a cache hit),
 * then under an RGBA view and a uniform of 0.75 and back, against fresh programs: the cache
 * flips both ways. */
enum {
    ALPHA_TEXEL,
    ALPHA_CONST,
    ALPHA_VARYING,
    ALPHA_UNIFORM,
    ALPHA_MODULATE,
    ALPHA_KILL,
    ALPHA_DEPTH,
    ALPHA_INT,
    ALPHA_BOOL
};
static struct poulsback_fragment *alpha_program(unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    if (form <= ALPHA_MODULATE && form != ALPHA_CONST)
        return cache_program(form == ALPHA_TEXEL     ? CACHE_REPLACE
                             : form == ALPHA_VARYING ? CACHE_COL0_ALONE
                             : form == ALPHA_UNIFORM ? CACHE_UNIFORM_ALONE
                                                     : CACHE_UNIFORM);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "alpha-one");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *integer =
        nir_load_uniform(&b, 1, 32, zero, .base = 7, .range = 1, .dest_type = nir_type_int32);
    nir_def *alpha = form == ALPHA_INT    ? nir_i2f32(&b, integer)
                     : form == ALPHA_BOOL ? nir_b2f32(&b, nir_ine_imm(&b, integer, 0))
                     : form == ALPHA_KILL ? nir_channel(&b, &tex->def, 3)
                                          : nir_imm_float(&b, 1.0f);
    if (form == ALPHA_KILL)
        nir_terminate_if(
            &b, nir_flt_imm(&b,
                            nir_load_interpolated_input(
                                &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                                .io_semantics = {.location = VARYING_SLOT_TEX1, .num_slots = 1}),
                            0.0));
    if (form == ALPHA_DEPTH)
        nir_store_output(&b, nir_channel(&b, uv, 0), zero, .write_mask = 1,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DEPTH, .num_slots = 1});
    nir_store_output(&b, nir_vector_insert_imm(&b, &tex->def, alpha, 3), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "alpha one");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    if (!f)
        fprintf(stderr, "alpha test elision: form %u refused: %s\n", form, why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    return f;
}
enum {
    ALPHA_PLAIN,
    ALPHA_BORDER,
    ALPHA_LINEAR_CLAMP,
    ALPHA_BLEND,
    ALPHA_MASKED,
    ALPHA_STENCIL,
    ALPHA_STENCIL_PT
};
enum { ALPHA_KEPT, ALPHA_DROPPED };
static void alpha_state(unsigned form, bool rgb, unsigned draw, uint32_t alpha, float cb[8],
                        struct poulsback_fragment_texture *t, struct poulsback_fragment_state *s)
{
    cache_state(CHANGES, cb, t, s);
    memcpy(&cb[7], &alpha, 4);
    if (form == ALPHA_INT || form == ALPHA_BOOL)
        cb[7] = 0, memcpy(&cb[7], &(const uint32_t){1}, 4);
    if (rgb)
        t->form.swizzle[3] = SGX535_FS_SWIZZLE_ONE;
    if (draw == ALPHA_BORDER)
        t->form.wrap[0] = t->form.wrap[1] = SGX535_FS_WRAP_BORDER;
    if (draw == ALPHA_LINEAR_CLAMP)
        t->form.linear = 1, t->form.wrap[0] = t->form.wrap[1] = SGX535_FS_WRAP_CLAMP;
    if (draw == ALPHA_BLEND) {
        s->key.blend = 1;
        s->key.rgb_src = s->key.alpha_src = SGX535_FS_SRC_ALPHA;
        s->key.rgb_dst = s->key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
    }
    if (draw == ALPHA_MASKED)
        s->key.colormask = s->isp.colormask = 0;
    if (draw == ALPHA_STENCIL || draw == ALPHA_STENCIL_PT) {
        const struct sgx535_isp_stencil face = {7, 3, 0xff, 0xff, 0, 0, 3};
        s->isp.stencil_test = 1, s->isp.front = s->isp.back = face;
        s->feedback.stencil_ref = 3, s->feedback.stencil_zpass = 3;
        s->key.stencil_pt = draw == ALPHA_STENCIL_PT;
    }
}
/* An alpha test that changes colour only (poulsback_fragment_alpha_translucent sets the key's
 * alpha_translucent, as gpu_fragment_bind does) links as one pass type 1 phase without feedback:
 * a texel's alpha (GL_REPLACE) under GREATER 0.5 with the depth test off, off with its write mask
 * set (GL writes no depth then), or ALWAYS without a write, and a colour mask. Every excluded
 * state keeps exactly the words of the draw without the bit: a depth test, a depth write under
 * ALWAYS, a stencil test, an active query, a blend, a logic op, a discard, a depth output, a line
 * object and a back face in polygon mode LINE. */
enum {
    AT_DEPTH_OFF,
    AT_WRITEMASK_ONLY,
    AT_ALWAYS_NO_WRITE,
    AT_MASKED,
    AT_DEPTH_LESS,
    AT_DEPTH_WRITE,
    AT_STENCIL,
    AT_QUERY,
    AT_BLEND,
    AT_LOGIC,
    AT_DISCARD,
    AT_DEPTH_OUTPUT,
    AT_LINES,
    AT_BACK_LINE
};
static void alpha_translucent_selection(void)
{
    for (unsigned c = AT_DEPTH_OFF; c <= AT_BACK_LINE; c++) {
        const unsigned form = c == AT_DISCARD        ? ALPHA_KILL
                              : c == AT_DEPTH_OUTPUT ? ALPHA_DEPTH
                                                     : ALPHA_TEXEL;
        const bool translucent = c <= AT_MASKED;
        struct poulsback_fragment *f = alpha_program(form);
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        struct cache_frame with, without;
        const char *why = NULL;
        float cb[8];
        alpha_state(form, false,
                    c == AT_STENCIL ? ALPHA_STENCIL
                    : c == AT_BLEND ? ALPHA_BLEND
                                    : ALPHA_PLAIN,
                    0x3f000000u, cb, &t, &s);
        s.key.alpha_test = 1;
        s.feedback.alpha_func = PIPE_FUNC_GREATER, s.feedback.alpha_ref = 128;
        if (c == AT_WRITEMASK_ONLY)
            s.isp.depth_write = 1; /* feedback.depth_write stays 0: the test is off */
        if (c == AT_ALWAYS_NO_WRITE)
            s.isp.depth_test = 1, s.isp.depth_func = PIPE_FUNC_ALWAYS;
        if (c == AT_MASKED)
            s.key.colormask = s.isp.colormask = 5;
        if (c == AT_DEPTH_LESS)
            s.isp.depth_test = 1, s.isp.depth_func = s.feedback.depth_func = PIPE_FUNC_LESS;
        if (c == AT_DEPTH_WRITE) {
            s.isp.depth_test = 1, s.isp.depth_func = PIPE_FUNC_ALWAYS;
            s.isp.depth_write = s.feedback.depth_write = 1;
        }
        if (c == AT_QUERY)
            s.isp.vistest = 1;
        if (c == AT_LOGIC)
            s.key.logic = 1, s.key.logic_op = 6; /* XOR */
        if (c == AT_LINES)
            s.isp.object = SGX535_ISP_LINES;
        if (c == AT_BACK_LINE)
            s.isp.back_own = 1, s.isp.back_object = SGX535_ISP_LINETRI;
        s.key.alpha_translucent = poulsback_fragment_alpha_translucent(&s);
        CHECK(s.key.alpha_translucent ==
              (c != AT_DEPTH_LESS && c != AT_DEPTH_WRITE && c != AT_STENCIL && c != AT_QUERY &&
               c != AT_LINES && c != AT_BACK_LINE));
        cache_take(poulsback_fragment_draw(f, &s, &why), &with);
        s.key.alpha_translucent = 0;
        cache_take(poulsback_fragment_draw(f, &s, &why), &without);
        const uint32_t pass = with.frame.isp[0] >> 25 & 7u;
        if (translucent ? cache_same(&with, &without) || pass != 1 || with.frame.phase2
                        : !cache_same(&with, &without) || (with.drawn && pass == 1))
            fprintf(stderr, "alpha translucent: case %u pass type %u%s\n", c, pass,
                    cache_same(&with, &without) ? ", words of the draw without the bit" : "");
        CHECK(translucent
                  ? with.drawn && !cache_same(&with, &without) && pass == 1 && !with.frame.phase2
                  : cache_same(&with, &without) && (!with.drawn || pass != 1));
        poulsback_fragment_destroy(f);
    }
    /* an always-pass test is none (tested_state): with the bit it takes the very variant (its id)
     * of the draw without the test, not a second one */
    {
        struct poulsback_fragment *f = alpha_program(ALPHA_TEXEL);
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const struct poulsback_frame_fragment *bound;
        const char *why = NULL;
        float cb[8];
        uint64_t plain;
        alpha_state(ALPHA_TEXEL, false, ALPHA_PLAIN, 0x3f000000u, cb, &t, &s);
        bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why);
        plain = bound->id;
        s.key.alpha_test = 1, s.feedback.alpha_func = PIPE_FUNC_ALWAYS;
        s.key.alpha_translucent = poulsback_fragment_alpha_translucent(&s);
        bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(s.key.alpha_translucent && bound && !why && bound->id == plain);
        poulsback_fragment_destroy(f);
    }
}
static void alpha_test_elision(void)
{
    static const struct {
        unsigned form;
        bool rgb;
        unsigned draw;
        uint8_t func;
        float ref;
        uint32_t alpha; /* the uniform colour's alpha, F32 bits */
        unsigned outcome;
        uint32_t pass; /* the tested draw's ISPA pass type */
    } cases[] = {
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_CONST, false, ALPHA_PLAIN, PIPE_FUNC_GEQUAL, 0.5f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_EQUAL, 1.0f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_EQUAL, 0.5f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 254.0f / 255.0f, 0x3f800000u,
         ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.999f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 1.0f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_LEQUAL, 1.0f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_LEQUAL, 254.0f / 255.0f, 0x3f800000u, ALPHA_KEPT,
         4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_NOTEQUAL, 1.0f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_NOTEQUAL, 0.5f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_LESS, 1.0f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, PIPE_FUNC_NEVER, 0.0f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, false, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_VARYING, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED,
         0},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f400000u, ALPHA_KEPT, 4},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x80000000u, ALPHA_KEPT, 4},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800001u, ALPHA_KEPT, 4},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x7fc00000u, ALPHA_KEPT, 4},
        {ALPHA_INT, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0, ALPHA_KEPT, 4},
        {ALPHA_BOOL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0, ALPHA_KEPT, 4},
        {ALPHA_MODULATE, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED,
         0},
        {ALPHA_MODULATE, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f400000u, ALPHA_KEPT, 4},
        {ALPHA_MODULATE, false, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_BORDER, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_TEXEL, true, ALPHA_LINEAR_CLAMP, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT,
         4},
        {ALPHA_TEXEL, true, ALPHA_BLEND, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, false, ALPHA_BLEND, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_KEPT, 2},
        {ALPHA_TEXEL, true, ALPHA_MASKED, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_STENCIL, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED,
         0},
        {ALPHA_TEXEL, true, ALPHA_STENCIL_PT, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED,
         4},
        {ALPHA_KILL, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 4},
        {ALPHA_DEPTH, true, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 5},
        {ALPHA_DEPTH, false, ALPHA_PLAIN, PIPE_FUNC_GREATER, 0.666f, 0x3f800000u, ALPHA_DROPPED, 5},
        /* ALWAYS passes every alpha: dropped whatever its source; NEVER and a GEQUAL 0 that
         * passes every byte as well keep the test without a 1.0 alpha */
        {ALPHA_TEXEL, false, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.5f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_VARYING, true, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f400000u, ALPHA_DROPPED, 0},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 1.0f, 0x7fc00000u, ALPHA_DROPPED, 0},
        {ALPHA_INT, true, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0, ALPHA_DROPPED, 0},
        {ALPHA_MODULATE, false, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f400000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, true, ALPHA_BORDER, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 0},
        {ALPHA_TEXEL, false, ALPHA_BLEND, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 1},
        {ALPHA_TEXEL, false, ALPHA_STENCIL_PT, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED,
         4},
        {ALPHA_KILL, false, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 4},
        {ALPHA_DEPTH, false, ALPHA_PLAIN, PIPE_FUNC_ALWAYS, 0.0f, 0x3f800000u, ALPHA_DROPPED, 5},
        {ALPHA_TEXEL, false, ALPHA_PLAIN, PIPE_FUNC_NEVER, 0.0f, 0x3f800000u, ALPHA_KEPT, 4},
        {ALPHA_VARYING, true, ALPHA_PLAIN, PIPE_FUNC_GEQUAL, 0.0f, 0x3f800000u, ALPHA_KEPT, 4},
    };
    unsigned dropped = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct cache_frame frame[2], again, other, other_fresh, back;
        float cb[8];
        struct poulsback_fragment_texture t;
        struct poulsback_fragment_state s;
        const char *why = NULL;
        for (unsigned tested = 0; tested < 2; tested++) {
            struct poulsback_fragment *f = alpha_program(cases[i].form);
            alpha_state(cases[i].form, cases[i].rgb, cases[i].draw, cases[i].alpha, cb, &t, &s);
            if (tested) {
                s.key.alpha_test = 1;
                s.feedback.alpha_func = cases[i].func;
                s.feedback.alpha_ref = float_to_ubyte(cases[i].ref);
            }
            cache_take(poulsback_fragment_draw(f, &s, &why), &frame[tested]);
            CHECK(frame[tested].drawn && !why);
            if (tested) {
                cache_take(poulsback_fragment_draw(f, &s, &why), &again);
                CHECK(cache_same(&again, &frame[1]));
                /* the other state and back on the same program */
                t.form.swizzle[3] = SGX535_FS_SWIZZLE_SAME;
                cb[7] = 0.75f;
                cache_take(poulsback_fragment_draw(f, &s, &why), &other);
                struct poulsback_fragment *fresh = alpha_program(cases[i].form);
                cache_take(poulsback_fragment_draw(fresh, &s, &why), &other_fresh);
                poulsback_fragment_destroy(fresh);
                CHECK(cache_same(&other, &other_fresh));
                alpha_state(cases[i].form, cases[i].rgb, cases[i].draw, cases[i].alpha, cb, &t, &s);
                s.key.alpha_test = 1;
                s.feedback.alpha_func = cases[i].func;
                s.feedback.alpha_ref = float_to_ubyte(cases[i].ref);
                cache_take(poulsback_fragment_draw(f, &s, &why), &back);
                CHECK(cache_same(&back, &frame[1]));
            }
            poulsback_fragment_destroy(f);
        }
        const uint32_t pass = frame[1].frame.isp[0] >> 25 & 7u;
        const bool same = cache_same(&frame[1], &frame[0]);
        if (same != (cases[i].outcome == ALPHA_DROPPED) || pass != cases[i].pass)
            fprintf(stderr, "alpha test elision: case %u %s, pass type %u\n", i,
                    same ? "dropped the test" : "kept the test", pass);
        CHECK(same == (cases[i].outcome == ALPHA_DROPPED) && pass == cases[i].pass);
        CHECK(same || frame[1].frame.phase2);
        dropped += same;
    }
    CHECK(dropped == 27u);
}

/* FACTOR of a blend, by GL's table, for the pixel S over D under the blend colour K (alpha last) in
 * channel C. */
static float blend_factor(unsigned factor, const float s[4], const float d[4], const float k[4],
                          unsigned c)
{
    const float one_less = factor & 1u ? 1.0f : 0.0f, sign = factor & 1u ? -1.0f : 1.0f;
    switch (factor) {
    case SGX535_FS_ZERO:
        return 0.0f;
    case SGX535_FS_ONE:
        return 1.0f;
    case SGX535_FS_SRC_COLOR:
    case SGX535_FS_ONE_MINUS_SRC_COLOR:
        return one_less + sign * s[c];
    case SGX535_FS_DST_COLOR:
    case SGX535_FS_ONE_MINUS_DST_COLOR:
        return one_less + sign * d[c];
    case SGX535_FS_SRC_ALPHA:
    case SGX535_FS_ONE_MINUS_SRC_ALPHA:
        return one_less + sign * s[3];
    case SGX535_FS_DST_ALPHA:
    case SGX535_FS_ONE_MINUS_DST_ALPHA:
        return one_less + sign * d[3];
    case SGX535_FS_CONSTANT_COLOR:
    case SGX535_FS_ONE_MINUS_CONSTANT_COLOR:
        return one_less + sign * k[c];
    case SGX535_FS_CONSTANT_ALPHA:
    case SGX535_FS_ONE_MINUS_CONSTANT_ALPHA:
        return one_less + sign * k[3];
    default:
        return c == 3u ? 1.0f : MIN2(s[3], 1.0f - d[3]);
    }
}
/* A blend whose result is the source where the source's alpha is 1.0 is none (poulsback_fragment.c
 * tested_state): each half ONE or SRC_ALPHA, ZERO or ONE_MINUS_SRC_ALPHA under ADD draws the words of
 * the draw with blending off, an opaque object. No other factor pair or equation is dropped unless
 * GL's arithmetic gives the source too, and an alpha that is not 1.0 keeps every blend. Drawn on
 * one program, so that its last draw and variants are taken both ways. */
static void opaque_blend_elision(void)
{
    static const float src[4] = {.25f, .5f, .75f, 1.0f}, dst[4] = {.625f, .125f, .375f, .5f},
                       constant[4] = {.875f, .75f, .125f, .25f};
    struct poulsback_fragment *f = alpha_program(ALPHA_UNIFORM);
    struct poulsback_fragment_texture t;
    struct poulsback_fragment_state s;
    struct cache_frame off, on, varied;
    const char *why = NULL;
    float cb[8];
    unsigned dropped = 0;
    alpha_state(ALPHA_UNIFORM, true, ALPHA_PLAIN, 0x3f800000u, cb, &t, &s);
    cache_take(poulsback_fragment_draw(f, &s, &why), &off);
    CHECK(off.drawn && !(off.frame.isp[0] >> 25 & 7u));
    /* one half's factors in I (SRC_ALPHA_SATURATE is a source factor only) with the other half's
     * fixed, then its equations */
    for (unsigned half = 0; half < 2; half++)
        for (unsigned i = 0; i < 15u * 14u + 4u; i++) {
            const unsigned a = i < 210u ? i / 14u : SGX535_FS_SRC_ALPHA,
                           b = i < 210u ? i % 14u : SGX535_FS_ONE_MINUS_SRC_ALPHA,
                           eq = i < 210u ? SGX535_FS_EQ_ADD : i - 209u;
            const bool named = eq == SGX535_FS_EQ_ADD &&
                               (a == SGX535_FS_ONE || a == SGX535_FS_SRC_ALPHA) &&
                               (b == SGX535_FS_ZERO || b == SGX535_FS_ONE_MINUS_SRC_ALPHA);
            bool source = true;
            alpha_state(ALPHA_UNIFORM, true, ALPHA_BLEND, 0x3f800000u, cb, &t, &s);
            if (half)
                s.key.alpha_src = (uint8_t)a, s.key.alpha_dst = (uint8_t)b,
                s.key.alpha_eq = (uint8_t)eq;
            else
                s.key.rgb_src = (uint8_t)a, s.key.rgb_dst = (uint8_t)b, s.key.rgb_eq = (uint8_t)eq;
            for (unsigned c = half ? 3u : 0u; c < (half ? 4u : 3u); c++) {
                const float x = src[c] * blend_factor(a, src, dst, constant, c),
                            y = dst[c] * blend_factor(b, src, dst, constant, c);
                source &= src[c] == (eq == SGX535_FS_EQ_ADD                ? x + y
                                     : eq == SGX535_FS_EQ_SUBTRACT         ? x - y
                                     : eq == SGX535_FS_EQ_REVERSE_SUBTRACT ? y - x
                                     : eq == SGX535_FS_EQ_MIN              ? MIN2(src[c], dst[c])
                                                                           : MAX2(src[c], dst[c]));
            }
            cache_take(poulsback_fragment_draw(f, &s, &why), &on);
            const bool same = cache_same(&on, &off);
            if (!on.drawn || same != named || (same && !source))
                fprintf(stderr, "opaque blend: %s factors %u, %u, equation %u: %s\n",
                        half ? "alpha" : "colour", a, b, eq,
                        !on.drawn ? why
                        : same    ? "dropped"
                                  : "kept");
            CHECK(on.drawn && same == named && (!same || source));
            dropped += same;
            cb[7] = 0.75f;
            cache_take(poulsback_fragment_draw(f, &s, &why), &varied);
            CHECK(varied.drawn && (varied.frame.isp[0] >> 25 & 7u) == 1u);
        }
    CHECK(dropped == 8u);
    /* the two halves together: dropped only where both give the source */
    dropped = 0;
    for (unsigned i = 0; i < 256; i++) {
        static const uint8_t factor[4] = {SGX535_FS_ZERO, SGX535_FS_ONE, SGX535_FS_SRC_ALPHA,
                                          SGX535_FS_ONE_MINUS_SRC_ALPHA};
        const uint8_t k[4] = {factor[i & 3u], factor[i >> 2 & 3u], factor[i >> 4 & 3u],
                              factor[i >> 6]};
        bool named = true;
        for (unsigned h = 0; h < 4; h += 2)
            named &= (k[h] == SGX535_FS_ONE || k[h] == SGX535_FS_SRC_ALPHA) &&
                     (k[h + 1] == SGX535_FS_ZERO || k[h + 1] == SGX535_FS_ONE_MINUS_SRC_ALPHA);
        alpha_state(ALPHA_UNIFORM, true, ALPHA_BLEND, 0x3f800000u, cb, &t, &s);
        s.key.rgb_src = k[0], s.key.rgb_dst = k[1], s.key.alpha_src = k[2], s.key.alpha_dst = k[3];
        cache_take(poulsback_fragment_draw(f, &s, &why), &on);
        CHECK(on.drawn && cache_same(&on, &off) == named);
        dropped += named;
    }
    CHECK(dropped == 16u);
    poulsback_fragment_destroy(f);

    /* the alpha's sources: a texel read as one, never the border's zero; an alpha test and a
     * discard beside the blend */
    static const struct {
        unsigned form;
        bool rgb;
        unsigned draw;
        uint32_t alpha;
        bool tested, dropped;
    } sources[] = {
        {ALPHA_TEXEL, true, ALPHA_PLAIN, 0x3f800000u, false, true},
        {ALPHA_TEXEL, false, ALPHA_PLAIN, 0x3f800000u, false, false},
        {ALPHA_TEXEL, true, ALPHA_BORDER, 0x3f800000u, false, false},
        {ALPHA_TEXEL, true, ALPHA_LINEAR_CLAMP, 0x3f800000u, false, false},
        {ALPHA_MODULATE, true, ALPHA_PLAIN, 0x3f800000u, false, true},
        {ALPHA_MODULATE, true, ALPHA_PLAIN, 0x3f7fffffu, false, false},
        {ALPHA_MODULATE, true, ALPHA_BORDER, 0x3f800000u, false, false},
        {ALPHA_MODULATE, false, ALPHA_PLAIN, 0x3f800000u, false, false},
        {ALPHA_VARYING, true, ALPHA_PLAIN, 0x3f800000u, false, false},
        {ALPHA_UNIFORM, true, ALPHA_PLAIN, 0x7fc00000u, false, false},
        {ALPHA_KILL, true, ALPHA_PLAIN, 0x3f800000u, false, true},
        {ALPHA_KILL, true, ALPHA_BORDER, 0x3f800000u, false, false},
        {ALPHA_TEXEL, true, ALPHA_PLAIN, 0x3f800000u, true, true},
        {ALPHA_TEXEL, false, ALPHA_PLAIN, 0x3f800000u, true, false},
        {ALPHA_TEXEL, true, ALPHA_BORDER, 0x3f800000u, true, false},
    };
    for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        f = alpha_program(sources[i].form);
        alpha_state(sources[i].form, sources[i].rgb, sources[i].draw, sources[i].alpha, cb, &t, &s);
        if (sources[i].tested) {
            s.key.alpha_test = 1;
            s.feedback.alpha_func = PIPE_FUNC_GREATER;
            s.feedback.alpha_ref = 128;
        }
        cache_take(poulsback_fragment_draw(f, &s, &why), &off);
        s.key.blend = 1;
        s.key.rgb_src = s.key.alpha_src = SGX535_FS_SRC_ALPHA;
        s.key.rgb_dst = s.key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        cache_take(poulsback_fragment_draw(f, &s, &why), &on);
        if (!on.drawn || cache_same(&on, &off) != sources[i].dropped)
            fprintf(stderr, "opaque blend: source %u: %s\n", i, on.drawn ? "wrong" : why);
        CHECK(off.drawn && on.drawn && cache_same(&on, &off) == sources[i].dropped);
        poulsback_fragment_destroy(f);
    }
}

/* Real NIR and cached binding retain side effects while ISP byte enables
 * suppress colour, including no-op blend/logic states with an API mask of15. */
static void no_colour_effects(void)
{
    static const nir_shader_compiler_options options = {0};
    /* an alpha below 1: GREATER 128 is a test (an alpha of 1.0 passes it everywhere: none) */
    const float rgba[4] = {.25f, .5f, .75f, .875f};
    for (unsigned effect = 0; effect < 4; effect++) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "visibility");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *color =
            nir_load_uniform(&b, 4, 32, zero, .range = 4, .dest_type = nir_type_float32);
        if (effect == 1)
            nir_terminate_if(&b, nir_flt(&b, nir_channel(&b, color, 3), nir_imm_float(&b, .5f)));
        if (effect == 2)
            nir_store_output(&b, nir_channel(&b, color, 0), zero, .write_mask = 1,
                             .src_type = nir_type_float32,
                             .io_semantics = {.location = FRAG_RESULT_DEPTH, .num_slots = 1});
        nir_store_output(&b, color, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "visibility with colour suppressed");
        const char *refusal = NULL;
        struct poulsback_fragment *f =
            poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
        CHECK(f && !refusal);
        for (unsigned mode = 0; mode < 3; mode++) {
            struct poulsback_fragment_state s = {
                .height = 64,
                .cb0 = rgba,
                .bytes = sizeof(rgba),
                .key = {.colormask = mode ? 15 : 0,
                        .alpha_test = effect == 0,
                        /* Linked keys use GL opcode order, after Gallium remapping. */
                        .logic = mode == 1,
                        .logic_op = 5,
                        .blend = mode == 2,
                        .rgb_src = SGX535_FS_ZERO,
                        .rgb_dst = SGX535_FS_ONE,
                        .alpha_src = SGX535_FS_ZERO,
                        .alpha_dst = SGX535_FS_ONE},
                .isp = {.colormask = mode ? 15 : 0,
                        .depth_test = 1,
                        .depth_write = 1,
                        .depth_func = PIPE_FUNC_LESS,
                        .vistest = 1},
                .feedback = {.depth_func = PIPE_FUNC_LESS,
                             .depth_write = 1,
                             .alpha_func = effect == 0 ? PIPE_FUNC_GREATER : PIPE_FUNC_ALWAYS,
                             .alpha_ref = 128}};
            const struct poulsback_fragment_state before = s;
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &refusal);
            CHECK(!memcmp(&s, &before, sizeof(s)));
            if (!bound || refusal || (bound->isp[1] & 0xf0u) || (bound->isp[1] & 15u) != 8u)
                fprintf(stderr, "no-colour effect %u mode %u: %s, ISP %08x %08x\n", effect, mode,
                        refusal ? refusal : "accepted", bound ? bound->isp[0] : 0,
                        bound ? bound->isp[1] : 0);
            CHECK(bound && !refusal && !(bound->isp[1] & 0xf0u) && (bound->isp[1] & 15u) == 8u);
            if (effect == 3) {
                CHECK(!bound->instruction_count && !bound->iteration_count &&
                      !bound->constant_count && (bound->isp[0] & 0x00200000u));
                continue;
            }
            CHECK(bound->instruction_count && bound->constant_count && bound->phase2 &&
                  !(bound->isp[0] & 0x00200000u) &&
                  (bound->isp[0] >> 25 & 7u) == (effect == 2 ? 5u
                                                 : mode      ? 2u
                                                             : 4u));
            const uint64_t id = bound->id;
            const uint32_t generation = bound->generation;
            bound = poulsback_fragment_draw(f, &s, &refusal);
            CHECK(bound && !refusal && bound->id == id && bound->generation == generation);
        }
        poulsback_fragment_destroy(f);
        ralloc_free(b.shader);
    }
}

/* A uniform colour in SA: a draw of unchanged state is the last draw's, one whose buffer holds
 * another colour (same buffer, as st updates it in place) takes that colour in a new generation. */
static void uniform_colour_redraw(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "uniform");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_store_output(&b,
                     nir_load_uniform(&b, 4, 32, zero, .range = 4, .dest_type = nir_type_float32),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    CHECK(f && !why);
    uint32_t rgba[4] = {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3f800000u}; /* .25 .5 .75 1 */
    struct poulsback_fragment_state s = {.height = 8,
                                         .cb0 = rgba,
                                         .bytes = sizeof(rgba),
                                         .key = {.colormask = 15},
                                         .isp = {.colormask = 15}};
    uint32_t generation = 0;
    /* a colour in [0, 1] alone is `mov o0, saN`: the packed word, R in byte 2 */
    for (unsigned draw = 0; draw < 4; draw++) {
        if (draw == 2)
            rgba[0] = 0x3e000000u; /* .125 */
        const uint32_t word = draw < 2 ? 0xff4080bfu : 0xff2080bfu;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &s, &why);
        CHECK(bound && !why);
        CHECK(!draw || bound->generation == generation + (draw == 2));
        generation = bound->generation;
        unsigned seen = 0;
        for (unsigned j = 0; j < bound->constant_count; j++)
            seen += bound->constants[j] == word;
        CHECK(seen == 1 && bound->instruction_count == 1u);
    }
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

static void isolated_loop_fragment(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "varying-loop");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *limit = nir_load_interpolated_input(
        &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_variable *count = nir_local_variable_create(b.impl, glsl_float_type(), "count");
    nir_variable *value = nir_local_variable_create(b.impl, glsl_vec4_type(), "value");
    nir_store_var(&b, count, nir_imm_float(&b, 0), 1);
    nir_store_var(&b, value, nir_imm_vec4(&b, .125f, .25f, .5f, .75f), 15);
    nir_loop *loop = nir_push_loop(&b);
    nir_def *current = nir_load_var(&b, count);
    nir_if *guard = nir_push_if(&b, nir_fge(&b, current, limit));
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, guard);
    const unsigned swizzle[4] = {1, 2, 3, 0};
    nir_store_var(&b, value, nir_swizzle(&b, nir_load_var(&b, value), swizzle, 4), 15);
    nir_store_var(&b, count, nir_fadd(&b, current, nir_imm_float(&b, 1)), 1);
    nir_pop_loop(&b, loop);
    nir_store_output(&b, nir_load_var(&b, value), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "isolated varying loop fixture");
    /* the same loop with an alpha of 1.0, which passes GREATER 0.666 everywhere
     * (sgx535_fs_alpha_one) */
    nir_shader *one = nir_shader_clone(NULL, b.shader);
    nir_builder ob = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(one)));
    nir_foreach_block(block, nir_shader_get_entrypoint(one)) nir_foreach_instr(instr, block)
    {
        nir_intrinsic_instr *store;
        if (instr->type != nir_instr_type_intrinsic ||
            (store = nir_instr_as_intrinsic(instr))->intrinsic != nir_intrinsic_store_output)
            continue;
        ob.cursor = nir_before_instr(instr);
        nir_src_rewrite(&store->src[0],
                        nir_vector_insert_imm(&ob, store->src[0].ssa, nir_imm_float(&ob, 1.0f), 3));
    }
    nir_validate_shader(one, "isolated varying loop, alpha one");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);
    struct poulsback_fragment_state state = {
        .height = 64, .key = {.colormask = 15}, .isp = {.colormask = 15}};
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(bound && !refusal && bound->per_instance == 1 && !bound->phase2);
    /* ONE, ZERO and COPY read nothing of the target and make an opaque object; the others a
     * translucent one */
    static const struct {
        bool translucent;
        struct sgx535_fs_epilogue_key key;
    } epilogues[] = {
        {false, {.colormask = 15}},
        {false, {.colormask = 7}},
        {false,
         {.colormask = 15, .blend = 1, .rgb_src = SGX535_FS_ONE, .alpha_src = SGX535_FS_ONE}},
        {false, {.colormask = 15, .logic = 1, .logic_op = 3}},
        {true,
         {.colormask = 15,
          .blend = 1,
          .rgb_src = SGX535_FS_ONE,
          .rgb_dst = SGX535_FS_ONE,
          .alpha_src = SGX535_FS_ONE,
          .alpha_dst = SGX535_FS_ONE}},
        {true,
         {.colormask = 7,
          .blend = 1,
          .rgb_src = SGX535_FS_SRC_ALPHA,
          .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
          .alpha_src = SGX535_FS_SRC_ALPHA,
          .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA}},
        {true, {.colormask = 15, .logic = 1, .logic_op = 6}}, /* XOR */
    };
    const struct poulsback_fragment_state plain = state;
    for (unsigned e = 0; e < ARRAY_SIZE(epilogues); e++)
        for (unsigned stencil = 0; stencil < 4; stencil++) {
            /* no test, a test that writes nothing, a writing one, the same under a cut draw mask */
            const struct sgx535_isp_stencil face = {.func = PIPE_FUNC_ALWAYS,
                                                    .zpass = stencil > 1 ? PIPE_STENCIL_OP_REPLACE
                                                                         : PIPE_STENCIL_OP_KEEP,
                                                    .value_mask = 255,
                                                    .write_mask = 255};
            state.key = epilogues[e].key;
            state.key.stencil_pt = stencil == 3;
            state.isp.colormask = state.key.colormask;
            state.isp.stencil_test = stencil > 0;
            state.isp.front = state.isp.back = face;
            /* pass types: 0 and 1, and with a test that hands a verdict back 4 and 2 */
            const unsigned blends = epilogues[e].translucent, tested = blends ? 2 : 4;
            bound = poulsback_fragment_draw(f, &state, &refusal);
            /* a stencil write with a translucent object of one phase is refused */
            if (blends && stencil == 2)
                CHECK(!bound && refusal);
            else
                CHECK(bound && !refusal && bound->per_instance == 1 &&
                      (bound->phase2 != 0) == (stencil == 3) &&
                      (bound->isp[0] >> 25 & 7u) == (stencil == 3 ? tested : blends));
            state.key.alpha_test = 1;
            bound = poulsback_fragment_draw(f, &state, &refusal);
            CHECK(bound && !refusal && bound->per_instance == 1 && bound->phase2 &&
                  (bound->isp[0] >> 25 & 7u) == tested);
        }
    state = plain;
    state.key.alpha_test = 1;
    bound = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(bound && !refusal && bound->per_instance == 1 && bound->phase2);
    /* ALWAYS drops the test */
    state.feedback.alpha_func = PIPE_FUNC_ALWAYS;
    bound = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(bound && !refusal && bound->per_instance == 1 && !bound->phase2);
    state.feedback.alpha_func = PIPE_FUNC_NEVER;
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
    f = poulsback_fragment_create(SGX_USE_SGX535, one, &refusal);
    CHECK(f && !refusal);
    state.key.alpha_test = 0;
    CHECK(poulsback_fragment_draw(f, &state, &refusal) && !refusal);
    state.key.alpha_test = 1, state.feedback.alpha_func = PIPE_FUNC_GREATER;
    state.feedback.alpha_ref = 170;
    bound = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(bound && !refusal && bound->per_instance == 1 && !bound->phase2);
    state.feedback.alpha_ref = 255;
    bound = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(bound && !refusal && bound->per_instance == 1 && bound->phase2);
    poulsback_fragment_destroy(f);
    ralloc_free(one);
}

/* A per-pixel loop (its exit per pixel) with BOUND rounds at most (0: no static bound), and what
 * stands BEHIND it. Within the bounded retry's limit it is unrolled, which costs less than its
 * rounds: it draws with no per-instance body and charges its code per pixel
 * (poulsback_fragment_unrolled). Past the limit (2000 rounds) or without a bound it stays a loop:
 * per-pixel flow takes a discard and a written depth and refuses a gradient. Each that draws does
 * so plain, blended and alpha-tested. */
enum behind_loop { NOTHING_BEHIND, KILL_BEHIND, DEPTH_BEHIND, GRADIENT_BEHIND };
static void bounded_loop_fragment(int bound, enum behind_loop behind)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "bounded-loop");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *limit = nir_load_interpolated_input(
        &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_variable *count = nir_local_variable_create(b.impl, glsl_int_type(), "count");
    nir_variable *value = nir_local_variable_create(b.impl, glsl_vec4_type(), "value");
    nir_store_var(&b, count, zero, 1);
    nir_store_var(&b, value, nir_imm_vec4(&b, .125f, .25f, .5f, .75f), 15);
    nir_loop *loop = nir_push_loop(&b);
    nir_def *current = nir_load_var(&b, count);
    if (bound) {
        nir_if *top = nir_push_if(&b, nir_ige_imm(&b, current, bound));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, top);
    }
    nir_if *leave = nir_push_if(&b, nir_fge(&b, nir_i2f32(&b, current), limit));
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, leave);
    const unsigned swizzle[4] = {1, 2, 3, 0};
    nir_store_var(&b, value, nir_swizzle(&b, nir_load_var(&b, value), swizzle, 4), 15);
    nir_store_var(&b, count, nir_iadd_imm(&b, current, 1), 1);
    nir_pop_loop(&b, loop);
    nir_def *result = nir_load_var(&b, value);
    if (behind == KILL_BEHIND)
        nir_terminate_if(&b, nir_flt_imm(&b, nir_channel(&b, result, 0), .3f));
    if (behind == DEPTH_BEHIND)
        nir_store_output(&b, nir_channel(&b, result, 0), zero, .write_mask = 1,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DEPTH, .num_slots = 1});
    if (behind == GRADIENT_BEHIND)
        result = nir_fadd(&b, result, nir_ddx(&b, result));
    nir_store_output(&b, result, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "bounded varying loop fixture");
    const bool unrolled = bound && bound <= 20;
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    if (behind == GRADIENT_BEHIND && !unrolled) {
        CHECK(!f && refusal);
        ralloc_free(b.shader);
        return;
    }
    CHECK(f && !refusal && poulsback_fragment_unrolled(f) == unrolled);
    struct poulsback_fragment_state state = {
        .height = 64, .key = {.colormask = 15}, .isp = {.colormask = 15}};
    const bool feeds = behind == KILL_BEHIND || behind == DEPTH_BEHIND;
    const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(drawn && !refusal && drawn->per_instance == !unrolled && (drawn->phase2 != 0) == feeds);
    state.key.blend = 1;
    state.key.rgb_src = state.key.alpha_src = SGX535_FS_SRC_ALPHA;
    state.key.rgb_dst = state.key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
    drawn = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(drawn && !refusal && drawn->per_instance == !unrolled && (drawn->phase2 != 0) == feeds);
    state.key.blend = 0, state.key.alpha_test = 1;
    state.feedback.alpha_func = PIPE_FUNC_GREATER, state.feedback.alpha_ref = 64;
    drawn = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(drawn && !refusal && drawn->per_instance == !unrolled && drawn->phase2);
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

/* A loop with an exit by pixel, with BOUND rounds at most (0: no static bound), and a read of unit
 * 0 at the loop's coordinate, in each round or BEHIND it: at the LOD one half (EXTRA
 * nir_tex_src_lod), or at the quad's own (nir_tex_src_coord). */
static struct poulsback_fragment *loop_read_fragment(int bound, bool behind, nir_tex_src_type extra)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "loop-read");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *v = shape_input(&b, VARYING_SLOT_VAR0, 3);
    nir_variable *count = nir_local_variable_create(b.impl, glsl_int_type(), "count");
    nir_variable *place = nir_local_variable_create(b.impl, glsl_vec_type(2), "place");
    nir_store_var(&b, count, zero, 1);
    nir_store_var(&b, place, nir_trim_vector(&b, v, 2), 3);
    nir_loop *loop = nir_push_loop(&b);
    nir_def *current = nir_load_var(&b, count), *at = nir_load_var(&b, place);
    if (bound)
        nir_break_if(&b, nir_ige_imm(&b, current, bound));
    nir_break_if(&b, nir_fge(&b, nir_i2f32(&b, current), nir_channel(&b, v, 2)));
    nir_def *step = behind ? nir_imm_vec2(&b, .125f, .25f)
                           : derivative_read(&b, 0, at, GLSL_SAMPLER_DIM_2D, extra);
    nir_store_var(&b, place, nir_fadd(&b, at, nir_trim_vector(&b, step, 2)), 3);
    nir_store_var(&b, count, nir_iadd_imm(&b, current, 1), 1);
    nir_pop_loop(&b, loop);
    at = nir_load_var(&b, place);
    nir_store_output(&b,
                     behind ? derivative_read(&b, 0, at, GLSL_SAMPLER_DIM_2D, extra)
                            : nir_vec4(&b, nir_channel(&b, at, 0), nir_channel(&b, at, 1),
                                       nir_imm_float(&b, 0), nir_imm_float(&b, 1)),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "read in a varying loop");
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    CHECK(f && !why);
    ralloc_free(b.shader);
    return f;
}
/* Per-pixel flow takes a read at an explicit LOD that the unit filters, and refuses the other
 * forms; a loop that unrolls has no flow left and takes each of them. A read at the quad's LOD has
 * it from pixels that may have left the loop: per-pixel flow draws it where the draw's texture says
 * that every LOD reads level 0, and a change of that alone is another program. */
static void loop_reads(void)
{
    static const struct {
        bool flow; /* taken in per-pixel flow */
        struct sgx535_fs_sampler form;
    } forms[] = {
        {true, {.result = SGX535_FS_RESULT_U8X4}},
        {true, {.result = SGX535_FS_RESULT_U8}},
        {false, {.result = SGX535_FS_RESULT_U88}},
        {true, {.wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}}},
        {true, {.wrap = {0, SGX535_FS_WRAP_MIRRORED}}},
        {true, {.apron = SGX535_FS_APRON_BIAS}},
    };
    static const nir_tex_src_type extras[] = {nir_tex_src_lod, nir_tex_src_coord};
    for (unsigned bound = 0; bound <= 20; bound += 20)
        for (unsigned behind = 0; behind < 2; behind++)
            for (unsigned x = 0; x < ARRAY_SIZE(extras); x++) {
                struct poulsback_fragment *f = loop_read_fragment((int)bound, behind, extras[x]);
                CHECK(poulsback_fragment_unrolled(f) == (bound != 0));
                for (unsigned k = 0; k < ARRAY_SIZE(forms); k++) {
                    struct poulsback_fragment_texture texture = {
                        .width = 8, .height = 8, .handle = 17, .form = forms[k].form};
                    const struct poulsback_fragment_state state = {.height = 64,
                                                                   .key = {.colormask = 15},
                                                                   .isp = {.colormask = 15},
                                                                   .texture = {[0] = &texture}};
                    /* without the flag, with it and without it again */
                    for (unsigned pass = 0; pass < 3; pass++) {
                        const char *why = NULL;
                        texture.level0 = pass == 1;
                        const struct poulsback_frame_fragment *bound_draw =
                            poulsback_fragment_draw(f, &state, &why);
                        const bool level = extras[x] == nir_tex_src_lod || texture.level0,
                                   taken = bound || (forms[k].flow && level);
                        CHECK(taken == (bound_draw != NULL) && !taken == (why != NULL));
                        if (bound_draw)
                            CHECK(bound_draw->per_instance == !bound);
                        else
                            CHECK(strstr(why, level ? "varying loop read form"
                                                    : "varying loop effect or flow"));
                    }
                }
                poulsback_fragment_destroy(f);
            }
}

/* A read with gradients of its own is one at the LOD made of them, -30 at the least: gradients of
 * zero make no level of minus infinity. FORM 0: the gradients vary, 1: they are zero in the
 * program, 2 and 3: a rectangle texture's, whose coordinates come divided by its size and whose
 * gradients are in texels: they vary, or their LOD is 2 in the program. */
static void gradient_reads(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned form = 0; form < 4; form++) {
        const bool rectangle = form >= 2, constant = form & 1u;
        const float least = -30.0f, level = rectangle ? 2.0f : least;
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "gradients");
        nir_def *v = shape_input(&b, VARYING_SLOT_VAR0, 4);
        nir_def *coord = nir_trim_vector(&b, v, 2);
        if (rectangle) {
            nir_tex_instr *size = nir_tex_instr_create(b.shader, 1);
            size->op = nir_texop_txs;
            size->sampler_dim = GLSL_SAMPLER_DIM_2D;
            size->dest_type = nir_type_int32;
            size->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
            nir_def_init(&size->instr, &size->def, 2, 32);
            nir_builder_instr_insert(&b, &size->instr);
            coord = nir_fdiv(&b, coord, nir_i2f32(&b, &size->def));
        }
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 3);
        tex->op = nir_texop_txd;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
        nir_def *gradient = form == 3   ? nir_imm_vec2(&b, 0, 4)
                            : form == 1 ? nir_imm_vec2(&b, 0, 0)
                                        : nir_channels(&b, v, 3u << 2);
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_ddx, gradient);
        tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_ddy, gradient);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        nir_store_output(&b, &tex->def, nir_imm_int(&b, 0), .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "read with gradients");
        static struct sgx535_fs_nir ir;
        unsigned levels = 0, sizes = 0;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
        for (unsigned i = 0; i < ir.count; i++) {
            if (ir.ir[i].op == SGX535_FS_TEXSIZE) /* a rectangle's divides its coordinates alone */
                sizes++;
            if (ir.ir[i].op == SGX535_FS_TEX) {
                const struct sgx535_fs_instruction *lod = &ir.ir[ir.ir[i].src[2]];
                CHECK(ir.ir[i].comp == SGX535_FS_TEX_LOD);
                CHECK(lod->op == (constant ? SGX535_FS_CONST : SGX535_FS_MAX));
                if (!constant)
                    lod = &ir.ir[lod->src[ir.ir[lod->src[1]].op == SGX535_FS_CONST]];
                CHECK(lod->op == SGX535_FS_CONST &&
                      !memcmp(&lod->imm, constant ? &level : &least, 4));
                levels++;
            }
        }
        CHECK(levels == 1 && sizes == (form == 1 ? 0u : 2u));
        ralloc_free(b.shader);
    }
}

static nir_tex_instr *texture_read(nir_builder *b, nir_texop op, enum glsl_sampler_dim dim,
                                   unsigned unit, unsigned coord_components, nir_alu_type dest,
                                   unsigned components, unsigned count, const nir_tex_src *srcs)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, count);
    tex->op = op;
    tex->sampler_dim = dim;
    tex->coord_components = coord_components;
    tex->dest_type = dest;
    tex->texture_index = tex->sampler_index = unit;
    for (unsigned k = 0; k < count; ++k)
        tex->src[k] = srcs[k];
    nir_def_init(&tex->instr, &tex->def, components, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return tex;
}
/* The LOD of each pixel's read. */
static uint32_t level_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                             unsigned dim)
{
    struct sgx535_sim *sim = data;
    (void)c;
    CHECK(!sampler && !plane && dim >= 2 && sim->smp_lodm == 2);
    sim->smp_grad[sim->smp_pixel] = sim->smp_lod;
    return 0xff336699u;
}
/* GL's LOD (GL 4.6 8.14.1) of the gradients G at C, of a texture of SIZE texels: a cube's on the
 * face of the direction's largest component, here the third. */
static float gradient_lod(bool cube, const float size[3], const float c[3], float g[2][3])
{
    float rho = 0;
    for (unsigned k = 0; k < 2; k++) {
        float sum = 0;
        for (unsigned a = 0; a < (cube ? 2u : 3u); a++) {
            const float rate =
                cube ? (g[k][a] * c[2] - c[a] * g[k][2]) / (c[2] * c[2]) / 2 : g[k][a];
            sum += rate * rate * size[a] * size[a];
        }
        rho = fmaxf(rho, sqrtf(sum));
    }
    return log2f(rho);
}
/* The level that a program reads with gradients of its own, on the model: each kind of texture, plain
 * and, but for a cube, divided by q, with the first and with the second gradient the longer one. A
 * shadow read is run for its level alone, without the compare. A cube viewed from level 2 reads from
 * its words' level 0 (POT_BASE): its level is GL's and 2 more. */
static void gradient_levels(void)
{
    static const struct {
        enum glsl_sampler_dim dim;
        unsigned axes;
        bool rectangle, shadow;
        unsigned first;
    } kinds[] = {
        {GLSL_SAMPLER_DIM_1D, 1, false, false, 0},  {GLSL_SAMPLER_DIM_1D, 1, false, true, 0},
        {GLSL_SAMPLER_DIM_2D, 2, false, false, 0},  {GLSL_SAMPLER_DIM_2D, 2, false, true, 0},
        {GLSL_SAMPLER_DIM_2D, 2, true, false, 0},   {GLSL_SAMPLER_DIM_2D, 2, true, true, 0},
        {GLSL_SAMPLER_DIM_3D, 3, false, false, 0},  {GLSL_SAMPLER_DIM_CUBE, 3, false, false, 0},
        {GLSL_SAMPLER_DIM_CUBE, 3, false, false, 2}};
    static const nir_shader_compiler_options options = {0};
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    for (unsigned k = 0; k < 2u * ARRAY_SIZE(kinds); k++) {
        const unsigned kind = k / 2u, axes = kinds[kind].axes, first = kinds[kind].first;
        const bool cube = kinds[kind].dim == GLSL_SAMPLER_DIM_CUBE, project = k & 1u,
                   rectangle = kinds[kind].rectangle;
        if (project && cube) /* GLSL has no such read */
            continue;
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "levels");
        nir_def *v = shape_input(&b, VARYING_SLOT_VAR0, 4), *q = nir_channel(&b, v, 3),
                *x = shape_input(&b, VARYING_SLOT_VAR1, 3),
                *y = shape_input(&b, VARYING_SLOT_VAR2, 3), *coord = nir_trim_vector(&b, v, axes);
        if (rectangle) { /* as the state tracker has it */
            nir_tex_instr *size = texture_read(
                &b, nir_texop_txs, GLSL_SAMPLER_DIM_2D, 0, 0, nir_type_int32, 2, 1,
                (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0))});
            coord = nir_fdiv(&b, coord, nir_i2f32(&b, &size->def));
        }
        nir_tex_src srcs[5] = {nir_tex_src_for_ssa(nir_tex_src_coord, coord),
                               nir_tex_src_for_ssa(nir_tex_src_ddx, nir_trim_vector(&b, x, axes)),
                               nir_tex_src_for_ssa(nir_tex_src_ddy, nir_trim_vector(&b, y, axes))};
        unsigned count = 3;
        if (project)
            srcs[count++] = nir_tex_src_for_ssa(nir_tex_src_projector, q);
        if (kinds[kind].shadow)
            srcs[count++] = nir_tex_src_for_ssa(nir_tex_src_comparator, q);
        nir_tex_instr *tex = texture_read(&b, nir_texop_txd, kinds[kind].dim, 0, axes,
                                          nir_type_float32, 4, count, srcs);
        tex->is_shadow = kinds[kind].shadow;
        nir_store_output(&b, &tex->def, nir_imm_int(&b, 0), .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "levels of gradients");
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
        ralloc_free(b.shader);
        /* a compare, whose taps are USE's, reads plain here: its level is the question */
        for (uint32_t i = 0; i < ir.count; i++)
            if (ir.ir[i].op == SGX535_FS_TEX) {
                CHECK(ir.ir[i].comp == SGX535_FS_TEX_LOD && ir.ir[i].imm == kinds[kind].shadow);
                ir.ir[i].imm = 0;
            }
        struct poulsback_fragment_texture t = {.words = {{0x7e000000u, 0x7e000001u, 0x7e000002u}},
                                               .width = (cube ? 64u : 128u) >> first,
                                               .height = axes == 1 ? 1u : 64u >> first,
                                               .depth = axes == 3 && !cube ? 32u : 1u};
        if (first) {
            const float lod[4] = {0, 0, 1000, 3.875f};
            t.width = t.height = 64u; /* the words' level 0 */
            t.form.padded_cube = SGX535_FS_PADDED_POT_BASE;
            t.form.padded_first = (uint8_t)first, t.form.padded_levels = 7;
            memcpy(t.lod, lod, sizeof(lod));
        }
        ir.key.sampler[0] = t.form;
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        memcpy(code, p.words, 8u * p.instruction_count);
        code[2u * p.instruction_count] = 0;
        code[2u * p.instruction_count + 1u] = 0xf8040140u;
        for (unsigned longer = 0; longer < 2; longer++) {
            static const float c[4] = {0.25f, -0.375f, 0.875f, 0.5f};
            static const float g[2][3] = {{0.0625f, 0.03125f, 0.09375f}, {0.25f, -0.375f, 0.5f}};
            const float texels[3] = {128, 64, 32},
                        faces[3] = {(float)(64u >> first), (float)(64u >> first), 0},
                        ones[3] = {1, 1, 1};
            struct sgx535_sim sim = {.sample = level_sample};
            float rates[2][3] = {{0}};
            sim.sample_data = &sim;
            for (unsigned a = 0; a < axes; a++)
                rates[0][a] = g[!longer][a] * (rectangle ? 64.0f : 1.0f),
                rates[1][a] = g[longer][a] * (rectangle ? 64.0f : 1.0f);
            for (uint32_t n = 1; n < p.constant_count; n++)
                if (p.constant[n].kind == SGX535_FS_CONSTANT_LITERAL)
                    sim.sa[n] = p.constant[n].value;
                else
                    CHECK(poulsback_fragment_texture_constant(&t, 1, p.constant[n].kind,
                                                              p.constant[n].value, &sim.sa[n]));
            for (uint32_t n = 0; n < p.iteration_count; n++) {
                const struct sgx535_fs_iteration *it = &p.iteration[n];
                CHECK(it->varying < 3);
                for (unsigned pixel = 0; pixel < 4; pixel++)
                    for (unsigned a = 0; a < it->dwords; a++)
                        sim.pixel[pixel].pa[it->pa + a] = sgx535_sim_bits(
                            it->varying ? (a < 3 ? rates[it->varying - 1u][a] : 0) : c[a]);
            }
            const bool ran = sgx535_sim_run(&sim, code, p.instruction_count + 1u);
            const float want = gradient_lod(cube,
                                            rectangle ? ones
                                            : cube    ? faces
                                                      : texels,
                                            c, rates) +
                               (float)first;
            if (!ran || fabsf(sim.smp_grad[0] - want) >= 1e-4f)
                fprintf(stderr, "gradients of kind %u, divided %u, longer %u: %g for %g %s\n", kind,
                        project, longer, (double)sim.smp_grad[0], (double)want,
                        ran ? "" : sim.error);
            CHECK(ran);
            for (unsigned pixel = 0; pixel < 4; pixel++)
                CHECK(fabsf(sim.smp_grad[pixel] - want) < 1e-4f);
        }
    }
}

/* tests/compiler/fs-loop-one-round.frag: the varying v.x gives a level, floor(2 v.x), and a loop runs
 * while its counter, from START in steps of STEP, equals the level; GUARD puts it under an if on
 * v.y. A form with START_VARIES or STEP_VARIES takes v.z for the constant. */
struct one_round {
    uint32_t start, step; /* F32 bits */
    bool start_varies, step_varies;
};
static nir_shader *one_round_shader(const struct one_round *form, bool guard)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "one-round");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *v = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_def *level = nir_ffloor(&b, nir_fmul_imm(&b, nir_channel(&b, v, 0), 2.0));
    nir_def *start = form->start_varies ? nir_channel(&b, v, 2) : nir_imm_int(&b, (int)form->start);
    nir_def *step = form->step_varies ? nir_channel(&b, v, 2) : nir_imm_int(&b, (int)form->step);
    nir_variable *count = nir_local_variable_create(b.impl, glsl_float_type(), "count");
    nir_variable *colour = nir_local_variable_create(b.impl, glsl_vec4_type(), "colour");
    const unsigned wzyx[4] = {3, 2, 1, 0};
    nir_store_var(&b, count, start, 1);
    nir_store_var(&b, colour, v, 15);
    nir_if *outer =
        guard ? nir_push_if(&b, nir_flt(&b, nir_imm_float(&b, 0), nir_channel(&b, v, 1))) : NULL;
    nir_loop *loop = nir_push_loop(&b);
    nir_def *current = nir_load_var(&b, count);
    nir_if *leave = nir_push_if(&b, nir_fneu(&b, current, level));
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, leave);
    nir_def *product = nir_fmul(&b, nir_load_var(&b, colour), nir_swizzle(&b, v, wzyx, 4));
    nir_store_var(&b, colour, nir_fadd_imm(&b, product, .25), 15);
    nir_store_var(&b, count, nir_fadd(&b, current, step), 1);
    nir_pop_loop(&b, loop);
    if (guard)
        nir_pop_if(&b, outer);
    nir_store_output(&b, nir_load_var(&b, colour), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    /* as the state tracker hands a program over: a load of a variable is no move */
    NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
    NIR_PASS(_, b.shader, nir_opt_copy_prop);
    NIR_PASS(_, b.shader, nir_opt_dce);
    nir_validate_shader(b.shader, "one round loop fixture");
    return b.shader;
}
/* The program of IR, made of FORM, in the model for a quad of pixels against the loop in C: pixels
 * that run its round and pixels that do not, on both sides of the guard. */
static void one_round_values(const struct one_round *form, bool guard,
                             const struct sgx535_fs_nir *ir)
{
    static const float x[4] = {0.25f, 0.75f, -0.25f, 1.25f}; /* the levels 0, 1, -1 and 2 */
    static struct sgx535_fs_program p;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    float start, step;
    unsigned rounds = 0;
    memcpy(&start, &form->start, 4);
    memcpy(&step, &form->step, 4);
    CHECK(sgx535_fs_compile(ir->ir, ir->count, &ir->key, &p) == SGX535_FS_OK);
    CHECK(!p.per_instance && p.color_form == SGX535_FS_COLOR_FLOAT && p.iteration_count == 1);
    memcpy(code, p.words, 8u * p.instruction_count);
    code[2u * p.instruction_count] = 0;
    code[2u * p.instruction_count + 1u] = 0xf8040140u; /* the end, which the epilogue holds */
    for (unsigned below = 0; below < 2; below++) {
        struct sgx535_sim sim = {0};
        for (uint32_t k = 1; k < p.constant_count; k++) {
            CHECK(p.constant[k].kind == SGX535_FS_CONSTANT_LITERAL);
            sim.sa[k] = p.constant[k].value;
        }
        for (unsigned q = 0; q < 4; q++) {
            const float v[4] = {x[q], below ? -0.5f : 0.5f, 0.375f, 0.875f};
            for (unsigned c = 0; c < 4; c++)
                sim.pixel[q].pa[p.iteration[0].pa + c] = sgx535_sim_bits(v[c]);
        }
        const bool ran = sgx535_sim_run(&sim, code, p.instruction_count + 1u);
        if (!ran)
            fprintf(stderr, "one round loop: %s\n", sim.error);
        CHECK(ran);
        for (unsigned q = 0; q < 4; q++) {
            const float v[4] = {x[q], below ? -0.5f : 0.5f, 0.375f, 0.875f};
            float want[4] = {v[0], v[1], v[2], v[3]}, got;
            for (float i = start; (!guard || v[1] > 0) && i == floorf(v[0] * 2.0f); i += step) {
                for (unsigned c = 0; c < 4; c++)
                    want[c] = want[c] * v[3 - c] + 0.25f;
                rounds++;
            }
            for (unsigned c = 0; c < 4; c++) {
                CHECK(p.color[c].bank == SGX535_USE_R && !p.color[c].mod);
                memcpy(&got, &sim.pixel[q].r[p.color[c].number], 4);
                CHECK(fabsf(got - want[c]) <= 1e-6f);
            }
        }
    }
    CHECK(rounds == (guard ? 1u : 2u));
}
/* A loop that runs only while its counter equals a value from outside runs for one round where the
 * step changes the counter, and is unrolled to it (fs_nir.c bound_one_body). It is not taken for
 * that where the step may leave the counter as it was: a step of 0 or one that rounding loses, a
 * start, step or sum that is a denormal or no finite number, which the USE may treat otherwise, and
 * a start or step that is no constant. Such a loop stays, per pixel, and takes the guard as its
 * first exit. */
static void one_round_loops(void)
{
    static const struct {
        struct one_round form;
        bool one;
    } cases[] = {
        {{.start = 0, .step = 0x3f800000u}, true},           /* 0 + 1 */
        {{.start = 0x3f800000u, .step = 0xbf800000u}, true}, /* 1 - 1 */
        {{.start = 0x3f800000u, .step = 0}, false},
        {{.start = 0x4b800000u, .step = 0x3f800000u}, false}, /* 2^24 + 1 rounds to 2^24 */
        {{.start = 0x00400000u, .step = 0x3f800000u}, false}, /* a denormal start alone */
        {{.start = 0x00800000u, .step = 0x00400000u}, false}, /* a denormal step alone */
        {{.start = 0x00800000u, .step = 0x80c00000u}, false}, /* a denormal sum alone */
        {{.start = 0x7f7fffffu, .step = 0x7f7fffffu}, false}, /* a sum past the largest float */
        {{.start_varies = true, .step = 0x3f800000u}, false},
        {{.start = 0, .step_varies = true}, false},
    };
    static struct sgx535_fs_nir ir;
    for (unsigned k = 0; k < ARRAY_SIZE(cases); k++)
        for (unsigned guard = 0; guard < 2; guard++) {
            nir_shader *shader = one_round_shader(&cases[k].form, guard);
            const enum sgx535_fs_status status =
                sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir);
            unsigned loops = 0;
            ralloc_free(shader);
            CHECK(status == SGX535_FS_OK);
            for (uint32_t i = 0; i < ir.count; i++)
                loops += ir.ir[i].op == SGX535_FS_LOOP;
            CHECK(loops == !cases[k].one);
            if (cases[k].one)
                one_round_values(&cases[k].form, guard, &ir);
        }
}

/* Fixed function's most varyings: eight projective coordinates (s, t and q read), both colours
 * (the secondary's rgb) and fog take eleven slots of the hardware's ten; fog iterates in the
 * first coordinate's unread r (sgx535_fs_guest), which its vertex link writes. */
static void eleven_varyings_fragment(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "eleven");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *sum = nir_imm_float(&b, 0.0f);
    for (unsigned t = 0; t < 8; t++) {
        nir_def *tc = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_TEX0 + t, .num_slots = 1});
        sum = nir_fadd(&b, sum,
                       nir_fmul(&b, nir_fdiv(&b, nir_channel(&b, tc, 0), nir_channel(&b, tc, 3)),
                                nir_channel(&b, tc, 1)));
    }
    nir_def *col0 = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    nir_def *col1 = nir_load_interpolated_input(
        &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL1, .num_slots = 1});
    nir_def *fog = nir_load_interpolated_input(
        &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_FOGC, .num_slots = 1});
    nir_def *rgb = nir_fadd(&b, nir_fmul(&b, nir_trim_vector(&b, col0, 3), nir_fsat(&b, fog)),
                            nir_fmul(&b, col1, sum));
    nir_store_output(
        &b, nir_vector_insert_imm(&b, nir_pad_vector(&b, rgb, 4), nir_channel(&b, col0, 3), 3),
        zero, .write_mask = 15, .src_type = nir_type_float32,
        .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "eleven varyings fixture");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    const uint32_t n = poulsback_fragment_tcs(f, tc);
    unsigned guests = 0;
    for (uint32_t t = 0; t < n; t++)
        if (tc[t].guest_component) {
            CHECK(tc[t].location == VARYING_SLOT_TEX0 && tc[t].components == 4 &&
                  tc[t].guest == VARYING_SLOT_FOGC && tc[t].guest_component == 2);
            guests++;
        }
    CHECK(n == SGX535_FS_MAX_VARYINGS && guests == 1);
    struct poulsback_fragment_state state = {
        .height = 64, .key = {.colormask = 15}, .isp = {.colormask = 15}};
    const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &state, &refusal);
    CHECK(drawn && !refusal);
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

/* One eleven-varying program (eight coordinates, both colours, fog) whose coordinate T reads the
 * components of READ[T] (bit 0 s .. bit 3 q), is flat when FLAT_TEX bit T is set, and whose
 * coordinate 0 is instead sampled by SAMPLE (cube, 3D, or a 2D shadow compare: s,t,r with q
 * unread). Fog is flat when FLAT_FOG. The result is the refusal (NULL when accepted) and, when
 * accepted, the coordinate slots; the fog's place is returned in FOG_AT (location, dword) or
 * NO_GUEST when it got a slot of its own. */
enum guest_sample { GUEST_NONE, GUEST_CUBE, GUEST_3D, GUEST_SHADOW };

static const char *guest_program(const uint8_t read[8], unsigned flat_tex, bool flat_fog,
                                 enum guest_sample sample, unsigned *fog_loc, unsigned *fog_dword,
                                 uint32_t *slots)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "guests");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *sum = nir_imm_float(&b, 0.0f);
    for (unsigned t = 0; t < 8; t++) {
        const nir_io_semantics sem = {.location = VARYING_SLOT_TEX0 + t, .num_slots = 1};
        const bool sampled = t == 0 && sample != GUEST_NONE;
        /* A vec2 load gives the s,t-only case a two-dword slot. */
        const unsigned components = !sampled && read[t] == 0x3 ? 2 : 4;
        nir_def *tc =
            (flat_tex >> t & 1u)
                ? nir_load_input(&b, components, 32, zero, .dest_type = nir_type_float32,
                                 .io_semantics = sem)
                : nir_load_interpolated_input(&b, components, 32, bary, zero,
                                              .dest_type = nir_type_float32, .io_semantics = sem);
        if (sampled) {
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, sample == GUEST_SHADOW ? 2 : 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = sample == GUEST_CUBE ? GLSL_SAMPLER_DIM_CUBE
                               : sample == GUEST_3D ? GLSL_SAMPLER_DIM_3D
                                                    : GLSL_SAMPLER_DIM_2D;
            tex->is_shadow = sample == GUEST_SHADOW;
            tex->coord_components = sample == GUEST_SHADOW ? 2 : 3;
            tex->dest_type = nir_type_float32;
            tex->texture_index = tex->sampler_index = 0;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord,
                                              nir_trim_vector(&b, tc, tex->coord_components));
            if (sample == GUEST_SHADOW)
                tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_comparator, nir_channel(&b, tc, 2));
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            sum = nir_fadd(&b, sum, nir_channel(&b, &tex->def, 0));
            continue;
        }
        for (unsigned c = 0; c < 4; c++)
            if (read[t] >> c & 1u)
                sum = nir_fadd(&b, sum, nir_channel(&b, tc, c));
    }
    nir_def *col0 = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
    nir_def *col1 = nir_load_interpolated_input(
        &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_COL1, .num_slots = 1});
    const nir_io_semantics fsem = {.location = VARYING_SLOT_FOGC, .num_slots = 1};
    nir_def *fog =
        flat_fog
            ? nir_load_input(&b, 1, 32, zero, .dest_type = nir_type_float32, .io_semantics = fsem)
            : nir_load_interpolated_input(&b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                                          .io_semantics = fsem);
    nir_def *rgb = nir_fadd(&b, nir_fmul(&b, nir_trim_vector(&b, col0, 3), nir_fsat(&b, fog)),
                            nir_fmul(&b, col1, sum));
    nir_store_output(
        &b, nir_vector_insert_imm(&b, nir_pad_vector(&b, rgb, 4), nir_channel(&b, col0, 3), 3),
        zero, .write_mask = 15, .src_type = nir_type_float32,
        .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "guest fixture");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    *fog_loc = *fog_dword = 0;
    *slots = 0;
    if (f) {
        CHECK(!refusal);
        struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
        const uint32_t n = poulsback_fragment_tcs(f, tc);
        *slots = n;
        for (uint32_t t = 0; t < n; t++) {
            if (tc[t].location == VARYING_SLOT_FOGC)
                *fog_loc = VARYING_SLOT_FOGC; /* a slot of its own */
            if (tc[t].guest_component) {
                CHECK(tc[t].guest == VARYING_SLOT_FOGC);
                *fog_loc = tc[t].location;
                *fog_dword = tc[t].guest_component;
            }
        }
        poulsback_fragment_destroy(f);
    }
    ralloc_free(b.shader);
    return f ? NULL : (refusal ? refusal : "(no reason)");
}

/* The fog guest's dword collisions (sgx535_fs_nir varyings): a coordinate hosts it only in a dword
 * its program does not read, r before q, and only with the same interpolation; otherwise the
 * eleven varyings are refused as more than ten. */
static void guest_collision_fragments(void)
{
    static const uint8_t st[8] = {3, 3, 3, 3, 3, 3, 3, 3}, str[8] = {7, 7, 7, 7, 7, 7, 7, 7},
                         stq[8] = {11, 11, 11, 11, 11, 11, 11, 11},
                         all[8] = {15, 15, 15, 15, 15, 15, 15, 15};
    uint8_t read[8];
    unsigned loc, dword;
    uint32_t slots;
    /* the easy case again: s, t and q read, fog in coordinate 0's r */
    CHECK(!guest_program(stq, 0, false, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 && dword == 2 && slots == SGX535_FS_MAX_VARYINGS);
    /* r read by every coordinate, q unread: fog rides in q of the first */
    CHECK(!guest_program(str, 0, false, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 && dword == 3 && slots == SGX535_FS_MAX_VARYINGS);
    /* coordinate 0 sampled as a cube map, a 3D texture or a shadow compare reads s,t,r (the
     * shadow's r is its reference): the fog moves to q, never onto r */
    for (enum guest_sample k = GUEST_CUBE; k <= GUEST_SHADOW; k++) {
        CHECK(!guest_program(stq, 0, false, k, &loc, &dword, &slots));
        CHECK(loc == VARYING_SLOT_TEX0 && dword == 3 && slots == SGX535_FS_MAX_VARYINGS);
    }
    /* coordinate 0 reading r and q (all four), coordinate 1 only s,t,q: it takes the fog's r */
    memcpy(read, stq, sizeof read);
    read[0] = 15;
    CHECK(!guest_program(read, 0, false, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 + 1 && dword == 2 && slots == SGX535_FS_MAX_VARYINGS);
    /* The six vec2 coordinates have two dwords each, so TEX6 is the first host with room. */
    memcpy(read, st, sizeof read);
    read[7] = 15;
    read[6] = 7;
    CHECK(!guest_program(read, 0, false, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 + 6 && dword == 3 && slots == SGX535_FS_MAX_VARYINGS);
    /* every host reads both r and q: no dword is free, so eleven varyings do not fit */
    const char *why = guest_program(all, 0, false, GUEST_NONE, &loc, &dword, &slots);
    CHECK(why && !strcmp(why, "more than 10 varyings"));
    /* the same with coordinate 0 sampled (r is read) and the others s,t,r,q */
    memcpy(read, all, sizeof read);
    for (enum guest_sample k = GUEST_CUBE; k <= GUEST_SHADOW; k++) {
        why = guest_program(read, 0, false, k, &loc, &dword, &slots);
        /* coordinate 0 reads s,t,r only: its q hosts the fog */
        CHECK(!why && loc == VARYING_SLOT_TEX0 && dword == 3);
    }
    /* flat fog, smooth coordinates: a smooth dword never carries a flat guest */
    why = guest_program(stq, 0, true, GUEST_NONE, &loc, &dword, &slots);
    CHECK(why && !strcmp(why, "more than 10 varyings"));
    /* smooth fog, every coordinate flat: refused alike */
    why = guest_program(stq, 0xff, false, GUEST_NONE, &loc, &dword, &slots);
    CHECK(why && !strcmp(why, "more than 10 varyings"));
    /* flat fog, one flat coordinate among smooth ones: it hosts the fog, and only it */
    CHECK(!guest_program(stq, 1u << 3, true, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 + 3 && dword == 2 && slots == SGX535_FS_MAX_VARYINGS);
    /* smooth fog, flat coordinate 0 and smooth coordinate 1: coordinate 1 hosts it */
    CHECK(!guest_program(stq, 1u, false, GUEST_NONE, &loc, &dword, &slots));
    CHECK(loc == VARYING_SLOT_TEX0 + 1 && dword == 2 && slots == SGX535_FS_MAX_VARYINGS);
}

/* A texture read in a per-pixel if flattens to a read for every pixel; a loop under that if takes
 * it as its first exit. */
static void per_pixel_read_fragment(void)
{
    static const nir_shader_compiler_options options = {0};
    for (unsigned looped = 0; looped < 2u; ++looped) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "branch");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *coord = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_variable *value = nir_local_variable_create(b.impl, glsl_vec4_type(), "value");
        nir_store_var(&b, value, nir_imm_vec4(&b, .125f, .25f, .5f, .75f), 15);
        nir_if *branch = nir_push_if(&b, nir_flt_imm(&b, nir_channel(&b, coord, 0), .5f));
        if (looped) {
            nir_loop *loop = nir_push_loop(&b);
            nir_def *current = nir_load_var(&b, value);
            nir_if *guard = nir_push_if(
                &b, nir_fge(&b, nir_channel(&b, current, 0), nir_channel(&b, coord, 1)));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, guard);
            nir_store_var(&b, value, nir_fadd_imm(&b, current, .125f), 15);
            nir_pop_loop(&b, loop);
        } else {
            nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->dest_type = nir_type_float32;
            tex->coord_components = 2;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b, &tex->instr);
            nir_store_var(&b, value, &tex->def, 15);
        }
        nir_pop_if(&b, branch);
        nir_store_output(&b, nir_load_var(&b, value), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "per-pixel read fixture");
        static struct sgx535_fs_nir ir;
        enum sgx535_fs_status status =
            sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir);
        CHECK(status == SGX535_FS_OK);
        unsigned loops = 0;
        for (unsigned i = 0; i < ir.count; ++i) {
            loops += ir.ir[i].op == SGX535_FS_LOOP;
            CHECK(ir.ir[i].op != SGX535_FS_IF || loops);
        }
        CHECK(loops == looped);
        ralloc_free(b.shader);
    }
}

/* A vec4 array of ENTRIES a varying index reaches. FORM_LOOPS: set to the vec4 uniform f at every
 * entry and added to in two nested loops at i + j (counts the integer uniforms 0 and 1; piglit's
 * glsl-fs-vec4-indexing-temp-dst-in-nested-loop-combined shape), then all summed; FORM_DYNAMIC:
 * the same loops, no entry accessed but at a varying index (two read, at the integers m and n,
 * at the end); FORM_PLAIN: one entry written and one read at the integers, no loop; FORM_QUAD:
 * FORM_DYNAMIC and a derivative of f in the sum; FORM_BRANCH: FORM_DYNAMIC and entry 0 set in a
 * branch (m > n) and read after it with the two others; FORM_READ: every entry set to f plus its
 * number, then summed in the two nested loops at i + j, nothing written in a loop; FORM_TIE: two iterations
 * of a loop (a count NIR unrolls) that add f at the integer m, the entry at n read after them;
 * FORM_FLOAT: an array of floats (not vec4), added to at the loop's counter in one loop, the
 * entries at m and n summed after it; FORM_TEXTURE and FORM_TEXTURE_LOD: FORM_DYNAMIC and a read
 * of unit 0 at a varying in the sum, at the quad's LOD (texture2D) or at an explicit one
 * (texture2DLod). */
enum {
    FORM_PLAIN,
    FORM_LOOPS,
    FORM_DYNAMIC,
    FORM_QUAD,
    FORM_BRANCH,
    FORM_READ,
    FORM_TIE,
    FORM_FLOAT,
    FORM_TEXTURE,
    FORM_TEXTURE_LOD
};
/* The read of unit 0 at the varying VAR0's first two components, smooth. */
static nir_def *array_texture(nir_builder *b, bool explicit_lod)
{
    nir_def *zero = nir_imm_int(b, 0);
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        b, 2, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, explicit_lod ? 2 : 1);
    tex->op = explicit_lod ? nir_texop_txl : nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    if (explicit_lod)
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0.0f));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
static nir_shader *array_fragment(unsigned form, unsigned entries)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "array");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *n =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_def *m =
        nir_load_uniform(&b, 1, 32, zero, .base = 1, .range = 1, .dest_type = nir_type_int32);
    nir_def *f =
        nir_load_uniform(&b, 4, 32, zero, .base = 2, .range = 4, .dest_type = nir_type_float32);
    const unsigned size = entries;
    nir_variable *array = nir_local_variable_create(
        b.impl, glsl_array_type(form == FORM_FLOAT ? glsl_float_type() : glsl_vec4_type(), size, 0),
        "array");
    nir_deref_instr *whole = nir_build_deref_var(&b, array);
    nir_def *result = NULL;
    if (form == FORM_FLOAT) {
        nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
        nir_def *sum;
        nir_store_var(&b, i, zero, 1);
        nir_loop *loop = nir_push_loop(&b);
        nir_if *stop = nir_push_if(&b, nir_ige(&b, nir_load_var(&b, i), n));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_deref_instr *cell = nir_build_deref_array(&b, whole, nir_load_var(&b, i));
        nir_store_deref(&b, cell, nir_fadd(&b, nir_load_deref(&b, cell), nir_channel(&b, f, 0)), 1);
        nir_store_var(&b, i, nir_iadd_imm(&b, nir_load_var(&b, i), 1), 1);
        nir_pop_loop(&b, loop);
        sum = nir_fadd(&b, nir_load_deref(&b, nir_build_deref_array(&b, whole, m)),
                       nir_load_deref(&b, nir_build_deref_array(&b, whole, n)));
        result = nir_replicate(&b, sum, 4);
    } else if (form == FORM_TIE) {
        nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
        nir_store_var(&b, i, zero, 1);
        nir_loop *loop = nir_push_loop(&b);
        nir_if *stop = nir_push_if(&b, nir_ige_imm(&b, nir_load_var(&b, i), 2));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_deref_instr *cell = nir_build_deref_array(&b, whole, m);
        nir_store_deref(&b, cell, nir_fadd(&b, nir_load_deref(&b, cell), f), 15);
        nir_store_var(&b, i, nir_iadd_imm(&b, nir_load_var(&b, i), 1), 1);
        nir_pop_loop(&b, loop);
        result = nir_load_deref(&b, nir_build_deref_array(&b, whole, n));
    } else if (form == FORM_READ) {
        nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
        nir_variable *j = nir_local_variable_create(b.impl, glsl_int_type(), "j");
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
        for (unsigned k = 0; k < size; ++k)
            nir_store_deref(&b, nir_build_deref_array_imm(&b, whole, k),
                            nir_fadd(&b, f, nir_imm_vec4(&b, k, k, k, k)), 15);
        nir_store_var(&b, sum, nir_imm_vec4(&b, 0, 0, 0, 0), 15);
        nir_store_var(&b, i, zero, 1);
        nir_loop *outer = nir_push_loop(&b);
        nir_if *stop = nir_push_if(&b, nir_ige(&b, nir_load_var(&b, i), n));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_store_var(&b, j, zero, 1);
        nir_loop *inner = nir_push_loop(&b);
        stop = nir_push_if(&b, nir_ige(&b, nir_load_var(&b, j), m));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_store_var(
            &b, sum,
            nir_fadd(&b, nir_load_var(&b, sum),
                     nir_load_deref(&b, nir_build_deref_array(&b, whole,
                                                              nir_iadd(&b, nir_load_var(&b, i),
                                                                       nir_load_var(&b, j))))),
            15);
        nir_store_var(&b, j, nir_iadd_imm(&b, nir_load_var(&b, j), 1), 1);
        nir_pop_loop(&b, inner);
        nir_store_var(&b, i, nir_iadd_imm(&b, nir_load_var(&b, i), 1), 1);
        nir_pop_loop(&b, outer);
        result = nir_load_var(&b, sum);
    } else if (form != FORM_PLAIN) {
        nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
        nir_variable *j = nir_local_variable_create(b.impl, glsl_int_type(), "j");
        for (unsigned k = 0; form == FORM_LOOPS && k < size; ++k)
            nir_store_deref(&b, nir_build_deref_array_imm(&b, whole, k), f, 15);
        nir_store_var(&b, i, zero, 1);
        nir_loop *outer = nir_push_loop(&b);
        nir_if *stop = nir_push_if(&b, nir_ige(&b, nir_load_var(&b, i), n));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_store_var(&b, j, zero, 1);
        nir_loop *inner = nir_push_loop(&b);
        stop = nir_push_if(&b, nir_ige(&b, nir_load_var(&b, j), m));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, stop);
        nir_deref_instr *cell = nir_build_deref_array(
            &b, whole, nir_iadd(&b, nir_load_var(&b, i), nir_load_var(&b, j)));
        nir_store_deref(&b, cell, nir_fadd(&b, nir_load_deref(&b, cell), f), 15);
        nir_store_var(&b, j, nir_iadd_imm(&b, nir_load_var(&b, j), 1), 1);
        nir_pop_loop(&b, inner);
        nir_store_var(&b, i, nir_iadd_imm(&b, nir_load_var(&b, i), 1), 1);
        nir_pop_loop(&b, outer);
        for (unsigned k = 0; form == FORM_LOOPS && k < size; ++k) {
            nir_def *v = nir_load_deref(&b, nir_build_deref_array_imm(&b, whole, k));
            result = result ? nir_fadd(&b, result, v) : v;
        }
        if (form == FORM_BRANCH) {
            nir_if *set = nir_push_if(&b, nir_ilt(&b, n, m));
            nir_store_deref(&b, nir_build_deref_array_imm(&b, whole, 0), f, 15);
            nir_pop_if(&b, set);
        }
        if (form == FORM_BRANCH)
            result = nir_load_deref(&b, nir_build_deref_array_imm(&b, whole, 0));
        if (form == FORM_DYNAMIC || form == FORM_QUAD || form == FORM_BRANCH ||
            form == FORM_TEXTURE || form == FORM_TEXTURE_LOD) {
            nir_def *at_m = nir_load_deref(&b, nir_build_deref_array(&b, whole, m));
            nir_def *at_n = nir_load_deref(&b, nir_build_deref_array(&b, whole, n));
            result = nir_fadd(&b, form == FORM_BRANCH ? nir_fadd(&b, result, at_m) : at_m, at_n);
        }
        if (form == FORM_QUAD)
            result = nir_fadd(&b, result, nir_ddx(&b, f));
        if (form == FORM_TEXTURE || form == FORM_TEXTURE_LOD)
            result = nir_fadd(&b, result, array_texture(&b, form == FORM_TEXTURE_LOD));
    } else {
        nir_store_deref(&b, nir_build_deref_array_imm(&b, whole, 0), nir_imm_vec4(&b, 0, 0, 0, 0),
                        15);
        nir_store_deref(&b, nir_build_deref_array(&b, whole, n), f, 15);
        result = nir_load_deref(&b, nir_build_deref_array(&b, whole, m));
    }
    nir_store_output(&b, result, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "array select fixture");
    return b.shader;
}

/* The scratch accesses of the adapter's IR for an array of WORDS dwords (arrays_to_local, one
 * after another from dword 0): the index of each access is made in the block of the access, under
 * the mask of the next power of two less one, and shared by the accesses with one address; every
 * access names the stride (four bytes a dword) and a dword inside it; the number of accesses,
 * indexes and distinct dwords as stated; and the array's index is clamped (a MIN and a MAX). */
static void scratch_use(const struct sgx535_fs_nir *ir, unsigned words, unsigned accesses,
                        unsigned indexes, unsigned dwords)
{
    unsigned n = 0, made = 0, distinct = 0, min = 0, max = 0;
    uint32_t mask = 1;
    bool seen[256] = {false};
    CHECK(words <= 256u);
    while (mask < words)
        mask <<= 1;
    for (uint32_t k = 0; k < ir->count; ++k) {
        const struct sgx535_fs_instruction *in = &ir->ir[k];
        min += in->op == SGX535_FS_MIN, max += in->op == SGX535_FS_MAX;
        if (in->op == SGX535_FS_LOCAL_INDEX) {
            made++;
            CHECK(in->imm == mask - 1u);
        }
        if (in->op != SGX535_FS_LOCAL_LOAD && in->op != SGX535_FS_LOCAL_STORE)
            continue;
        n++;
        CHECK(ir->ir[in->src[0]].op == SGX535_FS_LOCAL_INDEX);
        CHECK(in->imm >> 16 == 4u * words && (in->imm & 3u) == 0 &&
              (in->imm & 0xffffu) / 4u < words);
        for (uint32_t q = in->src[0] + 1u; q < k; ++q)
            CHECK(ir->ir[q].op != SGX535_FS_LOOP && ir->ir[q].op != SGX535_FS_ENDLOOP &&
                  ir->ir[q].op != SGX535_FS_IF && ir->ir[q].op != SGX535_FS_ELSE &&
                  ir->ir[q].op != SGX535_FS_ENDIF && ir->ir[q].op != SGX535_FS_BREAK &&
                  ir->ir[q].op != SGX535_FS_CONTINUE);
        if (!seen[(in->imm & 0xffffu) / 4u])
            seen[(in->imm & 0xffffu) / 4u] = true, distinct++;
    }
    CHECK(n == accesses && made == indexes && distinct == dwords && min && max);
}

/* No scratch access, no index. */
static void scratch_use_none(const struct sgx535_fs_nir *ir)
{
    for (uint32_t k = 0; k < ir->count; ++k)
        CHECK(ir->ir[k].op != SGX535_FS_LOCAL_INDEX && ir->ir[k].op != SGX535_FS_LOCAL_LOAD &&
              ir->ir[k].op != SGX535_FS_LOCAL_STORE);
}

/* Arrays with a varying index past what if-else trees of direct accesses fit: a
 * block that runs once forwards its stores; in nested loops the leaves are VARs,
 * with selects and no tree (or the instance's scratch area, array_scratch). The 64
 * temporaries stay. */
static void array_select_fragment(void)
{
    glsl_type_singleton_init_or_ref();
    for (unsigned looped = 0; looped < 2u; ++looped) {
        nir_shader *shader = array_fragment(looped, looped ? 11u : 512u);
        static struct sgx535_fs_nir ir;
        static struct sgx535_fs_program program;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &program) == SGX535_FS_OK);
        CHECK(program.temps <= SGX535_FS_TEMPS);
        CHECK(looped || program.temps < 8u);
        /* the nest's array is in scratch (44 dwords set, 4 read and 4 written in the loop, 44
         * read), an index for the sets, one for the loop's and one for the reads */
        if (looped)
            scratch_use(&ir, 44u, 44u + 8u + 44u, 3u, 44u);
        else
            scratch_use_none(&ir);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX545, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &program) == SGX535_FS_OK);
        CHECK(ir.key.core == SGX_USE_SGX545 && program.core == SGX_USE_SGX545);
        ralloc_free(shader);
    }
    /* an array only a varying index reaches, in loops: scratch costs less than the trees at any
     * length, and the trees cannot hold 30 entries and more; up to the stride limit (63 entries
     * are 1008 bytes), where 64 are refused with the trees' reason */
    static const unsigned sizes[] = {4, 30, 63, 64};
    for (unsigned k = 0; k < sizeof(sizes) / sizeof(*sizes); ++k) {
        const unsigned entries = sizes[k];
        nir_shader *shader = array_fragment(FORM_DYNAMIC, entries);
        static struct sgx535_fs_nir ir;
        const enum sgx535_fs_status status =
            sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir);
        if (entries == 64u) {
            CHECK(status == SGX535_FS_ERR_UNSUPPORTED && !strcmp(ir.reason, "phis"));
            scratch_use_none(&ir);
        } else {
            CHECK(status == SGX535_FS_OK);
            scratch_use(&ir, 4u * entries, 8u + 8u, 3u, 4u);
        }
        ralloc_free(shader);
    }
    /* a branch's store and the reads after it: an index of its own in each block, though entry 0
     * is the same address (4 stores in the branch, 4 reads of entry 0 and 4 each at m and n
     * after it, beside the loop's 8; the one of entry 0 first, the block's own) */
    {
        nir_shader *shader = array_fragment(FORM_BRANCH, 8);
        static struct sgx535_fs_nir ir;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        scratch_use(&ir, 32u, 8u + 4u + 12u, 5u, 4u);
        ralloc_free(shader);
    }
    /* an array of floats: the stride limit is a whole number of dwords, 255 are 1020 bytes and
     * accepted (a vec4 array stops at 63 entries, 1008), 256 are refused */
    for (unsigned entries = 255; entries <= 256; ++entries) {
        nir_shader *shader = array_fragment(FORM_FLOAT, entries);
        static struct sgx535_fs_nir ir;
        const enum sgx535_fs_status status =
            sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir);
        if (entries == 256u) {
            CHECK(status != SGX535_FS_OK);
            scratch_use_none(&ir);
        } else {
            CHECK(status == SGX535_FS_OK);
            scratch_use(&ir, entries, 2u + 2u, 3u, 1u);
        }
        ralloc_free(shader);
    }
    /* the trees stay where scratch is not asked for or not cheaper: an array no loop writes (read
     * in the nest; scratch would cost the loops less, but such programs are the trees' as they
     * were), and a loop NIR unrolls (no instructions in a loop either way, a tie) */
    for (unsigned form = FORM_READ; form <= FORM_TIE; ++form) {
        nir_shader *shader = array_fragment(form, 8u);
        static struct sgx535_fs_nir ir;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        scratch_use_none(&ir);
        ralloc_free(shader);
    }
    /* A quad program takes scratch as any other, where the trees do not fit (32 entries) and where
     * a round costs less in scratch (4): one with a derivative, and one with a read at the quad's
     * LOD or at an explicit one, whatever sampler a draw binds. */
    static const unsigned quad_forms[] = {FORM_QUAD, FORM_TEXTURE, FORM_TEXTURE_LOD};
    for (unsigned c = 0; c < 2u * ARRAY_SIZE(quad_forms); ++c) {
        const unsigned entries = c & 1u ? 32u : 4u;
        nir_shader *shader = array_fragment(quad_forms[c / 2u], entries);
        static struct sgx535_fs_nir ir;
        static struct sgx535_fs_program program;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        scratch_use(&ir, 4u * entries, 8u + 8u, 3u, 4u);
        for (unsigned sampler = 0; sampler < 3; ++sampler) {
            struct sgx535_fs_key key = ir.key;
            key.sampler[0].linear = sampler == 1u;
            if (sampler == 2u)
                key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = SGX535_FS_WRAP_REPEAT;
            CHECK(sgx535_fs_compile(ir.ir, ir.count, &key, &program) == SGX535_FS_OK);
        }
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* A loop whose bound the CPU cannot know, in uniform flow: a counter doubled up to the float
 * uniform at dword 0 (BOUNDED: the uniform itself, counted by an integer: a known bound). */
/* Bodies compiled without the witness their unknown bound asked for, and draws whose witness the
 * frame dropped (poulsback_metrics_loop_unwitnessed, wrapped). */
static unsigned unwitnessed_fixture;
void __wrap_poulsback_metrics_loop_unwitnessed(void);
void __wrap_poulsback_metrics_loop_unwitnessed(void)
{
    unwitnessed_fixture++;
}
/* PER_PIXEL: the limit plus the pixel's x, a bound that differs between pixels */
static nir_shader *witness_fragment(bool bounded, bool per_pixel)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "doubling");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *limit =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 4, .dest_type = nir_type_float32);
    if (per_pixel) {
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        limit = nir_fadd(&b, limit,
                         nir_load_interpolated_input(
                             &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                             .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1}));
    }
    nir_variable *x = nir_local_variable_create(b.impl, glsl_float_type(), "x");
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
    nir_store_var(&b, x, nir_imm_float(&b, bounded ? 0.0f : 1.0f), 1);
    nir_store_var(&b, sum, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    {
        nir_def *v = nir_load_var(&b, x);
        nir_break_if(&b, nir_fge(&b, v, limit));
        nir_store_var(&b, x, bounded ? nir_fadd_imm(&b, v, 1.0f) : nir_fmul_imm(&b, v, 2.0f), 1);
        nir_store_var(&b, sum, nir_fadd_imm(&b, nir_load_var(&b, sum), 0.0625f), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_def *total = nir_load_var(&b, sum);
    nir_store_output(&b, nir_vec4(&b, total, total, total, nir_imm_float(&b, 1.0f)), zero,
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    return b.shader;
}
/* The two faces of a draw with an offset on one. A pair needs the same words for both
 * (gpu_operation), so both have the frame's address at SLOT, whichever the frame gave it to. */
static const struct poulsback_frame_fragment *face_draws(struct poulsback_fragment *f,
                                                         struct poulsback_fragment_state state,
                                                         uint32_t slot, uint32_t address)
{
    const struct poulsback_frame_fragment *bound = NULL;
    const char *why = NULL;
    for (unsigned back = 0; back < 2u; ++back) {
        state.isp.offset = back;
        state.isp.offset_units = 1.0f;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && bound->constants[slot] == address);
    }
    return bound;
}

/* The truncation witness of an unknown bound in uniform flow: the draw's constant table holds
 * its dword's address at a slot of its own, 0 until the frame gives one, then the frame's (one
 * generation of SECONDARY words for each address), asked under the program's name; an error of
 * the frame's is the draw's, the word and the generation as they were; a sink the frame gives
 * when it could not make its witness BO is taken and counted unwitnessed; a known bound asks for
 * none, and a per-pixel one is compiled without the witness, counted
 * (docs/internals/compiler/index.md#truncation-reports). */
static void fragment_witness_draw(void)
{
    struct poulsback_fragment_state state = {
        .height = 32,
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        .isp = {.front_ccw = 1, .colormask = 15},
        .cb0 = (uint32_t[8]){0x447a0000u}, /* 1000.0 */
        .bytes = 8u * 4u};
    struct poulsback_ws_render *render = (struct poulsback_ws_render *)&state;
    const struct poulsback_frame_fragment *bound;
    const char *why = NULL;
    glsl_type_singleton_init_or_ref();
    nir_shader *shader = witness_fragment(false, false);
    unwitnessed_fixture = 0;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why);
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(!unwitnessed_fixture);
    CHECK(bound && !why && poulsback_fragment_loop_instructions(f));
    uint32_t slot = 0;
    uint32_t generation = bound->generation;
    witness_fixture.address = 0x30005004u;
    CHECK(!poulsback_fragment_witness(f, render) && witness_fixture.calls == 1u);
    CHECK(!strncmp(witness_fixture.name, "fragment program doubling (source ", 34));
    for (uint32_t k = 0; k < bound->constant_count; k++)
        slot = bound->constants[k] == 0x30005004u ? k : slot;
    CHECK(slot && bound->generation == generation + 1u);
    /* the same address again: no new generation; the next draw keeps it */
    CHECK(!poulsback_fragment_witness(f, render) && bound->generation == generation + 1u);
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && bound->constants[slot] == 0x30005004u && bound->generation == generation + 1u);
    /* another frame's dword is another block of words; a refusal leaves both */
    bound = face_draws(f, state, slot, 0x30005004u);
    generation = bound->generation;
    witness_fixture.address = 0x30006000u;
    CHECK(!poulsback_fragment_witness(f, render) && bound->constants[slot] == 0x30006000u &&
          bound->generation == generation + 1u);
    witness_fixture.error = -ENOMEM;
    CHECK(poulsback_fragment_witness(f, render) == -ENOMEM &&
          bound->constants[slot] == 0x30006000u && bound->generation == generation + 1u);
    /* the frame could not make its witness BO: the draw takes the sink it gives, counted */
    witness_fixture.error = 1;
    witness_fixture.address = 0x30007000u;
    CHECK(!poulsback_fragment_witness(f, render) && bound->constants[slot] == 0x30007000u &&
          bound->generation == generation + 2u && unwitnessed_fixture == 1u);
    face_draws(f, state, slot, 0x30007000u);
    witness_fixture.error = 0;
    unwitnessed_fixture = 0;
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    /* a known bound: no witness asked for */
    shader = witness_fragment(true, false);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why && poulsback_fragment_draw(f, &state, &why) && !why);
    witness_fixture.calls = 0;
    CHECK(!poulsback_fragment_witness(f, render) && !witness_fixture.calls && !unwitnessed_fixture);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    /* an unknown bound in per-pixel flow (a varying added to the limit): compiled without the
     * witness, counted; none asked for */
    shader = witness_fragment(false, true);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why && poulsback_fragment_draw(f, &state, &why) && !why);
    CHECK(poulsback_fragment_loop_instructions(f) && unwitnessed_fixture);
    witness_fixture.calls = 0;
    CHECK(!poulsback_fragment_witness(f, render) && !witness_fixture.calls);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}

/* The nest of loops in scratch (array_fragment): the program's loops hold under 140 instructions,
 * where the trees' hold 583, so the cap of a 250 x 250 target is 20 rounds at least (9 before);
 * the draw's constant table has the area at the slot the compiler gave it, with no address until
 * the frame gives one, then the frame's, kept for the draws after it (one generation of SECONDARY
 * words for each address); an error of the frame's is the draw's, the word and the generation as
 * they were; a program without an area asks for none. */
static void fragment_scratch_draw(void)
{
    struct poulsback_fragment_state state = {
        .height = 32,
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        .isp = {.front_ccw = 1, .colormask = 15},
        .cb0 = (uint32_t[8]){0},
        .bytes = 8u * 4u};
    struct poulsback_ws_render *render = (struct poulsback_ws_render *)&state;
    const struct poulsback_frame_fragment *bound;
    struct poulsback_local_area local;
    struct poulsback_fragment *f;
    const char *why = NULL;
    nir_shader *shader;
    uint32_t generation, loop;
    glsl_type_singleton_init_or_ref();
    shader = array_fragment(FORM_LOOPS, 11);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why);
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    poulsback_fragment_local_area(f, &local);
    CHECK(local.slot && local.stride == 176u &&
          local.bytes == sgx535_use_local_area_bytes(SGX_USE_SGX535, 176u));
    CHECK(local.slot < bound->constant_count && !bound->constants[local.slot]);
    loop = poulsback_fragment_loop_instructions(f);
    CHECK(loop && loop <= 140u && sgx535_loop_cap(250u * 250u, loop) >= 20u);
    /* the frame's area: its address in the slot, a new generation */
    generation = bound->generation;
    local_fixture.address = 0x30001230u;
    CHECK(poulsback_fragment_local(f, render) == 0 && local_fixture.calls == 1u);
    CHECK(local_fixture.stage == POULSBACK_LOCAL_FRAGMENT && local_fixture.stride == 176u &&
          local_fixture.bytes == local.bytes);
    CHECK(bound->constants[local.slot] == 0x30001230u && bound->generation == generation + 1u);
    /* the same address again, and the draws after it keep the address */
    CHECK(poulsback_fragment_local(f, render) == 0 && local_fixture.calls == 2u &&
          bound->generation == generation + 1u);
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why && bound->constants[local.slot] == 0x30001230u &&
          bound->generation == generation + 1u);
    /* another frame's area is another block of words */
    bound = face_draws(f, state, local.slot, 0x30001230u);
    generation = bound->generation;
    local_fixture.address = 0x30040010u;
    CHECK(poulsback_fragment_local(f, render) == 0 && bound->constants[local.slot] == 0x30040010u &&
          bound->generation == generation + 1u);
    /* the frame's refusals: the word and the generation stay */
    local_fixture.error = -ENOSPC;
    CHECK(poulsback_fragment_local(f, render) == -ENOSPC &&
          bound->constants[local.slot] == 0x30040010u && bound->generation == generation + 1u);
    local_fixture.error = 0;
    local_fixture.address = UINT64_C(1) << 32;
    CHECK(poulsback_fragment_local(f, render) == -EOVERFLOW &&
          bound->constants[local.slot] == 0x30040010u && bound->generation == generation + 1u);
    face_draws(f, state, local.slot, 0x30040010u);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    /* a program the trees hold: no area, none asked for */
    shader = array_fragment(FORM_PLAIN, 512);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why);
    bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    poulsback_fragment_local_area(f, &local);
    generation = bound->generation;
    local_fixture.calls = 0;
    CHECK(!local.slot && !local.stride && !local.bytes);
    CHECK(poulsback_fragment_local(f, render) == 0 && !local_fixture.calls &&
          bound->generation == generation);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}

/* More uniform dwords than SA holds: the dwords a branch condition is computed from, then the
 * most read, stay SA registers (the lower ones among the equally read), as many as the other
 * words leave room for beside the epilogue's three; the others are lanes of a FETCH of their
 * vec4 with a constant index. With 100 dwords everything stays in SA, as before. A branch
 * condition's dword that does not fit the registers, and a quad program's, is fetched in the
 * quad's invalid pixels too. */
enum {
    FS_PLAIN,
    FS_MIXED,
    FS_ARRAY,
    FS_BRANCH,
    FS_BRANCH_LAST,
    FS_BRANCH_ALL,
    FS_QUAD,
    FS_UNREAD,
    FS_LONG
};
/* The float dwords below FLOATS summed; but with FORM above FS_PLAIN dword 100 is an integer,
 * dwords 40 to 43 are read twice (as a vec4 too), and form-specific reads follow. */
static nir_shader *fs_spill_shader(unsigned floats, unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fs-spill");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *sum = nir_imm_float(&b, 0.0f);
    for (unsigned w = 0; w < floats; ++w)
        if ((form == FS_PLAIN || w != 100u) && (form != FS_UNREAD || w < 120u || w >= 124u))
            sum = nir_fadd(&b, sum,
                           nir_load_uniform(&b, 1, 32, zero, .base = w, .range = 1,
                                            .dest_type = nir_type_float32));
    if (form != FS_PLAIN) {
        nir_def *quad = nir_load_uniform(&b, 4, 32, zero, .base = 40, .range = 4,
                                         .dest_type = nir_type_float32);
        for (unsigned c = 0; c < 4u; ++c)
            sum = nir_fadd(&b, sum, nir_channel(&b, quad, c));
        nir_def *integer =
            nir_load_uniform(&b, 1, 32, zero, .base = 100, .range = 1, .dest_type = nir_type_int32);
        sum = nir_fadd(&b, sum, nir_i2f32(&b, integer));
        if (form == FS_ARRAY) { /* a read-only array of 20 floats, read at that integer */
            nir_variable *table = nir_local_variable_create(
                b.impl, glsl_array_type(glsl_float_type(), 20, 0), "table");
            for (int k = 0; k < 20; ++k)
                nir_store_array_var_imm(&b, table, k, nir_imm_float(&b, 0.5f * (float)k), 1);
            sum = nir_fadd(&b, sum, nir_load_array_var(&b, table, integer));
        }
    }
    if (form == FS_UNREAD) { /* the vec4 at dword 120, of which only the last component is read */
        nir_def *tail = nir_load_uniform(&b, 4, 32, zero, .base = 120, .range = 4,
                                         .dest_type = nir_type_float32);
        sum = nir_fadd(&b, sum, nir_channel(&b, tail, 3));
    }
    if (form >= FS_BRANCH && form <= FS_BRANCH_ALL) {
        /* a loop until a counter reaches dword 0, the last float dword, or the sum of them all */
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_def *limit =
            form == FS_BRANCH_ALL
                ? sum
                : nir_load_uniform(&b, 1, 32, zero, .base = form == FS_BRANCH ? 0u : floats - 1u,
                                   .range = 1, .dest_type = nir_type_float32);
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n), limit));
        nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
        nir_pop_loop(&b, NULL);
        sum = nir_fadd(&b, sum, nir_load_var(&b, n));
    }
    if (form == FS_QUAD) { /* a derivative of a varying: the quad's invalid pixels run */
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *v = nir_load_interpolated_input(
            &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        sum = nir_fadd(&b, sum, nir_ddx(&b, v));
    }
    if (form == FS_LONG) /* nearly as many instructions as a program may have */
        for (unsigned n = 0; n < 1770u; ++n)
            sum = nir_fadd(&b, sum,
                           nir_load_uniform(&b, 1, 32, zero, .base = n % 4u, .range = 1,
                                            .dest_type = nir_type_float32));
    nir_store_output(&b, nir_vec4(&b, sum, sum, sum, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fragment spill fixture");
    return b.shader;
}
static bool fs_has_word(const struct sgx535_fs_program *p, uint32_t word)
{
    for (uint32_t k = 0; k < p->constant_count; ++k)
        if (p->constant[k].kind == SGX535_FS_CONSTANT_UNIFORM && p->constant[k].value == word)
            return true;
    return false;
}
/* Whether the program reads dword WORD from the copy: the lane WORD & 3 of a FETCH whose
 * constant index is the memory words plus the dword of its vec4. */
static bool fs_fetches(const struct sgx535_fs_nir *ir, uint32_t word)
{
    for (uint32_t k = 0; k < ir->count; ++k) {
        const struct sgx535_fs_instruction *lane = &ir->ir[k];
        if (lane->op == SGX535_FS_FETCHC && lane->comp == (word & 3u)) {
            const struct sgx535_fs_instruction *fetch = &ir->ir[lane->src[0]];
            if (fetch->op == SGX535_FS_FETCH && fetch->comp == 1 &&
                fetch->index == ir->memory_words + (word & ~3u))
                return true;
        }
    }
    return false;
}
/* The FETCH instructions with a constant index, and the distinct vec4s of the dwords they
 * serve. */
static unsigned fs_fetch_count(const struct sgx535_fs_nir *ir)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < ir->count; ++k)
        n += ir->ir[k].op == SGX535_FS_FETCH && ir->ir[k].comp == 1;
    return n;
}
/* Each float dword is an SA register or one lane of a fetch, which indexes the copy at the
 * memory words plus its vec4's first dword and takes its own lane; the buffer needed ends at
 * the highest fetched dword. One FETCH serves a vec4's consecutive reads. */
static void fs_spill_account(const struct sgx535_fs_nir *ir, const struct sgx535_fs_program *p,
                             unsigned floats, bool plain)
{
    uint32_t highest = 0;
    unsigned groups = 0;
    bool group[64] = {false};
    for (uint32_t w = 0; w < floats; ++w) {
        if (!plain && w == 100u)
            continue;
        const bool register_ = fs_has_word(p, w);
        CHECK(fs_fetches(ir, w) == !register_);
        if (!register_) {
            highest = w + 1u;
            groups += !group[w / 4u];
            group[w / 4u] = true;
        }
    }
    CHECK(ir->cb_words == highest);
    CHECK(!highest || fs_fetch_count(ir) >= groups);
}
/* The spilled body leaves the epilogue its words: an alpha test and a blend (the two feedback
 * words) still link, and the table ends exactly full. A constant-colour blend links too: its
 * colour is a SOP2 source, which reaches SA 0-63 only, so a colour word past 63 is copied to a
 * temporary first. */
static void fs_epilogue_room(const struct sgx535_fs_program *p)
{
    static struct sgx535_fs_variant variant;
    struct sgx535_fs_epilogue_key key = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                         .colormask = 15,
                                         .blend = 1,
                                         .rgb_src = SGX535_FS_SRC_ALPHA,
                                         .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                         .alpha_src = SGX535_FS_SRC_ALPHA,
                                         .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                         .alpha_test = 1};
    CHECK(sgx535_fs_link(p, &key, &variant) == SGX535_FS_OK);
    CHECK(variant.constant_count == SGX535_FS_MAX_CONSTANTS - 1u);
    key.alpha_test = 0;
    CHECK(sgx535_fs_link(p, &key, &variant) == SGX535_FS_OK);
    CHECK(variant.constant_count == p->constant_count);
    key.rgb_src = SGX535_FS_CONSTANT_COLOR;
    CHECK(sgx535_fs_link(p, &key, &variant) == SGX535_FS_OK);
    /* the colour's word lies past SA 63 and the epilogue moves it into a temporary */
    unsigned colour = SGX535_FS_MAX_CONSTANTS;
    for (unsigned c = 0; c < variant.constant_count; ++c)
        if (variant.constant[c].kind == SGX535_FS_CONSTANT_EPILOGUE &&
            variant.constant[c].value == SGX535_FS_BLEND_COLOR)
            colour = c;
    CHECK(colour >= 64u && colour < variant.constant_count);
    bool copied = false;
    for (unsigned t = 0; t < variant.temps && !copied; ++t) {
        const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0};
        const struct sgx535_use_instruction mov = {
            .opcode = SGX535_USE_MOV,
            .skipinv = 1,
            .dst = {SGX535_USE_R, (uint8_t)t, 0},
            .src = {none, {SGX535_USE_SA, (uint8_t)colour, 0}, none}};
        uint32_t w[2];
        CHECK(sgx535_use_encode(&mov, w) == SGX535_USE_OK);
        for (unsigned i = 0; i < variant.instruction_count && !copied; ++i)
            copied = variant.words[2u * i] == w[0] && variant.words[2u * i + 1u] == w[1];
    }
    CHECK(copied);
}
/* Whether P's words run in the quad's invalid pixels: none but the flow controls and the truncation
 * witness's store carries .skipinv (w1 bit 23), or in a BRANCHLESS program none up to the last
 * sample or gradient and every one after it. The witness stores the loops' round count, the same in
 * every pixel of uniform flow, so its store from the valid pixels alone is the whole report
 * (sgx535_use_store_word). */
static bool words_run_invalid(const struct sgx535_fs_program *p, bool branchless)
{
    uint32_t end = p->instruction_count;
    for (; branchless && end; end--) {
        const uint32_t op = p->words[2u * end - 1u] >> 27;
        if (op == 28u || op == 4u) /* smp, fdsx and fdsy */
            break;
        if (op != 31u && !(p->words[2u * end - 1u] >> 23 & 1u))
            return false;
    }
    for (uint32_t k = 0; k < end; k++) {
        const uint32_t *w = &p->words[2u * k];
        uint32_t store[2];
        if (sgx535_use_store_word(store, p->core, w[0] >> 14 & 0x7fu, w[0] & 0x7fu) ==
                SGX535_USE_OK &&
            store[0] == w[0] && store[1] == w[1])
            continue;
        if (w[1] >> 27 != 31u && (w[1] >> 23 & 1u))
            return false;
    }
    return end != 0;
}
static void fragment_constant_spill(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    glsl_type_singleton_init_or_ref();
    /* 100 floats; 159 floats; 159 floats and a read-only array (20 memory words); 159 floats
     * and a loop that ends at dword 0, at the last dword, or at the sum of them all; 159
     * floats in a quad program */
    for (unsigned form = FS_PLAIN; form <= FS_QUAD; ++form) {
        const unsigned count = form == FS_PLAIN ? 100u : 159u;
        nir_shader *shader = fs_spill_shader(count, form);
        if (form == FS_BRANCH_ALL) {
            /* 158 dwords in the condition do not all fit the registers: the fetches the
             * condition reads are marked, and the program runs in the quad's invalid pixels
             * (no .skipinv on any word but the flow controls), so a task-uniform branch takes
             * the same value in every pixel */
            CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
            CHECK(ir.cb_words && fs_fetch_count(&ir));
            CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
            CHECK(words_run_invalid(&p, false));
            ralloc_free(shader);
            continue;
        }
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(ir.memory_words == (form == FS_ARRAY ? 20u : 0u));
        if (form == FS_QUAD) {
            /* a quad program runs its invalid pixels, and the fetches its gradient reads too */
            CHECK(ir.cb_words == count && fs_fetch_count(&ir));
            CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
            CHECK(words_run_invalid(&p, true));
            ralloc_free(shader);
            continue;
        }
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        fs_spill_account(&ir, &p, count, form == FS_PLAIN);
        if (form == FS_PLAIN) {
            /* everything fits: no fetch, words as before */
            CHECK(!ir.cb_words && !fs_fetch_count(&ir) && p.constant_count == 101u);
        } else {
            /* dword 100 is an integer: an SA register, never fetched */
            bool integer = false;
            for (uint32_t k = 1; k < p.constant_count; ++k)
                integer |= p.constant[k].kind == SGX535_FS_CONSTANT_UNIFORM_INT &&
                           p.constant[k].value == 100u;
            CHECK(integer);
            CHECK(p.constant_count == SGX535_FS_MAX_CONSTANTS - 3u);
            for (uint32_t w = 0; w < 4u; ++w)
                CHECK(fs_has_word(&p, 40 + w) && fs_has_word(&p, w));
            CHECK(fs_has_word(&p, 60) && !fs_has_word(&p, 130));
            if (form == FS_BRANCH_LAST) {
                /* the loop's last dword is a register, so the one below it is fetched instead:
                 * the loop links, where a fetched dword in its condition would be refused */
                CHECK(fs_has_word(&p, 158) && !fs_fetches(&ir, 158) && ir.cb_words == count - 1u);
                CHECK(!fs_has_word(&p, 157) && fs_fetches(&ir, 157));
            } else {
                CHECK(!fs_has_word(&p, 158) && ir.cb_words == count);
            }
            fs_epilogue_room(&p);
        }
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* A vec4 of which only the last component (dword 123) is read: the others are neither
 * registers nor fetched, and take no place in the ranking, so dwords 123 to 125 are the last
 * registers and the dwords above them are fetched. */
static void fragment_constant_unread(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    nir_shader *shader;
    glsl_type_singleton_init_or_ref();
    shader = fs_spill_shader(159, FS_UNREAD);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
    CHECK(p.constant_count == SGX535_FS_MAX_CONSTANTS - 3u && ir.cb_words == 159u);
    for (uint32_t w = 120; w < 123u; ++w)
        CHECK(!fs_fetches(&ir, w) && !fs_has_word(&p, w));
    CHECK(fs_has_word(&p, 123) && !fs_fetches(&ir, 123) && fs_has_word(&p, 125));
    CHECK(!fs_has_word(&p, 126) && fs_fetches(&ir, 126));
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* Where the SA table fills: K float dwords and nothing else leave one of the 128 words to sa0, so
 * 124 dwords fit beside the epilogue's three words and each one more is fetched, the first with the
 * copy's mask: from 125 dwords 123 stay and the rest are fetched. */
static void fragment_constant_boundary(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    for (unsigned floats = 118; floats <= 130u; ++floats) {
        nir_shader *shader = fs_spill_shader(floats, FS_PLAIN);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        if (floats <= 124u) {
            CHECK(p.constant_count == floats + 1u && !ir.cb_words && !fs_fetch_count(&ir));
        } else {
            CHECK(p.constant_count == SGX535_FS_MAX_CONSTANTS - 3u && ir.cb_words == floats);
            for (uint32_t w = 0; w < floats; ++w)
                CHECK(fs_has_word(&p, w) == (w < 123u));
        }
        if (floats >= 124u)
            fs_epilogue_room(&p);
        fs_spill_account(&ir, &p, floats, true);
        ralloc_free(shader);
    }
}
/* Draws around that boundary with no word of the epilogue's and with all three, an alpha test's and a
 * constant colour's: also with a loop, whose cap takes a word, and with every dword in the loop's
 * condition. FS_LONG has no instructions left for a fetch: up to 127 dwords it keeps its registers
 * and draws with a key that they leave room for, with more it is refused. Denormals leave all work
 * to the program; of other values the draw makes FS_LONG's sums, which leaves room for any key. */
static void fragment_constant_epilogue(void)
{
    static const unsigned forms[] = {FS_PLAIN, FS_BRANCH, FS_BRANCH_ALL, FS_LONG};
    static const uint32_t zeros[SGX535_FS_MAX_CONSTANTS + 2u];
    uint32_t cb[SGX535_FS_MAX_CONSTANTS + 2u];
    for (unsigned k = 0; k < ARRAY_SIZE(cb); ++k)
        cb[k] = 1;
    glsl_type_singleton_init_or_ref();
    for (unsigned at = 0; at < 4u; ++at)
        for (unsigned floats = 118; floats <= 130u; ++floats) {
            const bool full = forms[at] == FS_LONG;
            const char *why = NULL;
            nir_shader *shader = fs_spill_shader(floats, forms[at]);
            struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
            struct poulsback_fragment_state state = {
                .height = 32,
                .pixels = 1,
                .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
                .isp = {.front_ccw = 1, .colormask = 15},
                .cb0 = cb,
                .bytes = sizeof(cb)};
            CHECK(!f == (full && floats > 127u));
            if (!f) {
                ralloc_free(shader);
                continue;
            }
            CHECK(poulsback_fragment_draw(f, &state, &why));
            state.key.blend = state.key.alpha_test = 1;
            state.key.rgb_src = state.key.alpha_src = SGX535_FS_CONSTANT_COLOR;
            state.key.rgb_dst = state.key.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
            CHECK(!!poulsback_fragment_draw(f, &state, &why) == (!full || floats <= 124u));
            state.cb0 = zeros;
            CHECK(poulsback_fragment_draw(f, &state, &why));
            poulsback_fragment_destroy(f);
            ralloc_free(shader);
        }
    glsl_type_singleton_decref();
}

/* A draw of a program that reads 128 dwords of CB0 (the buffer's most), 123 of them past SA:
 * refused unless the bound buffer holds them; its copy is the array words then the buffer's
 * dwords, made again for each draw; and each FETCH reads the lane of the buffer's dword it names. */
static void fragment_constant_copy(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    uint32_t cb[SGX535_FS_MAX_CONSTANTS];
    glsl_type_singleton_init_or_ref();
    for (unsigned form = FS_PLAIN; form <= FS_ARRAY; form += FS_ARRAY - FS_PLAIN) {
        nir_shader *shader = fs_spill_shader(128, form);
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .cb0 = cb};
        CHECK(f && !why);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &body) == SGX535_FS_OK);
        CHECK(ir.cb_words == 128u && ir.memory_words == (form == FS_ARRAY ? 20u : 0u));
        CHECK(poulsback_fragment_memory_bytes(f) == (ir.memory_words + 128u) * 4u);
        for (unsigned w = 0; w < 128u; ++w)
            cb[w] = 0x3f800000u + w * 0x10000u; /* distinct finite floats, */
        cb[1] = 1; /* one a denormal, so that the program does all of its work itself */
        /* no buffer, or one that ends a dword short, is refused; the whole buffer is not */
        state.cb0 = NULL, state.bytes = 0;
        CHECK(!poulsback_fragment_draw(f, &state, &why) && why && !strcmp(why, "constants"));
        state.cb0 = cb, state.bytes = 127u * 4u, why = NULL;
        CHECK(!poulsback_fragment_draw(f, &state, &why) && why && !strcmp(why, "constants"));
        state.bytes = 128u * 4u, why = NULL;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why);
        /* the registers carry their dwords */
        unsigned kept = 0, mask = 0;
        for (uint32_t k = 1; k < body.constant_count; ++k) {
            if (body.constant[k].kind == SGX535_FS_CONSTANT_UNIFORM) {
                CHECK(bound->constants[k] == cb[body.constant[k].value]);
                kept++;
            }
            if (body.constant[k].kind == SGX535_FS_CONSTANT_MEMORY_MASK)
                mask = k;
        }
        CHECK(kept && kept < 128u && mask);
        /* a copy per draw: the array words, the dwords of the buffer, zeros, then a changed buffer */
        for (unsigned draw = 0; draw < 2u; ++draw) {
            const unsigned calls = stream_calls;
            unsigned extent = 1; /* the copy's words, rounded up to a power of two */
            while (extent < ir.memory_words + 128u)
                extent <<= 1;
            CHECK(poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, cb,
                                            512u) == 0);
            CHECK(stream_calls == calls + 1u && stream_bytes_last == (extent + 4u) * 4u);
            /* the draw's staging sum (poulsback_context.c) covers the copy and its alignment */
            CHECK(memory_staging(poulsback_fragment_memory_bytes(f)) == stream_bytes_last + 15u);
            CHECK(bound->constants[0] == 0x50010000u && bound->constants[mask] == extent - 1u);
            CHECK(stream_store[0] == 0);
            for (unsigned i = 0; i < ir.memory_words; ++i)
                CHECK(stream_store[1u + i] == ir.memory[i]);
            for (unsigned w = 0; w < 128u; ++w)
                CHECK(stream_store[1u + ir.memory_words + w] == cb[w]);
            for (unsigned i = 1u + ir.memory_words + 128u; i < extent + 4u; ++i)
                CHECK(stream_store[i] == 0);
            /* each FETCH lane reads the dword it names: the copy's dword after the FETCH's index */
            bool fetched[128] = {false};
            for (uint32_t k = 0; k < ir.count; ++k) {
                const struct sgx535_fs_instruction *lane = &ir.ir[k];
                if (lane->op != SGX535_FS_FETCHC || ir.ir[lane->src[0]].op != SGX535_FS_FETCH ||
                    ir.ir[lane->src[0]].comp != 1)
                    continue;
                const unsigned word = ir.ir[lane->src[0]].index - ir.memory_words + lane->comp;
                CHECK(word < 128u &&
                      stream_store[1u + ir.ir[lane->src[0]].index + lane->comp] == cb[word]);
                fetched[word] = true;
            }
            for (unsigned w = 0; w < 128u; ++w)
                CHECK(fetched[w] == (!fs_has_word(&body, w) && (form == FS_PLAIN || w != 100u)));
            for (unsigned w = 0; w < 128u; ++w)
                cb[w] ^= 0x00800000u;
        }
        /* the same state again after its copy: a draw cache hit, its words those of the copy
         * the draw makes again (no rebuild: the generation is the copy's) */
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why &&
              !poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, cb, 512u));
        const uint32_t generation = bound->generation;
        CHECK(poulsback_fragment_draw(f, &state, &why) == bound && !why &&
              bound->generation == generation);
        poulsback_fragment_destroy(f);
        ralloc_free(shader);
    }
    /* a body with array words only (all its dwords fit SA): one copy for a frame, the next
     * frame's another */
    {
        nir_shader *shader = fs_spill_shader(100, FS_ARRAY);
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .cb0 = cb,
            .bytes = sizeof(cb)};
        const unsigned calls = stream_calls;
        CHECK(f && !why && poulsback_fragment_draw(f, &state, &why) && !why);
        CHECK(poulsback_fragment_memory_bytes(f) == 20u * 4u);
        for (unsigned frame = 7; frame < 9u; ++frame)
            for (unsigned draw = 0; draw < 2u; ++draw)
                CHECK(poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, frame,
                                                NULL, 0) == 0);
        CHECK(stream_calls == calls + 2u);
        poulsback_fragment_destroy(f);
        ralloc_free(shader);
    }
    /* the program's first draw masks every colour (a depth pre-pass: no pixel task, no constant
     * table), the frame's copy follows, then a colour draw of the frame reuses that copy: its
     * address word is the copy's, its mask word the copy's extent */
    {
        nir_shader *shader = fs_spill_shader(100, FS_ARRAY);
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
        struct poulsback_fragment_state state = {.height = 32,
                                                 .key = {.target = SGX535_FS_TARGET_B8G8R8A8},
                                                 .isp = {.front_ccw = 1},
                                                 .cb0 = cb,
                                                 .bytes = sizeof(cb),
                                                 .frame = 7};
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(f && bound && !why && !bound->constant_count);
        CHECK(poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, NULL, 0) == 0);
        state.key.colormask = state.isp.colormask = 15;
        bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why && bound->constant_count);
        unsigned masks = 0;
        for (uint32_t k = 1; k < bound->constant_count; ++k)
            masks += bound->constants[k] == 31u; /* 20 words rounded up to 32 */
        CHECK(bound->constants[0] == 0x50010000u && masks);
        poulsback_fragment_destroy(f);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* A read-only array read for the alpha alone. A draw that keeps no alpha has a constant table
 * without the copy's mask. In one frame with draws that keep it, before or after them, it has the
 * words of a draw without a copy, and they have the copy's address and mask. */
static void fragment_memory_alpha(void)
{
    static const nir_shader_compiler_options options = {0};
    glsl_type_singleton_init_or_ref();
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fs-alpha");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_variable *table =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 20, 0), "table");
    for (unsigned k = 0; k < 20u; ++k)
        nir_store_array_var_imm(&b, table, (int)k, nir_imm_float(&b, 0.5f * (float)k), 1);
    nir_def *alpha = nir_load_array_var(
        &b, table,
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32));
    nir_def *colour =
        nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4, .dest_type = nir_type_float32);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *out = nir_ffma(&b, colour,
                            nir_load_interpolated_input(
                                &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                                .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1}),
                            nir_channel(&b, colour, 3));
    alpha = nir_fmul(&b, alpha, nir_channel(&b, out, 1));
    nir_store_output(&b, nir_vector_insert_imm(&b, out, alpha, 3), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fragment alpha array fixture");
    const uint32_t cb[8] = {3, 0, 0, 0, 0x3f000000u, 0x3e800000u, 0x3e000000u, 0x3f800000u};
    for (unsigned first = 0; first < 2u; ++first) {
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        CHECK(f && !why);
        for (unsigned draw = 0; draw < 4u; ++draw) {
            const bool keeps = (draw ^ first) & 1u;
            struct poulsback_fragment_state state = {
                .height = 32,
                .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = keeps ? 15 : 7},
                .isp = {.front_ccw = 1, .colormask = keeps ? 15 : 7},
                .cb0 = cb,
                .bytes = sizeof(cb)};
            struct poulsback_fragment *fresh =
                poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
            const struct poulsback_frame_fragment *want =
                poulsback_fragment_draw(fresh, &state, &why);
            state.frame = 7;
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
            CHECK(want && bound && !why && bound->constant_count == want->constant_count);
            CHECK(!poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, NULL, 0));
            unsigned copy = 0;
            for (uint32_t k = 1; k < bound->constant_count; ++k)
                if (bound->constants[k] != want->constants[k])
                    copy += keeps && bound->constants[k] == 31u ? 1u : 2u; /* 20 words up to 32 */
            CHECK(copy == keeps);
            CHECK(!keeps || bound->constants[0] == 0x50010000u);
            poulsback_fragment_destroy(fresh);
        }
        poulsback_fragment_destroy(f);
    }
    ralloc_free(b.shader);
    glsl_type_singleton_decref();
}

/* The float dwords below 150 summed with dword AT: the dwords past SA are lanes of FETCHes, AT's
 * the last. With TABLE words, a read-only array of that many floats is read too, at the integer
 * in dword 150: its memory words come first in the draw's copy. */
static nir_shader *fs_far_shader(unsigned at, unsigned table)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fs-far");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *sum = nir_imm_float(&b, 0.0f);
    for (unsigned w = 0; w <= 150u; ++w)
        sum = nir_fadd(&b, sum,
                       nir_load_uniform(&b, 1, 32, zero, .base = w < 150u ? w : at, .range = 1,
                                        .dest_type = nir_type_float32));
    if (table) {
        nir_variable *array = nir_local_variable_create(
            b.impl, glsl_array_type(glsl_float_type(), table, 0), "table");
        nir_def *integer =
            nir_load_uniform(&b, 1, 32, zero, .base = 150, .range = 1, .dest_type = nir_type_int32);
        for (unsigned k = 0; k < table; ++k)
            nir_store_array_var_imm(&b, array, k, nir_imm_float(&b, 0.5f * (float)k), 1);
        sum = nir_fadd(&b, sum, nir_load_array_var(&b, array, integer));
    }
    nir_store_output(&b, nir_vec4(&b, sum, sum, sum, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fragment far fixture");
    return b.shader;
}
/* The adapter takes the uniform dwords below SGX535_FS_UNIFORM_DWORDS: a read of dword 1023, of
 * 4099, behind the most that GL gives a program, or of the last, 8191, is a FETCH lane at its place
 * in the draw's copy (the mask word grows with the copy), a draw whose buffer ends a dword short of
 * it is refused, and the next dword is named.
 * Array words take their part of the copy: with the most of them dword 4095 is the last. The FETCH
 * index reaches 8188 and the mask word 8191, the copy 32,784 bytes. */
static void fragment_constant_range(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    static uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    const struct {
        unsigned at, table;
    } cases[] = {{1023u, 0},
                 {4099u, 0},
                 {SGX535_FS_UNIFORM_DWORDS - 1u, 0},
                 {SGX535_FS_UNIFORM_DWORDS, 0},
                 {4095u, SGX535_FS_MAX_MEMORY_WORDS},
                 {4096u, SGX535_FS_MAX_MEMORY_WORDS}};
    glsl_type_singleton_init_or_ref();
    for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
        const unsigned at = cases[i].at;
        nir_shader *shader = fs_far_shader(at, cases[i].table);
        const char *why = NULL;
        if (at + cases[i].table >= SGX535_FS_UNIFORM_DWORDS) {
            CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) ==
                  SGX535_FS_ERR_UNSUPPORTED);
            CHECK(!strcmp(ir.reason, "uniform words"));
            ralloc_free(shader);
            continue;
        }
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .cb0 = cb,
            .bytes = at * 4u};
        unsigned extent = 1, masks = 0, found = 0;
        CHECK(f && !why);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &body) == SGX535_FS_OK);
        CHECK(ir.memory_words == cases[i].table);
        CHECK(fs_fetches(&ir, at) && !fs_has_word(&body, at) && ir.cb_words == at + 1u);
        for (unsigned w = 0; w <= at; ++w)
            cb[w] = 0x3f800000u + w * 0x10000u; /* distinct finite floats */
        CHECK(!poulsback_fragment_draw(f, &state, &why) && why && !strcmp(why, "constants"));
        state.bytes = (at + 1u) * 4u, why = NULL;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why);
        while (extent < ir.memory_words + at + 1u)
            extent <<= 1;
        CHECK(poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, cb,
                                        state.bytes) == 0);
        CHECK(stream_bytes_last == (extent + 4u) * 4u);
        for (uint32_t k = 1; k < bound->constant_count; ++k)
            masks += bound->constants[k] == extent - 1u;
        CHECK(masks == 1u);
        for (unsigned w = 0; w < ir.memory_words; ++w)
            CHECK(stream_store[1u + w] == ir.memory[w]);
        for (uint32_t k = 0; k < ir.count; ++k) {
            const struct sgx535_fs_instruction *lane = &ir.ir[k];
            if (lane->op != SGX535_FS_FETCHC || ir.ir[lane->src[0]].op != SGX535_FS_FETCH ||
                ir.ir[lane->src[0]].comp != 1)
                continue;
            const unsigned word = ir.ir[lane->src[0]].index - ir.memory_words + lane->comp;
            /* the array's index is an integer */
            const uint32_t want = word == 150u && cases[i].table
                                      ? sgx535_sim_bits((float)(int32_t)cb[word])
                                      : cb[word];
            CHECK(word <= at && stream_store[1u + ir.ir[lane->src[0]].index + lane->comp] == want);
            found += word == at;
        }
        CHECK(found == 1u);
        poulsback_fragment_destroy(f);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* Integers and Booleans in the draw's copy: a table of each read at a pixel's index and 160 integers
 * read by themselves, more than the constant words hold. The copy has their values as floats, those
 * that a constant word of the kind has, and a dword nothing reads there as it is in the buffer. */
static void fragment_copy_integers(void)
{
    enum {
        TABLE = 3, /* the shortest that is fetched */
        INTS = 4,
        BOOLS = INTS + TABLE,
        SINGLES = BOOLS + TABLE,
        WORDS = SINGLES + 160
    };
    static const nir_shader_compiler_options options = {0};
    static struct sgx535_fs_nir ir;
    static uint32_t cb[WORDS];
    glsl_type_singleton_init_or_ref();
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fs-integers");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *i =
        nir_f2i32(&b, nir_load_interpolated_input(
                          &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
                          .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1}));
    nir_def *sum = nir_i2f32(&b, nir_load_uniform(&b, 1, 32, i, .base = INTS, .range = TABLE,
                                                  .dest_type = nir_type_int32));
    nir_def *truth =
        nir_load_uniform(&b, 1, 32, i, .base = BOOLS, .range = TABLE, .dest_type = nir_type_bool32);
    sum = nir_fadd(&b, sum, nir_b2f32(&b, nir_ine_imm(&b, truth, 0)));
    for (unsigned w = SINGLES; w < WORDS; ++w)
        sum = nir_fadd(&b, sum,
                       nir_i2f32(&b, nir_load_uniform(&b, 1, 32, zero, .base = w, .range = 1,
                                                      .dest_type = nir_type_int32)));
    nir_store_output(&b, nir_vec4(&b, sum, sum, sum, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fragment integers fixture");
    static const uint32_t integers[] = {0xffffffffu, 0x80000000u, 0x7fffffffu, 16777217u, 0, 7u};
    static const uint32_t truths[] = {0xffffffffu, 0, 1u, 0x80000000u};
    for (unsigned w = 0; w < WORDS; ++w)
        cb[w] = w >= BOOLS && w < SINGLES ? truths[w % ARRAY_SIZE(truths)]
                                          : integers[w % ARRAY_SIZE(integers)];
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    struct poulsback_fragment_state state = {
        .height = 32,
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        .isp = {.front_ccw = 1, .colormask = 15},
        .cb0 = cb,
        .bytes = sizeof(cb)};
    CHECK(f && !why);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
    CHECK(ir.cb_words == WORDS && !ir.memory_words);
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why);
    CHECK(!poulsback_fragment_memory(f, (struct poulsback_ws_render *)&state, 7u, cb, sizeof(cb)));
    unsigned single = 0;
    for (unsigned w = 0; w < WORDS; ++w) {
        const bool table = w >= INTS && w < SINGLES, truth_word = w >= BOOLS && w < SINGLES;
        bool lane = table;
        for (uint32_t k = 0; k < ir.count; ++k)
            lane |= ir.ir[k].op == SGX535_FS_FETCHC && ir.ir[ir.ir[k].src[0]].comp == 1 &&
                    ir.ir[ir.ir[k].src[0]].index + ir.ir[k].comp == w;
        float want = truth_word ? (cb[w] ? 1.0f : 0.0f) : (float)(int32_t)cb[w];
        if (!lane)
            memcpy(&want, &cb[w], 4);
        CHECK(!memcmp(&stream_store[1u + w], &want, 4));
        single += lane && !table;
    }
    CHECK(single > 20u);
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
    glsl_type_singleton_decref();
}

/* The if's body in FI_IF: a chain of FS_CHAIN rounds of min, max and mul. */
#define FS_CHAIN 12u
static float fs_chain(float t)
{
    for (unsigned k = 0; k < FS_CHAIN; ++k)
        t = fminf(fmaxf(t * t, 0.5f + 0.25f * (float)k), 8.0f + (float)k);
    return t;
}
/* An indexed uniform as the screen's indirect_const_addr passes it to the fragment adapter: a
 * load_uniform at a dword offset that is no constant, RANGE the variable's. The integer in
 * dword 0 is the index (the loop's bound in FI_LOOP). */
enum {
    FI_INT,    /* int table[8] at dword 1 */
    FI_PAIRS,  /* ivec2 pairs[4] at dword 1: pairs[i].y */
    FI_MATRIX, /* int m[2][3] at dword 2: m[i][j], j the integer in dword 1 */
    FI_VEC4,   /* vec4 table[COUNT] at dword 4 */
    FI_FLOATS, /* float table[COUNT] at dword 4 */
    FI_LOOP,   /* the sum of the vec4 table[COUNT] at dword 4 below i */
    FI_QUAD,   /* table[i] and a derivative, which runs a quad's invalid pixels */
    FI_BRANCH, /* a loop until a counter reaches table[i].x */
    FI_VLOOP,  /* a loop of a varying bound, the float table[COUNT] at dword 4 read at its round */
    FI_BASE0,  /* float table[COUNT] at dword 0, the index in dword COUNT */
    FI_IF,     /* float table[COUNT] at dword 4 read at i in an if on i >= 2, else 0 */
    FI_TWICE,  /* FI_BRANCH and a second colour output, which the adapter refuses itself */
    FI_RANGE,  /* a vec4 read of a variable of 2 dwords */
    FI_STEP3,  /* int table[9] at dword 1 read at 3 i + 1 */
    FI_REVERSE /* int table[8] at dword 1 read at 7 - i, NIR's iadd(ineg(i), 7) */
};
static nir_shader *fs_index_shader(unsigned form, unsigned count)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "fs-index");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *i = nir_load_uniform(&b, 1, 32, zero, .base = form == FI_BASE0 ? count : 0, .range = 1,
                                  .dest_type = nir_type_int32);
    nir_def *x;
    if (form == FI_REVERSE || form == FI_STEP3) {
        nir_def *at = form == FI_REVERSE ? nir_iadd_imm(&b, nir_ineg(&b, i), 7)
                                         : nir_iadd_imm(&b, nir_imul_imm(&b, i, 3), 1);
        x = nir_i2f32(&b, nir_load_uniform(&b, 1, 32, at, .base = 1,
                                           .range = form == FI_REVERSE ? 8 : 9,
                                           .dest_type = nir_type_int32));
    } else if (form == FI_INT) {
        x = nir_i2f32(
            &b, nir_load_uniform(&b, 1, 32, i, .base = 1, .range = 8, .dest_type = nir_type_int32));
    } else if (form == FI_PAIRS) {
        x = nir_i2f32(&b, nir_load_uniform(&b, 1, 32, nir_iadd_imm(&b, nir_imul_imm(&b, i, 2), 1),
                                           .base = 1, .range = 8, .dest_type = nir_type_int32));
    } else if (form == FI_MATRIX) {
        nir_variable *m =
            nir_variable_create(b.shader, nir_var_uniform,
                                glsl_array_type(glsl_array_type(glsl_int_type(), 3, 0), 2, 0), "m");
        nir_def *j =
            nir_load_uniform(&b, 1, 32, zero, .base = 1, .range = 1, .dest_type = nir_type_int32);
        m->data.driver_location = 2;
        x = nir_i2f32(&b, nir_load_uniform(&b, 1, 32, nir_iadd(&b, nir_imul_imm(&b, i, 3), j),
                                           .base = 2, .range = 6, .dest_type = nir_type_int32));
    } else if (form == FI_FLOATS) {
        x = nir_load_uniform(&b, 1, 32, i, .base = 4, .range = count,
                             .dest_type = nir_type_float32);
        x = nir_vec4(&b, x, x, x, x);
    } else if (form == FI_LOOP) {
        nir_variable *n = nir_local_variable_create(b.impl, glsl_int_type(), "n");
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
        nir_store_var(&b, n, zero, 1);
        nir_store_var(&b, sum, nir_imm_vec4(&b, 0, 0, 0, 0), 15);
        nir_push_loop(&b);
        nir_break_if(&b, nir_ige(&b, nir_load_var(&b, n), i));
        nir_def *at = nir_imul_imm(&b, nir_load_var(&b, n), 4);
        nir_store_var(&b, sum,
                      nir_fadd(&b, nir_load_var(&b, sum),
                               nir_load_uniform(&b, 4, 32, at, .base = 4, .range = 4 * count,
                                                .dest_type = nir_type_float32)),
                      15);
        nir_store_var(&b, n, nir_iadd_imm(&b, nir_load_var(&b, n), 1), 1);
        nir_pop_loop(&b, NULL);
        x = nir_load_var(&b, sum);
    } else if (form == FI_BASE0) {
        x = nir_load_uniform(&b, 1, 32, i, .base = 0, .range = count,
                             .dest_type = nir_type_float32);
        x = nir_vec4(&b, x, x, x, x);
    } else if (form == FI_IF) {
        nir_variable *y = nir_local_variable_create(b.impl, glsl_float_type(), "y");
        nir_store_var(&b, y, nir_imm_float(&b, 0.0f), 1);
        nir_push_if(&b, nir_ige_imm(&b, i, 2));
        nir_def *t = nir_load_uniform(&b, 1, 32, i, .base = 4, .range = count,
                                      .dest_type = nir_type_float32);
        for (unsigned k = 0; k < FS_CHAIN; ++k) /* too long for the optimizer to flatten */
            t = nir_fmin(
                &b, nir_fmax(&b, nir_fmul(&b, t, t), nir_imm_float(&b, 0.5f + 0.25f * (float)k)),
                nir_imm_float(&b, 8.0f + (float)k));
        nir_store_var(&b, y, t, 1);
        nir_pop_if(&b, NULL);
        x = nir_load_var(&b, y);
        x = nir_vec4(&b, x, x, x, x);
    } else if (form == FI_RANGE) {
        x = nir_load_uniform(&b, 4, 32, nir_imul_imm(&b, i, 4), .base = 4, .range = 2,
                             .dest_type = nir_type_float32);
    } else if (form == FI_VLOOP) {
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *limit = nir_load_interpolated_input(
            &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_store_var(&b, sum, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_def *round = nir_load_var(&b, n);
        nir_push_if(&b, nir_fge(&b, round, limit));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, NULL);
        nir_store_var(&b, sum,
                      nir_fadd(&b, nir_load_var(&b, sum),
                               nir_load_uniform(&b, 1, 32, nir_f2i32(&b, round), .base = 4,
                                                .range = count, .dest_type = nir_type_float32)),
                      1);
        nir_store_var(&b, n, nir_fadd_imm(&b, round, 1.0), 1);
        nir_pop_loop(&b, NULL);
        x = nir_load_var(&b, sum);
        x = nir_vec4(&b, x, x, x, x);
    } else {
        x = nir_load_uniform(&b, 4, 32, nir_imul_imm(&b, i, 4), .base = 4, .range = 4 * count,
                             .dest_type = nir_type_float32);
    }
    if (form == FI_QUAD) {
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *v = nir_load_interpolated_input(
            &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *d = nir_ddx(&b, v);
        x = nir_fadd(&b, x, nir_vec4(&b, d, d, d, d));
    } else if (form == FI_BRANCH || form == FI_TWICE) {
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n), nir_channel(&b, x, 0)));
        nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
        nir_pop_loop(&b, NULL);
        x = nir_load_var(&b, n);
    }
    nir_store_output(&b, x->num_components == 4 ? x : nir_vec4(&b, x, x, x, x), zero,
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    if (form == FI_TWICE)
        nir_store_output(&b, nir_imm_vec4(&b, 0, 0, 0, 0), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA1, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "fragment index fixture");
    return b.shader;
}
static bool fs_has_kind(const struct sgx535_fs_program *p, uint32_t kind, uint32_t word)
{
    for (uint32_t k = 0; k < p->constant_count; ++k)
        if (p->constant[k].kind == kind && p->constant[k].value == word)
            return true;
    return false;
}
/* Without a fetch an indexed uniform is selects among direct reads of its array, the form
 * st/mesa's if-else trees had, every element an SA register: for an integer of up to eight elements
 * at a uniform's index (those its offset's stride reaches, ivec2 pairs: the y of each, or for the
 * two indexes of a matrix that give no stride the integer dwords of its variable), and for a float
 * in a branch condition, after the fetch's refusal. The literals the compares need are SA words
 * too. A float read in a per-pixel loop is a fetch, as that costs less than twelve selects. */
static void fragment_uniform_selects(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    /* the integer dwords from 0 as a mask; the float dwords from 4, of which the program uses each
     * STEP-th: the branch only the x of each vec4 */
    static const struct {
        unsigned form, integers, floats, step;
    } cases[] = {{FI_INT, 0x1ffu, 0, 1},
                 {FI_PAIRS, 0x155u, 0, 1},
                 {FI_MATRIX, 0xffu, 0, 1},
                 {FI_BRANCH, 1u, 8u * 4u, 4},
                 {FI_VLOOP, 0, 0, 1}};
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        const unsigned count = cases[c].form == FI_VLOOP ? 12 : 8;
        nir_shader *shader = fs_index_shader(cases[c].form, count);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        CHECK(!ir.memory_words && !fs_fetch_count(&ir));
        CHECK(ir.cb_words == (cases[c].form == FI_VLOOP ? 4u + count : 0u));
        for (uint32_t w = 0; w < 9u; ++w)
            CHECK(fs_has_kind(&p, SGX535_FS_CONSTANT_UNIFORM_INT, w) ==
                  !!(cases[c].integers >> w & 1u));
        for (uint32_t w = 0; w < 40u; ++w)
            CHECK(fs_has_kind(&p, SGX535_FS_CONSTANT_UNIFORM, w) ==
                  (w >= 4u && w < 4u + cases[c].floats && w % cases[c].step == 0));
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* The IR after IR[FROM] that closes it, for an IF its ELSE or ENDIF, a nested IF or loop opening
 * another. */
static uint32_t fs_close(const struct sgx535_fs_nir *ir, uint32_t from)
{
    const unsigned open = ir->ir[from].op == SGX535_FS_LOOP ? SGX535_FS_LOOP : SGX535_FS_IF,
                   close = open == SGX535_FS_LOOP ? SGX535_FS_ENDLOOP : SGX535_FS_ENDIF;
    unsigned nest = 0;
    for (uint32_t k = from + 1u; k < ir->count; ++k) {
        const unsigned op = ir->ir[k].op;
        if (!nest && (op == close || (op == SGX535_FS_ELSE && ir->ir[from].op == SGX535_FS_IF)))
            return k;
        nest += op == open;
        nest -= op == close && nest;
    }
    CHECK(!"unbalanced flow");
    return from;
}
/* One pixel of the scalar IR in floats, flow included: the integer in dword INDEX_WORD is INDEX,
 * the other dwords CB's; a FETCH reads the copy, the array words then CB, at an index that must
 * already lie inside it (the conversion's saturation of a negative or large float is not
 * assumed). The value of colour component COMP. */
static float fs_eval(const struct sgx535_fs_nir *ir, const uint32_t *cb, uint32_t index_word,
                     int index, unsigned comp)
{
    static float v[SGX535_FS_MAX_INSTRUCTIONS], var[64];
    static uint32_t copy[SGX535_FS_MAX_MEMORY_WORDS + SGX535_FS_UNIFORM_DWORDS + 4u];
    uint32_t loops[SGX535_FS_MAX_DEPTH], steps = 0;
    unsigned depth = 0;
    float out[4] = {0};
    memset(copy, 0, sizeof(copy));
    memcpy(copy, ir->memory, ir->memory_words * 4u);
    memcpy(copy + ir->memory_words, cb, ir->cb_words * 4u);
    sgx535_fs_nir_integers(ir, cb, copy + ir->memory_words);
    for (uint32_t k = 0; k < ir->count; ++k) {
        const struct sgx535_fs_instruction *in = &ir->ir[k];
        float a[4] = {0};
        CHECK(++steps < 4000000u);
        for (unsigned n = 0; n < sgx535_fs_sources(in) && n < 4u; ++n) {
            a[n] = v[in->src[n]];
            a[n] = in->mod[n] & SGX535_USE_ABS ? fabsf(a[n]) : a[n];
            a[n] = in->mod[n] & SGX535_USE_NEG ? -a[n] : a[n];
        }
        switch (in->op) {
        case SGX535_FS_CONST:
            memcpy(&v[k], &in->imm, 4);
            break;
        case SGX535_FS_UNIFORM:
            if (in->index == index_word)
                v[k] = (float)index;
            else
                memcpy(&v[k], &cb[in->index], 4);
            break;
        case SGX535_FS_MOV:
            v[k] = a[0];
            break;
        case SGX535_FS_ADD:
            v[k] = a[0] + a[1];
            break;
        case SGX535_FS_MAD:
            v[k] = a[0] * a[1] + a[2];
            break;
        case SGX535_FS_MUL:
            v[k] = a[0] * a[1];
            break;
        case SGX535_FS_MIN:
            v[k] = fminf(a[0], a[1]);
            break;
        case SGX535_FS_MAX:
            v[k] = fmaxf(a[0], a[1]);
            break;
        case SGX535_FS_SLT:
            v[k] = a[0] < a[1] ? 1.0f : 0.0f;
            break;
        case SGX535_FS_SGE:
            v[k] = a[0] >= a[1] ? 1.0f : 0.0f;
            break;
        case SGX535_FS_SEQ:
            v[k] = a[0] == a[1] ? 1.0f : 0.0f;
            break;
        case SGX535_FS_SEL:
            v[k] = a[0] != 0.0f ? a[1] : a[2];
            break;
        case SGX535_FS_FETCH:
            v[k] = in->comp ? (float)in->index : a[0];
            CHECK(v[k] >= 0.0f && v[k] < (float)(ir->memory_words + ir->cb_words));
            break;
        case SGX535_FS_FETCHC:
            memcpy(&v[k], &copy[(uint32_t)v[in->src[0]] + in->comp], 4);
            break;
        case SGX535_FS_STORE:
            var[in->index] = a[0];
            break;
        case SGX535_FS_LOAD:
            v[k] = var[in->index];
            break;
        case SGX535_FS_IF:
            if (v[in->src[0]] == 0.0f)
                k = fs_close(ir, k);
            break;
        case SGX535_FS_ELSE:
            k = fs_close(ir, k);
            break;
        case SGX535_FS_ENDIF:
            break;
        case SGX535_FS_LOOP:
            CHECK(depth < ARRAY_SIZE(loops));
            loops[depth++] = k;
            break;
        case SGX535_FS_BREAK:
            CHECK(depth);
            k = fs_close(ir, loops[--depth]);
            break;
        case SGX535_FS_ENDLOOP:
            CHECK(depth);
            k = loops[depth - 1u];
            break;
        case SGX535_FS_OUTPUT:
            if (in->index < 4u)
                out[in->index] = v[in->src[0]];
            break;
        default:
            CHECK(!"an op the fetch fixtures do not use");
        }
    }
    return out[comp];
}
/* A negated index (u[7 - i]) reaches every element below the constant: selects among all eight,
 * each index reading its own element (the selects began at element 7). */
static void fragment_uniform_selects_reverse(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    glsl_type_singleton_init_or_ref();
    nir_shader *shader = fs_index_shader(FI_REVERSE, 8);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
    CHECK(!ir.cb_words && !ir.memory_words && !fs_fetch_count(&ir));
    for (uint32_t w = 0; w < 9u; ++w)
        CHECK(fs_has_kind(&p, SGX535_FS_CONSTANT_UNIFORM_INT, w));
    for (uint32_t w = 1; w < 9u; ++w) {
        const float element = 10.0f + (float)w; /* the upload converts the integer words */
        memcpy(&cb[w], &element, 4);
    }
    for (int index = 0; index < 8; ++index) {
        const float want = 10.0f + (float)(1 + 7 - index), got = fs_eval(&ir, cb, 0, index, 0);
        CHECK(got == want);
    }
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* An odd stride's selects are the elements 3 i + 1 reaches (1, 4, 7), not element 0, which
 * only NIR's 2^32 wrap reaches (i = 0x55555555). Integers run as F32 after the selects (the upload
 * converts them), so the GPU never wraps: that index reads the default (7), as an index outside
 * the array may in GLSL 1.20 (no integer wrap is defined). */
static void fragment_uniform_selects_stride(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    glsl_type_singleton_init_or_ref();
    nir_shader *shader = fs_index_shader(FI_STEP3, 9);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
    for (uint32_t w = 0; w < 10u; ++w)
        CHECK(fs_has_kind(&p, SGX535_FS_CONSTANT_UNIFORM_INT, w) ==
              (w == 0 || w == 2u || w == 5u || w == 8u));
    for (uint32_t w = 1; w < 10u; ++w) {
        const float element = 10.0f + (float)w;
        memcpy(&cb[w], &element, 4);
    }
    for (int index = 0; index < 3; ++index)
        CHECK(fs_eval(&ir, cb, 0, index, 0) == 10.0f + (float)(1 + 3 * index + 1));
    CHECK(fs_eval(&ir, cb, 0, 0x55555555, 0) == 10.0f + 8.0f);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* How many ifs a FETCH with a register index sits in, the deepest. */
static unsigned fs_fetch_depth(const struct sgx535_fs_nir *ir)
{
    unsigned depth = 0, deepest = 0;
    for (uint32_t k = 0; k < ir->count; ++k) {
        depth += ir->ir[k].op == SGX535_FS_IF;
        depth -= ir->ir[k].op == SGX535_FS_ENDIF;
        if (ir->ir[k].op == SGX535_FS_FETCH && !ir->ir[k].comp)
            deepest = MAX2(deepest, depth);
    }
    return deepest;
}
/* A constant offset outside its variable, as an unrolled loop's round that no pixel reaches leaves
 * for s[i + 1], reads 0 and asks nothing of the buffer, whatever uniform lies there; lanes inside
 * keep their dwords. A dword inside the variable that the buffer does not hold skips the draw, as
 * does a read whose variable has no known size. A read at offset 0 names its variable itself,
 * whatever its range says. */
static void fragment_uniform_outside(void)
{
    enum { DWORDS = 12, INT_READ = 1 };
    static struct sgx535_fs_nir ir;
    static const struct {
        int offset;
        unsigned base, range, components, kind;
        unsigned inside; /* the lanes that read the buffer */
        unsigned needs;  /* the dwords the buffer must hold */
    } cases[] = {
        {4, 0, 4, 1, 0, 0, 0},        {3, 0, 4, 1, 0, 1, 4},   {3, 4, 4, 1, 0, 1, 8},
        {4, 4, 4, 1, 0, 0, 0},        {-1, 4, 4, 1, 0, 0, 0},  {4, 4, 4, 4, 0, 0, 0},
        {2, 4, 4, 4, 0, 3, 8},        {-2, 4, 4, 4, 0, 12, 6}, {4, 4, 4, 1, INT_READ, 0, 0},
        {1, 4, 4, 1, INT_READ, 1, 6}, {4, 4, 0, 1, 0, 1, 9},   {4, 4, ~0u, 1, 0, 1, 9},
        {0, 4, 1, 4, 0, 15, 8},       {-3, 0, 9, 4, 0, 8, 1},  {-4, 0, 9, 4, 0, 0, 0},
    };
    static const nir_shader_compiler_options options = {0};
    uint32_t cb[DWORDS];
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "outside a uniform");
        const bool integer = cases[c].kind == INT_READ;
        nir_def *x = nir_load_uniform(&b, cases[c].components, 32, nir_imm_int(&b, cases[c].offset),
                                      .base = (int)cases[c].base, .range = cases[c].range,
                                      .dest_type = integer ? nir_type_int32 : nir_type_float32);
        x = integer ? nir_i2f32(&b, x) : x;
        nir_store_output(&b, cases[c].components == 4 ? x : nir_replicate(&b, x, 4),
                         nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "outside a uniform");
        for (unsigned k = 0; k < DWORDS; ++k)
            cb[k] = sgx535_sim_bits(1.0f + (float)k);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
        for (unsigned lane = 0; lane < 4; ++lane) {
            const unsigned at = cases[c].components == 4 ? lane : 0;
            const int dword = (int)cases[c].base + cases[c].offset + (int)at;
            const float want = cases[c].inside >> at & 1u ? 1.0f + (float)dword : 0.0f;
            const float got =
                fs_eval(&ir, cb, integer ? (uint32_t)dword : UINT32_MAX, 1 + dword, lane);
            if (got != want)
                printf("outside a uniform: case %u lane %u: %g, not %g\n", c, lane, got, want);
            CHECK(got == want);
        }
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
        ralloc_free(b.shader);
        CHECK(f && !why);
        for (unsigned dwords = 0; f && dwords <= DWORDS; ++dwords) {
            struct poulsback_fragment_state state = {.height = 64,
                                                     .key = {.colormask = 15},
                                                     .isp = {.colormask = 15},
                                                     .cb0 = cb,
                                                     .bytes = dwords * 4u};
            why = NULL;
            const bool drawn = poulsback_fragment_draw(f, &state, &why);
            if (drawn != (dwords >= cases[c].needs))
                printf("outside a uniform: case %u with %u dwords: %s\n", c, dwords,
                       drawn ? "drawn" : why);
            CHECK(drawn == (dwords >= cases[c].needs));
            CHECK(drawn || !strcmp(why, "a constant a draw cannot supply"));
        }
        poulsback_fragment_destroy(f);
    }
    /* the same out of a loop, unrolled for five rounds over four elements */
    nir_shader *shader = fs_index_shader(FI_LOOP, 4);
    const struct sgx535_fs_fold bound = {.dword = 0, .kind = 1};
    const uint32_t rounds = 5;
    sgx535_fs_nir_fold(shader, &bound, &rounds, 1);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    unsigned reads = 0;
    for (uint32_t k = 0; k < ir.count; ++k) {
        CHECK(ir.ir[k].op != SGX535_FS_LOOP && ir.ir[k].op != SGX535_FS_FETCH);
        if (ir.ir[k].op == SGX535_FS_UNIFORM) {
            CHECK(ir.ir[k].index >= 4u && ir.ir[k].index < 4u + 16u);
            ++reads;
        }
    }
    CHECK(reads >= 16u);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* An indexed float read is one FETCH of the draw's copy at the dword offset clamped to the
 * variable (an index out of range reads its first or last dwords) and moved behind the array
 * words, the buffer needed ending at the variable's last dword: here 127, 128, 1023 and 4095.
 * No SA word holds a table dword, and the draw's buffer must reach the last. The evaluator
 * takes no saturation of the FETCH's index: a negative one must have been clamped (a table at
 * dword 0 needs no ADD, but still the MAX). */
static void fragment_uniform_fetch(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    static const struct {
        unsigned form, count, stride;
    } cases[] = {{FI_FLOATS, 124, 1},  /* the last dword read is 127 */
                 {FI_FLOATS, 125, 1},  /* 128 */
                 {FI_FLOATS, 1020, 1}, /* 1023 */
                 {FI_VEC4, 31, 4},     /* 127 */
                 {FI_VEC4, 1023, 4},   /* 4095 */
                 {FI_BASE0, 8, 1},     /* the table at dword 0, the index in dword 8 */
                 {FI_IF, 8, 1}};       /* in an if */
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        const unsigned form = cases[c].form, count = cases[c].count, stride = cases[c].stride;
        const unsigned base = form == FI_BASE0 ? 0u : 4u,
                       index_word = form == FI_BASE0 ? count : 0u;
        const unsigned end = base + count * stride;
        nir_shader *shader = fs_index_shader(form, count);
        const char *why = NULL;
        struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .cb0 = cb,
            .bytes = (end - 1u) * 4u};
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        CHECK(f && !why && ir.cb_words == end && !ir.memory_words);
        CHECK(fs_fetch_count(&ir) == 0 && fs_fetch_depth(&ir) == (form == FI_IF));
        for (uint32_t w = base ? 1u : 0u; w < end; ++w)
            CHECK(!fs_has_kind(&p, SGX535_FS_CONSTANT_UNIFORM, w));
        for (unsigned w = 0; w <= MAX2(end, index_word + 1u) - 1u; ++w)
            cb[w] = 0x3f800000u + w * 0x10000u; /* distinct finite floats */
        /* a buffer that ends a dword short of the variable is refused, the whole one is not */
        CHECK(!poulsback_fragment_draw(f, &state, &why) && why && !strcmp(why, "constants"));
        state.bytes = MAX2(end, index_word + 1u) * 4u, why = NULL;
        CHECK(poulsback_fragment_draw(f, &state, &why) && !why);
        const int indexes[] = {0,  1,   (int)count - 2, (int)count - 1, (int)count, (int)count + 7,
                               -5, 1100};
        for (unsigned k = 0; k < ARRAY_SIZE(indexes); ++k) {
            const int index = indexes[k];
            const unsigned element = index < 0 ? 0u : MIN2((unsigned)index, count - 1u);
            for (unsigned lane = 0; lane < 4u; ++lane) {
                uint32_t want = cb[base + element * stride + (stride == 4u ? lane : 0u)];
                const float got = fs_eval(&ir, cb, index_word, index, lane);
                if (form == FI_IF) {
                    float x;
                    memcpy(&x, &want, 4);
                    x = index < 2 ? 0.0f : fs_chain(x);
                    memcpy(&want, &x, 4);
                }
                CHECK(!memcmp(&got, &want, 4));
            }
        }
        poulsback_fragment_destroy(f);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* In a loop of a uniform bound the one fetch sits in the loop body, reads a vec4 at each round
 * (the sum of the rounds', past the table the last), and the draw links with the loop's cap. */
static void fragment_uniform_fetch_loop(void)
{
    static struct sgx535_fs_nir ir;
    static uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    static const int bounds[] = {0, 1, 7, 520, 523};
    const char *why = NULL;
    unsigned depth = 0, in_loop = 0, fetches = 0;
    nir_shader *shader;
    struct poulsback_fragment *f;
    glsl_type_singleton_init_or_ref();
    shader = fs_index_shader(FI_LOOP, 520);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(ir.cb_words == 4u + 4u * 520u && !fs_fetch_count(&ir));
    for (uint32_t k = 0; k < ir.count; ++k) {
        depth += ir.ir[k].op == SGX535_FS_LOOP;
        depth -= ir.ir[k].op == SGX535_FS_ENDLOOP;
        fetches += ir.ir[k].op == SGX535_FS_FETCH;
        in_loop += depth && ir.ir[k].op == SGX535_FS_FETCH && !ir.ir[k].comp;
    }
    CHECK(fetches == 1u && in_loop == 1u);
    for (unsigned w = 0; w < ir.cb_words; ++w)
        cb[w] = 0x3f800000u + w * 0x10000u; /* distinct finite floats */
    {
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15},
            .cb0 = cb,
            .bytes = ir.cb_words * 4u};
        CHECK(poulsback_fragment_draw(f, &state, &why) && !why);
        CHECK(poulsback_fragment_loop_instructions(f) > 0);
    }
    for (unsigned k = 0; k < ARRAY_SIZE(bounds); ++k)
        for (unsigned lane = 0; lane < 4u; ++lane) {
            float want = 0.0f;
            for (int round = 0; round < bounds[k]; ++round) {
                const uint32_t bits = cb[4u + MIN2((unsigned)round, 519u) * 4u + lane];
                float element;
                memcpy(&element, &bits, 4);
                want += element;
            }
            const float got = fs_eval(&ir, cb, 0, bounds[k], lane);
            CHECK(fabsf(got - want) <= 1e-6f * fabsf(want));
        }
    poulsback_fragment_destroy(f);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* Refusals that stay refusals, with the reason the program is refused for: a retry as selects
 * or as a fetch in the invalid pixels that the adapter itself refuses leaves the first reason (a
 * second colour output is the adapter's to refuse, beside a branch condition's fetch), a fetch past
 * the buffer's 8,192 dwords has no retry, and a variable shorter than the load is no fetch (and no
 * selects). */
static void fragment_uniform_refusals(void)
{
    static struct sgx535_fs_nir ir;
    static const struct {
        unsigned form, count;
        const char *reason;
    } cases[] = {{FI_TWICE, 8, "indexed uniform in a branch condition"},
                 {FI_VEC4, 2048, "uniform words"},
                 {FI_RANGE, 1, "indexed uniform range"}};
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        nir_shader *shader = fs_index_shader(cases[c].form, cases[c].count);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) ==
              SGX535_FS_ERR_UNSUPPORTED);
        CHECK(!strcmp(ir.reason, cases[c].reason));
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* The driver takes SHADER, a quad program that reads texture unit 0 or none, and draws triangles
 * with it from the BYTES of constants at CB. */
static void quad_is_drawn(const nir_shader *shader, const uint32_t *cb, uint32_t bytes)
{
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    const uint32_t none[4] = {0};
    struct poulsback_fragment_texture t = {.form = {.result = SGX535_FS_RESULT_U8X4},
                                           .words = {{0x7e000000u, 0x7e000001u, 0x7e000002u}},
                                           .handle = 77};
    struct poulsback_fragment_state state = {
        .height = 32,
        .texture = {&t},
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        .isp = {.object = SGX535_ISP_TRIANGLES, .front_ccw = 1, .colormask = 15},
        .cb0 = cb ? cb : none,
        .bytes = cb ? bytes : sizeof(none)};
    CHECK(f && !why);
    CHECK(poulsback_fragment_draw(f, &state, &why) && !why);
    poulsback_fragment_destroy(f);
}
/* An indexed uniform is fetched in the quad's invalid pixels too, with no .skipinv on a word that a
 * gradient or a branch may read: in a quad program of any table, and in a loop's branch condition
 * when its selects do not compile (a table of 150) or are too many to try (of 1,000). Only the
 * condition's fetches need the mark (FETCH imm 1) for that. */
static void fragment_uniform_fetch_invalid(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static const uint32_t cb[SGX535_FS_UNIFORM_DWORDS];
    static const struct {
        unsigned form, count;
    } cases[] = {{FI_QUAD, 8}, {FI_QUAD, 1000}, {FI_BRANCH, 150}, {FI_BRANCH, 1000}};
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        nir_shader *shader = fs_index_shader(cases[c].form, cases[c].count);
        bool marked = false;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        for (uint32_t k = 0; k < ir.count; ++k)
            marked |= ir.ir[k].op == SGX535_FS_FETCH && ir.ir[k].imm;
        CHECK(ir.cb_words && marked == (cases[c].form == FI_BRANCH));
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        CHECK(words_run_invalid(&p, cases[c].form == FI_QUAD));
        if (cases[c].form == FI_QUAD)
            quad_is_drawn(shader, cb, ir.cb_words * 4u);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* A read-only float t[64], t[k] = k / 2, read at the uniform integer i or at a loop's counter; too
 * long for NIR to unroll the loop to its end. */
enum {
    CA_IF,        /* an if too long to flatten on t[i] >= 1 */
    CA_SUM,       /* the sum below i */
    CA_QUAD,      /* CA_SUM and an implicit-LOD read at a computed coordinate */
    CA_CONDITION, /* a loop until its counter reaches t[i], which NIR counts as per-pixel */
    CA_PIXEL,     /* the sum below a varying */
    CA_GUARD,     /* CA_SUM where a varying is above 0 */
    CA_GRADIENT,  /* t[i] and a derivative */
    CA_NEST, /* y = y v + t[i] in two constant loops, 3 by 3, which unroll one after the other */
    CA_NEST_SUM,     /* the same with t[3 row + column] added */
    CA_NEST_OTHER,   /* CA_NEST_SUM and a second table read at a varying */
    CA_NEST_VARYING, /* CA_NEST_SUM and t read at a varying */
    CA_NEST_UNIFORM  /* CA_NEST and a uniform float[8] at dword 4, read at the integer in dword 1 */
};
static nir_shader *fs_constant_array(unsigned form)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "constants");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *i =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *v = nir_load_interpolated_input(
        &b, 1, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_variable *t =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 64, 0), "t");
    nir_variable *n = nir_local_variable_create(b.impl, glsl_int_type(), "n");
    nir_variable *y = nir_local_variable_create(b.impl, glsl_float_type(), "y");
    nir_deref_instr *whole = nir_build_deref_var(&b, t);
    for (unsigned k = 0; k < 64u; ++k)
        nir_store_deref(&b, nir_build_deref_array_imm(&b, whole, k),
                        nir_imm_float(&b, 0.5f * (float)k), 1);
    nir_store_var(&b, n, zero, 1);
    nir_store_var(&b, y, nir_imm_float(&b, 0.0f), 1);
    if (form == CA_IF) {
        nir_def *x = nir_load_deref(&b, nir_build_deref_array(&b, whole, i));
        nir_push_if(&b, nir_fge(&b, x, nir_imm_float(&b, 1.0f)));
        x = v;
        for (unsigned k = 0; k < FS_CHAIN; ++k)
            x = nir_fmin(
                &b, nir_fmax(&b, nir_fmul(&b, x, x), nir_imm_float(&b, 0.5f + 0.25f * (float)k)),
                nir_imm_float(&b, 8.0f + (float)k));
        nir_store_var(&b, y, x, 1);
        nir_pop_if(&b, NULL);
    } else if (form == CA_GRADIENT) {
        nir_store_var(&b, y, nir_load_deref(&b, nir_build_deref_array(&b, whole, i)), 1);
    } else if (form >= CA_NEST) {
        nir_variable *inner = nir_local_variable_create(b.impl, glsl_int_type(), "inner");
        nir_push_loop(&b);
        nir_def *row = nir_load_var(&b, n);
        nir_break_if(&b, nir_ige_imm(&b, row, 3));
        nir_store_var(&b, inner, zero, 1);
        nir_push_loop(&b);
        nir_def *column = nir_load_var(&b, inner);
        nir_break_if(&b, nir_ige_imm(&b, column, 3));
        nir_def *x = nir_fadd(&b, nir_fmul(&b, nir_load_var(&b, y), v),
                              nir_load_deref(&b, nir_build_deref_array(&b, whole, i)));
        if (form >= CA_NEST_SUM && form <= CA_NEST_VARYING)
            x = nir_fadd(
                &b, x,
                nir_load_deref(&b, nir_build_deref_array(
                                       &b, whole, nir_iadd(&b, nir_imul_imm(&b, row, 3), column))));
        nir_store_var(&b, y, x, 1);
        nir_store_var(&b, inner, nir_iadd_imm(&b, column, 1), 1);
        nir_pop_loop(&b, NULL);
        nir_store_var(&b, n, nir_iadd_imm(&b, row, 1), 1);
        nir_pop_loop(&b, NULL);
    } else {
        if (form == CA_GUARD)
            nir_push_if(&b, nir_flt(&b, nir_imm_float(&b, 0.0f), v));
        nir_push_loop(&b);
        nir_def *at = nir_load_var(&b, n), *round = nir_i2f32(&b, at);
        nir_break_if(
            &b, form == CA_CONDITION
                    ? nir_fge(&b, round, nir_load_deref(&b, nir_build_deref_array(&b, whole, i)))
                : form == CA_PIXEL ? nir_fge(&b, round, v)
                                   : nir_ige(&b, at, i));
        nir_store_var(&b, y,
                      nir_fadd(&b, nir_load_var(&b, y),
                               form == CA_CONDITION
                                   ? v
                                   : nir_load_deref(&b, nir_build_deref_array(&b, whole, at))),
                      1);
        nir_store_var(&b, n, nir_iadd_imm(&b, at, 1), 1);
        nir_pop_loop(&b, NULL);
        if (form == CA_GUARD)
            nir_pop_if(&b, NULL);
    }
    nir_def *x = nir_load_var(&b, y);
    if (form == CA_NEST_OTHER || form == CA_NEST_VARYING) {
        nir_deref_instr *read = whole;
        if (form == CA_NEST_OTHER) {
            read = nir_build_deref_var(
                &b, nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 64, 0),
                                              "other"));
            for (unsigned k = 0; k < 64u; ++k)
                nir_store_deref(&b, nir_build_deref_array_imm(&b, read, k),
                                nir_imm_float(&b, 3.0f + (float)(k * k)), 1);
        }
        x = nir_fadd(&b, x, nir_load_deref(&b, nir_build_deref_array(&b, read, nir_f2i32(&b, v))));
    }
    if (form == CA_NEST_UNIFORM) {
        nir_def *j = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 1), .base = 0, .range = 2,
                                      .dest_type = nir_type_int32);
        x = nir_fadd(
            &b, x,
            nir_load_uniform(&b, 1, 32, j, .base = 4, .range = 8, .dest_type = nir_type_float32));
    }
    if (form == CA_GRADIENT)
        x = nir_fadd(&b, x, nir_ddx(&b, v));
    if (form == CA_QUAD) {
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        nir_def *square = nir_fmul(&b, v, v);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec2(&b, square, v));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        x = nir_fadd(&b, x, nir_channel(&b, &tex->def, 0));
    }
    nir_store_output(&b, nir_vec4(&b, x, x, x, x), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "constant array fixture");
    return b.shader;
}
/* CA_IF's program P of IR with one valid pixel: the index 1 (t 0.5) passes the if by and 2 (t 1.0)
 * enters it. The model refuses a branch whose condition differs between the pixels, as it would
 * from an invalid pixel's register that no fetch loaded. */
static void constant_array_branch(const struct sgx535_fs_nir *ir, const struct sgx535_fs_program *p)
{
    enum { BASE = 0x1000 };
    static uint32_t memory[1u + 64u + 3u], code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    memcpy(&memory[1], ir->memory, ir->memory_words * sizeof(uint32_t));
    memcpy(code, p->words, 8u * p->instruction_count);
    code[2u * p->instruction_count] = 0;
    code[2u * p->instruction_count + 1u] = 0xf8040140u; /* the end, which the epilogue holds */
    for (unsigned i = 1; i <= 2u; ++i) {
        struct sgx535_sim sim = {.memory = memory,
                                 .memory_base = BASE,
                                 .memory_words = ARRAY_SIZE(memory),
                                 .invalid = {false, true, true, true}};
        sim.sa[0] = BASE;
        for (uint32_t k = 1; k < p->constant_count; ++k) {
            const struct sgx535_fs_constant c = p->constant[k];
            CHECK(c.kind == SGX535_FS_CONSTANT_UNIFORM_INT ||
                  c.kind == SGX535_FS_CONSTANT_MEMORY_MASK || c.kind == SGX535_FS_CONSTANT_LITERAL);
            sim.sa[k] = c.kind == SGX535_FS_CONSTANT_UNIFORM_INT ? sgx535_sim_bits((float)i)
                        : c.kind == SGX535_FS_CONSTANT_LITERAL   ? c.value
                                                                 : 63u;
        }
        for (unsigned q = 0; q < 4u; ++q)
            sim.pixel[q].pa[p->iteration[0].pa] = sgx535_sim_bits(1.5f);
        const bool ran = sgx535_sim_run(&sim, code, p->instruction_count + 1u);
        if (!ran)
            fprintf(stderr, "constant array branch, index %u: %s\n", i, sim.error);
        CHECK(ran);
        CHECK(sim.pixel[0].r[p->color[0].number] ==
              sgx535_sim_bits(i == 1u ? 0.0f : fs_chain(1.5f)));
    }
}
/* Such an array is fetched from the draw's copy, in loops all pixels run alike too. A branch's
 * condition read there runs in the quad's invalid pixels as well: every fetch is marked, and no
 * word the branch may read carries .skipinv. In per-pixel flow, which takes no fetch, the array is
 * direct accesses. */
static void fragment_constant_array(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static const struct {
        unsigned form;
        bool memory, invalid;
    } cases[] = {{CA_IF, true, true},          {CA_SUM, true, false},    {CA_QUAD, true, false},
                 {CA_CONDITION, false, false}, {CA_PIXEL, false, false}, {CA_GUARD, false, false},
                 {CA_GRADIENT, true, false}};
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        nir_shader *shader = fs_constant_array(cases[c].form);
        unsigned fetches = 0, marked = 0;
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        for (uint32_t k = 0; k < ir.count; ++k)
            if (ir.ir[k].op == SGX535_FS_FETCH)
                fetches++, marked += ir.ir[k].imm != 0;
        CHECK(ir.memory_words == (cases[c].memory ? 64u : 0u) && !!fetches == cases[c].memory);
        CHECK(marked == (cases[c].invalid ? fetches : 0u));
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        CHECK((!cases[c].invalid && cases[c].form != CA_QUAD) || words_run_invalid(&p, false));
        if (cases[c].form == CA_IF)
            constant_array_branch(&ir, &p);
        if (cases[c].form == CA_QUAD || cases[c].form == CA_GRADIENT)
            quad_is_drawn(shader, NULL, 0);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* The FETCH instructions with a computed index. */
static unsigned fs_index_fetches(const struct sgx535_fs_nir *ir)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < ir->count; ++k)
        n += ir->ir[k].op == SGX535_FS_FETCH && !ir->ir[k].comp;
    return n;
}
/* The index of a fetch in a program with derivatives is a fold candidate, as is that of a constant
 * table's in loops that unrolled after the table moved to memory. Folded, the program has the
 * element without a fetch: a literal of the table, an SA word of the uniform array. The same reads
 * in a program without derivatives or loops name none, nor does one where those loops read a table
 * at their counters as well, whatever a second table's index is; but it does where a varying
 * indexes the same table, which is in memory then in any case. A uniform array beside such a table
 * names none. LEFT fetches stay in the variant. */
static void fragment_fold_index(void)
{
    static struct sgx535_fs_nir ir;
    struct sgx535_fs_fold fold[SGX535_FS_FOLDS];
    const uint32_t value = 3;
    static const struct {
        bool table, folds;
        unsigned form, left;
    } cases[] = {{false, false, FI_FLOATS, 0},    {false, true, FI_QUAD, 0},
                 {true, false, CA_IF, 0},         {true, true, CA_GRADIENT, 0},
                 {true, true, CA_NEST, 0},        {true, false, CA_NEST_SUM, 0},
                 {true, false, CA_NEST_OTHER, 0}, {true, true, CA_NEST_VARYING, 1},
                 {true, true, CA_NEST_UNIFORM, 1}};
    glsl_type_singleton_init_or_ref();
    for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
        const bool table = cases[c].table;
        nir_shader *shader =
            table ? fs_constant_array(cases[c].form) : fs_index_shader(cases[c].form, 8);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK &&
              fs_index_fetches(&ir));
        for (uint32_t k = 0; k < ir.count; ++k)
            CHECK(ir.ir[k].op != SGX535_FS_LOOP);
        CHECK(sgx535_fs_fold_candidates(ir.ir, ir.count, fold) == cases[c].folds);
        if (cases[c].folds) {
            bool found = false;
            CHECK(fold[0].dword == 0 && fold[0].kind == 1);
            sgx535_fs_nir_fold(shader, fold, &value, 1);
            CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
            CHECK(fs_index_fetches(&ir) == cases[c].left &&
                  (!ir.cb_words || cases[c].form == CA_NEST_UNIFORM));
            for (uint32_t k = 0; k < ir.count; ++k)
                found |=
                    table ? ir.ir[k].op == SGX535_FS_CONST && ir.ir[k].imm == sgx535_sim_bits(1.5f)
                          : ir.ir[k].op == SGX535_FS_UNIFORM && ir.ir[k].index == 4u + 12u;
            CHECK(found);
        }
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* A vertex program's 1-bit Boolean equality, xor and select, and the sign-bit
 * idioms of NIR's atan, take the arithmetic forms; integer xor stays refused. */
static void vertex_bool_forms(void)
{
    static struct sgx535_vertex_nir_program p;
    const struct nir_shader_compiler_options options = {0};
    for (unsigned integer = 0; integer < 2u; ++integer) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "bool-forms");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_variable *out =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        out->data.location = VARYING_SLOT_VAR0;
        nir_def *v = nir_load_var(&b, in);
        nir_def *x = nir_channel(&b, v, 0), *y = nir_channel(&b, v, 1);
        nir_def *l = nir_flt_imm(&b, x, 0.0), *r = nir_flt_imm(&b, y, 0.0);
        nir_def *select = nir_bcsel(&b, l, nir_ieq(&b, l, r), nir_ine(&b, l, r));
        nir_def *sign =
            nir_ior(&b, nir_iand_imm(&b, x, 0x80000000u), nir_iand_imm(&b, y, 0x7fffffffu));
        nir_def *last = integer ? nir_ixor(&b, x, y) : nir_b2f32(&b, nir_ixor(&b, l, r));
        nir_store_var(&b, pos, v, 0xf);
        nir_store_var(
            &b, out,
            nir_vec4(&b, nir_b2f32(&b, select), sign, nir_iand_imm(&b, x, 0x7fffffffu), last), 0xf);
        enum sgx535_vertex_status status = sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p);
        if (integer)
            CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal && !strcmp(p.refusal, "ixor"));
        else
            CHECK(status == SGX535_VERTEX_OK);
        ralloc_free(b.shader);
    }
}

/* A loop's phi of a negated value: its register write carries the modifier
 * through a form that links, since a move takes none. */
static void vertex_register_modifier(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "reg-modifier");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    nir_variable *a = nir_local_variable_create(b.impl, glsl_float_type(), "a");
    nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    out->data.location = VARYING_SLOT_VAR0;
    nir_def *v = nir_load_var(&b, in);
    nir_def *bound = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                      .dest_type = nir_type_float32);
    nir_store_var(&b, a, nir_channel(&b, v, 0), 1);
    nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge(&b, nir_load_var(&b, i), bound));
    nir_store_var(&b, a, nir_fneg(&b, nir_load_var(&b, a)), 1);
    nir_store_var(&b, i, nir_fadd_imm(&b, nir_load_var(&b, i), 1.0), 1);
    nir_pop_loop(&b, NULL);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, out,
                  nir_vec4(&b, nir_load_var(&b, a), nir_load_var(&b, a), nir_load_var(&b, a),
                           nir_load_var(&b, a)),
                  0xf);
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
    for (uint32_t k = 0; k < p.count; ++k)
        CHECK(p.instruction[k].opcode != SGX535_VERTEX_MOV ||
              (!p.instruction[k].source[0].negate && !p.instruction[k].source[0].absolute));
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    memset(components, 4, sizeof(components));
    CHECK(sgx535_vertex_nir_link(&p, components, &tc, 1, &code) == SGX535_VERTEX_OK);
    ralloc_free(b.shader);
}

/* GL clamps all four vertex colours, front and back, primary and secondary
 * (the rasterizer's clamp_vertex_color); a generic varying is written as it is. */
static void vertex_color_clamp(void)
{
    static const uint16_t outputs[] = {VARYING_SLOT_COL0, VARYING_SLOT_COL1, VARYING_SLOT_BFC0,
                                       VARYING_SLOT_BFC1, VARYING_SLOT_VAR0};
    static struct sgx535_vertex_nir_program p;
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "colors");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    nir_def *v = nir_load_var(&b, in);
    nir_store_var(&b, pos, v, 0xf);
    for (unsigned k = 0; k < ARRAY_SIZE(outputs); ++k) {
        nir_variable *out =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        out->data.location = outputs[k];
        nir_store_var(&b, out, nir_fadd_imm(&b, v, (double)k), 0xf);
    }
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
    CHECK(p.output_count == ARRAY_SIZE(outputs));
    for (unsigned k = 0; k < p.output_count; ++k)
        CHECK(p.output[k].clamp == (p.output[k].location != VARYING_SLOT_VAR0));
    ralloc_free(b.shader);
}

/* Mesa's spotlight: att = bcsel(cutoff < spot, pow(spot, exp), 0), where pow
 * of a negative spot is NaN. The select reads only its chosen side: one
 * SELECT, not a blend of both sides (fcsel likewise, on its float). */
static void vertex_select(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "spot");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    out->data.location = VARYING_SLOT_VAR0;
    nir_def *v = nir_load_var(&b, in);
    nir_def *spot = nir_channel(&b, v, 0), *zero = nir_imm_float(&b, 0.0f);
    nir_def *att = nir_bcsel(&b, nir_flt(&b, nir_channel(&b, v, 1), spot),
                             nir_fpow(&b, spot, nir_channel(&b, v, 2)), zero);
    nir_def *other = nir_fcsel(&b, nir_channel(&b, v, 3), nir_frcp(&b, spot), zero);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, out, nir_vec4(&b, att, other, att, other), 0xf);
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
    unsigned selects = 0;
    for (uint32_t k = 0; k < p.count; ++k)
        selects += p.instruction[k].opcode == SGX535_VERTEX_SELECT;
    CHECK(selects == 2u);
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    memset(components, 4, sizeof(components));
    CHECK(sgx535_vertex_nir_link(&p, components, &tc, 1, &code) == SGX535_VERTEX_OK);
    ralloc_free(b.shader);
}

/* Two nested loops with uniform bounds share one round count: one register,
 * zeroed once before the first loop, which both loop tops advance. */
static void vertex_loop_rounds(void)
{
    static struct sgx535_vertex_nir_program p;
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "nested");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *a = nir_local_variable_create(b.impl, glsl_float_type(), "a");
    nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
    nir_variable *j = nir_local_variable_create(b.impl, glsl_float_type(), "j");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    nir_def *v = nir_load_var(&b, in);
    nir_def *bound = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                      .dest_type = nir_type_float32);
    nir_store_var(&b, a, nir_channel(&b, v, 0), 1);
    nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge(&b, nir_load_var(&b, i), bound));
    nir_store_var(&b, j, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge(&b, nir_load_var(&b, j), bound));
    nir_store_var(&b, a, nir_fadd_imm(&b, nir_load_var(&b, a), 1.0), 1);
    nir_store_var(&b, j, nir_fadd_imm(&b, nir_load_var(&b, j), 1.0), 1);
    nir_pop_loop(&b, NULL);
    nir_store_var(&b, i, nir_fadd_imm(&b, nir_load_var(&b, i), 1.0), 1);
    nir_pop_loop(&b, NULL);
    nir_store_var(&b, pos,
                  nir_vec4(&b, nir_load_var(&b, a), nir_load_var(&b, a), nir_load_var(&b, a),
                           nir_load_var(&b, a)),
                  0xf);
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
    /* the 65,536.0 cap's register: written by one zeroing move and two tops */
    unsigned zeroed = 0, tops = 0, counter = 0;
    for (uint32_t k = 0; k + 1u < p.count; ++k) {
        const struct sgx535_vertex_instruction *x = &p.instruction[k];
        if (x->opcode == SGX535_VERTEX_TEST && x->condition == SGX535_VERTEX_GT &&
            x->source[1].kind == SGX535_VERTEX_CONSTANT &&
            p.constant[x->source[1].index].kind == SGX535_VERTEX_LOOP_CAP) {
            CHECK(!counter || counter == x->source[0].index + 1u);
            counter = x->source[0].index + 1u;
            tops++;
        }
    }
    for (uint32_t k = 0; k < p.count; ++k)
        zeroed += p.instruction[k].reg == counter && p.instruction[k].opcode == SGX535_VERTEX_MOV;
    CHECK(counter && tops == 2u && zeroed == 1u);
    ralloc_free(b.shader);
}

/* A constant-written array read at a uniform index, as st/mesa passes it
 * (the screen's indirect_temp_addr), becomes memory words: one LOAD4 that keeps
 * .skipinv, the index clamped to the array. A branch that reads such a word
 * keeps the selects. The same array as an if-else tree (st/mesa's form before
 * that cap) still compiles, as selects: nothing matches trees back to tables. */
static void vertex_constant_tree(void)
{
    static struct sgx535_vertex_nir_program p;
    const struct nir_shader_compiler_options options = {0};
    glsl_type_singleton_init_or_ref();
    for (unsigned form = 0; form < 3u; ++form) {
        const bool tree = form == 0u, branch = form == 2u;
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "const-tree");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_variable *out =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        nir_variable *arr =
            nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 20, 0), "arr");
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        out->data.location = VARYING_SLOT_VAR0;
        for (int k = 0; k < 20; ++k)
            nir_store_array_var_imm(&b, arr, k, nir_imm_float(&b, 0.5f * (float)k), 1);
        nir_def *index = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                          .dest_type = nir_type_int32);
        nir_def *v = nir_load_var(&b, in);
        nir_def *x = nir_load_array_var(&b, arr, index);
        if (branch) { /* a loop until a counter reaches the word */
            nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
            nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
            nir_push_loop(&b);
            nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n), x));
            nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
            nir_pop_loop(&b, NULL);
            x = nir_load_var(&b, n);
            nir_store_var(&b, out, nir_vec4(&b, x, x, x, x), 0xf);
        } else {
            nir_store_var(&b, out, nir_vec4(&b, x, x, x, x), 0xf);
        }
        nir_store_var(&b, pos, v, 0xf);
        if (tree) {
            NIR_PASS(_, b.shader, nir_lower_indirect_derefs_to_if_else_trees, nir_var_function_temp,
                     UINT32_MAX);
            NIR_PASS(_, b.shader, nir_lower_vars_to_ssa);
        }
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
        unsigned loads = 0;
        for (uint32_t k = 0; k < p.count; ++k)
            if (p.instruction[k].opcode == SGX535_VERTEX_LOAD4) {
                CHECK(!p.instruction[k].uniform);
                ++loads;
            }
        if (tree || branch) {
            CHECK(!p.memory_words && !loads);
        } else {
            CHECK(p.memory_words == 20u && loads == 1u);
            for (unsigned k = 0; k < 20u; ++k)
                CHECK(p.memory[k] == fui(0.5f * (float)k));
        }
        ralloc_free(b.shader);
    }
    glsl_type_singleton_decref();
}

/* More CB0 float dwords than SA holds: the most read stay SA registers (the
 * lower ones among the equally read), the others are fetched, one LOAD4 per
 * vec4, from the draw's copy, which then needs them all in its buffer. With
 * 100 dwords everything stays in SA, as before. A branch that reads a
 * fetched dword is refused. */
static bool vertex_has_word(const struct sgx535_vertex_nir_program *p, unsigned kind, uint32_t word)
{
    for (uint32_t k = 0; k < p->constant_count; ++k)
        if (p->constant[k].kind == kind && p->constant[k].value == word)
            return true;
    return false;
}
/* Whether the program reads dword WORD from the copy: the lane WORD & 3 of a LOAD4 whose index
 * is a limm of the memory words plus the dword of its vec4. */
static bool vertex_fetches(const struct sgx535_vertex_nir_program *p, uint32_t word)
{
    for (uint32_t k = 0; k < p->count; ++k) {
        const struct sgx535_vertex_instruction *lane = &p->instruction[k];
        if (lane->opcode == SGX535_VERTEX_LOAD_LANE && lane->condition == (word & 3u) &&
            lane->source[0].kind == SGX535_VERTEX_VALUE) {
            const struct sgx535_vertex_instruction *quad = &p->instruction[lane->source[0].index];
            if (quad->opcode == SGX535_VERTEX_LOAD4 &&
                quad->source[0].kind == SGX535_VERTEX_VALUE) {
                const struct sgx535_vertex_instruction *index =
                    &p->instruction[quad->source[0].index];
                if (index->opcode == SGX535_VERTEX_INDEX &&
                    index->target == p->memory_words + (word & ~3u))
                    return true;
            }
        }
    }
    return false;
}
/* The lanes read through such a limm: the dwords fetched (an indexed read's own LOAD4 has an
 * address that is not one). */
static unsigned vertex_fetched_lanes(const struct sgx535_vertex_nir_program *p)
{
    unsigned lanes = 0;
    for (uint32_t k = 0; k < p->count; ++k) {
        const struct sgx535_vertex_instruction *x = &p->instruction[k];
        if (x->opcode == SGX535_VERTEX_LOAD_LANE) {
            const struct sgx535_vertex_instruction *quad = &p->instruction[x->source[0].index];
            lanes += quad->source[0].kind == SGX535_VERTEX_VALUE &&
                     p->instruction[quad->source[0].index].opcode == SGX535_VERTEX_INDEX;
        }
    }
    return lanes;
}
static const nir_shader_compiler_options vertex_options = {0};
/* The float dwords below FLOATS summed, but 100, an integer (read once as one). */
static nir_shader *spill_shader(unsigned floats, bool plain, bool array, bool branch)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "spill");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    nir_def *sum = nir_channel(&b, nir_load_var(&b, in), 0);
    for (unsigned w = 0; w < floats; ++w)
        if (plain || w != 100u)
            sum = nir_fadd(&b, sum,
                           nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = w, .range = 1,
                                            .dest_type = nir_type_float32));
    if (!plain) {
        /* dwords 40 to 43 are read twice: as vec1 above, and as a vec4 */
        nir_def *quad = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0), .base = 40, .range = 4,
                                         .dest_type = nir_type_float32);
        for (unsigned c = 0; c < 4u; ++c)
            sum = nir_fadd(&b, sum, nir_channel(&b, nir_channel(&b, quad, c), 0));
        /* dword 100 is an integer: an SA register (the draw converts it), never fetched */
        nir_def *integer = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 100, .range = 1,
                                            .dest_type = nir_type_int32);
        sum = nir_fadd(&b, sum, nir_i2f32(&b, integer));
        if (array) { /* a read-only array of 20 floats, read at that integer: memory words */
            nir_variable *table = nir_local_variable_create(
                b.impl, glsl_array_type(glsl_float_type(), 20, 0), "table");
            for (int k = 0; k < 20; ++k)
                nir_store_array_var_imm(&b, table, k, nir_imm_float(&b, 0.5f * (float)k), 1);
            sum = nir_fadd(&b, sum, nir_load_array_var(&b, table, integer));
        }
    }
    if (branch) { /* a loop until a counter reaches the last float dword */
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n),
                                 nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 158,
                                                  .range = 1, .dest_type = nir_type_float32)));
        nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
        nir_pop_loop(&b, NULL);
        sum = nir_fadd(&b, sum, nir_load_var(&b, n));
    }
    nir_store_var(&b, pos, nir_vec4(&b, sum, sum, sum, sum), 0xf);
    return b.shader;
}
/* Each float dword is an SA register or one lane of a fetch, which indexes the copy at the
 * memory words plus its vec4's first dword and takes its own lane; the buffer needed ends at
 * the highest fetched dword. */
static void vertex_spill_account(const struct sgx535_vertex_nir_program *p, unsigned floats,
                                 bool plain)
{
    uint32_t highest = 0, fetched = 0;
    for (uint32_t w = 0; w < floats; ++w) {
        if (!plain && w == 100u)
            continue;
        const bool register_ = vertex_has_word(p, SGX535_VERTEX_WORD, w);
        CHECK(vertex_fetches(p, w) == !register_);
        if (!register_) {
            highest = w + 1u;
            fetched++;
        }
    }
    CHECK(p->cb0_words == highest && vertex_fetched_lanes(p) == fetched);
}
static void vertex_constant_spill(void)
{
    static struct sgx535_vertex_nir_program p;
    static uint32_t cb0[159], sa[SGX535_VERTEX_CONSTANTS];
    glsl_type_singleton_init_or_ref();
    /* 100 floats; 159 floats; 159 floats and a read-only array (20 memory words); 159 floats
     * and a branch that reads the last */
    for (unsigned form = 0; form < 4u; ++form) {
        const unsigned floats = form ? 159u : 100u;
        const bool array = form == 2u, branch = form == 3u;
        nir_shader *shader = spill_shader(floats, false, array, branch);
        if (branch) {
            /* the condition's dword ranks first: a register, never fetched */
            CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p) == SGX535_VERTEX_OK);
            CHECK(vertex_has_word(&p, SGX535_VERTEX_WORD, 158) && !vertex_fetches(&p, 158));
            vertex_spill_account(&p, floats, false);
            ralloc_free(shader);
            continue;
        }
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p) == SGX535_VERTEX_OK);
        CHECK(p.constant_count <= SGX535_VERTEX_CONSTANTS && p.memory_words == (array ? 20u : 0u));
        CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, 100));
        for (uint32_t w = 0; w < 4u; ++w)
            CHECK(vertex_has_word(&p, SGX535_VERTEX_WORD, 40 + w) &&
                  vertex_has_word(&p, SGX535_VERTEX_WORD, w));
        unsigned loads = 0, groups = 0;
        bool group[40] = {false};
        for (uint32_t k = 0; k < p.count; ++k) {
            loads += p.instruction[k].opcode == SGX535_VERTEX_LOAD4;
            if (p.instruction[k].opcode == SGX535_VERTEX_LOAD4)
                CHECK(!p.instruction[k].uniform);
        }
        for (uint32_t w = 0; w < floats; ++w)
            if (w != 100u && !vertex_has_word(&p, SGX535_VERTEX_WORD, w)) {
                groups += !group[w / 4u];
                group[w / 4u] = true;
            }
        vertex_spill_account(&p, floats, false);
        CHECK(loads == groups + (array ? 1u : 0u));
        if (floats == 100u) {
            CHECK(!loads && !p.cb0_words && p.constant_count < SGX535_VERTEX_CONSTANTS);
        } else {
            /* the SA registers a table of 7 others leaves (9 with an array's literals): the
             * highest dwords go */
            CHECK(p.constant_count == SGX535_VERTEX_CONSTANTS && p.cb0_words == 159u);
            CHECK(!vertex_has_word(&p, SGX535_VERTEX_WORD, 158) && p.cb0_words == 159u);
            CHECK(vertex_has_word(&p, SGX535_VERTEX_WORD, 60) &&
                  !vertex_has_word(&p, SGX535_VERTEX_WORD, 130));
            CHECK(!array ? loads == 10u : loads > 10u);
            /* the draw: the fetched dwords must lie in the bound buffer, as the SA ones */
            const char *refusal = NULL;
            struct poulsback_vertex_shader *vs =
                poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
            uint32_t mask_slot = 0;
            struct poulsback_local_area local = {1, 2, 3};
            CHECK(vs && !refusal);
            memset(cb0, 0, sizeof(cb0));
            CHECK(poulsback_vertex_shader_constants(vs, cb0, 159u * 4u, VERTEX_ROUNDS, sa,
                                                    &mask_slot) == p.constant_count &&
                  mask_slot);
            CHECK(!poulsback_vertex_shader_constants(vs, cb0, 158u * 4u, VERTEX_ROUNDS, sa,
                                                     &mask_slot));
            /* no area for a program without local accesses: the draw is as it was */
            CHECK(poulsback_vertex_shader_local_area(vs, &local) && !local.slot && !local.stride &&
                  !local.bytes);
            poulsback_vertex_shader_destroy(vs);
        }
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* The strides a local area takes (a multiple of four up to 1020) with the bytes of 128 instances,
 * the last one's farthest access and 16 bytes of slack, and the strides the encoder refuses. */
static const struct {
    uint32_t stride, bytes;
} local_valid[] = {
    {4, 524 + 16},     {8, 1016 + 4 * (2 + 3) + 16},         {44, 127 * 44 + 4 * (16 + 3) + 16},
    {176, 22620 + 16}, {180, 127 * 180 + 4 * (64 + 3) + 16}, {1020, 130576 + 16}};
static const uint32_t local_refused[] = {0, 1, 2, 3, 6, 1018, 1021, 1024, 1028, UINT32_MAX};

/* The scratch area a program's SGX535_VERTEX_LOCAL constant asks for: one area to a program,
 * and not at sa0 (the memory base's). */
/* The area of VS after its IR was edited: its facts found again, as poulsback_vertex_shader_create
 * finds a made shader's once (the draw reads only those). */
static bool local_area_of(struct poulsback_vertex_shader *vs, struct poulsback_local_area *local)
{
    vs->ir_facts = facts_of(&vs->ir);
    return poulsback_vertex_shader_local_area(vs, local);
}
static void vertex_local_area(void)
{
    static struct poulsback_vertex_shader vs;
    struct poulsback_local_area local = {1, 2, 3};
    /* sa0, a literal, the area, a literal */
    vs.ir.constant_count = 4;
    vs.ir.constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 7};
    vs.ir.constant[1] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 8};
    vs.ir.constant[3] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 9};
    CHECK(local_area_of(&vs, &local) && !local.slot && !local.stride && !local.bytes);
    for (unsigned k = 0; k < sizeof(local_valid) / sizeof(*local_valid); ++k) {
        CHECK(sgx535_use_local_area_bytes(SGX_USE_SGX535, local_valid[k].stride) ==
              local_valid[k].bytes);
        local = (struct poulsback_local_area){1, 2, 3};
        vs.ir.constant[2] =
            (struct sgx535_vertex_constant){SGX535_VERTEX_LOCAL, local_valid[k].stride};
        CHECK(local_area_of(&vs, &local) && local.slot == 2 &&
              local.stride == local_valid[k].stride && local.bytes == local_valid[k].bytes);
        /* a second area, or the reserved word, is no area */
        vs.ir.constant_count = 5;
        vs.ir.constant[4] = vs.ir.constant[2];
        CHECK(!local_area_of(&vs, &local));
        vs.ir.constant[4].value = 8;
        CHECK(!local_area_of(&vs, &local));
        vs.ir.constant_count = 4;
        local = (struct poulsback_local_area){1, 2, 3};
        vs.ir.constant[0] = vs.ir.constant[2];
        CHECK(!local_area_of(&vs, &local));
        vs.ir.constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 7};
    }
    for (unsigned k = 0; k < sizeof(local_refused) / sizeof(*local_refused); ++k) {
        CHECK(!sgx535_use_local_area_bytes(SGX_USE_SGX535, local_refused[k]));
        vs.ir.constant[2] = (struct sgx535_vertex_constant){SGX535_VERTEX_LOCAL, local_refused[k]};
        CHECK(!local_area_of(&vs, &local));
    }
}
/* The entry a constant table adds to a program's area (both stages' tables): the vertex stage's
 * strides and their bytes, the slot kept, a second area or the reserved word refused with the
 * area as it was, and every stride the encoder refuses. */
static void local_area_add(void)
{
    struct poulsback_local_area local;
    for (unsigned k = 0; k < sizeof(local_valid) / sizeof(*local_valid); ++k) {
        local = (struct poulsback_local_area){0};
        CHECK(poulsback_local_area_add(&local, SGX_USE_SGX535, 2, local_valid[k].stride) &&
              local.slot == 2 && local.stride == local_valid[k].stride &&
              local.bytes == local_valid[k].bytes);
        CHECK(!poulsback_local_area_add(&local, SGX_USE_SGX535, 3, local_valid[k].stride) &&
              local.slot == 2 && local.stride == local_valid[k].stride &&
              local.bytes == local_valid[k].bytes);
        local = (struct poulsback_local_area){0};
        CHECK(!poulsback_local_area_add(&local, SGX_USE_SGX535, 0, local_valid[k].stride) &&
              !local.slot && !local.stride && !local.bytes);
    }
    for (unsigned k = 0; k < sizeof(local_refused) / sizeof(*local_refused); ++k) {
        local = (struct poulsback_local_area){0};
        CHECK(!poulsback_local_area_add(&local, SGX_USE_SGX535, 2, local_refused[k]) &&
              !local.slot && !local.stride && !local.bytes);
    }
}
/* Where the SA table fills: K float dwords and nothing else leave 5 of the 128 constants to
 * others (sa0 among them), so 123 dwords fit and each one more is fetched, the first with the
 * copy's mask, which takes a register itself: at 127 and 128 dwords 5 and 6 are fetched. */
static void vertex_constant_boundary(void)
{
    static struct sgx535_vertex_nir_program p;
    glsl_type_singleton_init_or_ref();
    for (unsigned floats = 118; floats <= 130u; ++floats) {
        nir_shader *shader = spill_shader(floats, true, false, false);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p) == SGX535_VERTEX_OK);
        if (floats <= 123u) {
            CHECK(p.constant_count == floats + 5u && !p.cb0_words && !vertex_fetched_lanes(&p));
        } else {
            CHECK(p.constant_count == SGX535_VERTEX_CONSTANTS && p.cb0_words == floats);
            CHECK(vertex_fetched_lanes(&p) == floats - 122u);
        }
        vertex_spill_account(&p, floats, true);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* An indexed uniform as the screen's indirect_const_addr passes it (a byte-offset load of
 * UBO 0 bounded by RANGE_BASE and RANGE): one LOAD4 from the draw's copy, which keeps .skipinv.
 * A branch that reads it gets selects among direct reads of the array's words instead, the
 * form st/mesa's if-else trees had: SA registers a branch condition may read. An integer
 * (or Boolean) word cannot come from the copy (it holds raw bits, SA registers convert at the
 * upload), so an indexed integer is always selects, over the elements its offset reaches: a
 * member of a struct array, whose other members' words stay what they are. */
static nir_def *uniform_index_load(nir_builder *b, nir_def *offset, unsigned bytes,
                                   unsigned range_base, unsigned range)
{
    return nir_load_ubo(b, bytes / 4u, 32, nir_imm_int(b, 0), offset, .access = ACCESS_CAN_REORDER,
                        .align_mul = 4, .align_offset = 0, .range_base = range_base,
                        .range = range);
}
static nir_shader *uniform_index_shader(unsigned form, unsigned elements)
{
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "uniform-index");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    pos->data.location = VARYING_SLOT_POS;
    /* forms 0, 1 and 4: float stops[18] at dword 1, the index the integer in dword 0 (form 4: and
     * float table[ELEMENTS] at dword 100, read at that index too); forms 2 and 3: struct { float
     * a; vec3 b; int c; } s[3] at dword 0 (20 bytes each), the index the integer in dword 15;
     * form 7: form 2 without the variable, so of a layout nobody knows */
    const bool structs = form == 2u || form == 3u || form == 7u, nested = form == 5u || form == 6u;
    nir_def *index = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0),
                                      .base = nested    ? 28
                                              : structs ? 15
                                                        : 0,
                                      .range = 1, .dest_type = nir_type_int32);
    nir_def *x;
    if (nested) {
        /* forms 5 and 6: struct T { int a; vec2 b[2]; } (5 dwords) and struct S { float a; vec3 b;
         * T c[2]; } (14), uniform S s[2] at dword 0 (28 dwords, 112 bytes), indexes i and j the
         * integers in dwords 28 and 29, read s[i].c[j].a: byte 4 * (14 i + 4 + 5 j), two indexes
         * (the stride is none of them). Form 6 declares no variable: the layout is unknown. */
        const glsl_struct_field inner[] = {
            {.type = glsl_int_type(), .name = "a"},
            {.type = glsl_array_type(glsl_vec2_type(), 2, 0), .name = "b"}};
        const glsl_type *t = glsl_struct_type(inner, 2, "T", false);
        const glsl_struct_field outer[] = {{.type = glsl_float_type(), .name = "a"},
                                           {.type = glsl_vec_type(3), .name = "b"},
                                           {.type = glsl_array_type(t, 2, 0), .name = "c"}};
        const glsl_type *s = glsl_struct_type(outer, 3, "S", false);
        if (form == 5u) {
            nir_variable *var =
                nir_variable_create(b.shader, nir_var_uniform, glsl_array_type(s, 2, 0), "s");
            var->data.driver_location = 0;
        }
        nir_def *j = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 29, .range = 1,
                                      .dest_type = nir_type_int32);
        nir_def *at =
            nir_iadd(&b, nir_iadd_imm(&b, nir_imul_imm(&b, index, 14), 4), nir_imul_imm(&b, j, 5));
        x = nir_i2f32(&b, uniform_index_load(&b, nir_imul_imm(&b, at, 4), 4, 0, 112));
    } else if (structs) {
        if (form != 7u) {
            const glsl_struct_field fields[] = {{.type = glsl_float_type(), .name = "a"},
                                                {.type = glsl_vec_type(3), .name = "b"},
                                                {.type = glsl_int_type(), .name = "c"}};
            nir_variable_create(b.shader, nir_var_uniform,
                                glsl_array_type(glsl_struct_type(fields, 3, "S", false), 3, 0), "s")
                ->data.driver_location = 0;
        }
        x = nir_i2f32(&b, uniform_index_load(&b, nir_iadd_imm(&b, nir_imul_imm(&b, index, 20), 16),
                                             4, 0, 60));
        if (form != 3u) { /* beside the float member at the same index, and a direct read of b */
            x = nir_fadd(&b, x, uniform_index_load(&b, nir_imul_imm(&b, index, 20), 4, 0, 60));
            nir_def *pair = uniform_index_load(&b, nir_imm_int(&b, 4), 8, 0, 60);
            x = nir_fadd(&b, x, nir_channel(&b, pair, 1));
        }
    } else {
        x = uniform_index_load(&b, nir_iadd_imm(&b, nir_imul_imm(&b, index, 4), 4), 4, 4, 72);
    }
    if (form == 1u || form == 3u || form == 4u) { /* a loop until a counter reaches the word */
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n), x));
        nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
        nir_pop_loop(&b, NULL);
        x = nir_load_var(&b, n);
    }
    if (form == 4u) {
        nir_def *offset = nir_iadd_imm(&b, nir_imul_imm(&b, index, 4), 400);
        x = nir_fadd(&b, x, uniform_index_load(&b, offset, 4, 400, 4u * elements));
    }
    nir_store_var(&b, pos, nir_vec4(&b, x, x, x, x), 0xf);
    return b.shader;
}
static unsigned quad_loads(const struct sgx535_vertex_nir_program *p)
{
    unsigned loads = 0;
    for (uint32_t k = 0; k < p->count; ++k)
        loads += p->instruction[k].opcode == SGX535_VERTEX_LOAD4;
    return loads;
}
static void vertex_uniform_index(void)
{
    static struct sgx535_vertex_nir_program p, shorter;
    glsl_type_singleton_init_or_ref();
    for (unsigned form = 0; form < 8u; ++form) {
        /* form 4: the other array has 192 elements (selects, which the program has no room
         * for: refused; the shorter program, whose conditions do not read it, loads it) or 193 (a
         * load in both) */
        for (unsigned elements = 192; elements <= (form == 4u ? 193u : 192u); ++elements) {
            nir_shader *shader = uniform_index_shader(form, elements);
            const enum sgx535_vertex_status status =
                sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p);
            unsigned loads = 0;
            if (form == 4u) {
                CHECK(p.all_selects);
                CHECK(sgx535_nir_vertex_ir_shorter(shader, &p, false, SGX535_VERTEX_STEP_ORDINARY,
                                                   &shorter) == SGX535_VERTEX_OK &&
                      quad_loads(&shorter) == 1u);
            }
            if (form == 4u && elements == 192u) {
                CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal);
                ralloc_free(shader);
                continue;
            }
            if (form == 6u || form == 7u) { /* the selects could make a float an integer */
                CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal &&
                      !strcmp(p.refusal, "indirect integer uniform"));
                ralloc_free(shader);
                continue;
            }
            CHECK(status == SGX535_VERTEX_OK);
            for (uint32_t k = 0; k < p.count; ++k)
                if (p.instruction[k].opcode == SGX535_VERTEX_LOAD4) {
                    CHECK(!p.instruction[k].uniform);
                    ++loads;
                }
            CHECK(!p.cb0_words && !p.memory_words);
            if (form == 0u) {
                CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, 0) && loads == 1u);
                CHECK(!vertex_has_word(&p, SGX535_VERTEX_WORD, 1));
            } else if (form == 5u) {
                /* c[j].a of both elements: dwords 4, 9, 18 and 23 convert; no other dword of the
                 * variable (the float members beside them) becomes an integer or is selected */
                CHECK(loads == 0u && vertex_has_word(&p, SGX535_VERTEX_INTEGER, 28) &&
                      vertex_has_word(&p, SGX535_VERTEX_INTEGER, 29));
                for (uint32_t w = 0; w < 28u; ++w) {
                    const bool member = w == 4u || w == 9u || w == 18u || w == 23u;
                    CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, w) == member);
                    CHECK(!vertex_has_word(&p, SGX535_VERTEX_WORD, w) || !member);
                }
            } else if (form == 1u || form == 4u) {
                CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, 0) && loads == (form == 4u));
                for (uint32_t w = 1; w <= 18u; ++w)
                    CHECK(vertex_has_word(&p, SGX535_VERTEX_WORD, w));
                CHECK(!vertex_has_word(&p, SGX535_VERTEX_WORD, 19));
            } else {
                /* the integer member c is dwords 4, 9 and 14, all SA registers that convert; the
                 * float member a (form 2) one load; b's dwords 2 (read directly) and the others
                 * are floats, never integers */
                CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, 15));
                for (uint32_t w = 4; w <= 14u; w += 5u)
                    CHECK(vertex_has_word(&p, SGX535_VERTEX_INTEGER, w));
                CHECK(!vertex_has_word(&p, SGX535_VERTEX_INTEGER, 2) &&
                      (form == 3u || vertex_has_word(&p, SGX535_VERTEX_WORD, 2)));
                for (uint32_t w = 0; w < 15u; ++w)
                    if (w % 5u != 4u)
                        CHECK(!vertex_has_word(&p, SGX535_VERTEX_INTEGER, w));
                CHECK(loads == (form == 2u));
            }
            ralloc_free(shader);
        }
    }
    glsl_type_singleton_decref();
}

/* The last program reads from the draw's copy what the others need SA registers for: an indexed
 * integer, converted behind its fetch, whatever the layout (forms 6 and 7 of uniform_index_shader),
 * and the literals past SA, beside those a loop's count is known by. */
static void vertex_last_constants(void)
{
    static struct sgx535_vertex_nir_program p;
    const float step = 3.0f, limit = 20.5f;
    uint32_t bits[2];
    glsl_type_singleton_init_or_ref();
    for (unsigned form = 6u; form < 8u; form++) {
        nir_shader *shader = uniform_index_shader(form, 0);
        unsigned converted = 0;
        CHECK(sgx535_nir_vertex_ir_last(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_NONE, &p) ==
              SGX535_VERTEX_OK);
        ralloc_free(shader);
        for (uint32_t k = 0; k < p.count; k++)
            if (p.instruction[k].opcode == SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_S32, 0u)) {
                CHECK(p.instruction[k - 1u].opcode == SGX535_VERTEX_LOAD_LANE &&
                      p.instruction[k].source[0].index == k - 1u);
                converted++;
            }
        CHECK(converted == 1u && quad_loads(&p) == (form == 7u ? 2u : 1u));
        for (uint32_t w = 0; w < 28u; w++)
            CHECK(!vertex_has_word(&p, SGX535_VERTEX_INTEGER, w) ||
                  w == (form == 7u ? 15u : UINT32_MAX));
    }
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "many-literals");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos"),
                 *n = nir_local_variable_create(b.impl, glsl_float_type(), "n"),
                 *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
    pos->data.location = VARYING_SLOT_POS;
    nir_def *x = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1);
    for (unsigned k = 0; k < 130u; k++)
        x = nir_fadd_imm(&b, nir_fmul(&b, x, x), k + 3.0);
    nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
    nir_store_var(&b, sum, x, 1);
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge_imm(&b, nir_load_var(&b, n), limit));
    nir_store_var(&b, sum, nir_fmul(&b, nir_load_var(&b, sum), x), 1);
    nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), step), 1);
    nir_pop_loop(&b, NULL);
    x = nir_load_var(&b, sum);
    nir_store_var(&b, pos, nir_vec4(&b, x, x, x, x), 0xf);
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_UNSUPPORTED &&
          !strcmp(p.refusal, "constant registers"));
    CHECK(sgx535_nir_vertex_ir_last(SGX_USE_SGX535, b.shader, SGX535_VERTEX_SCRATCH_NONE, &p) ==
          SGX535_VERTEX_OK);
    ralloc_free(b.shader);
    CHECK(p.constant_count == SGX535_VERTEX_CONSTANTS && p.memory_words > 2u &&
          p.memory_words < 20u && quad_loads(&p) == (p.memory_words + 3u) / 4u);
    for (uint32_t k = 0; k < p.memory_words; k++)
        CHECK(!vertex_has_word(&p, SGX535_VERTEX_LITERAL, p.memory[k]));
    memcpy(&bits[0], &step, sizeof(step));
    memcpy(&bits[1], &limit, sizeof(limit));
    CHECK(vertex_has_word(&p, SGX535_VERTEX_LITERAL, bits[0]) &&
          vertex_has_word(&p, SGX535_VERTEX_LITERAL, bits[1]));
    CHECK(p.trips.count == 1u && p.trips.loop[0].step == step && p.trips.loop[0].limit == limit);
    glsl_type_singleton_decref();
}

/* An integer division reads like C's for operands below 2^24 in magnitude (at 2^24 the
 * remainder's product q * |y| can round to the dividend, and x = 2^24, y = 97 is one
 * short), for a reciprocal that is off by up to 8 units in its last place either way (the
 * hardware's is not IEEE's; division_ulps): ivec4 = ivec4 / ivec4 from the uniforms (lane
 * k is dword k over dword 4 + k), and over constant divisors. lower_fdiv's own form,
 * ftrunc(x * rcp(y)), must miss some of the pairs (the table finds the mutation). */
static const int division_ulps[] = {0, 1, -1, 2, -2, 4, -4, 8, -8};
static float reciprocal_off(float a, int ulps)
{
    float r = 1.0f / a;
    uint32_t bits;
    memcpy(&bits, &r, sizeof(bits));
    bits += (uint32_t)ulps; /* toward zero for ulps < 0, away for ulps > 0; r is finite, nonzero */
    memcpy(&r, &bits, sizeof(bits));
    return r;
}
/* A vertex program run on one instance in floats: WORD and INTEGER constants read UNIFORM, PA N reads
 * ATTRIBUTE, RCP is off by ULPS; local accesses use MEMORY (the draw's area for every instance,
 * MEMORY_DWORDS of it, NaN where nothing was written: reading that fails) as the hardware
 * addresses it, stride times INSTANCE plus the byte offset, within the stride. */
struct vertex_run {
    float uniform[16], attribute[16];
    int ulps;
    float *memory;
    uint32_t memory_dwords, instance;
    /* WILD: the indices may be any F32, the area (MEMORY_DWORDS of it, with the dword past an
     * access) is the bound, and only a run with a NaN (NAN) may leave its stride; *INVALID counts
     * the indices the pack could not take */
    bool wild, nan;
    unsigned *invalid;
    const uint32_t
        *sa;    /* the draw's constant block, for its SGX535_VERTEX_TC_BIAS and NARROW words */
    bool flush; /* a denormal MAD result becomes a zero of its sign */
    bool fused; /* a MAD rounds once (fmaf), not the product before the sum */
    const float *size; /* the texture's, for its SGX535_FS_CONSTANT_TEXSIZE words */
    float *lod;        /* the LOD of the last read, whose texel is zero */
};
static float run_source(const struct sgx535_vertex_nir_program *p, const struct vertex_run *r,
                        const float *value, const float *reg, uint32_t k,
                        const struct sgx535_vertex_source *s)
{
    float v = 0.0f;
    uint32_t bits;
    if (s->kind == SGX535_VERTEX_VALUE) {
        CHECK(s->index < k);
        v = value[s->index];
    } else if (s->kind == SGX535_VERTEX_ATTRIBUTE) {
        CHECK(s->index < 16u);
        v = r->attribute[s->index];
    } else if (s->kind == SGX535_VERTEX_REGISTER) {
        CHECK(s->index < SGX535_VERTEX_REGISTERS);
        v = reg[s->index];
    } else {
        const struct sgx535_vertex_constant *c = &p->constant[s->index];
        CHECK(s->kind == SGX535_VERTEX_CONSTANT && s->index < p->constant_count);
        if (c->kind == SGX535_VERTEX_LITERAL) {
            bits = c->value;
            memcpy(&v, &bits, sizeof(bits));
        } else if (c->kind == SGX535_VERTEX_INTEGER || c->kind == SGX535_VERTEX_WORD) {
            CHECK(c->value < 16u);
            v = r->uniform[c->value];
        } else if (c->kind == SGX535_VERTEX_LOOP_CAP) {
            v = 1e9f;
        } else if (c->kind == SGX535_VERTEX_STATE && r->size) {
            CHECK(c->value >> 16 == SGX535_FS_CONSTANT_TEXSIZE && (c->value & 3u) < 3u);
            v = r->size[c->value & 3u];
        } else if ((c->kind == SGX535_VERTEX_TC_BIAS || c->kind == SGX535_VERTEX_TC_SCALE ||
                    c->kind == SGX535_VERTEX_NARROW) &&
                   r->sa) {
            memcpy(&v, &r->sa[s->index], sizeof(v));
        } else
            CHECK(c->kind == SGX535_VERTEX_RESERVED || c->kind == SGX535_VERTEX_LOCAL);
    }
    v = s->absolute ? (v < 0.0f ? -v : v) : v;
    return s->negate ? -v : v;
}
/* The dword a local access names, within its stride and the memory. */
static float *run_local(const struct vertex_run *r, uint32_t stride, uint32_t index, uint32_t word)
{
    const uint32_t byte = index * 4u + (word & 0xffffu), dword = (r->instance * stride + byte) / 4u;
    CHECK(stride && word >> 16 == stride);
    if (r->wild)
        CHECK(dword + 1u < r->memory_dwords && (r->nan || byte < stride));
    else
        CHECK(byte < stride && dword < r->memory_dwords);
    return &r->memory[dword];
}
static void vertex_run(const struct sgx535_vertex_nir_program *p, const struct vertex_run *r,
                       float position[4], float varying[SGX535_VERTEX_NIR_OUTPUTS][4])
{
    static float value[SGX535_VERTEX_MAX_INSTRUCTIONS], reg[SGX535_VERTEX_REGISTERS];
    uint32_t stride = 0, steps = 0;
    bool p0 = false;
    CHECK(p->has_position);
    memset(reg, 0, sizeof(reg));
    for (uint32_t pc = 0; pc < p->count;) {
        const struct sgx535_vertex_instruction *x = &p->instruction[pc++];
        const uint32_t at = pc - 1u;
        float v[3] = {0.0f, 0.0f, 0.0f}, result = 0.0f;
        const unsigned inputs =
            x->opcode == SGX535_VERTEX_MAD || x->opcode == SGX535_VERTEX_SELECT ||
                    x->opcode == SGX535_VERTEX_LOCAL_STORE
                ? 3u
            : x->opcode == SGX535_VERTEX_MOV || x->opcode == SGX535_VERTEX_RCP ||
                    x->opcode == SGX535_VERTEX_RSQ || x->opcode == SGX535_VERTEX_LOG ||
                    x->opcode == SGX535_VERTEX_EXP || x->opcode == SGX535_VERTEX_LOCAL_AREA ||
                    x->opcode == SGX535_VERTEX_CHANNEL
                ? 1u
            : x->opcode == SGX535_VERTEX_BR ? 0u
                                            : 2u;
        CHECK(x->output < 0 && ++steps < 200000u);
        for (unsigned j = 0; j < inputs; ++j)
            v[j] = run_source(p, r, value, reg, at, &x->source[j]);
        switch (x->opcode) {
        case SGX535_VERTEX_MOV:
            result = v[0];
            break;
        case SGX535_VERTEX_MAD: {
            volatile float product = v[0] * v[1]; /* rounded before the sum */
            result = r->fused ? fmaf(v[0], v[1], v[2]) : product + v[2];
            if (r->flush && fpclassify(result) == FP_SUBNORMAL)
                result = copysignf(0.0f, result);
            break;
        }
        case SGX535_VERTEX_MIN: /* the operand that is no NaN, but for wild_cases */
            result = v[1] < v[0] || (isnan(v[0]) && !r->wild) ? v[1] : v[0];
            break;
        case SGX535_VERTEX_MAX:
            result = v[1] > v[0] || (isnan(v[0]) && !r->wild) ? v[1] : v[0];
            break;
        case SGX535_VERTEX_RCP:
            result = reciprocal_off(v[0], r->ulps);
            break;
        case SGX535_VERTEX_RSQ:
            result = 1.0f / sqrtf(v[0]);
            break;
        case SGX535_VERTEX_LOG:
            result = log2f(v[0]);
            break;
        case SGX535_VERTEX_EXP:
            result = exp2f(v[0]);
            break;
        case SGX535_VERTEX_FRC:
            result = v[0] - floorf(v[1]);
            break;
        case SGX535_VERTEX_SELECT:
            result = v[0] != 0.0f ? v[1] : v[2];
            break;
        case SGX535_VERTEX_TEST: {
            const float d = v[0] - v[1];
            p0 = (const bool[]){
                d > 0.0f, d >= 0.0f, d == 0.0f, d < 0.0f, d <= 0.0f, d != 0.0f}[x->condition];
            continue;
        }
        case SGX535_VERTEX_BR:
            if (x->condition == SGX535_VERTEX_ALWAYS || (x->condition == SGX535_VERTEX_IF_P0) == p0)
                pc = x->target;
            continue;
        case SGX535_VERTEX_LOCAL_AREA:
            stride = x->target;
            continue;
        case SGX535_VERTEX_LOCAL_INDEX: {
            /* the dword index of the F32 under the SA mask: pck, and */
            const uint32_t mask = p->constant[x->source[1].index].value;
            if (r->wild) {
                /* Unverified (the pack's result for a NaN or a value past 16 bits is not known): all
                 * ones, as the encoder test's model assumes; a fraction is rounded to nearest,
                 * the pack's mode */
                const float nearest = floorf(v[0] + 0.5f);
                const bool valid = v[0] >= 0.0f && nearest <= 65535.0f;
                if (!valid && r->invalid)
                    ++*r->invalid;
                result = (float)((valid ? (uint32_t)nearest : 65535u) & mask);
                break;
            }
            CHECK(v[0] >= 0.0f && v[0] < 65536.0f);
            result = (float)((uint32_t)v[0] & mask);
            break;
        }
        case SGX535_VERTEX_LOCAL_LOAD:
        case SGX535_VERTEX_LOCAL_STORE: {
            float *dword =
                run_local(r, stride, (uint32_t)v[0], p->constant[x->source[1].index].value);
            if (x->opcode == SGX535_VERTEX_LOCAL_STORE) {
                *dword = v[2];
                continue;
            }
            CHECK(dword[0] == dword[0]); /* not NaN: written before it is read */
            result = *dword;
            break;
        }
        case SGX535_VERTEX_SAMPLE:
        case SGX535_VERTEX_SAMPLE_CUBE:
            CHECK(r->lod);
            if (r->lod)
                *r->lod = run_source(p, r, value, reg, at,
                                     &x->source[x->opcode == SGX535_VERTEX_SAMPLE ? 2 : 3]);
            break;
        case SGX535_VERTEX_CHANNEL:
            break;
        default:
            CHECK(!"an opcode the run does not know");
        }
        if (x->reg)
            reg[x->reg - 1u] = result;
        else
            value[at] = result;
    }
    for (unsigned c = 0; c < 4u; ++c) {
        position[c] = run_source(p, r, value, reg, p->count, &p->position[c]);
        for (unsigned k = 0; varying && k < p->output_count; ++k)
            varying[k][c] = p->output[k].written >> c & 1u
                                ? run_source(p, r, value, reg, p->count, &p->output[k].source[c])
                                : 0.0f;
    }
}
/* Value-producing compares of two attributes are exact where their difference is a denormal or
 * flushed (adjacent normals near 2^-126: 2^-149 apart) and where the scaled operands overflow,
 * either operand first: lt, ge, eq and ne are 1.0 or 0.0 as IEEE compares, with or without
 * flushed MAD results and whether a MAD rounds its product first or fuses (equal operands of 4
 * or more and -8 < -16 fail a fused MAD that adds to the overflowed product). A constant operand
 * of 2^-102 or more keeps the plain difference (four instructions fewer per compare), and the
 * link must not fold a scaled product back into the difference. */
static unsigned vertex_compare_program(struct sgx535_vertex_nir_program *p, bool constant,
                                       unsigned *linked)
{
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "adjacent");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    out->data.location = VARYING_SLOT_VAR0;
    nir_def *v = nir_load_var(&b, in);
    nir_def *x = nir_channel(&b, v, 0);
    nir_def *y = constant ? nir_imm_float(&b, 0.5f) : nir_channel(&b, v, 1);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, out,
                  nir_vec4(&b, nir_b2f32(&b, nir_flt(&b, x, y)), nir_b2f32(&b, nir_fge(&b, x, y)),
                           nir_b2f32(&b, nir_feq(&b, x, y)), nir_b2f32(&b, nir_fneu(&b, x, y))),
                  0xf);
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, p) == SGX535_VERTEX_OK);
    ralloc_free(b.shader);
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    memset(components, 4, sizeof(components));
    CHECK(sgx535_vertex_nir_link(p, components, &tc, 1, &code) == SGX535_VERTEX_OK);
    *linked = code.instruction_count;
    return p->count;
}
static void vertex_adjacent_compares(void)
{
    static struct sgx535_vertex_nir_program p;
    static float varying[SGX535_VERTEX_NIR_OUTPUTS][4];
    static const uint32_t pair[][2] = {
        {0x00800000u, 0x00800001u}, /* adjacent at the smallest normal */
        {0x00800001u, 0x00800001u}, /* equal */
        {0x80800001u, 0x80800000u}, /* adjacent negatives */
        {0x00ffffffu, 0x01000000u}, /* across an exponent */
        {0x0c800000u, 0x0c800001u}, /* adjacent at 2^-102 */
        {0x00800000u, 0x00000000u}, /* the smallest normal against zero */
        {0x80800000u, 0x00800000u}, /* opposite signs */
        {0x3f800000u, 0x3f800001u}, /* adjacent at 1 */
        {0x7e800000u, 0x7e800001u}, /* adjacent at 2^126: the scaled operands overflow */
        {0x7f000000u, 0xff000000u}, /* opposite large */
        {0x40800000u, 0x3f800000u}, /* 4 and 1: one scaled operand overflows */
        {0x7f800000u, 0x3f800000u}, /* an infinity */
        {0x40800000u, 0x40800000u}, /* equal 4: both scaled operands overflow */
        {0x41000000u, 0x41000000u}, /* equal 8 */
        {0xc1000000u, 0xc1800000u}, /* -8 and -16 */
        {0x7f800000u, 0x7f800000u}, /* equal infinities: their difference is a NaN */
    };
    unsigned linked[2];
    const unsigned scaled = vertex_compare_program(&p, false, &linked[0]);
    for (unsigned k = 0; k < sizeof(pair) / sizeof(pair[0]); ++k)
        for (unsigned reversed = 0; reversed < 2u; ++reversed)
            for (unsigned mode = 0; mode < 4u; ++mode) {
                const unsigned flush = mode & 1u, fused = mode >> 1;
                struct vertex_run r = {.flush = flush, .fused = fused};
                float a, bb, position[4];
                memcpy(&a, &pair[k][reversed], sizeof(a));
                memcpy(&bb, &pair[k][!reversed], sizeof(bb));
                r.attribute[0] = a, r.attribute[1] = bb, r.attribute[2] = 0.0f;
                r.attribute[3] = 1.0f;
                vertex_run(&p, &r, position, varying);
                const float want[4] = {a < bb ? 1.0f : 0.0f, a >= bb ? 1.0f : 0.0f,
                                       a == bb ? 1.0f : 0.0f, a != bb ? 1.0f : 0.0f};
                for (unsigned c = 0; c < 4u; ++c)
                    if (varying[0][c] != want[c]) {
                        fprintf(stderr, "vertex compare %08x %08x flush %u fused %u: %u gives %g\n",
                                pair[k][reversed], pair[k][!reversed], flush, fused, c,
                                (double)varying[0][c]);
                        CHECK(!"an exact compare");
                    }
            }
    CHECK(scaled == 4u * 8u); /* the complemented compares are as long as the others */
    CHECK(scaled == vertex_compare_program(&p, true, &linked[1]) + 4u * 4u);
    /* Linked, the scaled products stay apart from their difference: 16 more (1.0 times the
     * constant plus an input takes no move); the link's fuse() folding a product back into the
     * difference would leave 8. */
    if (linked[0] != linked[1] + 4u * 4u)
        fprintf(stderr, "vertex compare linked %u and %u instructions\n", linked[0], linked[1]);
    CHECK(linked[0] == linked[1] + 4u * 4u);
}

/* The program's four position components for the dwords WORD (integers, as the draw converts
 * them). Straight-line code only: any other form fails here. */
static void vertex_division_run(const struct sgx535_vertex_nir_program *p, const float word[8],
                                int ulps, float out[4])
{
    struct vertex_run r = {.ulps = ulps};
    for (unsigned k = 0; k < p->count; ++k)
        CHECK(p->instruction[k].opcode != SGX535_VERTEX_BR && !p->instruction[k].reg);
    memcpy(r.uniform, word, 8u * sizeof(*word));
    vertex_run(p, &r, out, NULL);
}
static unsigned division_checked(const struct sgx535_vertex_nir_program *p, const int x[4],
                                 const int y[4], const int fixed[4], int ulps)
{
    float word[8], out[4];
    unsigned inexact = 0;
    for (unsigned k = 0; k < 4u; ++k) {
        word[k] = (float)x[k];
        word[4 + k] = (float)y[k];
    }
    vertex_division_run(p, word, ulps, out);
    for (unsigned k = 0; k < 4u; ++k) {
        const int d = fixed ? fixed[k] : y[k];
        CHECK(d);
        CHECK(out[k] == (float)(x[k] / d));
        /* lower_fdiv's form on the same reciprocal */
        const float q = (float)x[k] * reciprocal_off((float)d, ulps);
        inexact += truncf(q) != (float)(x[k] / d);
    }
    return inexact;
}
static void vertex_integer_division(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    const struct nir_shader_compiler_options options = {0};
    static const int divisors[4] = {2, -3, 7, -16777215}, limit = (1 << 24) - 1; /* below 2^24 */
    uint32_t seed = 0x535121u;
    unsigned form_misses[2] = {0, 0}, pairs = 0;
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned form = 0; form < 2u; ++form) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "integer-division");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_def *q[4];
        pos->data.location = VARYING_SLOT_POS;
        for (unsigned k = 0; k < 4u; ++k) {
            nir_def *x = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = k, .range = 1,
                                          .dest_type = nir_type_int32);
            nir_def *y = form ? nir_imm_int(&b, divisors[k])
                              : nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 4 + k,
                                                 .range = 1, .dest_type = nir_type_int32);
            q[k] = nir_i2f32(&b, nir_idiv(&b, x, y));
        }
        nir_store_var(&b, pos, nir_vec4(&b, q[0], q[1], q[2], q[3]), 0xf);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
        CHECK(sgx535_vertex_nir_link(&p, components, NULL, 0, &code) == SGX535_VERTEX_OK);
        for (unsigned u = 0; u < sizeof(division_ulps) / sizeof(division_ulps[0]); ++u) {
            const int ulps = division_ulps[u];
            /* exact multiples and their neighbours, either sign, small and at the range's end */
            for (int y = 1; y <= 40; ++y)
                for (int k = 0; k <= 5; ++k)
                    for (int d = -1; d <= 1; ++d) {
                        const int m = y * (k * k * k + k) + d;
                        for (unsigned sign = 0; sign < 4u; ++sign) {
                            const int x[4] = {sign & 1u ? -m : m, m, -m, sign & 1u ? m : -m};
                            const int yy[4] = {sign & 2u ? -y : y, y, -y, sign & 2u ? y : -y};
                            form_misses[form] +=
                                division_checked(&p, x, yy, form ? divisors : NULL, ulps);
                            pairs++;
                        }
                    }
            for (unsigned n = 0; n < 6000u; ++n) {
                int x[4], y[4];
                for (unsigned k = 0; k < 4u; ++k) {
                    seed = seed * 1103515245u + 12345u;
                    x[k] = (int)((seed >> 8) % (2u * (uint32_t)limit + 1u)) - limit;
                    seed = seed * 1103515245u + 12345u;
                    /* divisors of every size; an exact multiple every third pair */
                    y[k] = (int)((seed >> 8) % ((1u << (1u + (seed >> 4) % 24u)) - 1u) + 1u) *
                           ((seed >> 5 & 1u) ? -1 : 1);
                    if (n % 3u == 0u)
                        x[k] = (x[k] / y[k]) * y[k];
                }
                form_misses[form] += division_checked(&p, x, y, form ? divisors : NULL, ulps);
                pairs++;
            }
            if (!u) {
                const int edge_x[4] = {limit, -limit, limit - 1, 0}, edge_y[4] = {1, 3, limit, -5};
                const int sixes[4] = {6, -6, 7, -7}, threes[4] = {3, 3, 2, 2};
                form_misses[form] +=
                    division_checked(&p, edge_x, edge_y, form ? divisors : NULL, ulps);
                form_misses[form] +=
                    division_checked(&p, sixes, threes, form ? divisors : NULL, ulps);
            }
        }
        /* a zero divisor is undefined: it evaluates and ends */
        if (!form) {
            float word[8] = {5.0f, 0.0f, -5.0f, 1.0f, 0.0f, 0.0f, 0.0f, 3.0f}, out[4];
            vertex_division_run(&p, word, 0, out);
        }
        ralloc_free(b.shader);
    }
    /* the table is discriminating: lower_fdiv's form misses pairs in both shapes */
    CHECK(form_misses[0] > 0 && form_misses[1] > 0 && pairs > 100000u);
    glsl_type_singleton_decref();
}

/* ---- written arrays in the instance's scratch area ---- */
#define ARRAY_ELEMENTS_MAX 24u
#define AREA_INSTANCES 4u
/* An array of vec4 with its first ELEMENTS entries set from constants, then written through a loop
 * counter (a uniform bounds the loop) and read back as the sum of the entries: the piglit shape
 * dst-in-loop, or NESTED (two loops, array[i * 3 + j] += red * (a * (j + 1)), the piglit shape
 * dst-in-nested-loop-combined). Uniform dwords: 0 count, 1..4 red, 5 one, 6 inner count. The
 * attribute x is a: it differs by instance, as an area of one instance for all would not show. */
static float array_initial(unsigned k, unsigned c)
{
    return (float)((k * 4u + c) % 7u + 1u) * 0.125f;
}
static nir_shader *array_shader_padded(bool nested, unsigned elements, unsigned pad, unsigned held,
                                       bool matrix)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "array");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    nir_variable *array =
        nir_local_variable_create(b.impl,
                                  matrix ? glsl_matrix_type(GLSL_TYPE_FLOAT, 4, elements)
                                         : glsl_array_type(glsl_vec4_type(), elements, 0),
                                  "array");
    nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
    nir_variable *j = nir_local_variable_create(b.impl, glsl_int_type(), "j");
    nir_def *a, *count, *inner, *red, *one, *sum = NULL, *kept[32];
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    a = nir_channel(&b, nir_load_var(&b, in), 0);
    count = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                             .dest_type = nir_type_int32);
    red = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0), .base = 1, .range = 4,
                           .dest_type = nir_type_float32);
    one = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 5, .range = 1,
                           .dest_type = nir_type_float32);
    inner = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 6, .range = 1,
                             .dest_type = nir_type_int32);
    CHECK(held <= ARRAY_SIZE(kept));
    for (unsigned k = 0; k < held; ++k)
        kept[k] = nir_fmul(&b, k ? kept[k - 1u] : a, one);
    for (unsigned k = 0; k < elements; ++k)
        nir_store_array_var_imm(&b, array, k,
                                nir_fmul(&b,
                                         nir_imm_vec4(&b, array_initial(k, 0), array_initial(k, 1),
                                                      array_initial(k, 2), array_initial(k, 3)),
                                         nir_replicate(&b, one, 4)),
                                0xf);
    nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
    nir_push_loop(&b);
    {
        nir_def *iv = nir_load_var(&b, i);
        nir_break_if(&b, nir_ige(&b, iv, count));
        if (!nested) {
            nir_store_array_var(&b, array, iv, nir_fmul(&b, red, nir_replicate(&b, a, 4)), 0xf);
        } else {
            nir_store_var(&b, j, nir_imm_int(&b, 0), 1);
            nir_push_loop(&b);
            {
                nir_def *jv = nir_load_var(&b, j);
                nir_def *at = nir_iadd(&b, nir_imul_imm(&b, iv, 3), jv);
                nir_def *step = nir_fmul(&b, a, nir_i2f32(&b, nir_iadd_imm(&b, jv, 1)));
                nir_break_if(&b, nir_ige(&b, jv, inner));
                nir_store_array_var(&b, array, at,
                                    nir_fadd(&b, nir_load_array_var(&b, array, at),
                                             nir_fmul(&b, red, nir_replicate(&b, step, 4))),
                                    0xf);
                nir_store_var(&b, j, nir_iadd_imm(&b, jv, 1), 1);
            }
            nir_pop_loop(&b, NULL);
        }
        nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
    }
    nir_pop_loop(&b, NULL);
    for (unsigned k = 0; k < elements; ++k) {
        nir_def *entry = nir_load_array_var_imm(&b, array, k);
        sum = sum ? nir_fadd(&b, sum, entry) : entry;
    }
    /* PAD more instructions: the first component also takes a chain of uniform words, and HELD
     * products computed before the loop: so many more temporaries, for a draw that reads TEX0 */
    if (pad) {
        nir_def *chain = a;
        for (unsigned k = 0; k < held; ++k)
            chain = nir_fadd(&b, chain, kept[k]);
        for (unsigned k = 0; k < pad; ++k)
            chain = nir_fadd(&b, chain,
                             nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 7 + k,
                                              .range = 1, .dest_type = nir_type_float32));
        sum = nir_fadd(&b, sum,
                       nir_vec4(&b, chain, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 0.0f),
                                nir_imm_float(&b, 0.0f)));
    }
    nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);
    nir_store_var(&b, tex, sum, 0xf);
    return b.shader;
}
static nir_shader *array_shader(bool nested, unsigned elements)
{
    return array_shader_padded(nested, elements, 0, 0, false);
}
/* The same on a matrix of four rows and ELEMENTS columns (2 to 4): its columns are the entries. */
static nir_shader *matrix_shader(bool nested, unsigned elements, unsigned pad)
{
    return array_shader_padded(nested, elements, pad, 0, true);
}
/* The same by C, indices clamped to the array as the program's are: the entries after the
 * program and their sum. */
static void array_reference(bool nested, unsigned elements, unsigned count, unsigned inner,
                            const float red[4], float a, float entry[ARRAY_ELEMENTS_MAX][4],
                            float sum[4])
{
    for (unsigned k = 0; k < elements; ++k)
        for (unsigned c = 0; c < 4u; ++c)
            entry[k][c] = array_initial(k, c);
    for (unsigned i = 0; i < count; ++i) {
        if (!nested) {
            for (unsigned c = 0; c < 4u; ++c)
                entry[MIN2(i, elements - 1u)][c] = red[c] * a;
            continue;
        }
        for (unsigned j = 0; j < inner; ++j) {
            const float step = a * (float)(j + 1u);
            for (unsigned c = 0; c < 4u; ++c) {
                volatile float product = red[c] * step; /* rounded before the sum */
                entry[MIN2(i * 3u + j, elements - 1u)][c] += product;
            }
        }
    }
    for (unsigned c = 0; c < 4u; ++c) {
        sum[c] = entry[0][c];
        for (unsigned k = 1; k < elements; ++k)
            sum[c] += entry[k][c];
    }
}

/* Floats and a vec4 array with indices from the uniforms (dwords 0 to 2, integers; 3 a float),
 * out of range either way: f[i0] = f[i1] * s + g[i2].y; g[i2] = (-f[i0], f[i1], g[i1].x, f[3]);
 * tex = (f[i0], g[i2].w, g[i1].z, f[i1]). With BRANCH, tex is 1 where f[i1] is above 2, else 0:
 * a branch on a value read from scratch. */
#define MIXED_FLOATS 10u
#define MIXED_VECS 3u
static nir_shader *mixed_shader(bool branch)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "mixed");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    nir_variable *f =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), MIXED_FLOATS, 0), "f");
    nir_variable *g =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_vec4_type(), MIXED_VECS, 0), "g");
    nir_def *i0, *i1, *i2, *s, *f1, *fi, *g2, *g1;
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    i0 = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                          .dest_type = nir_type_int32);
    i1 = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 1, .range = 1,
                          .dest_type = nir_type_int32);
    i2 = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 2, .range = 1,
                          .dest_type = nir_type_int32);
    s = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 3, .range = 1,
                         .dest_type = nir_type_float32);
    for (unsigned k = 0; k < MIXED_FLOATS; ++k)
        nir_store_array_var_imm(&b, f, k, nir_imm_float(&b, (float)(k + 1u) * 0.5f), 1);
    for (unsigned m = 0; m < MIXED_VECS; ++m)
        nir_store_array_var_imm(&b, g, m,
                                nir_imm_vec4(&b, (float)(m + 1u) * 0.25f, (float)(m + 2u) * 0.25f,
                                             (float)(m + 3u) * 0.25f, (float)(m + 4u) * 0.25f),
                                0xf);
    f1 = nir_load_array_var(&b, f, i1);
    g2 = nir_channel(&b, nir_load_array_var(&b, g, i2), 1);
    nir_store_array_var(&b, f, i0, nir_fadd(&b, nir_fmul(&b, f1, s), g2), 1);
    g1 = nir_channel(&b, nir_load_array_var(&b, g, i1), 0);
    fi = nir_load_array_var(&b, f, i0);
    f1 = nir_load_array_var(&b, f, i1);
    nir_store_array_var(
        &b, g, i2, nir_vec4(&b, nir_fneg(&b, fi), f1, g1, nir_load_array_var_imm(&b, f, 3)), 0xf);
    g2 = nir_channel(&b, nir_load_array_var(&b, g, i2), 3);
    g1 = nir_channel(&b, nir_load_array_var(&b, g, i1), 2);
    fi = nir_load_array_var(&b, f, i0);
    f1 = nir_load_array_var(&b, f, i1);
    nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);
    if (!branch) {
        nir_store_var(&b, tex, nir_vec4(&b, fi, g2, g1, f1), 0xf);
    } else {
        nir_store_var(&b, tex, nir_replicate(&b, nir_imm_float(&b, 0.0f), 4), 0xf);
        nir_push_if(&b, nir_flt(&b, nir_imm_float(&b, 2.0f), f1));
        nir_store_var(&b, tex, nir_replicate(&b, nir_imm_float(&b, 1.0f), 4), 0xf);
        nir_pop_if(&b, NULL);
    }
    return b.shader;
}
static int clamped(int index, int elements)
{
    return index < 0 ? 0 : index > elements - 1 ? elements - 1 : index;
}
static void mixed_reference(const int index[3], float s, float f[MIXED_FLOATS],
                            float g[MIXED_VECS][4], float tex[4])
{
    const int c0 = clamped(index[0], MIXED_FLOATS), c1 = clamped(index[1], MIXED_FLOATS),
              d1 = clamped(index[1], MIXED_VECS), d2 = clamped(index[2], MIXED_VECS);
    volatile float product;
    for (unsigned k = 0; k < MIXED_FLOATS; ++k)
        f[k] = (float)(k + 1u) * 0.5f;
    for (unsigned m = 0; m < MIXED_VECS; ++m)
        for (unsigned c = 0; c < 4u; ++c)
            g[m][c] = (float)(m + 1u + c) * 0.25f;
    product = f[c1] * s;
    f[c0] = product + g[d2][1];
    {
        const float row[4] = {-f[c0], f[c1], g[d1][0], f[3]};
        memcpy(g[d2], row, sizeof(row));
    }
    tex[0] = f[c0], tex[1] = g[d2][3], tex[2] = g[d1][2], tex[3] = f[c1];
}

/* float f[WORDS]: f[i] = value for i below a uniform count, then f[at] read (uniform dwords 0
 * count and 1 at, integers; 2 the value). */
static nir_shader *big_shader(unsigned words)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "big");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    nir_variable *f =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), words, 0), "f");
    nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
    nir_def *count, *at, *value;
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    count = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                             .dest_type = nir_type_int32);
    at = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 1, .range = 1,
                          .dest_type = nir_type_int32);
    value = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 2, .range = 1,
                             .dest_type = nir_type_float32);
    nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
    nir_push_loop(&b);
    {
        nir_def *iv = nir_load_var(&b, i);
        nir_break_if(&b, nir_ige(&b, iv, count));
        nir_store_array_var(&b, f, iv, value, 1);
        nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);
    nir_store_var(&b, tex,
                  nir_vec4(&b, nir_load_array_var(&b, f, at), nir_imm_float(&b, 0.0f),
                           nir_imm_float(&b, 0.0f), nir_imm_float(&b, 0.0f)),
                  0xf);
    return b.shader;
}

static unsigned vertex_ops(const struct sgx535_vertex_nir_program *p, unsigned opcode)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < p->count; ++k)
        n += p->instruction[k].opcode == opcode;
    return n;
}
static bool close_to(float a, float b)
{
    return fabsf(a - b) <= 1e-5f * (1.0f + fabsf(b));
}
/* pow(x, y) of an ARB vertex program: 1 for pow(0, 0), also as y * log2(x) and of a base that is 0
 * or 1 alone. GLSL leaves that undefined and pays nothing, whatever bounds its exponent has. */
static void vertex_zero_power(void)
{
    static struct sgx535_vertex_nir_program p;
    static const float x[] = {0.0f, 0.5f, 1.0f, 3.0f}, y[] = {0.0f, 0.01f, 1.0f, 2.5f, 64.0f};
    enum { GLSL, GLSL_CLAMPED, ARB, ARB_SWAPPED, ARB_STEP, KINDS };
    /* with one for the clamp and one for the step */
    static const unsigned maxima[KINDS] = {0, 1, 1, 1, 2};
    glsl_type_singleton_init_or_ref();
    for (unsigned kind = 0; kind < KINDS; ++kind) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "power");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in"),
                     *pos =
                         nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_def *a, *power, *base, *exponent;
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        b.shader->info.use_legacy_math_rules = kind >= ARB;
        a = nir_load_var(&b, in);
        base = nir_channel(&b, a, 0), exponent = nir_channel(&b, a, 1);
        if (kind == GLSL_CLAMPED)
            exponent = nir_fmax_imm(&b, nir_fmin_imm(&b, exponent, 128.0), -128.0);
        if (kind == ARB_STEP)
            base = nir_b2f32(&b, nir_fge_imm(&b, base, 0.25));
        power = kind == ARB_SWAPPED ? nir_fexp2(&b, nir_fmul(&b, exponent, nir_flog2(&b, base)))
                                    : nir_fpow(&b, base, exponent);
        nir_store_var(&b, pos, nir_replicate(&b, power, 4), 0xf);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
        ralloc_free(b.shader);
        CHECK(vertex_ops(&p, SGX535_VERTEX_MAX) == maxima[kind]);
        for (unsigned k = 0; kind >= ARB && k < ARRAY_SIZE(x); ++k)
            for (unsigned n = 0; n < ARRAY_SIZE(y); ++n) {
                const struct vertex_run r = {.attribute = {x[k], y[n]}};
                float position[4];
                const float of = kind == ARB_STEP ? x[k] >= 0.25f : x[k];
                vertex_run(&p, &r, position, NULL);
                CHECK(close_to(position[0], of || y[n] ? exp2f(log2f(of) * y[n]) : 1.0f));
            }
    }
    glsl_type_singleton_decref();
}
/* The vertex texture reads (docs/internals/compiler/vertex.md#vertex-programs). A read of a unit is one SAMPLE
 * on the three SGX535_VERTEX_TEXTURE constants of the unit, which are consecutive and the first
 * of them its target, and a CHANNEL for each component the program reads; the other forms are
 * refused by name. */
enum texture_form {
    TEX_TXL,        /* txl of unit 2, the LOD an attribute; the program reads x and z */
    TEX_IMPLICIT,   /* tex of unit 0: LOD 0 */
    TEX_BIAS,       /* txb of unit 1: the bias is the LOD */
    TEX_PROJECTIVE, /* tex with a projector: the coordinates divided by it */
    TEX_1D,         /* txl of a 1D sampler of unit 3 */
    TEX_TWO_UNITS,  /* units 2, 7 and 2 again */
    TEX_LOOP,       /* a txl in a loop of a uniform bound */
    TEX_CUBE,       /* txl of the cube sampler of unit 4, the LOD an attribute; reads y and w */
    TEX_CUBE_MIXED, /* a cube read of unit 4, a 2D read of unit 2 and the cube again, swapped */
    TEX_3D,         /* txl of the 3D sampler of unit 0 at x, y, z, the LOD w: all four read */
    TEX_SHADOW,     /* a 2D shadow tex of unit 0 at x, y, the reference z: SAMPLE_COMPARE */
    TEX_SAMPLER_CONSTANT, /* a sampler array's element 2 from unit 1: a read of unit 3 */
    TEX_SAMPLER_INDEX,    /* its element a uniform names, units 1 to 3: a read of each */
    TEX_SAMPLER_ARRAY, /* the same as sampler2D a[3] at unit 1, a cube (4) and a shadow (5) after it:
                        * a read of units 1 to 3 only */
    TEX_GRADIENTS,     /* txd of unit 0 at x, y: the gradients (0, w) and (w, 0) */
    TEX_CUBE_GRADIENTS, /* of the cube sampler at x, y, z: (w, 0, 0) and (0, 0, 4 w) */
    TEX_RECT_GRADIENTS, /* of a 2D sampler whose coordinates are divided by its size: (z, w), (8 w, w) */
    TEX_FORMS,
    TEX_FETCH = TEX_FORMS, /* the refused forms */
    TEX_SIZE,
    TEX_GATHER,
    TEX_ARRAY,
    TEX_INT,
    TEX_OFFSET,
    TEX_UNIT,
    TEX_UNLOWERED, /* a texture unit that is not the sampler's: not a lowered binding */
    TEX_CUBE_SHADOW,
    TEX_CUBE_ARRAY,
    TEX_ALL,
};
static const char *const texture_refusals[TEX_ALL - TEX_FORMS] = {
    "vertex texture fetch",
    "vertex texture query",
    "vertex texture gather",
    "vertex texture dimension",
    "vertex texture form",
    "vertex texture source",
    "vertex texture unit",
    "vertex texture unit",
    "vertex texture shadow of a cube or a volume",
    "vertex texture dimension",
};
/* A txl of UNIT on (COORD, LOD), a float vec4. */
static nir_tex_instr *texture_lod(nir_builder *b, unsigned unit, nir_def *coord, nir_def *lod)
{
    return texture_read(b, nir_texop_txl, GLSL_SAMPLER_DIM_2D, unit, 2, nir_type_float32, 4, 2,
                        (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, coord),
                                        nir_tex_src_for_ssa(nir_tex_src_lod, lod)});
}
/* A txl of the cube sampler of UNIT on (COORD, LOD), a float vec4. */
static nir_tex_instr *texture_cube(nir_builder *b, unsigned unit, nir_def *coord, nir_def *lod)
{
    return texture_read(b, nir_texop_txl, GLSL_SAMPLER_DIM_CUBE, unit, 3, nir_type_float32, 4, 2,
                        (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, coord),
                                        nir_tex_src_for_ssa(nir_tex_src_lod, lod)});
}
/* A vertex shader that stores the read of FORM to a varying; its attribute is a vec4 (u, v, z, w). */
static nir_shader *texture_shader(enum texture_form form)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "texture");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    out->data.location = VARYING_SLOT_VAR0;
    nir_def *v = nir_load_var(&b, in), *uv = nir_channels(&b, v, 3), *result;
    nir_def *x = nir_channel(&b, v, 0), *y = nir_channel(&b, v, 1), *z = nir_channel(&b, v, 2),
            *w = nir_channel(&b, v, 3), *xyz = nir_channels(&b, v, 7);
    const nir_alu_type f32 = nir_type_float32;
    nir_tex_instr *tex;
    switch (form) {
    case TEX_TXL:
        tex = texture_lod(&b, 2, uv, w);
        result = nir_vec4(&b, nir_channel(&b, &tex->def, 0), nir_channel(&b, &tex->def, 2), y, z);
        break;
    case TEX_IMPLICIT:
        tex = texture_read(&b, nir_texop_tex, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 4, 1,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv)});
        result = &tex->def;
        break;
    case TEX_BIAS:
        tex = texture_read(&b, nir_texop_txb, GLSL_SAMPLER_DIM_2D, 1, 2, f32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                                           nir_tex_src_for_ssa(nir_tex_src_bias, z)});
        result = &tex->def;
        break;
    case TEX_PROJECTIVE:
        tex = texture_read(&b, nir_texop_tex, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                                           nir_tex_src_for_ssa(nir_tex_src_projector, w)});
        result = &tex->def;
        break;
    case TEX_1D:
        tex = texture_read(
            &b, nir_texop_txl, GLSL_SAMPLER_DIM_1D, 3, 1, f32, 4, 2,
            (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, x),
                            nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, 1.0f))});
        result = &tex->def;
        break;
    case TEX_TWO_UNITS:
        result = nir_fadd(
            &b, nir_fadd(&b, &texture_lod(&b, 2, uv, w)->def, &texture_lod(&b, 7, uv, w)->def),
            &texture_lod(&b, 2, nir_vec2(&b, y, x), w)->def);
        break;
    case TEX_LOOP: {
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
        nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
        nir_store_var(&b, sum, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xf);
        nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_def *count = nir_load_var(&b, n);
        nir_break_if(&b, nir_fge(&b, count,
                                 nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0,
                                                  .range = 1, .dest_type = f32)));
        nir_store_var(
            &b, sum,
            nir_fadd(&b, nir_load_var(&b, sum),
                     &texture_lod(&b, 2, nir_fadd(&b, uv, nir_vec2(&b, count, count)), w)->def),
            0xf);
        nir_store_var(&b, n, nir_fadd_imm(&b, count, 1.0), 1);
        nir_pop_loop(&b, NULL);
        result = nir_load_var(&b, sum);
        break;
    }
    case TEX_CUBE:
        tex = texture_cube(&b, 4, xyz, w);
        result = nir_vec4(&b, nir_channel(&b, &tex->def, 1), nir_channel(&b, &tex->def, 3), x, y);
        break;
    case TEX_CUBE_MIXED: { /* the reads in this order (a C argument list has none) */
        nir_def *first = &texture_cube(&b, 4, xyz, w)->def;
        nir_def *plain = &texture_lod(&b, 2, uv, w)->def;
        nir_def *swapped = &texture_cube(&b, 4, nir_vec3(&b, z, y, x), w)->def;
        result = nir_fadd(&b, nir_fadd(&b, first, plain), swapped);
        break;
    }
    case TEX_GRADIENTS:
    case TEX_CUBE_GRADIENTS:
    case TEX_RECT_GRADIENTS: {
        nir_def *zero = nir_imm_float(&b, 0.0f), *at = uv, *dx, *dy;
        const bool cube = form == TEX_CUBE_GRADIENTS;
        if (cube) {
            at = xyz;
            dx = nir_vec3(&b, w, zero, zero);
            dy = nir_vec3(&b, zero, zero, nir_fmul_imm(&b, w, 4.0));
        } else if (form == TEX_GRADIENTS) {
            dx = nir_vec2(&b, zero, w);
            dy = nir_vec2(&b, w, zero);
        } else {
            tex = texture_read(
                &b, nir_texop_txs, GLSL_SAMPLER_DIM_2D, 0, 0, nir_type_int32, 2, 1,
                (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0))});
            at = nir_fdiv(&b, uv, nir_i2f32(&b, &tex->def));
            dx = nir_vec2(&b, z, w);
            dy = nir_vec2(&b, nir_fmul_imm(&b, w, 8.0), w);
        }
        tex = texture_read(&b, nir_texop_txd, cube ? GLSL_SAMPLER_DIM_CUBE : GLSL_SAMPLER_DIM_2D, 0,
                           cube ? 3 : 2, f32, 4, 3,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, at),
                                           nir_tex_src_for_ssa(nir_tex_src_ddx, dx),
                                           nir_tex_src_for_ssa(nir_tex_src_ddy, dy)});
        result = &tex->def;
        break;
    }
    case TEX_FETCH:
        tex =
            texture_read(&b, nir_texop_txf, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 4, 2,
                         (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, nir_f2i32(&b, uv)),
                                         nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0))});
        result = &tex->def;
        break;
    case TEX_SIZE:
        tex =
            texture_read(&b, nir_texop_txs, GLSL_SAMPLER_DIM_2D, 0, 0, nir_type_int32, 2, 1,
                         (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 1))});
        result = nir_vec4(&b, nir_i2f32(&b, nir_channel(&b, &tex->def, 0)),
                          nir_i2f32(&b, nir_channel(&b, &tex->def, 1)), z, w);
        break;
    case TEX_GATHER:
        tex = texture_read(&b, nir_texop_tg4, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 4, 1,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv)});
        result = &tex->def;
        break;
    case TEX_SHADOW:
        tex = texture_read(&b, nir_texop_tex, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 1, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                                           nir_tex_src_for_ssa(nir_tex_src_comparator, z)});
        tex->is_shadow = tex->is_new_style_shadow = true;
        result = nir_vec4(&b, &tex->def, &tex->def, &tex->def, &tex->def);
        break;
    case TEX_3D:
        tex = texture_read(&b, nir_texop_txl, GLSL_SAMPLER_DIM_3D, 0, 3, f32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, xyz),
                                           nir_tex_src_for_ssa(nir_tex_src_lod, w)});
        result = &tex->def;
        break;
    case TEX_CUBE_SHADOW:
        tex = texture_read(&b, nir_texop_tex, GLSL_SAMPLER_DIM_CUBE, 0, 3, f32, 1, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, xyz),
                                           nir_tex_src_for_ssa(nir_tex_src_comparator, w)});
        tex->is_shadow = tex->is_new_style_shadow = true;
        result = nir_vec4(&b, &tex->def, &tex->def, &tex->def, &tex->def);
        break;
    case TEX_CUBE_ARRAY:
        tex = texture_read(&b, nir_texop_txl, GLSL_SAMPLER_DIM_CUBE, 0, 4, f32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, v),
                                           nir_tex_src_for_ssa(nir_tex_src_lod, w)});
        tex->is_array = true;
        result = &tex->def;
        break;
    case TEX_ARRAY:
        tex = texture_read(&b, nir_texop_txl, GLSL_SAMPLER_DIM_2D, 0, 3, f32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, xyz),
                                           nir_tex_src_for_ssa(nir_tex_src_lod, w)});
        tex->is_array = true;
        result = &tex->def;
        break;
    case TEX_INT:
        tex = texture_read(&b, nir_texop_txl, GLSL_SAMPLER_DIM_2D, 0, 2, nir_type_int32, 4, 2,
                           (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                                           nir_tex_src_for_ssa(nir_tex_src_lod, w)});
        result = nir_i2f32(&b, &tex->def);
        break;
    case TEX_SAMPLER_CONSTANT:
    case TEX_SAMPLER_INDEX:
    case TEX_SAMPLER_ARRAY:
        b.shader->info.num_textures = 4;
        if (form == TEX_SAMPLER_ARRAY) {
            static const struct {
                enum glsl_sampler_dim dim;
                bool shadow;
                unsigned length, binding;
            } uniforms[] = {{GLSL_SAMPLER_DIM_2D, false, 3, 1},
                            {GLSL_SAMPLER_DIM_CUBE, false, 0, 4},
                            {GLSL_SAMPLER_DIM_2D, true, 0, 5}};
            for (unsigned k = 0; k < 3u; k++) {
                const struct glsl_type *type =
                    glsl_sampler_type(uniforms[k].dim, uniforms[k].shadow, false, GLSL_TYPE_FLOAT);
                nir_variable_create(
                    b.shader, nir_var_uniform,
                    uniforms[k].length ? glsl_array_type(type, uniforms[k].length, 0) : type, "s")
                    ->data.binding = uniforms[k].binding;
            }
            b.shader->info.num_textures = 6;
        }
        tex = texture_read(
            &b, nir_texop_txl, GLSL_SAMPLER_DIM_2D, 1, 2, f32, 4, 4,
            (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                            nir_tex_src_for_ssa(nir_tex_src_lod, w),
                            nir_tex_src_for_ssa(
                                nir_tex_src_texture_offset,
                                form == TEX_SAMPLER_CONSTANT
                                    ? nir_imm_int(&b, 2)
                                    : nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0,
                                                       .range = 1, .dest_type = nir_type_int32)),
                            nir_tex_src_for_ssa(
                                nir_tex_src_sampler_offset,
                                form == TEX_SAMPLER_CONSTANT
                                    ? nir_imm_int(&b, 2)
                                    : nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0,
                                                       .range = 1, .dest_type = nir_type_int32))});
        result = &tex->def;
        break;
    case TEX_OFFSET:
        tex = texture_read(
            &b, nir_texop_txl, GLSL_SAMPLER_DIM_2D, 0, 2, f32, 4, 3,
            (nir_tex_src[]){nir_tex_src_for_ssa(nir_tex_src_coord, uv),
                            nir_tex_src_for_ssa(nir_tex_src_lod, w),
                            nir_tex_src_for_ssa(nir_tex_src_offset, nir_imm_ivec2(&b, 1, 1))});
        result = &tex->def;
        break;
    case TEX_UNLOWERED:
        tex = texture_lod(&b, 2, uv, w);
        tex->texture_index = 3;
        result = &tex->def;
        break;
    default:
        result = &texture_lod(&b, SGX535_VERTEX_SAMPLERS, uv, w)->def;
        break;
    }
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, out, result, 0xf);
    nir_validate_shader(b.shader, "vertex texture");
    return b.shader;
}
/* The first of UNIT's TEXTURE constants (UINT32_MAX: none), one for each state word that a sample of
 * the core reads, which are consecutive. */
static uint32_t unit_words(const struct sgx535_vertex_nir_program *p, unsigned unit)
{
    const uint32_t words = sgx_use_target[p->core].sampler_words;
    uint32_t first = UINT32_MAX;
    for (uint32_t k = 0; k < p->constant_count; ++k)
        if (p->constant[k].kind == SGX535_VERTEX_TEXTURE && p->constant[k].value == unit << 2) {
            CHECK(first == UINT32_MAX && k + words <= p->constant_count);
            for (uint32_t w = 1; w < words; ++w)
                CHECK(p->constant[k + w].kind == SGX535_VERTEX_TEXTURE &&
                      p->constant[k + w].value == (unit << 2 | w));
            first = k;
        }
    return first;
}
/* The program's samples, in order, are on UNITS and are read by the channels (a mask) of
 * CHANNELS; no unit has other TEXTURE constants. */
static void texture_reads(const struct sgx535_vertex_nir_program *p, unsigned samples,
                          const unsigned *units, const unsigned *channels)
{
    unsigned seen = 0, mask[8] = {0}, used = 0, constants = 0;
    static unsigned order[SGX535_VERTEX_MAX_INSTRUCTIONS];
    CHECK(vertex_ops(p, SGX535_VERTEX_SAMPLE) + vertex_ops(p, SGX535_VERTEX_SAMPLE_CUBE) +
              vertex_ops(p, SGX535_VERTEX_SAMPLE_COMPARE) ==
          samples);
    CHECK(samples <= 8u);
    for (uint32_t k = 0; k < p->count; ++k) {
        const struct sgx535_vertex_instruction *x = &p->instruction[k];
        if (x->opcode == SGX535_VERTEX_SAMPLE || x->opcode == SGX535_VERTEX_SAMPLE_CUBE ||
            x->opcode == SGX535_VERTEX_SAMPLE_COMPARE) {
            CHECK(x->target == unit_words(p, units[seen]));
            used |= 1u << units[seen];
            order[k] = seen++;
        } else if (x->opcode == SGX535_VERTEX_CHANNEL) {
            CHECK(x->source[0].kind == SGX535_VERTEX_VALUE && x->condition < 4u &&
                  (p->instruction[x->source[0].index].opcode == SGX535_VERTEX_SAMPLE ||
                   p->instruction[x->source[0].index].opcode == SGX535_VERTEX_SAMPLE_CUBE ||
                   p->instruction[x->source[0].index].opcode == SGX535_VERTEX_SAMPLE_COMPARE));
            mask[order[x->source[0].index]] |= 1u << x->condition;
        }
    }
    for (uint32_t k = 0; k < p->constant_count; ++k)
        constants += p->constant[k].kind == SGX535_VERTEX_TEXTURE;
    CHECK(seen == samples && constants == 3u * (unsigned)__builtin_popcount(used));
    for (unsigned k = 0; k < samples; ++k)
        CHECK(mask[k] == channels[k]);
}
static const struct sgx535_vertex_instruction *first_read(const struct sgx535_vertex_nir_program *p)
{
    for (uint32_t k = 0; k < p->count; ++k)
        if (p->instruction[k].opcode == SGX535_VERTEX_SAMPLE ||
            p->instruction[k].opcode == SGX535_VERTEX_SAMPLE_CUBE ||
            p->instruction[k].opcode == SGX535_VERTEX_SAMPLE_COMPARE)
            return &p->instruction[k];
    CHECK(!"a sample");
    return NULL;
}
/* For SGX545: a program of two phases from the same NIR, a texture read with that core's state words
 * included, and a refusal with its reason for more attributes than a task has. */
static void vertex_core_545(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    const struct nir_shader_compiler_options options = {0};
    uint8_t components[SGX535_VERTEX_INPUTS];
    static const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    memset(components, 4, sizeof(components));
    static const uint8_t inputs[] = {2, 25, 2, 24, 21};
    for (unsigned form = 0; form < ARRAY_SIZE(inputs); ++form) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "sgx545");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        pos->data.location = VARYING_SLOT_POS;
        nir_def *sum = nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f);
        for (unsigned k = 0; k < inputs[form]; ++k) {
            nir_variable *in =
                nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
            in->data.location = (int)(VERT_ATTRIB_POS + k);
            in->data.driver_location = k;
            sum = nir_fadd(&b, sum, nir_load_var(&b, in));
        }
        if (form == 2)
            sum = nir_fadd(
                &b, sum,
                &texture_lod(&b, 0, nir_trim_vector(&b, sum, 2), nir_channel(&b, sum, 2))->def);
        nir_store_var(&b, pos, sum, 0xf);
        nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
        const enum sgx535_vertex_status status = sgx535_nir_vertex_ir(SGX_USE_SGX545, b.shader, &p);
        if (form == 1) {
            CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal);
            CHECK(!strcmp(p.refusal, "attributes on this GPU"));
        } else {
            if (form == 2)
                CHECK(first_read(&p)->target == unit_words(&p, 0));
            CHECK(status == SGX535_VERTEX_OK);
            CHECK(sgx535_vertex_nir_link_forms(&p, components, NULL, 0, 0, forms, &code) ==
                  SGX535_VERTEX_OK);
            const uint32_t n = code.instruction_count, *w = code.words;
            CHECK(w[0] == n - 2u && w[1] == 0xfa440200u);
            CHECK(w[2u * n - 5u] == 0xfb27d400u && w[2u * n - 3u] == 0xfa440700u &&
                  w[2u * n - 1u] == 0xfb275400u);
        }
        /* one input more after the IR, or 80 PA's 64 constants passed */
        if (form == 3)
            CHECK(sgx535_vertex_nir_narrow(&p, true));
        for (; form == 4 && p.constant_count < 65u; ++p.constant_count)
            p.constant[p.constant_count] =
                (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, p.constant_count};
        if (form >= 3)
            CHECK(sgx535_vertex_nir_link(&p, components, NULL, 0, &code) ==
                  SGX535_VERTEX_UNSUPPORTED);
        ralloc_free(b.shader);
    }
}
/* The coordinate count of each smp in WORDS (COUNT instructions), in order: 2 for a 2D read, 3
 * for a cube's (CDIM 1 and 2); MAX at most. */
static unsigned smp_dims(const uint32_t *words, uint32_t count, unsigned *dims, unsigned max)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < count; ++k)
        if (words[2u * k + 1u] >> 27 == 28u) {
            CHECK(n < max);
            dims[n++] = (words[2u * k + 1u] >> 10 & 3u) + 1u;
        }
    return n;
}
/* The samples of the program P in order: 2 for a SAMPLE, 3 for a SAMPLE_CUBE. */
static unsigned sample_dims(const struct sgx535_vertex_nir_program *p, unsigned *dims, unsigned max)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < p->count; ++k)
        if (p->instruction[k].opcode == SGX535_VERTEX_SAMPLE ||
            p->instruction[k].opcode == SGX535_VERTEX_SAMPLE_CUBE) {
            CHECK(n < max);
            dims[n++] = p->instruction[k].opcode == SGX535_VERTEX_SAMPLE_CUBE ? 3u : 2u;
        }
    return n;
}
/* Every published vertex unit read in piglit max-samplers' form, by a run-time index (an
 * if-else tree of POULSBACK_VERTEX_TEXTURE_UNITS reads), each read made in USE: the program
 * expands and links within the program's limits. */
static void vertex_texture_units(void)
{
    static struct sgx535_vertex_nir_program p, x;
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    nir_shader *shader = texture_shader(TEX_SAMPLER_INDEX);
    memset(components, 4, sizeof(components));
    memset(forms, 0, sizeof(forms));
    shader->info.num_textures = POULSBACK_VERTEX_TEXTURE_UNITS;
    nir_foreach_function_impl(impl, shader)
    {
        nir_foreach_block(block, impl)
        {
            nir_foreach_instr(instr, block)
            {
                if (instr->type == nir_instr_type_tex)
                    nir_instr_as_tex(instr)->texture_index =
                        nir_instr_as_tex(instr)->sampler_index = 0;
            }
        }
    }
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p) == SGX535_VERTEX_OK);
    for (unsigned u = 0; u < POULSBACK_VERTEX_TEXTURE_UNITS; ++u)
        forms[u] = (struct sgx535_vertex_sampler){.texel = SGX535_VERTEX_TEXEL_U8X4,
                                                  .swizzle = {0, 1, 2, 3},
                                                  .expand = 1,
                                                  .target = SGX535_VERTEX_TARGET_2D,
                                                  .wrap = {SGX535_VERTEX_WRAP_BORDER,
                                                           SGX535_VERTEX_WRAP_BORDER,
                                                           SGX535_VERTEX_WRAP_BORDER},
                                                  .linear = 1};
    CHECK(sgx535_vertex_nir_texture(&p, forms, &x) == SGX535_VERTEX_OK);
    for (uint32_t k = 0; k < x.constant_count; ++k)
        CHECK(x.constant[k].kind != SGX535_VERTEX_TEXTURE);
    CHECK(sgx535_vertex_nir_link_forms(&x, components, &tc, 1, 0, forms, &code) ==
          SGX535_VERTEX_OK);
    ralloc_free(shader);
}
static void vertex_texture(void)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    static const unsigned two[] = {2, 7, 2}, one_a[] = {2}, one_b[] = {0}, one_c[] = {1},
                          one_d[] = {3}, one_e[] = {4}, mixed[] = {4, 2, 4}, all[] = {15, 15, 15},
                          xz[] = {5}, yw[] = {10};
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    memset(components, 4, sizeof(components));
    memset(forms, 0, sizeof(forms));
    glsl_type_singleton_init_or_ref();
    for (enum texture_form form = 0; form < TEX_ALL; ++form) {
        nir_shader *shader = texture_shader(form);
        const enum sgx535_vertex_status status = sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p);
        const struct sgx535_vertex_instruction *sample;
        if (form >= TEX_FORMS) {
            CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal &&
                  !strcmp(p.refusal, texture_refusals[form - TEX_FORMS]));
            ralloc_free(shader);
            continue;
        }
        CHECK(status == SGX535_VERTEX_OK);
        sample = first_read(&p);
        /* the coordinates are the attribute's x and y, an explicit LOD its w */
        switch (form) {
        case TEX_TXL:
            texture_reads(&p, 1, one_a, xz);
            CHECK(sample->source[0].kind == SGX535_VERTEX_ATTRIBUTE &&
                  sample->source[1].kind == SGX535_VERTEX_ATTRIBUTE &&
                  sample->source[1].index == sample->source[0].index + 1u &&
                  sample->source[2].kind == SGX535_VERTEX_ATTRIBUTE &&
                  sample->source[2].index == sample->source[0].index + 3u);
            break;
        case TEX_IMPLICIT:
        case TEX_PROJECTIVE:
        case TEX_BIAS:
            texture_reads(&p, 1, form == TEX_BIAS ? one_c : one_b, all);
            if (form == TEX_IMPLICIT) { /* LOD 0 */
                CHECK(sample->source[2].kind == SGX535_VERTEX_CONSTANT &&
                      p.constant[sample->source[2].index].kind == SGX535_VERTEX_LITERAL &&
                      p.constant[sample->source[2].index].value == 0u);
            } else if (form == TEX_BIAS) { /* the bias is the LOD */
                CHECK(sample->source[2].kind == SGX535_VERTEX_ATTRIBUTE
                          ? sample->source[2].index == sample->source[0].index + 2u
                          : sample->source[2].kind == SGX535_VERTEX_VALUE);
            } else { /* divided by w: a reciprocal */
                CHECK(vertex_ops(&p, SGX535_VERTEX_RCP) == 1u &&
                      sample->source[0].kind == SGX535_VERTEX_VALUE &&
                      sample->source[1].kind == SGX535_VERTEX_VALUE);
            }
            break;
        case TEX_1D: /* a row of a 2D texture: v is a constant, LOD 1.0 */
            texture_reads(&p, 1, one_d, all);
            CHECK(sample->source[0].kind == SGX535_VERTEX_ATTRIBUTE &&
                  sample->source[1].kind == SGX535_VERTEX_CONSTANT &&
                  sample->source[2].kind == SGX535_VERTEX_CONSTANT &&
                  p.constant[sample->source[2].index].value == 0x3f800000u);
            break;
        case TEX_TWO_UNITS: /* a unit read twice has its words once; the second read swaps u and v */
            texture_reads(&p, 3, two, all);
            break;
        case TEX_CUBE: /* the direction x, y, z and the LOD w: SAMPLE_CUBE on unit 4's words */
            texture_reads(&p, 1, one_e, yw);
            CHECK(sample->opcode == SGX535_VERTEX_SAMPLE_CUBE);
            for (unsigned k = 0; k < 4u; ++k)
                CHECK(sample->source[k].kind == SGX535_VERTEX_ATTRIBUTE &&
                      sample->source[k].index == sample->source[0].index + k &&
                      !sample->source[k].negate && !sample->source[k].absolute);
            break;
        case TEX_SHADOW: /* x, y, the reference z and LOD 0: SAMPLE_COMPARE on unit 0's words */
            texture_reads(&p, 1, one_b, (const unsigned[]){1});
            CHECK(sample->opcode == SGX535_VERTEX_SAMPLE_COMPARE);
            for (unsigned k = 0; k < 3u; ++k)
                CHECK(sample->source[k].kind == SGX535_VERTEX_ATTRIBUTE &&
                      sample->source[k].index == sample->source[0].index + k);
            CHECK(sample->source[3].kind == SGX535_VERTEX_CONSTANT &&
                  p.constant[sample->source[3].index].kind == SGX535_VERTEX_LITERAL &&
                  p.constant[sample->source[3].index].value == 0u);
            break;
        case TEX_SAMPLER_CONSTANT: /* element 2 from unit 1: unit 3's words */
            texture_reads(&p, 1, (const unsigned[]){3}, all);
            break;
        case TEX_SAMPLER_INDEX: /* a read of each unit the array spans from its first */
        case TEX_SAMPLER_ARRAY: /* its own units, not the samplers declared after it */
            texture_reads(&p, 3, (const unsigned[]){1, 2, 3}, all);
            break;
        case TEX_GRADIENTS: /* 16 and 8 texels to a vertex; on the face the direction is on; |g| */
        case TEX_CUBE_GRADIENTS:
        case TEX_RECT_GRADIENTS: {
            static const float size[3] = {64, 32, 1};
            const float want = form == TEX_GRADIENTS        ? 4.0f
                               : form == TEX_CUBE_GRADIENTS ? log2f(32.0f * hypotf(0.25f, 0.5f))
                                                            : log2f(hypotf(2.0f, 0.25f));
            float lod[2] = {99, 99}, position[4];
            struct vertex_run r = {
                .attribute = {0.25f, 0.5f, 1.0f, 0.25f}, .size = size, .lod = &lod[0]};
            texture_reads(&p, 1, one_b, all);
            vertex_run(&p, &r, position, NULL);
            if (form == TEX_RECT_GRADIENTS) { /* the first gradient the longer one */
                float other = 99;
                r.attribute[2] = 4.0f, r.lod = &other;
                vertex_run(&p, &r, position, NULL);
                CHECK(fabsf(other - log2f(hypotf(4.0f, 0.25f))) < 1e-5f);
            }
            /* gradients of zero */
            r.attribute[2] = form == TEX_RECT_GRADIENTS ? 0.0f : 1.0f;
            r.attribute[3] = 0.0f, r.lod = &lod[1];
            vertex_run(&p, &r, position, NULL);
            if (fabsf(lod[0] - want) >= 1e-5f || lod[1] != -30.0f)
                fprintf(stderr, "vertex gradients form %u: %g for %g, %g\n", form, (double)lod[0],
                        (double)want, (double)lod[1]);
            CHECK(fabsf(lod[0] - want) < 1e-5f && lod[1] == -30.0f);
            break;
        }
        case TEX_3D: /* a volume's x, y, z and the LOD w: SAMPLE_CUBE on unit 0's words */
            texture_reads(&p, 1, one_b, all);
            CHECK(sample->opcode == SGX535_VERTEX_SAMPLE_CUBE);
            for (unsigned k = 0; k < 4u; ++k)
                CHECK(sample->source[k].kind == SGX535_VERTEX_ATTRIBUTE &&
                      sample->source[k].index == sample->source[0].index + k);
            break;
        case TEX_CUBE_MIXED: { /* cube, 2D, cube with the direction z, y, x; one LOD */
            const struct sgx535_vertex_instruction *read[3];
            unsigned n = 0;
            texture_reads(&p, 3, mixed, all);
            for (uint32_t k = 0; k < p.count; ++k)
                if (p.instruction[k].opcode == SGX535_VERTEX_SAMPLE ||
                    p.instruction[k].opcode == SGX535_VERTEX_SAMPLE_CUBE)
                    read[n++] = &p.instruction[k];
            CHECK(n == 3 && read[0] == sample && read[0]->opcode == SGX535_VERTEX_SAMPLE_CUBE &&
                  read[1]->opcode == SGX535_VERTEX_SAMPLE &&
                  read[2]->opcode == SGX535_VERTEX_SAMPLE_CUBE);
            for (unsigned k = 0; k < 3u; ++k) {
                CHECK(read[0]->source[k].kind == SGX535_VERTEX_ATTRIBUTE &&
                      read[2]->source[k].kind == SGX535_VERTEX_ATTRIBUTE);
                CHECK(read[0]->source[k].index == read[0]->source[0].index + k);
                CHECK(read[2]->source[k].index == read[0]->source[0].index + 2u - k);
            }
            CHECK(read[0]->source[3].index == read[0]->source[0].index + 3u &&
                  read[2]->source[3].index == read[0]->source[3].index);
            /* the cube's unit has its words once, whichever read; the 2D read has its own */
            CHECK(read[0]->target == read[2]->target && read[0]->target != read[1]->target);
            break;
        }
        default: /* the loop: one sample in its body, at coordinates it computes */
            texture_reads(&p, 1, one_a, all);
            CHECK(vertex_ops(&p, SGX535_VERTEX_BR) && vertex_ops(&p, SGX535_VERTEX_TEST) &&
                  sample->source[0].kind == SGX535_VERTEX_VALUE);
            break;
        }
        if (form == TEX_SHADOW) { /* only expanded: a compare form's program links */
            static struct sgx535_vertex_nir_program x;
            struct sgx535_vertex_sampler compared[SGX535_VERTEX_SAMPLERS] = {{0}};
            CHECK(sgx535_vertex_nir_link_forms(&p, components, &tc, 1, 0, forms, &code) ==
                  SGX535_VERTEX_UNSUPPORTED);
            compared[0] = (struct sgx535_vertex_sampler){
                .texel = SGX535_VERTEX_TEXEL_D24S8, .expand = 1, .compare = PIPE_FUNC_LESS + 1};
            CHECK(sgx535_vertex_nir_texture(&p, compared, &x) == SGX535_VERTEX_OK &&
                  sgx535_vertex_nir_link_forms(&x, components, &tc, 1, 0, compared, &code) ==
                      SGX535_VERTEX_OK);
            ralloc_free(shader);
            continue;
        }
        /* a draw supplies the forms: without them the program does not link */
        CHECK(sgx535_vertex_nir_link_forms(&p, components, &tc, 1, 0, forms, &code) ==
              SGX535_VERTEX_OK);
        CHECK(sgx535_vertex_nir_link(&p, components, &tc, 1, &code) == SGX535_VERTEX_UNSUPPORTED);
        /* the words issue each read in the program's order with its coordinate count: a cube's
         * smp3d takes three */
        {
            unsigned want[8], got[8];
            const unsigned n = sample_dims(&p, want, 8);
            CHECK(n && smp_dims(code.words, code.instruction_count, got, 8) == n &&
                  !memcmp(want, got, n * sizeof(*want)));
        }
        ralloc_free(shader);
    }
    /* a samplerExternalOES read is the 2D one (the texture behind an RGB EGLImage is a
     * PIPE_TEXTURE_2D): the same words */
    for (unsigned f = 0; f < 3; ++f) {
        static const enum texture_form external[] = {TEX_TXL, TEX_IMPLICIT, TEX_PROJECTIVE};
        static struct sgx535_vertex_nir_program q[2];
        static struct sgx535_vertex_code words[2];
        for (unsigned k = 0; k < 2; ++k) {
            nir_shader *shader = texture_shader(external[f]);
            nir_foreach_block(block, nir_shader_get_entrypoint(shader))
                nir_foreach_instr(instr, block)
            {
                if (k && instr->type == nir_instr_type_tex)
                    nir_instr_as_tex(instr)->sampler_dim = GLSL_SAMPLER_DIM_EXTERNAL;
            }
            memset(&q[k], 0, sizeof(q[k]));
            memset(&words[k], 0, sizeof(words[k]));
            CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &q[k]) == SGX535_VERTEX_OK);
            CHECK(sgx535_vertex_nir_link_forms(&q[k], components, &tc, 1, 0, forms, &words[k]) ==
                  SGX535_VERTEX_OK);
            ralloc_free(shader);
        }
        CHECK(words[0].instruction_count &&
              words[0].instruction_count == words[1].instruction_count &&
              !memcmp(&words[0].words, &words[1].words, sizeof(words[0].words)));
    }
    glsl_type_singleton_decref();
}
/* A branch decided by a texel (docs/internals/compiler/vertex.md#vertex-programs): a texel is not
 * written by an invalid instance, but NIR calls a read at uniform coordinates and LOD uniform, so a
 * task-uniform decision would take it; such a program is refused by name, whether the condition is
 * the texel compared, an operation on it or a phi of it, and the last program branches for each
 * instance instead. The texel as data (summed, written out) is not refused. */
enum texel_branch {
    TB_BREAK, /* for (;;) { if (n >= bound) break; if (texel(n, 0.5).r > 0.5) break; n++ } */
    TB_ALU,   /* the same with texel.g * 2.0 > 1.0 */
    TB_PHI,   /* t = 0; for (;;) { if (n >= bound || t * 2.0 > 1.0) break; t = texel(n).g; n++ } */
    TB_REFUSED,
    TB_DATA = TB_REFUSED, /* sum += texel * 2.0 in a loop of a uniform bound; no branch on it */
    TB_ALL,
};
static nir_shader *texel_branch_shader(enum texel_branch form)
{
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "texel-branch");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n");
    nir_variable *t = nir_local_variable_create(b.impl, glsl_float_type(), "t");
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
    nir_def *zero = nir_imm_float(&b, 0.0f);
    pos->data.location = VARYING_SLOT_POS;
    out->data.location = VARYING_SLOT_VAR0;
    nir_store_var(&b, n, zero, 1);
    nir_store_var(&b, t, zero, 1);
    nir_store_var(&b, sum, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xf);
    nir_push_loop(&b);
    {
        nir_def *count = nir_load_var(&b, n);
        nir_def *bound = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                          .dest_type = nir_type_float32);
        /* the coordinates and the LOD come from the loop counter and constants: nothing in the
         * read diverges between the instances of a task */
        nir_def *texel =
            &texture_lod(&b, 0, nir_vec2(&b, count, nir_imm_float(&b, 0.5f)), zero)->def;
        nir_def *red = nir_channel(&b, texel, 0), *green = nir_channel(&b, texel, 1);
        nir_break_if(&b, nir_fge(&b, count, bound));
        if (form == TB_BREAK)
            nir_break_if(&b, nir_flt(&b, nir_imm_float(&b, 0.5f), red));
        else if (form == TB_ALU)
            nir_break_if(&b, nir_flt(&b, nir_imm_float(&b, 1.0f), nir_fmul_imm(&b, green, 2.0)));
        else if (form == TB_PHI) /* the previous round's texel: the loop's phi of t */
            nir_break_if(&b, nir_flt(&b, nir_imm_float(&b, 1.0f),
                                     nir_fmul_imm(&b, nir_load_var(&b, t), 2.0)));
        if (form == TB_PHI)
            nir_store_var(&b, t, green, 1);
        else if (form == TB_DATA)
            nir_store_var(&b, sum,
                          nir_fadd(&b, nir_load_var(&b, sum), nir_fmul_imm(&b, texel, 2.0)), 0xf);
        nir_store_var(&b, n, nir_fadd_imm(&b, count, 1.0), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_def *count = nir_load_var(&b, n), *rounds = nir_vec4(&b, count, count, count, count);
    nir_store_var(&b, pos, rounds, 0xf);
    nir_store_var(&b, out, form == TB_DATA ? nir_load_var(&b, sum) : rounds, 0xf);
    nir_validate_shader(b.shader, "texel branch");
    return b.shader;
}
/* Of P's instructions only the loop cap's are uniform, and the program counts as one that branches
 * for each instance. */
static void branches_each_instance(const struct sgx535_vertex_nir_program *p)
{
    static const struct sgx535_vertex_sampler plain[SGX535_VERTEX_SAMPLERS];
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    unsigned decided = 0;
    memset(components, 4, sizeof(components));
    for (uint32_t k = 0; k < p->count; k++) {
        const struct sgx535_vertex_instruction *x = &p->instruction[k];
        const bool cap = k && x[-1].opcode == SGX535_VERTEX_TEST &&
                         x[-1].source[1].kind == SGX535_VERTEX_CONSTANT &&
                         p->constant[x[-1].source[1].index].kind == SGX535_VERTEX_LOOP_CAP;
        if (x->opcode != SGX535_VERTEX_BR || x->condition == SGX535_VERTEX_ALWAYS)
            continue;
        CHECK(x->uniform == cap);
        decided += !cap;
    }
    CHECK(decided);
    CHECK(sgx535_vertex_nir_link_forms(p, components, NULL, 0, 0, plain, &code) ==
              SGX535_VERTEX_OK &&
          code.per_instance);
}
static void vertex_texel_branch(void)
{
    static struct sgx535_vertex_nir_program p;
    static const unsigned unit[] = {0}, all[] = {15}, red[] = {1}, green[] = {2};
    glsl_type_singleton_init_or_ref();
    for (enum texel_branch form = 0; form < TB_ALL; ++form) {
        nir_shader *shader = texel_branch_shader(form);
        const enum sgx535_vertex_status status = sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p);
        if (form < TB_REFUSED) {
            CHECK(status == SGX535_VERTEX_UNSUPPORTED && p.refusal &&
                  !strcmp(p.refusal, "a texel in a branch condition"));
            CHECK(sgx535_nir_vertex_ir_last(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_NONE,
                                            &p) == SGX535_VERTEX_OK);
            branches_each_instance(&p);
            texture_reads(&p, 1, unit, form == TB_BREAK ? red : green);
        } else {
            CHECK(status == SGX535_VERTEX_OK && !p.refusal);
            if (status == SGX535_VERTEX_OK)
                texture_reads(&p, 1, unit, all);
        }
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
/* The texture words of a sampler share the table with the uniform words: a program whose table
 * is full has the dwords it cannot keep fetched instead, and the three words of the unit come
 * out whole. */
static void vertex_texture_constants(void)
{
    static struct sgx535_vertex_nir_program p;
    static const unsigned unit[] = {5}, all[] = {15};
    glsl_type_singleton_init_or_ref();
    for (unsigned floats = 100; floats <= 159u; floats += 59u) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "texture-spill");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_def *v = nir_load_var(&b, in), *sum = nir_channel(&b, v, 0);
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        for (unsigned w = 0; w < floats; ++w)
            sum = nir_fadd(&b, sum,
                           nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = w, .range = 1,
                                            .dest_type = nir_type_float32));
        nir_def *texel = &texture_lod(&b, 5, nir_channels(&b, v, 3), nir_channel(&b, v, 3))->def;
        nir_store_var(&b, pos, nir_fadd(&b, texel, nir_vec4(&b, sum, sum, sum, sum)), 0xf);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
        texture_reads(&p, 1, unit, all);
        CHECK(p.constant_count <= SGX535_VERTEX_CONSTANTS);
        /* 159 words and the unit's 3 do not fit in the table: some are fetched */
        CHECK((floats == 159u) == (p.cb0_words != 0));
        ralloc_free(b.shader);
    }
    glsl_type_singleton_decref();
}

/* A draw's side of a textured vertex shader: the units it samples, the forms the captured
 * textures give them, a variant per form and the words that reach the constant block. Fake
 * textures stand for the capture, whose results the Mesa-side capture fixtures check. */
static void vertex_texel_bias(void);
static void vertex_texture_draw(void)
{
    static struct poulsback_fragment_texture t[SGX535_VERTEX_SAMPLERS];
    static uint32_t out[SGX535_VERTEX_CONSTANTS];
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS], other[SGX535_VERTEX_SAMPLERS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    const struct poulsback_frame_gpu_program *first, *second, *third;
    struct poulsback_vertex_shader *vs;
    const struct sgx535_vertex_nir_program *p;
    const char *refusal = NULL;
    uint32_t mask_slot, words, textures = 0;
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    shader = texture_shader(TEX_TWO_UNITS);
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    CHECK(vs && !refusal);
    ralloc_free(shader);
    CHECK(poulsback_vertex_shader_samplers(vs) == (1u << 2 | 1u << 7));
    /* unit 2 reads a four-byte texel as it is, unit 7 a one-byte texel as red with 0 and 1 */
    t[2].form.result = SGX535_FS_RESULT_U8X4;
    t[7].form.result = SGX535_FS_RESULT_U8;
    t[7].form.swizzle[0] = SGX535_FS_SWIZZLE_R;
    t[7].form.swizzle[1] = SGX535_FS_SWIZZLE_ZERO;
    t[7].form.swizzle[2] = SGX535_FS_SWIZZLE_ZERO;
    t[7].form.swizzle[3] = SGX535_FS_SWIZZLE_ONE;
    t[5].form.result = SGX535_FS_RESULT_U88; /* a unit the shader does not sample */
    for (unsigned u = 0; u < SGX535_VERTEX_SAMPLERS; ++u)
        for (unsigned w = 0; w < 3u; ++w)
            t[u].words.word[w] = 0x10000u * (u + 1u) + 0x100u * (w + 1u);
    poulsback_vertex_forms(poulsback_vertex_shader_samplers(vs), t, forms);
    for (unsigned u = 0; u < SGX535_VERTEX_SAMPLERS; ++u) {
        const bool used = u == 2u || u == 7u;
        CHECK(forms[u].texel == (u == 2u   ? SGX535_VERTEX_TEXEL_U8X4
                                 : u == 7u ? SGX535_VERTEX_TEXEL_U8
                                           : 0u));
        for (unsigned c = 0; c < 4u; ++c)
            CHECK(forms[u].swizzle[c] == (used ? t[u].form.swizzle[c] : 0u));
    }
    /* the program links for forms only; a link that fails is not kept as a variant */
    uint64_t links[4][2];
    compile_counts(links[0]);
    CHECK(!poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, NULL, NULL));
    compile_counts(links[1]);
    first = poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL);
    CHECK(first && first->instruction_count && first->samplers == (1u << 2 | 1u << 7));
    compile_counts(links[2]);
    CHECK(poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL) == first);
    CHECK(!poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, NULL, NULL));
    compile_counts(links[3]);
    /* in the run metrics each link attempt is one, the one that fails too; a layout that has
     * its variant, or is known to fail, links nothing */
    CHECK(links[1][1] == links[0][1] + 1u && links[2][1] == links[1][1] + 1u &&
          links[3][1] == links[2][1] && links[3][0] == links[0][0]);
    compile_counts_end();
    /* another form of a sampled unit is another variant */
    memcpy(other, forms, sizeof(other));
    other[7].swizzle[1] = SGX535_FS_SWIZZLE_ONE;
    second = poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, other, NULL);
    CHECK(second && second != first && second->id != first->id);
    memcpy(other, forms, sizeof(other));
    other[2].texel = SGX535_VERTEX_TEXEL_U88;
    third = poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, other, NULL);
    CHECK(third && third != first && third != second && third->id != first->id &&
          third->id != second->id);
    CHECK(poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL) == first);
    /* the constant block: the program's literals as before, the sampler words from the textures */
    p = program_ir(vs);
    words = poulsback_vertex_shader_constants(vs, "", 0, VERTEX_ROUNDS, out, &mask_slot);
    CHECK(words == p->constant_count);
    for (uint32_t k = 0; k < words; ++k)
        if (p->constant[k].kind == SGX535_VERTEX_TEXTURE) {
            CHECK(out[k] == 0u);
            textures++;
        }
    /* the BOs of the sampled units, once each in unit order (the draw's list for the job): units
     * 2 and 7 on one BO make one, another BO two, and a unit the shader does not sample none */
    {
        uint32_t bos[POULSBACK_FRAME_VERTEX_TEXTURES];
        const uint32_t sampled = poulsback_vertex_shader_samplers(vs);
        t[2].handle = t[7].handle = 41, t[5].handle = 99;
        CHECK(poulsback_vertex_texture_bos(sampled, t, bos) == 1 && bos[0] == 41);
        t[7].handle = 42;
        CHECK(poulsback_vertex_texture_bos(sampled, t, bos) == 2 && bos[0] == 41 && bos[1] == 42);
        t[2].handle = 42;
        CHECK(poulsback_vertex_texture_bos(sampled, t, bos) == 1 && bos[0] == 42);
        CHECK(!poulsback_vertex_texture_bos(0, t, bos));
    }
    poulsback_vertex_shader_textures(vs, t, out);
    CHECK(textures == 6u);
    for (uint32_t k = 0; k < words; ++k) {
        const struct sgx535_vertex_constant *c = &p->constant[k];
        if (c->kind == SGX535_VERTEX_TEXTURE)
            CHECK(out[k] == t[c->value >> 2].words.word[c->value & 3u]);
        else
            CHECK(out[k] == (c->kind == SGX535_VERTEX_LITERAL ? c->value : 0u));
    }
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}

/* A skinned mesh's bone matrices in an RGBA32F texture, as three.js reads them (texture2D in the
 * vertex shader, NEAREST, CLAMP_TO_EDGE): four texels of one unit per bone. The form reads four
 * F32 planes per texel (sgx535_vertex_nir_texture): sixteen reads of the unit's plane words,
 * which the draw fills from the capture (the plane step on word 2), and each channel a plane's
 * dword. */
static void vertex_texture_float_bones(void)
{
    static struct poulsback_fragment_texture t[SGX535_VERTEX_SAMPLERS];
    static uint32_t out[SGX535_VERTEX_CONSTANTS];
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    const char *refusal = NULL;
    uint32_t mask_slot, planes = 0;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "bones");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    nir_def *v = nir_load_var(&b, in), *sum = nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f);
    for (unsigned row = 0; row < 4u; ++row) {
        nir_def *uv = nir_vec2(&b, nir_fadd_imm(&b, nir_channel(&b, v, 0), 0.25 * row),
                               nir_channel(&b, v, 1));
        sum = nir_fadd(&b, sum, &texture_lod(&b, 1, uv, nir_imm_float(&b, 0.0f))->def);
    }
    nir_store_var(&b, pos, sum, 0xf);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal && poulsback_vertex_shader_samplers(vs) == 2u);
    t[1].form.result = SGX535_FS_RESULT_F32X4;
    t[1].plane_bytes = 0x4000u;
    for (unsigned w = 0; w < 3u; ++w)
        t[1].words.word[w] = 0x1000u * (w + 1u);
    poulsback_vertex_forms(2u, t, forms);
    CHECK(forms[1].texel == SGX535_VERTEX_TEXEL_F32X4 && forms[1].expand && !forms[1].linear);
    const struct poulsback_frame_gpu_program *program =
        poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL);
    CHECK(program && program->samplers == 2u && !program->uniform);
    {
        unsigned dims[32];
        CHECK(smp_dims(program->words, program->instruction_count, dims, 32) == 16u);
    }
    const struct sgx535_vertex_nir_program *p = program_ir(vs);
    const uint32_t words =
        poulsback_vertex_shader_constants(vs, "", 0, VERTEX_ROUNDS, out, &mask_slot);
    CHECK(words == p->constant_count && poulsback_vertex_shader_textures(vs, t, out));
    for (uint32_t k = 0; k < words; ++k) {
        const uint32_t kind = p->constant[k].value >> 16, value = p->constant[k].value & 0xffffu;
        if (p->constant[k].kind != SGX535_VERTEX_STATE)
            continue;
        CHECK(kind == SGX535_FS_CONSTANT_TEXTURE && value >> 4 == 1u);
        CHECK(out[k] == t[1].words.word[value & 3u] +
                            ((value & 3u) == 2u ? (value >> 2 & 3u) * 0x4000u : 0u));
        planes |= 1u << (value >> 2 & 3u);
    }
    CHECK(planes == 15u);
    /* a unit's capture without the plane words it names is a draw error, not a wrong read */
    t[1].plane_bytes = 0;
    CHECK(!poulsback_vertex_shader_textures(vs, t, out));
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}

/* Such a texture beside UNIFORMS dwords of uniforms, as a lit skinned vertex has. With more than 111
 * the four planes' words do not fit SA beside them: the plain layout then reads some uniforms from
 * the draw's copy. Only that one does, for a draw asks for the others first, and a form of one
 * plane needs none of it. */
static void vertex_texture_full_table(void)
{
    static struct poulsback_fragment_texture t[SGX535_VERTEX_SAMPLERS];
    static uint32_t out[SGX535_VERTEX_CONSTANTS];
    static float cb0[128];
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    const struct poulsback_vertex_bias bias = {.word = {{1u}}};
    memset(components, 4, sizeof(components));
    for (unsigned w = 0; w < ARRAY_SIZE(cb0); w++)
        cb0[w] = 0.5f + (float)w;
    glsl_type_singleton_init_or_ref();
    for (unsigned uniforms = 110; uniforms <= 120u; uniforms += 5u) {
        const bool full = uniforms > 111u;
        const char *refusal = NULL;
        uint32_t mask_slot;
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "full-table");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in"),
                     *pos =
                         nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos"),
                     *var =
                         nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "var");
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        var->data.location = VARYING_SLOT_VAR0;
        nir_def *v = nir_load_var(&b, in), *sum = nir_channel(&b, v, 0);
        for (unsigned w = 0; w < uniforms; ++w)
            sum = nir_fadd(&b, sum,
                           nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = (int)w,
                                            .range = 1, .dest_type = nir_type_float32));
        nir_store_var(&b, pos,
                      &texture_lod(&b, 1, nir_channels(&b, v, 3), nir_imm_float(&b, 0.0f))->def,
                      0xf);
        nir_store_var(&b, var, nir_vec4(&b, sum, sum, sum, sum), 0xf);
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
        ralloc_free(b.shader);
        CHECK(vs && !refusal && !vs->ir.cb0_words);
        t[1].plane_bytes = 0x4000u;
        t[1].form.result = SGX535_FS_RESULT_F32;
        poulsback_vertex_forms(2u, t, forms);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL) &&
              !program_ir(vs)->cb0_words);
        t[1].form.result = SGX535_FS_RESULT_F32X4;
        poulsback_vertex_forms(2u, t, forms);
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, &bias) ==
              full);
        const struct poulsback_frame_gpu_program *program =
            poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL);
        CHECK(program);
        if (!program) {
            poulsback_vertex_shader_destroy(vs);
            continue;
        }
        /* draws that take turns with several refused layouts link none of them again */
        for (unsigned n = 0; full && n < 9u; n++) {
            const struct poulsback_vertex_bias turn = {.word = {{1u, n % 3u & 1u, n % 3u >> 1}}};
            CHECK(
                !poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, &turn) &&
                poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL) ==
                    program &&
                refused_layouts(vs) == (n < 3u ? n + 1u : 3u));
        }
        unsigned dims[8];
        CHECK(smp_dims(program->words, program->instruction_count, dims, 8) == 4u);
        const struct sgx535_vertex_nir_program *p = program_ir(vs);
        CHECK(!!p->cb0_words == full);
        const uint32_t words =
            poulsback_vertex_shader_constants(vs, cb0, sizeof(cb0), VERTEX_ROUNDS, out, &mask_slot);
        CHECK(words == p->constant_count && !!mask_slot == full &&
              poulsback_vertex_shader_textures(vs, t, out));
        for (uint32_t k = 0; k < words; k++)
            CHECK(p->constant[k].kind != SGX535_VERTEX_WORD ||
                  !memcmp(&out[k], &cb0[p->constant[k].value], sizeof(out[k])));
        /* a constant buffer that ends before a fetched dword is refused as for an SA one */
        CHECK(!full || !poulsback_vertex_shader_constants(vs, cb0, 4u * p->cb0_words - 4u,
                                                          VERTEX_ROUNDS, out, &mask_slot));
        poulsback_vertex_shader_destroy(vs);
    }
    glsl_type_singleton_decref();
}

/* The box route's vertex side (docs/internals/mesa/resources.md#npot-repeat-inside-the-box): a copy of an
 * input's s and t is that input's (poulsback_vertex_shader_tc_input), a scaled copy is not; the
 * biased layout adds 1/(128 w) and 1/(128 h) to the copy alone, as two words the draw's constant
 * block carries (another skin size is the same program), the C model's run of its IR
 * gives s + bias and t + bias with p and q and the scaled output unchanged, and the unbiased
 * layout stays its own variant. */
static void vertex_texel_bias(void)
{
    static uint32_t out[SGX535_VERTEX_CONSTANTS];
    static float varying[SGX535_VERTEX_NIR_OUTPUTS][4];
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "ff-texcoord");
    nir_variable *in[2], *pos, *tex0, *tex1;
    for (unsigned k = 0; k < 2u; k++) {
        in[k] = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        in[k]->data.location = VERT_ATTRIB_GENERIC0 + k;
    }
    pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    tex0 = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex0");
    tex1 = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex1");
    pos->data.location = VARYING_SLOT_POS;
    tex0->data.location = VARYING_SLOT_TEX0;
    tex1->data.location = VARYING_SLOT_TEX1;
    nir_def *st = nir_load_var(&b, in[1]);
    nir_store_var(&b, pos, nir_load_var(&b, in[0]), 0xf);
    nir_store_var(&b, tex0, st, 0xf);
    nir_store_var(&b, tex1, nir_fmul_imm(&b, st, 2.0), 0xf);
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal);
    if (!vs)
        return;
    const int input = poulsback_vertex_shader_tc_input(vs, VARYING_SLOT_TEX0);
    CHECK(input >= 0 && input < 2 &&
          poulsback_vertex_shader_tc_input(vs, VARYING_SLOT_TEX1) == -1 &&
          poulsback_vertex_shader_tc_input(vs, VARYING_SLOT_VAR0) == -1);
    if (input < 0) {
        poulsback_vertex_shader_destroy(vs);
        return;
    }
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    const struct sgx535_vertex_tc tc[2] = {{VARYING_SLOT_TEX0, 4, 0}, {VARYING_SLOT_TEX1, 4, 0}};
    uint64_t links[4][2];
    compile_counts(links[0]);
    const struct poulsback_frame_gpu_program *plain =
        poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, NULL);
    CHECK(plain);
    compile_counts(links[1]);
    const uint32_t constants = program_ir(vs)->constant_count;
    const float x = 1.0f / (128.0f * 296.0f), y = 1.0f / (128.0f * 194.0f);
    struct poulsback_vertex_bias bias = {0};
    memcpy(&bias.word[0][0], &x, 4);
    memcpy(&bias.word[0][1], &y, 4);
    const struct poulsback_frame_gpu_program *biased =
        poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &bias);
    CHECK(biased && biased != plain && biased->id != plain->id && plain->uniform &&
          !biased->uniform && program_ir(vs)->constant_count == constants + 2u);
    /* the cost of a biased coordinate: at most its two MADs per vertex */
    CHECK(biased && biased->instruction_count >= plain->instruction_count &&
          biased->instruction_count <= plain->instruction_count + 2u);
    compile_counts(links[2]);
    /* s and t at the first and last texel centres of a 296 x 194 skin, as Quake computes them; a
     * second skin size (264 x 194) is the same program with its own constant words */
    for (unsigned skin = 0; skin < 2; skin++) {
        const float w = skin ? 264.0f : 296.0f, bx = 1.0f / (128.0f * w);
        memcpy(&bias.word[0][0], &bx, 4);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &bias) ==
              biased);
        uint32_t mask_slot = 0;
        const uint32_t count =
            poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot);
        CHECK(count == constants + 2u && out[constants] == bias.word[0][0] &&
              out[constants + 1u] == bias.word[0][1]);
        const float s = (0.0f + 0.5f) / w, t = (193.0f + 0.5f) / 194.0f;
        struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
        r.attribute[4 * input] = s, r.attribute[4 * input + 1] = t;
        r.attribute[4 * input + 2] = 0.25f;
        float position[4];
        vertex_run(program_ir(vs), &r, position, varying);
        for (uint32_t o = 0; o < program_ir(vs)->output_count; o++) {
            const uint16_t location = program_ir(vs)->output[o].location;
            if (location == VARYING_SLOT_TEX0)
                CHECK(varying[o][0] == s + bx && varying[o][1] == t + y && varying[o][2] == 0.25f &&
                      varying[o][3] == 1.0f);
            else if (location == VARYING_SLOT_TEX1)
                CHECK(varying[o][0] == 2.0f * s && varying[o][1] == 2.0f * t);
        }
    }
    CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &bias) == biased &&
          poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, NULL) == plain &&
          program_ir(vs)->constant_count == constants);
    /* draws with and without a bias in turn: each has its own program and words, whichever way the
     * draw without one says so (NULL, or words all zero) */
    for (unsigned k = 0; k < 6; k++) {
        const struct poulsback_vertex_bias zero = {0};
        const float turn = 1.0f / (128.0f * (float)(65u + k));
        uint32_t mask_slot = 0;
        memcpy(&bias.word[0][0], &turn, 4);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &bias) ==
              biased);
        CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot) ==
                  constants + 2u &&
              out[constants] == bias.word[0][0] && out[constants + 1u] == bias.word[0][1]);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL,
                                                     k & 1u ? &zero : NULL) == plain);
        CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot) ==
              constants);
    }
    /* each layout's link is one attempt in the run metrics; a layout that has its variant, the
     * other skin size too, links nothing; and no fragment body compiled here */
    compile_counts(links[3]);
    CHECK(links[1][1] == links[0][1] + 1u && links[2][1] == links[1][1] + 1u &&
          links[3][1] == links[2][1] && links[3][0] == links[0][0]);
    compile_counts_end();
    /* a coordinate pair packed into p and q (docs/internals/mesa/resources.md#linear-coordinate-bias): its own
     * layout, four words, p + bias and q + bias */
    const float z = 1.0f / (128.0f * 100.0f), w = 1.0f / (128.0f * 50.0f);
    memcpy(&bias.word[0][2], &z, 4);
    memcpy(&bias.word[0][3], &w, 4);
    const struct poulsback_frame_gpu_program *packed =
        poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &bias);
    CHECK(packed && packed != biased && program_ir(vs)->constant_count == constants + 4u);
    if (packed) {
        uint32_t mask_slot = 0;
        const uint32_t count =
            poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot);
        CHECK(count == constants + 4u && out[constants + 2u] == bias.word[0][2] &&
              out[constants + 3u] == bias.word[0][3]);
        struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
        r.attribute[4 * input + 2] = 0.25f;
        float position[4];
        vertex_run(program_ir(vs), &r, position, varying);
        for (uint32_t o = 0; o < program_ir(vs)->output_count; o++)
            if (program_ir(vs)->output[o].location == VARYING_SLOT_TEX0)
                CHECK(varying[o][2] == 0.25f + z && varying[o][3] == 1.0f + w);
    }
    /* the same output at two slots, s and t and (SGX535_VERTEX_FROM_Z) z and w: each slot's words
     * are its first two components', and each reaches its own component of the output */
    {
        const struct sgx535_vertex_tc split[2] = {{VARYING_SLOT_TEX0, 2, 0},
                                                  {VARYING_SLOT_TEX0 | SGX535_VERTEX_FROM_Z, 2, 0}};
        struct poulsback_vertex_bias words = {0};
        const float own[4] = {x, y, z, w};
        memcpy(words.word[0], own, 8);
        memcpy(words.word[1], own + 2, 8);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, split, 2, 0, NULL, &words) &&
              program_ir(vs)->constant_count == constants + 4u);
        uint32_t mask_slot = 0;
        CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot) ==
              constants + 4u);
        struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
        r.attribute[4 * input] = 0.75f, r.attribute[4 * input + 1] = 0.5f;
        r.attribute[4 * input + 2] = 0.25f;
        float position[4];
        unsigned seen = 0;
        vertex_run(program_ir(vs), &r, position, varying);
        for (uint32_t o = 0; o < program_ir(vs)->output_count; o++)
            if (program_ir(vs)->output[o].location == VARYING_SLOT_TEX0) {
                seen++;
                CHECK(varying[o][0] == 0.75f + x && varying[o][1] == 0.5f + y &&
                      varying[o][2] == 0.25f + z && varying[o][3] == 1.0f + w);
            }
        CHECK(seen == 1);
    }
    /* two such slots in one layout, TEX0's z and w and TEX1's: each keeps its own words */
    {
        const struct sgx535_vertex_tc both[2] = {{VARYING_SLOT_TEX0 | SGX535_VERTEX_FROM_Z, 2, 0},
                                                 {VARYING_SLOT_TEX1 | SGX535_VERTEX_FROM_Z, 2, 0}};
        struct poulsback_vertex_bias words = {0};
        const float own[4] = {x, y, z, w};
        memcpy(words.word[0], own, 8);
        memcpy(words.word[1], own + 2, 8);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, both, 2, 0, NULL, &words));
        uint32_t mask_slot = 0;
        CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot) ==
              constants + 4u);
        struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
        r.attribute[4 * input + 2] = 0.25f;
        float position[4];
        unsigned seen = 0;
        vertex_run(program_ir(vs), &r, position, varying);
        for (uint32_t o = 0; o < program_ir(vs)->output_count; o++) {
            const uint16_t location = program_ir(vs)->output[o].location;
            if (location != VARYING_SLOT_TEX0 && location != VARYING_SLOT_TEX1)
                continue;
            const bool second = location == VARYING_SLOT_TEX1;
            seen++;
            CHECK(varying[o][2] == (second ? 0.5f + z : 0.25f + x) &&
                  varying[o][3] == (second ? 2.0f + w : 1.0f + y));
        }
        CHECK(seen == 2);
    }
    /* a coordinate scaled in place, as a container's within one period: one program whichever of its
     * words are zero, and the instructions of both words */
    {
        struct poulsback_vertex_bias words = {.scaled = 1u};
        const float factor[2] = {0.78125f, 0.875f};
        const struct poulsback_frame_gpu_program *all = NULL;
        memcpy(words.scale[0], factor, 8);
        for (unsigned k = 0; k < 4u; k++) {
            const float own[2] = {k & 1u ? 0.0f : 0.25f, k & 2u ? 0.0f : 0.125f};
            uint32_t mask_slot = 0;
            memcpy(words.word[0], own, 8);
            const struct poulsback_frame_gpu_program *mapped =
                poulsback_vertex_shader_program_biased(vs, components, tc, 2, 0, NULL, &words);
            CHECK(mapped && (!k || mapped == all));
            all = mapped;
            CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot) ==
                  constants + 4u);
            struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
            r.attribute[4 * input] = 0.75f, r.attribute[4 * input + 1] = 0.5f;
            float position[4];
            vertex_run(program_ir(vs), &r, position, varying);
            for (uint32_t o = 0; o < program_ir(vs)->output_count; o++)
                if (program_ir(vs)->output[o].location == VARYING_SLOT_TEX0)
                    CHECK(varying[o][0] == 0.75f * factor[0] + own[0] &&
                          varying[o][1] == 0.5f * factor[1] + own[1]);
        }
    }
    /* coordinates of their own (docs/internals/mesa/resources.md#coordinates-of-their-own): TEX0
     * at two slots, the first biased in place, the second (SGX535_VERTEX_TWIN) on its own copy
     * of the output as the program made it, scaled and biased by its own words: s * 0.5 + b,
     * t * 0.25 + b, untouched by the first slot's words; without words the twin links TEX0's */
    {
        const struct sgx535_vertex_tc twin[2] = {{VARYING_SLOT_TEX0, 2, 0},
                                                 {VARYING_SLOT_TEX0 | SGX535_VERTEX_TWIN, 2, 0}};
        const float own[4] = {1.0f / 1024.0f, 1.0f / 512.0f, 1.0f / 256.0f, 1.0f / 128.0f},
                    factor[2] = {0.5f, 0.25f};
        struct poulsback_vertex_bias words = {.scaled = 2u};
        memcpy(words.word[0], own, 8);
        memcpy(words.word[1], own + 2, 8);
        memcpy(words.scale[1], factor, 8);
        const struct poulsback_frame_gpu_program *twinned =
            poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, NULL, &words);
        CHECK(twinned && program_ir(vs)->constant_count == constants + 6u);
        if (twinned) {
            uint32_t mask_slot = 0;
            const uint32_t count =
                poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot);
            CHECK(count == constants + 6u);
            struct vertex_run r = {.attribute = {1, 2, 3, 1, 1, 2, 3, 1}, .sa = out};
            r.attribute[4 * input] = 0.75f, r.attribute[4 * input + 1] = 0.5f;
            float position[4];
            unsigned seen = 0;
            vertex_run(program_ir(vs), &r, position, varying);
            for (uint32_t o = 0; o < program_ir(vs)->output_count; o++) {
                const uint16_t location = program_ir(vs)->output[o].location;
                if (location == VARYING_SLOT_TEX0) {
                    seen |= 1u;
                    CHECK(varying[o][0] == 0.75f + own[0] && varying[o][1] == 0.5f + own[1]);
                } else if (location == (SGX535_VERTEX_TWIN | 1u)) {
                    seen |= 2u;
                    CHECK(varying[o][0] == 0.75f * 0.5f + own[2] &&
                          varying[o][1] == 0.5f * 0.25f + own[3]);
                }
            }
            CHECK(seen == 3u);
            /* other scale words: the same program, the draw's constants */
            const float other = 0.125f;
            memcpy(&words.scale[1][0], &other, 4);
            CHECK(poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, NULL,
                                                         &words) == twinned);
            poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out, &mask_slot);
            bool found = false;
            for (uint32_t k = constants; k < constants + 6u; k++)
                found |= out[k] == words.scale[1][0];
            CHECK(found);
            /* a scale without a bias, linked and then found again with another factor */
            for (unsigned k = 0; k < 3; k++) {
                struct poulsback_vertex_bias alone = {.scaled = 2u};
                const float factors[2] = {0.5f / (float)(k + 1u), 0.75f};
                memcpy(alone.scale[1], factors, 8);
                CHECK(poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, NULL,
                                                             &alone));
                CHECK(poulsback_vertex_shader_constants(vs, NULL, 0, VERTEX_ROUNDS, out,
                                                        &mask_slot) == constants + 2u);
                CHECK(out[constants] == alone.scale[1][0] &&
                      out[constants + 1u] == alone.scale[1][1]);
            }
        }
        CHECK(poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, NULL, NULL));
    }
    poulsback_vertex_shader_destroy(vs);
}
/* glDrawTex (st_cb_drawtex.c): st's pass-through vertex program writes the texture coordinate at
 * TEX0 under the screen's tgsi_texcoord (VAR0 without it), and the fixed-function fragment program
 * reads unit 0 at TEX0. The TEX0 writer feeds that slot with its input; the VAR0 writer leaves it
 * unwritten (GL's default (0, 0, 0, 1), one texel) and links to other words; the two programs
 * differ only in the slot's name: each linked at its own slot gives the same words. */
static struct poulsback_vertex_shader *drawtex_vertex(unsigned slot)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "drawtex");
    nir_def *zero = nir_imm_int(&b, 0);
    static const unsigned inputs[2] = {VERT_ATTRIB_POS, VERT_ATTRIB_GENERIC0};
    const unsigned outputs[2] = {VARYING_SLOT_POS, slot};
    for (unsigned k = 0; k < 2u; k++)
        nir_store_output(&b,
                         nir_load_input(&b, 4, 32, zero, .base = k, .dest_type = nir_type_float32,
                                        .io_semantics.location = inputs[k]),
                         zero, .write_mask = 0xf, .src_type = nir_type_float32,
                         .io_semantics.location = outputs[k]);
    b.shader->info.io_lowered = true;
    nir_shader_gather_info(b.shader, b.impl);
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal);
    return vs;
}
static void drawtex_texcoord(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "ff-drawtex");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_store_output(&b, unit_texel(&b, bary, 0, VARYING_SLOT_TEX0), nir_imm_int(&b, 0),
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &why);
    ralloc_free(b.shader);
    CHECK(f && !why);
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    CHECK(poulsback_fragment_tcs(f, tc) == 1u && tc[0].location == VARYING_SLOT_TEX0);
    poulsback_fragment_destroy(f);
    struct poulsback_vertex_shader *tex = drawtex_vertex(VARYING_SLOT_TEX0),
                                   *var = drawtex_vertex(VARYING_SLOT_VAR0);
    CHECK(poulsback_vertex_shader_tc_input(tex, VARYING_SLOT_TEX0) >= 0 &&
          poulsback_vertex_shader_tc_input(var, VARYING_SLOT_TEX0) == -1 &&
          poulsback_vertex_shader_tc_input(var, VARYING_SLOT_VAR0) ==
              poulsback_vertex_shader_tc_input(tex, VARYING_SLOT_TEX0));
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    const struct sgx535_vertex_tc at_var = {VARYING_SLOT_VAR0, tc[0].components, 0};
    const struct poulsback_frame_gpu_program *linked, *renamed, *unwritten;
    linked = poulsback_vertex_shader_program_biased(tex, components, tc, 1, 0, NULL, NULL);
    renamed = poulsback_vertex_shader_program_biased(var, components, &at_var, 1, 0, NULL, NULL);
    unwritten = poulsback_vertex_shader_program_biased(var, components, tc, 1, 0, NULL, NULL);
    CHECK(linked && renamed && unwritten);
    CHECK(linked->instruction_count == renamed->instruction_count &&
          !memcmp(linked->words, renamed->words, linked->instruction_count * 8u));
    CHECK(unwritten->instruction_count != linked->instruction_count ||
          memcmp(unwritten->words, linked->words, linked->instruction_count * 8u));
    poulsback_vertex_shader_destroy(tex);
    poulsback_vertex_shader_destroy(var);
}
/* A cube read in a draw: the shader's units include the cube's, its program is an smp3d (three
 * coordinates) beside the 2D read's smp2d, the unit's words reach the constant block like a 2D
 * unit's, and a cube is a variant by the unit's form. */
static void vertex_texture_cube_draw(void)
{
    static struct poulsback_fragment_texture t[SGX535_VERTEX_SAMPLERS];
    static uint32_t out[SGX535_VERTEX_CONSTANTS];
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS], other[SGX535_VERTEX_SAMPLERS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc = {VARYING_SLOT_VAR0, 4, 0};
    const struct poulsback_frame_gpu_program *first, *second;
    struct poulsback_vertex_shader *vs;
    const struct sgx535_vertex_nir_program *p;
    const char *refusal = NULL;
    unsigned dims[8], textures = 0;
    uint32_t words, mask_slot;
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    shader = texture_shader(TEX_CUBE_MIXED);
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    CHECK(vs && !refusal);
    ralloc_free(shader);
    CHECK(poulsback_vertex_shader_samplers(vs) == (1u << 2 | 1u << 4));
    t[2].form.result = SGX535_FS_RESULT_U8X4;
    t[4].form.result = SGX535_FS_RESULT_U8X4;
    for (unsigned u = 0; u < SGX535_VERTEX_SAMPLERS; ++u)
        for (unsigned w = 0; w < 3u; ++w)
            t[u].words.word[w] = 0x10000u * (u + 1u) + 0x100u * (w + 1u);
    poulsback_vertex_forms(poulsback_vertex_shader_samplers(vs), t, forms);
    first = poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL);
    CHECK(first && first->samplers == (1u << 2 | 1u << 4));
    /* smp3d, smp2d, smp3d: CDIM 2, 1, 2 */
    CHECK(smp_dims(first->words, first->instruction_count, dims, 8) == 3u && dims[0] == 3u &&
          dims[1] == 2u && dims[2] == 3u);
    /* another form of the cube's unit is another variant, of the same shape */
    memcpy(other, forms, sizeof(other));
    other[4].swizzle[0] = SGX535_FS_SWIZZLE_B;
    second = poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, other, NULL);
    CHECK(second && second != first && second->id != first->id);
    CHECK(smp_dims(second->words, second->instruction_count, dims, 8) == 3u && dims[0] == 3u &&
          dims[1] == 2u && dims[2] == 3u);
    CHECK(poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, forms, NULL) == first);
    /* the constant block takes the cube unit's three words from its texture, as the 2D unit's */
    p = program_ir(vs);
    words = poulsback_vertex_shader_constants(vs, "", 0, VERTEX_ROUNDS, out, &mask_slot);
    CHECK(words == p->constant_count);
    poulsback_vertex_shader_textures(vs, t, out);
    for (uint32_t k = 0; k < words; ++k)
        if (p->constant[k].kind == SGX535_VERTEX_TEXTURE) {
            CHECK((p->constant[k].value >> 2 == 2u || p->constant[k].value >> 2 == 4u) &&
                  out[k] == t[p->constant[k].value >> 2].words.word[p->constant[k].value & 3u]);
            textures++;
        }
    CHECK(textures == 6u);
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}

/* gl_PointSize: the hardware draws the size it is given, so create_vs (the real hook, as st calls
 * it) holds every store to the advertised range, POULSBACK_POINT_SIZE_MIN to _MAX, once. The
 * shaders are st's shape, IO as intrinsics: a program that stores its own size (an attribute),
 * the same program after st's lowering of the state size (a store of the uniform vec3 size, min,
 * max, clamped, after the program's own), and a program without the output. The programs run on
 * the IR model; a point draw's link carries the clamp, and a draw of other primitives, which
 * links no point size, costs nothing for it. */
enum point_form { POINT_NONE, POINT_PROGRAM, POINT_STATE };
static nir_shader *point_size_shader(enum point_form form)
{
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "point-size");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *v = nir_load_input(&b, 4, 32, zero, .base = 0, .dest_type = nir_type_float32,
                                .io_semantics.location = VERT_ATTRIB_GENERIC0);
    nir_store_output(&b, v, zero, .write_mask = 0xf, .src_type = nir_type_float32,
                     .io_semantics.location = VARYING_SLOT_POS);
    if (form != POINT_NONE)
        nir_store_output(&b, nir_channel(&b, v, 0), zero, .write_mask = 1,
                         .src_type = nir_type_float32, .io_semantics.location = VARYING_SLOT_PSIZ);
    if (form == POINT_STATE) {
        nir_def *state =
            nir_load_uniform(&b, 3, 32, zero, .base = 0, .range = 3, .dest_type = nir_type_float32);
        nir_store_output(&b,
                         nir_fclamp(&b, nir_channel(&b, state, 0), nir_channel(&b, state, 1),
                                    nir_channel(&b, state, 2)),
                         zero, .write_mask = 1, .src_type = nir_type_float32,
                         .io_semantics.location = VARYING_SLOT_PSIZ);
    }
    b.shader->info.io_lowered = true;
    nir_shader_gather_info(b.shader, b.impl);
    return b.shader;
}
/* The vertex shader CSO create_vs makes of SHADER, which it takes. */
static struct state *point_size_create(struct poulsback_context *c, nir_shader *shader)
{
    static struct pipe_screen screen;
    struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR, .ir.nir = shader};
    struct state *s;
    memset(c, 0, sizeof(*c));
    list_inithead(&c->states);
    poulsback_context_state_init(c);
    c->base.screen = &screen;
    s = c->base.create_vs_state(&c->base, &ps);
    CHECK(s && !c->error && s->kind == VS && s->u.vs.gpu);
    return s;
}
/* The size the program gives a vertex whose attribute is X and whose state size is STATE. */
static float point_size_run(const struct sgx535_vertex_nir_program *p, float x,
                            const float state[3])
{
    static float varying[SGX535_VERTEX_NIR_OUTPUTS][4];
    struct vertex_run r = {0};
    float position[4];
    memcpy(r.uniform, state, 3u * sizeof(*state));
    for (unsigned k = 0; k < 16u; ++k)
        r.attribute[k] = x;
    vertex_run(p, &r, position, varying);
    for (unsigned k = 0; k < p->output_count; ++k)
        if (p->output[k].location == VARYING_SLOT_PSIZ) {
            CHECK(p->output[k].written == 1u);
            return varying[k][0];
        }
    CHECK(!"the point size output");
    return 0.0f;
}
static bool has_output(const struct sgx535_vertex_nir_program *p, unsigned location)
{
    for (unsigned k = 0; k < p->output_count; ++k)
        if (p->output[k].location == location)
            return true;
    return false;
}
/* The instructions of the program for a draw of points (the size is a linked output) or of
 * anything else. */
static uint32_t point_size_link(struct poulsback_vertex_shader *gpu, bool points)
{
    static const struct sgx535_vertex_tc size = {SGX535_VERTEX_POINT_SIZE, 1, 0};
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct poulsback_frame_gpu_program *g;
    memset(components, 4, sizeof(components));
    g = poulsback_vertex_shader_program_biased(gpu, components, points ? &size : NULL,
                                               points ? 1u : 0u, 0, NULL, NULL);
    CHECK(g);
    return g->instruction_count;
}
static void vertex_point_size(void)
{
    static struct poulsback_context c;
    /* sizes below, inside and above the range, fractions as written, and a negative one */
    static const float size[] = {0.001f, 0.5f,  1.0f,  3.0f,  3.5f, 14.5f,
                                 16.0f,  16.5f, 20.0f, 40.0f, -2.0f};
    static const float held[] = {1.0f,  1.0f,  1.0f,  3.0f,  3.5f, 14.5f,
                                 16.0f, 16.0f, 16.0f, 16.0f, 1.0f};
    static const float state3[3] = {3.0f, 1.0f, 16.0f};
    static const float state40[3] = {40.0f, 1.0f, 16.0f}; /* past what st's own clamp passes */
    const struct sgx535_vertex_nir_program *p;
    struct poulsback_vertex_shader *raw;
    struct state *s;
    const char *refusal;
    nir_shader *shader;
    glsl_type_singleton_init_or_ref();
    CHECK(POULSBACK_POINT_SIZE_MIN == 1.0f && POULSBACK_POINT_SIZE_MAX == 16.0f);

    /* the program's own size: held to the range, once (one MAX and one MIN), a size inside the
     * range as written; the same shader read without the clamp has neither */
    shader = point_size_shader(POINT_PROGRAM);
    raw = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    CHECK(raw && !vertex_ops(&raw->ir, SGX535_VERTEX_MAX) &&
          !vertex_ops(&raw->ir, SGX535_VERTEX_MIN));
    s = point_size_create(&c, shader);
    p = &s->u.vs.gpu->ir;
    CHECK(vertex_ops(p, SGX535_VERTEX_MAX) == 1u && vertex_ops(p, SGX535_VERTEX_MIN) == 1u);
    for (unsigned k = 0; k < ARRAY_SIZE(size); ++k) {
        CHECK(point_size_run(&raw->ir, size[k], state3) == size[k]);
        CHECK(point_size_run(p, size[k], state3) == held[k]);
    }
    /* a point draw links the clamp; a draw of other primitives links no size, so its program
     * is the unclamped one's */
    CHECK(point_size_link(s->u.vs.gpu, true) > point_size_link(s->u.vs.gpu, false));
    /* and behind all ten coordinates of a fragment program */
    {
        struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS] = {{0}};
        uint8_t components[SGX535_VERTEX_INPUTS];
        memset(components, 4, sizeof(components));
        for (unsigned t = 0; t < SGX535_VERTEX_TCS; ++t)
            tc[t] = (struct sgx535_vertex_tc){(uint16_t)(VARYING_SLOT_VAR0 + t), 2, 0};
        tc[SGX535_VERTEX_TCS] = (struct sgx535_vertex_tc){SGX535_VERTEX_POINT_SIZE, 1, 0};
        CHECK(poulsback_vertex_shader_program_biased(s->u.vs.gpu, components, tc,
                                                     SGX535_VERTEX_LINK_TCS, 0, NULL, NULL));
    }
    CHECK(point_size_link(s->u.vs.gpu, false) == point_size_link(raw, false));
    poulsback_vertex_shader_destroy(raw);
    c.base.delete_vs_state(&c.base, s);

    /* st's lowering of the state size: its store follows the program's and wins (the attribute
     * is ignored), 3 stays 3, a size past the range is held to it */
    s = point_size_create(&c, point_size_shader(POINT_STATE));
    p = &s->u.vs.gpu->ir;
    for (unsigned k = 0; k < ARRAY_SIZE(size); ++k) {
        CHECK(point_size_run(p, size[k], state3) == 3.0f);
        CHECK(point_size_run(p, size[k], state40) == 16.0f);
    }
    c.base.delete_vs_state(&c.base, s);

    /* a program without the output is unchanged: no output, no clamp instruction, and the
     * link still gives GL's default size, the constant 1.0 */
    shader = point_size_shader(POINT_NONE);
    raw = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    s = point_size_create(&c, shader);
    p = &s->u.vs.gpu->ir;
    CHECK(raw && !has_output(p, VARYING_SLOT_PSIZ) && p->count == raw->ir.count &&
          p->output_count == raw->ir.output_count);
    CHECK(!vertex_ops(p, SGX535_VERTEX_MAX) && !vertex_ops(p, SGX535_VERTEX_MIN));
    CHECK(p->constant[p->one].kind == SGX535_VERTEX_LITERAL &&
          p->constant[p->one].value == 0x3f800000u);
    CHECK(point_size_link(s->u.vs.gpu, true) == point_size_link(raw, true));
    poulsback_vertex_shader_destroy(raw);
    c.base.delete_vs_state(&c.base, s);
    glsl_type_singleton_decref();
}

/* The program's local forms (docs/internals/compiler/vertex.md#vertex-programs): one area of STRIDE bytes, one
 * constant for it (never sa0), each index under the mask of the next power of two over WORDS
 * less one, each access at STRIDE << 16 | 4 c in a literal. */
static void local_forms(const struct sgx535_vertex_nir_program *p, uint32_t stride, uint32_t words)
{
    uint32_t mask = 1, areas = 0, constants = 0, indices = 0, accesses = 0;
    while (mask < words)
        mask <<= 1;
    mask--;
    for (uint32_t k = 0; k < p->constant_count; ++k)
        if (p->constant[k].kind == SGX535_VERTEX_LOCAL) {
            CHECK(k && p->constant[k].value == stride);
            constants++;
        }
    for (uint32_t k = 0; k < p->count; ++k) {
        const struct sgx535_vertex_instruction *x = &p->instruction[k];
        const struct sgx535_vertex_constant *c = &p->constant[x->source[1].index];
        if (x->opcode == SGX535_VERTEX_LOCAL_AREA) {
            CHECK(x->target == stride && x->source[0].kind == SGX535_VERTEX_CONSTANT &&
                  p->constant[x->source[0].index].kind == SGX535_VERTEX_LOCAL);
            areas++;
        } else if (x->opcode == SGX535_VERTEX_LOCAL_INDEX) {
            CHECK(x->source[0].kind == SGX535_VERTEX_VALUE && !x->source[0].negate &&
                  !x->source[0].absolute && x->source[1].kind == SGX535_VERTEX_CONSTANT &&
                  c->kind == SGX535_VERTEX_LITERAL && c->value == mask);
            indices++;
        } else if (x->opcode == SGX535_VERTEX_LOCAL_LOAD ||
                   x->opcode == SGX535_VERTEX_LOCAL_STORE) {
            CHECK(x->source[1].kind == SGX535_VERTEX_CONSTANT && c->kind == SGX535_VERTEX_LITERAL &&
                  c->value >> 16 == stride && !(c->value & 3u) && (c->value & 0xffffu) < stride);
            /* a store's data comes without modifiers (the instruction has none for it) */
            CHECK(x->opcode == SGX535_VERTEX_LOCAL_LOAD ||
                  (!x->source[2].negate && !x->source[2].absolute));
            accesses++;
        }
    }
    CHECK(areas == 1 && constants == 1 && accesses && indices && indices <= accesses);
}
static uint32_t local_link(const struct sgx535_vertex_nir_program *p,
                           const struct sgx535_vertex_tc *tc)
{
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    CHECK(sgx535_vertex_nir_link(p, components, tc, 1, &code) == SGX535_VERTEX_OK);
    CHECK(code.instruction_count <= SGX535_VERTEX_MAX_INSTRUCTIONS &&
          code.temps <= SGX535_VERTEX_TEMPS);
    return code.instruction_count;
}
static unsigned tex_output(const struct sgx535_vertex_nir_program *p)
{
    for (unsigned k = 0; k < p->output_count; ++k)
        if (p->output[k].location == VARYING_SLOT_TEX0)
            return k;
    CHECK(!"the texture coordinate output");
    return 0;
}
/* One instance of the program in the shared area (every instance of the draw has its own place
 * in it): the texture coordinate output. */
static void local_run(const struct sgx535_vertex_nir_program *p, const float uniform[8], float a,
                      float *memory, uint32_t memory_dwords, uint32_t instance, float tex[4])
{
    static float varying[SGX535_VERTEX_NIR_OUTPUTS][4];
    struct vertex_run r = {.memory = memory, .memory_dwords = memory_dwords, .instance = instance};
    float position[4];
    memcpy(r.uniform, uniform, 8u * sizeof(*uniform));
    for (unsigned k = 0; k < 16u; ++k)
        r.attribute[k] = a;
    vertex_run(p, &r, position, varying);
    memcpy(tex, varying[tex_output(p)], 4u * sizeof(float));
}
/* The vec4 array shapes in scratch: count and inner from the table (past the elements too), four
 * instances in one area, then the entries each instance's area holds. */
static void array_cases(const struct sgx535_vertex_nir_program *p, bool nested, unsigned elements,
                        uint32_t stride)
{
    static const unsigned counts[][2] = {{0, 2}, {1, 1}, {3, 1}, {2, 3}, {3, 3},
                                         {4, 3}, {5, 1}, {9, 2}, {12, 3}};
    static const float red[4] = {1.5f, -2.0f, 0.75f, 4.0f};
    static float memory[AREA_INSTANCES * 64u];
    const uint32_t dwords = AREA_INSTANCES * stride / 4u;
    CHECK(dwords <= ARRAY_SIZE(memory));
    for (unsigned n = 0; n < ARRAY_SIZE(counts); ++n) {
        float entry[AREA_INSTANCES][ARRAY_ELEMENTS_MAX][4];
        const unsigned count = counts[n][0], inner = counts[n][1];
        for (unsigned k = 0; k < ARRAY_SIZE(memory); ++k)
            memory[k] = NAN;
        for (unsigned instance = 0; instance < AREA_INSTANCES; ++instance) {
            const float a = 0.5f + 0.25f * (float)instance,
                        uniform[8] = {(float)count, red[0], red[1],       red[2],
                                      red[3],       1.0f,   (float)inner, 0.0f};
            float tex[4], sum[4];
            local_run(p, uniform, a, memory, dwords, instance, tex);
            array_reference(nested, elements, count, inner, red, a, entry[instance], sum);
            for (unsigned c = 0; c < 4u; ++c)
                CHECK(close_to(tex[c], sum[c]));
        }
        /* each instance's area holds its own entries, and nothing else is written */
        for (unsigned instance = 0; instance < AREA_INSTANCES; ++instance)
            for (unsigned k = 0; k < stride / 4u; ++k) {
                const float have = memory[instance * stride / 4u + k];
                if (k < elements * 4u)
                    CHECK(close_to(have, entry[instance][k / 4u][k % 4u]));
                else
                    CHECK(have != have);
            }
    }
}
static int compare_floats(const void *a, const void *b)
{
    const float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}
/* The mixed shape: each array stays in its own words whatever the indices are, and the area ends
 * as the C model's (sorted: where each array lies is the program's). */
static void mixed_cases(const struct sgx535_vertex_nir_program *p, bool branch, uint32_t stride)
{
    static const int index[][3] = {{0, 0, 0},
                                   {3, 5, 1},
                                   {9, 2, 2},
                                   {12, 100, 7},
                                   {-3, -1, -5},
                                   {10, 9, 3},
                                   {-1, 12, 2},
                                   {4, 4, 4},
                                   {0, 9, -9},
                                   /* huge either way: as far as an F32 holds an integer */
                                   {1000000, -1000000, 65536},
                                   {-65537, 16777216, -16777216},
                                   {16777216, 1 << 20, -(1 << 24)}};
    static float memory[AREA_INSTANCES * 32u];
    const uint32_t dwords = AREA_INSTANCES * stride / 4u;
    CHECK(dwords <= ARRAY_SIZE(memory));
    for (unsigned n = 0; n < ARRAY_SIZE(index); ++n) {
        for (unsigned k = 0; k < ARRAY_SIZE(memory); ++k)
            memory[k] = NAN;
        for (unsigned instance = 0; instance < AREA_INSTANCES; ++instance) {
            const float s = 0.5f + 0.5f * (float)instance, uniform[8] = {(float)index[n][0],
                                                                         (float)index[n][1],
                                                                         (float)index[n][2],
                                                                         s,
                                                                         0.0f,
                                                                         0.0f,
                                                                         0.0f,
                                                                         0.0f};
            float f[MIXED_FLOATS], g[MIXED_VECS][4], tex[4], expected[4],
                held[MIXED_FLOATS + 4u * MIXED_VECS];
            local_run(p, uniform, 1.0f, memory, dwords, instance, tex);
            mixed_reference(index[n], s, f, g, expected);
            if (branch)
                expected[0] = expected[1] = expected[2] = expected[3] =
                    expected[3] > 2.0f ? 1.0f : 0.0f;
            for (unsigned c = 0; c < 4u; ++c)
                CHECK(close_to(tex[c], expected[c]));
            memcpy(held, &memory[instance * stride / 4u], sizeof(held));
            {
                float want[MIXED_FLOATS + 4u * MIXED_VECS];
                memcpy(want, f, sizeof(f));
                memcpy(want + MIXED_FLOATS, g, sizeof(g));
                qsort(held, ARRAY_SIZE(held), sizeof(float), compare_floats);
                qsort(want, ARRAY_SIZE(want), sizeof(float), compare_floats);
                for (unsigned k = 0; k < ARRAY_SIZE(held); ++k)
                    CHECK(close_to(held[k], want[k]));
            }
        }
    }
}

/* Indices outside what the clamp is meant for (docs/internals/compiler/vertex.md#vertex-programs): every one of
 * three indices from the values below, on four instances of the pipes' blocks. The clamp is a
 * fmin and a fmax after the integer-to-float lowering, so a fraction, a huge value and an infinity
 * stay in the instance's own stride (and every access of the run is in it); a NaN may pass it
 * (unverified: the hardware's min and max of a NaN are not known; the model's own pass it on), is packed
 * to all ones (unverified) and so reaches the mask and a vec4 past it, which can be another instance's
 * stride but never leaves the area: its bytes, the dword the access may read past (unverified) and the
 * 16 bytes of slack. The area is filled with zeros and followed by a guard nothing may touch. */
static void wild_cases(const struct sgx535_vertex_nir_program *p, uint32_t stride)
{
    static const float wild[] = {0.0f,  2.5f,   -0.5f,    9.75f,     65535.5f, 70000.0f,
                                 1e30f, -1e30f, INFINITY, -INFINITY, NAN};
    static const unsigned block[] = {0, 1, 64, 127};
    static float memory[8192], varying[SGX535_VERTEX_NIR_OUTPUTS][4];
    const uint32_t area = sgx535_use_local_area_bytes(SGX_USE_SGX535, stride) / 4u, guard = 16;
    unsigned invalid = 0, runs = 0, reached = 0;
    CHECK(area + guard <= ARRAY_SIZE(memory));
    for (unsigned a = 0; a < ARRAY_SIZE(wild); ++a)
        for (unsigned b = 0; b < ARRAY_SIZE(wild); ++b)
            for (unsigned c = 0; c < ARRAY_SIZE(wild); ++c)
                for (unsigned n = 0; n < ARRAY_SIZE(block); ++n) {
                    struct vertex_run r = {.memory = memory,
                                           .memory_dwords = area,
                                           .instance = block[n],
                                           .wild = true,
                                           .nan = wild[a] != wild[a] || wild[b] != wild[b] ||
                                                  wild[c] != wild[c],
                                           .invalid = &invalid};
                    float position[4];
                    const float uniform[8] = {wild[a], wild[b], wild[c], 1.0f};
                    for (unsigned k = 0; k < area; ++k)
                        memory[k] = 0.0f;
                    for (unsigned k = 0; k < guard; ++k)
                        memcpy(&memory[area + k], &(uint32_t){0x7fc0beefu + k}, 4);
                    memcpy(r.uniform, uniform, sizeof(uniform));
                    for (unsigned k = 0; k < 16u; ++k)
                        r.attribute[k] = 1.0f;
                    vertex_run(p, &r, position, varying);
                    for (unsigned k = 0; k < guard; ++k) {
                        uint32_t bits;
                        memcpy(&bits, &memory[area + k], 4);
                        CHECK(bits == 0x7fc0beefu + k);
                    }
                    /* a NaN's run can write in another instance's stride (the model's) */
                    for (unsigned k = 0; r.nan && k < area; ++k)
                        reached += memory[k] != 0.0f && k / (stride / 4u) != block[n];
                    runs++;
                }
    CHECK(runs == ARRAY_SIZE(wild) * ARRAY_SIZE(wild) * ARRAY_SIZE(wild) * ARRAY_SIZE(block));
    /* the model did pack a NaN and an index past 16 bits, and it did leave a stride (the test is
     * not empty) */
    CHECK(invalid && reached);
}

/* arrays_to_local clamps constant indices too: past the array either way, the nearest entry. */
static void local_constant_clamp(void)
{
    glsl_type_singleton_init_or_ref();
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "clamp");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_float_type(), "out");
    nir_variable *f =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), MIXED_FLOATS, 0), "f");
    nir_def *at = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                   .dest_type = nir_type_int32);
    unsigned words = 0, seen = 0, accesses = 0;
    out->data.location = VARYING_SLOT_COL0;
    nir_store_array_var(&b, f, at, nir_imm_float(&b, 1.0f), 1);
    nir_store_array_var(&b, f, nir_imm_int(&b, MIXED_FLOATS + 2), nir_imm_float(&b, 2.0f), 1);
    nir_store_var(&b, out,
                  nir_fadd(&b, nir_load_array_var(&b, f, nir_imm_int(&b, -1)),
                           nir_load_array_var_imm(&b, f, 3)),
                  1);
    CHECK(arrays_to_local(b.shader, &words, false) && words == MIXED_FLOATS);
    nir_opt_constant_folding(b.shader);
    nir_foreach_block(block, b.impl) nir_foreach_instr(instr, block)
    {
        const nir_intrinsic_instr *x;
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        x = nir_instr_as_intrinsic(instr);
        if (x->intrinsic != nir_intrinsic_load_scratch &&
            x->intrinsic != nir_intrinsic_store_scratch)
            continue;
        accesses++;
        /* the address is the clamped index: in range, whatever it was */
        const nir_src *address = &x->src[x->intrinsic == nir_intrinsic_store_scratch ? 1 : 0];
        if (nir_src_is_const(*address)) {
            CHECK(nir_src_as_uint(*address) < MIXED_FLOATS);
            seen |= 1u << nir_src_as_uint(*address);
        }
    }
    /* the store past the end is the last entry's (9), the load before the start the first (0), and
     * the one in range its own (3) */
    CHECK(accesses == 4 && seen == (1u << 9 | 1u << 0 | 1u << 3));
    ralloc_free(b.shader);
    glsl_type_singleton_decref();
}

/* The first of the link's steps that takes P for COUNT coordinates of TC, or
 * SGX535_VERTEX_STEPS. */
static unsigned first_step(const struct sgx535_vertex_nir_program *p,
                           const uint8_t components[SGX535_VERTEX_INPUTS],
                           const struct sgx535_vertex_tc *tc, uint32_t count,
                           const struct sgx535_vertex_sampler *forms)
{
    static struct sgx535_vertex_code code;
    unsigned step = 0;
    while (step < SGX535_VERTEX_STEPS &&
           sgx535_vertex_nir_link_step(p, components, tc, count, 0, forms,
                                       (enum sgx535_vertex_step)step, &code) == SGX535_VERTEX_RANGE)
        step++;
    return step;
}
static void vertex_array_scratch(void)
{
    static struct sgx535_vertex_nir_program p, trees;
    static float memory[AREA_INSTANCES * 256u];
    uint8_t components[SGX535_VERTEX_INPUTS];
    static const struct {
        bool nested;
        unsigned elements;
    } shape[] = {{false, 8}, {true, 11}};
    const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned s = 0; s < ARRAY_SIZE(shape); ++s) {
        const uint32_t stride = 16u * shape[s].elements, words = 4u * shape[s].elements;
        shader = array_shader(shape[s].nested, shape[s].elements);
        /* in scratch, whatever the trees do */
        CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32, &p) ==
              SGX535_VERTEX_OK);
        local_forms(&p, stride, words);
        local_link(&p, tc);
        array_cases(&p, shape[s].nested, shape[s].elements, stride);
        /* an initial vec4 and a loop's, a read of every entry (and the loop's in the nest) */
        CHECK(vertex_ops(&p, SGX535_VERTEX_LOCAL_LOAD) == words + (shape[s].nested ? 4u : 0u));
        CHECK(vertex_ops(&p, SGX535_VERTEX_LOCAL_STORE) == words + 4u);
        /* the block's index of dword 0 for the constants before the loop and for those after
         * it, one for the loop's address (and one for the nest's read) */
        CHECK(vertex_ops(&p, SGX535_VERTEX_LOCAL_INDEX) == (shape[s].nested ? 4u : 3u));
        /* the ordinary entry: the nest does not fit the trees, scratch it is; the single loop
         * does (350 instructions), and then the link takes it by its second step only: the trees'
         * program stays the entry's, the draw takes scratch before that (poulsback_vertex.c) */
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &trees) == SGX535_VERTEX_OK);
        if (shape[s].nested) {
            CHECK(trees.count == p.count && trees.constant_count == p.constant_count &&
                  vertex_ops(&trees, SGX535_VERTEX_LOCAL_AREA) == 1);
            for (uint32_t k = 0; k < p.count; ++k)
                CHECK(trees.instruction[k].opcode == p.instruction[k].opcode);
        } else {
            CHECK(!vertex_ops(&trees, SGX535_VERTEX_LOCAL_AREA));
            CHECK(first_step(&trees, components, tc, 1, NULL) == SGX535_VERTEX_STEP_OWN_ORDER);
        }
        ralloc_free(shader);
    }

    /* floats and vec4s in one area: 88 bytes, 22 dwords, mask 31 */
    shader = mixed_shader(false);
    CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32, &p) ==
          SGX535_VERTEX_OK);
    local_forms(&p, 4u * (MIXED_FLOATS + 4u * MIXED_VECS), MIXED_FLOATS + 4u * MIXED_VECS);
    /* straight-line: a load that only an output reads is not the output's writer, the link moves
     * its value (an instruction each; four of them here) */
    CHECK(local_link(&p, tc) == 161u);
    mixed_cases(&p, false, 4u * (MIXED_FLOATS + 4u * MIXED_VECS));
    wild_cases(&p, 4u * (MIXED_FLOATS + 4u * MIXED_VECS));
    /* the trees take this one: the ordinary entry gives their program, none of it in scratch */
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &trees) == SGX535_VERTEX_OK);
    CHECK(!vertex_ops(&trees, SGX535_VERTEX_LOCAL_AREA) && !trees.refusal);
    CHECK(trees.count == 153u && trees.constant_count == 26u);
    ralloc_free(shader);

    /* a condition on a value from scratch (a select here) */
    shader = mixed_shader(true);
    CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32, &p) ==
          SGX535_VERTEX_OK);
    local_link(&p, tc);
    mixed_cases(&p, true, 4u * (MIXED_FLOATS + 4u * MIXED_VECS));
    wild_cases(&p, 4u * (MIXED_FLOATS + 4u * MIXED_VECS));
    ralloc_free(shader);

    /* the stride's end: 255 dwords are 1020 bytes, 256 are past it */
    for (unsigned words = 255; words <= 256u; ++words) {
        shader = big_shader(words);
        if (words == 255u) {
            static const float uniform[][8] = {
                {255, 200, 3.5f}, {300, 254, 2.5f}, {1, 0, 1.5f}, {1000, -4, 0.25f}};
            CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32,
                                               &p) == SGX535_VERTEX_OK);
            local_forms(&p, 1020, 255);
            local_link(&p, tc);
            for (unsigned n = 0; n < ARRAY_SIZE(uniform); ++n) {
                float tex[4];
                for (unsigned k = 0; k < ARRAY_SIZE(memory); ++k)
                    memory[k] = NAN;
                local_run(&p, uniform[n], 1.0f, memory, AREA_INSTANCES * 255u, 3, tex);
                for (unsigned c = 0; c < 4u; ++c)
                    CHECK(tex[c] == (c ? 0.0f : uniform[n][2]));
            }
            CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &trees) == SGX535_VERTEX_OK);
            CHECK(vertex_ops(&trees, SGX535_VERTEX_LOCAL_AREA) == 1);
        } else {
            CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32,
                                               &p) == SGX535_VERTEX_UNSUPPORTED);
            CHECK(p.refusal && !strcmp(p.refusal, "scratch stride"));
            CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &trees) ==
                  SGX535_VERTEX_UNSUPPORTED);
            CHECK(trees.refusal && strcmp(trees.refusal, "scratch stride") &&
                  strcmp(trees.refusal, "no array for scratch"));
        }
        ralloc_free(shader);
    }

    /* no array, no scratch */
    {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "plain");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);
        CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, b.shader, SGX535_VERTEX_SCRATCH_F32,
                                           &p) == SGX535_VERTEX_UNSUPPORTED);
        CHECK(p.refusal && !strcmp(p.refusal, "no array for scratch"));
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &trees) == SGX535_VERTEX_OK &&
              !trees.refusal);
        ralloc_free(b.shader);
    }
    glsl_type_singleton_decref();
}

/* A matrix of four rows is the entries of a vec4 array to scratch (arrays_to_local,
 * has_array): for two to four columns, in a loop and in a nest, the scratch program is the
 * array's, instruction for instruction and word for word, and runs to the C model's results
 * (indices past the columns reach the last one); a matrix only constant indices reach is no
 * array for scratch, as an array is not. */
static void vertex_matrix_scratch(void)
{
    static struct sgx535_vertex_nir_program matrix, array;
    static struct sgx535_vertex_code matrix_code, array_code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned columns = 2; columns <= 4u; ++columns)
        for (unsigned nested = 0; nested < 2u; ++nested) {
            shader = matrix_shader(nested, columns, 0);
            CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32,
                                               &matrix) == SGX535_VERTEX_OK);
            ralloc_free(shader);
            shader = array_shader(nested, columns);
            CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, shader, SGX535_VERTEX_SCRATCH_F32,
                                               &array) == SGX535_VERTEX_OK);
            ralloc_free(shader);
            local_forms(&matrix, 16u * columns, 4u * columns);
            array_cases(&matrix, nested, columns, 16u * columns);
            CHECK(matrix.count == array.count && matrix.constant_count == array.constant_count);
            for (uint32_t k = 0; k < matrix.count; ++k)
                CHECK(matrix.instruction[k].opcode == array.instruction[k].opcode);
            CHECK(sgx535_vertex_nir_link(&matrix, components, tc, 1, &matrix_code) ==
                      SGX535_VERTEX_OK &&
                  sgx535_vertex_nir_link(&array, components, tc, 1, &array_code) ==
                      SGX535_VERTEX_OK);
            CHECK(matrix_code.instruction_count == array_code.instruction_count &&
                  matrix_code.temps == array_code.temps &&
                  !memcmp(matrix_code.words, array_code.words, 8u * array_code.instruction_count));
        }
    {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "constant");
        nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        nir_variable *m =
            nir_local_variable_create(b.impl, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "m");
        in->data.location = VERT_ATTRIB_GENERIC0;
        pos->data.location = VARYING_SLOT_POS;
        nir_store_array_var_imm(&b, m, 1, nir_load_var(&b, in), 0xf);
        nir_store_var(&b, pos, nir_load_array_var_imm(&b, m, 1), 0xf);
        CHECK(sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, b.shader, SGX535_VERTEX_SCRATCH_F32,
                                           &matrix) == SGX535_VERTEX_UNSUPPORTED);
        CHECK(matrix.refusal && !strcmp(matrix.refusal, "no array for scratch"));
        ralloc_free(b.shader);
    }
    glsl_type_singleton_decref();
}

/* vec4 array[8] made from the attribute, WRITES times written at a uniform's index and read at one.
 * LOOPED: a loop also adds the elements of float pair[2]. Uniform dwords: 0..3 the indices, 4 the
 * loop's rounds. */
static nir_shader *outside_shader(unsigned writes, bool looped)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "outside");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    nir_variable *array =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_vec4_type(), 8, 0), "array");
    nir_def *v = nir_load_var(&b, in), *at[5], *sum;
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    for (unsigned k = 0; k < ARRAY_SIZE(at); ++k)
        at[k] = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = k, .range = 1,
                                 .dest_type = nir_type_int32);
    for (unsigned k = 0; k < 8u; ++k)
        nir_store_array_var_imm(&b, array, k, nir_fmul_imm(&b, v, (double)k + 2.0), 0xf);
    for (unsigned k = 0; k < writes; ++k)
        nir_store_array_var(&b, array, at[1u + k], nir_fadd_imm(&b, v, (double)k), 0xf);
    sum = nir_load_array_var(&b, array, at[0]);
    if (looped) {
        nir_variable *pair =
            nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 2, 0), "pair");
        nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
        nir_variable *total = nir_local_variable_create(b.impl, glsl_float_type(), "total");
        nir_store_array_var_imm(&b, pair, 0, nir_channel(&b, v, 0), 1);
        nir_store_array_var_imm(&b, pair, 1, nir_channel(&b, v, 1), 1);
        nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
        nir_store_var(&b, total, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_def *n = nir_load_var(&b, i);
        nir_break_if(&b, nir_ige(&b, n, at[4]));
        nir_store_var(&b, total,
                      nir_fadd(&b, nir_load_var(&b, total), nir_load_array_var(&b, pair, n)), 1);
        nir_store_var(&b, i, nir_iadd_imm(&b, n, 1), 1);
        nir_pop_loop(&b, NULL);
        sum = nir_fadd(&b, sum, nir_replicate(&b, nir_load_var(&b, total), 4));
    }
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, tex, sum, 0xf);
    return b.shader;
}
/* The words P is made of, and the code the program links to directly (no variants). */
static bool same_words(const struct poulsback_frame_gpu_program *p,
                       const struct sgx535_vertex_code *c)
{
    return p->instruction_count == c->instruction_count && p->temps == c->temps &&
           !memcmp(p->words, c->words, 8u * c->instruction_count);
}
/* The loop cap's K of a program linked to CODE: its LOOP_CAP constant's count, at least the code's
 * (poulsback_vertex_shader_loop_instructions). */
static uint32_t loop_cost(const struct sgx535_vertex_nir_program *ir,
                          const struct sgx535_vertex_code *code)
{
    uint32_t cost = 0;
    for (uint32_t k = 0; k < ir->constant_count; ++k)
        if (ir->constant[k].kind == SGX535_VERTEX_LOOP_CAP)
            cost = ir->constant[k].value;
    return cost && code->loop_instructions > cost ? code->loop_instructions : cost;
}
/* The shader's link (poulsback_vertex.c): a layout the trees' program does not link is linked
 * from the scratch program, that layout alone; the layouts the trees' program links keep it, and
 * the draw's constants, area and memory are those of the program last returned. */
static void vertex_array_link(void)
{
    static const uint32_t cb0[512]; /* the padded program reads dwords 0..347 */
    static const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    static struct sgx535_vertex_code trees_bare, scratch_textured;
    uint32_t constants[SGX535_VERTEX_CONSTANTS], mask_slot;
    uint8_t components[SGX535_VERTEX_INPUTS];
    struct poulsback_local_area local;
    const struct poulsback_frame_gpu_program *both;
    struct poulsback_vertex_shader *vs;
    const char *refusal = NULL;
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();

    /* dst-in-loop: the trees' program (350 instructions) links by a later step only; scratch, the
     * same program for the layout again */
    shader = array_shader(false, 8);
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs && !refusal && vs->scratch);
    CHECK(!vertex_ops(program_ir(vs), SGX535_VERTEX_LOCAL_AREA));
    CHECK(poulsback_vertex_shader_local_area(vs, &local) && !local.slot && !local.stride);
    both = poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL);
    CHECK(both && vs->use_scratch && vertex_ops(program_ir(vs), SGX535_VERTEX_LOCAL_AREA) == 1);
    CHECK(both->instruction_count <= SGX535_VERTEX_MAX_INSTRUCTIONS &&
          both->temps <= SGX535_VERTEX_TEMPS);
    CHECK(poulsback_vertex_shader_local_area(vs, &local) && local.slot && local.stride == 128 &&
          local.bytes == 127u * 128u + 4u * (32u + 3u) + 16u);
    CHECK(poulsback_vertex_shader_constants(vs, cb0, sizeof(cb0), VERTEX_ROUNDS, constants,
                                            &mask_slot) == program_ir(vs)->constant_count &&
          program_ir(vs)->constant[local.slot].kind == SGX535_VERTEX_LOCAL &&
          !constants[local.slot]);
    CHECK(both == poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL));
    poulsback_vertex_shader_destroy(vs);

    /* the trees' program links for a layout of no texture coordinate; for one with, whose eight
     * values held across the loop pass 48 temporaries in either form of a link, only by the third
     * step, and without held values only in its own order. The scratch program comes before both:
     * one layout takes the trees' words and the other the scratch ones, in either order of the
     * draws, each in a variant of its own, and the draw's IR follows the program (the constants of
     * the two differ). */
    for (unsigned at = 0; at < 4u; ++at) {
        const unsigned order = at & 1u;
        const bool own_order = at >> 1;
        const struct poulsback_frame_gpu_program *program[2] = {NULL, NULL}; /* bare, textured */
        shader = array_shader_padded(false, 7, own_order ? 341 : 330, own_order ? 0 : 8, false);
        vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        ralloc_free(shader);
        CHECK(vs && !refusal && vs->scratch);
        CHECK(sgx535_vertex_nir_link(&vs->ir, components, NULL, 0, &trees_bare) ==
              SGX535_VERTEX_OK);
        CHECK(first_step(&vs->ir, components, tc, 1, NULL) ==
              (own_order ? SGX535_VERTEX_STEP_OWN_ORDER : SGX535_VERTEX_STEP_ALL_TEMPS));
        CHECK(sgx535_vertex_nir_link(vs->scratch, components, tc, 1, &scratch_textured) ==
              SGX535_VERTEX_OK);
        for (unsigned step = 0; step < 6u; ++step) {
            const unsigned textured = (step + order) & 1u;
            const struct poulsback_frame_gpu_program *got =
                poulsback_vertex_shader_program_biased(vs, components, tc, textured, 0, NULL, NULL);
            CHECK(got && (!program[textured] || got == program[textured]));
            program[textured] = got;
            CHECK(vs->use_scratch == (bool)textured);
            CHECK(textured ? same_words(got, &scratch_textured) : same_words(got, &trees_bare));
            CHECK(vertex_ops(program_ir(vs), SGX535_VERTEX_LOCAL_AREA) == textured);
            CHECK(poulsback_vertex_shader_local_area(vs, &local) && !local.slot == !textured &&
                  local.stride == (textured ? 112u : 0u));
            CHECK(poulsback_vertex_shader_constants(vs, cb0, sizeof(cb0), VERTEX_ROUNDS, constants,
                                                    &mask_slot) == program_ir(vs)->constant_count);
            CHECK(!textured || program_ir(vs)->constant[local.slot].kind == SGX535_VERTEX_LOCAL);
            CHECK(program_ir(vs)->constant_count ==
                  (textured ? vs->scratch : &vs->ir)->constant_count);
            /* the loop cap counts the loops of the program in use, not the other's */
            CHECK(poulsback_vertex_shader_loop_instructions(vs) ==
                  (textured ? loop_cost(vs->scratch, &scratch_textured)
                            : loop_cost(&vs->ir, &trees_bare)));
        }
        CHECK(loop_cost(&vs->ir, &trees_bare) != loop_cost(vs->scratch, &scratch_textured));
        CHECK(program[0] != program[1] && vs->scratch && !refused_layouts(vs));
        poulsback_vertex_shader_destroy(vs);
    }

    /* the trees' program that only its own order links, without a scratch one: it draws */
    shader = array_shader_padded(false, 7, 341, 0, false);
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs && !refusal && vs->scratch);
    free(vs->scratch), vs->scratch = NULL;
    both = poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL);
    CHECK(sgx535_vertex_nir_link(&vs->ir, components, tc, 1, &trees_bare) == SGX535_VERTEX_OK);
    CHECK(both && !vs->use_scratch && same_words(both, &trees_bare));
    poulsback_vertex_shader_destroy(vs);

    /* both programs link by the first step: the faster one draws. An access to scratch memory
     * waits, and a loop left in the code runs four rounds or more. */
    static const struct {
        bool scratch, fewer, once, round; /* draws; has fewer instructions; is faster in one pass
                                           * and in a round of its loops */
    } both_link[] = {{true, true, true, false},
                     {false, false, false, true},
                     {true, true, false, true},
                     {false, true, false, false},
                     {false, true, true, false}};
    for (unsigned n = 0; n < ARRAY_SIZE(both_link); ++n) {
        const bool scratch = both_link[n].scratch;
        shader = n == 0   ? mixed_shader(false)
                 : n < 3u ? array_shader(false, n == 1u ? 2 : 7)
                 : n < 4u ? outside_shader(0, false)
                          : outside_shader(3, true);
        vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        ralloc_free(shader);
        CHECK(vs && !refusal && !vs->shorter && vs->scratch);
        CHECK(sgx535_vertex_nir_link(&vs->ir, components, tc, 1, &trees_bare) == SGX535_VERTEX_OK);
        CHECK(sgx535_vertex_nir_link(vs->scratch, components, tc, 1, &scratch_textured) ==
              SGX535_VERTEX_OK);
        CHECK((scratch_textured.instruction_count < trees_bare.instruction_count) ==
              both_link[n].fewer);
        CHECK((scratch_textured.weight < trees_bare.weight) == both_link[n].once);
        CHECK((scratch_textured.loop_weight < trees_bare.loop_weight) == both_link[n].round);
        both = poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL);
        CHECK(both && vs->use_scratch == scratch);
        CHECK(same_words(both, scratch ? &scratch_textured : &trees_bare));
        CHECK(vertex_ops(program_ir(vs), SGX535_VERTEX_LOCAL_AREA) == scratch);
        CHECK(poulsback_vertex_shader_local_area(vs, &local) && !local.slot == !scratch);
        poulsback_vertex_shader_destroy(vs);
    }

    /* the nest: scratch from the start, nothing to fall back to */
    shader = array_shader(true, 11);
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs && !refusal && !vs->scratch && vertex_ops(&vs->ir, SGX535_VERTEX_LOCAL_AREA) == 1);
    CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL) &&
          !vs->use_scratch);
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}

/* float f[8] and int g[INTEGERS] from the attribute's x and dword 5, FLOAT_WRITES and
 * INTEGER_WRITES times written at a uniform's index, then the sum of an element of each. Uniform
 * dwords, all integers: 0 the read's index, 1 to 4 the writes', 5 a value. */
static nir_shader *kinds_shader(unsigned float_writes, unsigned integers, unsigned integer_writes)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "kinds");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    nir_variable *f =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 8, 0), "f");
    nir_variable *g =
        nir_local_variable_create(b.impl, glsl_array_type(glsl_int_type(), integers, 0), "g");
    nir_def *v = nir_load_var(&b, in), *x = nir_channel(&b, v, 0), *word[6];
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    for (unsigned k = 0; k < ARRAY_SIZE(word); ++k)
        word[k] = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = k, .range = 1,
                                   .dest_type = nir_type_int32);
    for (unsigned k = 0; k < 8u; ++k)
        nir_store_array_var_imm(&b, f, k, nir_fmul_imm(&b, x, (double)k + 2.0), 1);
    for (unsigned k = 0; k < integers; ++k)
        nir_store_array_var_imm(&b, g, k, nir_iadd_imm(&b, word[5], k), 1);
    for (unsigned k = 0; k < float_writes; ++k)
        nir_store_array_var(&b, f, word[1u + k], nir_fadd_imm(&b, x, (double)k), 1);
    for (unsigned k = 0; k < integer_writes; ++k)
        nir_store_array_var(&b, g, word[1u + k], nir_imul_imm(&b, word[5], k + 2u), 1);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, tex,
                  nir_replicate(&b,
                                nir_fadd(&b, nir_load_array_var(&b, f, word[0]),
                                         nir_i2f32(&b, nir_load_array_var(&b, g, word[0]))),
                                4),
                  0xf);
    return b.shader;
}
/* A shader with arrays of floats and of integers has three programs: the trees', the one with the
 * float arrays in scratch, and the one with all arrays there where that has fewer IR instructions
 * than the trees'. The fastest one draws, with its own constants and area, and each computes what
 * the shader does. */
static void vertex_array_kinds(void)
{
    static const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    enum { TREES, FLOATS, ALL, PROGRAMS };
    static const struct {
        unsigned float_writes, integers, integer_writes, draws;
    } cases[] = {{1, 8, 4, ALL}, {4, 3, 0, FLOATS}};
    static const float cb0[16];
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned n = 0; n < ARRAY_SIZE(cases); ++n) {
        const unsigned draws = cases[n].draws, integers = cases[n].integers;
        const uint32_t stride[PROGRAMS] = {0, 4u * 8u, 4u * (8u + integers)};
        static struct sgx535_vertex_code code[PROGRAMS];
        uint32_t constants[SGX535_VERTEX_CONSTANTS], mask_slot;
        struct poulsback_local_area local;
        const char *refusal = NULL;
        nir_shader *shader = kinds_shader(cases[n].float_writes, integers, cases[n].integer_writes);
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        ralloc_free(shader);
        CHECK(vs && !refusal && vs->scratch && vs->shorter);
        const struct sgx535_vertex_nir_program *const ir[PROGRAMS] = {&vs->ir, vs->scratch,
                                                                      vs->shorter};
        CHECK(ir[ALL]->count < ir[TREES]->count);
        for (unsigned k = 0; k < PROGRAMS; ++k) {
            CHECK(sgx535_vertex_nir_link(ir[k], components, tc, 1, &code[k]) == SGX535_VERTEX_OK);
            CHECK(vertex_ops(ir[k], SGX535_VERTEX_LOCAL_AREA) == (k != TREES));
            for (unsigned at = 0; at < integers; ++at) {
                float memory[16], position[4], varying[SGX535_VERTEX_NIR_OUTPUTS][4];
                const struct vertex_run r = {.memory = memory,
                                             .memory_dwords = ARRAY_SIZE(memory),
                                             .uniform = {(float)at, 1, 0, 5, 1, 3},
                                             .attribute = {0.5f, 2, 3, 1}};
                static const unsigned write[4] = {1, 0, 5, 1};
                float f = 0.5f * (float)(at + 2u), g = (float)(3u + at);
                for (unsigned w = 0; w < cases[n].float_writes; ++w)
                    f = write[w] == at ? 0.5f + (float)w : f;
                for (unsigned w = 0; w < cases[n].integer_writes; ++w)
                    g = write[w] == at ? (float)(3u * (w + 2u)) : g;
                for (unsigned m = 0; m < ARRAY_SIZE(memory); ++m)
                    memory[m] = NAN; /* nothing written */
                vertex_run(ir[k], &r, position, varying);
                CHECK(position[1] == 2.0f && varying[0][0] == f + g);
            }
        }
        for (unsigned k = 0; k < PROGRAMS; ++k)
            CHECK(k == draws || code[draws].weight < code[k].weight);
        const struct poulsback_frame_gpu_program *got =
            poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL);
        CHECK(got && same_words(got, &code[draws]) && program_ir(vs) == ir[draws]);
        CHECK(poulsback_vertex_shader_local_area(vs, &local) && local.stride == stride[draws] &&
              ir[draws]->constant[local.slot].kind == SGX535_VERTEX_LOCAL &&
              ir[draws]->constant[local.slot].value == stride[draws]);
        CHECK(poulsback_vertex_shader_constants(vs, cb0, sizeof(cb0), VERTEX_ROUNDS, constants,
                                                &mask_slot) == ir[draws]->constant_count);
        poulsback_vertex_shader_destroy(vs);
    }
    glsl_type_singleton_decref();
}

/* A vertex program whose branch condition, a loop's, reads float limit[ELEMENTS] at dword 1 at the
 * integer in dword 0. Beside it a read of float table[READ] at dword 500 (none for 0), LIVE
 * multiplications, all kept to be added at the end, and before that a read of float pair[2] at
 * dword 400, both at that index. The sum goes to TEX0 alone. EXTRA: a texel is added too; or each
 * round adds reads of four float[2] from dword 408 on at the round's number; or a second input is
 * the index of a read of float one[1] at dword 460, which selects do not need. */
enum condition_extra {
    CONDITION_PLAIN,
    CONDITION_TEXTURED,
    CONDITION_LOOPED,
    CONDITION_SECOND_INPUT
};
static nir_shader *condition_shader(unsigned elements, unsigned read, unsigned live,
                                    enum condition_extra extra)
{
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "condition");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    nir_def *v = nir_load_var(&b, in), *x = nir_channel(&b, v, 0), *kept[128];
    /* a component every layout has: a factor of the default 0.0 would leave no products */
    nir_def *step = nir_channel(&b, v, 0), *sum = nir_channel(&b, v, 2);
    nir_def *index = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                      .dest_type = nir_type_int32);
    index = nir_imul_imm(&b, index, 4);
    nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n"),
                 *rounds = nir_local_variable_create(b.impl, glsl_float_type(), "rounds");
    nir_def *limit = uniform_index_load(&b, nir_iadd_imm(&b, index, 4), 4, 4, 4u * elements);
    nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
    nir_store_var(&b, rounds, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    nir_break_if(&b, nir_fge(&b, nir_load_var(&b, n), limit));
    if (extra == CONDITION_LOOPED) {
        nir_def *at = nir_imul_imm(&b, nir_f2i32(&b, nir_load_var(&b, n)), 4),
                *two = nir_load_var(&b, rounds);
        for (unsigned base = 1632; base < 1632 + 4 * 32; base += 32)
            two = nir_fadd(&b, two, uniform_index_load(&b, nir_iadd_imm(&b, at, base), 4, base, 8));
        nir_store_var(&b, rounds, two, 1);
    }
    nir_store_var(&b, n, nir_fadd_imm(&b, nir_load_var(&b, n), 1.0), 1);
    nir_pop_loop(&b, NULL);
    if (extra == CONDITION_LOOPED)
        sum = nir_fadd(&b, sum, nir_load_var(&b, rounds));
    CHECK(live <= ARRAY_SIZE(kept));
    if (extra == CONDITION_SECOND_INPUT) {
        nir_variable *second =
            nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "second");
        second->data.location = VERT_ATTRIB_GENERIC1;
        second->data.driver_location = 1;
        nir_def *at =
            nir_imul_imm(&b, nir_f2i32(&b, nir_channel(&b, nir_load_var(&b, second), 0)), 4);
        sum = nir_fadd(&b, sum, uniform_index_load(&b, nir_iadd_imm(&b, at, 1840), 4, 1840, 4));
    }
    if (extra == CONDITION_TEXTURED) {
        nir_tex_instr *t = nir_tex_instr_create(b.shader, 2);
        t->op = nir_texop_txl;
        t->sampler_dim = GLSL_SAMPLER_DIM_2D;
        t->dest_type = nir_type_float32;
        t->coord_components = 2;
        t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec2(&b, x, step));
        t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, 0));
        nir_def_init(&t->instr, &t->def, 4, 32);
        nir_builder_instr_insert(&b, &t->instr);
        b.shader->info.num_textures = 1;
        sum = nir_fadd(&b, sum, nir_channel(&b, &t->def, 0));
    }
    if (read)
        sum = nir_fmul(&b, sum,
                       uniform_index_load(&b, nir_iadd_imm(&b, index, 2000), 4, 2000, 4u * read));
    for (unsigned k = 0; k < live; k++)
        kept[k] = x = nir_fmul(&b, x, step);
    sum = nir_fmul(&b, sum, uniform_index_load(&b, nir_iadd_imm(&b, index, 1600), 4, 1600, 8));
    for (unsigned k = live; k-- > 0;)
        sum = nir_fmul(&b, nir_fadd(&b, sum, kept[k]), step);
    nir_store_var(&b, pos, nir_vec4(&b, nir_load_var(&b, n), step, step, step), 0xf);
    nir_store_var(&b, tex, nir_vec4(&b, sum, sum, sum, x), 0xf);
    return b.shader;
}
/* The shorter program (poulsback_vertex.c): a draw's layout that it does not link gets the words
 * the shader's first program links to, as if there were no other, so nothing that links without it
 * is lost; the layouts it links by no later step than that one keep it, and the draw's constants
 * are those of the program returned last. The read of two elements takes four temporaries in a row
 * as a fetch, fewer as selects: with more and more live values the shorter program stops linking
 * first. */
static void vertex_shorter_link(void)
{
    static const uint32_t cb0[1024];
    static const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    static const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    static struct sgx535_vertex_code first, shorter;
    static struct sgx535_vertex_nir_program p, refused;
    uint32_t constants[SGX535_VERTEX_CONSTANTS], mask_slot;
    uint8_t components[SGX535_VERTEX_INPUTS];
    const char *refusal = NULL;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned textured = 0; textured < 2u; textured++) {
        unsigned kept = 0, given_up = 0;
        for (unsigned live = 60;; live++) {
            nir_shader *shader =
                condition_shader(4, 16, live, textured ? CONDITION_TEXTURED : CONDITION_PLAIN);
            struct poulsback_vertex_shader *vs =
                poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
            ralloc_free(shader);
            CHECK(vs && vs->shorter && vs->shorter->count < vs->ir.count);
            CHECK(!quad_loads(&vs->ir) && quad_loads(vs->shorter) == 2u);
            const bool links = sgx535_vertex_nir_link_forms(&vs->ir, components, tc, 1, 0, forms,
                                                            &first) == SGX535_VERTEX_OK;
            const unsigned step = first_step(vs->shorter, components, tc, 1, forms);
            const bool fits =
                step < SGX535_VERTEX_STEPS && step <= first_step(&vs->ir, components, tc, 1, forms);
            CHECK(!fits || sgx535_vertex_nir_link_forms(vs->shorter, components, tc, 1, 0, forms,
                                                        &shorter) == SGX535_VERTEX_OK);
            /* the varying's layout, one without it, whose program has little left, and again */
            for (unsigned draw = 0; draw < 3u && (links || fits); draw++) {
                const struct poulsback_frame_gpu_program *got =
                    poulsback_vertex_shader_program_biased(vs, components, tc, !(draw & 1u), 0,
                                                           forms, NULL);
                CHECK(got && vs->use_shorter == (fits || draw == 1u) && !vs->use_scratch);
                CHECK((draw & 1u) || same_words(got, fits ? &shorter : &first));
                CHECK(program_ir(vs) == (vs->use_shorter ? vs->shorter : &vs->ir));
                CHECK(poulsback_vertex_shader_constants(vs, cb0, sizeof(cb0), VERTEX_ROUNDS,
                                                        constants, &mask_slot) ==
                          program_ir(vs)->constant_count &&
                      !mask_slot == !vs->use_shorter);
            }
            poulsback_vertex_shader_destroy(vs);
            if (!links)
                break;
            *(fits ? &kept : &given_up) += 1u;
        }
        CHECK(kept && given_up);
    }
    {
        /* a fetch is longer than the selects of two elements: there is only the first program */
        nir_shader *shader = condition_shader(4, 0, 0, CONDITION_PLAIN);
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(vs && vs->ir.all_selects && !vs->shorter);
        CHECK(sgx535_nir_vertex_ir_shorter(shader, &vs->ir, false, SGX535_VERTEX_STEP_ORDINARY,
                                           &p) == SGX535_VERTEX_OK &&
              p.count >= vs->ir.count);
        poulsback_vertex_shader_destroy(vs);
        ralloc_free(shader);
    }
    /* An array the condition reads is selects up to 192 elements, more than the program has room
     * for, and past them a load, which the condition may not read: the last program fetches it and
     * branches for each instance. */
    for (unsigned elements = 192; elements <= 193u; elements++) {
        nir_shader *shader = condition_shader(elements, 0, 0, CONDITION_PLAIN);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &refused) == SGX535_VERTEX_UNSUPPORTED &&
              refused.all_selects);
        CHECK(sgx535_nir_vertex_ir_shorter(shader, &refused, false, SGX535_VERTEX_STEP_ORDINARY,
                                           &p) == SGX535_VERTEX_UNSUPPORTED);
        CHECK(!strcmp(p.refusal, "memory word in a branch condition") == (elements == 193u));
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(vs && quad_loads(&vs->ir) == 2u);
        branches_each_instance(&vs->ir);
        poulsback_vertex_shader_destroy(vs);
        ralloc_free(shader);
    }
    /* A shorter program with longer loops, or one that reads an input the draw would not capture,
     * is not kept. */
    for (enum condition_extra extra = CONDITION_LOOPED; extra <= CONDITION_SECOND_INPUT; extra++) {
        nir_shader *shader = condition_shader(4, 16, 0, extra);
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(vs && vs->ir.all_selects && !vs->shorter);
        CHECK(sgx535_nir_vertex_ir_shorter(shader, &vs->ir, false, SGX535_VERTEX_STEP_ORDINARY,
                                           &p) == SGX535_VERTEX_OK &&
              p.count < vs->ir.count);
        CHECK((facts_of(&p).loop_cap > vs->ir_facts.loop_cap) == (extra == CONDITION_LOOPED));
        CHECK(same_reads(&p, &vs->ir) == (extra == CONDITION_LOOPED));
        poulsback_vertex_shader_destroy(vs);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}
static const struct sgx535_vertex_sampler vertex_no_forms[SGX535_VERTEX_SAMPLERS];
/* The first program is refused (the selects of TABLE are too many), so the shorter one would take
 * its place (poulsback_vertex.c links_varyings). A linked fragment shader reads what is written:
 * when no draw can link the program with it, its size is the refusal and the GLSL link fails. A
 * shader linked to no fragment shader, or whose output only a two-sided draw reads, is kept as
 * long as it links without varyings. A texture read changes none of this. */
static void vertex_replacement_link(void)
{
    static const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    glsl_type_singleton_init_or_ref();
    for (unsigned n = 0; n < 4u; n++) {
        const bool fits = n & 1u, textured = n >> 1;
        nir_shader *shader = condition_shader(4, 180, fits ? 8 : 128,
                                              textured ? CONDITION_TEXTURED : CONDITION_PLAIN);
        const char *refusal = NULL;
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &p) == SGX535_VERTEX_UNSUPPORTED &&
              p.refusal);
        shader->info.next_stage = MESA_SHADER_NONE;
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(vs && !refusal && !vs->shorter && !vs->scratch);
        CHECK(!poulsback_vertex_shader_trial(vs));
        for (uint8_t width = 1; width <= 4u; width++) {
            memset(components, width, sizeof(components));
            CHECK((sgx535_vertex_nir_link_forms(&vs->ir, components, tc, 1, 0, vertex_no_forms,
                                                &code) == SGX535_VERTEX_OK) == fits);
        }
        /* what no step links is not linked again */
        uint64_t links[2][2] = {{0}};
        for (unsigned ask = 0; !fits && ask < 2u; ask++) {
            CHECK(!poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, vertex_no_forms,
                                                          NULL) &&
                  refused_layouts(vs) == 1u);
            compile_counts(links[ask]);
        }
        compile_counts_end();
        CHECK(links[1][1] == links[0][1]);
        poulsback_vertex_shader_destroy(vs);
        shader->info.next_stage = MESA_SHADER_FRAGMENT;
        vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(!vs == !fits && (fits ? !refusal
                                    : refusal && poulsback_link_limit(refusal) &&
                                          strstr(refusal, "do not fit one link")));
        poulsback_vertex_shader_destroy(vs);
        nir_foreach_shader_out_variable(var, shader) if (var->data.location == VARYING_SLOT_TEX0)
            var->data.location = VARYING_SLOT_BFC0;
        vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        CHECK(vs && !refusal);
        poulsback_vertex_shader_destroy(vs);
        ralloc_free(shader);
    }
    glsl_type_singleton_decref();
}

/* LIVE floats that every round of a loop moves on by one, so all stay in registers across it. The
 * position's x reads each twice after it, far apart: a snapshot of a register lives beside it. The
 * loop ends at a uniform float or, with TABLE, at float limit[4] read at an integer uniform, and
 * each round then adds an element of a constant float[100] read at that index: too many for if-else
 * trees. */
static nir_shader *rolling_shader(unsigned live, bool table)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "rolling");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *n = nir_local_variable_create(b.impl, glsl_float_type(), "n"), *a[48];
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    nir_def *v = nir_load_var(&b, in), *limit, *step[48];
    nir_def *index = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .range = 1,
                                      .dest_type = nir_type_int32);
    if (table)
        limit = uniform_index_load(&b, nir_iadd_imm(&b, nir_imul_imm(&b, index, 4), 4), 4, 4, 16);
    else
        limit = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = 1, .range = 1,
                                 .dest_type = nir_type_float32);
    CHECK(live >= 2u && live <= ARRAY_SIZE(a));
    nir_variable *t =
        table
            ? nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 100, 0), "table")
            : NULL;
    for (unsigned k = 0; t && k < 100u; k++)
        nir_store_array_var_imm(&b, t, k, nir_imm_float(&b, (float)(k * 37u % 101u) / 101.0f), 1);
    for (unsigned k = 0; k < live; k++) {
        a[k] = nir_local_variable_create(b.impl, glsl_float_type(), "a");
        nir_store_var(
            &b, a[k],
            nir_fadd_imm(&b, nir_fmul_imm(&b, nir_channel(&b, v, k % 4u), 1u + k / 4u), k + 0.5),
            1);
    }
    nir_store_var(&b, n, nir_imm_float(&b, 0.0f), 1);
    nir_push_loop(&b);
    nir_def *round = nir_load_var(&b, n);
    nir_break_if(&b, nir_fge(&b, round, limit));
    for (unsigned k = 0; k < live; k++)
        step[k] = nir_fadd(
            &b, nir_fmul(&b, nir_load_var(&b, a[(k + 1u) % live]), nir_channel(&b, v, k % 4u)),
            t && !k ? nir_load_array_var(&b, t, index) : round);
    for (unsigned k = 0; k < live; k++)
        nir_store_var(&b, a[k], step[k], 1);
    nir_store_var(&b, n, nir_fadd_imm(&b, round, 1.0), 1);
    nir_pop_loop(&b, NULL);
    nir_def *sum = nir_load_var(&b, a[0]);
    for (unsigned k = 0; k < live; k++)
        sum = nir_fadd(&b, nir_fmul(&b, sum, nir_load_var(&b, a[k])),
                       nir_load_var(&b, a[(7u * k + 3u) % live]));
    nir_store_var(
        &b, pos,
        nir_vec4(&b, sum, nir_channel(&b, v, 1), nir_channel(&b, v, 2), nir_channel(&b, v, 3)),
        0xf);
    nir_validate_shader(b.shader, "rolling");
    return b.shader;
}
/* A program without a branch, as a bias needs, that holds 76 values: it sums them up and starts from
 * the sum to read them again. */
static nir_shader *holding_shader(void)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "holding");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in"),
                 *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos"),
                 *tex = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    tex->data.location = VARYING_SLOT_TEX0;
    nir_def *v = nir_load_var(&b, in), *sum = nir_channel(&b, v, 0), *held[76];
    for (unsigned k = 0; k < ARRAY_SIZE(held); k++)
        held[k] = nir_fadd(&b, nir_fmul_imm(&b, nir_channel(&b, v, k % 4u), 1.25 + k),
                           nir_channel(&b, v, k / 4u % 4u));
    for (unsigned pass = 0; pass < 2u; pass++)
        for (unsigned k = 0; k < ARRAY_SIZE(held); k++)
            sum = nir_fadd(&b, nir_fmul(&b, sum, nir_channel(&b, v, k % 3u)),
                           held[pass ? (7u * k + 3u) % ARRAY_SIZE(held) : k]);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, tex, nir_vec4(&b, sum, nir_channel(&b, v, 1), sum, sum), 0xf);
    return b.shader;
}
/* A shader with MANY layouts that no step links and four that link, whose draws take turns: after the
 * first round nothing is linked again. The draws ask as gpu_draw does, which can have two biases to
 * try before the plain layout; the shader keeps one entry for the three. */
static void vertex_refused_beside(unsigned many)
{
    static const struct poulsback_vertex_bias bias[2] = {{.word = {{1u, 1u}}}, {.word = {{1u}}}};
    const struct poulsback_frame_gpu_program *own[4] = {NULL};
    uint64_t links[3][2];
    const char *refusal = NULL;
    CHECK(many <= 8u);
    glsl_type_singleton_init_or_ref();
    nir_shader *shader = holding_shader();
    compile_counts(links[0]);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    CHECK(vs && !refusal);
    for (unsigned round = 0; round < 10u; round++) {
        if (round == 1u)
            compile_counts(links[1]);
        for (unsigned n = 0; n < 4u + many; n++) {
            /* the four between the others */
            const unsigned l = n < 8u ? (n & 1u ? 4u + n / 2u : n / 2u) : n, coordinates = l >= 4u;
            uint8_t components[SGX535_VERTEX_INPUTS];
            memset(components, coordinates ? (l < 8u ? 4 : 3) : 1 + (int)l, sizeof(components));
            const struct sgx535_vertex_tc tc = {VARYING_SLOT_TEX0, (uint8_t)(4u - l % 4u), 0},
                                          *t = coordinates ? &tc : NULL;
            for (unsigned k = 0; coordinates && k < 2u; k++)
                CHECK(!poulsback_vertex_shader_program_biased(vs, components, t, 1, 0, NULL,
                                                              &bias[k]));
            const struct poulsback_frame_gpu_program *got = poulsback_vertex_shader_program_biased(
                vs, components, t, coordinates, 0, NULL, NULL);
            CHECK(!got == coordinates);
            if (!coordinates && !round)
                own[l] = got;
            CHECK(coordinates || got == own[l]);
        }
    }
    compile_counts(links[2]);
    compile_counts_end();
    if (links[2][1] != links[1][1])
        fprintf(stderr, "vertex_refused_beside(%u): %u links in nine rounds\n", many,
                (unsigned)(links[2][1] - links[1][1]));
    CHECK(links[1][1] > links[0][1] && links[2][1] == links[1][1]);
    CHECK(refused_layouts(vs) == many);
    poulsback_vertex_shader_destroy(vs);
    ralloc_free(shader);
    glsl_type_singleton_decref();
}
/* Shaders whose only program a later step of the link alone takes: the driver keeps them (the trial
 * refuses none) and draws them. With the table the first program is refused, and the shorter one is
 * found only when that step may take the table's fetch (poulsback_vertex.c shorter_program). */
static void vertex_later_steps(void)
{
    static struct sgx535_vertex_nir_program first, p;
    static struct sgx535_vertex_code code;
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned table = 0; table < 2u; table++) {
        unsigned found[SGX535_VERTEX_STEPS] = {0};
        for (unsigned live = 28; live <= 44u; live++) {
            nir_shader *shader = rolling_shader(live, table);
            const char *refusal = NULL;
            unsigned step = SGX535_VERTEX_STEPS;
            shader->info.next_stage = MESA_SHADER_FRAGMENT;
            const bool made =
                sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &first) == SGX535_VERTEX_OK;
            CHECK(made == !table);
            if (made) {
                p = first;
                step = first_step(&p, components, NULL, 0, NULL);
            }
            /* the program of the first step whose compile links by it */
            for (unsigned s = 0; table && step == SGX535_VERTEX_STEPS && s < step; s++)
                if (sgx535_nir_vertex_ir_shorter(shader, &first, false, (enum sgx535_vertex_step)s,
                                                 &p) == SGX535_VERTEX_OK &&
                    first_step(&p, components, NULL, 0, NULL) == s)
                    step = s;
            /* a layout of narrower elements links by no other step */
            for (uint8_t width = 1; step < SGX535_VERTEX_STEPS && width < 4u; width++) {
                uint8_t each[SGX535_VERTEX_INPUTS];
                memset(each, width, sizeof(each));
                if (first_step(&p, each, NULL, 0, NULL) != step)
                    step = SGX535_VERTEX_STEPS;
            }
            if (step && step < SGX535_VERTEX_STEPS) {
                struct poulsback_vertex_shader *vs =
                    poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
                CHECK(vs && !refusal && !vs->shorter && !vs->scratch);
                CHECK(vs && quad_loads(&vs->ir) == table);
                CHECK(vs && !poulsback_vertex_shader_trial(vs));
                const struct poulsback_frame_gpu_program *got =
                    vs ? poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL,
                                                                NULL)
                       : NULL;
                CHECK(sgx535_vertex_nir_link_step(&p, components, NULL, 0, 0, NULL,
                                                  (enum sgx535_vertex_step)step,
                                                  &code) == SGX535_VERTEX_OK);
                CHECK(got && same_words(got, &code));
                CHECK((code.temps > SGX535_VERTEX_USUAL_TEMPS) ==
                      (step == SGX535_VERTEX_STEP_ALL_TEMPS));
                poulsback_vertex_shader_destroy(vs);
                found[step]++;
            }
            ralloc_free(shader);
        }
        CHECK(found[SGX535_VERTEX_STEP_OWN_ORDER] && found[SGX535_VERTEX_STEP_ALL_TEMPS]);
    }
    glsl_type_singleton_decref();
}

/* Sixteen vec4 attributes that the position and then TEX0 read. With UNIFORMS TEX0 adds so many
 * dwords of them, and the position a texel of unit 1. */
static struct poulsback_vertex_shader *unpack_shader(unsigned uniforms)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "unpack");
    nir_def *zero = nir_imm_int(&b, 0), *sum[2] = {NULL, NULL}, *first = NULL;
    const char *refusal = NULL;
    for (unsigned i = 0; i < 16u; i++) {
        nir_def *a =
            nir_load_input(&b, 4, 32, zero, .base = i, .dest_type = nir_type_float32,
                           .io_semantics.location = i ? VERT_ATTRIB_GENERIC(i) : VERT_ATTRIB_POS);
        first = i ? first : a;
        sum[0] = i ? nir_fadd(&b, sum[0], a) : a;
        sum[1] = i ? nir_fadd(&b, sum[1], nir_fmul(&b, a, a)) : nir_fmul(&b, a, a);
    }
    if (uniforms) {
        nir_def *x = nir_channel(&b, sum[1], 0);
        for (unsigned w = 0; w < uniforms; w++)
            x = nir_fadd(&b, x,
                         nir_load_uniform(&b, 1, 32, zero, .base = (int)w, .range = 1,
                                          .dest_type = nir_type_float32));
        sum[1] = nir_vector_insert_imm(&b, sum[1], x, 0);
        sum[0] =
            nir_fadd(&b, sum[0],
                     &texture_lod(&b, 1, nir_channels(&b, first, 3), nir_imm_float(&b, 0.0f))->def);
    }
    for (unsigned k = 0; k < 2u; k++)
        nir_store_output(&b, sum[k], zero, .write_mask = 0xf, .src_type = nir_type_float32,
                         .io_semantics.location = k ? VARYING_SLOT_TEX0 : VARYING_SLOT_POS);
    b.shader->info.io_lowered = true;
    nir_shader_gather_info(b.shader, b.impl);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal);
    return vs;
}
/* Packed attributes read so take only the link's step that unpacks for each reader, for the plain
 * layout. A layout with a bias, a scale or a coordinate of its own does not get that step, as its
 * draw has the plain one. */
static void vertex_unpack_step(void)
{
    static const struct sgx535_vertex_tc plain[2] = {{VARYING_SLOT_TEX0, 4, 0},
                                                     {VARYING_SLOT_TEX0, 2, 0}},
                                         twin[2] = {{VARYING_SLOT_TEX0, 4, 0},
                                                    {VARYING_SLOT_TEX0 | SGX535_VERTEX_TWIN, 2, 0}};
    struct poulsback_vertex_shader *vs = unpack_shader(0);
    for (unsigned packed = 0; vs && packed < 2u; packed++) {
        const struct poulsback_vertex_bias bias = {.word = {{0x3a000000u, 0x3a000000u}}},
                                           scale = {.scale = {{0x3f000000u, 0x3f000000u}},
                                                    .scaled = 1u};
        uint8_t components[SGX535_VERTEX_INPUTS];
        memset(components, packed ? 4 | SGX535_VERTEX_HALF : 4, sizeof(components));
        CHECK(first_step(&vs->ir, components, plain, 2, NULL) ==
              (packed ? SGX535_VERTEX_STEP_UNPACK : SGX535_VERTEX_STEP_ORDINARY));
        CHECK(poulsback_vertex_shader_program_biased(vs, components, plain, 2, 0, NULL, NULL));
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, NULL, NULL) ==
              packed);
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, plain, 2, 0, NULL, &bias) ==
              packed);
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, plain, 2, 0, NULL, &scale) ==
              packed);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, plain, 2, 0, NULL, NULL));
    }
    poulsback_vertex_shader_destroy(vs);
}

/* The same beside an RGBA32F texture and as many uniforms as fit without it: the plain layout links
 * with uniforms read from the draw's copy, packed attributes also then by the step that unpacks for
 * each reader. A layout with coordinates of its own gets neither, as its draw has the plain one. */
static void vertex_unpack_fetched(void)
{
    static const struct sgx535_vertex_tc plain[2] = {{VARYING_SLOT_TEX0, 4, 0},
                                                     {VARYING_SLOT_TEX0, 2, 0}},
                                         twin[2] = {{VARYING_SLOT_TEX0, 4, 0},
                                                    {VARYING_SLOT_TEX0 | SGX535_VERTEX_TWIN, 2, 0}};
    static struct poulsback_fragment_texture t[SGX535_VERTEX_SAMPLERS];
    struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS];
    struct poulsback_vertex_shader *vs = unpack_shader(118);
    t[1].plane_bytes = 0x4000u;
    t[1].form.result = SGX535_FS_RESULT_F32X4;
    poulsback_vertex_forms(2u, t, forms);
    CHECK(vs && !vs->ir.cb0_words);
    for (unsigned packed = 0; vs && packed < 2u; packed++) {
        uint8_t components[SGX535_VERTEX_INPUTS];
        memset(components, packed ? 4 | SGX535_VERTEX_HALF : 4, sizeof(components));
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, twin, 2, 0, forms, NULL));
        const struct poulsback_frame_gpu_program *got =
            poulsback_vertex_shader_program_biased(vs, components, plain, 2, 0, forms, NULL);
        CHECK(got && got->temps <= SGX535_VERTEX_TEMPS && program_ir(vs)->cb0_words);
        CHECK(first_step(program_ir(vs), components, plain, 2, forms) ==
              (packed ? SGX535_VERTEX_STEP_UNPACK : SGX535_VERTEX_STEP_ORDINARY));
    }
    poulsback_vertex_shader_destroy(vs);
}

/* The two ways a mat4 reaches scratch in a draw (vertex_array_link's cases on a vec4[4]): the
 * trees' program links for a layout of no texture coordinate and for one with, whose 24 held values
 * pass 48 temporaries, only by the third step, and the shader keeps a scratch program the textured
 * layout takes; 3 more padding words and the trees pass the IR cap, so scratch is the shader's
 * program from the start. The words are the vec4[4]'s in both. Without held values the trees link
 * in their own order for the textured layout, which still takes scratch. */
static void vertex_matrix_link(void)
{
    static const struct sgx535_vertex_tc tc[1] = {{VARYING_SLOT_TEX0, 4, 0}};
    static struct sgx535_vertex_code bare, textured[2];
    static struct sgx535_vertex_nir_program ir[2];
    uint8_t components[SGX535_VERTEX_INPUTS];
    const char *refusal = NULL;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned at = 0; at < 4u; ++at) {
        const unsigned matrix = at & 1u;
        const bool own_order = !(at >> 1);
        nir_shader *shader =
            array_shader_padded(false, 4, own_order ? 396 : 376, own_order ? 0 : 24, matrix);
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        const struct poulsback_frame_gpu_program *got;
        ralloc_free(shader);
        CHECK(vs && !refusal && vs->scratch);
        CHECK(sgx535_vertex_nir_link(&vs->ir, components, NULL, 0, &bare) == SGX535_VERTEX_OK);
        CHECK(first_step(&vs->ir, components, tc, 1, NULL) ==
              (own_order ? SGX535_VERTEX_STEP_OWN_ORDER : SGX535_VERTEX_STEP_ALL_TEMPS));
        CHECK(sgx535_vertex_nir_link(vs->scratch, components, tc, 1, &textured[matrix]) ==
              SGX535_VERTEX_OK);
        got = poulsback_vertex_shader_program_biased(vs, components, tc, 1, 0, NULL, NULL);
        CHECK(got && vs->use_scratch && same_words(got, &textured[matrix]));
        got = poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL);
        CHECK(got && !vs->use_scratch && same_words(got, &bare));
        poulsback_vertex_shader_destroy(vs);
        /* the trees are refused: the entry gives the scratch program */
        shader = array_shader_padded(false, 4, 379, 24, matrix);
        CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, shader, &ir[matrix]) == SGX535_VERTEX_OK &&
              vertex_ops(&ir[matrix], SGX535_VERTEX_LOCAL_AREA) == 1);
        ralloc_free(shader);
    }
    CHECK(textured[0].instruction_count == textured[1].instruction_count &&
          textured[0].temps == textured[1].temps &&
          !memcmp(textured[0].words, textured[1].words, 8u * textured[0].instruction_count));
    CHECK(ir[0].count == ir[1].count && ir[0].constant_count == ir[1].constant_count);
    glsl_type_singleton_decref();
}

/* A shader that writes CLIP_DIST0 (the distances of planes 0 to 3) as st's nir_lower_clip_vs does. */
static nir_shader *clip_shader(void)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "clip");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *dist =
        nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "dist");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    dist->data.location = VARYING_SLOT_CLIP_DIST0;
    nir_def *v = nir_load_var(&b, in);
    nir_store_var(&b, pos, v, 0xf);
    nir_store_var(&b, dist, nir_fneg(&b, v), 0xf);
    return b.shader;
}
/* The user clip planes in a variant's key (poulsback_vertex.c): each mask is a program of its own,
 * three USE instructions longer for every plane, and a draw of the same mask gets that program
 * again; a plane whose distance the shader does not write links for no draw, without costing the
 * masks that link their variants; mask 0 is the program of a draw without planes. */
static void vertex_clip_link(void)
{
    uint8_t components[SGX535_VERTEX_INPUTS];
    const struct poulsback_frame_gpu_program *plain, *one, *two;
    struct poulsback_vertex_shader *vs;
    const char *refusal = NULL;
    nir_shader *shader;
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    shader = clip_shader();
    vs = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs && !refusal);
    plain = poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL);
    one = poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x1, NULL, NULL);
    two = poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x5, NULL, NULL);
    CHECK(plain && one && two && plain != one && one != two && plain != two);
    CHECK(one->instruction_count == plain->instruction_count + 3u &&
          two->instruction_count == plain->instruction_count + 6u);
    CHECK(poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL) == plain &&
          poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x1, NULL, NULL) == one &&
          poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x5, NULL, NULL) == two);
    /* planes 4 to 7 are CLIP_DIST1's, which the shader does not write */
    CHECK(!poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x10, NULL, NULL));
    CHECK(!poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x10, NULL, NULL));
    CHECK(poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0x5, NULL, NULL) == two &&
          poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL) == plain);
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}
/* The most dwords of a vertex by chip (create_vs, poulsback_context_state.c): ten coordinate sets
 * of four fill 44, which either draws; a clip plane more only on GMA 500, which refuses nothing GL
 * reaches. A smaller vertex of the same shader links after a refusal. */
static void vertex_output_limit(void)
{
    static const struct {
        int device;
        bool more;
    } chips[] = {{0x8108, true}, {0x8109, true}, {0x4102, false}, {0, false}};
    static struct poulsback_context c;
    uint8_t components[SGX535_VERTEX_INPUTS];
    struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS] = {{0}};
    glsl_type_singleton_init_or_ref();
    memset(components, 4, sizeof(components));
    for (unsigned t = 0; t < 10u; t++)
        tc[t] = (struct sgx535_vertex_tc){(uint16_t)(VARYING_SLOT_VAR0 + t), 4, 0, 0, 0};
    tc[10] = (struct sgx535_vertex_tc){SGX535_VERTEX_POINT_SIZE, 1, 0, 0, 0};
    for (unsigned k = 0; k < ARRAY_SIZE(chips); k++) {
        struct pipe_screen screen = {.caps = {.device_id = chips[k].device}};
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR, .ir.nir = clip_shader()};
        memset(&c, 0, sizeof(c));
        list_inithead(&c.states);
        poulsback_context_state_init(&c);
        c.base.screen = &screen;
        struct state *s = c.base.create_vs_state(&c.base, &ps);
        CHECK(s && s->u.vs.gpu);
        struct poulsback_vertex_shader *vs = s->u.vs.gpu;
        CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 10, 0, NULL, NULL));
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, tc, 10, 1, NULL, NULL) ==
              !chips[k].more);
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, tc, 11, 0xf, NULL, NULL) ==
              !chips[k].more);
        CHECK(poulsback_vertex_shader_program_biased(vs, components, tc, 9, 0xf, NULL, NULL));
        c.base.delete_vs_state(&c.base, s);
    }
    glsl_type_singleton_decref();
}

/* The context's draw (gpu_draw, poulsback_context.c) with a program that has a scratch area: a draw
 * of no vertices passes the program, the constants and the area (and draws nothing: 1), the
 * shader's link fallback included; an area the encoder refuses ends it there, named. The
 * rasterizer's enabled user clip planes are the program's (CLIP_PLANES). */
static int draw_of(struct poulsback_context *c, struct poulsback_vertex_shader *gpu,
                   enum mesa_prim mode, const struct pipe_rasterizer_state *rs, unsigned elements,
                   const char **refusal)
{
    static struct state vs, fs, raster, ve;
    static uint8_t cb0[64];
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "local-draw");
    const struct pipe_draw_info info = {.mode = mode};
    const struct pipe_draw_start_count_bias none = {.count = 0};
    int result;
    struct poulsback_sampler_bank *bank = c->samplers;
    *refusal = NULL;
    memset(c, 0, sizeof(*c));
    c->samplers = bank;
    fs.u.fs.backend = poulsback_fragment_create(SGX_USE_SGX535, b.shader, refusal);
    CHECK(fs.u.fs.backend && !*refusal);
    vs.u.vs.gpu = gpu;
    ve.u.ve.count = elements;
    ve.u.ve.components[0] = 4;
    c->bound[VS] = &vs;
    c->bound[FS] = &fs;
    raster.u.raster = *rs;
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    c->vb_count = 1;
    c->constant[0].data = cb0;
    c->constant[0].bytes = sizeof(cb0);
    result = gpu_draw(c, &info, NULL, &none, 1, false);
    *refusal = c->refusal;
    poulsback_fragment_destroy(fs.u.fs.backend);
    ralloc_free(b.shader);
    return result;
}
static int local_draw(struct poulsback_context *c, struct poulsback_vertex_shader *gpu,
                      unsigned elements, uint8_t clip_planes, const char **refusal)
{
    const struct pipe_rasterizer_state rs = {.clip_plane_enable = clip_planes};
    return draw_of(c, gpu, MESA_PRIM_TRIANGLES, &rs, elements, refusal);
}
/* A program past a resource limit of the GPU fails the GLSL link (link_construct: a construct does
 * not). st/mesa compiles each linked stage's default variant at link time with report_compile_error
 * set and turns error_message into the link's error, so create_*_state then returns no CSO and
 * names the limit; the context stays healthy. Without the flag (a draw's variant, util shaders)
 * there is a refused CSO, whose draws are skipped by name. Each program is LENGTH dependent
 * multiply-adds, past the stage's instruction limit (FS 2048, VS 4095 IR). */
#define LONG_WIDE 0x10000u    /* LENGTH values that are all live at once */
#define LONG_TEXTURE 0x20000u /* FS: the sum plus a texture read (implicit LOD) of the varying */
static nir_shader *long_shader(mesa_shader_stage stage, unsigned length)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(stage, &options, "long");
    nir_def *zero = nir_imm_int(&b, 0), *x, *uv = NULL;
    if (stage == MESA_SHADER_FRAGMENT) {
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        uv = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        x = nir_channel(&b, uv, 0);
    } else {
        x = nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_float32);
    }
    if (length & LONG_WIDE) {
        /* every value live to the end: the chain's results summed in reverse order */
        static nir_def *value[1024];
        const unsigned n = length & ~(LONG_WIDE | LONG_TEXTURE);
        for (unsigned k = 0; k < n; k++)
            x = value[k] = nir_ffma(&b, x, x, nir_imm_float(&b, 0.5f)); /* one constant */
        for (unsigned k = n - 1u; k-- > 0;)
            x = nir_fadd(&b, x, value[k]);
    } else {
        for (unsigned k = 0; k < length; k++)
            x = nir_ffma(&b, x, x, nir_imm_float(&b, 0.5f + (float)k / 4096.0f));
    }
    if (stage == MESA_SHADER_FRAGMENT && (length & LONG_TEXTURE)) {
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->texture_index = tex->sampler_index = 0;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        x = nir_fadd(&b, x, nir_channel(&b, &tex->def, 0));
    }
    if (stage == MESA_SHADER_FRAGMENT) {
        nir_store_output(&b, nir_vec4(&b, x, x, x, x), zero, .write_mask = 15,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
    } else {
        nir_variable *pos =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
        pos->data.location = VARYING_SLOT_POS;
        nir_store_var(&b, pos, nir_vec4(&b, x, x, x, x), 0xf);
    }
    nir_validate_shader(b.shader, "long");
    return b.shader;
}
static void link_refusal(void)
{
    static struct poulsback_context d;
    static struct pipe_screen screen;
    static const struct {
        mesa_shader_stage stage;
        unsigned length;
        bool linked; /* the CSO is made (the draws refuse): only the link's trial sees it */
    } cases[] = {{MESA_SHADER_FRAGMENT, 2100, false},
                 {MESA_SHADER_VERTEX, 4100, false},
                 {MESA_SHADER_VERTEX, LONG_WIDE | 300, true}};
    glsl_type_singleton_init_or_ref();
    memset(&d, 0, sizeof(d));
    list_inithead(&d.states);
    poulsback_context_state_init(&d);
    poulsback_nir_screen_init(&screen);
    d.base.screen = &screen;
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        const bool fs = cases[k].stage == MESA_SHADER_FRAGMENT;
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                       .ir.nir = long_shader(cases[k].stage, cases[k].length)};
        struct state *s =
            fs ? d.base.create_fs_state(&d.base, &ps) : d.base.create_vs_state(&d.base, &ps);
        /* no flag: the CSO without a GPU program, as before */
        if (s && !fs && !s->u.vs.gpu == cases[k].linked)
            fprintf(stderr, "link refusal case %u: create %s (%s)\n", k,
                    s->u.vs.gpu ? "made the program" : "refused", s->u.vs.refusal);
        CHECK(s && !d.error && (fs ? s->u.fs.refused : !s->u.vs.gpu == !cases[k].linked));
        if (s && fs)
            d.base.delete_fs_state(&d.base, s);
        else if (s)
            d.base.delete_vs_state(&d.base, s);
        /* the link's compile: no CSO, the reason in the message, the context healthy */
        ps = (struct pipe_shader_state){.type = PIPE_SHADER_IR_NIR,
                                        .ir.nir = long_shader(cases[k].stage, cases[k].length),
                                        .report_compile_error = true};
        s = fs ? d.base.create_fs_state(&d.base, &ps) : d.base.create_vs_state(&d.base, &ps);
        /* the message says the program cannot run and names the limit */
        CHECK(!s && ps.error_message &&
              strstr(ps.error_message, fs ? "poulsback: fragment program cannot run on the GPU: "
                                          : "poulsback: vertex program cannot run on the GPU: ") &&
              !d.error);
        if (!(!s && ps.error_message))
            fprintf(stderr, "link refusal %s: CSO %p, message %s\n", fs ? "FS" : "VS", (void *)s,
                    ps.error_message ? ps.error_message : "(none)");
        if (s && fs)
            d.base.delete_fs_state(&d.base, s);
        else if (s)
            d.base.delete_vs_state(&d.base, s);
        free(ps.error_message);
        /* a program the GPU takes links as before */
        ps = (struct pipe_shader_state){.type = PIPE_SHADER_IR_NIR,
                                        .ir.nir = long_shader(cases[k].stage, 8),
                                        .report_compile_error = true};
        s = fs ? d.base.create_fs_state(&d.base, &ps) : d.base.create_vs_state(&d.base, &ps);
        CHECK(s && !ps.error_message && (fs ? !s->u.fs.refused : s->u.vs.gpu != NULL));
        if (s && fs)
            d.base.delete_fs_state(&d.base, s);
        else if (s)
            d.base.delete_vs_state(&d.base, s);
    }
    /* 80 values live at once (more than the 64 temporaries) compile under the program's own key
     * only by the spill (docs/internals/compiler/fragment.md#temporaries-by-spill), and such a
     * program links. With a texture read of implicit LOD a draw's sampler form that is not the
     * PDS's direct read (an NPOT LINEAR apron, a wrap in USE) makes it a quad program, which
     * takes the spill too. */
    for (unsigned texture = 0; texture < 2; texture++) {
        const unsigned length = LONG_WIDE | (texture ? LONG_TEXTURE : 0) | 80u;
        nir_shader *shader = long_shader(MESA_SHADER_FRAGMENT, length);
        struct sgx535_fs_nir *ir = calloc(1, sizeof(*ir));
        struct sgx535_fs_program *program = calloc(1, sizeof(*program));
        CHECK(ir && program);
        if (ir && program) {
            /* the premise: its own key compiles it, by the spill alone */
            CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, ir) == SGX535_FS_OK);
            CHECK(sgx535_fs_compile(ir->ir, ir->count, &ir->key, program) == SGX535_FS_OK);
            bool local = false;
            for (uint32_t k = 1; k < program->constant_count; k++)
                local |= program->constant[k].kind == SGX535_FS_CONSTANT_LOCAL;
            CHECK(local);
            for (unsigned sampler = 0; texture && sampler < 2; sampler++) {
                struct sgx535_fs_key key = ir->key;
                key.sampler[0].linear = !sampler;
                if (sampler)
                    key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = SGX535_FS_WRAP_REPEAT;
                CHECK(sgx535_fs_compile(ir->ir, ir->count, &key, program) == SGX535_FS_OK);
            }
            if (POULSBACK_SELFCHECK) { /* a release build does not read the switch */
                sgx535_fs_no_spill = true;
                CHECK(sgx535_fs_compile(ir->ir, ir->count, &ir->key, program) ==
                          SGX535_FS_ERR_LIMIT &&
                      program->reason && !strcmp(program->reason, "temporaries"));
                sgx535_fs_no_spill = false;
            }
        }
        free(ir), free(program);
        ralloc_free(shader);
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                       .ir.nir = long_shader(MESA_SHADER_FRAGMENT, length),
                                       .report_compile_error = true};
        struct state *s = d.base.create_fs_state(&d.base, &ps);
        CHECK(s && !ps.error_message && !s->u.fs.refused && !d.error);
        if (!s || ps.error_message)
            fprintf(stderr, "link refusal spill %u: CSO %p, message %s\n", texture, (void *)s,
                    ps.error_message ? ps.error_message : "(none)");
        if (s)
            d.base.delete_fs_state(&d.base, s);
        free(ps.error_message);
        /* without the flag (a draw's variant, an ARB program) the CSO is made as before */
        ps = (struct pipe_shader_state){.type = PIPE_SHADER_IR_NIR,
                                        .ir.nir = long_shader(MESA_SHADER_FRAGMENT, length)};
        s = d.base.create_fs_state(&d.base, &ps);
        CHECK(s && !s->u.fs.refused && !d.error);
        if (s)
            d.base.delete_fs_state(&d.base, s);
    }
    glsl_type_singleton_decref();
}
/* A gradient's colour lookup: a per-pixel position X (a varying) at or past the first of STOPS
 * floats of a uniform table is searched in the table, from the second entry up to a uniform count
 * N, by a loop whose exit compares X with the entry the loop's index selects; the colour is then
 * read from a second uniform table, of vec4s, at the index before the one found (transparent
 * black before the first stop). Dwords: N at 0, the stops at 4, the colours at 4 + STOPS. The
 * exit's condition reads an indexed uniform in a per-pixel loop inside a per-pixel branch: the
 * loop draws with the branch as its first exit. SLOPE adds X's gradient to the colour, which no
 * per-pixel loop has beside it. */
static nir_shader *stop_search_shader(unsigned stops, bool slope)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "stop-search");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
    nir_variable *color = nir_local_variable_create(b.impl, glsl_vec4_type(), "color");
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *x = nir_channel(&b,
                             nir_load_interpolated_input(
                                 &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
                                 .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1}),
                             0);
    nir_def *n =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_store_var(&b, color, nir_imm_vec4(&b, 0, 0, 0, 0), 15);
    nir_push_if(&b, nir_fge(&b, x,
                            nir_load_uniform(&b, 1, 32, zero, .base = 4, .range = stops,
                                             .dest_type = nir_type_float32)));
    {
        nir_store_var(&b, i, nir_imm_int(&b, 1), 1);
        nir_push_loop(&b);
        {
            nir_def *at = nir_load_var(&b, i);
            nir_break_if(&b, nir_ige(&b, at, n));
            nir_break_if(&b, nir_flt(&b, x,
                                     nir_load_uniform(&b, 1, 32, at, .base = 4, .range = stops,
                                                      .dest_type = nir_type_float32)));
            nir_store_var(&b, i, nir_iadd_imm(&b, at, 1), 1);
        }
        nir_pop_loop(&b, NULL);
        nir_def *before = nir_imul_imm(&b, nir_iadd_imm(&b, nir_load_var(&b, i), -1), 4);
        nir_store_var(&b, color,
                      nir_load_uniform(&b, 4, 32, before, .base = 4 + stops, .range = 4 * stops,
                                       .dest_type = nir_type_float32),
                      15);
    }
    nir_pop_if(&b, NULL);
    nir_def *result = nir_load_var(&b, color);
    if (slope)
        result = nir_fadd(&b, result, nir_ddx(&b, x));
    nir_store_output(&b, result, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "stop search");
    return b.shader;
}
/* A construct the GPU path does not take leaves a linked program: the link's compile
 * (report_compile_error) makes the refused CSO, with no message, its reason named for its skipped
 * draws, as the compile without the flag does. glamor (xserver's glamor_link_glsl_prog) ends the
 * X server on any failed link: its gradient programs (18 stops) have this shape without the slope,
 * and those draw. */
static void link_construct(void)
{
    static struct poulsback_context d;
    static struct pipe_screen screen;
    static const char reason[] = "indexed uniform in a branch condition";
    glsl_type_singleton_init_or_ref();
    memset(&d, 0, sizeof(d));
    list_inithead(&d.states);
    poulsback_context_state_init(&d);
    poulsback_nir_screen_init(&screen);
    d.base.screen = &screen;
    for (unsigned form = 0; form < 4; form++) {
        const bool flag = form & 1u, slope = form & 2u;
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                       .ir.nir = stop_search_shader(18, slope),
                                       .report_compile_error = flag};
        struct state *s = d.base.create_fs_state(&d.base, &ps);
        if (!s || ps.error_message || s->u.fs.refused != slope)
            fprintf(stderr, "link construct %u: CSO %p, refusal %s, message %s\n", form, (void *)s,
                    s ? s->u.fs.refusal : "(none)", ps.error_message ? ps.error_message : "(none)");
        CHECK(s && !ps.error_message && !d.error && s->u.fs.refused == slope &&
              (!slope || !strcmp(s->u.fs.refusal, reason)));
        if (s)
            d.base.delete_fs_state(&d.base, s);
        free(ps.error_message);
    }
    /* the vertex stage alike: a read of an array sampler links, the CSO keeps the reason and its
     * draw is refused with it (gpu_draw: the caller skips and names it) */
    for (unsigned flag = 0; flag < 2; flag++) {
        static struct poulsback_context c;
        static struct state fs, raster, ve;
        const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES};
        const struct pipe_draw_start_count_bias none = {.count = 0};
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                       .ir.nir = texture_shader(TEX_ARRAY),
                                       .report_compile_error = flag};
        struct state *s = d.base.create_vs_state(&d.base, &ps);
        if (!s || ps.error_message || s->u.vs.gpu)
            fprintf(stderr, "link construct VS %u: CSO %p, message %s\n", flag, (void *)s,
                    ps.error_message ? ps.error_message : "(none)");
        CHECK(s && !ps.error_message && !d.error && s->kind == VS && !s->u.vs.gpu &&
              strstr(s->u.vs.refusal, "vertex texture dimension"));
        if (s && !s->u.vs.gpu) {
            memset(&c, 0, sizeof(c));
            c.bound[VS] = s;
            c.bound[FS] = &fs;
            c.bound[RASTER] = &raster;
            c.bound[ELEMENTS] = &ve;
            CHECK(gpu_draw(&c, &info, NULL, &none, 1, false) == -EOPNOTSUPP &&
                  c.refusal == s->u.vs.refusal && !c.error);
        }
        if (s)
            d.base.delete_vs_state(&d.base, s);
        free(ps.error_message);
    }
    glsl_type_singleton_decref();
}
/* The vertex link trial at the edge: N steps of sum = ffma(sum * y, w, z) over one element's
 * components, two IR instructions each, which with a vec4 element pass
 * SGX535_VERTEX_MAX_INSTRUCTIONS by a few in a link. With a vec3 element w reads 1.0 and each
 * step's multiply joins its sum (vertex.c fuse): the program draws in half the instructions. The
 * link's trial must not refuse it for the vec4 form (docs/internals/compiler/vertex.md). */
static nir_shader *narrow_element_shader(unsigned n)
{
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "narrow-element");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_def *a, *sum;
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    a = nir_load_var(&b, in);
    sum = nir_channel(&b, a, 0);
    for (unsigned k = 0; k < n; k++)
        sum = nir_ffma(&b, nir_fmul(&b, sum, nir_channel(&b, a, 1)), nir_channel(&b, a, 3),
                       nir_channel(&b, a, 2));
    nir_store_var(&b, pos, nir_vec4(&b, sum, sum, sum, sum), 0xf);
    nir_validate_shader(b.shader, "narrow element");
    return b.shader;
}
enum { NARROW_STEPS = SGX535_VERTEX_MAX_INSTRUCTIONS / 2 - 1 };
static void vertex_trial_narrow(void)
{
    static struct poulsback_context d;
    static struct pipe_screen screen;
    uint8_t components[SGX535_VERTEX_INPUTS];
    const char *refusal;
    glsl_type_singleton_init_or_ref();
    nir_shader *shader = narrow_element_shader(NARROW_STEPS);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs != NULL);
    if (vs) {
        /* the premise: vec4 elements do not link, vec3 ones do */
        memset(components, 4, sizeof(components));
        CHECK(!poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL));
        memset(components, 3, sizeof(components));
        CHECK(poulsback_vertex_shader_program_biased(vs, components, NULL, 0, 0, NULL, NULL));
        refusal = poulsback_vertex_shader_trial(vs);
        if (refusal)
            fprintf(stderr, "vertex trial narrow: refused (%s)\n", refusal);
        CHECK(!refusal);
        poulsback_vertex_shader_destroy(vs);
    }
    /* the link: the CSO is made */
    memset(&d, 0, sizeof(d));
    list_inithead(&d.states);
    poulsback_context_state_init(&d);
    poulsback_nir_screen_init(&screen);
    d.base.screen = &screen;
    struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                   .ir.nir = narrow_element_shader(NARROW_STEPS),
                                   .report_compile_error = true};
    struct state *s = d.base.create_vs_state(&d.base, &ps);
    CHECK(s && s->u.vs.gpu && !ps.error_message && !d.error);
    if (s)
        d.base.delete_vs_state(&d.base, s);
    free(ps.error_message);
    glsl_type_singleton_decref();
}
/* The context's draw of a textured vertex shader (gpu_draw): the draw captures the sampled units
 * before it links, so a unit with no state and view bound is the draw's refusal, named, no
 * program is linked and the context goes on. */
static void vertex_texture_refused(void)
{
    static struct poulsback_context c;
    static struct pipe_screen screen;
    struct poulsback_vertex_shader *gpu;
    const char *refusal;
    nir_shader *shader;
    glsl_type_singleton_init_or_ref();
    shader = texture_shader(TEX_TWO_UNITS);
    gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(gpu);
    c.base.screen = &screen;
    CHECK(!poulsback_sampler_bank_create(&c.base, &c.samplers));
    CHECK(local_draw(&c, gpu, 1, 0, &refusal) == -EOPNOTSUPP && refusal &&
          !strcmp(refusal, "a sampler unit without a state and view") && !c.error);
    CHECK(!gpu->variant[0].layout.used);
    CHECK(!poulsback_sampler_bank_close(c.samplers) && !poulsback_sampler_bank_destroy(c.samplers));
    c.samplers = NULL;
    poulsback_vertex_shader_destroy(gpu);
    /* a program the backend refuses (an array sampler) is a CSO without a GPU program that keeps
     * the reason: the skipped draws' line names it, not just "no GPU program" */
    {
        static struct poulsback_context d;
        struct pipe_shader_state ps = {.type = PIPE_SHADER_IR_NIR,
                                       .ir.nir = texture_shader(TEX_ARRAY)};
        struct state *refused;
        memset(&d, 0, sizeof(d));
        list_inithead(&d.states);
        poulsback_context_state_init(&d);
        refused = d.base.create_vs_state(&d.base, &ps);
        CHECK(refused && !d.error && refused->kind == VS && !refused->u.vs.gpu &&
              strstr(refused->u.vs.refusal, "a vertex program the GPU path refused") &&
              strstr(refused->u.vs.refusal, "vertex texture dimension"));
        d.base.delete_vs_state(&d.base, refused);
    }
    glsl_type_singleton_decref();
}
/* A point draw's size under the rasterizer st hands over: the program's store reaches the draw
 * when the rasterizer takes the size per vertex; otherwise the state size does, and for 1 that is
 * the default, not the program's store (desktop GL, GL_VERTEX_PROGRAM_POINT_SIZE off,
 * glPointSize 1: st lowers nothing then). The draw's program keeps the clamp's instructions in
 * the first case and has the ones of a program without the output in the second. */
static void vertex_draw_point_size(void)
{
    static struct poulsback_context c, d;
    static const struct {
        bool per_vertex;
        float size;
        bool smooth;
    } state[] = {{true, 1.0f, false},  {true, 8.0f, false},  {false, 1.0f, false},
                 {false, 3.0f, false}, {false, 0.5f, false}, {true, 1.0f, true},
                 {false, 1.0f, true},  {false, 3.0f, true}};
    struct poulsback_vertex_shader *none;
    uint32_t honoured, dropped;
    struct state *s;
    const char *refusal;
    nir_shader *shader;
    glsl_type_singleton_init_or_ref();
    s = point_size_create(&c, point_size_shader(POINT_PROGRAM));
    honoured = point_size_link(s->u.vs.gpu, true);
    c.base.delete_vs_state(&c.base, s);
    shader = point_size_shader(POINT_NONE);
    none = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    dropped = point_size_link(none, true);
    poulsback_vertex_shader_destroy(none);
    CHECK(dropped < honoured);
    for (unsigned k = 0; k < ARRAY_SIZE(state); ++k) {
        /* the size as create_rasterizer keeps it */
        const struct pipe_rasterizer_state rs = {
            .point_size_per_vertex = state[k].per_vertex,
            .point_smooth = state[k].smooth,
            .point_size =
                (state[k].per_vertex ? POULSBACK_POINT_SIZE_MAX : state[k].size) + state[k].smooth};
        const bool ignored = !state[k].per_vertex && state[k].size == 1.0f;
        s = point_size_create(&c, point_size_shader(POINT_PROGRAM));
        CHECK(draw_of(&d, s->u.vs.gpu, MESA_PRIM_POINTS, &rs, 1, &refusal) == 1 && !refusal);
        CHECK(s->u.vs.gpu->variant[0].layout.tc[0].location ==
                  (SGX535_VERTEX_POINT_SIZE | (ignored ? SGX535_VERTEX_UNWRITTEN : 0) |
                   (state[k].smooth ? SGX535_VERTEX_LARGER : 0)) &&
              (state[k].smooth || s->u.vs.gpu->variant[0].program.instruction_count ==
                                      (ignored ? dropped : honoured)));
        c.base.delete_vs_state(&c.base, s);
    }
    glsl_type_singleton_decref();
}
static void vertex_draw_local(void)
{
    static struct poulsback_context c;
    struct poulsback_local_area local;
    struct poulsback_vertex_shader *gpu;
    const char *refusal;
    nir_shader *shader;
    glsl_type_singleton_init_or_ref();

    /* no area: a program of the trees */
    shader = mixed_shader(false);
    gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(gpu && local_draw(&c, gpu, 1, 0, &refusal) == 1 && !refusal);
    CHECK(poulsback_vertex_shader_local_area(gpu, &local) && !local.slot);
    poulsback_vertex_shader_destroy(gpu);

    /* the scratch program from the start (the nest), and the one a link fallback gives; the
     * position is what the arrays' entries give, as the draw takes no other output */
    for (unsigned s = 0; s < 2u; ++s) {
        shader = array_shader(s == 0, s == 0 ? 11 : 8);
        nir_foreach_shader_out_variable(var, shader) var->data.location =
            var->data.location == VARYING_SLOT_POS ? VARYING_SLOT_TEX0 : VARYING_SLOT_POS;
        gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
        ralloc_free(shader);
        CHECK(gpu && (s == 0) == !gpu->scratch);
        CHECK(local_draw(&c, gpu, 1, 0, &refusal) == 1 && !refusal);
        CHECK(gpu->use_scratch == (s == 1u) && poulsback_vertex_shader_local_area(gpu, &local) &&
              local.slot && local.stride == (s == 0 ? 176u : 128u) &&
              local.bytes == sgx535_use_local_area_bytes(SGX_USE_SGX535, local.stride));
        /* a second area, or none the encoder can place, has no draw */
        {
            struct sgx535_vertex_nir_program *ir = gpu->use_scratch ? gpu->scratch : &gpu->ir;
            ir->constant[ir->constant_count++] =
                (struct sgx535_vertex_constant){SGX535_VERTEX_LOCAL, local.stride};
            /* the IR edited after it was made: its facts found again */
            if (gpu->use_scratch)
                gpu->scratch_facts = facts_of(gpu->scratch);
            else
                gpu->ir_facts = facts_of(&gpu->ir);
        }
        CHECK(!poulsback_vertex_shader_local_area(gpu, &local));
        CHECK(local_draw(&c, gpu, 1, 0, &refusal) == -EOPNOTSUPP && refusal &&
              !strcmp(refusal, "scratch area"));
        poulsback_vertex_shader_destroy(gpu);
    }

    /* user clip planes are no refusal: the planes a shader writes link, the others have no program */
    shader = clip_shader();
    gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(gpu && local_draw(&c, gpu, 1, 0x0f, &refusal) == 1 && !refusal);
    CHECK(local_draw(&c, gpu, 1, 0x10, &refusal) == -EOPNOTSUPP && refusal &&
          !strcmp(refusal, "program for the elements"));
    CHECK(local_draw(&c, gpu, 1, 0x01, &refusal) == 1 && !refusal);
    poulsback_vertex_shader_destroy(gpu);
    glsl_type_singleton_decref();
}

/* A vertex shader that reads no input (piglit's no-vertex-data cases) is bound with an empty
 * element list: its draw takes the normal path, as a one-element draw does (the planner adds the
 * dummy element, test_vertex_elements.c) and the context goes on; a shader that reads an input
 * under an empty list is still refused by name. */
static void vertex_draw_no_inputs(void)
{
    static struct poulsback_context c;
    struct poulsback_vertex_shader *gpu;
    const char *refusal;
    nir_shader *shader;
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "no-inputs");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    glsl_type_singleton_init_or_ref();
    pos->data.location = VARYING_SLOT_POS;
    nir_store_var(&b, pos, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
    gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(gpu && !refusal && !poulsback_vertex_shader_inputs(gpu));
    CHECK(local_draw(&c, gpu, 0, 0, &refusal) == 1 && !refusal && !c.error);
    CHECK(local_draw(&c, gpu, 1, 0, &refusal) == 1 && !refusal && !c.error);
    poulsback_vertex_shader_destroy(gpu);

    shader = mixed_shader(false);
    gpu = poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(gpu && poulsback_vertex_shader_inputs(gpu));
    CHECK(local_draw(&c, gpu, 0, 0, &refusal) == -EOPNOTSUPP && refusal &&
          !strcmp(refusal, "element count") && !c.error);
    poulsback_vertex_shader_destroy(gpu);
    glsl_type_singleton_decref();
}

static void depth_only_fragment(void)
{
    static struct poulsback_context c;
    static struct state raster, depth, blend;
    struct pipe_resource zs = {.format = PIPE_FORMAT_Z24_UNORM_S8_UINT};
    struct pipe_resource colour = {.format = PIPE_FORMAT_B8G8R8A8_UNORM};
    const struct nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "depth-only");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);

    c.bound[RASTER] = &raster;
    c.bound[DEPTH] = &depth;
    c.bound[BLEND] = &blend;
    c.fb.width = c.fb.height = 64;
    c.fb.zsbuf = (struct pipe_surface){.texture = &zs, .format = zs.format};
    depth.u.depth.depth_enabled = true;
    depth.u.depth.depth_writemask = true;
    depth.u.depth.depth_func = PIPE_FUNC_LESS;
    depth.u.depth.stencil[0] = (struct pipe_stencil_state){.enabled = true,
                                                           .func = PIPE_FUNC_ALWAYS,
                                                           .valuemask = 0xff,
                                                           .writemask = 0xff,
                                                           .fail_op = PIPE_STENCIL_OP_KEEP,
                                                           .zfail_op = PIPE_STENCIL_OP_INCR,
                                                           .zpass_op = PIPE_STENCIL_OP_REPLACE};
    c.stencil_ref.ref_value[0] = 0xc6;
    blend.u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    const struct poulsback_fragment_state *packed = poulsback_context_fragment_state(&c, false);
    CHECK(packed && !packed->key.colormask && !packed->isp.colormask);
    CHECK(packed->key.target == SGX535_FS_TARGET_B8G8R8A8);
    CHECK(packed->isp.depth_test && packed->isp.depth_write && packed->isp.stencil_test);
    struct poulsback_fragment_state query = *packed;
    query.isp.vistest = 1;
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &query, &refusal);
    CHECK(bound && !refusal);
    CHECK(!bound->instruction_count && !bound->iteration_count && !bound->constant_count);
    CHECK(bound->isp_groups && !bound->texture_bo_count);
    CHECK((bound->isp[0] & 0x00200000u) && (bound->isp[1] & 15u) == 8u);

    bound = poulsback_fragment_draw_depth_sink(f, packed, &refusal, false);
    CHECK(bound && !refusal && !bound->instruction_count && (bound->isp[0] & 0x00200000u));
    bound = poulsback_fragment_draw_depth_sink(f, &query, &refusal, false);
    CHECK(bound && !refusal && bound->instruction_count && !bound->iteration_count);
    CHECK(!(bound->isp[0] & 0x00200000u) && (bound->isp[1] & 0xffu) == 0xf8u);
    CHECK(!query.key.colormask && !query.isp.colormask);
    /* a program that writes gl_FragColor is counted through its own colour */
    struct poulsback_fragment *coloured = cache_program(CACHE_COL0_ALONE);
    bound = poulsback_fragment_draw_depth_sink(coloured, &query, &refusal, false);
    CHECK(bound && !refusal && bound->instruction_count && bound->iteration_count);
    CHECK(!(bound->isp[0] & 0x00200000u) && (bound->isp[1] & 0xffu) == 0xf8u);
    poulsback_fragment_destroy(coloured);

    c.fb.nr_cbufs = 1;
    c.fb.cbufs[0] = (struct pipe_surface){.texture = &colour, .format = colour.format};
    c.state_serial++;
    packed = poulsback_context_fragment_state(&c, false);
    CHECK(packed && packed->key.colormask == PIPE_MASK_RGBA &&
          packed->isp.colormask == PIPE_MASK_RGBA);
    CHECK(blend.u.blend.rt[0].colormask == PIPE_MASK_RGBA);
    poulsback_fragment_destroy(f);
    ralloc_free(b.shader);
}

static void depth_blit_fragment(struct pipe_context *pipe)
{
    struct tgsi_token *tokens =
        util_make_fs_blit_zs(pipe, PIPE_MASK_Z, TGSI_TEXTURE_2D, false, false);
    CHECK(tokens);
    nir_shader *nir = poulsback_nir_from_tgsi(tokens, pipe->screen);
    CHECK(nir);
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(f && !refusal);
    struct poulsback_fragment_texture source = {
        .form = {.result = SGX535_FS_RESULT_D24S8,
                 .swizzle = {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
                             SGX535_FS_SWIZZLE_ONE}},
        .handle = 42,
        .width = 64,
        .height = 64};
    struct sgx535_texture_layout layout;
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, 64,
                                     64, 1, 0, true) == SGX535_TEXTURE_OK);
    CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x50000000u, &source.words) ==
          SGX535_TEXTURE_OK);
    struct poulsback_fragment_state s = {
        .height = 64,
        .texture = {&source},
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8},
        .isp = {.depth_test = 1, .depth_func = PIPE_FUNC_ALWAYS, .depth_write = 1},
        .feedback = {.depth_func = PIPE_FUNC_ALWAYS,
                     .depth_write = 1,
                     .stencil_func = PIPE_FUNC_ALWAYS,
                     .back_func = PIPE_FUNC_ALWAYS,
                     .alpha_func = PIPE_FUNC_ALWAYS,
                     .stencil_mask = 0xff,
                     .stencil_writemask = 0xff}};
    const struct poulsback_frame_fragment *bound =
        poulsback_fragment_draw_depth_sink(f, &s, &refusal, false);
    CHECK(bound && !refusal && bound->phase2 && bound->instruction_count &&
          (bound->isp[0] >> 25 & 7u) == 5 && !(bound->isp[0] & 0x00200000u) &&
          !(bound->isp[1] & 0xf0u) && bound->texture_bo_count == 1 &&
          bound->texture_bo[0] == source.handle);
    bound = poulsback_fragment_draw_depth_sink(f, &s, &refusal, true);
    CHECK(bound && !refusal && bound->phase2 == 10 && bound->instruction_count == 11);
    CHECK(bound->texture_bo_count == 1 && bound->texture_bo[0] == source.handle);
    CHECK(bound->words[16] == 0xf0000205u && bound->words[17] == 0xfb340000u);
    CHECK(!s.key.colormask && !s.isp.colormask);
    static const unsigned dimensions[][2] = {
        {1, 1}, {17, 31}, {65, 63}, {SGX535_TEXTURE_MAX_SIZE, SGX535_TEXTURE_MAX_SIZE}};
    for (unsigned i = 0; i < ARRAY_SIZE(dimensions); ++i) {
        source.width = dimensions[i][0];
        source.height = dimensions[i][1];
        CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                         source.width, source.height, 1, 0,
                                         true) == SGX535_TEXTURE_OK);
        CHECK(sgx535_texture_words(&layout, &sampler, &view, 0x50000000u, &source.words) ==
              SGX535_TEXTURE_OK);
        bound = poulsback_fragment_draw_depth_sink(f, &s, &refusal, true);
        CHECK(bound && !refusal && bound->phase2 == 10 && bound->instruction_count == 11);
    }
    source.form.compare = 1;
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    source.form.compare = 0;
    source.form.linear = 1;
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    source.form.linear = 0;
    s.isp.stencil_test = 1;
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    s.isp.stencil_test = 0;
    s.isp.vistest = 1;
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    s.isp.vistest = 0;
    source.form.result = SGX535_FS_RESULT_U8X4;
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    source.form.result = SGX535_FS_RESULT_D24S8;
    CHECK(poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    poulsback_fragment_destroy(f);
    /* The same program as an application's: the screen's finalizing must not make it internal, and
     * its depth is cut to 0..1, which the packed copy does not do. */
    nir->info.internal = false;
    pipe->screen->finalize_nir(pipe->screen, nir, true);
    CHECK(!nir->info.internal);
    f = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(f && poulsback_fragment_draw_depth_sink(f, &s, &refusal, false));
    CHECK(!poulsback_fragment_draw_depth_sink(f, &s, &refusal, true));
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
    free(tokens);
}

struct slice_sample_probe {
    struct sgx535_sim *sim;
    float coord[4][3];
    unsigned dim[4], seen[4];
};
static uint32_t slice_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                             unsigned dim)
{
    struct slice_sample_probe *probe = data;
    unsigned p = probe->sim->smp_pixel;
    (void)sampler;
    (void)plane;
    memcpy(probe->coord[p], c, sizeof(probe->coord[p]));
    probe->dim[p] = dim;
    probe->seen[p]++;
    return UINT32_C(0x815a39c7);
}
/* The physical index of logical texel (X, Y, Z): bits taken Y, X, Z from the lowest. */
static unsigned slice_physical(unsigned px, unsigned py, unsigned pz, unsigned x, unsigned y,
                               unsigned z)
{
    unsigned q = 0, outbit = 0;
    for (unsigned bit = 0; bit < 7; bit++) {
        if ((1u << bit) < py)
            q |= ((y >> bit) & 1u) << outbit++;
        if ((1u << bit) < px)
            q |= ((x >> bit) & 1u) << outbit++;
        if ((1u << bit) < pz)
            q |= ((z >> bit) & 1u) << outbit++;
    }
    return q;
}
static void slice_logical(unsigned px, unsigned py, unsigned pz, unsigned q, unsigned out[3])
{
    unsigned inbit = 0;
    out[0] = out[1] = out[2] = 0;
    for (unsigned bit = 0; bit < 7; bit++) {
        if ((1u << bit) < py)
            out[1] |= ((q >> inbit++) & 1u) << bit;
        if ((1u << bit) < px)
            out[0] |= ((q >> inbit++) & 1u) << bit;
        if ((1u << bit) < pz)
            out[2] |= ((q >> inbit++) & 1u) << bit;
    }
}
/* Four pixels at physical indices Q of the band of ROWS raw rows ending at END_ROW: the window row
 * is the raw row less the band's first. */
static void slice_builder_model(const struct poulsback_frame_fragment *bound, unsigned px,
                                unsigned py, unsigned pz, unsigned w, unsigned h, unsigned slice,
                                bool preserve, unsigned end_row, unsigned rows, const unsigned q[4])
{
    const unsigned n = px * py * pz, raw_width = n < 2048 ? n : 2048;
    struct sgx535_sim sim = {0};
    struct slice_sample_probe probe = {.sim = &sim};
    CHECK(bound->constant_count <= 128);
    memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
    sim.sample = slice_sample;
    sim.sample_data = &probe;
    for (unsigned p = 0; p < 4; p++) {
        CHECK(q[p] / raw_width < end_row && q[p] / raw_width >= end_row - rows);
        sim.pixel[p].pa[0] = sgx535_sim_bits((float)(q[p] % raw_width) + .5f);
        sim.pixel[p].pa[1] = sgx535_sim_bits((float)(q[p] / raw_width - (end_row - rows)) + .5f);
    }
    bool ran = sgx535_sim_run(&sim, bound->words,
                              bound->phase2 ? bound->phase2 : bound->instruction_count);
    if (!ran)
        fprintf(stderr, "slice model %u %u %u preserve %d: %s\n", px, py, pz, preserve, sim.error);
    CHECK(ran);
    if (bound->phase2)
        CHECK(sgx535_sim_run(&sim, bound->words + 2u * bound->phase2,
                             bound->instruction_count - bound->phase2));
    for (unsigned p = 0; p < 4; p++) {
        unsigned at[3];
        slice_logical(px, py, pz, q[p], at);
        bool discard = !preserve && (at[2] != slice || at[0] >= w || at[1] >= h);
        CHECK(sim.pixel[p].discarded == discard);
        if (discard)
            continue;
        CHECK(probe.seen[p] && probe.dim[p] == (preserve ? 3u : 2u));
        CHECK(fabsf(probe.coord[p][0] - ((float)at[0] + .5f) / (float)(preserve ? px : w)) < 1e-6f);
        CHECK(fabsf(probe.coord[p][1] - ((float)at[1] + .5f) / (float)(preserve ? py : h)) < 1e-6f);
        if (preserve)
            CHECK(fabsf(probe.coord[p][2] - ((float)at[2] + .5f) / (float)pz) < 1e-6f);
        CHECK(sim.pixel[p].o[0] == UINT32_C(0x815a39c7));
    }
}

static void slice_staging_loads(void)
{
    static const unsigned shapes[][5] = {{1, 1, 1, 1, 1},
                                         {16, 8, 8, 9, 7},
                                         {32, 32, 8, 32, 32},
                                         {128, 128, 128, 127, 127},
                                         {128, 2, 4, 65, 1}};
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        const unsigned px = shapes[i][0], py = shapes[i][1], pz = shapes[i][2];
        const unsigned w = shapes[i][3], h = shapes[i][4];
        for (unsigned pass = 0; pass < 3; pass++) {
            const unsigned slice = pass == 0 ? 0 : pass == 1 ? pz / 2 : pz - 1;
            struct poulsback_fragment *f =
                poulsback_fragment_create_slice_load(SGX_USE_SGX535, px, py, pz, w, h, slice);
            struct poulsback_fragment_texture t = {
                .form = {.result = SGX535_FS_RESULT_U8X4},
                .words = {{0x7e000000u, 0x7e000001u, 0x7e000002u}},
                .handle = 77};
            const struct poulsback_fragment_state state = {
                .height = h, .key = {.colormask = 15}, .isp = {.colormask = 15}, .texture = {&t}};
            const char *why = NULL;
            CHECK(f);
            const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
            CHECK(bound && !why && bound->constant_count <= 128);
            struct sgx535_sim sim = {0};
            struct slice_sample_probe probe = {.sim = &sim};
            memcpy(sim.sa, bound->constants, bound->constant_count * sizeof(uint32_t));
            sim.sample = slice_sample;
            sim.sample_data = &probe;
            for (unsigned p = 0; p < 4; p++) {
                const unsigned x = p & 1 ? w - 1 : 0, y = p & 2 ? h - 1 : 0;
                sim.pixel[p].pa[0] = sgx535_sim_bits(((float)x + .5f) / (float)w);
                sim.pixel[p].pa[1] = sgx535_sim_bits(((float)y + .5f) / (float)h);
            }
            CHECK(sgx535_sim_run(&sim, bound->words, bound->instruction_count));
            for (unsigned p = 0; p < 4; p++) {
                const unsigned x = p & 1 ? w - 1 : 0, y = p & 2 ? h - 1 : 0;
                CHECK(probe.seen[p] && probe.dim[p] == 3);
                CHECK(fabsf(probe.coord[p][0] - ((float)x + .5f) / (float)px) < 1e-6f);
                CHECK(fabsf(probe.coord[p][1] - ((float)y + .5f) / (float)py) < 1e-6f);
                CHECK(fabsf(probe.coord[p][2] - ((float)slice + .5f) / (float)pz) < 1e-6f);
                CHECK(sim.pixel[p].o[0] == UINT32_C(0x815a39c7));
            }
            poulsback_fragment_destroy(f);
        }
    }
    puts("slice staging load: physical centres and first/middle/last model samples");
}

/* The internal physical-volume passes reach the real fragment binder for each physical shape. */
static void slice_fragment_builders(void)
{
    unsigned linked = 0, max_words = 0, max_temps = 0, max_constants = 0;
    struct poulsback_fragment_texture t = {.form = {.result = SGX535_FS_RESULT_U8X4},
                                           .words = {{0x7e000000u, 0x7e000001u, 0x7e000002u}},
                                           .handle = 77};
    for (unsigned xb = 0; xb <= 7; xb++)
        for (unsigned yb = 0; yb <= 7; yb++)
            for (unsigned zb = 0; zb <= 7; zb++)
                for (unsigned preserve = 0; preserve < 2; preserve++) {
                    const unsigned px = 1u << xb, py = 1u << yb, pz = 1u << zb;
                    const unsigned w = px > 1 ? px - 1 : 1, h = py > 1 ? py - 1 : 1;
                    const unsigned n = px * py * pz, raw_width = n < 2048 ? n : 2048;
                    const char *why = NULL;
                    struct poulsback_fragment *f = poulsback_fragment_create_slice(
                        SGX_USE_SGX535, px, py, pz, w, h, pz / 2, preserve != 0);
                    CHECK(f && poulsback_fragment_samplers(f) == 1);
                    t.width = preserve ? px : w;
                    t.height = preserve ? py : h;
                    t.depth = preserve ? pz : 1;
                    const struct poulsback_fragment_state state = {
                        .height = n / raw_width,
                        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
                        .isp = {.colormask = 15},
                        .feedback = {.depth_func = 7,
                                     .stencil_func = 7,
                                     .back_func = 7,
                                     .alpha_func = 7},
                        .texture = {&t}};
                    const struct poulsback_frame_fragment *bound =
                        poulsback_fragment_draw(f, &state, &why);
                    if (!bound)
                        fprintf(stderr, "slice builder %u %u %u %u: %s\n", px, py, pz, preserve,
                                why ? why : "no reason");
                    CHECK(bound && !why);
                    if (bound) {
                        const unsigned x[4] = {0, w - 1, px - 1, 0};
                        const unsigned y[4] = {0, h - 1, py - 1, 0};
                        const unsigned z[4] = {pz / 2, pz / 2, pz / 2, (pz / 2 + 1u) % pz};
                        unsigned q[4];
                        for (unsigned p = 0; p < 4; p++)
                            q[p] = slice_physical(px, py, pz, x[p], y[p], z[p]);
                        slice_builder_model(bound, px, py, pz, w, h, pz / 2, preserve != 0,
                                            n / raw_width, n / raw_width, q);
                        if (bound->instruction_count > max_words)
                            max_words = bound->instruction_count;
                        if (bound->temps > max_temps)
                            max_temps = bound->temps;
                        if (bound->constant_count > max_constants)
                            max_constants = bound->constant_count;
                        ++linked;
                    }
                    poulsback_fragment_destroy(f);
                }
    CHECK(!poulsback_fragment_create_slice(SGX_USE_SGX535, 0, 1, 1, 1, 1, 0, false));
    CHECK(!poulsback_fragment_create_slice(SGX_USE_SGX535, 3, 1, 1, 1, 1, 0, false));
    CHECK(!poulsback_fragment_create_slice(SGX_USE_SGX535, 1, 1, 1, 2, 1, 0, false));
    CHECK(!poulsback_fragment_create_slice(SGX_USE_SGX535, 1, 1, 1, 1, 1, 1, false));
    printf("slice fragment builders: %u links, max %u instructions %u temps %u SA\n", linked,
           max_words, max_temps, max_constants);
}

/* The raw pass in bands of 2^17 texels (poulsback_context_slice.c): the programs
 * read the logical texels of each band's own raw rows, through a window of the band's height. */
static void slice_bands(void)
{
    static const unsigned shapes[][5] = {{128, 128, 128, 127, 127}, {128, 64, 32, 100, 64}};
    struct poulsback_fragment_texture t = {.form = {.result = SGX535_FS_RESULT_U8X4},
                                           .words = {{0x7e000000u, 0x7e000001u, 0x7e000002u}},
                                           .handle = 77};
    unsigned checked = 0, replaced = 0;
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        const unsigned px = shapes[i][0], py = shapes[i][1], pz = shapes[i][2];
        const unsigned w = shapes[i][3], h = shapes[i][4], slice = pz - 3u;
        const unsigned n = px * py * pz, raw_width = 2048, rows = (1u << 17) / raw_width;
        for (unsigned preserve = 0; preserve < 2; preserve++) {
            struct poulsback_fragment *f = poulsback_fragment_create_slice(
                SGX_USE_SGX535, px, py, pz, w, h, slice, preserve != 0);
            const uint32_t *words = NULL;
            CHECK(f);
            for (unsigned end = rows; end <= n / raw_width; end += rows) {
                const char *why = NULL;
                t.width = preserve ? px : w;
                t.height = preserve ? py : h;
                t.depth = preserve ? pz : 1;
                const struct poulsback_fragment_state state = {
                    .height = n / raw_width - (end - rows),
                    .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
                    .isp = {.colormask = 15},
                    .feedback = {.depth_func = 7,
                                 .stencil_func = 7,
                                 .back_func = 7,
                                 .alpha_func = 7},
                    .texture = {&t}};
                const struct poulsback_frame_fragment *bound =
                    poulsback_fragment_draw(f, &state, &why);
                CHECK(bound && !why && (!words || bound->words == words));
                words = bound->words; /* one program for every band */
                /* the band's first and last texels and its first two of the slice's rectangle,
                 * where the band holds them */
                const unsigned first = (end - rows) * raw_width, last = end * raw_width - 1u;
                unsigned q[4] = {first, last, last, last}, found = 0;
                for (unsigned at = first; at <= last && found < 2; at++) {
                    unsigned l[3];
                    slice_logical(px, py, pz, at, l);
                    if (l[2] == slice && l[0] < w && l[1] < h)
                        q[2 + found++] = at;
                }
                slice_builder_model(bound, px, py, pz, w, h, slice, preserve != 0, end, rows, q);
                checked++;
                replaced += found;
            }
            poulsback_fragment_destroy(f);
        }
    }
    CHECK(checked == 2u * (16u + 2u) && replaced);
    printf("slice raw bands: %u band draws read their own rows, %u slice texels\n", checked,
           replaced);
}

/* The program for a narrower viewport (poulsback_vertex_shader_narrowed): the position's x and y
 * are a x + b w of the shader's own and every other output is its own, with a position that a
 * branch writes, beside a scratch array's loops and in a shorter program; it links, and both answer
 * for their own draws. */
static void vertex_narrowed(void)
{
    static const float words[2][4] = {{1.5f, -0.25f, 0.75f, 2.0f}, {8.0f, 7.0f, 1.0f, 0.0f}};
    static float area[256]; /* the scratch area of one instance */
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    glsl_type_singleton_init_or_ref();
    for (unsigned form = 0; form < 2u; form++) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &vertex_options, "narrowed");
        if (form) {
            ralloc_free(b.shader);
            b.shader = array_shader(true, 6);
        } else {
            nir_variable *in =
                nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
            nir_variable *pos =
                nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
            nir_variable *tex =
                nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "tex");
            in->data.location = VERT_ATTRIB_GENERIC0;
            pos->data.location = VARYING_SLOT_POS;
            tex->data.location = VARYING_SLOT_TEX0;
            nir_def *v = nir_load_var(&b, in);
            nir_push_if(&b, nir_flt_imm(&b, nir_channel(&b, v, 0), 0.0f));
            nir_store_var(&b, pos, nir_fmul_imm(&b, v, 3.0f), 0xf);
            nir_push_else(&b, NULL);
            nir_store_var(&b, pos, v, 0xf);
            nir_pop_if(&b, NULL);
            nir_store_var(&b, tex, nir_load_var(&b, pos), 0xf);
        }
        const char *refusal = NULL;
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
        ralloc_free(b.shader);
        CHECK(vs && !refusal);
        const struct sgx535_vertex_tc tc = {VARYING_SLOT_TEX0, 4, 0};
        const uint32_t instructions =
            poulsback_vertex_shader_program_biased(vs, components, &tc, 1, 0, NULL, NULL)
                ->instruction_count;
        for (unsigned k = 0; k < 4u; k++) {
            struct vertex_run run = {.memory = area,
                                     .memory_dwords = ARRAY_SIZE(area),
                                     .uniform = {0.0f, 1.0f, 0.5f, 0.25f, 1.0f, 1.0f, 0.0f},
                                     .attribute = {k & 1u ? -0.5f : 0.5f, 0.75f, 0.125f, 2.0f}};
            uint32_t sa[SGX535_VERTEX_CONSTANTS], mask;
            float own[4], position[4], varying[2][SGX535_VERTEX_NIR_OUTPUTS][4];
            const float *w = words[k / 2u];
            struct poulsback_vertex_shader *n = poulsback_vertex_shader_narrowed(vs, w);
            CHECK(n && n != vs && poulsback_vertex_shader_narrowed(vs, w) == n);
            const struct poulsback_frame_gpu_program *p =
                poulsback_vertex_shader_program_biased(n, components, &tc, 1, 0, NULL, NULL);
            CHECK(p && p->instruction_count <= instructions + 4u);
            const struct sgx535_vertex_nir_program *ir = program_ir(n);
            CHECK(poulsback_vertex_shader_constants(n, run.uniform, sizeof(run.uniform), 1, sa,
                                                    &mask) == ir->constant_count);
            vertex_run(program_ir(vs), &run, own, varying[0]);
            run.sa = sa;
            vertex_run(ir, &run, position, varying[1]);
            CHECK(position[0] == w[0] * own[0] + w[1] * own[3] &&
                  position[1] == w[2] * own[1] + w[3] * own[3] && position[2] == own[2] &&
                  position[3] == own[3]);
            CHECK(!memcmp(varying[0], varying[1], ir->output_count * sizeof(varying[0][0])));
            /* the factors as an input */
            static struct sgx535_vertex_nir_program read;
            memcpy(&read, program_ir(vs), sgx535_vertex_nir_bytes(program_ir(vs)));
            const uint32_t input = read.input_count;
            CHECK(input < 4u && sgx535_vertex_nir_narrow(&read, true) &&
                  read.input_count == input + 1u && read.input_components[input] == 15u &&
                  read.constant_count == program_ir(vs)->constant_count);
            memcpy(&run.attribute[4u * input], w, sizeof(words[0]));
            vertex_run(&read, &run, own, varying[1]);
            CHECK(!memcmp(own, position, sizeof(own)));
        }
        poulsback_vertex_shader_destroy(vs);
    }
    /* a shader with a shorter program: the draw takes that one, for the narrower viewport too */
    const char *refusal = NULL;
    nir_shader *shader = condition_shader(4, 16, 0, CONDITION_PLAIN);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, shader, &refusal);
    ralloc_free(shader);
    CHECK(vs && vs->shorter);
    /* and with the shader's limit of a vertex's size */
    poulsback_vertex_shader_limit_outputs(vs, 44);
    struct poulsback_vertex_shader *n = poulsback_vertex_shader_narrowed(vs, words[0]);
    CHECK(n->outputs == 44u);
    CHECK(n && poulsback_vertex_shader_program_biased(n, components, NULL, 0, 0, NULL, NULL) &&
          n->use_shorter);
    unsigned found = 0;
    for (uint32_t k = 0; k < program_ir(n)->constant_count; k++)
        found += program_ir(n)->constant[k].kind == SGX535_VERTEX_NARROW;
    CHECK(found == 4 && program_ir(n)->count == vs->shorter->count + 4u);
    /* a program at its instruction limit has room for neither form */
    static struct sgx535_vertex_nir_program full;
    memcpy(&full, &vs->ir, sgx535_vertex_nir_bytes(&vs->ir));
    full.count = SGX535_VERTEX_MAX_INSTRUCTIONS - 3u;
    CHECK(!sgx535_vertex_nir_narrow(&full, false) && !sgx535_vertex_nir_narrow(&full, true));
    poulsback_vertex_shader_destroy(vs);
    glsl_type_singleton_decref();
}
int main(void)
{
    slice_fragment_builders();
    slice_staging_loads();
    slice_bands();
    static struct pipe_screen screen;
    static struct pipe_context pipe;
    const char *refusal = NULL;
    static const enum tgsi_semantic names[2] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC};
    static const unsigned indices[2] = {0, 0};
    struct tgsi_token *fs, *vs;
    struct poulsback_fragment *f;
    nir_shader *nir;
    poulsback_nir_screen_init(&screen);
    pipe.screen = &screen;
    pipe.create_fs_state = keep;
    pipe.create_vs_state = keep;
    fs = util_make_fragment_tex_shader(&pipe, TGSI_TEXTURE_2D, TGSI_RETURN_TYPE_FLOAT,
                                       TGSI_RETURN_TYPE_FLOAT, false, false);
    CHECK(fs);
    nir = poulsback_nir_from_tgsi(fs, &screen);
    CHECK(nir && nir->info.stage == MESA_SHADER_FRAGMENT);
    f = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    if (!f) {
        fprintf(stderr, "fragment backend refused the blitter's fetch: %s\n", refusal);
        nir_print_shader(nir, stderr);
    }
    CHECK(f);
    CHECK(poulsback_fragment_samplers(f) == 1u); /* unit 0, no colour varying */
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
    vs = util_make_vertex_passthrough_shader(&pipe, 2, names, indices, false);
    CHECK(vs);
    nir = poulsback_nir_from_tgsi(vs, &screen);
    CHECK(nir && nir->info.stage == MESA_SHADER_VERTEX);
    {
        struct poulsback_vertex_shader *v =
            poulsback_vertex_shader_create(SGX_USE_SGX535, nir, &refusal);
        if (!v)
            fprintf(stderr, "vertex backend refused the blitter's passthrough: %s\n", refusal);
        CHECK(v);
        /* Four layouts fill the variants; a layout that does not link (an
         * element of no components) keeps the slot it would replace, and is
         * not linked again. */
        uint8_t layout[SGX535_VERTEX_INPUTS];
        const struct poulsback_frame_gpu_program *first = NULL;
        uint64_t id = 0;
        for (unsigned k = 0; v && k < 4u; k++) {
            memset(layout, 4, sizeof(layout));
            layout[1] = (uint8_t)(1u + k);
            const struct poulsback_frame_gpu_program *g =
                poulsback_vertex_shader_program_biased(v, layout, NULL, 0, 0, NULL, NULL);
            CHECK(g);
            if (!k && g)
                first = g, id = g->id;
        }
        memset(layout, 4, sizeof(layout));
        layout[0] = 0;
        CHECK(!v || !poulsback_vertex_shader_program_biased(v, layout, NULL, 0, 0, NULL, NULL));
        CHECK(!v || !poulsback_vertex_shader_program_biased(v, layout, NULL, 0, 0, NULL, NULL));
        layout[0] = 4;
        layout[1] = 1;
        CHECK(!v ||
              (poulsback_vertex_shader_program_biased(v, layout, NULL, 0, 0, NULL, NULL) == first &&
               first && first->id == id));
        poulsback_vertex_shader_destroy(v);
    }
    ralloc_free(nir);
    free(fs);
    free(vs);
    gamma_draws();
    color_lod_constants();
    explicit_level_constants();
    uniform_colour_bytes(UNIFORM_VEC4);
    uniform_colour_bytes(UNIFORM_SCALAR);
    uniform_colour_bytes(UNIFORM_SCALAR_RGBX);
    fragment_cache_one_change();
    zero_uniform_draws();
    color_matrix_draws();
    dither_alpha_dead();
    uniform_colour_turns();
    dead_read_before_chain();
    colour_matrix_turns();
    wall_colours();
    lit_ones();
    wall_folds();
    filled_matrix();
    summed_ones();
    rg8_swap();
    packed_col0_draws();
    byte_attribute_draws();
    combine_scale_draws();
    viewmodel_draws();
    packed_col0_rounding();
    fog_draws();
    uniform_fold_world();
    fragment_unit_varying();
    invariant_routing();
    invariant_routing_slots();
    volume_texsize();
    varying_sizes();
    volume_border_draws();
    derivative_draws();
    derivative_expressions();
    derivative_flow();
    derivative_texture();
    derivative_refusals();
    derivative_shapes();
    derivative_twins();
    point_coord_fragments();
    pixel_pds_outputs();
    no_colour_effects();
    alpha_test_elision();
    opaque_blend_elision();
    alpha_translucent_selection();
    uniform_colour_redraw();
    isolated_loop_fragment();
    eleven_varyings_fragment();
    guest_collision_fragments();
    static const int bounds[] = {20, 2000, 0}; /* 2000: past the unroll limit */
    for (unsigned k = 0; k < 3u * 4u; k++)
        bounded_loop_fragment(bounds[k % 3u], (enum behind_loop)(k / 3u));
    loop_reads();
    gradient_reads();
    gradient_levels();
    one_round_loops();
    per_pixel_read_fragment();
    array_select_fragment();
    colour_slots();
    fragment_scratch_draw();
    fragment_witness_draw();
    fragment_constant_spill();
    fragment_constant_boundary();
    fragment_constant_epilogue();
    fragment_constant_unread();
    fragment_constant_copy();
    fragment_memory_alpha();
    fragment_constant_range();
    fragment_copy_integers();
    fragment_uniform_outside();
    fragment_uniform_selects();
    fragment_uniform_selects_reverse();
    fragment_uniform_selects_stride();
    fragment_uniform_fetch();
    fragment_uniform_fetch_loop();
    fragment_uniform_refusals();
    fragment_uniform_fetch_invalid();
    fragment_constant_array();
    fragment_fold_index();
    depth_only_fragment();
    vertex_bool_forms();
    vertex_register_modifier();
    vertex_color_clamp();
    vertex_core_545();
    vertex_point_size();
    vertex_passed_inputs();
    vertex_select();
    vertex_adjacent_compares();
    vertex_loop_rounds();
    vertex_constant_tree();
    vertex_constant_spill();
    vertex_constant_boundary();
    vertex_local_area();
    local_area_add();
    vertex_uniform_index();
    vertex_last_constants();
    vertex_integer_division();
    vertex_zero_power();
    local_constant_clamp();
    vertex_array_scratch();
    vertex_matrix_scratch();
    vertex_narrowed();
    vertex_array_link();
    vertex_array_kinds();
    vertex_shorter_link();
    vertex_replacement_link();
    vertex_later_steps();
    vertex_refused_beside(4);
    vertex_refused_beside(6);
    vertex_refused_beside(8);
    vertex_unpack_step();
    vertex_unpack_fetched();
    vertex_matrix_link();
    vertex_clip_link();
    vertex_output_limit();
    vertex_texture();
    vertex_texture_units();
    vertex_texel_branch();
    vertex_texture_constants();
    vertex_texture_draw();
    vertex_texture_float_bones();
    vertex_texture_full_table();
    vertex_texel_bias();
    drawtex_texcoord();
    vertex_texture_cube_draw();
    vertex_draw_local();
    vertex_draw_point_size();
    vertex_texture_refused();
    link_construct();
    link_refusal();
    vertex_trial_narrow();
    vertex_draw_no_inputs();
    depth_blit_fragment(&pipe);
    printf("poulsback-blitter-shaders: %u checks\n", checks);
    return 0;
}
