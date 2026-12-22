// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_background_object.h"
#include "sgx535_background_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)
static uint32_t get(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put(uint8_t *p, uint32_t w)
{
    p[0] = (uint8_t)w;
    p[1] = (uint8_t)(w >> 8);
    p[2] = (uint8_t)(w >> 16);
    p[3] = (uint8_t)(w >> 24);
}
static struct sgx535_background_request request(unsigned side, uint32_t color)
{
    struct sgx535_background_request r = {SGX535_BACKGROUND_VERSION,
                                          SGX535_ENGINE121_CORE_ID,
                                          SGX535_ENGINE121_REVISION,
                                          side,
                                          side,
                                          color,
                                          {0, 0}};
    return r;
}
static struct sgx535_background_binding binding(void)
{
    struct sgx535_background_binding b = {0};
    unsigned i;
    b.epoch = UINT64_C(0x100000003);
    b.parameter_storage_id = UINT64_C(0x200000004);
    b.fragment_bank_index = 4;
    b.pds_exec_base = 0x20000000;
    b.bif_3d_req_base = 0x30000000;
    b.parameter_va = 0x30000000;
    b.parameter_bytes = 0x02000000;
    for (i = 0; i < 3; i++) {
        b.resources[i].storage_id = UINT64_C(0x300000005) + i;
        b.resources[i].allocation_bytes = 4096;
        b.resources[i].role = i + 1;
        b.resources[i].access = SGX535_TASK_ACCESS_READ;
    }
    b.resources[0].gpu_va_bytes = 0x40001000;
    b.resources[1].gpu_va_bytes = 0x20000000;
    b.resources[2].gpu_va_bytes = 0x32000000;
    return b;
}
/* Literal selected DRI17-word record; PDS addresses are unbound here. No
 * expected byte is obtained by calling the candidate encoder/linker. */
static void literal_image(const struct sgx535_background_request *r, uint32_t low, uint32_t high,
                          uint8_t bytes[SGX535_BACKGROUND_BYTES])
{
    static const uint32_t object[17] = {
        0, 0x00030000, 0x0c000000, 0,          0,          0,          0,          0,         0,
        2, 0,          0x40004000, 0x3f800000, 0x41004000, 0x3f800000, 0x40004100, 0x3f800000};
    unsigned i;
    memset(bytes, 0, SGX535_BACKGROUND_BYTES);
    put(bytes, low);
    put(bytes + 4, high);
    put(bytes + 64, 0x20);
    put(bytes + 80, 0x07000345);
    put(bytes + 84, 0xaf000000);
    put(bytes + 96, 0xaf000000);
    for (i = 0; i < 17; i++)
        put(bytes + 112 + i * 4, object[i]);
    if (r->width == 64) {
        put(bytes + 164, 0x44004000);
        put(bytes + 172, 0x40004400);
    }
}
static void image_metadata(const struct sgx535_background_image *x)
{
    static const struct sgx535_background_section sections[4] = {{1, 0, 8, 1, 64, 32},
                                                                 {2, 32, 56, 2, 768, 32},
                                                                 {3, 96, 4, 2, 832, 32},
                                                                 {4, 112, 68, 3, 0, 16}};
    static const struct sgx535_background_reloc relocs[5] = {
        {1, 1, 0, 1, 64, 8, 32, 0xf, 0},
        {2, 1, 0, 1, 64, 8, 32, 0xf0, 0},
        {2, 1, 0, 1, 64, 8, 32, 0x7ff00, 0},
        {3, 3, 0, 2, 832, 4, 32, 0xffffff, 4},
        {3, 3, 8, 2, 768, 56, 32, 0xffffff, 4}};
    CHECK(x->byte_count == 180 && x->section_count == 4 && x->relocation_count == 5);
    CHECK(!memcmp(x->sections, sections, sizeof(sections)));
    CHECK(!memcmp(x->relocations, relocs, sizeof(relocs)));
}

static struct sgx535_background_request window_request(void)
{
    struct sgx535_background_request r = request(64, 0xff37a9d5);
    r.version = SGX535_BACKGROUND_WINDOW_MESH_VERSION;
    return r;
}

static void window_default_bytes(void)
{
    struct sgx535_background_request r = window_request();
    const struct sgx535_background_placement place = {1536, 768, 0};
    struct sgx535_background_image image, expected, scratch;
    struct sgx535_background_binding b = binding();
    struct sgx535_background_bound bound, layout;
    uint8_t literal[SGX535_BACKGROUND_BYTES];
    literal_image(&r, 0x0017a9d5, 0xfca7f191, literal);
    CHECK(sgx535_background_window_mesh_placed_seed(&r, &place, &image) == SGX535_TASK_OK);
    CHECK(!memcmp(image.bytes, literal, sizeof(literal)));
    CHECK(image.version == SGX535_BACKGROUND_WINDOW_MESH_VERSION && image.core_id == r.core_id &&
          image.revision == r.revision && image.width == 64 && image.height == 64 &&
          image.packed_argb == r.packed_argb);
    /* The default placement moves only the USE section and its three references. */
    expected = image;
    CHECK(expected.sections[0].resource_offset == 1536);
    expected.sections[0].resource_offset = 64;
    for (unsigned i = 0; i < 3; i++) {
        CHECK(expected.relocations[i].resource_offset == 1536);
        expected.relocations[i].resource_offset = 64;
    }
    image_metadata(&expected);
    CHECK(sgx535_background_window_mesh_layout_seed(&r, 1536, &scratch) == SGX535_TASK_OK);
    CHECK(!memcmp(&image, &scratch, sizeof(image)));
    CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &image, &b, &place, &bound) ==
          SGX535_TASK_OK);
    put(literal + 32, 0x00016004);
    put(literal + 112, 0x34);
    put(literal + 120, 0x0c000030);
    CHECK(!memcmp(bound.image.bytes, literal, sizeof(literal)));
    CHECK(sgx535_background_window_mesh_bind_layout_seed(&r, &image, &b, 1536, &layout) ==
          SGX535_TASK_OK);
    CHECK(!memcmp(&bound, &layout, sizeof(bound)));
}

static void window_placed_bytes(void)
{
    static const uint32_t colors[] = {0xff102030, 0xffe01020, 0xff20d030, 0xff3040c0, 0xff90a050};
    struct sgx535_background_request r = window_request();
    struct sgx535_background_binding b = binding();
    const struct sgx535_background_placement p = {1568, 33024, 64}, defaults = {1568, 768, 0};
    struct sgx535_background_image image, reference;
    struct sgx535_background_bound bound, direct;
    b.resources[1].allocation_bytes = 65536;
    for (unsigned c = 0; c < sizeof(colors) / sizeof(colors[0]); c++) {
        r.packed_argb = colors[c];
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &p, &image) == SGX535_TASK_OK);
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &defaults, &reference) ==
              SGX535_TASK_OK);
        CHECK(!memcmp(image.bytes, reference.bytes, sizeof(image.bytes)));
        uint32_t low = get(image.bytes), high = get(image.bytes + 4);
        CHECK((low & 0xffe00000u) == 0 && (high & ~0x0003f1f0u) == 0xfca40001u);
        CHECK((low | ((high >> 4 & 31u) << 21) | ((high >> 12 & 63u) << 26)) == colors[c]);
        CHECK(image.sections[0].resource_offset == 1568 &&
              image.sections[1].resource_offset == 33024 &&
              image.sections[2].resource_offset == 33088 &&
              image.sections[3].resource_offset == 64);
        CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &image, &b, &p, &bound) ==
              SGX535_TASK_OK);
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, &b, &direct) == SGX535_TASK_OK);
        CHECK(!memcmp(&bound, &direct, sizeof(bound)));
        CHECK(get(bound.image.bytes + 32) == 0x00016204u);
        CHECK(get(bound.image.bytes + 112) == 0x814u);
        CHECK(get(bound.image.bytes + 120) == 0x0c000810u);
        CHECK(bound.bgobjtag_word == 0x02200004u && bound.bgobj_word == 0x200 &&
              bound.bgdepth_word == 0x3f800000);
        CHECK(bound.resolved_relocations == 5);
        CHECK(!memcmp(bound.image.bytes, image.bytes, 32));
        CHECK(!memcmp(bound.image.bytes + 124, image.bytes + 124, 56));
    }
    /* Owners are whole pages: each of the three refuses an allocation that is smaller than a page
     * or not a page multiple (both entries, the default placement), and binds whole pages. */
    {
        static const uint32_t refused[] = {0, 2048, 4095, 4097, 65536 + 16};
        static const uint32_t accepted[] = {4096, 8192, 65536};
        struct sgx535_background_binding whole;
        for (unsigned owner = 0; owner < 3; owner++) {
            for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
                whole = binding();
                whole.resources[owner].allocation_bytes = refused[i];
                CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) < 0);
                CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &reference, &whole,
                                                                     &defaults, &bound) < 0);
            }
            for (unsigned i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
                if (owner == 0 && accepted[i] > 28672)
                    continue; /* The code owner's extent is bounded below. */
                whole = binding();
                whole.resources[owner].allocation_bytes = accepted[i];
                CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) ==
                      SGX535_TASK_OK);
                CHECK(sgx535_background_window_mesh_bind_placed_seed(
                          &r, &reference, &whole, &defaults, &bound) == SGX535_TASK_OK);
            }
        }
        /* The code owner's whole allocation is the code extent and stays in one
         * 32-KiB USE code page: from 0x40001000 its last byte 0x7fff is the end. */
        whole = binding();
        whole.resources[0].allocation_bytes = 28672;
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) ==
              SGX535_TASK_OK);
        CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &reference, &whole, &defaults,
                                                             &bound) == SGX535_TASK_OK);
        whole.resources[0].allocation_bytes = 32768;
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) < 0);
        CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &reference, &whole, &defaults,
                                                             &bound) < 0);
        whole.resources[0].allocation_bytes = 65536;
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) < 0);
        whole = binding();
        whole.resources[0].gpu_va_bytes = 0x40000000;
        whole.resources[0].allocation_bytes = 32768; /* A whole page, aligned. */
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &defaults, &whole, &bound) ==
              SGX535_TASK_OK);
    }
}

static void window_placed_limits(void)
{
    struct sgx535_background_request r = window_request();
    struct sgx535_background_binding b = binding();
    struct sgx535_background_placement p = {4064, 65440, 4016};
    struct sgx535_background_image image, saved;
    struct sgx535_background_bound bound;
    b.resources[1].allocation_bytes = 65536;
    CHECK(sgx535_background_window_mesh_placed_seed(&r, &p, &image) == SGX535_TASK_OK);
    CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &image, &b, &p, &bound) ==
          SGX535_TASK_OK);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, &b, &bound) == SGX535_TASK_OK);
    for (unsigned which = 0; which < 3; which++) {
        struct sgx535_background_placement bad = p;
        if (which == 0)
            bad.use_offset += 32;
        else if (which == 1)
            bad.pds_offset += 32;
        else
            bad.object_offset += 16;
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &bad, &image) == SGX535_TASK_OK);
        CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &image, &b, &bad, &bound) < 0);
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &bad, &b, &bound) < 0);
    }
    static const struct sgx535_background_placement bad[] = {
        {1504, 768, 0},         {1537, 768, 0},           {1536, 769, 0},       {1536, 768, 1},
        {1536, 0xffffffe0u, 0}, {1536, 768, 0xfffffff0u}, {0xffffffffu, 768, 0}};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(&image, 0x5a, sizeof(image));
        saved = image;
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &bad[i], &image) < 0);
        CHECK(!memcmp(&image, &saved, sizeof(image)));
        CHECK(sgx535_background_window_mesh_bind_placed(&r, &bad[i], &b, &bound) < 0);
    }
    p = (struct sgx535_background_placement){1536, 32768, 0};
    CHECK(sgx535_background_window_mesh_placed_seed(&r, &p, &image) == SGX535_TASK_OK);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, &b, &bound) == SGX535_TASK_OK);
    CHECK(!bound.image.sections[3].resource_offset &&
          bound.image.sections[1].resource_offset == 32768 &&
          bound.image.sections[0].resource_offset == 1536);
    saved = image;
    image.relocations[4].resource_offset += 32;
    CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &image, &b, &p, &bound) ==
          SGX535_TASK_INVALID);
    b.resources[1].storage_id = b.resources[0].storage_id;
    CHECK(sgx535_background_window_mesh_bind_placed_seed(&r, &saved, &b, &p, &bound) ==
          SGX535_TASK_INVALID);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, &b, &bound) == SGX535_TASK_INVALID);
    CHECK(sgx535_background_window_mesh_bind_placed(NULL, &p, &b, &bound) == SGX535_TASK_INVALID);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, NULL, &b, &bound) == SGX535_TASK_INVALID);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, NULL, &bound) == SGX535_TASK_INVALID);
    CHECK(sgx535_background_window_mesh_bind_placed(&r, &p, &b, NULL) == SGX535_TASK_INVALID);
}
/* The render maximum is 2048 per axis (the sampled background's vertex coordinates are the extent
 * plus 1024, shifted left 4 in 16-bit halves: 0xC00 << 4 at 2048, inside the 16 bits). 2049 is
 * refused, the image untouched, by the window-mesh policy and by the stride-load pitch. */
static void extent_limit(void)
{
    static const struct {
        uint32_t w, h, x_word, y_word;
    } fit[] = {{2047, 2047, 0xbff04000u, 0x4000bff0u},
               {2048, 2048, 0xc0004000u, 0x4000c000u},
               {2048, 16, 0xc0004000u, 0x40004100u},
               {16, 2048, 0x41004000u, 0x4000c000u}};
    const struct sgx535_background_placement p = {1536, 768, 0};
    struct sgx535_background_image image, saved;
    for (unsigned i = 0; i < sizeof(fit) / sizeof(fit[0]); i++) {
        struct sgx535_background_request r = window_request();
        r.width = fit[i].w;
        r.height = fit[i].h;
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &p, &image) == SGX535_TASK_OK);
        CHECK(image.width == fit[i].w && image.height == fit[i].h);
        CHECK(get(image.bytes + 112 + 0x34) == fit[i].x_word);
        CHECK(get(image.bytes + 112 + 0x3c) == fit[i].y_word);
        CHECK(sgx535_background_stride_load_pitch(fit[i].w, fit[i].h) ==
              ((fit[i].w + 31u) & ~31u) * 4u);
    }
    for (unsigned i = 0; i < 2; i++) {
        struct sgx535_background_request r = window_request();
        if (i)
            r.height = 2049;
        else
            r.width = 2049;
        memset(&image, 0x5a, sizeof(image));
        saved = image;
        CHECK(sgx535_background_window_mesh_placed_seed(&r, &p, &image) == SGX535_TASK_UNSUPPORTED);
        CHECK(!memcmp(&image, &saved, sizeof(image)));
    }
    CHECK(sgx535_background_stride_load_pitch(2048, 2048) == 8192u);
    CHECK(sgx535_background_stride_load_pitch(2049, 16) == 0 &&
          sgx535_background_stride_load_pitch(16, 2049) == 0 &&
          sgx535_background_stride_load_pitch(0, 16) == 0);
}
/* TEXTURE: the sampled texture's width, U_WORD its right-hand U. */
static void sampled_stride(uint32_t width, uint32_t height, uint32_t texture, uint32_t pitch,
                           uint32_t sampler_word, uint32_t u_word, uint32_t x_word, uint32_t y_word,
                           uint32_t span)
{
    const uint32_t pds[] = {0x00118004, 0x08000000, 0x001e0000, sampler_word, 0,          0,
                            0,          0,          0x00000020, 0x0c00f800,   0x60004000, 0,
                            0x07000365, 0x070418a2, 0x07042364, 0xaf000000};
    const uint32_t object[] = {0x00000044, 0x22030001, 0x0c000040, 0,      0,         u_word,
                               0,          0,          0x3f800000, 2,      0,         0x40004000,
                               0x3f800000, x_word,     0x3f800000, y_word, 0x3f800000};
    const struct sgx535_background_reloc target_reloc = {
        SGX535_BACKGROUND_OFFSET, 1, 40, SGX535_BACKGROUND_TARGET, 0x4000, span, 4, 0xffffffffu, 0};
    const struct sgx535_background_stride_load_request r = {
        .target = {5,
                   0x60000000,
                   span + 0x4000u,
                   SGX535_BACKGROUND_TARGET,
                   SGX535_TASK_ACCESS_READ | SGX535_TASK_ACCESS_WRITE,
                   {0, 0}},
        .width = width,
        .height = height,
        .pitch_bytes = pitch,
        .target_offset = 0x4000,
        .use_offset = 0x800,
        .pds_offset = 0x400,
        .object_offset = 0x80,
        .texture_width = texture};
    const struct sgx535_background_binding b = binding();
    struct sgx535_background_bound out, saved, work;
    uint8_t expected[SGX535_BACKGROUND_BYTES] = {0};

    /* Independent sampled object words after rebasing each owner. */
    put(expected, 0xa0000000);
    put(expected + 4, 0x28a50001);
    for (unsigned i = 0; i < sizeof(pds) / sizeof(*pds); ++i)
        put(expected + 32 + 4u * i, pds[i]);
    put(expected + 96, 0xaf000000);
    for (unsigned i = 0; i < sizeof(object) / sizeof(*object); ++i)
        put(expected + 112 + 4u * i, object[i]);
    CHECK(sgx535_background_stride_load_pitch(texture, height) == pitch);
    CHECK(sgx535_background_stride_load_bind(&r, &b, &out, &work) == SGX535_TASK_OK);
    CHECK(!memcmp(out.image.bytes, expected, sizeof(expected)));
    CHECK(out.image.version == SGX535_BACKGROUND_STRIDE_LOAD_VERSION);
    CHECK(out.image.byte_count == 180 && out.image.section_count == 4 &&
          out.image.relocation_count == 6 && out.resolved_relocations == 6);
    CHECK(out.image.sections[0].resource_offset == 0x800 &&
          out.image.sections[1].resource_offset == 0x400 &&
          out.image.sections[1].byte_count == 64 &&
          out.image.sections[2].resource_offset == 0x440 &&
          out.image.sections[3].resource_offset == 0x80);
    CHECK(!memcmp(&out.image.relocations[5], &target_reloc, sizeof(target_reloc)));
    CHECK(out.bgobjtag_word == 0x02200008 && out.bgobj_word == 0x300 &&
          out.bgdepth_word == 0x3f800000);
    saved = out;
    for (unsigned i = 0; i < 11; ++i) {
        struct sgx535_background_stride_load_request bad = r;
        switch (i) {
        case 0:
            bad.width = 0;
            break;
        case 1:
            bad.height = 2049;
            break;
        case 2:
            bad.pitch_bytes = pitch - 128u;
            break;
        case 3:
            bad.target.allocation_bytes--;
            break;
        case 4:
            bad.target.gpu_va_bytes++;
            break;
        case 5:
            bad.target.access = SGX535_TASK_ACCESS_READ;
            break;
        case 6:
            bad.target.storage_id = b.resources[1].storage_id;
            break;
        case 7:
            bad.pds_offset = 0xffffffe0;
            break;
        case 8:
            bad.object_offset = 0xfe0;
            break;
        case 9:
            bad.width = 2049;
            break;
        case 10:
            bad.texture_width = width - 1u;
            break;
        }
        CHECK(sgx535_background_stride_load_bind(&bad, &b, &out, &work) ==
              (i < 3 || i >= 9 ? SGX535_TASK_UNSUPPORTED : SGX535_TASK_INVALID));
        CHECK(!memcmp(&out, &saved, sizeof(out)));
    }
}

/* The sampled object for a caller's texture: the stride-load bytes with its DOUTT words at
 * primary data 2, 3 and 10 and one U/V pair a vertex (top-left, top-right, bottom-left), nothing
 * relocated to the texture. A y-flipped copy and a twiddled level's 2:1 reduction. */
static void sampled_texture(void)
{
    const struct sgx535_background_binding b = binding();
    struct sgx535_background_bound out, saved, work;
    const struct {
        uint32_t w, h, words[3];
        float uv[4];
        uint32_t x_word, y_word;
    } cases[] = {/* 512 x 512 of a 1280 x 800 stride window, rows 288..799 upside down */
                 {512,
                  512,
                  {0x001e0000, 0x6c4ff31fu, 0x41000000u},
                  {0.0f, 0.4f, 1.0f, 0.36f},
                  0x60004000u,
                  0x40006000u},
                 /* a 256 x 256 level from the 512 x 512 twiddled level above it, LINEAR */
                 {256,
                  256,
                  {0x03e01400u, 0x0c090009u, 0x41100000u},
                  {0.0f, 1.0f, 0.0f, 1.0f},
                  0x50004000u,
                  0x40005000u},
                 /* the 1 x 1 last level */
                 {1,
                  1,
                  {0x03e01400u, 0x0c010001u, 0x4114fff0u},
                  {0.0f, 1.0f, 0.0f, 1.0f},
                  0x40104000u,
                  0x40004010u}};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint32_t uv[4];
        memcpy(uv, cases[c].uv, sizeof(uv));
        const uint32_t pds[] = {
            0x00118004, 0x08000000, cases[c].words[0], cases[c].words[1], 0, 0,          0,
            0,          0x00000020, 0x0c00f800,        cases[c].words[2], 0, 0x07000365, 0x070418a2,
            0x07042364, 0xaf000000};
        const uint32_t object[] = {
            0x00000044, 0x22030001,      0x0c000040, uv[0], uv[2],      uv[1],      uv[2],
            uv[0],      uv[3],           2,          0,     0x40004000, 0x3f800000, cases[c].x_word,
            0x3f800000, cases[c].y_word, 0x3f800000};
        const struct sgx535_background_sample_request r = {
            .width = cases[c].w,
            .height = cases[c].h,
            .words = {cases[c].words[0], cases[c].words[1], cases[c].words[2]},
            .uv = {cases[c].uv[0], cases[c].uv[1], cases[c].uv[2], cases[c].uv[3]},
            .use_offset = 0x800,
            .pds_offset = 0x400,
            .object_offset = 0x80};
        uint8_t expected[SGX535_BACKGROUND_BYTES] = {0};
        put(expected, 0xa0000000);
        put(expected + 4, 0x28a50001);
        for (unsigned i = 0; i < sizeof(pds) / sizeof(*pds); ++i)
            put(expected + 32 + 4u * i, pds[i]);
        put(expected + 96, 0xaf000000);
        for (unsigned i = 0; i < sizeof(object) / sizeof(*object); ++i)
            put(expected + 112 + 4u * i, object[i]);
        CHECK(sgx535_background_sample_bind(&r, &b, &out, &work) == SGX535_TASK_OK);
        CHECK(!memcmp(out.image.bytes, expected, sizeof(expected)));
        CHECK(out.image.version == SGX535_BACKGROUND_SAMPLE_VERSION &&
              out.image.relocation_count == 5 && out.resolved_relocations == 5);
        CHECK(out.bgobjtag_word == 0x02200008 && out.bgobj_word == 0x300 &&
              out.bgdepth_word == 0x3f800000);
        saved = out;
        for (unsigned i = 0; i < 4; ++i) {
            struct sgx535_background_sample_request bad = r;
            if (i == 0)
                bad.width = 0;
            else if (i == 1)
                bad.height = 2049;
            else if (i == 2)
                bad.words[2] |= 2u;
            else
                bad.pds_offset = 0xffffffe0;
            CHECK(sgx535_background_sample_bind(&bad, &b, &out, &work) ==
                  (i < 3 ? SGX535_TASK_UNSUPPORTED : SGX535_TASK_INVALID));
            CHECK(!memcmp(&out, &saved, sizeof(out)));
        }
    }
}

int main(void)
{
    window_default_bytes();
    window_placed_bytes();
    window_placed_limits();
    extent_limit();
    /* A texture of the render's own width: U exactly 1.0f. Independent literals from a recorded
     * clear and glxgears, respectively. */
    const uint32_t one = 0x3f800000u;
    sampled_stride(256, 256, 256, 1024, 0x6c0ff0ffu, one, 0x50004000u, 0x40005000u, 0x40000u);
    sampled_stride(300, 300, 300, 1280, 0x6c12b12bu, one, 0x52c04000u, 0x400052c0u, 0x5dc00u);
    sampled_stride(512, 512, 512, 2048, 0x6c1ff1ffu, one, 0x60004000u, 0x40006000u, 0x100000u);
    sampled_stride(384, 224, 384, 1536, 0x6c17f0dfu, one, 0x58004000u, 0x40004e00u, 344064u);
    /* The largest render, 2048 x 2048: pitch 8192 B, 12-bit end fields 0x7ff. */
    sampled_stride(2048, 2048, 2048, 8192, 0x6c7ff7ffu, one, 0xc0004000u, 0x4000c000u, 0x1000000u);
    /* Region renders sampling the window's texture (docs/internals/mesa/frames.md#region-frames): Quake's
     * 512 x 512 warp in 1280 x 800, 432 x 432 and 256 x 256 in 640 x 480. */
    sampled_stride(512, 512, 1280, 5120, 0x6c4ff1ffu, 0x3ecccccdu, 0x60004000u, 0x40006000u,
                   5120u * 512u);
    sampled_stride(432, 432, 640, 2560, 0x6c27f1afu, 0x3f2ccccdu, 0x5b004000u, 0x40005b00u,
                   2560u * 432u);
    sampled_stride(256, 256, 640, 2560, 0x6c27f0ffu, 0x3ecccccdu, 0x50004000u, 0x40005000u,
                   2560u * 256u);
    sampled_texture();
    printf("background object/program + actual packet8 scene: %u checks PASS (CPU only)\n", checks);
    return 0;
}
