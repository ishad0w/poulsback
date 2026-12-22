// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The four fixed fragment programs of the window mesh (solid constant, colour
 * through the primary or the F32 family, the varying packet's) as literal
 * words with the metadata the mesh and the task builders read, and the objects
 * built around them as digests: the ordered objects' sections, relocations and
 * bytes, their bound views (the relocated bytes and the launch stages, the
 * frame writer's other call), clip-space and window-space, and the tasks of the
 * window mesh's legacy, GL window and background entry points. The words and
 * the digests were produced once by the fragment compiler that the builder in
 * src/raster/sgx535_window_programs.c replaced; the solid program's words, and the
 * digests of the objects that hold it, since its two-pack form (no clamp). */
#include "sgx535_mesh.h"
#include "sgx535_normalized_color0_task.h"
#include "sgx535_packet_internal.h"
#include "sgx535_use_encode.h"
#include "sgx535_varying_packet.h"
#include "sgx535_window_programs.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        assert(x);                                                                                 \
    } while (0)

/* The encoder refuses its REFUSE-th instruction (0: none) since APPENDS was
 * last cleared: tools/build-userspace.py wraps sgx535_use_append for this test. */
enum sgx535_use_status __real_sgx535_use_append(uint32_t *, uint32_t *, uint32_t,
                                                const struct sgx535_use_instruction *);
enum sgx535_use_status __wrap_sgx535_use_append(uint32_t *, uint32_t *, uint32_t,
                                                const struct sgx535_use_instruction *);
static unsigned appends, refuse;
enum sgx535_use_status __wrap_sgx535_use_append(uint32_t *words, uint32_t *count, uint32_t capacity,
                                                const struct sgx535_use_instruction *in)
{
    if (++appends == refuse)
        return SGX535_USE_ERR_RANGE;
    return __real_sgx535_use_append(words, count, capacity, in);
}

/* ---- the programs ---- */

/* Four colour moves (or four SA loads), then the two constants, the clamp of
 * each channel and the four byte packs, which the programs share. */
struct golden {
    uint32_t word_count, temp_registers, primary_registers, secondary_registers;
    uint32_t used; /* SA/PA bitmap word 0, words 1..3 clear */
    uint32_t moves[8];
};
static const uint32_t clamp_and_pack[28] = {
    0x00800000u, 0xfca00000u, 0x00a00000u, 0xfca0f1c0u, 0x00c00004u, 0x18a00200u, 0x00000305u,
    0x18a00000u, 0x00c00084u, 0x18a00200u, 0x00200305u, 0x18a00000u, 0x00c00104u, 0x18a00200u,
    0x00400305u, 0x18a00000u, 0x00c00184u, 0x18a00200u, 0x00600305u, 0x18a00000u, 0x20040000u,
    0x40a10c11u, 0x20040080u, 0x40a10c09u, 0x20040100u, 0x40a10c05u, 0x20040180u, 0x40a50c21u};
/* The solid program: two two-byte packs straight from its uniforms (G, R into bytes 1, 2;
 * B, A into bytes 0, 3), the last ending the program; no moves and no clamp. */
static const uint32_t solid_words[4] = {0xf0040101u, 0x40801c19u, 0xf0040184u, 0x40841c25u};
static const struct golden primary = {36,
                                      7,
                                      4,
                                      0,
                                      0,
                                      {0xa0000100u, 0x28a10000u, 0xa0200080u, 0x28a10000u,
                                       0xa0400000u, 0x28a10000u, 0xa0600180u, 0x28a10000u}};
static const struct golden f32 = {36,
                                  7,
                                  4,
                                  0,
                                  0,
                                  {0xa0000000u, 0x28a10000u, 0xa0200080u, 0x28a10000u, 0xa0400100u,
                                   0x28a10000u, 0xa0600180u, 0x28a10000u}};

/* The whole program: the words, the registers and the bitmap. */
static void candidate(const struct sgx535_window_code *c, const struct golden *g)
{
    CHECK(c->encoding.word_count == g->word_count);
    CHECK(c->encoding.temp_register_count == g->temp_registers);
    CHECK(c->primary_register_count == g->primary_registers &&
          c->secondary_register_count == g->secondary_registers);
    CHECK(c->uniform_words_used[0] == g->used && !c->uniform_words_used[1] &&
          !c->uniform_words_used[2] && !c->uniform_words_used[3]);
    CHECK(!memcmp(c->encoding.words, g->moves, sizeof(g->moves)) &&
          !memcmp(c->encoding.words + 8, clamp_and_pack, sizeof(clamp_and_pack)));
    CHECK(g->word_count == 8 + sizeof(clamp_and_pack) / 4 &&
          g->word_count == SGX535_WINDOW_PROGRAM_WORDS);
}
/* The solid program, its words read field by field too: sources 1 and 2 are SA (bank 3) 2 and 1,
 * then 3 and 4; lane masks 6 and 9; only the second ends. */
static void solid_candidate(const struct sgx535_window_code *c)
{
    CHECK(c->encoding.word_count == 4 && c->encoding.temp_register_count == 7);
    CHECK(!c->primary_register_count && c->secondary_register_count == 5);
    CHECK(c->uniform_words_used[0] == 0x1eu && !c->uniform_words_used[1] &&
          !c->uniform_words_used[2] && !c->uniform_words_used[3]);
    CHECK(!memcmp(c->encoding.words, solid_words, sizeof(solid_words)));
    static const uint32_t reads[2][2] = {{2, 1}, {3, 4}}, masks[2] = {6, 9};
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t low = c->encoding.words[2 * i], high = c->encoding.words[2 * i + 1];
        CHECK((low >> 30) == 3 && ((low >> 7) & 127u) == reads[i][0]);
        CHECK(((low >> 28) & 3u) == 3 && (low & 127u) == reads[i][1]);
        CHECK(((high >> 2) & 15u) == masks[i]);
    }
    CHECK(c->encoding.words[1] != c->encoding.words[3]);
}
/* The solid program's uniform ledger: logical uniform i is physical SA i+1. */
static void solid_ledger(const struct sgx535_normalized_pa0_task *p)
{
    CHECK(p->logical_uniform_words_used[0] == 0xfu && !p->logical_uniform_words_used[1] &&
          !p->logical_uniform_words_used[2] && !p->logical_uniform_words_used[3]);
    CHECK(p->logical_uniform_extent == 4 && p->physical_sa_words == 5 &&
          p->reserved_sa_words == 1 && p->uniform_sa_words == 4 && !p->literal_sa_words &&
          !p->sampler_state_sa_words);
}

/* ---- the builder ---- */

static void built_programs(void)
{
    struct sgx535_window_code *c = calloc(1, sizeof(*c));
    struct sgx535_normalized_pa0_workspace *w = calloc(1, sizeof(*w));
    struct sgx535_normalized_pa0_task *t = calloc(1, sizeof(*t));
    const uint32_t colour[4] = {0x3f800000u, 0, 0x3f000000u, 0x3f800000u};
    struct sgx535_normalized_pa0_request solid_request = {.policy =
                                                              SGX535_NORMALIZED_PA0_RESERVED_SA0_V1,
                                                          .core_id = SGX535_ENGINE121_CORE_ID,
                                                          .revision = SGX535_ENGINE121_REVISION,
                                                          .uniform_word_count = 4};
    uint32_t words[SGX535_WINDOW_PROGRAM_WORDS];
    struct sgx535_varying_workspace *v = calloc(1, sizeof(*v));
    struct sgx535_varying_request varying = {.version = SGX535_VARYING_PACKET_VERSION,
                                             .profile = SGX535_VARYING_W1_COLOR0,
                                             .core_id = SGX535_ENGINE121_CORE_ID,
                                             .revision = SGX535_ENGINE121_REVISION,
                                             .interpolation = SGX535_VARYING_SMOOTH};
    CHECK(c && w && t && v);
    for (unsigned i = 0; i < 3; i++)
        memcpy(varying.rgba[i], colour, sizeof(colour));
    sgx535_window_program_build(SGX535_WINDOW_PROGRAM_COLOUR_PRIMARY, c);
    candidate(c, &primary);
    sgx535_window_program_build(SGX535_WINDOW_PROGRAM_COLOUR_F32, c);
    candidate(c, &f32);
    sgx535_window_program_build(SGX535_WINDOW_PROGRAM_SOLID, c);
    solid_candidate(c);
    /* The solid task builds the same program and its uniform ledger. */
    CHECK(sgx535_normalized_pa0_task_build(&solid_request, t, w) == SGX535_TASK_OK);
    solid_candidate(&t->fragment);
    solid_ledger(t);
    CHECK(sgx535_window_program_words(SGX535_WINDOW_PROGRAM_VARYING, words) == 16);
    CHECK(!memcmp(words, primary.moves, sizeof(primary.moves)) &&
          !memcmp(words + 8, clamp_and_pack + 20, 8 * sizeof(*words)));
    /* An encoder that refuses any one instruction leaves no program: the builders
     * stop at it and the PA0 task refuses. */
    for (unsigned program = SGX535_WINDOW_PROGRAM_SOLID; program <= SGX535_WINDOW_PROGRAM_VARYING;
         program++) {
        const unsigned n = program == SGX535_WINDOW_PROGRAM_VARYING ? 8
                           : program == SGX535_WINDOW_PROGRAM_SOLID ? 2
                                                                    : 18;
        for (refuse = 1; refuse <= n; refuse++) {
            appends = 0;
            CHECK(!sgx535_window_program_words(program, words) && appends == refuse);
            appends = 0;
            CHECK(!sgx535_window_program_build(program, c) && !c->encoding.word_count &&
                  appends == refuse);
        }
        refuse = appends = 0;
        CHECK(sgx535_window_program_words(program, words) == 2u * n && appends == n);
    }
    for (refuse = 1; refuse <= 2; refuse++) {
        appends = 0;
        CHECK(sgx535_normalized_pa0_task_build(&solid_request, t, w) == SGX535_TASK_UNSUPPORTED &&
              appends == refuse);
    }
    for (refuse = 1; refuse <= 8; refuse++) {
        appends = 0;
        CHECK(sgx535_varying_construct(&varying, v, 16) == SGX535_TASK_UNSUPPORTED &&
              appends == refuse);
    }
    refuse = appends = 0;
    CHECK(sgx535_varying_construct(&varying, v, 16) == SGX535_TASK_OK && appends == 8);
    free(v);
    free(t);
    free(w);
    free(c);
}

/* ---- the ordered objects ---- */

struct sha256 {
    uint32_t h[8], fill;
    uint64_t bytes;
    uint8_t block[64];
};
static uint32_t ror(uint32_t x, unsigned n)
{
    return x >> n | x << (32u - n);
}
static void sha256_block(struct sha256 *s, const uint8_t *b)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t w[64], v[8];
    for (unsigned i = 0; i < 16; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 |
               (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (unsigned i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
               (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(v, s->h, sizeof(v));
    for (unsigned i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) +
                      ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        uint32_t t2 = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) +
                      ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(*v));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; i++)
        s->h[i] += v[i];
}
static void sha256_init(struct sha256 *s)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof(iv));
    s->fill = 0;
    s->bytes = 0;
}
static void sha256_add(struct sha256 *s, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    s->bytes += bytes;
    while (bytes--) {
        s->block[s->fill++] = *p++;
        if (s->fill == 64) {
            sha256_block(s, s->block);
            s->fill = 0;
        }
    }
}
static void sha256_hex(struct sha256 *s, char out[65])
{
    uint64_t bits = s->bytes * 8u;
    uint8_t pad[72] = {0x80};
    unsigned n = (s->fill < 56u ? 56u : 120u) - s->fill;
    for (unsigned i = 0; i < 8; i++)
        pad[n + i] = (uint8_t)(bits >> (56u - 8u * i));
    sha256_add(s, pad, n + 8u);
    for (unsigned i = 0; i < 8; i++)
        sprintf(out + 8 * i, "%08x", s->h[i]);
}

/* A group as the frame writers build it: a triangle over a WIDTH x HEIGHT
 * target with four colour words, or four uniforms. Its positions are clip
 * space (SGX535_WINDOW_MESH_CLIP_VERSION), or window space with W exactly 1 or,
 * for the F32 family's varying colours, other positive 1/W. */
enum positions { CLIP_SPACE, WINDOW_SPACE, WINDOW_SPACE_RHW };
struct group {
    struct sgx535_window_mesh_vertex v[3];
    uint32_t index[3], colour[4];
};
static uint32_t f32_bits(float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}
static uint32_t half(unsigned pixels)
{
    return f32_bits((float)pixels * .5f);
}
static void make_group(struct sgx535_depth_window_mesh_single_sample_request *r, struct group *g,
                       uint32_t interpolation, bool no_depth, uint32_t width, uint32_t height,
                       enum positions space)
{
    static const uint32_t clip[3][4] = {{0xbf000000u, 0xbf000000u, 0x3e800000u, 0x3f800000u},
                                        {0x40000000u, 0xbf400000u, 0x3f000000u, 0xbf800000u},
                                        {0x3e800000u, 0x3f400000u, 0xc0400000u, 0}};
    static const float window_x[3] = {.125f, .875f, .375f}, window_y[3] = {.125f, .25f, .75f};
    static const float window_z[3] = {.25f, .5f, .75f}, window_w[3] = {1.f, .5f, .25f};
    static const uint32_t colour[4] = {0x3f800000u, 0, 0x3f000000u, 0x3f800000u};
    struct sgx535_window_mesh_request *m = &r->mesh.scene.foreground;
    const bool uniform = interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    memset(r, 0, sizeof(*r));
    memset(g, 0, sizeof(*g));
    memcpy(g->colour, colour, sizeof(colour));
    for (unsigned j = 0; j < 3; j++) {
        if (space == CLIP_SPACE) {
            memcpy(g->v[j].window_xyz_reciprocal_w, clip[j], 16);
        } else {
            g->v[j].window_xyz_reciprocal_w[0] = f32_bits(window_x[j] * (float)width);
            g->v[j].window_xyz_reciprocal_w[1] = f32_bits(window_y[j] * (float)height);
            g->v[j].window_xyz_reciprocal_w[2] = f32_bits(window_z[j]);
            g->v[j].window_xyz_reciprocal_w[3] =
                f32_bits(space == WINDOW_SPACE_RHW && !uniform ? window_w[j] : 1.f);
        }
        g->index[j] = j;
        if (!uniform) {
            g->v[j].rgba[0] = g->v[j].rgba[3] = 0x3f800000u;
            g->v[j].rgba[1 + (interpolation == SGX535_VARYING_SMOOTH ? j & 1u : 0u)] = 0x3f000000u;
        }
    }
    *m = (struct sgx535_window_mesh_request){.version = space == CLIP_SPACE
                                                            ? SGX535_WINDOW_MESH_CLIP_VERSION
                                                            : SGX535_WINDOW_MESH_VERSION,
                                             .profile = SGX535_WINDOW_MESH_PROFILE,
                                             .core_id = SGX535_ENGINE121_CORE_ID,
                                             .revision = SGX535_ENGINE121_REVISION,
                                             .width = width,
                                             .height = height,
                                             .order = SGX535_WINDOW_MESH_DEINDEXED,
                                             .interpolation = interpolation,
                                             .vertices = g->v,
                                             .indices = g->index,
                                             .vertex_count = 3,
                                             .index_count = 3,
                                             .uniforms = uniform ? g->colour : NULL,
                                             .uniform_word_count = uniform ? 4 : 0};
    m->window.origin = 1;
    m->window.sample_mask = 0xffffffffu;
    m->window.half_pixel_center = m->window.bottom_edge_rule = 1;
    m->window.viewport_scale_f32[0] = m->window.viewport_translate_f32[0] = half(width);
    m->window.viewport_scale_f32[1] = half(height) | 0x80000000u;
    m->window.viewport_translate_f32[1] = half(height);
    m->window.viewport_scale_f32[2] = m->window.viewport_translate_f32[2] = 0x3f000000u;
    r->mesh.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    r->mesh.format = SGX535_DEPTH_D24S8;
    r->mesh.no_depth = no_depth;
    r->mesh.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    r->mesh.scene.packed_background_argb = 0xff102030u;
    r->samples =
        (struct sgx535_single_sample_source){.version = 1, .effective_framebuffer_samples = 1};
}
/* The digest of one object: every field of its view, then its bytes. */
static void digest(const struct sgx535_depth_window_mesh_ordered_view *v, char out[65])
{
    struct sha256 s;
    const uint32_t head[8] = {
        v->group_count, v->vertex_count,      v->section_count,     v->relocation_count,
        v->byte_count,  v->ta_stream_section, v->event_pds_section, v->missing_mesh_contracts};
    sha256_init(&s);
    sha256_add(&s, head, sizeof(head));
    sha256_add(&s, v->sections, v->section_count * sizeof(*v->sections));
    sha256_add(&s, v->relocations, v->relocation_count * sizeof(*v->relocations));
    sha256_add(&s, v->requirements, sizeof(v->requirements));
    sha256_add(&s, v->bytes, v->byte_count);
    sha256_hex(&s, out);
}

/* A binding with eight owners at fixed addresses, each as large as its
 * requirement, the background's three resources among them and the depth buffer
 * at 0x50000000: the window-mesh tests' binding, with the fragment code owner
 * past the vertex code owner's largest requirement. */
static void literal_binding(const struct sgx535_depth_window_mesh_ordered_view *v,
                            struct sgx535_depth_window_mesh_binding *b)
{
    static const uint32_t va[8] = {0x20000000, 0x40000000, 0x40004000, 0x41000000,
                                   0x41040000, 0x42000000, 0x44000000, 0x30000000};
    const struct sgx535_task_requirement *q = v->requirements;
    memset(b, 0, sizeof(*b));
    b->scene.epoch = 37;
    b->scene.bank_index[0] = 3;
    b->scene.bank_index[1] = 4;
    for (unsigned i = 0; i < 8; i++)
        b->scene.roles[i] =
            (struct sgx535_task_launch_role){101u + i, va[i], q[i].minimum_bytes, q[i].access, 0};
    b->background.epoch = 37;
    b->background.parameter_storage_id = 108;
    b->background.fragment_bank_index = 4;
    b->background.pds_exec_base = 0x20000000;
    b->background.bif_3d_req_base = 0x30000000;
    b->background.parameter_va = 0x30000000;
    b->background.parameter_bytes = 0x2000000;
    b->background.resources[0] = (struct sgx535_background_resource){
        103, 0x40004000, q[SGX535_TASK_USE_FRAGMENT].minimum_bytes, 1, 1, {0, 0}};
    b->background.resources[1] = (struct sgx535_background_resource){
        101, 0x20000000, q[SGX535_TASK_PDS].minimum_bytes, 2, 1, {0, 0}};
    b->background.resources[2] =
        (struct sgx535_background_resource){109, 0x32000000, 4096, 3, 1, {0, 0}};
    b->depth = (struct sgx535_depth_window_mesh_owner){
        110, 0x50000000, (v->depth.allocation_bytes + 4095u) & ~UINT64_C(4095), 3, 0};
}
/* A background image: its header, sections, relocations and bytes. */
static void add_background(struct sha256 *s, const struct sgx535_background_image *b)
{
    const uint32_t head[9] = {b->version,    b->core_id,       b->revision,
                              b->width,      b->height,        b->packed_argb,
                              b->byte_count, b->section_count, b->relocation_count};
    sha256_add(s, head, sizeof(head));
    sha256_add(s, b->sections, b->section_count * sizeof(*b->sections));
    sha256_add(s, b->relocations, b->relocation_count * sizeof(*b->relocations));
    sha256_add(s, b->bytes, b->byte_count);
}
/* The digest of one bound view: the relocated bytes and every other field the
 * frame writer reads, except the pointers and the binding it was given. */
static void digest_bound(const struct sgx535_depth_window_mesh_ordered_bound_view *b, char out[65])
{
    struct sha256 s;
    const struct sgx535_background_bound *g = &b->background;
    const uint32_t head[15] = {b->byte_count,
                               b->resolved_relocations,
                               b->bank_base[0],
                               b->bank_base[1],
                               b->ta_stream_va_bytes,
                               b->event_pds_va_bytes,
                               b->reset_actions,
                               g->bank.bank_base_va_bytes,
                               g->bank.entry_offset_bytes,
                               g->bank.register_offset_bytes,
                               g->bank.register_word,
                               g->bgobjtag_word,
                               g->bgobj_word,
                               g->bgdepth_word,
                               g->resolved_relocations};
    sha256_init(&s);
    sha256_add(&s, head, sizeof(head));
    sha256_add(&s, b->required_isp_reset, sizeof(b->required_isp_reset));
    sha256_add(&s, b->depth_base_words, sizeof(b->depth_base_words));
    for (unsigned i = 0; i < SGX535_TASK_LAUNCH_STAGE_COUNT; i++) {
        const struct sgx535_task_launch_stage_plan *p = &b->stages[i];
        sha256_add(&s, &p->count, sizeof(p->count));
        sha256_add(&s, p->actions, p->count * sizeof(*p->actions));
        sha256_add(&s, p->unknown_value_masks, p->count * sizeof(*p->unknown_value_masks));
    }
    add_background(&s, &g->image);
    sha256_add(&s, b->bytes, b->byte_count);
    sha256_hex(&s, out);
}

static const struct {
    const char *name;
    uint32_t interpolation[3];
    unsigned groups;
    bool f32, no_depth;
    uint32_t width, height;
    const char *sha256, *bound_sha256;
    bool window; /* window-space positions, not clip-space */
} objects[] = {
    {"smooth primary",
     {1},
     1,
     false,
     true,
     64,
     64,
     "0382d12b1873feebd314ae27827c8046d4758ad515a03a0a7556c672a06dad88",
     "8b5d3a3bbcac1e0257b57dc7c50dd7fb061766f2ad04873d4f5c5f57febddf9c",
     false},
    {"smooth primary depth",
     {1},
     1,
     false,
     false,
     64,
     64,
     "f5a5baab9ac0cb473ccc36f3d5542fde4514f23458ffee24200172c6dcca39e3",
     "3fd7e2e6f20520a894372723523255037381cc22b02d2da6181ae224789eef48",
     false},
    {"flat primary",
     {2},
     1,
     false,
     true,
     64,
     64,
     "4ad316f51a7145c850e8aace99276da660130e37253e339214d92ca50c530293",
     "93f27243f9112187a9ea59a1cf60c05da6de25c92162ed9f84eae9b3fc55133c",
     false},
    {"flat primary depth",
     {2},
     1,
     false,
     false,
     64,
     64,
     "33c2f78d0242c43ab6ab0b5d1f1c63ec8ac61d12cc08f9a928a69305f0fb8bf1",
     "467fa49c2155505f1b609925a0f03c274dcbc50ada46961616e71563b1b01689",
     false},
    {"solid primary",
     {0},
     1,
     false,
     true,
     64,
     64,
     "581cc9e00f713c3d907274d3b07ac292be3c8cb2d304961f74f347b1e493af70",
     "b596e3dc0f644600f66fd9fef6d61a581de73ac7c5a9219d1a749704366155d0",
     false},
    {"solid primary depth",
     {0},
     1,
     false,
     false,
     64,
     64,
     "b84111bcd6416d6d93b8b51b6b2339cb73f643696dd2407538e38ff9467adc8d",
     "bedf3b20dccc1cf93dd3f3a5dfcfc3e8bdc1739a00479e4421337f6de32aca9f",
     false},
    {"smooth f32",
     {1},
     1,
     true,
     true,
     64,
     64,
     "2aa76fbd3eb3c3f10e80c5b0d31ddf326e6965083d8dfa6ea260358a94b0f63c",
     "9a7d923df0040c72ef99f675d083847cf99b41bf1036d1ede5ef5cb6c1b7b60f",
     false},
    {"smooth f32 depth",
     {1},
     1,
     true,
     false,
     64,
     64,
     "4ffb82e0eeeed12c4e9d7cbde368d5a00f03d7f814545f43186bc816ca4af4b3",
     "23c77ccb63c0c345f78dd74a0f964464412d2392dcd535ebdb00b74e30879ca0",
     false},
    {"flat f32",
     {2},
     1,
     true,
     true,
     64,
     64,
     "151b74b95ff5edffff2f0a6b9592db72f081fb06171455370d8b58e1538e504c",
     "6fb04a2fae5cf91d3c378fd9a4cbe0fc9fa8d08b240189fbd11fda95843f390a",
     false},
    {"flat f32 depth",
     {2},
     1,
     true,
     false,
     64,
     64,
     "cf173221202a39cdc884ccbf359b608fd3abfe34517daf20b3fa543e263ed828",
     "0d54c55a72036b369a396b4c269eef9078061658719f28bf436e4e6140ab0f22",
     false},
    {"smooth primary 97x31",
     {1},
     1,
     false,
     true,
     97,
     31,
     "eb1db06aa25c1864e8113e8e3a88c40a521971f794e70d2e50a3e67cbaa1b46f",
     "03dce284df5927fc62b726dfc94368bdfca917eb3f2b5cff2acfc0122de5bfa9",
     false},
    {"smooth primary depth 97x31",
     {1},
     1,
     false,
     false,
     97,
     31,
     "369f760e8b8615fcf9040a60824dd651acf583df1e17ad6d006e75493142c29c",
     "f20f5964444880eaca620873440a2e89aac511a7c8953a150199f521fe0f5cca",
     false},
    {"flat primary 97x31",
     {2},
     1,
     false,
     true,
     97,
     31,
     "6d9b18aff8163292c3f0ec8455a40d77930c8358c979164a202bdd9308b9f1bf",
     "cbbc729e48125cfefdad327e84e2fd5d844ce5acb534030271db25b73aed4229",
     false},
    {"flat primary depth 97x31",
     {2},
     1,
     false,
     false,
     97,
     31,
     "ede37136d1022cb4a66695556b10d0aded65bcf061b22350261aae0ee26084dc",
     "dc2a84215b8f078032e9038914b09456cf1929ee436a0139e8f7eb3dee5d4cd4",
     false},
    {"solid primary 97x31",
     {0},
     1,
     false,
     true,
     97,
     31,
     "c61553c804f6189f985f350e7d6f2b3b698dc70ab5c64d39671043f8639b0fb8",
     "201c2cc997bda8211a6524fbcf5a74d0f6c27d392ecfd146321f42dbad078ecb",
     false},
    {"solid primary depth 97x31",
     {0},
     1,
     false,
     false,
     97,
     31,
     "c16646c46d954fa43ee20765137b9830005fc837814e00e37e24c18bf948c833",
     "41cef7beab135e6a6dd325ca9185866ddfd27055ea6c7f729562b0b558e61a33",
     false},
    {"smooth f32 97x31",
     {1},
     1,
     true,
     true,
     97,
     31,
     "b3bbf6961bd410b6aaeddfcd660f1e772d1d1e3e0aa7e405e34cb3401efd6028",
     "1f3757b1d7e55b4703e74fef09a2c000e0269dfad38136f8a9de6b6a71655d23",
     false},
    {"smooth f32 depth 97x31",
     {1},
     1,
     true,
     false,
     97,
     31,
     "5582dd0c3ee4d20f1dfc621193337c952b372aaa84907c016e5a6bd5063676ac",
     "1413053c6785c81285159d4fa967db8d326c3f174693674f0224a46deb85807f",
     false},
    {"flat f32 97x31",
     {2},
     1,
     true,
     true,
     97,
     31,
     "462d711c58b63f9766ae7d7005089c1d7ff16dbc483a84baf2149381c42044e0",
     "8f0f777b57a32bc60f30f937b86a99d430d4cd262a3064175c788358033a1e3e",
     false},
    {"flat f32 depth 97x31",
     {2},
     1,
     true,
     false,
     97,
     31,
     "537a4ab378f72e0a09913768a9f349d4301ad7f6c4332108d2f450092c45b1fd",
     "434425b557178b6ef317013e2f017498328c7f4bc4caf0bdd846ce43ed71d223",
     false},
    {"solid f32",
     {0},
     1,
     true,
     true,
     64,
     64,
     "be860e1cf052ffdb2db0c103bf05dcdec1e7d102408e9da93b43b7b25cf5c741",
     "b596e3dc0f644600f66fd9fef6d61a581de73ac7c5a9219d1a749704366155d0",
     false},
    {"solid f32 depth",
     {0},
     1,
     true,
     false,
     64,
     64,
     "5fd0e0b0b0306e6cbd38a549347dd64bfff440832bab63bccd5f0c17d0c1e096",
     "bedf3b20dccc1cf93dd3f3a5dfcfc3e8bdc1739a00479e4421337f6de32aca9f",
     false},
    {"solid f32 97x31",
     {0},
     1,
     true,
     true,
     97,
     31,
     "186780f4491ec19170821439aa47f50c8cb01911bdcd98a3195f070ad7124b9e",
     "201c2cc997bda8211a6524fbcf5a74d0f6c27d392ecfd146321f42dbad078ecb",
     false},
    {"solid f32 depth 97x31",
     {0},
     1,
     true,
     false,
     97,
     31,
     "ac5d14544b568c9840ba876d761f864bee82d7008153fbefdd1914d2d2544bf8",
     "41cef7beab135e6a6dd325ca9185866ddfd27055ea6c7f729562b0b558e61a33",
     false},
    {"mixed primary",
     {0, 1, 2},
     3,
     false,
     false,
     64,
     64,
     "b56487194c5075daf5cb6ada3781c1799e98769cf8cdb95bf165c4cbd4d9dbc5",
     "d535756b4003af176908e49aa9431b491ef29ff5e22aad8479784efc1bc92420",
     false},
    {"mixed f32",
     {1, 2, 1},
     3,
     true,
     false,
     64,
     64,
     "a5f4d2cd12bbe60fd0231407366ad1cffbc173435192f55f99219dc86bbfeb3b",
     "07fc552ee803a9d494045acecfb59504fb323bd9a38b28590a14b567b78b93ee",
     false},
    {"window smooth primary",
     {1},
     1,
     false,
     false,
     64,
     64,
     "44f1f389e80fce9f43ef9b1306c4dff324bee630055e79b28ef59088e5e41915",
     "a28626b1253aa5101fb06a271ce74a6f25579c966992bff4b9ff8a5112edaf26",
     true},
    {"window flat primary",
     {2},
     1,
     false,
     false,
     64,
     64,
     "bd17b8f9a98f2129a5b251de4d1b66a0204d4cf87dce5df087bdd496735c8e86",
     "4f6deda165cd85f8c129b5216a6b44f6bba8a3994ec430d0550ebb3b2a6fb980",
     true},
    {"window solid primary",
     {0},
     1,
     false,
     false,
     64,
     64,
     "8ca589274cb04f022527c11d2d862c090edb177ffc59019898e2196b9e57d2c0",
     "009522ffaa2c99a926cb2e4fca86d769b4b2ef0ef75922dfb347f7d8f2178279",
     true},
    {"window smooth f32",
     {1},
     1,
     true,
     false,
     64,
     64,
     "6aedb7f9800107983eb783e41c78622eebb2ca2739512fb673da1f34b9793688",
     "fd7d0e70c36b19b7e8ad4e0546eac595bd607234d94196d104e35e206cd233bd",
     true},
    {"window flat f32",
     {2},
     1,
     true,
     false,
     64,
     64,
     "64c6e2e151a0762e478d11c6d869d7f9afd49871355ae46df870b91ad121cd61",
     "354447314d1d61b805c1ddf3c7c16eac3152906e333f4eeca77e18db24f9c37d",
     true},
    {"window solid f32",
     {0},
     1,
     true,
     false,
     64,
     64,
     "c29162657e85007b417bfc24eac1693ae52908898635dbecb8b272c908c215a8",
     "009522ffaa2c99a926cb2e4fca86d769b4b2ef0ef75922dfb347f7d8f2178279",
     true},
    {"window smooth primary 97x31",
     {1},
     1,
     false,
     true,
     97,
     31,
     "c7cf34f742f92134cb6527647cead7ed268329db1b2afd8677614ae0072558b5",
     "bcf6e2fefe677af0d04cdffda5cf5e2ac49fb1b6967558c01e5af32e2a0c09ac",
     true},
    {"window smooth f32 97x31",
     {1},
     1,
     true,
     true,
     97,
     31,
     "4cf8924d15496b49d8006787e09a24a432df6a6b53356efb2c59f6e1e3e8ad55",
     "23ca8c8d301ef8c4c98c28d933c3ebef90ff650a712059fcc3c88752384c1567",
     true},
};
/* The groups of object I, as the frame writers build them. */
static void make_groups(unsigned i, struct sgx535_depth_window_mesh_single_sample_request r[3],
                        struct group g[3])
{
    const enum positions space = !objects[i].window ? CLIP_SPACE
                                 : objects[i].f32   ? WINDOW_SPACE_RHW
                                                    : WINDOW_SPACE;
    for (unsigned j = 0; j < objects[i].groups; j++)
        make_group(&r[j], &g[j], objects[i].interpolation[j], objects[i].no_depth, objects[i].width,
                   objects[i].height, space);
}
static void ordered_objects(void)
{
    for (unsigned i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        struct sgx535_depth_window_mesh_single_sample_request r[3];
        struct group g[3];
        struct sgx535_depth_window_mesh_ordered *o = NULL;
        struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
        struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
        struct sgx535_depth_window_mesh_binding binding;
        const struct sgx535_depth_window_mesh_ordered_view *v;
        uint32_t bytes;
        char hex[65];
        void *scratch;
        make_groups(i, r, g);
        CHECK(!sgx535_depth_window_mesh_ordered_workspace(r, objects[i].groups, &bytes));
        scratch = calloc(1, bytes);
        CHECK(scratch);
        CHECK(!sgx535_depth_window_mesh_ordered_create(r, objects[i].groups, objects[i].f32, &o,
                                                       scratch, bytes));
        v = sgx535_depth_window_mesh_ordered_view(o);
        CHECK(v && v->group_count == objects[i].groups);
        digest(v, hex);
        if (strcmp(hex, objects[i].sha256))
            fprintf(stderr, "digest %s: %s\n", objects[i].name, hex);
        CHECK(!strcmp(hex, objects[i].sha256));
        free(scratch);
        /* The frame writer binds the object next: relocated bytes and launch stages. */
        CHECK(!sgx535_depth_window_mesh_ordered_bind_sizes(r, objects[i].groups, &sizes));
        scratch = calloc(1, sizes.workspace_bytes);
        CHECK(scratch);
        literal_binding(v, &binding);
        CHECK(!sgx535_depth_window_mesh_ordered_bind(r, objects[i].groups, o, &binding, &bound,
                                                     scratch, sizes.workspace_bytes));
        CHECK(sgx535_depth_window_mesh_ordered_bound_view(bound));
        digest_bound(sgx535_depth_window_mesh_ordered_bound_view(bound), hex);
        if (strcmp(hex, objects[i].bound_sha256))
            fprintf(stderr, "bound %s: %s\n", objects[i].name, hex);
        CHECK(!strcmp(hex, objects[i].bound_sha256));
        sgx535_depth_window_mesh_ordered_bound_destroy(bound);
        sgx535_depth_window_mesh_ordered_destroy(o);
        free(scratch);
    }
}
/* ---- the window mesh's own entry points ---- */

/* A task as its consumers read it: the header words, the program with its
 * registers, the sections, relocations and requirements, and the bytes of every
 * section from the buffer its source names. */
static void add_task(struct sha256 *s, const struct sgx535_window_mesh_task *t,
                     const uint8_t *geometry)
{
    const uint32_t head[21] = {t->version,
                               t->profile,
                               t->core_id,
                               t->revision,
                               t->width,
                               t->height,
                               t->stride_bytes,
                               t->order,
                               t->interpolation,
                               t->vertex_count,
                               t->index_count,
                               t->missing_mesh_contracts,
                               t->section_count,
                               t->relocation_count,
                               t->ta_stream_section,
                               t->event_pds_section,
                               t->fragment_code_bytes,
                               t->fragment_temp_words,
                               t->dms_temp_allocation_bytes,
                               t->event_use_offset_bytes,
                               t->fragment_use_extent_bytes};
    const uint32_t code[8] = {
        t->fragment.encoding.word_count,    t->fragment.encoding.temp_register_count,
        t->fragment.primary_register_count, t->fragment.secondary_register_count,
        t->fragment.uniform_words_used[0],  t->fragment.uniform_words_used[1],
        t->fragment.uniform_words_used[2],  t->fragment.uniform_words_used[3]};
    sha256_add(s, head, sizeof(head));
    sha256_add(s, &t->window, sizeof(t->window));
    sha256_add(s, &t->geometry, sizeof(t->geometry));
    sha256_add(s, &t->scene, sizeof(t->scene));
    sha256_add(s, &t->secondary, sizeof(t->secondary));
    sha256_add(s, code, sizeof(code));
    sha256_add(s, t->fragment.encoding.words,
               t->fragment.encoding.word_count * sizeof(*t->fragment.encoding.words));
    sha256_add(s, t->sections, t->section_count * sizeof(*t->sections));
    sha256_add(s, t->relocations, t->relocation_count * sizeof(*t->relocations));
    sha256_add(s, t->requirements, sizeof(t->requirements));
    sha256_add(s, geometry, t->geometry.bytes);
    for (unsigned i = 0; i < t->section_count; i++) {
        const struct sgx535_window_mesh_section *a = &t->sections[i];
        const uint8_t *source = a->source == SGX535_WINDOW_MESH_GEOMETRY     ? geometry
                                : a->source == SGX535_WINDOW_MESH_PDS        ? t->pds
                                : a->source == SGX535_WINDOW_MESH_VERTEX_USE ? t->vertex_use
                                : a->source == SGX535_WINDOW_MESH_FRAGMENT_USE
                                    ? t->fragment_use
                                    : t->secondary_upload;
        sha256_add(s, source + a->byte_offset, a->byte_count);
    }
}

/* The single-sample entry's window task, and with `background` the BG6 image beside it: the
 * request is the ordered route's own (make_group). The smooth, flat and solid programs at 64 x 64
 * and the odd 97 x 31 extent. */
static const struct {
    const char *name;
    bool background;
    uint32_t interpolation, width, height;
    const char *sha256;
} entries[] = {
    {"smooth", false, 1, 64, 64,
     "4eb265b114c4084001cb0b1b1dec2d8c4a5e6e576fca8ce79a7b838689108a55"},
    {"flat", false, 2, 64, 64, "4c89c81b9d9a6434ecaf923432ee9bf3cf1388bbb61b74e1f94198355bb3dc4d"},
    {"smooth 97x31", false, 1, 97, 31,
     "2dc5a46016a9ac8a63528c6490f18d187a17ed75ceea0077671591c2cc591383"},
    {"background smooth", true, 1, 64, 64,
     "7020e2458cc9b9e78eb5e22a9dd99dac81377bc8d7d4f3841e641607c88c1319"},
    {"background flat", true, 2, 64, 64,
     "c5ac2049933ea7c850c4f7995670bd931abaef42fe812afada5383e147f722b6"},
    {"background solid", true, 0, 64, 64,
     "0fe37a86c660f28e7bb0302fb73e87ac8a7f22cf88ea2ba119c72077f52dc36c"},
    {"background solid 97x31", true, 0, 97, 31,
     "a932f2ec83099ac163d61b46447c5a930cdba73edc31dc9a30db3687258c1799"},
};
static void window_entries(void)
{
    enum { CAPACITY = 16384 };
    struct sgx535_depth_window_mesh_workspace *w = calloc(1, sizeof(*w));
    struct sgx535_depth_window_mesh_task *t = calloc(1, sizeof(*t));
    uint8_t *geometry = calloc(1, CAPACITY), *scratch = calloc(1, 2 * CAPACITY);
    CHECK(w && t && geometry && scratch);
    for (unsigned i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        struct sgx535_depth_window_mesh_single_sample_request r;
        struct sgx535_single_sample_lowering lowering;
        struct group g;
        struct sha256 s;
        char hex[65];
        make_group(&r, &g, entries[i].interpolation, true, entries[i].width, entries[i].height,
                   WINDOW_SPACE);
        memset(t, 0, sizeof(*t));
        CHECK(sgx535_depth_window_mesh_single_sample_build(
                  &r, SGX535_WINDOW_PRIMARY_COLOR, t, &lowering, geometry, CAPACITY, w, scratch,
                  2 * CAPACITY) == SGX535_TASK_OK);
        sha256_init(&s);
        add_task(&s, &t->seed.foreground, geometry);
        if (entries[i].background)
            add_background(&s, &t->seed.background);
        sha256_hex(&s, hex);
        if (strcmp(hex, entries[i].sha256))
            fprintf(stderr, "entry %s: %s\n", entries[i].name, hex);
        CHECK(!strcmp(hex, entries[i].sha256));
    }
    free(scratch);
    free(geometry);
    free(t);
    free(w);
}
/* An encoder that refuses any one instruction of a construction fails the whole
 * object: the varying packet, the colour programs and the solid one are all
 * reached from ordered_create, none of them continues with a shortened program. */
static void refused_objects(void)
{
    static const char *const names[] = {"smooth primary", "flat f32 depth", "solid primary",
                                        "mixed f32"};
    for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        struct sgx535_depth_window_mesh_single_sample_request r[3];
        struct group g[3];
        struct sgx535_depth_window_mesh_ordered *o = NULL;
        unsigned i, total;
        uint32_t bytes;
        void *scratch;
        for (i = 0; i < sizeof(objects) / sizeof(objects[0]); i++)
            if (!strcmp(objects[i].name, names[k]))
                break;
        CHECK(i < sizeof(objects) / sizeof(objects[0]));
        make_groups(i, r, g);
        CHECK(!sgx535_depth_window_mesh_ordered_workspace(r, objects[i].groups, &bytes));
        scratch = calloc(1, bytes);
        CHECK(scratch);
        refuse = appends = 0;
        CHECK(!sgx535_depth_window_mesh_ordered_create(r, objects[i].groups, objects[i].f32, &o,
                                                       scratch, bytes) &&
              o);
        sgx535_depth_window_mesh_ordered_destroy(o);
        total = appends;
        CHECK(total >= 2); /* the solid program's two packs at least */
        for (refuse = 1; refuse <= total; refuse++) {
            o = NULL;
            appends = 0;
            CHECK(sgx535_depth_window_mesh_ordered_create(r, objects[i].groups, objects[i].f32, &o,
                                                          scratch, bytes) &&
                  !o);
        }
        refuse = 0;
        free(scratch);
    }
}
static void sha256_vector(void)
{
    struct sha256 s;
    char hex[65];
    sha256_init(&s);
    sha256_add(&s, "abc", 3);
    sha256_hex(&s, hex);
    CHECK(!strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

int main(void)
{
    sha256_vector();
    built_programs();
    ordered_objects();
    refused_objects();
    window_entries();
    printf("window_programs_checks=%u\n", checks);
    return 0;
}
