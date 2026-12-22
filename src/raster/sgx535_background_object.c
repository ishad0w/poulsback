// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_background_object.h"
#include "sgx535_background_internal.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_limm_fields.h"
#include "poulsback_selfcheck.h"
#include <string.h>
#include "sgx535_bytes.h"

#define BACKGROUND_NORMALIZED_TILE16_POLICY 2u
#define BACKGROUND_WINDOW_MESH_POLICY 3u

static void image_layout(struct sgx535_background_image *out, uint32_t use_offset,
                         uint32_t entry_offset, uint32_t pds_offset, uint32_t pds_bytes,
                         uint32_t object_offset)
{
    static const uint32_t use_masks[] = {0xf, 0xf0, 0x7ff00};
    out->byte_count = 180;
    out->section_count = SGX535_BACKGROUND_SECTIONS;
    out->relocation_count = SGX535_BACKGROUND_RELOCS;
    out->sections[0] = (struct sgx535_background_section){
        SGX535_BACKGROUND_USE_SECTION, 0, 8, SGX535_BACKGROUND_USE, use_offset, 32};
    out->sections[1] = (struct sgx535_background_section){
        SGX535_BACKGROUND_PRIMARY_SECTION, 32, pds_bytes, SGX535_BACKGROUND_PDS, pds_offset, 32};
    out->sections[2] = (struct sgx535_background_section){
        SGX535_BACKGROUND_SECONDARY_SECTION, 96, 4, SGX535_BACKGROUND_PDS, pds_offset + 64u, 32};
    out->sections[3] = (struct sgx535_background_section){
        SGX535_BACKGROUND_OBJECT_SECTION, 112, 68, SGX535_BACKGROUND_RASTGEOM, object_offset, 16};
    /* Bank and both entry fields share the first task DWORD. The source
     * relocation shifts select bits within that word, not adjacent words. */
    for (unsigned i = 0; i < sizeof(use_masks) / sizeof(use_masks[0]); i++)
        out->relocations[i] = (struct sgx535_background_reloc){i ? SGX535_BACKGROUND_USE_ENTRY
                                                                 : SGX535_BACKGROUND_USE_BANK,
                                                               1,
                                                               0,
                                                               SGX535_BACKGROUND_USE,
                                                               entry_offset,
                                                               8,
                                                               32,
                                                               use_masks[i],
                                                               0};
    out->relocations[3] = (struct sgx535_background_reloc){SGX535_BACKGROUND_OFFSET,
                                                           3,
                                                           0,
                                                           SGX535_BACKGROUND_PDS,
                                                           pds_offset + 64u,
                                                           4,
                                                           32,
                                                           0xffffff,
                                                           4};
    out->relocations[4] = (struct sgx535_background_reloc){SGX535_BACKGROUND_OFFSET,
                                                           3,
                                                           8,
                                                           SGX535_BACKGROUND_PDS,
                                                           pds_offset,
                                                           pds_bytes,
                                                           32,
                                                           0xffffff,
                                                           4};
}

static void image_geometry(struct sgx535_background_image *out)
{
    st32(out->bytes + 112 + 0x24, 2);
    st32(out->bytes + 112 + 0x2c, 0x40004000);
    st32(out->bytes + 112 + 0x34, ((out->width + 0x400u) << 20) | 0x4000u);
    st32(out->bytes + 112 + 0x3c, 0x40000000u | ((out->height + 0x400u) << 4));
    for (uint32_t i = 0x30; i <= 0x40; i += 8)
        st32(out->bytes + 112 + i, 0x3f800000);
}

static enum sgx535_task_status construct(const struct sgx535_background_request *r, uint32_t policy,
                                         const struct sgx535_background_placement *placement,
                                         struct sgx535_background_image *out)
{
    uint32_t use[2], entry_offset, use_offset = 64, pds_offset = 768, object_offset = 0;
    switch (policy) {
    case SGX535_BACKGROUND_TASK_OWN_CONSTANT:
        entry_offset = 64;
        break;
    case BACKGROUND_NORMALIZED_TILE16_POLICY:
        if (r->width != 16 || r->height != 16)
            return SGX535_TASK_UNSUPPORTED;
        entry_offset = use_offset = SGX535_BACKGROUND_NORMALIZED_USE_OFFSET;
        break;
    case BACKGROUND_WINDOW_MESH_POLICY:
        if (!placement)
            return SGX535_TASK_INVALID;
        if (!r->width || !r->height || r->width > 2048 || r->height > 2048 ||
            placement->use_offset < SGX535_BACKGROUND_NORMALIZED_USE_OFFSET ||
            (placement->use_offset & 31u) || placement->use_offset > 0xffffffffu - 8u ||
            (placement->pds_offset & 31u) || placement->pds_offset > 0xffffffffu - 68u ||
            (placement->object_offset & 15u) || placement->object_offset > 0xffffffffu - 68u)
            return SGX535_TASK_UNSUPPORTED;
        entry_offset = use_offset = placement->use_offset;
        pds_offset = placement->pds_offset;
        object_offset = placement->object_offset;
        break;
    default:
        return SGX535_TASK_INVALID;
    }
    if (r->version != (policy == BACKGROUND_WINDOW_MESH_POLICY
                           ? SGX535_BACKGROUND_WINDOW_MESH_VERSION
                       : policy == BACKGROUND_NORMALIZED_TILE16_POLICY
                           ? SGX535_BACKGROUND_NORMALIZED_TILE16_VERSION
                           : SGX535_BACKGROUND_VERSION) ||
        r->core_id != SGX535_ENGINE121_CORE_ID || r->revision != SGX535_ENGINE121_REVISION ||
        r->reserved[0] || r->reserved[1] ||
        (policy != BACKGROUND_WINDOW_MESH_POLICY &&
         (r->width != r->height || (r->width != 16 && r->width != 64))))
        return SGX535_TASK_UNSUPPORTED;
    memset(out, 0, sizeof(*out));
    out->version = r->version;
    out->core_id = r->core_id;
    out->revision = r->revision;
    out->width = r->width;
    out->height = r->height;
    out->packed_argb = r->packed_argb;
    image_layout(out, use_offset, entry_offset, pds_offset, 56, object_offset);
    sgx535_limm_compose(1, 0, r->packed_argb, 1, use);
    st32(out->bytes, use[0]);
    st32(out->bytes + 4, use[1]);
    /* Matched constant dispatch reads data0/1/8. Its bank/entry relocations
     * all patch data0; data1 and data2 remain zero. */
    st32(out->bytes + 32 + 8 * 4, 0x20);
    st32(out->bytes + 32 + 12 * 4, 0x07000345);
    st32(out->bytes + 32 + 13 * 4, 0xaf000000);
    st32(out->bytes + 96, 0xaf000000);
    st32(out->bytes + 112 + 4, 0x00030000);
    st32(out->bytes + 112 + 8, 0x0c000000);
    image_geometry(out);
    return SGX535_TASK_OK;
}

enum sgx535_task_status
sgx535_background_window_mesh_placed_seed(const struct sgx535_background_request *r,
                                          const struct sgx535_background_placement *placement,
                                          struct sgx535_background_image *out)
{
    if (!r || !placement || !out)
        return SGX535_TASK_INVALID;
    return construct(r, BACKGROUND_WINDOW_MESH_POLICY, placement, out);
}
enum sgx535_task_status
sgx535_background_window_mesh_layout_seed(const struct sgx535_background_request *r,
                                          uint32_t use_offset, struct sgx535_background_image *out)
{
    const struct sgx535_background_placement placement = {use_offset, 768u, 0};
    return sgx535_background_window_mesh_placed_seed(r, &placement, out);
}
static int binding_valid(const struct sgx535_background_binding *b)
{
    uint32_t i, j;
    if (!b->epoch || !b->parameter_storage_id || b->reserved || b->fragment_bank_index < 3 ||
        b->fragment_bank_index > 15 || b->pds_exec_base != 0x20000000 ||
        b->bif_3d_req_base != 0x30000000 || b->parameter_va != 0x30000000 ||
        b->parameter_bytes != 0x02000000)
        return 0;
    for (i = 0; i < SGX535_BACKGROUND_ROLES; ++i) {
        const struct sgx535_background_resource *r = &b->resources[i];
        uint64_t low = i == 0 ? 0x40000000u : i == 1 ? 0x20000000u : 0x32000000u;
        uint64_t high = i == 0 ? 0x50000000u : i == 1 ? 0x30000000u : 0x40000000u;
        if (r->role != i + 1 || !r->storage_id || r->storage_id == b->parameter_storage_id ||
            r->access != SGX535_TASK_ACCESS_READ || r->reserved[0] || r->reserved[1] ||
            r->allocation_bytes < 4096 || (r->allocation_bytes & 4095u) ||
            (r->gpu_va_bytes & 4095u) || r->gpu_va_bytes < low || r->gpu_va_bytes >= high ||
            r->allocation_bytes > high - r->gpu_va_bytes)
            return 0;
        for (j = 0; j < i; ++j) {
            const struct sgx535_background_resource *p = &b->resources[j];
            if (p->storage_id == r->storage_id ||
                (p->gpu_va_bytes < r->gpu_va_bytes + r->allocation_bytes &&
                 r->gpu_va_bytes < p->gpu_va_bytes + p->allocation_bytes))
                return 0;
        }
    }
    return 1;
}
static enum sgx535_task_status bind_image(const struct sgx535_background_binding *b,
                                          const struct sgx535_background_resource *target,
                                          struct sgx535_background_bound *work)
{
    struct sgx535_background_image *image = &work->image;
    struct sgx535_use_code_bank_input code;
    struct sgx535_pds_use_link_projection link;
    uint32_t i;
    if (!binding_valid(b))
        return SGX535_TASK_INVALID;
    if (target) {
        const uint64_t va = target->gpu_va_bytes, limit = 1ULL << 32;
        if (target->role != SGX535_BACKGROUND_TARGET || !target->storage_id ||
            target->storage_id == b->parameter_storage_id || va >= limit ||
            target->allocation_bytes > limit - va || target->reserved[0] || target->reserved[1] ||
            target->access != (SGX535_TASK_ACCESS_READ | SGX535_TASK_ACCESS_WRITE))
            return SGX535_TASK_INVALID;
        for (i = 0; i < SGX535_BACKGROUND_ROLES; ++i) {
            const struct sgx535_background_resource *owner = &b->resources[i];
            if (target->storage_id == owner->storage_id ||
                (va < owner->gpu_va_bytes + owner->allocation_bytes &&
                 owner->gpu_va_bytes < va + target->allocation_bytes))
                return SGX535_TASK_INVALID;
        }
    }
    code = (struct sgx535_use_code_bank_input){
        (uint32_t)b->resources[0].gpu_va_bytes, (uint32_t)b->resources[0].allocation_bytes,
        (uint32_t)b->resources[0].gpu_va_bytes + work->image.relocations[0].resource_offset,
        b->fragment_bank_index, 1};
    if (sgx535_use_code_bank_project(&code, &work->bank) != SGX535_USE_CODE_BANK_OK ||
        sgx535_pds_use_link_project(&code, &link) != SGX535_PDS_USE_LINK_OK)
        return SGX535_TASK_UNSUPPORTED;
    for (i = 0; i < image->section_count; ++i) {
        const struct sgx535_background_section *s = &image->sections[i];
        const struct sgx535_background_resource *owner = &b->resources[s->role - 1];
        if (s->resource_offset > owner->allocation_bytes ||
            s->byte_count > owner->allocation_bytes - s->resource_offset ||
            ((owner->gpu_va_bytes + s->resource_offset) & (s->alignment - 1)))
            return SGX535_TASK_INVALID;
    }
    for (i = 0; i < image->relocation_count; ++i) {
        const struct sgx535_background_reloc *rel = &image->relocations[i];
        const struct sgx535_background_section *s = &image->sections[rel->section];
        const struct sgx535_background_resource *owner =
            rel->role == SGX535_BACKGROUND_TARGET ? target : &b->resources[rel->role - 1];
        uint64_t va = owner->gpu_va_bytes + rel->resource_offset;
        uint32_t value;
        uint8_t *dst = work->image.bytes + s->byte_offset + rel->section_offset;
        if (rel->resource_offset > owner->allocation_bytes ||
            rel->span_bytes > owner->allocation_bytes - rel->resource_offset ||
            (va & (rel->alignment - 1)))
            return SGX535_TASK_INVALID;
        value = rel->kind == SGX535_BACKGROUND_OFFSET     ? (uint32_t)(va >> rel->right_shift)
                : rel->kind == SGX535_BACKGROUND_USE_BANK ? link.bank_selector_fields
                                                          : link.address_fields;
        st32(dst, (ld32(dst) & ~rel->mask) | (value & rel->mask));
    }
    memcpy(&work->binding, b, sizeof(*b));
    work->bgobjtag_word =
        0x02000000 | (uint32_t)((b->resources[2].gpu_va_bytes + image->sections[3].resource_offset -
                                 b->bif_3d_req_base) >>
                                4);
    work->bgobj_word = target ? 0x300 : 0x200;
    work->bgdepth_word = 0x3f800000;
    work->resolved_relocations = image->relocation_count;
    return SGX535_TASK_OK;
}

static enum sgx535_task_status bind_construct(const struct sgx535_background_request *r,
                                              const struct sgx535_background_image *image,
                                              const struct sgx535_background_binding *b,
                                              uint32_t policy,
                                              const struct sgx535_background_placement *placement,
                                              struct sgx535_background_bound *work)
{
    enum sgx535_task_status status = construct(r, policy, placement, &work->image);
    if (status != SGX535_TASK_OK)
        return status;
    if (POULSBACK_SELFCHECK && image && memcmp(image, &work->image, sizeof(*image)))
        return SGX535_TASK_INVALID;
    return bind_image(b, NULL, work);
}

static int bind_ranges_disjoint(const void *r, unsigned long bytes,
                                const struct sgx535_background_binding *b,
                                const struct sgx535_background_bound *out,
                                const struct sgx535_background_bound *work,
                                const struct sgx535_background_image *image)
{
    const struct {
        const void *address;
        unsigned long size;
    } range[] = {{r, bytes},
                 {b, sizeof(*b)},
                 {out, sizeof(*out)},
                 {work, sizeof(*work)},
                 {image, sizeof(*image)}};
    const unsigned count = image ? 5u : 4u;

    for (unsigned i = 0; i < count; i++) {
        if (!range[i].address)
            return 0;
        for (unsigned j = 0; POULSBACK_SELFCHECK && j < i; j++)
            if (overlap(range[i].address, range[i].size, range[j].address, range[j].size))
                return 0;
    }
    return 1;
}

uint32_t sgx535_background_stride_load_pitch(uint32_t width, uint32_t height)
{
    /* The background's vertex coordinates are (position + 1024) << 4 in 16-bit halves, so every
     * extent up to the 2048-pixel render maximum fits. */
    if (!width || !height || width > 2048 || height > 2048)
        return 0;
    return ((width + 31u) & ~31u) * 4u;
}

/* The sampled object (docs/internals/mesa/frames.md#raster-only-utility-frames): one point of
 * texture 0 per pixel, issued by the primary PDS program without USE iteration. The primary data
 * holds the texture's DOUTT0/1 at data 2 and 3 and DOUTT2 (the address) at data 10. The vertex
 * block holds, after its three PDS state words, one U/V pair per vertex: the top-left, top-right
 * and bottom-left corners of the render (U0 V0, U1 V0, U0 V1): two TSP words a vertex,
 * TSPDATASIZE 2. */
static void sampled_image(struct sgx535_background_image *image, uint32_t version, uint32_t width,
                          uint32_t height, uint32_t use_offset, uint32_t pds_offset,
                          uint32_t object_offset, const uint32_t words[3], const float uv[4])
{
    static const uint32_t primary_program[] = {0x07000365, 0x070418a2, 0x07042364, 0xaf000000};
    uint32_t f[4];
    memcpy(f, uv, sizeof(f));
    image->version = version;
    image->core_id = SGX535_ENGINE121_CORE_ID;
    image->revision = SGX535_ENGINE121_REVISION;
    image->width = width;
    image->height = height;
    image_layout(image, use_offset, use_offset, pds_offset, 64, object_offset);
    /* Copy the packed sample in pa0 to the pixel output and end. */
    st32(image->bytes, 0xa0000000);
    st32(image->bytes + 4, 0x28a50001);
    st32(image->bytes + 32, 0x00100000);
    st32(image->bytes + 36, 0x08000000);
    st32(image->bytes + 40, words[0]);
    st32(image->bytes + 44, words[1]);
    st32(image->bytes + 64, 0x20);
    st32(image->bytes + 68, 0x0c00f800);
    st32(image->bytes + 72, words[2]);
    for (unsigned i = 0; i < sizeof(primary_program) / sizeof(primary_program[0]); i++)
        st32(image->bytes + 80 + 4u * i, primary_program[i]);
    st32(image->bytes + 96, 0xaf000000);
    st32(image->bytes + 112 + 4, 0x22030001);
    st32(image->bytes + 112 + 8, 0x0c000000);
    st32(image->bytes + 112 + 0x0c, f[0]);
    st32(image->bytes + 112 + 0x10, f[2]);
    st32(image->bytes + 112 + 0x14, f[1]);
    st32(image->bytes + 112 + 0x18, f[2]);
    st32(image->bytes + 112 + 0x1c, f[0]);
    st32(image->bytes + 112 + 0x20, f[3]);
    image_geometry(image);
}

/* REQUEST (BYTES) is the caller's own request, checked to be disjoint from the outputs. With
 * TARGET, TARGET_RELOC puts its address into DOUTT2. */
static enum sgx535_task_status sampled_bind(
    const void *request, unsigned long bytes, const struct sgx535_background_sample_request *r,
    uint32_t version, const struct sgx535_background_resource *target,
    const struct sgx535_background_reloc *target_reloc, const struct sgx535_background_binding *b,
    struct sgx535_background_bound *out, struct sgx535_background_bound *work)
{
    if (!bind_ranges_disjoint(request, bytes, b, out, work, NULL) ||
        r->pds_offset > 0xffffffffu - 68u)
        return SGX535_TASK_INVALID;
    memset(work, 0, sizeof(*work));
    sampled_image(&work->image, version, r->width, r->height, r->use_offset, r->pds_offset,
                  r->object_offset, r->words, r->uv);
    if (target_reloc)
        work->image.relocations[work->image.relocation_count++] = *target_reloc;
    const enum sgx535_task_status status = bind_image(b, target, work);
    if (status == SGX535_TASK_OK)
        memcpy(out, work, sizeof(*out));
    return status;
}

enum sgx535_task_status
sgx535_background_stride_load_bind(const struct sgx535_background_stride_load_request *r,
                                   const struct sgx535_background_binding *b,
                                   struct sgx535_background_bound *out,
                                   struct sgx535_background_bound *work)
{
    if (!r)
        return SGX535_TASK_INVALID;
    const uint32_t texture_width = r->texture_width;
    const uint32_t pitch = sgx535_background_stride_load_pitch(texture_width, r->height);
    if (!pitch || !r->width || r->width > texture_width || r->pitch_bytes != pitch)
        return SGX535_TASK_UNSUPPORTED;
    /* Nearest, no mip clamp. The stride format derives its pitch from the logical extent, rounded
     * to 32 texels; the relocation supplies the address. U is exactly 1.0f when the texture is the
     * render's width. */
    const struct sgx535_background_sample_request sample = {
        .width = r->width,
        .height = r->height,
        .words = {0x001e0000, 0x6c000000u | ((texture_width - 1u) << 12) | (r->height - 1u), 0},
        .uv = {0.0f, (float)r->width / (float)texture_width, 0.0f, 1.0f},
        .use_offset = r->use_offset,
        .pds_offset = r->pds_offset,
        .object_offset = r->object_offset};
    const struct sgx535_background_reloc reloc = {SGX535_BACKGROUND_OFFSET,
                                                  1,
                                                  40,
                                                  SGX535_BACKGROUND_TARGET,
                                                  r->target_offset,
                                                  pitch * r->height,
                                                  4,
                                                  0xffffffffu,
                                                  0};
    return sampled_bind(r, sizeof(*r), &sample, SGX535_BACKGROUND_STRIDE_LOAD_VERSION, &r->target,
                        &reloc, b, out, work);
}

enum sgx535_task_status sgx535_background_sample_bind(
    const struct sgx535_background_sample_request *r, const struct sgx535_background_binding *b,
    struct sgx535_background_bound *out, struct sgx535_background_bound *work)
{
    if (!r || !r->width || !r->height || r->width > 2048 || r->height > 2048 || (r->words[2] & 3u))
        return r ? SGX535_TASK_UNSUPPORTED : SGX535_TASK_INVALID;
    enum sgx535_task_status st =
        sampled_bind(r, sizeof(*r), r, SGX535_BACKGROUND_SAMPLE_VERSION, NULL, NULL, b, out, work);
    /* Drawn under BGOBJTAG like a stride load's object: BGOBJ enables the tag. */
    if (st == SGX535_TASK_OK)
        out->bgobj_word = 0x300;
    return st;
}
enum sgx535_task_status sgx535_background_window_mesh_bind_placed(
    const struct sgx535_background_request *r, const struct sgx535_background_placement *placement,
    const struct sgx535_background_binding *b, struct sgx535_background_bound *work)
{
    if (!r || !placement || !b || !work)
        return SGX535_TASK_INVALID;
    memset(work, 0, sizeof(*work));
    return bind_construct(r, NULL, b, BACKGROUND_WINDOW_MESH_POLICY, placement, work);
}
enum sgx535_task_status sgx535_background_window_mesh_bind_placed_seed(
    const struct sgx535_background_request *r, const struct sgx535_background_image *image,
    const struct sgx535_background_binding *b, const struct sgx535_background_placement *placement,
    struct sgx535_background_bound *work)
{
    if (!r || !image || !b || !placement || !work)
        return SGX535_TASK_INVALID;
    memset(work, 0, sizeof(*work));
    return bind_construct(r, image, b, BACKGROUND_WINDOW_MESH_POLICY, placement, work);
}
enum sgx535_task_status sgx535_background_window_mesh_bind_layout_seed(
    const struct sgx535_background_request *r, const struct sgx535_background_image *image,
    const struct sgx535_background_binding *b, uint32_t use_offset,
    struct sgx535_background_bound *work)
{
    const struct sgx535_background_placement placement = {use_offset, 768u, 0};
    return sgx535_background_window_mesh_bind_placed_seed(r, image, b, &placement, work);
}
