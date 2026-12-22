// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_mesh.h"
#include "sgx535_vertex_pds.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "line%d: %s\n", __LINE__, #x);                                         \
            abort();                                                                               \
        }                                                                                          \
    } while (0)
static uint32_t get(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void fragment_layout(void)
{
    struct sgx535_window_mesh_fragment_layout p, old;
    CHECK(SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES == 1536u);
    CHECK(SGX535_NIR_MAX_INSTRUCTIONS == 512u && SGX535_NIR_MAX_WORDS == 1024u);
    for (uint32_t words = 2; words <= 1024; words += 2) {
        CHECK(sgx535_window_mesh_fragment_layout(words, &p) == SGX535_TASK_OK);
        uint32_t bytes = words * 4u, event = ((bytes + 31u) / 32u) * 32u;
        uint32_t background = event + 32u < 1536u ? 1536u : event + 32u;
        CHECK(p.code_bytes == bytes && p.event_offset_bytes == event &&
              p.foreground_extent_bytes == event + 32u && p.background_offset_bytes == background &&
              p.clear_offset_bytes == background + 32u &&
              p.foreground_extent_bytes <= SGX535_WINDOW_MESH_FRAGMENT_STORAGE_BYTES);
    }
    old = p;
    const uint32_t bad[] = {0, 1, 3, 1025, UINT32_MAX - 1u, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(sgx535_window_mesh_fragment_layout(bad[i], &p) == SGX535_TASK_UNSUPPORTED);
        CHECK(!memcmp(&p, &old, sizeof(p)));
    }
    CHECK(sgx535_window_mesh_fragment_layout(2, NULL) == SGX535_TASK_INVALID);
}
static void put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8u * i));
}
#include "normalized_mask_list_reference.h"
static uint32_t f32(unsigned value)
{
    float f = (float)value;
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}
static const uint32_t window[3][4] = {{0x40000000, 0x40000000, 0x3f000000, 0x3f800000},
                                      {0x41600000, 0x40000000, 0x3f000000, 0x3f000000},
                                      {0x41500000, 0x41400000, 0x3f000000, 0x40000000}};
static struct sgx535_window_mesh_request request(struct sgx535_window_mesh_vertex *v,
                                                 uint32_t *indices, uint32_t vertices,
                                                 uint32_t count, uint32_t width, uint32_t height)
{
    struct sgx535_window_mesh_request r = {.version = 14,
                                           .profile = 13,
                                           .core_id = 0x01130000,
                                           .revision = 0x00010201,
                                           .width = width,
                                           .height = height,
                                           .order = SGX535_WINDOW_MESH_INDEXED,
                                           .interpolation = 1,
                                           .vertices = v,
                                           .indices = indices,
                                           .vertex_count = vertices,
                                           .index_count = count};
    for (unsigned i = 0; i < vertices; i++) {
        memcpy(v[i].window_xyz_reciprocal_w, window[i % 3u], 16);
        if (width < 16)
            v[i].window_xyz_reciprocal_w[0] = 0;
        if (height < 16)
            v[i].window_xyz_reciprocal_w[1] = 0;
        v[i].rgba[0] = v[i].rgba[3] = 0x3f800000u;
        v[i].rgba[1] = v[i].rgba[2] = 0;
    }
    for (unsigned i = 0; i < count; i++)
        indices[i] = i % vertices;
    r.window.origin = 1;
    r.window.sample_mask = 0xffffffffu;
    r.window.viewport_scale_f32[0] = f32(width);
    r.window.viewport_scale_f32[1] = f32(height) | 0x80000000u;
    r.window.viewport_scale_f32[2] = 0x3f000000u;
    r.window.viewport_translate_f32[0] = f32(width);
    r.window.viewport_translate_f32[1] = f32(height);
    r.window.viewport_translate_f32[2] = 0x3f000000u;
    return r;
}
static void binding(const struct sgx535_window_mesh_task *p, struct sgx535_window_mesh_binding *b,
                    struct sgx535_background_binding *bg)
{
    static const uint32_t va[8] = {0x20000000, 0x40000000, 0x40001000, 0x41000000,
                                   0x41040000, 0x42000000, 0x44000000, 0x30000000};
    memset(b, 0, sizeof(*b));
    memset(bg, 0, sizeof(*bg));
    b->epoch = 37;
    b->bank_index[0] = 3;
    b->bank_index[1] = 4;
    for (unsigned i = 0; i < 8; i++)
        b->roles[i] = (struct sgx535_task_launch_role){
            101u + i, va[i], p->requirements[i].minimum_bytes, p->requirements[i].access, 0};
    bg->epoch = 37;
    bg->parameter_storage_id = 108;
    bg->fragment_bank_index = 4;
    bg->pds_exec_base = 0x20000000;
    bg->bif_3d_req_base = 0x30000000;
    bg->parameter_va = 0x30000000;
    bg->parameter_bytes = 0x2000000;
    bg->resources[0] = (struct sgx535_background_resource){103, 0x40001000, 4096, 1, 1, {0, 0}};
    bg->resources[1] = (struct sgx535_background_resource){101, 0x20000000, 4096, 2, 1, {0, 0}};
    bg->resources[2] = (struct sgx535_background_resource){109, 0x32000000, 4096, 3, 1, {0, 0}};
}
static void literal_geometry(const struct sgx535_window_mesh_request *r, uint8_t *bytes,
                             uint32_t size)
{
    uint32_t vbytes = r->vertex_count * 32u + 64u;
    static const uint16_t mask[6] = {0, 1, 2, 3, 2, 1};
    memset(bytes, 0, size);
    for (unsigned i = 0; i < r->vertex_count; i++)
        for (unsigned j = 0; j < 4; j++) {
            put(bytes + i * 32u + j * 4u, r->vertices[i].window_xyz_reciprocal_w[j]);
            put(bytes + i * 32u + 16u + j * 4u, r->vertices[i].rgba[j]);
        }
    for (unsigned i = 0; i < 4; i++) {
        uint32_t words[4] = {i % 2 ? f32(r->width) : 0, i / 2 ? f32(r->height) : 0, 0x3f800000,
                             0x3f800000};
        for (unsigned j = 0; j < 4; j++)
            put(bytes + r->vertex_count * 32u + i * 16u + j * 4u, words[j]);
    }
    for (unsigned i = 0; i < 6u + r->index_count; i++) {
        uint32_t v = i < 6 ? mask[i] : r->indices[i - 6];
        bytes[vbytes + i * 2u] = (uint8_t)v;
        bytes[vbytes + i * 2u + 1] = (uint8_t)(v >> 8);
    }
}
static uint8_t *image_bytes(struct sgx535_window_mesh_task *p, unsigned role)
{
    return role == 0 ? p->pds : role == 1 ? p->vertex_use : p->fragment_use;
}
static void literal_images(struct sgx535_window_mesh_task *expected,
                           const struct sgx535_window_mesh_request *r,
                           const struct sgx535_window_mesh_binding *b)
{
    uint8_t seed[2048];
    struct sgx535_normalized_color0_tile16_request first = {0};
    uint32_t vbytes = r->vertex_count * 32u + 64u, stride = (r->width * 4u + 127u) & ~127u;
    for (unsigned i = 0; i < 3; i++)
        memcpy(first.rgba[i], r->vertices[i].rgba, 16);
    mask_literal(seed, &first, 0);
    memset(expected->pds, 0, sizeof(expected->pds));
    memset(expected->vertex_use, 0, sizeof(expected->vertex_use));
    memset(expected->fragment_use, 0, sizeof(expected->fragment_use));
    for (unsigned i = 2; i < 16; i++)
        memcpy(image_bytes(expected, mask_sections[i].role) + mask_sections[i].resource_byte_offset,
               seed + mask_sections[i].byte_offset, mask_sections[i].byte_count);
    put(expected->pds + 212, ((r->width + 15u) / 16u) << 16 | ((r->height + 15u) / 16u));
    put(expected->pds + 672, 0x8000u | (((stride / 8u) - 1u) << 16));
    put(expected->pds + 684, (r->height - 1u) << 12 | (r->width - 1u));
    put(expected->pds + 724, 0x81400000u | r->index_count);
    struct sgx535_task_packet_reloc relocs[40];
    memcpy(relocs, mask_relocs, sizeof(relocs));
    relocs[0].span_bytes = r->vertex_count * 32u;
    relocs[4].resource_byte_offset = r->vertex_count * 32u;
    relocs[32].span_bytes = stride * r->height;
    relocs[34].resource_byte_offset = vbytes;
    relocs[37].resource_byte_offset = vbytes + 12u;
    relocs[37].span_bytes = r->index_count * 2u;
    if (b)
        for (unsigned i = 0; i < 40; i++) {
            const struct sgx535_task_packet_reloc *a = &relocs[i];
            uint64_t address = b->roles[a->role].gpu_va_bytes + a->resource_byte_offset;
            uint32_t value;
            if (a->kind == 1)
                value = (uint32_t)((address >> a->right_shift) << a->left_shift);
            else {
                unsigned dm = a->role - 1u;
                uint32_t units = (uint32_t)(address & 0x7ffffu) / 16u;
                value = b->bank_index[dm] | (units / 2048u) * 16u | (units % 2048u) * 256u;
            }
            uint8_t *dst = image_bytes(expected, mask_sections[a->section].role) +
                           mask_sections[a->section].resource_byte_offset + a->section_byte_offset;
            put(dst, (get(dst) & ~a->mask) | (value & a->mask));
        }
}
/* Event programs have independent structural/behavioral checks; the remaining
 * bytes retain the complete independent image/relocation oracle. */
static int mesh_program_equal(const uint8_t *pds, const uint8_t *fragment_use,
                              const struct sgx535_window_mesh_task *expected)
{
    const uint32_t pds_offset = 416, use_offset = 160;
    return sgx535_pixel_event_reference_check(pds + pds_offset, 148, fragment_use + use_offset, 32,
                                              1, get(expected->pds + pds_offset + 8),
                                              get(expected->pds + pds_offset),
                                              get(expected->pds + pds_offset + 16) | 0x00200000u) &&
           !memcmp(pds, expected->pds, pds_offset) &&
           !memcmp(pds + pds_offset + 148, expected->pds + pds_offset + 148,
                   sizeof(expected->pds) - pds_offset - 148) &&
           !memcmp(fragment_use, expected->fragment_use, use_offset) &&
           !memcmp(fragment_use + use_offset + 32, expected->fragment_use + use_offset + 32,
                   sizeof(expected->fragment_use) - use_offset - 32);
}
static void oracle(const struct sgx535_window_mesh_request *r,
                   const struct sgx535_window_mesh_task *p, const uint8_t *geometry,
                   uint8_t *expected, struct sgx535_window_mesh_task *literal)
{
    uint32_t vertices = r->vertex_count, indices = r->index_count;
    uint32_t vbytes = vertices * 32u + 64u, ibytes = (12u + indices * 2u + 3u) & ~3u,
             size = vbytes + ibytes;
    CHECK(p->version == 14 && p->profile == 13 && p->width == r->width && p->height == r->height);
    CHECK(p->vertex_count == vertices && p->index_count == indices &&
          p->window.sample_mask == 0xffffffffu);
    CHECK(p->geometry.foreground_vertex_bytes == vertices * 32u &&
          p->geometry.mask_vertex_offset_bytes == vertices * 32u);
    CHECK(p->geometry.vertex_bytes == vbytes && p->geometry.index_offset_bytes == vbytes);
    CHECK(p->geometry.foreground_index_offset_bytes == vbytes + 12 &&
          p->geometry.foreground_index_bytes == indices * 2u);
    CHECK(p->geometry.index_bytes == ibytes && p->geometry.bytes == size &&
          p->geometry.allocation_bytes == ((size + 4095u) / 4096u) * 4096u);
    literal_geometry(r, expected, size);
    CHECK(!memcmp(geometry, expected, size));
    CHECK(p->section_count == 16 && p->relocation_count == 40 && p->ta_stream_section == 15 &&
          p->event_pds_section == 11);
    CHECK(p->fragment_code_bytes == 144 && p->fragment_temp_words == 7 &&
          p->dms_temp_allocation_bytes == 32);
    CHECK(p->event_use_offset_bytes == 160 && p->fragment_use_extent_bytes == 192);
    CHECK(p->missing_mesh_contracts == 31);
    literal_images(literal, r, NULL);
    CHECK(mesh_program_equal(p->pds, p->fragment_use, literal));
    CHECK(!memcmp(p->vertex_use, literal->vertex_use, sizeof(p->vertex_use)));
    struct sgx535_task_packet_reloc relocs[40];
    memcpy(relocs, mask_relocs, sizeof(relocs));
    relocs[0].span_bytes = vertices * 32u;
    relocs[4].resource_byte_offset = vertices * 32u;
    relocs[32].span_bytes = p->stride_bytes * r->height;
    relocs[34].resource_byte_offset = vbytes;
    relocs[37].resource_byte_offset = vbytes + 12u;
    relocs[37].span_bytes = indices * 2u;
    CHECK(!memcmp(p->relocations, relocs, sizeof(relocs)));
    for (unsigned i = 0; i < 16; i++) {
        const struct sgx535_window_mesh_section *s = &p->sections[i];
        CHECK(s->kind == mask_sections[i].kind && s->role == mask_sections[i].role &&
              s->alignment == mask_sections[i].alignment);
        CHECK(s->byte_offset == s->resource_byte_offset);
        CHECK(s->resource_byte_offset + s->byte_count <= p->requirements[s->role].minimum_bytes);
        if (i < 2)
            CHECK(s->source == SGX535_WINDOW_MESH_GEOMETRY);
        else
            CHECK(s->source == (s->role == 0   ? SGX535_WINDOW_MESH_PDS
                                : s->role == 1 ? SGX535_WINDOW_MESH_VERTEX_USE
                                               : SGX535_WINDOW_MESH_FRAGMENT_USE));
    }
}
static uint32_t half_f32(unsigned value)
{
    float f = (float)value * 0.5f;
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}
/* The window controls of the single-sample route: half-pixel centres, bottom edge rule, no extra
 * samples and the viewport (w/2, -h/2, 1/2) + (w/2, h/2, 1/2) of the target's pixels. */
static void single_window(struct sgx535_window_mesh_window *x, unsigned width, unsigned height)
{
    x->half_pixel_center = x->bottom_edge_rule = 1;
    x->min_samples = 0;
    x->viewport_scale_f32[0] = x->viewport_translate_f32[0] = half_f32(width);
    x->viewport_scale_f32[1] = half_f32(height) | 0x80000000u;
    x->viewport_translate_f32[1] = half_f32(height);
    x->viewport_scale_f32[2] = x->viewport_translate_f32[2] = 0x3f000000u;
}
/* The product's request around a window-space mesh: version-4 depth request, D24S8, BG6 and the
 * single-sample facts. Everything of the mesh but its window controls is kept. */
static void single_request(struct sgx535_depth_window_mesh_single_sample_request *s,
                           const struct sgx535_window_mesh_request *m)
{
    memset(s, 0, sizeof(*s));
    s->mesh.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    s->mesh.format = SGX535_DEPTH_D24S8;
    s->mesh.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    s->mesh.scene.packed_background_argb = 0xff1d2743u;
    s->mesh.scene.foreground = *m;
    single_window(&s->mesh.scene.foreground.window, m->width, m->height);
    s->samples =
        (struct sgx535_single_sample_source){.version = 1, .effective_framebuffer_samples = 1};
}
static enum sgx535_task_status
single_build(const struct sgx535_depth_window_mesh_single_sample_request *s,
             struct sgx535_depth_window_mesh_task *pt, uint8_t *geometry,
             uint32_t geometry_capacity, struct sgx535_depth_window_mesh_workspace *w,
             uint8_t *scratch, uint32_t scratch_capacity)
{
    struct sgx535_single_sample_lowering lowering;
    enum sgx535_task_status status = sgx535_depth_window_mesh_single_sample_build(
        s, SGX535_WINDOW_PRIMARY_COLOR, pt, &lowering, geometry, geometry_capacity, w, scratch,
        scratch_capacity);
    CHECK(status != SGX535_TASK_OK || lowering.fragment_invocations == 1);
    return status;
}
/* A window mesh through the product: the task, with the request that built it. */
static enum sgx535_task_status
build_window(const struct sgx535_window_mesh_request *m,
             struct sgx535_depth_window_mesh_single_sample_request *s,
             struct sgx535_depth_window_mesh_task *pt, uint8_t *geometry,
             uint32_t geometry_capacity, struct sgx535_depth_window_mesh_workspace *w,
             uint8_t *scratch, uint32_t scratch_capacity)
{
    single_request(s, m);
    return single_build(s, pt, geometry, geometry_capacity, w, scratch, scratch_capacity);
}
static void depth_binding(const struct sgx535_depth_window_mesh_task *p,
                          struct sgx535_depth_window_mesh_binding *b)
{
    memset(b, 0, sizeof(*b));
    binding(&p->seed.foreground, &b->scene, &b->background);
    b->depth = (struct sgx535_depth_window_mesh_owner){
        110, 0x50000000, (p->depth.allocation_bytes + 4095u) & ~UINT64_C(4095), 3, 0};
}
/* What the product adds around the window task: BG6 around the version-3 background image, the
 * request's window controls copied, and the background words of the target's extent. */
static void single_oracle(const struct sgx535_depth_window_mesh_single_sample_request *s,
                          const struct sgx535_depth_window_mesh_task *pt)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    uint8_t bg[192];
    CHECK(pt->version == SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION &&
          pt->seed.version == SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION &&
          pt->seed.background.version == 3);
    CHECK(!memcmp(&pt->seed.foreground.window, &m->window, sizeof(m->window)));
    mask_background_literal(bg, s->mesh.scene.packed_background_argb, 0);
    put(bg + 164, ((m->width + 0x400u) << 20) | 0x4000u);
    put(bg + 172, 0x40000000u | ((m->height + 0x400u) << 4));
    CHECK(!memcmp(bg, pt->seed.background.bytes, sizeof(bg)));
}
/* One draw through the ordered route: the object, then its bound owner. The workspaces are
 * temporary; *o and *bound are the owners. */
static struct sgx535_depth_window_mesh_ordered *
create_one(const struct sgx535_depth_window_mesh_single_sample_request *s)
{
    struct sgx535_depth_window_mesh_ordered *o = NULL;
    uint32_t bytes;
    void *work;
    CHECK(!sgx535_depth_window_mesh_ordered_workspace(s, 1, &bytes));
    work = calloc(1, bytes);
    CHECK(work && !sgx535_depth_window_mesh_ordered_create(s, 1, false, &o, work, bytes) && o);
    free(work);
    return o;
}
static int bind_one(const struct sgx535_depth_window_mesh_single_sample_request *s,
                    const struct sgx535_depth_window_mesh_ordered *o,
                    const struct sgx535_depth_window_mesh_binding *b,
                    struct sgx535_depth_window_mesh_ordered_bound **bound)
{
    struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
    void *work;
    int result;
    CHECK(!sgx535_depth_window_mesh_ordered_bind_sizes(s, 1, &sizes));
    work = calloc(1, sizes.workspace_bytes);
    CHECK(work);
    result = sgx535_depth_window_mesh_ordered_bind(s, 1, o, b, bound, work, sizes.workspace_bytes);
    free(work);
    return result;
}
/* The bound bytes are the source bytes with every relocation applied by the literal rule: the DRI
 * offset field of the address, or the bank selector and 16-byte address units of a USE link. */
static void bound_oracle(const struct sgx535_depth_window_mesh_ordered_view *v,
                         const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                         const struct sgx535_depth_window_mesh_binding *b)
{
    uint8_t *expected = malloc(v->byte_count);
    CHECK(expected && bv->byte_count == v->byte_count && bv->source != v);
    memcpy(expected, v->bytes, v->byte_count);
    for (unsigned i = 0; i < v->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *a = &v->relocations[i];
        const struct sgx535_window_mesh_section *section = &v->sections[a->section];
        uint64_t address = b->scene.roles[a->role].gpu_va_bytes + a->resource_byte_offset;
        uint32_t value;
        if (a->kind == SGX535_PACKET_DRI_OFFSET)
            value = (uint32_t)((address >> a->right_shift) << a->left_shift);
        else {
            unsigned dm = a->role - 1u;
            uint32_t units = (uint32_t)(address & 0x7ffffu) / 16u;
            value = b->scene.bank_index[dm] | (units / 2048u) * 16u | (units % 2048u) * 256u;
        }
        uint8_t *dst = expected + section->byte_offset + a->section_byte_offset;
        put(dst, (get(dst) & ~a->mask) | (value & a->mask));
    }
    CHECK(!memcmp(expected, bv->bytes, v->byte_count));
    free(expected);
    CHECK(bv->resolved_relocations == v->relocation_count && !memcmp(&bv->binding, b, sizeof(*b)));
    CHECK(bv->ta_stream_va_bytes == b->scene.roles[SGX535_TASK_PDS].gpu_va_bytes +
                                        v->sections[v->ta_stream_section].resource_byte_offset &&
          bv->event_pds_va_bytes == b->scene.roles[SGX535_TASK_PDS].gpu_va_bytes +
                                        v->sections[v->event_pds_section].resource_byte_offset);
}
/* B at other PDS and USE locations, so both address subfields and two other banks change the words:
 * the background resources follow the roles. */
static void moved_binding(struct sgx535_depth_window_mesh_binding *b)
{
    b->scene.roles[0].gpu_va_bytes = 0x20180000;
    b->scene.roles[1].gpu_va_bytes = 0x40010000;
    b->scene.roles[2].gpu_va_bytes = 0x40018000;
    b->scene.bank_index[0] = 7;
    b->scene.bank_index[1] = 8;
    b->background.resources[1].gpu_va_bytes = 0x20180000;
    b->background.resources[0].gpu_va_bytes = 0x40018000;
    b->background.fragment_bank_index = 8;
}
/* The bound owner's window images against the literal ones relocated at B (literal_images, the
 * reference lists): the PDS and USE sections of the window, the literal list's 2..14, each at its
 * resource offset; the PDS with the event program checked as for a task and the depth state's one
 * changed word (PDS 580). The expected bytes never
 * come from the view's relocation records, so a wrong mask or section offset in a record shows. The
 * TA stream is the depth task's (after the last group, 96 bytes): its region is taken from the
 * literal and the depth test compares the stream. */
static void bound_images_oracle(const struct sgx535_depth_window_mesh_ordered_view *v,
                                const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                                const struct sgx535_window_mesh_request *r,
                                const struct sgx535_window_mesh_binding *b)
{
    struct sgx535_window_mesh_task *literal = calloc(1, sizeof(*literal)),
                                   *image = calloc(1, sizeof(*image));
    const struct sgx535_task_packet_section *stream = &mask_sections[15];
    CHECK(literal && image);
    literal_images(literal, r, b);
    put(literal->pds + 580, 0x00400000); /* The ISP bits the depth state adds to the MTE record. */
    for (unsigned i = 2; i < 15; i++) {
        const struct sgx535_task_packet_section *m = &mask_sections[i];
        unsigned j = 0;
        while (j < v->section_count &&
               (v->sections[j].role != m->role ||
                v->sections[j].resource_byte_offset != m->resource_byte_offset))
            j++;
        CHECK(j < v->section_count && v->sections[j].byte_count == m->byte_count);
        memcpy(image_bytes(image, m->role) + m->resource_byte_offset,
               bv->bytes + v->sections[j].byte_offset, m->byte_count);
    }
    memcpy(image->pds + stream->resource_byte_offset, literal->pds + stream->resource_byte_offset,
           stream->byte_count);
    CHECK(mesh_program_equal(image->pds, image->fragment_use, literal));
    CHECK(!memcmp(image->vertex_use, literal->vertex_use, sizeof(image->vertex_use)));
    free(image);
    free(literal);
}
/* The word of a role's resource at an offset, from the bound owner's section that holds it. */
static uint32_t bound_word(const struct sgx535_depth_window_mesh_ordered_view *v,
                           const struct sgx535_depth_window_mesh_ordered_bound_view *bv,
                           uint32_t role, uint32_t offset)
{
    for (unsigned i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *section = &v->sections[i];
        if (section->role == role && section->resource_byte_offset <= offset &&
            offset - section->resource_byte_offset + 4u <= section->byte_count)
            return get(bv->bytes + section->byte_offset + offset - section->resource_byte_offset);
    }
    CHECK(0);
    return 0;
}
/* The window mesh's bound half, on the ordered route (a W = 1 deindexed draw, the only kind it
 * binds): resolved relocations 52 (the window's 40 and the 12 of depth and background), stage
 * counts 3/7/26, the TA stream after the last group at PDS 1184 (688 in the window task) and
 * the event PDS at 416, the 192-byte background image and its five relocations. */
static void ordered_case(const struct sgx535_depth_window_mesh_single_sample_request *s,
                         const struct sgx535_depth_window_mesh_task *pt)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    struct sgx535_depth_window_mesh_binding b;
    struct sgx535_depth_window_mesh_ordered *o = create_one(s);
    struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
    const struct sgx535_depth_window_mesh_ordered_view *v =
        sgx535_depth_window_mesh_ordered_view(o);
    const struct sgx535_depth_window_mesh_ordered_bound_view *bv;
    uint8_t bg[192];
    unsigned rendbox2 = 0;
    depth_binding(pt, &b);
    CHECK(!bind_one(s, o, &b, &bound) && bound);
    bv = sgx535_depth_window_mesh_ordered_bound_view(bound);
    CHECK(v && bv && v->group_count == 1 && v->section_count == 20 && v->relocation_count == 52);
    bound_oracle(v, bv, &b);
    CHECK(bv->resolved_relocations == 52);
    CHECK(bv->stages[0].count == 3 && bv->stages[1].count == 7 && bv->stages[2].count == 26);
    CHECK(bv->ta_stream_va_bytes == 0x200004a0 && bv->event_pds_va_bytes == 0x200001a0);
    mask_background_literal(bg, 0xff1d2743, 1);
    put(bg + 164, ((m->width + 0x400u) << 20) | 0x4000u);
    put(bg + 172, 0x40000000u | ((m->height + 0x400u) << 4));
    CHECK(!memcmp(bg, bv->background.image.bytes, 192));
    CHECK(get(bv->background.image.bytes + 32) == 0x16004 &&
          get(bv->background.image.bytes + 64) == 0x20);
    CHECK(get(bv->background.image.bytes + 164) == ((m->width + 0x400u) << 20 | 0x4000u));
    CHECK(get(bv->background.image.bytes + 172) == (0x40000000u | ((m->height + 0x400u) << 4)));
    CHECK(bv->background.resolved_relocations == 5);
    /* The PDS word keeps the 80x50 tile extent; RENDBOX2 is 0, as EMGD. */
    for (unsigned i = 0; i < bv->stages[2].count; i++)
        if (bv->stages[2].actions[i].offset == 0x410) {
            CHECK(!bv->stages[2].actions[i].value);
            rendbox2++;
        }
    CHECK(rendbox2 == 1);
    sgx535_depth_window_mesh_ordered_bound_destroy(bound);
    sgx535_depth_window_mesh_ordered_destroy(o);
}
/* The no-input route admits the same 1..2048 extent: 2048 builds, 2049 is refused (either axis). */
static void no_input_extent(struct sgx535_window_mesh_vertex *v, uint32_t *indices,
                            struct sgx535_depth_window_mesh_workspace *w,
                            struct sgx535_depth_window_mesh_task *pt, uint8_t *geometry,
                            uint8_t *scratch, uint32_t capacity, uint32_t scratch_capacity)
{
    static const uint32_t color[4] = {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3f800000u};
    static const unsigned extent[][3] = {{2048, 2048, 1}, {2048, 16, 1}, {16, 2048, 1},
                                         {2049, 16, 0},   {16, 2049, 0}, {2049, 2049, 0}};
    struct sgx535_depth_window_mesh_single_sample_request s;
    for (unsigned c = 0; c < sizeof(extent) / sizeof(extent[0]); c++) {
        struct sgx535_window_mesh_request m = request(v, indices, 3, 3, extent[c][0], extent[c][1]);
        m.interpolation = SGX535_WINDOW_MESH_NO_INPUT;
        m.order = SGX535_WINDOW_MESH_DEINDEXED;
        m.uniforms = color;
        m.uniform_word_count = 4;
        for (unsigned i = 0; i < 3; i++) {
            v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
            memset(v[i].rgba, 0, sizeof(v[i].rgba));
        }
        CHECK(build_window(&m, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              (extent[c][2] ? SGX535_TASK_OK : SGX535_TASK_UNSUPPORTED));
        if (extent[c][2]) {
            single_oracle(&s, pt);
            CHECK(pt->seed.foreground.width == extent[c][0] &&
                  pt->seed.foreground.height == extent[c][1]);
        }
    }
}
/* The solid program: four uniform words, one SA each after the reserved SA0. */
static void no_input_mesh(struct sgx535_window_mesh_vertex *v, uint32_t *indices,
                          struct sgx535_depth_window_mesh_workspace *w,
                          struct sgx535_depth_window_mesh_task *pt, uint8_t *geometry,
                          uint8_t *scratch, uint8_t *old_geometry, uint32_t capacity,
                          uint32_t scratch_capacity)
{
    static const uint32_t color[4] = {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3f800000u};
    struct sgx535_window_mesh_request m = request(v, indices, 3, 3, 16, 16);
    struct sgx535_depth_window_mesh_single_sample_request s;
    struct sgx535_window_mesh_task *p = &pt->seed.foreground;
    struct sgx535_depth_window_mesh_task *old = calloc(1, sizeof(*old));
    struct sgx535_depth_window_mesh_binding b;
    CHECK(old);
    m.interpolation = SGX535_WINDOW_MESH_NO_INPUT;
    m.order = SGX535_WINDOW_MESH_DEINDEXED;
    m.uniforms = color;
    m.uniform_word_count = 4;
    for (unsigned i = 0; i < 3; i++) {
        v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
        memset(v[i].rgba, 0, sizeof(v[i].rgba));
    }
    memset(geometry, 0xa5, capacity);
    CHECK(build_window(&m, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
          SGX535_TASK_OK);
    single_oracle(&s, pt);
    CHECK(!p->fragment.primary_register_count && p->fragment.secondary_register_count == 5 &&
          p->geometry.foreground_vertex_bytes == 48 && p->geometry.mask_vertex_offset_bytes == 48 &&
          p->geometry.index_offset_bytes == 112 && p->geometry.bytes == 132);
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 4; j++)
            CHECK(get(geometry + i * 16u + j * 4u) == v[i].window_xyz_reciprocal_w[j]);
    CHECK(geometry[p->geometry.bytes] == 0xa5);
    for (unsigned i = 0; i < p->section_count; i++) {
        const struct sgx535_window_mesh_section *section = &p->sections[i];
        const uint8_t *bytes = p->pds + section->byte_offset;
        if (section->kind == SGX535_PACKET_FRAGMENT_PDS)
            CHECK(section->byte_count == 56 && get(bytes + 48) == 0x07000345u &&
                  get(bytes + 52) == 0xaf000000u);
        if (section->kind == SGX535_PACKET_MTE_STATE)
            CHECK(get(bytes + 28) == 0x04001000u && get(bytes + 36) == 0 &&
                  get(bytes + 12) == w->mesh.pa0_task.dms_word);
        if (section->kind == SGX535_PACKET_VERTEX_PDS) {
            struct sgx535_vertex_pds_program expected;
            CHECK(sgx535_vertex_pds_project(4, 4, &expected) == SGX535_VERTEX_DMA_OK);
            CHECK(get(bytes + 4) == expected.words[1]);
        }
    }
    {
        /* The solid object binds like any other: relocations literal, stages built. */
        struct sgx535_depth_window_mesh_ordered *o = create_one(&s);
        struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
        depth_binding(pt, &b);
        CHECK(!bind_one(&s, o, &b, &bound) && bound);
        bound_oracle(sgx535_depth_window_mesh_ordered_view(o),
                     sgx535_depth_window_mesh_ordered_bound_view(bound), &b);
        sgx535_depth_window_mesh_ordered_bound_destroy(bound);
        sgx535_depth_window_mesh_ordered_destroy(o);
    }
    *old = *pt;
    memcpy(old_geometry, geometry, capacity);
    /* The solid program reads exactly four finite uniform words, and no vertex
     * carries a colour or a W other than 1. */
    for (unsigned fault = 0; fault < 4; fault++) {
        static const uint32_t not_finite[4] = {0x3e800000u, 0x7fc00000u, 0x3f400000u, 0x3f800000u};
        struct sgx535_window_mesh_request *f = &s.mesh.scene.foreground;
        if (fault == 0)
            v[0].rgba[0] = 0x3f000000u;
        if (fault == 1)
            v[0].window_xyz_reciprocal_w[3] = 0x3f000000u;
        if (fault == 2)
            f->uniform_word_count = 3;
        if (fault == 3)
            f->uniforms = not_finite;
        CHECK(single_build(&s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_UNSUPPORTED);
        CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
        v[0].rgba[0] = 0;
        v[0].window_xyz_reciprocal_w[3] = 0x3f800000u;
        f->uniform_word_count = 4;
        f->uniforms = color;
    }
    free(old);
}
int main(void)
{
    const unsigned capacity = 160000, scratch_capacity = 320000;
    struct sgx535_window_mesh_vertex *v = calloc(4096, sizeof(*v));
    uint32_t *indices = calloc(12288, sizeof(*indices));
    struct sgx535_depth_window_mesh_workspace *w = calloc(1, sizeof(*w));
    struct sgx535_depth_window_mesh_task *pt = calloc(1, sizeof(*pt)),
                                         *old = calloc(1, sizeof(*pt));
    struct sgx535_window_mesh_task *literal = calloc(1, sizeof(*literal));
    uint8_t *geometry = calloc(1, capacity), *scratch = calloc(1, scratch_capacity),
            *expected = calloc(1, capacity), *old_geometry = calloc(1, capacity);
    struct sgx535_window_mesh_request r;
    struct sgx535_depth_window_mesh_single_sample_request s, bad;
    struct sgx535_depth_window_mesh_binding good, bad_b;
    CHECK(v && indices && w && pt && old && literal && geometry && scratch && expected &&
          old_geometry);
    fragment_layout();
    no_input_mesh(v, indices, w, pt, geometry, scratch, old_geometry, capacity, scratch_capacity);
    no_input_extent(v, indices, w, pt, geometry, scratch, capacity, scratch_capacity);
    /* deindexed 1: the shape as a deindexed draw; 2: and with W = 1, which the ordered route binds. */
    static const struct {
        unsigned vertices, indices, width, height, deindexed;
    } cases[] = {{3, 3, 16, 16, 0},
                 {6, 6, 64, 64, 0},
                 {4096, 12288, 1280, 720, 0},
                 {3, 12288, 1280, 1280, 0},
                 {4096, 3, 2047, 2047, 0},
                 {4095, 4095, 63, 17, 1},
                 {3, 3, 1, 1, 0},
                 {4096, 12288, 1280, 800, 0},
                 {3, 3, 16, 16, 2},
                 {6, 6, 64, 64, 2},
                 {3, 3, 1, 1, 2},
                 {4095, 4095, 63, 17, 2},
                 {4095, 4095, 1280, 800, 2},
                 /* the largest render, 2048 per axis: 128 tiles, scene words of 2047's storage */
                 {3, 3, 2048, 2048, 0},
                 {6, 6, 2048, 16, 2},
                 {3, 3, 16, 2048, 0}};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const struct sgx535_window_mesh_task *p = &pt->seed.foreground;
        r = request(v, indices, cases[c].vertices, cases[c].indices, cases[c].width,
                    cases[c].height);
        if (cases[c].deindexed)
            r.order = SGX535_WINDOW_MESH_DEINDEXED;
        if (cases[c].deindexed == 2)
            for (unsigned i = 0; i < r.vertex_count; i++)
                v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
        memset(geometry, 0xa5, capacity);
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        CHECK(geometry[p->geometry.bytes] == 0xa5 && geometry[capacity - 1] == 0xa5);
        oracle(&r, p, geometry, expected, literal);
        single_oracle(&s, pt);
        if (cases[c].deindexed == 2)
            ordered_case(&s, pt);
        if (c == 2) {
            CHECK(p->geometry.bytes == 155724 && p->geometry.allocation_bytes == 159744);
            CHECK(p->scene.clear_page_count == 16 && p->scene.allocation_bytes == 111904);
        }
        if (c == 3)
            CHECK(p->scene.clear_page_count == 16 && p->scene.allocation_bytes == 142624);
        if (c == 7) {
            static const uint32_t scene[16] = {
                0, 1120,   0x0a028028, 0x0701c01c, 1120, 0x3104f, 0x31f4ff, 65536,
                0, 119296, 119376,     119520,     0,    0,       0,        0};
            CHECK(!memcmp(p->scene.words, scene, sizeof(scene)));
            CHECK(p->scene.clear_page_start == 0 && p->scene.clear_page_count == 16 &&
                  p->scene.allocation_bytes == 119584);
            CHECK(p->requirements[4].minimum_bytes == 122880 &&
                  p->requirements[4].minimum_bytes / 4096u == 30);
            CHECK(p->stride_bytes == 5120 && p->requirements[5].minimum_bytes == 4096000);
            CHECK(get(p->pds + 672) == 0x027f8000 && get(p->pds + 684) == 0x31f4ff);
            CHECK(get(p->pds + 212) == 0x00500032);
        }
    }
    /* Ordered U32->U16 projection must retain reversed/repeated/degenerate
     * index records exactly; no sorting, deindexing or winding inference. */
    r = request(v, indices, 3, 6, 16, 16);
    indices[0] = 2;
    indices[1] = 1;
    indices[2] = 0;
    indices[3] = indices[4] = indices[5] = 0;
    CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
          SGX535_TASK_OK);
    CHECK(get(pt->seed.foreground.pds + 724) == 0x81400006);
    for (unsigned i = 0; i < 6; i++)
        CHECK(((unsigned)
                   geometry[pt->seed.foreground.geometry.foreground_index_offset_bytes + 2u * i] |
               (unsigned)geometry[pt->seed.foreground.geometry.foreground_index_offset_bytes +
                                  2u * i + 1u]
                   << 8) == indices[i]);
    r = request(v, indices, 3, 3, 16, 16);
    CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
          SGX535_TASK_OK);
    *old = *pt;
    memcpy(old_geometry, geometry, capacity);
    for (unsigned c = 0; c < 24; c++) {
        struct sgx535_window_mesh_request *f = &bad.mesh.scene.foreground;
        bad = s;
        if (c == 0)
            f->version = 13;
        if (c == 1)
            f->profile = 12;
        if (c == 2)
            f->width = 0, single_window(&f->window, f->width, f->height);
        if (c == 3)
            f->height = 2049, single_window(&f->window, f->width, f->height);
        if (c == 4)
            f->vertex_count = 4097;
        if (c == 5)
            f->index_count = 12291;
        if (c == 6)
            f->index_count = 4;
        if (c == 7)
            f->order = 2, f->vertex_count = 4;
        if (c == 8)
            f->window.origin = 2;
        if (c == 9) /* The legacy window source (0) is refused: the route requires 1. */
            f->window.half_pixel_center = 0;
        if (c == 10)
            f->window.bottom_edge_rule = 0;
        if (c == 11)
            f->window.sample_mask = 0xfffffffeu;
        if (c == 12)
            f->window.min_samples = 2;
        if (c == 13)
            f->window.viewport_scale_f32[2] = 0x7f800000;
        if (c == 14)
            f->window.reserved = 1;
        if (c == 15)
            f->reserved[2] = 1;
        if (c == 16)
            f->uniform_word_count = 1;
        if (c == 17)
            f->indices = NULL;
        if (c == 18)
            f->vertices = NULL;
        if (c == 19)
            f->vertex_count = 0xffffffffu;
        if (c == 20)
            f->index_count = 0xffffffffu;
        if (c == 21)
            f->width = 0xffffffffu, single_window(&f->window, f->width, f->height);
        if (c == 22)
            f->height = 0xffffffffu, single_window(&f->window, f->width, f->height);
        if (c == 23) /* one past the render maximum, on the other axis */
            f->width = 2049, single_window(&f->window, f->width, f->height);
        CHECK(single_build(&bad, pt, geometry, capacity, w, scratch, scratch_capacity) < 0);
        CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
    }
    for (unsigned c = 0; c < 9; c++) {
        uint32_t *field = c < 4   ? &v[1].window_xyz_reciprocal_w[c]
                          : c < 8 ? &v[1].rgba[c - 4]
                                  : &indices[2],
                 saved = *field;
        *field = c == 0   ? 0x41800001u
                 : c == 1 ? 0xbf800000u
                 : c == 2 ? 0x3f800001u
                 : c == 3 ? 0
                 : c == 8 ? 3
                          : 0x80000000u;
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_UNSUPPORTED);
        CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
        *field = saved;
    }
    {
        static const uint32_t good_w[] = {1u,          0x007fffffu, 0x00800000u, 0x3eaaaaabu,
                                          0x3f000000u, 0x40000000u, 0x7f7fffffu};
        static const uint32_t badw[] = {0,           0x80000000u, 0xbf800000u,
                                        0x7f800000u, 0x7fc12345u, 0x7f800001u};
        uint32_t saved = v[1].window_xyz_reciprocal_w[3];
        for (unsigned i = 0; i < sizeof(good_w) / sizeof(good_w[0]); i++) {
            v[1].window_xyz_reciprocal_w[3] = good_w[i];
            CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
                  SGX535_TASK_OK);
            CHECK(get(geometry + 44) == good_w[i]);
        }
        for (unsigned i = 0; i < sizeof(badw) / sizeof(badw[0]); i++) {
            v[1].window_xyz_reciprocal_w[3] = badw[i];
            CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
                  SGX535_TASK_UNSUPPORTED);
        }
        v[1].window_xyz_reciprocal_w[3] = saved;
        for (unsigned i = 0; i < 3; i++) {
            uint32_t coordinate = v[0].window_xyz_reciprocal_w[i];
            v[0].window_xyz_reciprocal_w[i] = 0x80000000u;
            CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
                  SGX535_TASK_OK);
            CHECK(get(geometry + i * 4u) == 0x80000000u);
            v[0].window_xyz_reciprocal_w[i] = coordinate;
        }
        r.interpolation = SGX535_VARYING_FLAT_REPLICATED;
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        v[1].rgba[0] = 0;
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_UNSUPPORTED);
        v[1].rgba[0] = 0x3f800000u;
        r.interpolation = SGX535_VARYING_SMOOTH;
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        *old = *pt;
        memcpy(old_geometry, geometry, capacity);
    }
    CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
    single_request(&s, &r);
    CHECK(single_build(&s, pt, geometry, pt->seed.foreground.geometry.bytes - 1, w, scratch,
                       scratch_capacity) == SGX535_TASK_INVALID);
    CHECK(single_build(&s, pt, geometry, capacity, w, geometry, capacity) == SGX535_TASK_INVALID);
    CHECK(single_build(&s, pt, (uint8_t *)v, capacity, w, scratch, scratch_capacity) ==
          SGX535_TASK_INVALID);
    {
        const void *aliases[] = {&s, v, indices, geometry, scratch, w};
        for (unsigned a = 0; a < sizeof(aliases) / sizeof(aliases[0]); a++) {
            CHECK(single_build(&s, (struct sgx535_depth_window_mesh_task *)aliases[a], geometry,
                               capacity, w, scratch, scratch_capacity) == SGX535_TASK_INVALID);
            if (aliases[a] != scratch)
                CHECK(single_build(&s, pt, geometry, capacity, w, (uint8_t *)aliases[a],
                                   scratch_capacity) == SGX535_TASK_INVALID);
            CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
        }
    }
    /* A span that starts before the request and ends inside its first 4, 8 or 16 bytes is refused,
     * whichever argument it is (task, geometry, scratch, receipt), before construction starts. */
    {
        const size_t spans[4] = {sizeof(*pt), capacity, scratch_capacity,
                                 sizeof(struct sgx535_single_sample_lowering)};
        uint8_t *arena = calloc(1, scratch_capacity + sizeof(s) + 64u);
        struct sgx535_depth_window_mesh_single_sample_request *parent =
            (void *)(arena + scratch_capacity);
        CHECK(arena);
        for (unsigned which = 0; which < 4; which++)
            for (unsigned n = 4; n <= 16; n *= 2) {
                uint8_t *alias = (uint8_t *)parent + n - spans[which];
                struct sgx535_single_sample_lowering lowering;
                *parent = s;
                CHECK(sgx535_depth_window_mesh_single_sample_build(
                          parent, SGX535_WINDOW_PRIMARY_COLOR,
                          which == 0 ? (void *)alias : (void *)pt,
                          which == 3 ? (void *)alias : (void *)&lowering,
                          which == 1 ? alias : geometry, capacity, w, which == 2 ? alias : scratch,
                          scratch_capacity) == SGX535_TASK_INVALID);
                CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
            }
        free(arena);
    }
    /* Construction snapshots are scratch, not admissible inputs: a request inside the workspace
     * is refused. */
    {
        void *snapshots[3] = {&w->bind_request, &w->single_source_request, &w->regenerate_request};
        for (unsigned i = 0; i < 3; i++) {
            memcpy(snapshots[i], &s, sizeof(s));
            CHECK(single_build(snapshots[i], pt, geometry, capacity, w, scratch,
                               scratch_capacity) == SGX535_TASK_INVALID);
            CHECK(!memcmp(pt, old, sizeof(*pt)) && !memcmp(geometry, old_geometry, capacity));
        }
        memset(w, 0xa5,
               sizeof(w->bind_request) + sizeof(w->single_source_request) +
                   sizeof(w->regenerate_request));
        CHECK(single_build(&s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        *old = *pt;
        memcpy(old_geometry, geometry, capacity);
    }
    /* Bindings: the ordered route binds a W = 1 deindexed draw. */
    {
        struct sgx535_depth_window_mesh_ordered *o;
        struct sgx535_depth_window_mesh_ordered_bound *bound = NULL, *refused;
        const struct sgx535_depth_window_mesh_ordered_view *view;
        const struct sgx535_depth_window_mesh_ordered_bound_view *bound_view;
        r = request(v, indices, 3, 3, 16, 16);
        r.order = SGX535_WINDOW_MESH_DEINDEXED;
        for (unsigned i = 0; i < 3; i++)
            v[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
        CHECK(build_window(&r, &s, pt, geometry, capacity, w, scratch, scratch_capacity) ==
              SGX535_TASK_OK);
        depth_binding(pt, &good);
        o = create_one(&s);
        view = sgx535_depth_window_mesh_ordered_view(o);
        for (unsigned c = 0; c < 17; c++) {
            bad_b = good;
            if (c < 8)
                bad_b.scene.roles[c].storage_id = good.scene.roles[(c + 1u) % 8u].storage_id;
            if (c == 8)
                bad_b.scene.roles[3].allocation_bytes = 0;
            if (c == 9)
                bad_b.scene.roles[4].gpu_va_bytes = good.scene.roles[3].gpu_va_bytes;
            if (c == 10)
                bad_b.scene.bank_index[1] = 3;
            if (c == 11)
                bad_b.scene.epoch = 0;
            if (c == 12)
                bad_b.scene.roles[3].gpu_va_bytes = UINT64_C(0xfffffffffffff000);
            if (c == 13)
                bad_b.scene.roles[3].allocation_bytes = UINT64_C(0xfffffffffffff000);
            if (c == 14) /* Past 4 GiB. */
                bad_b.scene.roles[3].gpu_va_bytes = 0xfffff000,
                bad_b.scene.roles[3].allocation_bytes = 8192;
            if (c == 15)
                bad_b.scene.roles[3].access = 3;
            if (c == 16)
                bad_b.scene.roles[3].reserved = 1;
            refused = (void *)(uintptr_t)0x1234;
            CHECK(bind_one(&s, o, &bad_b, &refused) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
        }
        for (unsigned a = 0; a < 8; a++)
            for (unsigned other = 0; other < a; other++) {
                bad_b = good;
                bad_b.scene.roles[a].gpu_va_bytes = good.scene.roles[other].gpu_va_bytes;
                refused = (void *)(uintptr_t)0x1234;
                CHECK(bind_one(&s, o, &bad_b, &refused) == -EINVAL &&
                      refused == (void *)(uintptr_t)0x1234);
            }
        /* Literal bank/address oracle also exercises both address subfields at non-default PDS/USE
         * locations (the background resources follow the roles). */
        bad_b = good;
        moved_binding(&bad_b);
        CHECK(!bind_one(&s, o, &bad_b, &bound) && bound);
        bound_view = sgx535_depth_window_mesh_ordered_bound_view(bound);
        bound_oracle(view, bound_view, &bad_b);
        bound_images_oracle(view, bound_view, &s.mesh.scene.foreground, &bad_b.scene);
        CHECK(bound_word(view, bound_view, SGX535_TASK_PDS, 128) == 0x00080038u);
        sgx535_depth_window_mesh_ordered_bound_destroy(bound);
        for (unsigned c = 0; c < 4; c++) {
            bad_b = good;
            if (c == 0)
                bad_b.background.epoch++;
            if (c == 1)
                bad_b.background.resources[2].storage_id = good.scene.roles[4].storage_id;
            if (c == 2)
                bad_b.background.resources[2].gpu_va_bytes = 0x30000000;
            if (c == 3)
                bad_b.background.resources[0].gpu_va_bytes += 4096;
            refused = (void *)(uintptr_t)0x1234;
            CHECK(bind_one(&s, o, &bad_b, &refused) == -EINVAL &&
                  refused == (void *)(uintptr_t)0x1234);
        }
        sgx535_depth_window_mesh_ordered_destroy(o);
    }
    /* The once-per-scene mask is not a fourth attribute tuple or a per-draw
     * reset. Indices select4 mask vertices at a distinct DMA base, then one
     * ordinary U16 list whose full count is literal without count bias. */
    CHECK(get(pt->seed.foreground.pds + 696) == 0x81400006 &&
          get(pt->seed.foreground.pds + 724) == 0x81400003);
    CHECK(get(pt->seed.foreground.pds + 712) == 0x02000103 &&
          get(pt->seed.foreground.pds + 740) == 0x04000203);
    printf(
        "window_mesh_checks=%u external4096_12288=PASS old_packet_not_reinterpreted=TRUE native_qualified=FALSE\n",
        checks);
    free(v);
    free(indices);
    free(w);
    free(pt);
    free(old);
    free(literal);
    free(geometry);
    free(scratch);
    free(expected);
    free(old_geometry);
    return 0;
}
