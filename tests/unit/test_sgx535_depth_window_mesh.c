// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_mesh.h"
#define main window_mesh_main
#include "test_sgx535_window_mesh.c"
#undef main

/* The ordered objects' owners are the only allocations: count them, refuse the
 * next one (fail_alloc) or change a word the call has copied just before the
 * SERIAL-th one (late_word, late_alloc_serial). */
static int fail_alloc;
static unsigned alloc_calls, late_alloc_serial;
static uint32_t *late_word;
void *__real_calloc(size_t, size_t);
void *__wrap_calloc(size_t n, size_t bytes);
void *__wrap_calloc(size_t n, size_t bytes)
{
    if (late_word && alloc_calls + 1u == late_alloc_serial) {
        *late_word ^= 1u;
        late_word = NULL;
    }
    alloc_calls++;
    return fail_alloc ? NULL : __real_calloc(n, bytes);
}

static void literal_sections(const struct sgx535_depth_window_mesh_request *r,
                             struct sgx535_window_mesh_section s[20])
{
    uint32_t vb = r->scene.foreground.vertex_count * 32u + 64u;
    for (unsigned i = 0; i < 16; i++) {
        const struct sgx535_task_packet_section *a = &mask_sections[i];
        s[i] = (struct sgx535_window_mesh_section){a->kind,
                                                   a->role == 0   ? 1u
                                                   : a->role == 1 ? 2u
                                                   : a->role == 2 ? 3u
                                                                  : 0u,
                                                   a->resource_byte_offset,
                                                   a->byte_count,
                                                   a->role,
                                                   a->resource_byte_offset,
                                                   a->alignment};
    }
    s[0].byte_count = vb;
    s[1].byte_offset = s[1].resource_byte_offset = vb;
    s[1].byte_count = (12u + r->scene.foreground.index_count * 2u + 3u) & ~3u;
    s[15] = (struct sgx535_window_mesh_section){13, 1, 1088, 96, 0, 1088, 16};
    s[16] = (struct sgx535_window_mesh_section){4, 4, 0, 8, 2, 1568, 32};
    s[17] = (struct sgx535_window_mesh_section){8, 1, 896, 56, 0, 896, 32};
    s[18] = (struct sgx535_window_mesh_section){9, 1, 960, 60, 0, 960, 32};
    s[19] = (struct sgx535_window_mesh_section){11, 1, 1024, 44, 0, 1024, 16};
}
static void literal_relocs(const struct sgx535_depth_window_mesh_request *r,
                           struct sgx535_task_packet_reloc a[52])
{
    uint32_t v = r->scene.foreground.vertex_count * 32u, vb = v + 64u;
    uint32_t stride = (r->scene.foreground.width * 4u + 127u) & ~127u;
    memcpy(a, mask_relocs, sizeof(mask_relocs));
    a[0].span_bytes = v;
    a[4].resource_byte_offset = v;
    a[32].span_bytes = stride * r->scene.foreground.height;
    a[34].resource_byte_offset = vb;
    a[37].resource_byte_offset = vb + 12u;
    a[37].span_bytes = r->scene.foreground.index_count * 2u;
    for (unsigned i = 36; i < 40; i++)
        a[i].section_byte_offset += 28;
#define A(s, o, k, t, n, l, m, x) {1, s, o, k, t, n, l, m, x, 0}
#define U(s, o, k, t, n)                                                                           \
    {2, s, o, k, t, n, 16, 15, 0, 0}, {3, s, o, k, t, n, 16, 240, 15, 4},                          \
        {3, s, o, k, t, n, 16, 0x7ff00, 4, 8}
    const struct sgx535_task_packet_reloc extra[12] = {U(17, 0, 2, 1568, 8),
                                                       A(18, 0, 0, 1024, 44, 16, 0xffffffffu, 0),
                                                       U(18, 8, 1, 32, 16),
                                                       A(19, 12, 0, 192, 4, 32, 0xffffff, 4),
                                                       A(19, 20, 0, 896, 56, 32, 0xffffff, 4),
                                                       A(15, 28, 0, 960, 60, 32, 0xfffffff, 4),
                                                       A(15, 40, 3, vb, 12, 2, 0xffffffffu, 0),
                                                       A(15, 48, 0, 64, 64, 32, 0xfffffff, 4)};
#undef U
#undef A
    memcpy(a + 40, extra, sizeof(extra));
}
static void literal_pds(const struct sgx535_depth_window_mesh_request *r,
                        struct sgx535_window_mesh_task *base, uint8_t pds[1184],
                        const struct sgx535_depth_window_mesh_binding *b)
{
    struct sgx535_window_mesh_section sections[20];
    struct sgx535_task_packet_reloc relocs[52];
    literal_images(base, &r->scene.foreground, NULL);
    memset(pds, 0, 1184);
    for (unsigned i = 0; i < 15; i++)
        if (mask_sections[i].role == 0)
            memcpy(pds + mask_sections[i].resource_byte_offset,
                   base->pds + mask_sections[i].resource_byte_offset, mask_sections[i].byte_count);
    put(pds + 580, 0x00400000);
    const uint32_t fp[14] = {0, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0x07000345, 0xaf000000};
    const uint32_t state[15] = {0, 0x8140000a, 0x00200000, 0, 0,          0,          0,         0,
                                0, 0,          0,          0, 0x07030223, 0x07042345, 0xaf000000};
    const uint32_t mte[11] = {0x54c5, 0x01e00100, 0x0e000000, 0,       0x30000, 0x0c000000,
                              0,      0,          0x04001000, 0x10000, 0};
    const uint32_t stream[24] = {0x40000000,
                                 0x0c02a203,
                                 0x81400006,
                                 0,
                                 0,
                                 0,
                                 0x02000103,
                                 0x40000000,
                                 0x0c02a203,
                                 0x81400006,
                                 0,
                                 0,
                                 0,
                                 0x02000103,
                                 0x40000000,
                                 0x0c02a203,
                                 0x81400000u | r->scene.foreground.index_count,
                                 0,
                                 0,
                                 0,
                                 0x04000203,
                                 0x60000000,
                                 0x0c02a201,
                                 0xc0000000};
    for (unsigned i = 0; i < 14; i++)
        put(pds + 896 + i * 4u, fp[i]);
    for (unsigned i = 0; i < 15; i++)
        put(pds + 960 + i * 4u, state[i]);
    for (unsigned i = 0; i < 11; i++)
        put(pds + 1024 + i * 4u, mte[i]);
    for (unsigned i = 0; i < 24; i++)
        put(pds + 1088 + i * 4u, stream[i]);
    literal_sections(r, sections);
    literal_relocs(r, relocs);
    if (b)
        for (unsigned i = 0; i < 52; i++) {
            const struct sgx535_task_packet_reloc *a = &relocs[i];
            uint64_t address = b->scene.roles[a->role].gpu_va_bytes + a->resource_byte_offset;
            uint32_t value;
            if (a->kind == 1)
                value = (uint32_t)((address >> a->right_shift) << a->left_shift);
            else {
                uint32_t units = (uint32_t)(address & 0x7ffffu) / 16u;
                value = b->scene.bank_index[a->role - 1u] | (units / 2048u) * 16u |
                        (units % 2048u) * 256u;
            }
            CHECK(sections[a->section].source == 1);
            uint8_t *dst = pds + sections[a->section].byte_offset + a->section_byte_offset;
            put(dst, (get(dst) & ~a->mask) | (value & a->mask));
        }
}
static int depth_pds_equal(const uint8_t actual[1184], const uint8_t expected[1184],
                           const uint8_t *fragment_use)
{
    const uint32_t offset = 416;
    return sgx535_pixel_event_reference_check(actual + offset, 148, fragment_use + 160, 32, 1,
                                              get(expected + offset + 8), get(expected + offset),
                                              get(expected + offset + 16) | 0x00200000u) &&
           !memcmp(actual, expected, offset) &&
           !memcmp(actual + offset + 148, expected + offset + 148, 1184u - offset - 148u);
}
static void complete_oracle(const struct sgx535_depth_window_mesh_single_sample_request *s,
                            const struct sgx535_depth_window_mesh_task *p, const uint8_t *geometry,
                            struct sgx535_window_mesh_task *literal, uint8_t *expected)
{
    const struct sgx535_depth_window_mesh_request *r = &s->mesh;
    uint8_t pds[1184];
    struct sgx535_window_mesh_section sections[20];
    struct sgx535_task_packet_reloc relocs[52];
    uint32_t width = r->scene.foreground.width, height = r->scene.foreground.height;
    uint32_t pitch = (width + 31u) & ~31u, ah = (height + 31u) & ~31u, cpp = 4u;
    uint32_t bytes = p->seed.foreground.geometry.bytes;
    literal_geometry(&r->scene.foreground, expected, bytes);
    CHECK(!memcmp(expected, geometry, bytes));
    /* Version 4: the product's depth policy names the single-sample window request. */
    CHECK(p->version == 4 && p->section_count == 20 && p->relocation_count == 52 &&
          p->ta_stream_section == 15 && p->event_pds_section == 11);
    CHECK(p->depth.width == width && p->depth.height == height && p->depth.pitch_pixels == pitch);
    CHECK(p->depth.allocation_height == ah && p->depth.stride_bytes == pitch * cpp &&
          p->depth.allocation_bytes == (uint64_t)pitch * ah * cpp);
    CHECK(p->depth.zls_control == (((pitch / 16u - 1u) << 8) | 0x50000u | 0x4000d0u));
    CHECK(p->depth.isp_set_bits == 0x400000);
    CHECK(p->seed.foreground.missing_mesh_contracts == 31);
    literal_sections(r, sections);
    CHECK(!memcmp(sections, p->sections, sizeof(sections)));
    literal_relocs(r, relocs);
    CHECK(!memcmp(relocs, p->relocations, sizeof(relocs)));
    literal_pds(r, literal, pds, NULL);
    CHECK(depth_pds_equal(p->pds, pds, p->seed.foreground.fragment_use));
    CHECK(mesh_program_equal(p->seed.foreground.pds, p->seed.foreground.fragment_use, literal));
    CHECK(!memcmp(literal->vertex_use, p->seed.foreground.vertex_use, sizeof(literal->vertex_use)));
    CHECK(get(p->clear_use) == 0xff00 && get(p->clear_use + 4) == 0xfca7f181);
    /* Mask, clear, ordinary and termination select their own complete state
     * records. Ordinary CPRES0 consumes its requested state after clear. */
    CHECK(get(p->pds + 576) == 0x54c1 && get(p->pds + 580) == 0x400000);
    CHECK(get(p->pds + 624) == 0x54c5 && get(p->pds + 632) == 0x02000000);
    CHECK(get(p->pds + 1024) == 0x54c5 && get(p->pds + 1032) == 0x0e000000);
    CHECK(get(p->pds + 1096) == 0x81400006 && get(p->pds + 1124) == 0x81400006);
    CHECK(get(p->pds + 1152) == (0x81400000u | r->scene.foreground.index_count) &&
          get(p->pds + 1180) == 0xc0000000);
}
/* The bound PDS resource: the bound owner's PDS sections, each at its resource offset. The TA
 * stream follows the last group (PDS 1184), outside the 1184 bytes. */
static void bound_pds(const struct sgx535_depth_window_mesh_ordered_view *v,
                      const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                      uint8_t image[1184])
{
    memset(image, 0, 1184);
    for (unsigned i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *section = &v->sections[i];
        if (section->role == SGX535_TASK_PDS &&
            section->resource_byte_offset + section->byte_count <= 1184u)
            memcpy(image + section->resource_byte_offset, bv->bytes + section->byte_offset,
                   section->byte_count);
    }
}
/* The bound PDS and USE images against the literal ones relocated at B, from the reference lists and
 * literal_pds (never from the view's relocation records): the whole PDS but the TA stream, whose 96
 * bytes moved from PDS 1088 to 1184 and are compared there, and the window's USE sections. */
static void depth_images_oracle(const struct sgx535_depth_window_mesh_single_sample_request *s,
                                const struct sgx535_depth_window_mesh_task *p,
                                const struct sgx535_depth_window_mesh_ordered_view *v,
                                const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                                const struct sgx535_depth_window_mesh_binding *b,
                                struct sgx535_window_mesh_task *literal)
{
    const struct sgx535_window_mesh_section *stream = &v->sections[v->ta_stream_section];
    uint8_t pds[1184], image[1184];
    literal_pds(&s->mesh, literal, pds, b);
    bound_pds(v, bv, image);
    CHECK(stream->role == SGX535_TASK_PDS && stream->resource_byte_offset == 1184 &&
          stream->byte_count == 96 && !memcmp(bv->bytes + stream->byte_offset, pds + 1088, 96));
    memcpy(image + 1088, pds + 1088, 96);
    CHECK(depth_pds_equal(image, pds, p->seed.foreground.fragment_use));
    bound_images_oracle(v, bv, &s->mesh.scene.foreground, &b->scene);
}
/* The depth half of a bind, on the ordered route (one group, W = 1 deindexed): the bound bytes
 * are the source bytes with the literal relocations applied, the PDS resource equals the literal
 * relocated one but for the TA stream (at 1184, so a TA VA of 0x200004a0), 52 relocations, the
 * reset prerequisites, the depth bases, and the launch actions: TA VA, ZLS control, the
 * background words, the base words and the single-sample tuple word 0x800 = 1. */
static void depth_bound_oracle(const struct sgx535_depth_window_mesh_single_sample_request *s,
                               const struct sgx535_depth_window_mesh_task *p,
                               const struct sgx535_depth_window_mesh_ordered_view *v,
                               const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                               const struct sgx535_depth_window_mesh_binding *b,
                               struct sgx535_window_mesh_task *literal)
{
    const struct sgx535_depth_window_mesh_request *r = &s->mesh;
    uint32_t width = r->scene.foreground.width, height = r->scene.foreground.height;
    uint8_t bg[192];
    unsigned zls = 0, bases = 0, ta = 0, background = 0, background_depth = 0, tuple = 0;
    bound_oracle(v, bv, b);
    depth_images_oracle(s, p, v, bv, b, literal);
    CHECK(bv->resolved_relocations == 52);
    CHECK(bv->ta_stream_va_bytes == 0x200004a0 && bv->event_pds_va_bytes == 0x200001a0);
    CHECK(bv->reset_actions == 2 && bv->required_isp_reset[0].offset == 0x80 &&
          bv->required_isp_reset[0].value == 0x20);
    CHECK(bv->required_isp_reset[1].offset == 0x80 && !bv->required_isp_reset[1].value);
    CHECK(bv->depth_base_words[0] == 0x50000000);
    for (unsigned i = 1; i < 5; i++)
        CHECK(!bv->depth_base_words[i]);
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < bv->stages[i].count; j++) {
            const struct sgx535_engine121_action *a = &bv->stages[i].actions[j];
            CHECK(a->offset != 0x80);
            if (i == 1 && a->offset == 0x238) {
                CHECK(a->value == 0x200004a0);
                ta++;
            }
            if (i != 2)
                continue;
            if (a->offset == 0x800) {
                CHECK(a->value == 1);
                tuple++;
            }
            if (a->offset == 0x480) {
                CHECK(a->value == p->depth.zls_control);
                zls++;
            }
            /* EMGD's background: stencil byte zero, the draw mask set and
             * the background tag (0x300). Check the final
             * stores, not only the bound background descriptor (0x200). */
            if (a->offset == 0x4bc) {
                CHECK(a->kind == SGX535_ENGINE121_WRITE && a->value == 0x300 && !a->mask);
                background++;
            }
            if (a->offset == 0x4b8) {
                CHECK(a->kind == SGX535_ENGINE121_WRITE && a->value == 0x3f800000 && !a->mask);
                background_depth++;
            }
            for (unsigned k = 0; k < 5; k++)
                if (a->offset == p->depth.address_pairs[k].register_offset) {
                    CHECK(a->value == bv->depth_base_words[k]);
                    bases++;
                }
        }
    CHECK(zls == 1 && bases == 5 && ta == 1 && background == 1 && background_depth == 1 &&
          tuple == 1);
    mask_background_literal(bg, r->scene.packed_background_argb, 1);
    put(bg + 164, ((width + 0x400u) << 20) | 0x4000u);
    put(bg + 172, 0x40000000u | ((height + 0x400u) << 4));
    CHECK(!memcmp(bg, bv->background.image.bytes, sizeof(bg)));
}

#ifndef POULSBACK_DEPTH_WINDOW_MESH_MAIN
#define POULSBACK_DEPTH_WINDOW_MESH_MAIN main
#endif
int POULSBACK_DEPTH_WINDOW_MESH_MAIN(void)
{
    const unsigned capacity = 160000, scratch_capacity = 320000;
    CHECK(window_mesh_main() == 0);
    const unsigned window_checks = checks;
    checks = 0;
    struct sgx535_window_mesh_vertex *v = calloc(4096, sizeof(*v));
    uint32_t *ix = calloc(12288, sizeof(*ix));
    struct sgx535_depth_window_mesh_workspace *w = calloc(1, sizeof(*w));
    struct sgx535_depth_window_mesh_task *p = calloc(1, sizeof(*p)), *old = calloc(1, sizeof(*p));
    struct sgx535_window_mesh_task *literal = calloc(1, sizeof(*literal));
    uint8_t *geometry = calloc(1, capacity), *scratch = calloc(1, scratch_capacity),
            *expected = calloc(1, capacity), *old_geometry = calloc(1, capacity);
    CHECK(v && ix && w && p && old && literal && geometry && scratch && expected && old_geometry);
    struct sgx535_window_mesh_request m;
    struct sgx535_depth_window_mesh_single_sample_request s, bad;
    struct sgx535_depth_window_mesh_binding bind, bb;
    /* mode 1: the shape as a deindexed draw; 2: and with W = 1, which the ordered route binds. */
    static const struct {
        unsigned v, i, w, h, mode;
    } cases[] = {{3, 3, 16, 16, 0},       {6, 6, 16, 16, 0},           {4096, 12288, 16, 16, 0},
                 {4095, 4095, 64, 64, 1}, {4096, 12288, 1280, 800, 0}, {3, 3, 2047, 2047, 0},
                 {3, 3, 16, 16, 2},       {6, 6, 16, 16, 2},           {4095, 4095, 64, 64, 2},
                 {3, 3, 2047, 2047, 2}};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        m = request(v, ix, cases[c].v, cases[c].i, cases[c].w, cases[c].h);
        if (cases[c].mode)
            m.order = SGX535_WINDOW_MESH_DEINDEXED;
        if (cases[c].mode == 2)
            for (unsigned i = 0; i < m.vertex_count; i++)
                v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
        if (c == 2 || c == 4)
            for (unsigned i = 0; i < m.index_count; i++)
                ix[i] = (i & 1u) ? 4095u : ((12287u - i) % 4096u);
        memset(geometry, 0xa5, capacity);
        CHECK(build_window(&m, &s, p, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        uint32_t bytes = p->seed.foreground.geometry.bytes;
        for (unsigned i = bytes; i < capacity; i++)
            CHECK(geometry[i] == 0xa5);
        complete_oracle(&s, p, geometry, literal, expected);
        if (cases[c].mode == 2) {
            struct sgx535_depth_window_mesh_ordered *o = create_one(&s);
            struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
            depth_binding(p, &bind);
            CHECK(!bind_one(&s, o, &bind, &bound) && bound);
            depth_bound_oracle(&s, p, sgx535_depth_window_mesh_ordered_view(o),
                               sgx535_depth_window_mesh_ordered_bound_view(bound), &bind, literal);
            sgx535_depth_window_mesh_ordered_bound_destroy(bound);
            /* The same draw bound at other PDS and USE locations: both address subfields and two
             * other banks change the relocated words. */
            moved_binding(&bind);
            CHECK(!bind_one(&s, o, &bind, &bound) && bound);
            bound_oracle(sgx535_depth_window_mesh_ordered_view(o),
                         sgx535_depth_window_mesh_ordered_bound_view(bound), &bind);
            depth_images_oracle(&s, p, sgx535_depth_window_mesh_ordered_view(o),
                                sgx535_depth_window_mesh_ordered_bound_view(bound), &bind, literal);
            sgx535_depth_window_mesh_ordered_bound_destroy(bound);
            sgx535_depth_window_mesh_ordered_destroy(o);
        }
    }
    /* The depth owner's bind rules, on the ordered route. */
    m = request(v, ix, 3, 3, 16, 16);
    m.order = SGX535_WINDOW_MESH_DEINDEXED;
    for (unsigned i = 0; i < 3; i++)
        v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
    CHECK(build_window(&m, &s, p, geometry, capacity, w, scratch, scratch_capacity) ==
          SGX535_TASK_OK);
    depth_binding(p, &bind);
    uint32_t bytes = p->seed.foreground.geometry.bytes;
    *old = *p;
    memcpy(old_geometry, geometry, capacity);
    {
        struct sgx535_depth_window_mesh_ordered *o = create_one(&s);
        struct sgx535_depth_window_mesh_ordered_bound *refused;
        for (unsigned i = 0; i < 9; i++) {
            bb = bind;
            bb.depth.storage_id =
                i < 8 ? bb.scene.roles[i].storage_id : bb.background.resources[2].storage_id;
            refused = (void *)(uintptr_t)0x1234;
            CHECK(bind_one(&s, o, &bb, &refused) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
        }
        /* Unaligned, across a 256 MiB window, over USE code, in the parameter
         * window, past 4 GiB. */
        const uint64_t bad_va[] = {0x50000800, 0x60000000 - 4096, 0x40001000, 0x32000000,
                                   0x100000000};
        for (unsigned i = 0; i < sizeof(bad_va) / sizeof(bad_va[0]); i++) {
            bb = bind;
            bb.depth.gpu_va_bytes = bad_va[i];
            bb.depth.allocation_bytes += 4096;
            refused = (void *)(uintptr_t)0x1234;
            CHECK(bind_one(&s, o, &bb, &refused) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
        }
        for (unsigned i = 0; i < 5; i++) {
            bb = bind;
            if (i == 0)
                bb.depth.access = 1;
            if (i == 1)
                bb.depth.allocation_bytes = 2048;
            if (i == 2)
                bb.depth.allocation_bytes = 0; /* Smaller than required; larger is fine. */
            if (i == 3)
                bb.depth.reserved = 1;
            if (i == 4)
                bb.scene.epoch++;
            refused = (void *)(uintptr_t)0x1234;
            CHECK(bind_one(&s, o, &bb, &refused) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
        }
        /* Spans: the request, the binding and the output pointer stay outside the workspace the
         * call writes, whatever else is valid. */
        {
            struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
            uint8_t *work;
            CHECK(!sgx535_depth_window_mesh_ordered_bind_sizes(&s, 1, &sizes));
            work = calloc(1, sizes.workspace_bytes);
            CHECK(work);
            memcpy(work, &s, sizeof(s));
            refused = (void *)(uintptr_t)0x1234;
            CHECK(sgx535_depth_window_mesh_ordered_bind((const void *)work, 1, o, &bind, &refused,
                                                        work, sizes.workspace_bytes) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
            memcpy(work, &bind, sizeof(bind));
            CHECK(sgx535_depth_window_mesh_ordered_bind(&s, 1, o, (const void *)work, &refused,
                                                        work, sizes.workspace_bytes) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
            CHECK(sgx535_depth_window_mesh_ordered_bind(&s, 1, o, &bind, (void *)(work + 64), work,
                                                        sizes.workspace_bytes) == -EINVAL);
            free(work);
        }
        sgx535_depth_window_mesh_ordered_destroy(o);
    }
    /* Only D24S8 is built: D16 and an unknown format are refused, outputs kept. */
    for (unsigned format = 1; format <= 3; format += 2) {
        bad = s;
        bad.mesh.format = format;
        CHECK(single_build(&bad, p, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_UNSUPPORTED);
        CHECK(!memcmp(p, old, sizeof(*p)) && !memcmp(geometry, old_geometry, capacity));
    }
    CHECK(single_build(&s, p, geometry, bytes - 1, w, scratch, scratch_capacity) ==
          SGX535_TASK_INVALID);
    CHECK(single_build(&s, p, geometry, capacity, w, scratch, bytes * 2u - 1u) ==
          SGX535_TASK_INVALID);
    CHECK(!memcmp(p, old, sizeof(*p)) && !memcmp(geometry, old_geometry, capacity));
    free(v);
    free(ix);
    free(w);
    free(p);
    free(old);
    free(literal);
    free(geometry);
    free(scratch);
    free(expected);
    free(old_geometry);
    printf("depth WINDOW mesh: %u checks; window mesh: %u checks; CPU only/HOLD gates unchanged\n",
           checks, window_checks);
    return 0;
}
