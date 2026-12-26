// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The words of the one-triangle scenes. Every literal here is a recorded word: the words, the
 * places, the addresses and the sizes come from a recording of the frame writer's scenes, the
 * registers from the frames recorded with them. None is computed
 * by the code under test, and the test decodes the links itself. */
#include "sgx535_engine121.h"
#include "sgx535_scene.h"
#include "sgx535_use_encode.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x);                         \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define COUNT(a) (sizeof(a) / sizeof(*(a)))
#define MAX_WORDS 37u

/* Both scenes at 64x64 with depth and no cull, the addresses 0. Without a prefix: the same words in
 * both. */
static const uint32_t solid_vertices[] = {0, 0,          0, 0x3f800000, 0x3f800000, 0,
                                          0, 0x3f800000, 0, 0x3f800000, 0,          0x3f800000};
static const uint32_t colour_vertices[] = {0,          0,          0, 0x3f800000, 0, 0, 0, 0,
                                           0x3f800000, 0,          0, 0x3f800000, 0, 0, 0, 0,
                                           0,          0x3f800000, 0, 0x3f800000, 0, 0, 0, 0};
static const uint32_t mask_vertices[] = {
    0, 0,          0x3f800000, 0x3f800000, 0x42800000, 0,          0x3f800000, 0x3f800000,
    0, 0x42800000, 0x3f800000, 0x3f800000, 0x42800000, 0x42800000, 0x3f800000, 0x3f800000};
static const uint32_t indices[] = {0x00010000, 0x00030002, 0x00010002, 0x00010000, 2};
static const uint32_t solid_vertex_use[] = {0xa0000000, 0x28a13001, 0xa0200000, 0xfb275000,
                                            0xa0000000, 0x28a13001, 0xa0200000, 0xfb275000};
static const uint32_t colour_vertex_use[] = {0xa0000000, 0x28a17001, 0xa0200000, 0xfb275000,
                                             0xa0000000, 0x28a13001, 0xa0200000, 0xfb275000};
static const uint32_t solid_fragment_use[] = {0xf0040101, 0x40801c19, 0xf0040184, 0x40841c25};
static const uint32_t colour_fragment_use[] = {
    0xa0000000, 0x28a10000, 0xa0200080, 0x28a10000, 0xa0400100, 0x28a10000, 0xa0600180, 0x28a10000,
    0x00800000, 0xfca00000, 0x00a00000, 0xfca0f1c0, 0x00c00004, 0x18a00200, 0x00000305, 0x18a00000,
    0x00c00084, 0x18a00200, 0x00200305, 0x18a00000, 0x00c00104, 0x18a00200, 0x00400305, 0x18a00000,
    0x00c00184, 0x18a00200, 0x00600305, 0x18a00000, 0x20040000, 0x40a10c11, 0x20040080, 0x40a10c09,
    0x20040100, 0x40a10c05, 0x20040180, 0x40a50c21};
static const uint32_t state_use[] = {0xa0000000, 0x28a1a001, 0xa0200580, 0xfb274000,
                                     0xa0000000, 0x28a1f001, 0xa0200800, 0xfb274000,
                                     0xa0000000, 0x28a11001, 0xa0200100, 0xfb274000};
static const uint32_t solid_event_use[] = {0,          0xf8348000, 0,          0, 0xa4208182,
                                           0xfb200004, 0xa1200082, 0xfb240004, 0, 0xf8040140};
static const uint32_t colour_event_use[] = {0,          0xf8348000, 0,          0,
                                            0xa4208182, 0xfb200004, 0xa1200082, 0xfb240004};
static const uint32_t solid_vertex_pds[] = {
    0,          0x80600003, 0, 0, 0x00200000, 0,          0,          0,
    0x00000010, 0,          0, 0, 0x67800070, 0x2f030343, 0x030803e5, 0xaf000000,
    0,          0x80600003, 0, 0, 0x00200000, 0,          0,          0,
    0x00000010, 0,          0, 0, 0x67800070, 0x2f030343, 0x030803e5, 0xaf000000};
static const uint32_t colour_vertex_pds[] = {
    0,          0x80e00007, 0, 0, 0x00200000, 0,          0,          0,
    0x00000020, 0,          0, 0, 0x67800070, 0x2f030343, 0x030803e5, 0xaf000000,
    0,          0x80600003, 0, 0, 0x00200000, 0,          0,          0,
    0x00000010, 0,          0, 0, 0x67800070, 0x2f030343, 0x030803e5, 0xaf000000};
static const uint32_t solid_fragment_pds[] = {0, 0x38000000, 0, 0, 0, 0,          0,
                                              0, 0x00000020, 0, 0, 0, 0x07000345, 0xaf000000};
static const uint32_t colour_fragment_pds[] = {0x00080000, 0x38000000, 0,          0,          0, 0,
                                               0,          0,          0x00000020, 0x0fd0000f, 0, 0,
                                               0x07000345, 0x070418a2, 0xaf000000};
static const uint32_t empty_pds[] = {0xaf000000};
static const uint32_t state_pds[] = {
    0, 0x8140000a, 0x00200000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07030223, 0x07042345, 0xaf000000, 0,
    0, 0x81e0000f, 0x00200000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07030223, 0x07042345, 0xaf000000};
static const uint32_t terminate_pds[] = {0, 0x80200001, 0x00200000, 0,         0, 0, 0, 0, 0, 0, 0,
                                         0, 0x07030223, 0x07042345, 0xaf000000};
static const uint32_t event_pds[] = {
    0,          0,          0,          0x80000003, 0x00200000, 0,          0,          0,
    8,          0,          2,          0x10000000, 0x0007f800, 0x07f80000, 0x08000000, 0,
    0xcf820030, 0x87600000, 0x90000005, 0x070003e5, 0xaf000000, 0xcf820830, 0x87600000, 0x90000014,
    0x07042363, 0x170086e0, 0xf7800b31, 0xcf621031, 0xc762c070, 0xf7800b32, 0xcf641432, 0xc764c070,
    0xf7811933, 0xcf661833, 0xc766c070, 0x070b0345, 0xaf000000};
static const uint32_t solid_state[] = {
    0x00005d41, 0x00400000, 0x10000000, 0x00078000, 0x0c000000, 0x42000000, 0x42000000,
    0x42000000, 0xc2000000, 0x3f000000, 0x3f000000, 0x04001000, 0x33d6bf95, 0x00088000,
    0,          0,          0x000054c5, 0x07f00100, 0x02000000, 0,          0,
    0,          0,          0,          0x04001000, 0x00010000, 0};
static const uint32_t colour_state[] = {
    0x0000dd41, 0x00400000, 0,          0x30030004, 0x0c000000, 0x42000000, 0x42000000,
    0x42000000, 0xc2000000, 0x3f000000, 0x3f000000, 0x08001000, 0x33d6bf95, 0x00088000,
    7,          0,          0x000054c5, 0x07f00100, 0x02000000, 0,          0,
    0,          0,          0,          0x04001000, 0x00010000, 0};
static const uint32_t terminate[] = {0x00002000, 0x00040004};
static const uint32_t pbe[] = {0x001f8000, 0, 0, 0x0003f03f};
static const uint32_t clear_use[] = {0x0000ff00, 0xfca7f181};
static const uint32_t clear_pds[] = {0, 0,          0, 0, 0, 0,          0,
                                     0, 0x00000020, 0, 0, 0, 0x07000345, 0xaf000000};
static const uint32_t clear_state_pds[] = {
    0, 0x8140000a, 0x00200000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07030223, 0x07042345, 0xaf000000};
static const uint32_t clear_state[] = {
    0x000054c5, 0x01e00100, 0x0e000000, 0, 0x00030000, 0x0c000000, 0, 0, 0x04001000, 0x00010000, 0};
static const uint32_t solid_secondary[] = {
    0, 0x80000004, 0, 0, 0, 0,          0,          0,          0,          0,
    0, 0,          0, 0, 0, 0,          0x07030223, 0x07042345, 0xaf000000, 0,
    0, 0,          0, 0, 0, 0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000};
static const uint32_t stream[] = {0x40000000, 0x0c02a203, 0x81400006, 0, 0, 0, 0x02000103,
                                  0x40000000, 0x0c02a203, 0x81400006, 0, 0, 0, 0x02000103,
                                  0x40000000, 0x0c02a204, 0x81400003, 0, 0, 0, 0x04000203,
                                  0x60000000, 0x0c02a201, 0xc0000000};
static const struct recorded_section {
    uint32_t buffer, offset, bytes, alignment;
    const uint32_t *words;
} recorded[2][SCENE_SECTIONS] = {
    {[SCENE_VERTICES] = {SGX535_SCENE_VERTICES, 0, 48, 16, solid_vertices},
     [SCENE_MASK_VERTICES] = {SGX535_SCENE_VERTICES, 48, 64, 16, mask_vertices},
     [SCENE_INDICES] = {SGX535_SCENE_VERTICES, 112, 20, 2, indices},
     [SCENE_VERTEX_USE] = {SGX535_SCENE_USE_VERTEX, 0, 32, 32, solid_vertex_use},
     [SCENE_FRAGMENT_USE] = {SGX535_SCENE_USE_FRAGMENT, 0, 16, 32, solid_fragment_use},
     [SCENE_STATE_USE] = {SGX535_SCENE_USE_VERTEX, 32, 48, 32, state_use},
     [SCENE_EVENT_USE] = {SGX535_SCENE_USE_FRAGMENT, 32, 40, 32, solid_event_use},
     [SCENE_VERTEX_PDS] = {SGX535_SCENE_PDS, 0, 128, 32, solid_vertex_pds},
     [SCENE_FRAGMENT_PDS] = {SGX535_SCENE_PDS, 128, 56, 32, solid_fragment_pds},
     [SCENE_EMPTY_PDS] = {SGX535_SCENE_PDS, 192, 4, 32, empty_pds},
     [SCENE_STATE_PDS] = {SGX535_SCENE_PDS, 224, 124, 32, state_pds},
     [SCENE_TERMINATE_PDS] = {SGX535_SCENE_PDS, 352, 60, 32, terminate_pds},
     [SCENE_EVENT_PDS] = {SGX535_SCENE_PDS, 416, 148, 32, event_pds},
     [SCENE_STATE] = {SGX535_SCENE_PDS, 576, 108, 16, solid_state},
     [SCENE_TERMINATE] = {SGX535_SCENE_PDS, 208, 8, 16, terminate},
     [SCENE_PBE] = {SGX535_SCENE_PDS, 688, 16, 16, pbe},
     [SCENE_CLEAR_USE] = {SGX535_SCENE_USE_FRAGMENT, 1568, 8, 32, clear_use},
     [SCENE_CLEAR_PDS] = {SGX535_SCENE_PDS, 896, 56, 32, clear_pds},
     [SCENE_CLEAR_STATE_PDS] = {SGX535_SCENE_PDS, 960, 60, 32, clear_state_pds},
     [SCENE_CLEAR_STATE] = {SGX535_SCENE_PDS, 1024, 44, 16, clear_state},
     [SCENE_SECONDARY] = {SGX535_SCENE_PDS, 1184, 116, 32, solid_secondary},
     [SCENE_STREAM] = {SGX535_SCENE_PDS, 1312, 96, 16, stream}},
    {[SCENE_VERTICES] = {SGX535_SCENE_VERTICES, 0, 96, 16, colour_vertices},
     [SCENE_MASK_VERTICES] = {SGX535_SCENE_VERTICES, 96, 64, 16, mask_vertices},
     [SCENE_INDICES] = {SGX535_SCENE_VERTICES, 160, 20, 2, indices},
     [SCENE_VERTEX_USE] = {SGX535_SCENE_USE_VERTEX, 0, 32, 32, colour_vertex_use},
     [SCENE_FRAGMENT_USE] = {SGX535_SCENE_USE_FRAGMENT, 0, 144, 32, colour_fragment_use},
     [SCENE_STATE_USE] = {SGX535_SCENE_USE_VERTEX, 32, 48, 32, state_use},
     [SCENE_EVENT_USE] = {SGX535_SCENE_USE_FRAGMENT, 160, 32, 32, colour_event_use},
     [SCENE_VERTEX_PDS] = {SGX535_SCENE_PDS, 0, 128, 32, colour_vertex_pds},
     [SCENE_FRAGMENT_PDS] = {SGX535_SCENE_PDS, 128, 60, 32, colour_fragment_pds},
     [SCENE_EMPTY_PDS] = {SGX535_SCENE_PDS, 192, 4, 32, empty_pds},
     [SCENE_STATE_PDS] = {SGX535_SCENE_PDS, 224, 124, 32, state_pds},
     [SCENE_TERMINATE_PDS] = {SGX535_SCENE_PDS, 352, 60, 32, terminate_pds},
     [SCENE_EVENT_PDS] = {SGX535_SCENE_PDS, 416, 148, 32, event_pds},
     [SCENE_STATE] = {SGX535_SCENE_PDS, 576, 108, 16, colour_state},
     [SCENE_TERMINATE] = {SGX535_SCENE_PDS, 208, 8, 16, terminate},
     [SCENE_PBE] = {SGX535_SCENE_PDS, 688, 16, 16, pbe},
     [SCENE_CLEAR_USE] = {SGX535_SCENE_USE_FRAGMENT, 1568, 8, 32, clear_use},
     [SCENE_CLEAR_PDS] = {SGX535_SCENE_PDS, 896, 56, 32, clear_pds},
     [SCENE_CLEAR_STATE_PDS] = {SGX535_SCENE_PDS, 960, 60, 32, clear_state_pds},
     [SCENE_CLEAR_STATE] = {SGX535_SCENE_PDS, 1024, 44, 16, clear_state},
     [SCENE_STREAM] = {SGX535_SCENE_PDS, 1184, 96, 16, stream}},
};

/* The words that hold an address: the buffer and the byte offset each names, {solid, colour}. */
enum kind { USE, WHOLE, RECORD, ENTRY };
#define NONE UINT32_MAX
static const struct {
    uint32_t section, word, kind, buffer, offset[2];
} addresses[] = {
    {SCENE_VERTEX_PDS, 0, WHOLE, SGX535_SCENE_VERTICES, {0, 0}},
    {SCENE_VERTEX_PDS, 4, USE, SGX535_SCENE_USE_VERTEX, {0, 0}},
    {SCENE_VERTEX_PDS, 16, WHOLE, SGX535_SCENE_VERTICES, {48, 96}},
    {SCENE_VERTEX_PDS, 20, USE, SGX535_SCENE_USE_VERTEX, {16, 16}},
    {SCENE_FRAGMENT_PDS, 0, USE, SGX535_SCENE_USE_FRAGMENT, {0, 0}},
    {SCENE_STATE_PDS, 0, WHOLE, SGX535_SCENE_PDS, {640, 640}},
    {SCENE_STATE_PDS, 2, USE, SGX535_SCENE_USE_VERTEX, {32, 32}},
    {SCENE_STATE_PDS, 16, WHOLE, SGX535_SCENE_PDS, {576, 576}},
    {SCENE_STATE_PDS, 18, USE, SGX535_SCENE_USE_VERTEX, {48, 48}},
    {SCENE_TERMINATE_PDS, 0, WHOLE, SGX535_SCENE_PDS, {208, 208}},
    {SCENE_TERMINATE_PDS, 2, USE, SGX535_SCENE_USE_VERTEX, {64, 64}},
    {SCENE_EVENT_PDS, 0, USE, SGX535_SCENE_USE_FRAGMENT, {32, 160}},
    {SCENE_EVENT_PDS, 2, WHOLE, SGX535_SCENE_PDS, {688, 688}},
    {SCENE_EVENT_PDS, 4, USE, SGX535_SCENE_USE_FRAGMENT, {48, 176}},
    {SCENE_STATE, 2, RECORD, SGX535_SCENE_PDS, {1184, 192}},
    {SCENE_STATE, 4, RECORD, SGX535_SCENE_PDS, {128, 128}},
    {SCENE_CLEAR_PDS, 0, USE, SGX535_SCENE_USE_FRAGMENT, {1568, 1568}},
    {SCENE_CLEAR_STATE_PDS, 0, WHOLE, SGX535_SCENE_PDS, {1024, 1024}},
    {SCENE_CLEAR_STATE_PDS, 2, USE, SGX535_SCENE_USE_VERTEX, {32, 32}},
    {SCENE_CLEAR_STATE, 3, RECORD, SGX535_SCENE_PDS, {192, 192}},
    {SCENE_CLEAR_STATE, 5, RECORD, SGX535_SCENE_PDS, {896, 896}},
    {SCENE_SECONDARY, 0, WHOLE, SGX535_SCENE_PDS, {1280, NONE}},
    {SCENE_SECONDARY, 2, USE, SGX535_SCENE_USE_FRAGMENT, {64, NONE}},
    {SCENE_STREAM, 0, ENTRY, SGX535_SCENE_PDS, {224, 224}},
    {SCENE_STREAM, 3, WHOLE, SGX535_SCENE_VERTICES, {112, 160}},
    {SCENE_STREAM, 5, ENTRY, SGX535_SCENE_PDS, {64, 64}},
    {SCENE_STREAM, 7, ENTRY, SGX535_SCENE_PDS, {960, 960}},
    {SCENE_STREAM, 10, WHOLE, SGX535_SCENE_VERTICES, {112, 160}},
    {SCENE_STREAM, 12, ENTRY, SGX535_SCENE_PDS, {64, 64}},
    {SCENE_STREAM, 14, ENTRY, SGX535_SCENE_PDS, {288, 288}},
    {SCENE_STREAM, 17, WHOLE, SGX535_SCENE_VERTICES, {124, 172}},
    {SCENE_STREAM, 19, ENTRY, SGX535_SCENE_PDS, {0, 0}},
    {SCENE_STREAM, 21, ENTRY, SGX535_SCENE_PDS, {352, 352}},
};

/* What a size changes: the quad's corner, the viewport, the render clip, the pixel backend's words
 * and the depth control. */
static const struct size {
    uint32_t width, height, right, bottom, half_width, half_height, clip, pbe0, pbe3, zlsctl;
} sizes[] = {
    {1, 1, 0x3f800000, 0x3f800000, 0x3f000000, 0x3f000000, 0x00010001, 0x000f8000, 0x00000000,
     0x004501d0},
    {16, 16, 0x41800000, 0x41800000, 0x41000000, 0x41000000, 0x00010001, 0x000f8000, 0x0000f00f,
     0x004501d0},
    {17, 33, 0x41880000, 0x42040000, 0x41080000, 0x41840000, 0x00020003, 0x000f8000, 0x00020010,
     0x004501d0},
    {64, 64, 0x42800000, 0x42800000, 0x42000000, 0x42000000, 0x00040004, 0x001f8000, 0x0003f03f,
     0x004503d0},
    {1024, 600, 0x44800000, 0x44160000, 0x44000000, 0x43960000, 0x00400026, 0x01ff8000, 0x002573ff,
     0x00453fd0},
    {2047, 2048, 0x44ffe000, 0x45000000, 0x447fe000, 0x44800000, 0x00800080, 0x03ff8000, 0x007ff7fe,
     0x00457fd0},
    {2048, 2048, 0x45000000, 0x45000000, 0x44800000, 0x44800000, 0x00800080, 0x03ff8000, 0x007ff7ff,
     0x00457fd0},
};
#define SIZE_64 3

static const uint32_t uniforms[4] = {0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000};

typedef struct sgx535_depth_window_mesh_request scene_request;
static scene_request request(const struct size *z, uint32_t interpolation)
{
    const bool solid = interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    scene_request q;
    memset(&q, 0, sizeof(q));
    q.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    q.format = SGX535_DEPTH_D24S8;
    q.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    q.scene.foreground =
        (struct sgx535_window_mesh_request){.version = SGX535_WINDOW_MESH_CLIP_VERSION,
                                            .profile = SGX535_WINDOW_MESH_PROFILE,
                                            .core_id = SGX535_ENGINE121_CORE_ID,
                                            .revision = SGX535_ENGINE121_REVISION,
                                            .width = z->width,
                                            .height = z->height,
                                            .order = SGX535_WINDOW_MESH_DEINDEXED,
                                            .interpolation = interpolation,
                                            .uniforms = solid ? uniforms : NULL,
                                            .uniform_word_count = solid ? 4 : 0};
    return q;
}

static uint32_t want[SCENE_SECTIONS][MAX_WORDS];
static void want_recorded(bool colour)
{
    memset(want, 0, sizeof(want));
    for (uint32_t s = 0; s < SCENE_SECTIONS; s++)
        if (recorded[colour][s].bytes)
            memcpy(want[s], recorded[colour][s].words, recorded[colour][s].bytes);
}
static void compare(struct sgx535_scene *scene, const char *what)
{
    for (uint32_t s = 0; s < SCENE_SECTIONS; s++) {
        const uint32_t *w = sgx535_scene_words(scene, s);
        for (uint32_t i = 0; i < recorded[scene->colour][s].bytes / 4u; i++) {
            if (w[i] != want[s][i])
                fprintf(stderr, "%s, %s: section %u word %u is %08x, recorded %08x\n", what,
                        scene->colour ? "colour" : "solid", s, i, w[i], want[s][i]);
            CHECK(w[i] == want[s][i]);
        }
    }
}

static void test_words(void)
{
    struct sgx535_scene scene;
    for (uint32_t colour = 0; colour < 2; colour++) {
        const scene_request q =
            request(&sizes[SIZE_64], colour ? SGX535_VARYING_SMOOTH : SGX535_WINDOW_MESH_NO_INPUT);
        for (uint32_t s = 0; s < SCENE_SECTIONS; s++) {
            const struct recorded_section *r = &recorded[colour][s];
            const struct sgx535_scene_layout l = sgx535_scene_layout(colour, s);
            CHECK(l.bytes == r->bytes);
            CHECK(!r->bytes ||
                  (l.buffer == r->buffer && l.offset == r->offset && l.alignment == r->alignment));
        }
        memset(&scene, 0xa5, sizeof(scene));
        CHECK(sgx535_scene_build(&q, &scene));
        CHECK(scene.colour == colour);
        want_recorded(colour);
        compare(&scene, "64x64");
    }
}

static void test_variants(void)
{
    static const uint32_t inputs[] = {SGX535_WINDOW_MESH_NO_INPUT, SGX535_VARYING_SMOOTH,
                                      SGX535_VARYING_FLAT_REPLICATED};
    static const uint32_t other[4] = {0xbf800000, 0, 0x00000001, 0x7f7fffff};
    struct sgx535_scene scene;
    for (uint32_t n = 0; n < COUNT(sizes) * COUNT(inputs) * 2u * 3u; n++) {
        const struct size *z = &sizes[n / 18u];
        const uint32_t input = inputs[n / 6u % 3u], no_depth = n / 3u % 2u, cull = n % 3u;
        scene_request q = request(z, input);
        q.no_depth = no_depth;
        q.scene.foreground.cull = cull;
        want_recorded(input != SGX535_WINDOW_MESH_NO_INPUT);
        want[SCENE_MASK_VERTICES][4] = want[SCENE_MASK_VERTICES][12] = z->right;
        want[SCENE_MASK_VERTICES][9] = want[SCENE_MASK_VERTICES][13] = z->bottom;
        want[SCENE_STATE][1] = no_depth ? 0x01d00000 : 0x00400000;
        want[SCENE_STATE][5] = want[SCENE_STATE][6] = z->half_width;
        want[SCENE_STATE][7] = z->half_height;
        want[SCENE_STATE][8] = z->half_height | 0x80000000u;
        want[SCENE_STATE][13] =
            (input == SGX535_VARYING_FLAT_REPLICATED ? 0x000e8000 : 0x00088000) | cull;
        want[SCENE_TERMINATE][1] = z->clip;
        want[SCENE_PBE][0] = z->pbe0;
        want[SCENE_PBE][3] = z->pbe3;
        if (input == SGX535_WINDOW_MESH_NO_INPUT && cull) {
            q.scene.foreground.uniforms = other;
            memcpy(&want[SCENE_SECONDARY][25], other, sizeof(other));
        }
        CHECK(sgx535_scene_build(&q, &scene));
        compare(&scene, "variant");
    }
}

/* ISP_ZLSCTL's bits by number: LOADTILED/STORETILED 0 and 3, SLOADEN 1, ZLOADEN 2, ZSTOREEN 4,
 * FORCEZLOAD 5, FORCEZSTORE 6, SSTOREEN 7, the extent 15:8, the load format 17:16 and the store
 * format 19:18 (0 F32Z, 1 I24ZI8S), LOADMASK 21, STOREMASK 22. */
static void test_zlsctl(void)
{
    static const struct {
        struct sgx535_scene_zls z;
        uint32_t word;
    } words[] = {
        {{.pitch = 64, .store = true, .force_store = true}, 0x004503d0},
        {{.pitch = 64, .store = true}, 0x00450390},
        {{.pitch = 64}, 0x00050300},
        {{.pitch = 64, .force_store = true}, 0x00050300},
        {{.pitch = 64, .load = true}, 0x00250326},
        {{.pitch = 64, .load = true, .store = true, .force_store = true}, 0x006503f6},
        {{.pitch = 64, .store = true, .force_store = true, .tiled = true}, 0x004503d9},
        {{.pitch = 1, .store = true, .force_store = true}, 0x004501d0},
        {{.pitch = 33, .store = true, .force_store = true}, 0x004503d0},
        {{.pitch = 4096, .store = true, .force_store = true}, 0x0045ffd0},
        /* a chain's jobs: the first, a middle one and the last, with a stencil plane and without */
        {{.pitch = 64,
          .store = true,
          .force_store = true,
          .store_scratch = true,
          .scratch_stencil = true},
         0x004103d0},
        {{.pitch = 64, .store = true, .force_store = true, .store_scratch = true}, 0x00410350},
        {{.pitch = 64,
          .load = true,
          .store = true,
          .force_store = true,
          .load_scratch = true,
          .store_scratch = true,
          .scratch_stencil = true},
         0x006003f6},
        {{.pitch = 64,
          .load = true,
          .store = true,
          .force_store = true,
          .load_scratch = true,
          .store_scratch = true},
         0x00600374},
        {{.pitch = 64,
          .load = true,
          .store = true,
          .force_store = true,
          .load_scratch = true,
          .scratch_stencil = true},
         0x006403f6},
        {{.pitch = 64, .load = true, .store = true, .force_store = true, .load_scratch = true},
         0x006403f4},
    };
    for (uint32_t i = 0; i < COUNT(words); i++)
        CHECK(sgx535_scene_zlsctl(&words[i].z) == words[i].word);
    for (uint32_t i = 0; i < COUNT(sizes); i++)
        CHECK(sgx535_scene_zlsctl(&(struct sgx535_scene_zls){
                  .pitch = sizes[i].width, .store = true, .force_store = true}) == sizes[i].zlsctl);
}

/* Every section in a buffer of its own: another code page, another place in it, another bank. */
static void made_up(struct sgx535_scene_place place[SCENE_SECTIONS])
{
    for (uint32_t s = 0; s < SCENE_SECTIONS; s++)
        place[s] = (struct sgx535_scene_place){.va = 0x40000100u + s * 0x88000u,
                                               .bytes = 0x2000,
                                               .at = 0x20u * (s * 7u + 1u),
                                               .bank = (s * 3u + 1u) & 15u};
}
/* Writes into WANT the addresses of the sections of the bit mask SELECTED. */
static void want_linked(bool colour, uint32_t selected, const struct sgx535_scene_place *place)
{
    for (uint32_t i = 0; i < COUNT(addresses); i++) {
        const uint32_t offset = addresses[i].offset[colour];
        uint32_t *w = &want[addresses[i].section][addresses[i].word], t = 0, va;
        if (offset == NONE || !(selected >> addresses[i].section & 1u))
            continue;
        while (t < SCENE_SECTIONS &&
               (recorded[colour][t].buffer != addresses[i].buffer ||
                offset - recorded[colour][t].offset >= recorded[colour][t].bytes))
            t++;
        CHECK(t < SCENE_SECTIONS);
        va = (uint32_t)place[t].va + place[t].at + offset - recorded[colour][t].offset;
        switch (addresses[i].kind) {
        case USE: /* bank 3:0, code page 7:4, 16-byte units in the page 18:8 */
            *w = (*w & 0xfff80000) | (va >> 4 & 0x7ff) << 8 | (va >> 15 & 15) << 4 | place[t].bank;
            break;
        case WHOLE:
            *w = va;
            break;
        case RECORD:
            *w = (*w & 0xff000000) | (va >> 4 & 0x00ffffff);
            break;
        default:
            *w = (*w & 0xf0000000) | (va >> 4 & 0x0fffffff);
        }
    }
}
static void test_links(void)
{
    struct sgx535_scene_place place[SCENE_SECTIONS];
    struct sgx535_scene built, scene;
    for (uint32_t colour = 0; colour < 2; colour++) {
        const scene_request q =
            request(&sizes[SIZE_64], colour ? SGX535_VARYING_SMOOTH : SGX535_WINDOW_MESH_NO_INPUT);
        CHECK(sgx535_scene_build(&q, &built));
        made_up(place);
        /* no section, all of them, then each alone: the others keep their words */
        for (uint32_t n = 0; n < SCENE_SECTIONS + 2u; n++) {
            const uint32_t all = (1u << SCENE_SECTIONS) - 1u;
            const uint32_t selected = n < 2 ? n * all : 1u << (n - 2u);
            scene = built;
            CHECK(sgx535_scene_link(&scene, selected, place));
            want_recorded(colour);
            want_linked(colour, selected, place);
            compare(&scene, "linked");
        }
        /* A program may reach the end of its 32 KiB code page. Code that spans two pages has no
         * link, which matters only to the sections that name it. */
        for (uint32_t t = 0; t < SCENE_SECTIONS; t++) {
            uint32_t users = 0;
            if (recorded[colour][t].buffer != SGX535_SCENE_USE_VERTEX &&
                recorded[colour][t].buffer != SGX535_SCENE_USE_FRAGMENT)
                continue;
            for (uint32_t i = 0; i < COUNT(addresses); i++)
                if (addresses[i].kind == USE && addresses[i].buffer == recorded[colour][t].buffer &&
                    addresses[i].offset[colour] - recorded[colour][t].offset <
                        recorded[colour][t].bytes)
                    users |= 1u << addresses[i].section;
            CHECK(users);
            made_up(place);
            place[t].va = 0x40018000;
            place[t].bytes = 0x8000;
            place[t].at = 0x7f00;
            scene = built;
            CHECK(sgx535_scene_link(&scene, users, place));
            want_recorded(colour);
            want_linked(colour, users, place);
            compare(&scene, "page end");
            place[t].bytes = 0x9000;
            place[t].at = 0x8000;
            CHECK(!sgx535_scene_link(&scene, users, place));
            CHECK(sgx535_scene_link(&scene, ~users, place));
        }
    }
}

static void test_registers(void)
{
    /* The stream, the depth control and bases, the background tag and the pixel event are each
     * job's: 0. */
    static const struct sgx535_scene_register ta[] = {
        {0x204, 0},          {0x218, 0x00400000}, {0x23c, 0xa2}, {0x240, 0x358637bd},
        {0x244, 0x358637bd}, {0x250, 0x88},       {0x238, 0}};
    static const struct sgx535_scene_register raster[] = {
        {0x400, 0x00ffff80}, {0x404, 0},     {0x40c, 0},          {0x410, 0},
        {0x414, 0x000f0000}, {0x418, 1},     {0x41c, 0x1e3ce508}, {0x420, 0x1e3ce508},
        {0x424, 0xf1},       {0x42c, 0},     {0x480, 0},          {0xcb0, 0},
        {0x484, 0},          {0x488, 0},     {0x48c, 0},          {0x490, 0},
        {0x494, 0xff},       {0x4c4, 0},     {0x4bc, 0x300},      {0x4b8, 0x3f800000},
        {0x4c8, 0x88},       {0x4dc, 0},     {0x800, 1},          {0xa5c, 0},
        {0xa60, 4},          {0xa64, 0x4fff}};
    CHECK(COUNT(ta) == SCENE_TA_REGISTERS && COUNT(raster) == SCENE_RASTER_REGISTERS);
    for (uint32_t i = 0; i < COUNT(ta); i++)
        CHECK(sgx535_scene_ta[i].offset == ta[i].offset && sgx535_scene_ta[i].value == ta[i].value);
    for (uint32_t i = 0; i < COUNT(raster); i++) {
        const uint32_t r = raster[i].offset;
        CHECK(sgx535_scene_raster[i].offset == r &&
              sgx535_scene_raster[i].value == raster[i].value);
        CHECK((SCENE_RASTER_DEPTH >> i & 1u) == (r == 0xcb0 || (r >= 0x484 && r <= 0x490)));
    }
    CHECK(ta[SCENE_TA_STREAM].offset == 0x238);
    CHECK(raster[SCENE_RASTER_ZLSCTL].offset == 0x480);
    CHECK(raster[SCENE_RASTER_EVENT].offset == 0xa5c);
}

static void refused(const scene_request *q)
{
    struct sgx535_scene scene, before;
    memset(&scene, 0xa5, sizeof(scene));
    before = scene;
    CHECK(!sgx535_scene_build(q, &scene));
    CHECK(!memcmp(&scene, &before, sizeof(scene)));
}
static void test_refusals(void)
{
    /* One word of an accepted request each. */
#define MESH(field) offsetof(scene_request, field)
#define DRAW(field) MESH(scene.foreground.field)
    static const struct {
        size_t at;
        uint32_t value;
    } words[] = {
        {MESH(version), 3},
        {MESH(format), 0xffffffff},
        {MESH(no_depth), 2},
        {MESH(reserved), 1},
        {MESH(scene.version), 5},
        {MESH(scene.reserved[0]), 1},
        {MESH(scene.reserved[1]), 1},
        {DRAW(version), 14},
        {DRAW(profile), 12},
        {DRAW(core_id), 0x01140000},
        {DRAW(revision), 0},
        {DRAW(order), 1},
        {DRAW(interpolation), 99},
        {DRAW(reserved[0]), 1},
        {DRAW(reserved[1]), 1},
        {DRAW(reserved[2]), 1},
        {DRAW(cull), 3},
    };
    static const uint32_t inputs[] = {SGX535_WINDOW_MESH_NO_INPUT, SGX535_VARYING_SMOOTH};
    static const struct size extents[] = {{.width = 0, .height = 64},
                                          {.width = 64, .height = 0},
                                          {.width = 2049, .height = 64},
                                          {.width = 64, .height = 2049}};
    static const uint32_t not_finite[] = {0x7f800000, 0xff800000, 0x7fc00000};
    uint32_t values[5] = {0};
    scene_request q;
    for (uint32_t n = 0; n < COUNT(inputs); n++) {
        for (uint32_t i = 0; i < COUNT(words); i++) {
            q = request(&sizes[SIZE_64], inputs[n]);
            memcpy((uint8_t *)&q + words[i].at, &words[i].value, 4);
            refused(&q);
        }
        for (uint32_t i = 0; i < COUNT(extents); i++) {
            q = request(&extents[i], inputs[n]);
            refused(&q);
        }
    }
    q = request(&sizes[SIZE_64], SGX535_WINDOW_MESH_NO_INPUT);
    q.scene.foreground.uniforms = values;
    for (uint32_t count = 0; count < 6; count++) {
        q.scene.foreground.uniform_word_count = count;
        if (count != 4)
            refused(&q);
    }
    q.scene.foreground.uniform_word_count = 4;
    for (uint32_t i = 0; i < 4u * COUNT(not_finite); i++) {
        values[i % 4u] = not_finite[i / 4u];
        refused(&q);
        values[i % 4u] = 0;
    }
    q.scene.foreground.uniforms = NULL;
    refused(&q);
    q = request(&sizes[SIZE_64], SGX535_VARYING_SMOOTH);
    q.scene.foreground.uniforms = values;
    refused(&q);
    q.scene.foreground.uniform_word_count = 4;
    refused(&q);
    q.scene.foreground.uniforms = NULL;
    refused(&q);
}

/* The encoder refuses its REFUSE-th instruction (0: none) since APPENDS was last cleared:
 * tools/build-userspace.py wraps sgx535_use_append for this test. */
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
/* An encoder that refuses any one instruction of a scene refuses the scene: none goes on with a
 * shortened program. */
static void test_encoder_refusals(void)
{
    for (unsigned colour = 0; colour < 2; colour++) {
        const scene_request q =
            request(&sizes[SIZE_64], colour ? SGX535_VARYING_SMOOTH : SGX535_WINDOW_MESH_NO_INPUT);
        struct sgx535_scene s;
        appends = 0;
        CHECK(sgx535_scene_build(&q, &s));
        const unsigned total = appends;
        CHECK(total >= 2); /* the solid program's two packs at least */
        for (refuse = 1; refuse <= total; refuse++) {
            appends = 0;
            CHECK(!sgx535_scene_build(&q, &s));
        }
        refuse = 0;
        CHECK(sgx535_scene_build(&q, &s));
    }
}

int main(void)
{
    test_words();
    test_variants();
    test_zlsctl();
    test_links();
    test_registers();
    test_refusals();
    test_encoder_refusals();
    printf("raster-scene: %u checks\n", checks);
    return 0;
}
