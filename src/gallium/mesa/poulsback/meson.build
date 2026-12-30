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
# No function's frame passes 64 KiB: a GL call may run on a musl thread's 128 KiB default stack.
poulsback_frames = '-Werror=frame-larger-than=65536'
# The driver's files are compiled as one piece when libgallium is linked
# (docs/development/building.md#the-driver-as-one-piece). The archive keeps plain code too, which
# the DDX and the VA driver link. Not with Mesa's build-tests: many fixtures replace functions of the
# driver by name (--wrap), and a call that is inlined passes by that.
poulsback_one_piece = []
poulsback_one_piece_link = []
if cc.get_id() == 'gcc' and not get_option('build-tests')
  poulsback_one_piece = ['-flto=auto', '-ffat-lto-objects']
  poulsback_one_piece_link = ['-flto=auto', poulsback_frames]
endif
poulsback_sources = [
  'poulsback_winsys.c',
  'poulsback_screen.c',
  'poulsback_image.c',
  'poulsback_engine.c',
  'raster/poulsback_frame.c',
  'poulsback_context.c',
  'poulsback_context_state.c',
  'poulsback_context_frame.c',
  'poulsback_context_swap_depth.c',
  'poulsback_context_slice.c',
  'poulsback_context_wide.c',
  'poulsback_nir.c',
  'poulsback_surface.c',
  'poulsback_sampler.c',
  'poulsback_resource.c',
  'poulsback_slab.c',
  'poulsback_vertex.c',
  'poulsback_fence.c',
  'poulsback_lost.c',
  'poulsback_metrics.c',
  'poulsback_fragment.c',
  'poulsback_extensions.c',
  'poulsback_context_objects.c',
  'poulsback_context_textures.c',
  'raster/poulsback_frame_gpu.c',
  'poulsback_texture.c',
  'compiler/vertex.c',
  'compiler/vertex_nir_adapter.c',
  'compiler/vertex_texture.c',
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
  'raster/sgx535_window_programs.c',
  'raster/sgx535_scene.c',
  'raster/sgx535_isp_words.c',
  'raster/sgx535_texture_layout.c',
  'compiler/use_encode.c',
  'compiler/fs_emit.c',
  'compiler/fs_epilogue.c',
  'compiler/fs_flow.c',
  'raster/sgx535_render.c',
  'raster/poulsback_video_draw.c',
  'compiler/fs_nir.c',
  'raster/sgx535_texture_words.c',
  'raster/sgx535_pixel_pds.c',
  'raster/sgx535_mte_state.c',
  'poulsback_context_query.c',
]
libpoulsback = static_library(
  'poulsback', poulsback_sources,
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
  c_args : [poulsback_selfcheck, poulsback_frames] + poulsback_one_piece,
  dependencies : [dep_libdrm, dep_thread, idep_nir_headers],
)
driver_poulsback = declare_dependency(
  compile_args : '-DGALLIUM_POULSBACK',
  link_with : libpoulsback,
  link_args : poulsback_one_piece_link,
  dependencies : [dep_libdrm, dep_thread, idep_nir],
)
subdir('tests')
# The fixtures once more under AddressSanitizer, with a driver of their own; the rest of Mesa stays
# as it is. tests-asan is a second copy of tests, since meson enters a directory only once;
# tools/quality.py stages it.
if import('fs').is_dir('tests-asan')
  poulsback_selfcheck = [poulsback_selfcheck, '-fsanitize=address', '-fno-omit-frame-pointer']
  libpoulsback = static_library(
    'poulsback-asan', poulsback_sources,
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    c_args : poulsback_selfcheck,
    dependencies : [dep_libdrm, dep_thread, idep_nir_headers],
  )
  dep_thread_plain = dep_thread
  dep_thread = declare_dependency(dependencies : dep_thread, link_args : '-fsanitize=address')
  subdir('tests-asan')
  dep_thread = dep_thread_plain
endif
