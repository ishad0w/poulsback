// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The ledger dump of a published screen, shared by the loader fixture
 * (test_loader.c, on its stub DRM node) and the caps-dump device client
 * (test_caps_dump.c, on the device's node). */
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#include "test_ledger_dump.h"
#include "pipe/p_screen.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The advertised surface, one "ledger" line per item: every pipe_caps field,
 * every pipe_shader_caps field of the vertex and fragment stages, and every
 * (target, format, bind, samples) is_format_supported accepts, bind by single
 * bit. The format is fixed: readers of the loader fixture's output and of the
 * device client's dump (a capability table, a recorded screen) rely on it. */
enum field_kind {
    FIELD_BOOL,
    FIELD_INT,
    FIELD_UINT,
    FIELD_UINT16,
    FIELD_UINT64,
    FIELD_FLOAT,
    FIELD_BYTES
};
struct field {
    const char *name;
    size_t offset, size, align;
    enum field_kind kind;
};
#define FIELD(type, name)                                                                          \
    {#name, offsetof(type, name), sizeof(((type *)0)->name), __alignof__(((type *)0)->name),       \
     _Generic(((type *)0)->name,                                                                   \
         bool: FIELD_BOOL,                                                                         \
         int: FIELD_INT,                                                                           \
         unsigned: FIELD_UINT,                                                                     \
         uint16_t: FIELD_UINT16,                                                                   \
         uint64_t: FIELD_UINT64,                                                                   \
         float: FIELD_FLOAT,                                                                       \
         default: FIELD_BYTES)},
/* Every field of the two Mesa 26.3.3 structs in declaration order. The rows
 * tile the struct: dump_fields refuses a gap larger than alignment padding, so
 * a field a Mesa update adds in between fails the fixture. */
/* clang-format off */
#define PIPE_CAPS_FIELDS(X) \
    X(graphics) X(npot_textures) X(anisotropic_filter) X(occlusion_query) \
    X(query_time_elapsed) X(texture_shadow_map) X(texture_swizzle) X(texture_mirror_clamp) \
    X(blend_equation_separate) X(primitive_restart) X(primitive_restart_fixed_index) \
    X(indep_blend_enable) X(indep_blend_func) X(fs_coord_origin_upper_left) \
    X(fs_coord_origin_lower_left) X(fs_coord_pixel_center_half_integer) \
    X(fs_coord_pixel_center_integer) X(depth_clip_disable) X(depth_clip_disable_separate) \
    X(depth_clamp_enable) X(shader_stencil_export) X(vs_instanceid) \
    X(vertex_element_instance_divisor) X(fragment_color_clamped) \
    X(mixed_colorbuffer_formats) X(seamless_cube_map) X(seamless_cube_map_per_texture) \
    X(conditional_render) X(texture_barrier) X(stream_output_pause_resume) \
    X(tgsi_can_compact_constants) X(vertex_color_unclamped) X(vertex_color_clamped) \
    X(quads_follow_provoking_vertex_convention) X(user_vertex_buffers) \
    X(ignores_index_bounds) X(compute) X(start_instance) X(query_timestamp) X(texture_multisample) X(cube_map_array) \
    X(texture_buffer_objects) X(buffer_sampler_view_rgba_only) X(tgsi_texcoord) \
    X(query_pipeline_statistics) X(mixed_framebuffer_sizes) X(vs_layer_viewport) \
    X(texture_gather_sm5) X(buffer_map_persistent_coherent) X(fake_sw_msaa) \
    X(texture_query_lod) X(sample_shading) X(texture_gather_offsets) \
    X(vs_window_space_position) X(draw_indirect) X(fs_fine_derivative) X(uma) \
    X(conditional_render_inverted) X(sampler_view_target) X(clip_halfz) \
    X(polygon_offset_clamp) X(multisample_z_resolve) X(resource_from_user_memory) \
    X(resource_from_user_memory_compute_only) X(device_reset_status_query) \
    X(texture_float_linear) X(texture_half_float_linear) X(depth_bounds_test) \
    X(native_fp32_depth) X(texture_query_samples) X(force_persample_interp) \
    X(shareable_shaders) X(copy_between_compressed_and_plain_formats) X(clear_scissored) \
    X(clear_masked) X(draw_parameters) X(shader_pack_half_float) X(multi_draw_indirect) \
    X(multi_draw_indirect_params) X(multi_draw_indirect_partial_stride) \
    X(fs_position_is_sysval) X(fs_point_is_sysval) X(fs_face_is_integer_sysval) \
    X(invalidate_buffer) X(generate_mipmap) X(string_marker) X(surface_no_compress) \
    X(surface_reinterpret_blocks) X(compressed_surface_reinterpret_blocks_layered) \
    X(query_buffer_object) X(query_memory_info) X(framebuffer_no_attachment) \
    X(robust_buffer_access_behavior) X(cull_distance) X(shader_group_vote) \
    X(shader_array_components) X(stream_output_interleave_buffers) X(native_fence_fd) \
    X(glsl_tess_levels_as_inputs) X(legacy_math_rules) X(fp16) X(doubles) X(int64) \
    X(shader_clock) X(shader_realtime_clock) X(polygon_mode_fill_rectangle) \
    X(shader_ballot) X(tes_layer_viewport) X(can_bind_const_buffer_as_vertex) \
    X(allow_mapped_buffers_during_execution) X(post_depth_coverage) X(bindless_texture) \
    X(nir_samplers_as_deref) X(query_so_overflow) X(memobj) X(load_constbuf) \
    X(tile_raster_order) X(signed_vertex_buffer_offset) X(fence_signal) X(packed_uniforms) \
    X(conservative_raster_post_snap_triangles) \
    X(conservative_raster_post_snap_points_lines) X(conservative_raster_pre_snap_triangles) \
    X(conservative_raster_pre_snap_points_lines) X(conservative_raster_post_depth_coverage) \
    X(conservative_raster_inner_coverage) X(programmable_sample_locations) \
    X(texture_mirror_clamp_to_edge) X(surface_sample_count) X(image_atomic_float_add) \
    X(query_pipeline_statistics_single) X(dest_surface_srgb_control) \
    X(compute_grid_info_last_block) X(compute_shader_derivatives) X(image_load_formatted) \
    X(image_store_formatted) X(throttle) X(cl_gl_sharing) X(prefer_compute_for_multimedia) \
    X(fragment_shader_interlock) X(fbfetch_coherent) X(atomic_float_minmax) \
    X(fragment_shader_texture_lod) X(fragment_shader_derivatives) X(fragment_shader_depth) \
    X(texture_shadow_lod) \
    X(shader_samples_identical) X(image_atomic_inc_wrap) X(prefer_imm_arrays_as_constbuf) \
    X(gl_spirv) X(gl_spirv_variable_pointers) X(demote_to_helper_invocation) \
    X(tgsi_tg4_component_in_swizzle) X(flatshade) X(alpha_test) X(two_sided_color) \
    X(opencl_integer_functions) X(integer_multiply_32x16) X(frontend_noop) \
    X(nir_images_as_deref) X(packed_stream_output) X(viewport_transform_lowered) \
    X(psiz_clamped) X(viewport_swizzle) X(system_svm) X(viewport_mask) \
    X(alpha_to_coverage_dither_control) X(map_unsynchronized_thread_safe) \
    X(nir_atomics_as_deref) X(no_clip_on_copy_tex) \
    X(shader_atomic_int64) X(device_protected_surface) X(prefer_real_buffer_in_constbuf0) \
    X(gl_clamp) X(texrect) X(sampler_reduction_minmax) X(sampler_reduction_minmax_arb) \
    X(allow_dynamic_vao_fastpath) X(emulate_nonfixed_primitive_restart) \
    X(prefer_back_buffer_reuse) X(draw_vertex_state) X(prefer_pot_aligned_varyings) \
    X(sparse_texture_full_array_cube_mipmaps) X(query_sparse_texture_residency) \
    X(clamp_sparse_texture_lod) X(allow_draw_out_of_order) X(hardware_gl_select) \
    X(dithering) X(fbfetch_zs) X(timeline_semaphore_import) X(device_protected_context) \
    X(allow_glthread_buffer_subdata_opt) X(null_textures) \
    X(astc_void_extents_need_denorm_flush) X(validate_all_dirty_states) X(has_const_bw) \
    X(performance_monitor) X(texture_sampler_independent) X(astc_decode_mode) \
    X(shader_subgroup_quad_all_stages) X(call_finalize_nir_in_linker) X(mesh_shader) \
    X(representative_fragment_test) X(prefer_persp) X(blit_3d) \
    X(glsl_bindless_handles_are_32bit) X(polygon_stipple) \
    X(disable_custom_border_color_caching) X(needs_split_planar_samplers) X(accelerated) X(min_texel_offset) \
    X(max_texel_offset) X(min_texture_gather_offset) X(max_texture_gather_offset) \
    X(max_dual_source_render_targets) X(max_render_targets) X(max_texture_2d_size) \
    X(max_texture_3d_levels) X(max_texture_cube_levels) X(max_stream_output_buffers) \
    X(max_texture_array_layers) X(max_stream_output_separate_components) \
    X(max_stream_output_interleaved_components) X(glsl_feature_level) \
    X(glsl_feature_level_compatibility) X(essl_feature_level) \
    X(constant_buffer_offset_alignment) X(timer_resolution) X(min_map_buffer_alignment) \
    X(texture_buffer_offset_alignment) X(linear_image_pitch_alignment) \
    X(linear_image_base_address_alignment) X(texture_transfer_modes) \
    X(texture_border_color_quirk) X(max_texel_buffer_elements) X(max_viewports) \
    X(max_geometry_output_vertices) X(max_geometry_total_output_components) \
    X(max_texture_gather_components) X(max_vertex_streams) X(vendor_id) X(device_id) \
    X(video_memory) X(max_vertex_attrib_stride) X(max_shader_patch_varyings) \
    X(shader_buffer_offset_alignment) X(pci_group) X(pci_bus) X(pci_device) X(pci_function) \
    X(max_window_rectangles) X(viewport_subpixel_bits) X(rasterizer_subpixel_bits) \
    X(mixed_color_depth_bits) X(fbfetch) X(blend_equation_advanced) X(sparse_buffer_page_size) \
    X(max_combined_shader_output_resources) X(framebuffer_msaa_constraints) \
    X(context_priority_mask) X(constbuf0_flags) \
    X(max_conservative_raster_subpixel_precision_bias) X(max_gs_invocations) \
    X(max_shader_buffer_size) X(max_combined_shader_buffers) X(max_combined_image_uniforms) \
    X(max_combined_hw_atomic_counters) X(max_combined_hw_atomic_counter_buffers) \
    X(max_texture_upload_memory_budget) X(max_vertex_element_src_offset) X(max_varyings) \
    X(ignored_output_varyings) \
    X(dmabuf) X(clip_planes) X(max_vertex_buffers) X(gl_begin_end_buffer_size) \
    X(glsl_zero_init) X(max_texture_mb) X(supported_prim_modes) \
    X(supported_prim_modes_with_restart) X(max_sparse_texture_size) \
    X(max_sparse_3d_texture_size) X(max_sparse_array_texture_layers) \
    X(max_constant_buffer_size) X(query_timestamp_bits) X(shader_subgroup_size) \
    X(shader_subgroup_supported_stages) X(shader_subgroup_supported_features) \
    X(shader_pixel_local_storage_size) X(shader_pixel_local_storage_fast_size) X(multiview) \
    X(max_label_length) X(max_timeline_semaphore_difference) X(map_client_pointer) X(min_vma) X(max_vma) \
    X(hw_clear_buffer_sizes) X(device_type) X(vertex_input_alignment) X(endianness) X(point_size_fixed) \
    X(min_line_width) X(min_line_width_aa) X(max_line_width) X(max_line_width_aa) \
    X(line_width_granularity) X(min_point_size) X(min_point_size_aa) X(max_point_size) \
    X(max_point_size_aa) X(point_size_granularity) X(max_texture_anisotropy) \
    X(max_texture_lod_bias) X(min_conservative_raster_dilate) \
    X(max_conservative_raster_dilate) X(conservative_raster_dilate_granularity) X(mesh)

#define PIPE_SHADER_CAPS_FIELDS(X) \
    X(max_instructions) X(max_alu_instructions) X(max_tex_instructions) \
    X(max_tex_indirections) X(max_control_flow_depth) X(max_inputs) X(max_outputs) \
    X(max_const_buffer0_size) X(max_const_buffers) X(max_temps) X(max_texture_samplers) \
    X(max_sampler_views) X(max_shader_buffers) X(max_shader_images) \
    X(max_hw_atomic_counters) X(max_hw_atomic_counter_buffers) X(supported_irs) \
    X(cont_supported) X(indirect_temp_addr) X(indirect_const_addr) X(subroutines) \
    X(integers) X(integers_as_floats) X(int64_atomics) X(fp16) X(fp16_derivatives) \
    X(fp16_const_buffers) X(fp16_no_denorms) X(int16) X(glsl_16bit_consts) \
    X(glsl_16bit_load_dst) X(tgsi_sqrt_supported) X(tgsi_any_inout_decl_range)
/* clang-format on */

static const struct field caps_fields[] = {
#define X(name) FIELD(struct pipe_caps, name)
    PIPE_CAPS_FIELDS(X)
#undef X
};
static const struct field shader_caps_fields[] = {
#define X(name) FIELD(struct pipe_shader_caps, name)
    PIPE_SHADER_CAPS_FIELDS(X)
#undef X
};

/* The ledger's literal for a value: true/false, decimal, a float with its
 * shortest round-trip digits and an f, a struct as 0 or its bytes. */
static void literal(char *out, size_t size, const void *base, const struct field *f)
{
    const char *p = (const char *)base + f->offset;
    union {
        bool b;
        int i;
        unsigned u;
        uint16_t u16;
        uint64_t u64;
        float x;
    } v = {0};
    if (f->kind == FIELD_BYTES) {
        size_t i = 0;
        while (i < f->size && !p[i])
            i++;
        strcpy(out, i == f->size ? "0" : "0x");
        for (i = 0; i < f->size && out[1] == 'x'; i++)
            snprintf(out + 2 + 2 * i, 3, "%02x", (unsigned)(uint8_t)p[i]);
        return;
    }
    assert(f->size <= sizeof(v));
    memcpy(&v, p, f->size);
    switch (f->kind) {
    case FIELD_BOOL:
        snprintf(out, size, "%s", v.b ? "true" : "false");
        break;
    case FIELD_INT:
        snprintf(out, size, "%d", v.i);
        break;
    case FIELD_UINT:
        snprintf(out, size, "%u", v.u);
        break;
    case FIELD_UINT16:
        snprintf(out, size, "%u", (unsigned)v.u16);
        break;
    case FIELD_UINT64:
        snprintf(out, size, "%llu", (unsigned long long)v.u64);
        break;
    default:
        for (int digits = 1; digits <= 9; digits++) {
            snprintf(out, size, "%.*g", digits, (double)v.x);
            if (strtof(out, NULL) == v.x)
                break;
        }
        snprintf(out + strlen(out), size - strlen(out), "%s%s", strpbrk(out, ".en") ? "" : ".0",
                 "f");
    }
}

static void dump_fields(const char *prefix, const void *base, size_t bytes, size_t alignment,
                        const struct field *rows, size_t count)
{
    size_t end = 0;
    for (size_t i = 0; i < count; i++) {
        char value[2 * sizeof(struct pipe_mesh_caps) + 3];
        assert(rows[i].offset == (end + rows[i].align - 1) / rows[i].align * rows[i].align);
        end = rows[i].offset + rows[i].size;
        literal(value, sizeof(value), base, &rows[i]);
        printf("ledger %s%s %s\n", prefix, rows[i].name, value);
    }
    assert((end + alignment - 1) / alignment * alignment == bytes);
}

static void dump_formats(struct pipe_screen *screen)
{
    static const struct {
        enum pipe_texture_target target;
        const char *name;
    } targets[] = {{PIPE_BUFFER, "buffer"},
                   {PIPE_TEXTURE_1D, "texture-1d"},
                   {PIPE_TEXTURE_2D, "texture-2d"},
                   {PIPE_TEXTURE_RECT, "texture-rect"},
                   {PIPE_TEXTURE_CUBE, "texture-cube"},
                   {PIPE_TEXTURE_3D, "texture-3d"}};
    static const struct {
        unsigned bit;
        const char *name;
    } binds[] = {{PIPE_BIND_DEPTH_STENCIL, "depth-stencil"},
                 {PIPE_BIND_RENDER_TARGET, "render-target"},
                 {PIPE_BIND_BLENDABLE, "blendable"},
                 {PIPE_BIND_SAMPLER_VIEW, "sampler-view"},
                 {PIPE_BIND_VERTEX_BUFFER, "vertex-buffer"},
                 {PIPE_BIND_INDEX_BUFFER, "index-buffer"},
                 {PIPE_BIND_CONSTANT_BUFFER, "constant-buffer"},
                 {PIPE_BIND_DISPLAY_TARGET, "display-target"},
                 {PIPE_BIND_VERTEX_STATE, "vertex-state"},
                 {PIPE_BIND_SAMPLER_VIEW_SUBOPTIMAL, "sampler-view-suboptimal"},
                 {PIPE_BIND_STREAM_OUTPUT, "stream-output"},
                 {PIPE_BIND_CURSOR, "cursor"},
                 {PIPE_BIND_CUSTOM, "custom"},
                 {PIPE_BIND_GLOBAL, "global"},
                 {PIPE_BIND_SHADER_BUFFER, "shader-buffer"},
                 {PIPE_BIND_SHADER_IMAGE, "shader-image"},
                 {PIPE_BIND_OPENCL, "opencl"},
                 {PIPE_BIND_COMMAND_ARGS_BUFFER, "command-args-buffer"},
                 {PIPE_BIND_QUERY_BUFFER, "query-buffer"},
                 {PIPE_BIND_SCANOUT, "scanout"},
                 {PIPE_BIND_SHARED, "shared"},
                 {PIPE_BIND_LINEAR, "linear"},
                 {PIPE_BIND_PROTECTED, "protected"},
                 {PIPE_BIND_SAMPLER_REDUCTION_MINMAX, "sampler-reduction-minmax"},
                 {PIPE_BIND_PRIME_BLIT_DST, "prime-blit-dst"},
                 {PIPE_BIND_USE_FRONT_RENDERING, "use-front-rendering"},
                 {PIPE_BIND_CONST_BW, "const-bw"},
                 {PIPE_BIND_VIDEO_DECODE_DPB, "video-decode-dpb"},
                 {PIPE_BIND_VIDEO_ENCODE_DPB, "video-encode-dpb"}};
    for (unsigned samples = 0; samples <= 2; samples += 2)
        for (unsigned t = 0; t < ARRAY_SIZE(targets); t++)
            for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++)
                for (unsigned bit = 0; bit < 32; bit++) {
                    char unnamed[16];
                    const char *name = unnamed;
                    if (!screen->is_format_supported(screen, (enum pipe_format)f, targets[t].target,
                                                     samples, samples, 1u << bit))
                        continue;
                    snprintf(unnamed, sizeof(unnamed), "bit%u", bit);
                    for (unsigned b = 0; b < ARRAY_SIZE(binds); b++)
                        if (binds[b].bit == 1u << bit)
                            name = binds[b].name;
                    printf("ledger format %s %s %s %u\n", targets[t].name,
                           util_format_name((enum pipe_format)f), name, samples);
                }
}

void ledger_dump(struct pipe_screen *screen)
{
    static const struct {
        mesa_shader_stage stage;
        const char *prefix;
    } stages[] = {{MESA_SHADER_VERTEX, "shader-cap vertex "},
                  {MESA_SHADER_FRAGMENT, "shader-cap fragment "}};
    printf("ledger rows cap %zu shader-cap %zu formats %u\n", ARRAY_SIZE(caps_fields),
           ARRAY_SIZE(shader_caps_fields), PIPE_FORMAT_COUNT - 1);
    dump_fields("cap ", &screen->caps, sizeof(screen->caps), __alignof__(screen->caps), caps_fields,
                ARRAY_SIZE(caps_fields));
    for (unsigned s = 0; s < ARRAY_SIZE(stages); s++) {
        const struct pipe_shader_caps *caps = &screen->shader_caps[stages[s].stage];
        dump_fields(stages[s].prefix, caps, sizeof(*caps), __alignof__(*caps), shader_caps_fields,
                    ARRAY_SIZE(shader_caps_fields));
    }
    dump_formats(screen);
}
