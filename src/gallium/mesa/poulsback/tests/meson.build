# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# The Gallium driver's host fixtures (docs/development/tests.md). Every fixture compiles in
# libpoulsback's mode (poulsback_selfcheck).
# These two are never under AddressSanitizer: the first one's instructions are counted, and the
# quality gates run the second one.
if with_tests
  # Plain draws through a GL context over the modelled kernel; tools/draw_price.py counts their
  # instructions.
  poulsback_draw_price_test = executable(
    'poulsback-draw-price', ['test_draw_price.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_ws_render_draw_gpu,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-draw-price', poulsback_draw_price_test, suite : 'poulsback')

  # The fragment backend against NIR on one supplied GLSL pair.
  # Fixture contract and arguments: tests/unit/test_fs_nir.cpp.
  poulsback_fs_nir_check = executable(
    'poulsback-fs-nir', ['test_fs_nir.cpp', 'sgx535_use_sim.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium,
                           inc_gallium_aux, inc_poulsback],
    dependencies : [dep_clock, dep_thread, dep_libdrm, idep_getopt,
                    idep_mesautil, idep_nir_headers, idep_xmlconfig],
    link_with : [libglsl_standalone, libpoulsback, libgallium], # --link-verdict: create_vs's
    c_args : [poulsback_selfcheck],
    cpp_args : [poulsback_selfcheck],
  )
endif
# With -Dpoulsback-asan-fixtures=true all others, and the driver that they link, are under
# AddressSanitizer; the rest of Mesa stays as it is. dep_thread, which every fixture links, brings
# the runtime.
poulsback_dep_thread = dep_thread
if get_option('poulsback-asan-fixtures')
  poulsback_selfcheck = [poulsback_selfcheck, '-fsanitize=address', '-fno-omit-frame-pointer']
  libpoulsback = static_library(
    'poulsback-asan', poulsback_sources,
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    c_args : poulsback_selfcheck,
    dependencies : [dep_libdrm, dep_thread, idep_nir_headers],
  )
  dep_thread = declare_dependency(dependencies : dep_thread, link_args : '-fsanitize=address')
endif
# The release build runs these two fixtures against the locked Mesa (packaging/tools/build-mesa.sh,
# build-tests off), so they are declared whatever the option says.
if with_glvnd and host_machine.cpu_family() == 'x86'
  poulsback_glvnd_patch_test = executable(
    'poulsback-glvnd-patch', 'test_glvnd_patch.c',
    include_directories : [inc_include, inc_src, inc_mesa, inc_poulsback],
    link_with : [libglapi],
    dependencies : [dep_thread, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-glvnd-patch', poulsback_glvnd_patch_test, suite : 'poulsback')
endif
# The published screen and its ledger dump (test_ledger_dump.c, whose field list tiles
# the locked Mesa's pipe_caps and pipe_shader_caps).
poulsback_loader_test = executable(
  'poulsback-loader-refusal', ['test_loader.c', 'test_ledger_dump.c'],
  include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
  link_with : [libpoulsback, libmesa, libglapi, libgallium],
  dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
  c_args : [poulsback_selfcheck],
)
test('poulsback-loader-refusal', poulsback_loader_test, suite : 'poulsback')
# The rest build with Mesa's build-tests option (make test, make check, CI; build-mesa.sh builds and
# runs those that its profile counts).
if with_tests
  poulsback_private_mip_test = executable(
    'poulsback-private-mip', ['test_private_mip.c', 'sgx535_use_sim.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_rename,--wrap=poulsback_metrics_shadow_copy,--wrap=poulsback_frame_end,--wrap=poulsback_context_utility_sample',
                 '-Wl,--wrap=poulsback_fragment_draw,--wrap=poulsback_fragment_create_slice,--wrap=sgx535_texture_words',
                 '-Wl,--wrap=poulsback_ws_completed_seen'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-private-mip', poulsback_private_mip_test, suite : 'poulsback')
  poulsback_texture_test = executable(
    'poulsback-texture', 'test_texture.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-texture', poulsback_texture_test, suite : 'poulsback')
  # Includes poulsback_resource.c for the conversions of a Z16 resource's CPU map.
  poulsback_depth16_test = executable(
    'poulsback-depth16', 'test_depth16.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-depth16', poulsback_depth16_test, suite : 'poulsback')
  poulsback_fence_test = executable(
    'poulsback-fence-callbacks', ['test_fence.c', '../poulsback_fence.c', '../poulsback_lost.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-fence-callbacks', poulsback_fence_test, suite : 'poulsback')
  poulsback_lost_test = executable(
    'poulsback-lost', ['test_lost.c', '../poulsback_lost.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_poulsback],
    # p_state.h includes the generated util/format/u_format_gen.h
    dependencies : [dep_thread, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-lost', poulsback_lost_test, suite : 'poulsback')
  poulsback_query_test = executable(
    'poulsback-query', 'test_query.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_query'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-query', poulsback_query_test, suite : 'poulsback')
  # Indexed uniform reads as selects (nir_uniform_selects.h) against Mesa's constant evaluator.
  poulsback_shader_indices_test = executable(
    'poulsback-shader-indices', 'test_shader_indices.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-shader-indices', poulsback_shader_indices_test, suite : 'poulsback')
  poulsback_extensions_test = executable(
    'poulsback-extensions', ['test_extensions.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-extensions', poulsback_extensions_test, args : files('../gl-extensions.json'),
       suite : 'poulsback')
  # Includes poulsback_engine.c; its waits on a modelled syncobj and sync-file.
  poulsback_engine_wait_test = executable(
    'poulsback-engine-wait', 'test_engine_wait.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=drmIoctl,--wrap=ioctl,--wrap=poulsback_frame_extent,--wrap=poulsback_frame_end',
                 '-Wl,--wrap=poulsback_frame_end_copy,--wrap=poulsback_frame_continuation'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-engine-wait', poulsback_engine_wait_test, suite : 'poulsback')
  # Includes poulsback_engine.c: the CODE reclaim between the engines of one file.
  poulsback_code_ledger_test = executable(
    'poulsback-code-ledger', 'test_code_ledger.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=drmIoctl,--wrap=ioctl'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-code-ledger', poulsback_code_ledger_test, suite : 'poulsback')
  poulsback_image_buffers_test = executable(
    'poulsback-image-buffers', 'test_image_buffers.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_metrics_refused'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-image-buffers', poulsback_image_buffers_test, suite : 'poulsback')
  poulsback_metrics_test = executable(
    'poulsback-metrics', 'test_metrics.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_poulsback],
    dependencies : [dep_thread],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-metrics', poulsback_metrics_test, suite : 'poulsback')
  poulsback_frame_test = executable(
    'poulsback-frame-writer', 'test_frame.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-frame-writer', poulsback_frame_test, suite : 'poulsback')
  poulsback_slab_test = executable(
    'poulsback-slab', ['test_slab.c', '../poulsback_slab.c'],
    include_directories : [inc_poulsback],
    dependencies : [dep_thread],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-slab', poulsback_slab_test, suite : 'poulsback')
  poulsback_surface_sampler_test = executable(
    'poulsback-surface-sampler-callbacks',
    ['test_surface_sampler.c', '../poulsback_surface.c', '../poulsback_sampler.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_thread, idep_mesautil, idep_xmlconfig],
    link_with : libgallium,
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-surface-sampler-callbacks', poulsback_surface_sampler_test, suite : 'poulsback')
  # The device client of the screen dump: the loader fixture's ledger dump of the screen on the
  # device's own DRM node (test_caps_dump.c); run on the device, never by meson test.
  poulsback_caps_dump = executable(
    'poulsback-caps-dump', ['test_caps_dump.c', 'test_ledger_dump.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )

  poulsback_vertex_elements_test = executable(
    'poulsback-vertex-elements', 'test_vertex_elements.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-vertex-elements', poulsback_vertex_elements_test, suite : 'poulsback')

  poulsback_vertex_upload_test = executable(
    'poulsback-vertex-upload', 'test_vertex_upload.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_engine_discard,--wrap=poulsback_engine_destroy,--wrap=poulsback_engine_draws',
                 '-Wl,--wrap=poulsback_engine_witnesses_done,--wrap=poulsback_engine_idle'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-vertex-upload', poulsback_vertex_upload_test, suite : 'poulsback')
  test('poulsback-vertex-upload-destroy', poulsback_vertex_upload_test, args : ['destroy'],
       suite : 'poulsback')
  test('poulsback-vertex-upload-stream', poulsback_vertex_upload_test, args : ['stream'],
       suite : 'poulsback')
  test('poulsback-vertex-upload-error-fence', poulsback_vertex_upload_test, args : ['failed-fence'],
       suite : 'poulsback')
  test('poulsback-vertex-upload-contexts', poulsback_vertex_upload_test, args : ['contexts'],
       suite : 'poulsback')

  poulsback_viewport_mask_test = executable(
    'poulsback-viewport-mask', 'test_viewport_mask.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_resource_damage,--wrap=poulsback_metrics_region_declined,--wrap=poulsback_metrics_mask,--wrap=poulsback_context_image_job,--wrap=poulsback_context_reclaim'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-viewport-mask', poulsback_viewport_mask_test, suite : 'poulsback')

  # Includes poulsback_vertex.c; the primitives its index plan emits, read back from fake BOs.
  poulsback_vertex_primitives_test = executable(
    'poulsback-vertex-primitives', 'test_vertex_primitives.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-vertex-primitives', poulsback_vertex_primitives_test, suite : 'poulsback')

  # Includes poulsback_vertex.c; a flat draw's verdict, list and gathered rows kept over buffers
  # that keep their write counts (poulsback_flat_cache), checked against the draw without them.
  poulsback_flat_cache_test = executable(
    'poulsback-flat-cache', 'test_flat_cache.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-flat-cache', poulsback_flat_cache_test, suite : 'poulsback')

  # Includes poulsback_context.c to reach its bound-state check.
  poulsback_raster_state_test = executable(
    'poulsback-raster-state', 'test_raster_state.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-raster-state', poulsback_raster_state_test, suite : 'poulsback')
  # Includes poulsback_vertex.c and poulsback_context.c: one call's sub-draws as runs (gpu_draw),
  # and the calls of one state generation as one call (draw).
  poulsback_draw_runs_test = executable(
    'poulsback-draw-runs', 'test_draw_runs.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-draw-runs', poulsback_draw_runs_test, suite : 'poulsback')
  poulsback_frame_gpu_test = executable(
    'poulsback-frame-gpu', 'test_frame_gpu.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-frame-gpu', poulsback_frame_gpu_test, suite : 'poulsback')
  poulsback_blitter_shaders_test = executable(
    'poulsback-blitter-shaders', 'test_blitter_fs.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_witness,--wrap=poulsback_metrics_loop_unwitnessed'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-blitter-shaders', poulsback_blitter_shaders_test, suite : 'poulsback', timeout : 120)
  # Includes poulsback_fragment.c to count its searches and compiles and to refuse one.
  poulsback_fragment_bodies_test = executable(
    'poulsback-fragment-bodies', 'test_fragment_bodies.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-fragment-bodies', poulsback_fragment_bodies_test, suite : 'poulsback')
  # Includes poulsback_context_state.c to reach which depth blits take the packed copy.
  poulsback_depth_copy_test = executable(
    'poulsback-depth-copy', 'test_depth_copy.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-depth-copy', poulsback_depth_copy_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach the stipple variant and its pattern texture; the
  # resource layer's current image and rename are wrapped by the fixture's storage model.
  poulsback_polygon_stipple_test = executable(
    'poulsback-polygon-stipple', 'test_polygon_stipple.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_resource_current_image,--wrap=poulsback_resource_texture_rename,--wrap=poulsback_resource_depth_history'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-polygon-stipple', poulsback_polygon_stipple_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach gpu_fragment_bind: the key's keep_tag under an active
  # occlusion query and the words of the masked draw; the draw calls and the open frame are wrapped.
  poulsback_query_mask_test = executable(
    'poulsback-query-mask', 'test_query_mask.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_open_frame,--wrap=poulsback_fragment_draw,--wrap=poulsback_fragment_draw_depth_sink'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-query-mask', poulsback_query_mask_test, suite : 'poulsback')
  poulsback_fanout_test = executable(
    'poulsback-fanout', 'test_fanout.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_context_flush_frame,--wrap=poulsback_ws_render_destroy,--wrap=poulsback_ws_render_has_2d,--wrap=poulsback_resource_texture,--wrap=poulsback_resource_layout,--wrap=poulsback_metrics_skipped,--wrap=poulsback_vertex_shader_position_input,--wrap=poulsback_vertex_shader_position_passed,--wrap=poulsback_resource_depth_writes,--wrap=poulsback_resource_texture_move,--wrap=poulsback_resource_target'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-fanout', poulsback_fanout_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach gpu_fragment_bind and the sprite variants: the ISPA object
  # of a point sprite by its coordinate origin, the units GL_COORD_REPLACE replaces and their
  # variant (made calls counted); the open frame is wrapped.
  poulsback_point_sprite_test = executable(
    'poulsback-point-sprite', 'test_point_sprite.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_open_frame,--wrap=poulsback_nir_sprite_fragment'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-point-sprite', poulsback_point_sprite_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach gpu_fragment_bind: the FLATSHADE field of each colour slot
  # (primary, secondary, back colours) and of a generic varying for a smooth and a flat draw, also
  # under vertex programs whose varying is or is not the same on every vertex (ifs, loops, partial
  # and overwritten stores) and under polygon modes and face pairs; the open frame is wrapped.
  poulsback_two_sided_flat_test = executable(
    'poulsback-two-sided-flat', 'test_two_sided_flat.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_open_frame'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-two-sided-flat', poulsback_two_sided_flat_test, suite : 'poulsback')
  # The inputs a flat draw takes from each primitive's provoking vertex, over programs with the
  # dataflow of Mesa's fixed-function vertex programs and GLSL shapes that share a colour input with
  # another output.
  poulsback_flat_inputs_test = executable(
    'poulsback-flat-inputs', 'test_flat_inputs.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-flat-inputs', poulsback_flat_inputs_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach gpu_fragment_bind: the key's stencil_pt for a stencil
  # write under a draw mask smaller than the target and the words of that draw; the fragment draw
  # call and the open frame and the backend's link (a status it returns for a draw with the variant)
  # are wrapped.
  poulsback_stencil_scissor_test = executable(
    'poulsback-stencil-scissor', 'test_stencil_scissor.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_open_frame,--wrap=poulsback_fragment_draw,--wrap=sgx535_fs_link'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-stencil-scissor', poulsback_stencil_scissor_test, suite : 'poulsback')
  # Includes poulsback_context.c to reach gpu_fragment_bind: the viewport words and ISPB of a draw
  # with a polygon offset; the open frame is wrapped.
  poulsback_polygon_offset_test = executable(
    'poulsback-polygon-offset', 'test_polygon_offset.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_ws_render_open_frame'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-polygon-offset', poulsback_polygon_offset_test, suite : 'poulsback')
  # Includes poulsback_context_textures.c to reach the open frame's room for a new texture; the
  # frame's draws and the images' sizes are the fixture's.
  poulsback_frame_textures_test = executable(
    'poulsback-frame-textures', 'test_frame_textures.c',
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-frame-textures', poulsback_frame_textures_test, suite : 'poulsback')
  # 32x32 square twiddled mipmap-tail coalescing (L_16..L_1 in one job) and USSE box-shader check.
  poulsback_mipmap_tail_test = executable(
    'poulsback-mipmap-tail', ['test_mipmap_tail.c', 'sgx535_use_sim.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_with : [libpoulsback, libgallium],
    link_args : ['-Wl,--wrap=poulsback_frame_end,--wrap=poulsback_frame_draw_gpu,--wrap=util_blitter_blit_generic,--wrap=poulsback_context_operation_prepare'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-mipmap-tail', poulsback_mipmap_tail_test, suite : 'poulsback')

  # GL contexts on the published screen over the capability table's kernel, against Mesa's on-disk
  # cache of linked programs in a directory of its own.
  poulsback_disk_cache_test = executable(
    'poulsback-disk-cache', ['test_disk_cache.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=build_id_find_nhdr_for_addr,--wrap=geteuid'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-disk-cache', poulsback_disk_cache_test, suite : 'poulsback')
  # GL contexts on the published screen, one that lives through changes of state against new ones.
  poulsback_texture_units_test = executable(
    'poulsback-texture-units', ['test_texture_units.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  # Up to 30 s, meson's own limit, on a loaded machine or under gcov.
  test('poulsback-texture-units', poulsback_texture_units_test, suite : 'poulsback', timeout : 120)

  # A GL context as above: an ARB vertex program object loaded more than once.
  poulsback_program_reload_test = executable(
    'poulsback-program-reload', ['test_program_reload.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-program-reload', poulsback_program_reload_test, suite : 'poulsback')

  # A GL context as above, of OpenGL ES 2: what a program is promised.
  poulsback_es2_test = executable(
    'poulsback-es2', ['test_es2.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-es2', poulsback_es2_test, suite : 'poulsback')

  # A GL context as above: LIT's power of ARB programs and the fixed function.
  poulsback_lit_test = executable(
    'poulsback-lit', ['test_lit.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-lit', poulsback_lit_test, suite : 'poulsback')

  # A GL context as above: a draw's rows leave Mesa's stream uploader alone.
  poulsback_row_uploads_test = executable(
    'poulsback-row-uploads', ['test_row_uploads.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=u_upload_alloc_ref'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-row-uploads', poulsback_row_uploads_test, suite : 'poulsback')

  # A GL context as above: uploads that Mesa converts, into mip chains and a volume.
  poulsback_texture_uploads_test = executable(
    'poulsback-texture-uploads', ['test_texture_uploads.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-texture-uploads', poulsback_texture_uploads_test, suite : 'poulsback')

  # A GL context as above: the kind of memory of textures and their copies.
  poulsback_texture_memory_test = executable(
    'poulsback-texture-memory', ['test_texture_memory.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_ws_image_cpu_begin,--wrap=poulsback_ws_image_cpu_end,--wrap=poulsback_ws_render_submit_engine,--wrap=poulsback_ws_render_copy,--wrap=poulsback_ws_render_publication_prepare,--wrap=poulsback_ws_render_copy_views',
                 '-Wl,--wrap=poulsback_context_target_texture_capture,--wrap=poulsback_context_slice_texture,--wrap=poulsback_ws_image_gpu_busy'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-texture-memory', poulsback_texture_memory_test, suite : 'poulsback')

  # A GL context as above: what the frame writer gets of a draw that takes an earlier one's state.
  poulsback_kept_draws_test = executable(
    'poulsback-kept-draws', ['test_kept_draws.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_ws_render_draw_gpu,--wrap=poulsback_vertex_stream_memory,--wrap=poulsback_context_textures_capture,--wrap=poulsback_metrics_kept,--wrap=poulsback_metrics_fold_generic,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-kept-draws', poulsback_kept_draws_test, suite : 'poulsback')

  # A GL context as above: the rows of flat draws whose colours are computed from the position.
  poulsback_flat_colours_test = executable(
    'poulsback-flat-colours', ['test_flat_colours.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=u_upload_alloc_ref,--wrap=poulsback_vertex_shader_samplers,--wrap=poulsback_vertex_draw_cut,--wrap=poulsback_vertex_shader_create_split,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_draw_gpu'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-flat-colours', poulsback_flat_colours_test, suite : 'poulsback')

  # A GL context as above: the viewport and the vertex constants of draws past the vertex range.
  poulsback_viewport_range_test = executable(
    'poulsback-viewport-range', ['test_viewport_range.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_draw_gpu,--wrap=poulsback_ws_render_stream,--wrap=poulsback_vertex_shader_narrowed',
                 '-Wl,--wrap=sgx535_vertex_nir_bias,--wrap=poulsback_vertex_shader_program_biased'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-viewport-range', poulsback_viewport_range_test, suite : 'poulsback')

  # A GL context as above: the lists that stippled lines become.
  poulsback_line_stipple_test = executable(
    'poulsback-line-stipple', ['test_line_stipple.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_m, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_draw_gpu,--wrap=poulsback_vertex_stipple_lines',
                 '-Wl,--wrap=u_upload_alloc_ref,--wrap=malloc,--wrap=free'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-line-stipple', poulsback_line_stipple_test, suite : 'poulsback')

  # A GL context as above: smooth points and lines.
  poulsback_smooth_points_test = executable(
    'poulsback-smooth-points', ['test_smooth_points.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_draw_gpu',
                 '-Wl,--wrap=nir_shader_clone,--wrap=sgx535_fs_from_nir_reserved',
                 '-Wl,--wrap=poulsback_vertex_shader_program_biased'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-smooth-points', poulsback_smooth_points_test, suite : 'poulsback')

  # A GL context as above on a window: its draws into the front and the back buffer.
  poulsback_front_and_back_test = executable(
    'poulsback-front-and-back', ['test_front_and_back.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_draw_gpu'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-front-and-back', poulsback_front_and_back_test, suite : 'poulsback')

  # A GL context as above on a window: the depth that its swaps over the whole screen leave out.
  poulsback_swap_depth_test = executable(
    'poulsback-swap-depth', ['test_swap_depth.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_ws_render_submit_engine,--wrap=os_time_get_nano'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-swap-depth', poulsback_swap_depth_test, suite : 'poulsback')

  # The mark of those swaps: Mesa's X11 loader, included, over a server in the fixture. What it does
  # not call of the X libraries is dropped with the functions that do.
  if with_platform_x11 and with_dri_platform == 'drm'
    poulsback_swap_mark_test = executable(
      'poulsback-swap-mark', 'test_swap_mark.c',
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_loader],
      dependencies : [dep_libdrm, dep_thread, idep_mesautil, dep_xcb.partial_dependency(compile_args : true, includes : true)],
      link_args : ['-Wl,--gc-sections'],
      c_args : [poulsback_selfcheck, '-ffunction-sections', '-fdata-sections'],
    )
    test('poulsback-swap-mark', poulsback_swap_mark_test, suite : 'poulsback')
  endif

  # The cull words of a draw whose faces go out as a pair, on the capability table's kernel.
  poulsback_face_pair_test = executable(
    'poulsback-face-pair', ['test_face_pair.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_ws_render_draw_gpu,--wrap=poulsback_ws_render_draw_gpu_pair,--wrap=poulsback_vertex_shader_constants'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-face-pair', poulsback_face_pair_test, suite : 'poulsback')

  # A GL context as above: when a new uniform value, a texture grouping or a
  # draw short of constants gets its variant.
  poulsback_uniform_variants_test = executable(
    'poulsback-uniform-variants', ['test_uniform_variants.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_compiled,--wrap=poulsback_metrics_fold_generic,--wrap=poulsback_metrics_skipped,--wrap=poulsback_metrics_loop_truncated,--wrap=poulsback_fragment_create,--wrap=poulsback_fragment_create_twins,--wrap=poulsback_fragment_create_reserved,--wrap=poulsback_fragment_destroy,--wrap=poulsback_fragment_draw,--wrap=poulsback_fragment_guarded'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-uniform-variants', poulsback_uniform_variants_test, suite : 'poulsback')

  # The sample state over a target with one sample, on the capability table's kernel.
  poulsback_one_sample_test = executable(
    'poulsback-one-sample', ['test_one_sample.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-one-sample', poulsback_one_sample_test, suite : 'poulsback')

  # The frame writer's refusals, on the capability table's kernel.
  poulsback_writer_refusal_test = executable(
    'poulsback-writer-refusal', ['test_writer_refusal.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_frame_draw_gpu,--wrap=poulsback_frame_draw_gpu_pair,--wrap=poulsback_frame_draw,--wrap=poulsback_frame_prepare,--wrap=poulsback_frame_end'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-writer-refusal', poulsback_writer_refusal_test, suite : 'poulsback')

  # What a context's draws hand down to the frame writer, on the capability table's kernel.
  poulsback_context_draws_test = executable(
    'poulsback-context-draws', ['test_context_draws.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_frame_draw,--wrap=poulsback_frame_draw_gpu,--wrap=poulsback_frame_draw_gpu_pair,--wrap=poulsback_engine_local,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-context-draws', poulsback_context_draws_test, suite : 'poulsback')

  # The GPU's core through screen, context, programs and frame, on the capability table's kernel.
  poulsback_gpu_core_test = executable(
    'poulsback-gpu-core', ['test_gpu_core.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_drm_identify,--wrap=poulsback_frame_draw_gpu,--wrap=poulsback_frame_draw_gpu_pair',
                 '-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_metrics_draws',
                 '-Wl,--wrap=poulsback_context_textures_capture'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-gpu-core', poulsback_gpu_core_test, suite : 'poulsback')

  # Client vertex arrays through a GL context on the published screen (patches/index-bounds.patch and
  # patches/generic0-client-array.patch).
  poulsback_client_arrays_test = executable(
    'poulsback-client-arrays', ['test_client_arrays.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=vbo_get_minmax_indices_gallium,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-client-arrays', poulsback_client_arrays_test, suite : 'poulsback')

  # Half-float vertex arrays through GL contexts on the published screen, under the driver's own
  # extension override.
  poulsback_half_floats_test = executable(
    'poulsback-half-floats', ['test_half_floats.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-half-floats', poulsback_half_floats_test, suite : 'poulsback')

  # glBitmap through a GL context on the published screen (patches/bitmap-hold.patch and
  # patches/bitmap-no-memory.patch).
  poulsback_bitmaps_test = executable(
    'poulsback-bitmaps', ['test_bitmaps.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-bitmaps', poulsback_bitmaps_test, suite : 'poulsback')

  # What writes into buffers that queued frames read cost, through a GL context on the published
  # screen (patches/display-list-pool.patch).
  poulsback_buffer_writes_test = executable(
    'poulsback-buffer-writes', ['test_buffer_writes.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_slab_rename',
                 '-Wl,--wrap=poulsback_resource_buffer_fetch',
                 '-Wl,--wrap=poulsback_resource_buffer_read',
                 '-Wl,--wrap=poulsback_vertex_elements_emit',
                 '-Wl,--wrap=poulsback_ws_render_stream',
                 '-Wl,--wrap=u_upload_alloc_ref'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-buffer-writes', poulsback_buffer_writes_test, suite : 'poulsback')
  # Framebuffers of textures of each kind, through a GL context on the published screen.
  poulsback_framebuffer_formats_test = executable(
    'poulsback-framebuffer-formats', ['test_framebuffer_formats.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libmesa, libglapi, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_context_slice_texture'],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-framebuffer-formats', poulsback_framebuffer_formats_test, suite : 'poulsback')

  # Mesa's GALLIUM_HUD on the published screen (patches/hud-no-uniforms.patch).
  poulsback_hud_test = executable(
    'poulsback-hud', ['test_hud.c', 'test_captable_kernel.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    c_args : [poulsback_selfcheck],
  )
  test('poulsback-hud', poulsback_hud_test, suite : 'poulsback')

  # The capability table (test_captable.c): every advertised capability is accepted, one meson test
  # per section, suite captable; its known-failing/ and limits/ rows are read at run time.
  poulsback_captable = executable(
    'poulsback-captable', ['test_captable.c', 'test_captable_kernel.c', 'test_ledger_dump.c'],
    include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_poulsback],
    link_with : [libpoulsback, libgallium],
    dependencies : [dep_libdrm, dep_thread, idep_nir, idep_mesautil, idep_xmlconfig],
    link_args : ['-Wl,--wrap=poulsback_metrics_skipped,--wrap=poulsback_metrics_refused'],
    c_args : [poulsback_selfcheck],
  )
  test('captable-claims', poulsback_captable,
       args : ['--claims', files('captable-claims.txt')], suite : 'captable')
  foreach section : ['F1-1d', 'F1-2d', 'F1-cube', 'F1-3d', 'F2', 'F3-1d', 'F3-2d', 'F3-cube',
                     'F3-3d', 'F3-rect', 'F4-1d', 'F4-2d', 'F4-cube', 'F4-3d', 'F4-rect', 'V1-1d',
                     'V1-2d', 'V1-cube', 'V1-3d', 'V1-rect', 'R1-1d', 'R1-2d', 'R1-cube', 'R1-3d',
                     'R1-rect', 'R2-1d', 'R2-2d', 'R2-cube', 'R2-3d', 'R2-rect', 'Z1-1d', 'Z1-2d',
                     'Z1-cube', 'Z1-3d', 'Z1-rect', 'B1', 'B2', 'B3', 'D1-1d', 'D1-2d', 'D1-cube',
                     'D1-3d', 'D1-rect', 'L1', 'L2', 'R3']
    test('captable-' + section, poulsback_captable, args : [section, meson.current_source_dir()],
         suite : 'captable')
  endforeach
endif
dep_thread = poulsback_dep_thread
