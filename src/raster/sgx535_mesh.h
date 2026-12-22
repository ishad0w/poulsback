// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_MESH_H
#define SGX535_MESH_H
#include <stdbool.h>
#include "sgx535_background_object.h"
#include "sgx535_depth_clear.h"
#include "sgx535_normalized_color0_task.h"
#include "sgx535_single_sample.h"
#include "sgx535_vertex_dma.h"
#include "sgx535_vertex_use.h"
#include "sgx535_window_programs.h"

#define SGX535_WINDOW_MESH_VERSION 14u
/* Clip-space input: the same request, but each vertex's four position words are clip x, y, z, w,
 * any finite values. The MTE applies the window's viewport, clips (W may be zero or negative) and
 * culls (cull). The mask and the clear stay window-space draws. */
#define SGX535_WINDOW_MESH_CLIP_VERSION 17u
#define SGX535_WINDOW_MESH_PROFILE 13u
/* The background request of the single-sample ordered frames. */
#define SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION 6u
#define SGX535_WINDOW_MESH_MAX_VERTICES 4096u
#define SGX535_WINDOW_MESH_MAX_INDICES 12288u
#define SGX535_WINDOW_MESH_PDS_BYTES 768u
#define SGX535_WINDOW_MESH_VERTEX_USE_BYTES 80u
/* Two constant DMA sources and the three-field USE entry of the secondary upload. */
#define SGX535_WINDOW_MESH_RELOCS (SGX535_TASK_PACKET_RELOCS + 5u)
/* The background's USE code starts here or, after a longer foreground, at the foreground's end. */
#define SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES 1536u
#define SGX535_WINDOW_MESH_FRAGMENT_STORAGE_BYTES                                                  \
    ((((SGX535_NIR_MAX_WORDS * 4u + 31u) & ~31u) + 32u) > SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES    \
         ? (((SGX535_NIR_MAX_WORDS * 4u + 31u) & ~31u) + 32u)                                      \
         : SGX535_WINDOW_MESH_FRAGMENT_USE_BYTES)
/* missing_mesh_contracts of every window mesh: an opaque marker; only the
 * SGX535_DEPTH_WINDOW_MESH_F32_MISSING_LINKAGE bit an ordered view adds is read. */
#define SGX535_WINDOW_MESH_MISSING_ALL 31u

enum sgx535_window_fragment_io { SGX535_WINDOW_PRIMARY_COLOR = 0, SGX535_WINDOW_GENERIC0_F32 = 1 };

enum sgx535_window_mesh_order {
    SGX535_WINDOW_MESH_INDEXED = 1,
    /* I == V, V is a multiple of three and every index equals its ordinal, so the vertex limit
     * bounds the indices too. */
    SGX535_WINDOW_MESH_DEINDEXED = 2
};
/* The geometry holds positions only. */
#define SGX535_WINDOW_MESH_NO_INPUT 0u
/* The MTE's CULLMODE, the window-space winding it culls (in the target's
 * orientation, viewport y scale negative). Clip-space requests only: a
 * window-space request culls nothing and carries 0. */
enum sgx535_window_mesh_cull {
    SGX535_WINDOW_MESH_CULL_NONE = 0,
    SGX535_WINDOW_MESH_CULL_CW = 1,
    SGX535_WINDOW_MESH_CULL_CCW = 2
};
/* The position is window x, y, z and 1/W, or clip x, y, z, W for
 * SGX535_WINDOW_MESH_CLIP_VERSION. */
struct sgx535_window_mesh_vertex {
    uint32_t window_xyz_reciprocal_w[4], rgba[4];
};

/* Upper-left origin, half-pixel centres, bottom edge rule, all samples and the viewport
 * (w/2,-h/2,1/2)+(w/2,h/2,1/2) as raw words; anything else refuses. */
struct sgx535_window_mesh_window {
    uint32_t origin, half_pixel_center, bottom_edge_rule, sample_mask;
    uint32_t min_samples, reserved;
    uint32_t viewport_scale_f32[3], viewport_translate_f32[3];
};
struct sgx535_window_mesh_request {
    uint32_t version, profile, core_id, revision, width, height;
    uint32_t order, interpolation;
    struct sgx535_window_mesh_window window;
    const struct sgx535_window_mesh_vertex *vertices;
    const uint32_t *indices;
    uint32_t vertex_count, index_count;
    uint32_t reserved[3];
    /* Interpolation NO_INPUT selects the solid program, which reads exactly these
     * SGX535_WINDOW_SOLID_UNIFORMS words; the colour programs read none. SA0 is reserved, so
     * uniform i sits in SA i+1. */
    const uint32_t *uniforms;
    uint32_t uniform_word_count;
    uint32_t cull; /* enum sgx535_window_mesh_cull */
};
struct sgx535_window_mesh_storage {
    uint32_t foreground_vertex_bytes, mask_vertex_offset_bytes, vertex_bytes;
    uint32_t index_offset_bytes, foreground_index_offset_bytes;
    uint32_t foreground_index_bytes, index_bytes, bytes, allocation_bytes;
};
enum sgx535_window_mesh_source {
    SGX535_WINDOW_MESH_GEOMETRY = 0,
    SGX535_WINDOW_MESH_PDS,
    SGX535_WINDOW_MESH_VERTEX_USE,
    SGX535_WINDOW_MESH_FRAGMENT_USE,
    SGX535_WINDOW_MESH_SECONDARY_UPLOAD
};
struct sgx535_window_mesh_secondary_layout {
    uint32_t logical_uniform_words_used[4], logical_uniform_extent;
    uint32_t physical_sa_words, reserved_sa_words, uniform_sa_words;
    uint32_t literal_sa_words, sampler_state_sa_words;
    uint32_t secondary_resource_offset_bytes, secondary_program_bytes;
    uint32_t upload_resource_offset_bytes, upload_bytes, empty_use_offset_bytes;
};
struct sgx535_window_mesh_section {
    uint32_t kind, source, byte_offset, byte_count;
    uint32_t role, resource_byte_offset, alignment;
};
/* The geometry is separate storage of GEOMETRY.bytes; the PDS, USE and secondary images are here,
 * named by a section's source. */
struct sgx535_window_mesh_task {
    uint32_t version, profile, core_id, revision, width, height, stride_bytes;
    uint32_t order, interpolation, vertex_count, index_count;
    struct sgx535_window_mesh_window window;
    struct sgx535_window_mesh_storage geometry;
    struct sgx535_engine121_scene scene;
    uint32_t missing_mesh_contracts;
    uint32_t section_count, relocation_count, ta_stream_section, event_pds_section;
    struct sgx535_window_mesh_section sections[SGX535_TASK_PACKET_SECTIONS];
    struct sgx535_task_packet_reloc relocations[SGX535_WINDOW_MESH_RELOCS];
    struct sgx535_task_requirement requirements[SGX535_TASK_IMAGE_ROLES];
    struct sgx535_window_code fragment;
    uint32_t fragment_code_bytes, fragment_temp_words, dms_temp_allocation_bytes;
    uint32_t event_use_offset_bytes, fragment_use_extent_bytes;
    uint8_t pds[SGX535_WINDOW_MESH_PDS_BYTES];
    uint8_t vertex_use[SGX535_WINDOW_MESH_VERTEX_USE_BYTES];
    uint8_t fragment_use[SGX535_WINDOW_MESH_FRAGMENT_STORAGE_BYTES];
    struct sgx535_window_mesh_secondary_layout secondary;
    uint8_t secondary_upload[96u + 128u * 4u];
};
struct sgx535_window_mesh_binding {
    uint64_t epoch;
    struct sgx535_task_launch_role roles[SGX535_TASK_IMAGE_ROLES];
    uint32_t bank_index[2], reserved[2];
};
struct sgx535_window_mesh_bound {
    struct sgx535_window_mesh_task image;
    struct sgx535_window_mesh_binding binding;
    uint32_t bank_base[2], resolved_relocations;
    uint32_t ta_stream_va_bytes, event_pds_va_bytes;
    struct sgx535_task_launch_stage_plan stages[SGX535_TASK_LAUNCH_STAGE_COUNT];
};
struct sgx535_window_mesh_background_request {
    uint32_t version, packed_background_argb, reserved[2];
    struct sgx535_window_mesh_request foreground;
};
struct sgx535_window_mesh_background_image {
    uint32_t version;
    struct sgx535_window_mesh_task foreground;
    struct sgx535_background_image background;
};
struct sgx535_window_mesh_background_bound {
    struct sgx535_window_mesh_bound foreground;
    struct sgx535_background_bound background;
};
struct sgx535_window_mesh_workspace {
    /* Private snapshots; callers keep this workspace off the stack. */
    struct sgx535_window_mesh_binding bind_binding;
    struct sgx535_background_binding bind_background;
    struct sgx535_background_request bind_request;
    /* Outlives the nested foreground regeneration. */
    struct sgx535_window_mesh_background_request background_request;
    struct sgx535_window_mesh_request foreground_request;
    uint32_t uniforms[SGX535_FRAGMENT_UNIFORM_WORDS];
    uint32_t uniform_word_count;
    struct sgx535_normalized_color0_workspace seed;
    struct sgx535_normalized_pa0_workspace pa0_seed;
    struct sgx535_normalized_pa0_task pa0_task;
    struct sgx535_window_mesh_background_image result;
    struct sgx535_window_mesh_background_bound bound;
};

/* Fill the packet from trusted scratch. The vertex and index sections are layout alone (zero
 * bytes): the mesh writes its own geometry. */
enum sgx535_task_status
sgx535_normalized_color0_mask_mesh_template(uint32_t, uint32_t, struct sgx535_task_packet *,
                                            struct sgx535_normalized_color0_workspace *);
enum sgx535_task_status
sgx535_normalized_no_input_mask_mesh_template(const struct sgx535_task_packet *,
                                              struct sgx535_task_packet *,
                                              struct sgx535_normalized_color0_workspace *);
struct sgx535_window_mesh_fragment_layout {
    uint32_t code_bytes, event_offset_bytes, foreground_extent_bytes;
    uint32_t background_offset_bytes, clear_offset_bytes;
};
/* The placement of a program of so many words. Failure preserves the output. */
enum sgx535_task_status
sgx535_window_mesh_fragment_layout(uint32_t, struct sgx535_window_mesh_fragment_layout *);
/* A clip-space request's MTE state: its 16-word foreground record (the
 * largest one 16-byte state USE program emits), then the unchanged mask's.
 * The header's groups follow in bit order: ISP A, pixel PDS, viewport, output
 * selects, W clamp, MTE control, TEXSIZE and, in the generic F32 family,
 * TEXFLOAT. Region clip is the mask's and the clear's (0, 0), which every
 * foreground draw follows; the MTE keeps a group its record leaves out. */
#define SGX535_WINDOW_MESH_CLIP_MTE_BYTES 108u
#define SGX535_WINDOW_MESH_CLIP_MASK_MTE 64u
#define SGX535_WINDOW_MESH_CLIP_MTE_HEADER 0x5d41u
#define SGX535_WINDOW_MESH_CLIP_F32_MTE_HEADER 0xdd41u
/* The request of the single-sample ordered frames. */
#define SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION 4u
#define SGX535_DEPTH_WINDOW_MESH_SECTIONS 20u
#define SGX535_DEPTH_WINDOW_MESH_RELOCS 52u
#define SGX535_DEPTH_WINDOW_MESH_PDS_BYTES 1184u

struct sgx535_depth_window_mesh_request {
    /* no_depth 1: the frame has no depth attachment (single-sample ordered
     * frames only): every fragment passes and nothing is written. */
    uint32_t version, format, no_depth, reserved;
    struct sgx535_window_mesh_background_request scene;
};
enum sgx535_depth_window_mesh_source {
    SGX535_DEPTH_WINDOW_MESH_GEOMETRY = SGX535_WINDOW_MESH_GEOMETRY,
    SGX535_DEPTH_WINDOW_MESH_PDS = SGX535_WINDOW_MESH_PDS,
    SGX535_DEPTH_WINDOW_MESH_VERTEX_USE = SGX535_WINDOW_MESH_VERTEX_USE,
    SGX535_DEPTH_WINDOW_MESH_FRAGMENT_USE = SGX535_WINDOW_MESH_FRAGMENT_USE,
    SGX535_DEPTH_WINDOW_MESH_CLEAR_USE = 4,
    SGX535_DEPTH_WINDOW_MESH_SECONDARY_UPLOAD = 5
};
struct sgx535_depth_window_mesh_task {
    uint32_t version, section_count, relocation_count, ta_stream_section;
    uint32_t event_pds_section, reserved[2];
    /* The colour frame this one is composed from; the sections below name the live payload. */
    struct sgx535_window_mesh_background_image seed;
    struct sgx535_depth_preparation depth;
    struct sgx535_window_mesh_section sections[SGX535_DEPTH_WINDOW_MESH_SECTIONS + 1u];
    struct sgx535_task_packet_reloc relocations[SGX535_DEPTH_WINDOW_MESH_RELOCS + 5u];
    uint8_t pds[SGX535_DEPTH_WINDOW_MESH_PDS_BYTES], clear_use[8];
};
struct sgx535_depth_window_mesh_owner {
    uint64_t storage_id, gpu_va_bytes, allocation_bytes;
    uint32_t access, reserved;
};
struct sgx535_depth_window_mesh_binding {
    struct sgx535_window_mesh_binding scene;
    struct sgx535_background_binding background;
    struct sgx535_depth_window_mesh_owner depth;
};
struct sgx535_depth_window_mesh_bound {
    uint32_t version, resolved_relocations;
    uint32_t bank_base[2], ta_stream_va_bytes, event_pds_va_bytes;
    struct sgx535_depth_window_mesh_binding binding;
    struct sgx535_depth_window_mesh_task image;
    struct sgx535_background_bound background;
    /* A reset that must precede the raster stage; not one of these stages' actions. */
    struct sgx535_engine121_action required_isp_reset[2];
    uint32_t reset_actions, depth_base_words[SGX535_DEPTH_ADDRESS_PAIRS];
    struct sgx535_task_launch_stage_plan stages[SGX535_TASK_LAUNCH_STAGE_COUNT];
};
struct sgx535_depth_window_mesh_workspace {
    /* Private snapshots; this workspace must stay off the stack. */
    struct sgx535_depth_window_mesh_request bind_request;
    /* Conversion returns before the nested regeneration, whose snapshots must stay separate. */
    struct sgx535_depth_window_mesh_request single_source_request;
    struct sgx535_depth_window_mesh_request regenerate_request;
    struct sgx535_depth_window_mesh_binding bind_binding;
    struct sgx535_window_mesh_workspace mesh;
    struct sgx535_window_mesh_background_bound seed_bound;
    struct sgx535_depth_clear_packet clear;
    struct sgx535_depth_clear_workspace clear_work;
    struct sgx535_depth_window_mesh_task image;
    struct sgx535_depth_window_mesh_bound bound;
};

struct sgx535_depth_window_mesh_single_sample_request;
struct sgx535_depth_window_mesh_ordered;
struct sgx535_depth_window_mesh_ordered_bound;
struct sgx535_depth_window_mesh_ordered_group {
    uint32_t first_vertex, vertex_count, interpolation, profile;
    uint32_t fragment_section, vertex_pds_section, state_section, mte_section, ta_byte_offset;
    struct sgx535_window_mesh_window window;
    struct sgx535_single_sample_source samples;
    struct sgx535_single_sample_lowering lowering;
};
struct sgx535_depth_window_mesh_ordered_view {
    uint32_t group_count, vertex_count, section_count, relocation_count, byte_count;
    uint32_t ta_stream_section, event_pds_section, missing_mesh_contracts;
    const struct sgx535_depth_window_mesh_ordered_group *groups;
    /* Every section's source is 0, this object's one byte span; placements are relative to the
     * eight roles, never device addresses. */
    const struct sgx535_window_mesh_section *sections;
    const struct sgx535_task_packet_reloc *relocations;
    const uint8_t *bytes;
    struct sgx535_task_requirement requirements[SGX535_TASK_IMAGE_ROLES];
    struct sgx535_engine121_scene scene;
    struct sgx535_depth_preparation depth;
    struct sgx535_background_image background;
};
struct sgx535_depth_window_mesh_ordered_bind_sizes {
    uint32_t workspace_bytes, source_metadata_bytes, bound_metadata_bytes;
};
struct sgx535_depth_window_mesh_ordered_bound_view {
    const struct sgx535_depth_window_mesh_ordered_view *source;
    const uint8_t *bytes;
    uint32_t byte_count, metadata_bytes, resolved_relocations;
    uint32_t bank_base[2], ta_stream_va_bytes, event_pds_va_bytes;
    struct sgx535_depth_window_mesh_binding binding;
    struct sgx535_background_bound background;
    struct sgx535_engine121_action required_isp_reset[2];
    uint32_t reset_actions, depth_base_words[SGX535_DEPTH_ADDRESS_PAIRS];
    struct sgx535_task_launch_stage_plan stages[SGX535_TASK_LAUNCH_STAGE_COUNT];
};

/* An ordered frame: one mask/clear prefix, one foreground record per source in order, one terminate
 * and event. Each source has its own program, interpolation and sample record; target size,
 * background colour, depth format and no_depth must agree, or the frame refuses. Only deindexed
 * sources.
 *
 * Scratch is the caller's, of the size ordered_workspace gives, disjoint from every source and
 * output. The construction reads copies of the inputs made there. Failure preserves *out. An
 * oversized geometry or code bank refuses. */
int sgx535_depth_window_mesh_ordered_workspace(
    const struct sgx535_depth_window_mesh_single_sample_request *, uint32_t, uint32_t *);
int sgx535_depth_window_mesh_ordered_create(
    const struct sgx535_depth_window_mesh_single_sample_request *, uint32_t, bool f32,
    struct sgx535_depth_window_mesh_ordered **, void *, uint32_t);
const struct sgx535_depth_window_mesh_ordered_view *
sgx535_depth_window_mesh_ordered_view(const struct sgx535_depth_window_mesh_ordered *);
void sgx535_depth_window_mesh_ordered_destroy(struct sgx535_depth_window_mesh_ordered *);
/* Whether section I of a one-group ordered view belongs to its draw, i.e. a later group of an
 * ordered frame repeats it (vertices, indices, fragment program, vertex/fragment/state PDS, MTE
 * state, and with uniforms the static secondary program and the event USE), rather than to the
 * frame. The frame writer builds its draw templates from such views. */
bool sgx535_depth_window_mesh_ordered_draw_section(
    const struct sgx535_depth_window_mesh_ordered_view *, uint32_t i);

/* The marker of an object with the GENERIC0/F32 physical IO (create's F32 argument): the colour
 * travels as the four F32 components of TC0, not as COLOR0. View, bind and the bound owner follow
 * the object's IO class; the geometry is the same in both. */
#define SGX535_DEPTH_WINDOW_MESH_F32_MISSING_LINKAGE (1u << 31)
#define SGX535_DEPTH_WINDOW_MESH_F32_BIND_CPU_V1 1u

/* Numeric binding. The bound owner keeps a copy of the source and its own relocated bytes; the
 * sizes account for that copy and report the source allocation separately. Every owner extent,
 * relocation and source input is checked before *out is published. Failure preserves *out. */
int sgx535_depth_window_mesh_ordered_bind_sizes(
    const struct sgx535_depth_window_mesh_single_sample_request *, uint32_t,
    struct sgx535_depth_window_mesh_ordered_bind_sizes *);
int sgx535_depth_window_mesh_ordered_bind(
    const struct sgx535_depth_window_mesh_single_sample_request *, uint32_t,
    const struct sgx535_depth_window_mesh_ordered *,
    const struct sgx535_depth_window_mesh_binding *,
    struct sgx535_depth_window_mesh_ordered_bound **, void *, uint32_t);
const struct sgx535_depth_window_mesh_ordered_bound_view *
sgx535_depth_window_mesh_ordered_bound_view(const struct sgx535_depth_window_mesh_ordered_bound *);
void sgx535_depth_window_mesh_ordered_bound_destroy(
    struct sgx535_depth_window_mesh_ordered_bound *);

/* One complete scene with depth: fullscreen mask, clear to depth 1, the foreground mesh (LESS with
 * write, or ALWAYS without write for no_depth), terminate and event. The request is version 4,
 * D24S8, 1 to 2048 pixels on each axis, with the window of sgx535_window_mesh_window and a
 * single-sample record that must project. The depth owner is a separate READ|WRITE extent that must
 * not cross a 256 MiB boundary (ZLS takes the top four address bits once).
 *
 * All input, output, workspace and scratch spans must be disjoint. Scratch needs twice the exact
 * geometry byte count, for the disjoint source and result buffers. Failure preserves image, receipt
 * and geometry; scratch and workspace may change. Keep the workspace off the stack. */
struct sgx535_depth_window_mesh_single_sample_request {
    struct sgx535_depth_window_mesh_request mesh;
    struct sgx535_single_sample_source samples;
};
enum sgx535_task_status sgx535_depth_window_mesh_single_sample_build(
    const struct sgx535_depth_window_mesh_single_sample_request *, enum sgx535_window_fragment_io,
    struct sgx535_depth_window_mesh_task *, struct sgx535_single_sample_lowering *, uint8_t *,
    uint32_t, struct sgx535_depth_window_mesh_workspace *, uint8_t *, uint32_t);
#endif
