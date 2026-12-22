# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# The poulsback Gallium driver (docs/internals/mesa/index.md); its host fixtures are in tests/.
# The driver's re-verification of its own data (raster/poulsback_selfcheck.h) is off in a release
# build; -Dpoulsback-selfcheck=true builds the self-check driver. Every fixture compiles in the
# driver's mode.
poulsback_selfcheck = '-DPOULSBACK_SELFCHECK=0'
if get_option('poulsback-selfcheck')
  poulsback_selfcheck = '-DPOULSBACK_SELFCHECK=1'
endif
inc_poulsback = include_directories('.', 'compiler', 'raster', 'uapi')
libpoulsback = static_library(
  'poulsback', ['poulsback_winsys.c', 'poulsback_screen.c', 'poulsback_image.c',
               'poulsback_scene_samples.c',
               'poulsback_engine.c',
               'raster/poulsback_frame.c',
               'poulsback_context.c', 'poulsback_context_state.c',
               'poulsback_context_frame.c',
               'poulsback_context_slice.c', 'poulsback_context_wide.c',
               'poulsback_nir.c',
               'poulsback_surface.c', 'poulsback_sampler.c',
               'poulsback_resource.c',
               'poulsback_slab.c', 'poulsback_vertex.c',
               'poulsback_fence.c', 'poulsback_lost.c', 'poulsback_metrics.c',
               'poulsback_fragment.c', 'poulsback_extensions.c',
               'poulsback_context_objects.c',
               'poulsback_context_textures.c',
               'raster/poulsback_frame_gpu.c',
               'poulsback_texture.c',
               'compiler/vertex.c', 'compiler/vertex_nir_adapter.c',
               'compiler/vertex_texture.c',
               'raster/sgx535_task_packet.c',
               'raster/sgx535_draw_mask.c',
               'raster/sgx535_background_object.c',
               'raster/sgx535_engine121.c',
               'raster/sgx535_pbe_state.c',
               'raster/sgx535_pixel_event.c',
               'compiler/sgx535_vertex_dma.c',
               'compiler/sgx535_vertex_pds.c',
               'compiler/sgx535_vertex_use.c',
               'compiler/sgx535_pds_use_link.c',
               'compiler/sgx535_use_code_bank.c',
               'raster/sgx535_varying_packet.c',
               'raster/sgx535_window_programs.c',
               'raster/sgx535_normalized_color0_task.c',
               'raster/sgx535_mesh.c',
               'raster/sgx535_depth_state.c', 'raster/sgx535_depth_clear.c',
               'raster/sgx535_isp_words.c',
               'raster/sgx535_texture_layout.c',
               'compiler/use_encode.c', 'compiler/fs_emit.c', 'compiler/fs_epilogue.c',
               'compiler/fs_flow.c',
               'raster/sgx535_render.c',
               'raster/poulsback_video_draw.c',
               'compiler/fs_nir.c',
               'raster/sgx535_texture_words.c',
               'raster/sgx535_pixel_pds.c',
               'raster/sgx535_mte_state.c',
               'poulsback_context_query.c'],
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
  # No function's frame passes 64 KiB: a GL call may run on a musl thread's 128 KiB default stack.
  c_args : [poulsback_selfcheck, '-Werror=frame-larger-than=65536'],
  dependencies : [dep_libdrm, dep_thread, idep_nir_headers],
)
driver_poulsback = declare_dependency(
  compile_args : '-DGALLIUM_POULSBACK',
  link_with : libpoulsback,
  dependencies : [dep_libdrm, dep_thread, idep_nir],
)
subdir('tests')
