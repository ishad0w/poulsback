#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Build and test the CPU-only libraries with strict warnings and UBSAN."""

import argparse
import fcntl
import importlib.util
import hashlib
import json
import os
import re
from pathlib import Path
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
# The folders below src/ that an #include finds a header in.
SRC_INCLUDES = ("compiler", "raster", "raster/sgx535", "raster/sgx545", "video")
# What the frame writer (raster/poulsback_frame.c) calls.
FRAME_SOURCES = [
    "raster/sgx_engine.c",
    "raster/sgx535/sgx535_frame_emit.c",
    "raster/sgx_isp_words.c",
    "raster/sgx_mte_state.c",
    "raster/sgx535/sgx535_pixel_event.c",
    "raster/sgx535/sgx535_pixel_pds.c",
    "raster/sgx_texture_layout.c",
    "raster/sgx_texture_state.c",
    "raster/sgx545/sgx545_texture_words.c",
    "raster/sgx535/sgx535_window_programs.c",
    "raster/sgx545/sgx545_frame_emit.c",
    "raster/sgx545/sgx545_pixel_pds.c",
    "compiler/sgx535_pds_use_link.c",
    "compiler/sgx_use_code_bank.c",
    "compiler/sgx_vertex_dma.c",
    "compiler/sgx_vertex_pds.c",
    "compiler/sgx_vertex_use.c",
    "compiler/use_encode.c",
]
# The writer itself on top.
FRAME_WRITER = [
    *FRAME_SOURCES,
    "raster/poulsback_frame.c",
    "raster/poulsback_frame_gpu.c",
    "compiler/vertex.c",
    "compiler/vertex_texture.c",
]
# The VA driver without its 3D draw and its X transport.
VA_SOURCES = [
    "video/msvdx_proto.c",
    "video/msvdx_cmd.c",
    "video/msvdx_validate.c",
    "video/msvdx_vlc.c",
    "video/msvdx_vlc_mpeg4.c",
    "video/msvdx_vlc_vc1.c",
    "video/msvdx_vlc_vc1_codes.c",
    "va/va_driver.c",
    "va/va_drm.c",
    "va/va_surface.c",
    "va/va_x11.c",
    "va/va_xv_wire.c",
    "va/va_bob.c",
    "va/va_vpp.c",
    "va/codec_mpeg2.c",
    "va/codec_h264.c",
    "va/codec_mpeg4.c",
    "va/codec_vc1.c",
]
COMPONENTS = {
    "vm-layout": (
        ["kernel/memory/poulsback_vm_layout.c"],
        "kernel/test_poulsback_vm_layout.c",
    ),
    "code-check": (
        ["kernel/memory/poulsback_code_check.c"],
        "kernel/test_poulsback_code_check.c",
    ),
    "vm": (["kernel/memory/poulsback_vm_layout.c"], "kernel/test_poulsback_vm.c"),
    "colour": (["kernel/memory/poulsback_wcpool.c"], "kernel/test_poulsback_colour.c"),
    "wcpool": ([], "kernel/test_poulsback_wcpool.c"),
    "page-pools": (
        ["kernel/memory/poulsback_colour.c", "kernel/memory/poulsback_wcpool.c"],
        "kernel/test_poulsback_page_pools.c",
    ),
    "scene": (
        [
            "kernel/engine/poulsback_regtable.c",
            "kernel/memory/poulsback_code_check.c",
            "kernel/memory/poulsback_vm_layout.c",
            "raster/sgx_engine.c",
            "raster/sgx545/sgx545_engine.c",
            "raster/sgx_spm.c",
            "raster/sgx545/sgx545_spm.c",
        ],
        "kernel/test_poulsback_scene.c",
    ),
    "uapi": ([], "kernel/test_uapi.c"),
    "debug": ([], "kernel/test_debug.c"),
    "epoch": ([], "kernel/test_poulsback_epoch.c"),
    "file": ([], "kernel/test_poulsback_file.c"),
    "gem-hold": ([], "kernel/test_poulsback_gem_hold.c"),
    "framebuffer": (["kernel/memory/poulsback_vm_layout.c"], "kernel/test_poulsback_framebuffer.c"),
    "metrics": ([], "kernel/test_metrics.c"),
    "overlay-regs": (["kernel/display/poulsback_overlay_regs.c"], "kernel/test_overlay_regs.c"),
    "overlay-plane": (["kernel/display/poulsback_overlay_regs.c"], "kernel/test_overlay_plane.c"),
    "display-vblank": ([], "kernel/test_display_vblank.c"),
    "hdmi-ddc": ([], "kernel/test_hdmi_ddc.c"),
    "hdmi-mode": ([], "kernel/test_hdmi_mode.c"),
    "cpu-power-control": ([], "kernel/test_cpu_power_control.c"),
    "cpu-power-control-table": ([], "kernel/test_cpu_power_control_table.c"),
    "hdmi": ([], "kernel/test_hdmi.c"),
    "regtable": (
        ["kernel/engine/poulsback_regtable.c", "kernel/memory/poulsback_vm_layout.c"],
        "kernel/test_poulsback_regtable.c",
    ),
    "overlap": (["kernel/engine/poulsback_overlap.c"], "kernel/test_poulsback_overlap.c"),
    "sgx": (
        [
            "kernel/engine/poulsback_gpu.c",
            "kernel/engine/poulsback_regtable.c",
            "kernel/memory/poulsback_code_check.c",
            "kernel/memory/poulsback_vm_layout.c",
            "raster/sgx_engine.c",
            "raster/sgx545/sgx545_engine.c",
            "raster/sgx_spm.c",
            "raster/sgx545/sgx545_spm.c",
        ],
        "kernel/test_poulsback_sgx.c",
    ),
    "teardown": (["kernel/engine/poulsback_teardown.c"], "kernel/test_poulsback_teardown.c"),
    "mk-image": ([], "kernel/test_poulsback_mk_image.c"),
    "msvdx-hw": (
        [
            "kernel/memory/poulsback_vm_layout.c",
            "video/msvdx_proto.c",
            "video/msvdx_s3.c",
        ],
        "kernel/test_msvdx_hw.c",
    ),
    "video": (
        [
            "kernel/memory/poulsback_vm_layout.c",
            "video/msvdx_cmd.c",
            "video/msvdx_proto.c",
            "video/msvdx_s3.c",
            "video/msvdx_validate.c",
        ],
        "kernel/test_poulsback_video.c",
    ),
    "context": ([], "kernel/test_poulsback_context.c"),
    "submit": (
        [
            "kernel/engine/poulsback_regtable.c",
            "kernel/memory/poulsback_code_check.c",
            "kernel/memory/poulsback_vm_layout.c",
            "raster/sgx535/sgx535_2d_encoder.c",
            "raster/sgx_engine.c",
            "raster/sgx545/sgx545_engine.c",
            "raster/sgx_spm.c",
            "raster/sgx545/sgx545_spm.c",
        ],
        "kernel/test_poulsback_submit.c",
    ),
    "bo-use": (["kernel/gem/poulsback_bo_use.c"], "kernel/test_poulsback_bo_use.c"),
    "bo": (
        [
            "kernel/gem/poulsback_bo_use.c",
            "kernel/memory/poulsback_vm_layout.c",
            "kernel/memory/poulsback_code_check.c",
        ],
        "kernel/test_poulsback_bo.c",
    ),
    "engine": (
        [
            "kernel/engine/poulsback_overlap.c",
            "kernel/engine/poulsback_teardown.c",
            "kernel/engine/poulsback_regtable.c",
            "kernel/memory/poulsback_code_check.c",
            "kernel/memory/poulsback_vm_layout.c",
            "raster/sgx_engine.c",
            "raster/sgx545/sgx545_engine.c",
            "raster/sgx_spm.c",
            "raster/sgx545/sgx545_spm.c",
            "raster/sgx535/sgx535_2d_encoder.c",
            "compiler/sgx_use_code_bank.c",
        ],
        "kernel/test_poulsback_engine.c",
    ),
    "twod-plan": (
        [
            "kernel/engine/poulsback_twod.c",
            "kernel/memory/poulsback_vm_layout.c",
            "raster/sgx535/sgx535_2d_encoder.c",
        ],
        "kernel/test_poulsback_twod.c",
    ),
    "native-raster": (["raster/sgx535/sgx535_2d_encoder.c"], "test_sgx535_2d_raster.c"),
    "native-raster-layouts": (
        ["raster/sgx535/sgx535_2d_encoder.c"],
        "test_sgx535_2d_raster_layouts.c",
    ),
    "native-2d-encoder": (
        ["raster/sgx535/sgx535_2d_encoder.c"],
        "test_2d_encoder_vectors.c",
    ),
    "engine121": (["raster/sgx_engine.c"], "test_sgx_engine.c"),
    "sgx545-engine": (
        ["raster/sgx_engine.c", "raster/sgx545/sgx545_engine.c"],
        "test_sgx545_engine.c",
    ),
    "window-programs": (
        ["raster/sgx535/sgx535_window_programs.c", "compiler/use_encode.c"],
        "test_sgx535_window_programs.c",
    ),
    "draw-mask": (["raster/sgx_draw_mask.c"], "test_sgx_draw_mask.c"),
    "use-code-bank": (
        ["compiler/sgx_use_code_bank.c"],
        "test_sgx_use_code_bank.c",
    ),
    "pds-use-link": (
        ["compiler/sgx_use_code_bank.c", "compiler/sgx535_pds_use_link.c"],
        "test_sgx535_pds_use_link.c",
    ),
    "vertex-dma": (["compiler/sgx_vertex_dma.c"], "test_sgx_vertex_dma.c"),
    "vertex-pds": (
        ["compiler/sgx_vertex_pds.c", "compiler/sgx_vertex_dma.c"],
        "test_sgx_vertex_pds.c",
    ),
    "sgx545-vertex-pds": (
        ["compiler/sgx_vertex_pds.c", "compiler/sgx_vertex_dma.c"],
        "test_sgx545_vertex_pds.c",
    ),
    "vertex": (
        [
            "compiler/vertex.c",
            "compiler/vertex_texture.c",
            "compiler/use_encode.c",
            "compiler/sgx_vertex_dma.c",
            "compiler/sgx_vertex_pds.c",
            "compiler/sgx_vertex_use.c",
        ],
        "test_sgx_vertex.c",
    ),
    "pixel-event": (["raster/sgx535/sgx535_pixel_event.c"], "test_sgx535_pixel_event.c"),
    # The test includes poulsback_frame.c (Mesa-only otherwise); the other sources define its externals.
    "frame-pbe": (FRAME_SOURCES, "test_poulsback_frame_pbe.c"),
    "frame-golden": (FRAME_WRITER, "test_poulsback_frame_golden.c"),
    "frame-lists": (FRAME_WRITER, "test_frame_lists.c"),
    "sgx545-frame": (
        [
            *FRAME_WRITER,
            "kernel/engine/poulsback_regtable.c",
            "kernel/memory/poulsback_vm_layout.c",
        ],
        "test_sgx545_frame.c",
    ),
    "pixel-pds": (["raster/sgx535/sgx535_pixel_pds.c"], "test_sgx535_pixel_pds.c"),
    "sgx545-pixel-pds": (["raster/sgx545/sgx545_pixel_pds.c"], "test_sgx545_pixel_pds.c"),
    "mte-state": (
        [
            "raster/sgx_mte_state.c",
            "compiler/sgx_vertex_dma.c",
            "compiler/sgx_vertex_pds.c",
            "compiler/sgx_vertex_use.c",
            "compiler/use_encode.c",
        ],
        "test_sgx_mte_state.c",
    ),
    "vertex-use": (
        [
            "compiler/sgx_vertex_use.c",
            "compiler/use_encode.c",
        ],
        "test_sgx_vertex_use.c",
    ),
    "msvdx-s3": (["video/msvdx_s3.c"], "test_msvdx_s3.c"),
    "msvdx-proto": (["video/msvdx_proto.c"], "test_msvdx_proto.c"),
    "msvdx-cmd": (["video/msvdx_proto.c", "video/msvdx_cmd.c"], "test_msvdx_cmd.c"),
    "msvdx-validate": (
        ["video/msvdx_proto.c", "video/msvdx_cmd.c", "video/msvdx_validate.c"],
        "test_msvdx_validate.c",
    ),
    "msvdx-vlc": (
        [
            "video/msvdx_vlc.c",
            "video/msvdx_vlc_mpeg4.c",
            "video/msvdx_vlc_vc1.c",
            "video/msvdx_vlc_vc1_codes.c",
        ],
        "test_msvdx_vlc.c",
    ),
    "poulsback-va": (VA_SOURCES, "test_poulsback_va.c"),
    # The test includes tests/device/video-decode.c.
    "video-decode": (VA_SOURCES, "test_video_decode.c"),
    "va-draw": (["va/va_bob.c"], "test_poulsback_va_draw.c"),
    "texture-layout": (["raster/sgx_texture_layout.c"], "test_sgx_texture_layout.c"),
    "isp-words": (["raster/sgx_isp_words.c"], "test_sgx_isp_words.c"),
    "use-encode": (["compiler/use_encode.c"], "test_sgx_use_encode.c"),
    "fs-backend": (
        [
            "compiler/use_encode.c",
            "compiler/fs_emit.c",
            "compiler/fs_epilogue.c",
            "compiler/fs_flow.c",
            "raster/sgx535/sgx535_pixel_pds.c",
            "raster/sgx_render.c",
            "va/va_bob.c",
            "va/va_bob_ir.c",
        ],
        "test_sgx_fs.c",
    ),
    "spm": (["raster/sgx_engine.c", "raster/sgx_spm.c"], "test_sgx_spm.c"),
    "sgx545-spm": (
        [
            "raster/sgx_engine.c",
            "raster/sgx_spm.c",
            "raster/sgx545/sgx545_engine.c",
            "raster/sgx545/sgx545_spm.c",
        ],
        "test_sgx545_spm.c",
    ),
    "zls-bits": ([], "test_sgx535_zls.c"),
    "refuse": ([], "test_poulsback_refuse.c"),
    "render-route": (["xorg/poulsback_render_route.c"], "test_poulsback_render_route.c"),
    "render-trap": (["xorg/poulsback_render_trap.c"], "test_poulsback_render_trap.c"),
    "video-layout": (["xorg/poulsback_video_layout.c"], "test_poulsback_video_layout.c"),
    "render-tile": (["xorg/poulsback_render_tile.c"], "test_poulsback_render_tile.c"),
    "overlay-layout": (
        ["xorg/poulsback_overlay_layout.c", "xorg/poulsback_video_layout.c"],
        "test_poulsback_overlay_layout.c",
    ),
    "xorg-handles": (["xorg/poulsback_handles.c"], "test_poulsback_handles.c"),
    "xorg-bo-cache": (["xorg/poulsback_bo_cache.c"], "test_poulsback_bo_cache.c"),
    "xorg-copy": (["xorg/poulsback_copy.c"], "test_poulsback_copy.c"),
    "xorg-exa-access": (
        [
            "xorg/poulsback_copy.c",
            "xorg/poulsback_render_tile.c",
            "raster/sgx535/sgx535_2d_encoder.c",
        ],
        "test_poulsback_exa_access.c",
    ),
    "xorg-render-copy": (
        [
            "xorg/poulsback_copy.c",
            "xorg/poulsback_render_route.c",
            "xorg/poulsback_render_tile.c",
            "xorg/poulsback_render_trap.c",
        ],
        "test_poulsback_render_copy.c",
    ),
    "xorg-render-request": (
        [
            "compiler/fs_emit.c",
            "compiler/fs_epilogue.c",
            "compiler/fs_flow.c",
            "compiler/use_encode.c",
            "raster/poulsback_video_draw.c",
            "raster/sgx535/sgx535_pixel_pds.c",
            "raster/sgx_render.c",
            "raster/sgx545/sgx545_pixel_pds.c",
            "xorg/poulsback_copy.c",
            "xorg/poulsback_render_route.c",
            "xorg/poulsback_render_tile.c",
            "xorg/poulsback_render_trap.c",
        ],
        "test_poulsback_render_request.c",
    ),
    "xorg-dri2": ([], "test_poulsback_dri2.c"),
    "xorg-display-shadow": ([], "test_poulsback_display_shadow.c"),
    "xorg-present": ([], "test_poulsback_present.c"),
    "xorg-xv-overlay": (
        ["xorg/poulsback_overlay_layout.c", "xorg/poulsback_video_layout.c"],
        "test_poulsback_xv_overlay.c",
    ),
    "xorg-xv-video": (["xorg/poulsback_video_layout.c"], "test_poulsback_xv_video.c"),
    "xorg-preinit": (
        ["xorg/poulsback_handles.c", "xorg/poulsback_bo_cache.c"],
        "test_poulsback_preinit.c",
    ),
    "scanout": ([], "test_poulsback_scanout.c"),
    "texture-words": (
        ["raster/sgx_texture_layout.c", "raster/sgx_texture_state.c"],
        "test_sgx_texture_state.c",
    ),
    "sgx545-texture": (
        [
            "raster/sgx_texture_layout.c",
            "raster/sgx_texture_state.c",
            "raster/sgx545/sgx545_texture_words.c",
        ],
        "test_sgx545_texture.c",
    ),
}
# A suite again with the GPU scheduler of another kernel series (tests/kernel/engine-mocks/
# sched_mocks.h): the suite and LINUX_VERSION_CODE. A suite alone runs on 6.1's.
SERIES_SUITES = {
    "engine-workqueue-6.12": ("engine", "0x60c00"),
    "engine-workqueue": ("engine", "0x70300"),
    "video-6.6": ("video", "0x60600"),
    "video-workqueue-6.12": ("video", "0x60c00"),
    "video-workqueue": ("video", "0x70300"),
}
COMPONENTS |= {name: COMPONENTS[suite] for name, (suite, _) in SERIES_SUITES.items()}
COMPONENTS["engine-record"] = (COMPONENTS["engine"][0], "kernel/test_poulsback_engine_record.c")
COMPONENTS["engine-sgx545"] = (COMPONENTS["engine"][0], "kernel/test_poulsback_engine_sgx545.c")


def identity(path):
    data = path.read_bytes()
    return {
        "path": str(path.relative_to(ROOT)),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def component_source(name):
    return ROOT / name if name.startswith("kernel/") else ROOT / "src" / name


def component_test(name):
    return ROOT / "tests" / name if name.startswith("kernel/") else ROOT / "tests/unit" / name


def component_options(name, libva_include=None):
    if name in SERIES_SUITES:
        suite, code = SERIES_SUITES[name]
        return [f"-DLINUX_VERSION_CODE={code}", *component_options(suite)]
    if name == "engine-record":
        golden = ROOT / "tests/kernel/engine-sgx535.golden"
        return [f'-DENGINE_GOLDEN="{golden}"', *component_options("engine")]
    if name == "engine-sgx545":
        return component_options("engine")
    if name in ("uapi", "twod-plan", "frame-pbe", "frame-golden", "frame-lists", "sgx545-frame"):
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        options = [*shlex.split(libdrm), "-I" + str(ROOT / "include/uapi/poulsback")]
        if name in ("frame-golden", "frame-lists", "sgx545-frame"):
            # The fake buffers of the Gallium fixtures.
            options.append("-I" + str(ROOT / "src/gallium/mesa/poulsback/tests"))
        if name == "frame-golden":
            # The recorded frames.
            options.append(
                f'-DPOULSBACK_FRAME_GOLDEN="{ROOT / "tests/unit/poulsback-frame.golden"}"'
            )
        return options
    if name in ("poulsback-va", "video-decode"):
        # LIBVA_INCLUDE: another libva's headers (tools/check-inputs.py libva-headers) in place of
        # the system's; the suite needs only headers.
        packages = ["libdrm"] if libva_include else ["libva", "libdrm"]
        libva = subprocess.check_output(["pkg-config", "--cflags", *packages], text=True)
        return [
            "-pthread",
            *(["-isystem", str(libva_include)] if libva_include else []),
            *shlex.split(libva),
            "-I" + str(ROOT / "include/uapi/poulsback"),
            "-I" + str(ROOT / "src/va"),
            "-I" + str(ROOT / "src/video"),
        ]
    if name == "render-trap":
        # The split beside the Xorg sources, checked against pixman itself.
        pixman = subprocess.check_output(["pkg-config", "--cflags", "pixman-1"], text=True)
        return ["-I" + str(ROOT / "src/xorg"), *shlex.split(pixman)]
    if name in (
        "render-route",
        "render-tile",
        "video-layout",
        "overlay-layout",
        "xorg-handles",
        "xorg-bo-cache",
    ):
        # The DDX's tables and layout sit beside the Xorg sources, which the host build does not search.
        return ["-I" + str(ROOT / "src/xorg")]
    if name in (
        "xorg-copy",
        "xorg-exa-access",
        "xorg-dri2",
        "xorg-preinit",
        "xorg-display-shadow",
        "xorg-present",
        "xorg-xv-overlay",
        "xorg-xv-video",
    ):
        # The test includes poulsback_exa.c, poulsback_dri2.c, poulsback_drv.c, poulsback_display.c
        # or poulsback_present.c; its X server headers resolve to CPU stand-ins, and it builds under
        # the DDX's warnings (no conversion or unused-parameter checks). poulsback_exa.c draws a
        # refused Over with pixman itself.
        packages = ["libdrm", *(["pixman-1"] if name == "xorg-exa-access" else [])]
        libdrm = subprocess.check_output(["pkg-config", "--cflags", *packages], text=True)
        return [
            "-std=gnu11",
            "-Wno-conversion",
            "-Wno-unused-parameter",
            "-I" + str(ROOT / "tests/unit/xorg-mocks"),
            "-I" + str(ROOT / "src/xorg"),
            "-I" + str(ROOT / "include/uapi/poulsback"),
            *shlex.split(libdrm),
        ]
    if name in ("xorg-render-copy", "xorg-render-request"):
        # The test includes poulsback_render.c under the stand-ins above and the warnings of
        # packaging/tools/build-ddx.py; the copies' one poulsback_exa.c before it, whose file-wide
        # names are local ones there.
        both = name == "xorg-render-copy"
        packages = ["libdrm", *(["pixman-1"] if both else [])]
        libdrm = subprocess.check_output(["pkg-config", "--cflags", *packages], text=True)
        return [
            "-std=gnu11",
            *(["-Wno-shadow"] if both else []),
            "-Wno-conversion",
            "-Wno-unused-parameter",
            "-Wno-pedantic",
            "-Wno-sign-compare",
            "-Wno-missing-field-initializers",
            "-ffunction-sections",
            # The linker drops what no case reaches, but not a function whose address GCC 16 has
            # put into a vector constant: those of all functions share one section.
            "-fno-tree-slp-vectorize",
            # sgx_bytes.h has a finite() of its own, which gnu11 takes for the C library's
            "-fno-builtin-finite",
            # ahead of the kernel's header of the same name
            "-iquote",
            str(ROOT / "src/gallium/mesa/poulsback"),
            "-I" + str(ROOT / "tests/unit/xorg-mocks"),
            "-I" + str(ROOT / "src/xorg"),
            "-I" + str(ROOT / "include/uapi/poulsback"),
            *shlex.split(libdrm),
        ]
    if name == "va-draw":
        # The test includes va_draw.c over a model of the engine.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            # ahead of the kernel's header of the same name
            "-iquote",
            str(ROOT / "src/gallium/mesa/poulsback"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
            "-I" + str(ROOT / "src/va"),
            "-I" + str(ROOT / "src/video"),
        ]
    if name == "fs-backend":
        # VA bob's program and geometry (src/va/va_bob.c, no libva types).
        return ["-I" + str(ROOT / "src/va")]
    if name == "scanout":
        # The winsys' header-only scanout decision; poulsback_image.h reaches the frame header
        # and its UAPI.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
            "-I" + str(ROOT / "src/gallium/mesa/poulsback"),
            "-I" + str(ROOT / "src/raster"),
            "-I" + str(ROOT / "src/raster/sgx535"),
            "-I" + str(ROOT / "src/raster/sgx545"),
        ]
    if name == "debug":
        # The test includes poulsback_debug.c; its kernel headers resolve to CPU
        # stand-ins, which use GNU types (loff_t).
        return [
            "-std=gnu11",
            "-I" + str(ROOT / "tests/kernel/debug-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
        ]
    if name == "epoch":
        # The test includes poulsback_source_epoch.c and poulsback_engine_irq.c; their kernel headers
        # resolve to CPU stand-ins.
        return ["-I" + str(ROOT / "tests/kernel/epoch-mocks")]
    if name == "sgx":
        # The test includes poulsback_sgx.c; its kernel headers resolve to CPU stand-ins. The
        # kernel file does arithmetic on void __iomem pointers and has an ioctl's unused file.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-std=gnu11",
            "-Wno-pedantic",
            "-Wno-pointer-arith",
            "-Wno-unused-parameter",
            "-I" + str(ROOT / "tests/kernel/sgx-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "file":
        # The test includes poulsback_file.c; its kernel headers resolve to CPU stand-ins, and
        # poulsback_bo.h sits with the GEM sources. The kernel file builds under Kbuild's
        # warnings: DRM callback parameters it does not use, atomic_inc_return's int as an id.
        return [
            "-Wno-unused-parameter",
            "-Wno-sign-conversion",
            "-I" + str(ROOT / "tests/kernel/file-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
        ]
    if name == "gem-hold":
        # The test defines its GEM models, then includes poulsback_gem_hold.c, whose headers
        # resolve to empty stand-ins.
        return [
            "-I" + str(ROOT / "tests/kernel/gem-hold-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
        ]
    if name == "framebuffer":
        # The test includes poulsback_framebuffer.c; its kernel and DRM headers resolve to CPU
        # stand-ins, and poulsback_bo.h sits with the GEM sources. The kernel file builds under
        # Kbuild's warnings: atomic_read's int as a count.
        return [
            "-Wno-sign-conversion",
            "-I" + str(ROOT / "tests/kernel/framebuffer-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
        ]
    if name == "overlay-plane":
        # The test includes poulsback_overlay.c and poulsback_island.c; their kernel and DRM
        # headers resolve to CPU stand-ins. They build under Kbuild's dialect and warnings: empty
        # initializers, arithmetic on void __iomem pointers, callback parameters they do not
        # use, u64 property values stored in narrower fields.
        return [
            "-std=gnu11",
            "-Wno-pedantic",
            "-Wno-pointer-arith",
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-sign-conversion",
            "-I" + str(ROOT / "tests/kernel/overlay-mocks"),
            "-I" + str(ROOT / "kernel/display"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
        ]
    if name == "hdmi":
        # The test includes poulsback_hdmi.c; its kernel, DRM and gma500 headers resolve to
        # CPU stand-ins. The kernel file builds under Kbuild's dialect: statement
        # expressions, callback parameters it does not use, narrowing register arithmetic.
        return [
            "-std=gnu11",
            "-Wno-pedantic",
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-sign-conversion",
            "-Wno-sign-compare",
            "-Wno-unused-function",
            "-I" + str(ROOT / "tests/kernel/hdmi-mocks"),
        ]
    if name == "cpu-power-control":
        # The test includes poulsback_cpu_power_control.c; its kernel headers resolve to CPU
        # stand-ins. The kernel file builds under Kbuild's dialect: empty initializers, callback
        # parameters it does not use, narrowing word arithmetic, no maybe-uninitialized.
        return [
            "-std=gnu11",
            "-Wno-pedantic",
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-sign-conversion",
            "-Wno-maybe-uninitialized",
            "-I" + str(ROOT / "tests/kernel/cpu-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
        ]
    if name in ("colour", "wcpool", "page-pools"):
        # Both page pools; their kernel headers resolve to CPU stand-ins over one model of the
        # kernel. page-pools links the two files; colour's test includes the first and wcpool's
        # both, for the static core. Kbuild's dialect and warnings: an empty initializer and
        # callback parameters they do not use.
        return [
            "-std=gnu11",
            "-Wno-pedantic",
            "-Wno-unused-parameter",
            "-I" + str(ROOT / "tests/kernel/pool-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
        ]
    if name == "metrics":
        # The test includes poulsback_metrics.c; its kernel headers resolve to CPU stand-ins.
        return ["-I" + str(ROOT / "tests/kernel/metrics-mocks")]
    if name == "regtable":
        # Kernel sources include each other by name (Kbuild builds them in one directory).
        return ["-I" + str(ROOT / "kernel/memory")]
    if name == "vm":
        # The test includes poulsback_vm.c; its kernel headers resolve to CPU stand-ins.
        return ["-pthread", "-I" + str(ROOT / "tests/kernel/vm-mocks")]
    if name == "context":
        # As scene, with the context suite's stand-ins (device, file, ids,
        # scheduler entities) ahead of the vm suite's. The kernel file builds
        # under Kbuild's warnings: ioctl parameters it does not use, its int
        # handle into the UAPI's __u32, and vm-mocks' helpers it never calls.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-Wno-unused-parameter",
            "-Wno-sign-conversion",
            "-Wno-unused-function",
            "-I" + str(ROOT / "tests/kernel/context-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "submit":
        # As context, with the submit suite's stand-ins (GEM, syncobj,
        # reservations, scheduler jobs) ahead of the vm suite's; Kbuild's
        # warnings also allow its size_t counts into u32.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-unused-function",
            "-I" + str(ROOT / "tests/kernel/submit-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "bo":
        # As submit, with the GEM suite's stand-ins (GEM core, PRIME, page
        # attributes, module reference) ahead of the vm suite's.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-unused-function",
            "-I" + str(ROOT / "tests/kernel/gem-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "engine":
        # As bo, with the engine suite's stand-ins (scheduler, fences, work
        # items, MMIO into the suite's register model) ahead of the GEM and
        # vm suites'. Kbuild's warnings also allow the MMIO base's void
        # pointer arithmetic.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-unused-function",
            "-Wno-unused-variable",
            "-Wno-pointer-arith",
            "-I" + str(ROOT / "tests/kernel/engine-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "kernel/compat"),
            "-I" + str(ROOT / "tests/kernel/gem-mocks"),
            "-I" + str(ROOT / "kernel/gem"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "msvdx-hw":
        # The test includes poulsback_msvdx_hw.c and _fw.c; their kernel headers resolve to the msvdx
        # suite's stand-ins (MMIO into the suite's register model) over the vm suite's pages.
        # Kbuild's warnings also allow the MMIO base's void pointer arithmetic.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-unused-function",
            "-Wno-pointer-arith",
            "-I" + str(ROOT / "tests/kernel/msvdx-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            "-I" + str(ROOT / "kernel/video"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "video":
        # The test includes poulsback_msvdx_hw.c and poulsback_video.c; their kernel headers
        # resolve to the video suite's stand-ins (scheduler, fences, MMIO into the suite's
        # register model) over the vm suite's pages, and poulsback_bo.h sits with the GEM
        # sources. Kbuild's warnings also allow the MMIO base's void pointer arithmetic.
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-std=gnu11",
            "-Wno-unused-parameter",
            "-Wno-conversion",
            "-Wno-unused-function",
            "-Wno-pointer-arith",
            "-I" + str(ROOT / "tests/kernel/video-mocks"),
            "-I" + str(ROOT / "tests/kernel/compat-mocks"),
            "-I" + str(ROOT / "kernel/compat"),
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            "-I" + str(ROOT / "kernel/video"),
            "-I" + str(ROOT / "kernel/engine"),
            "-I" + str(ROOT / "kernel/gem"),
            "-I" + str(ROOT / "src/raster"),
            "-I" + str(ROOT / "src/raster/sgx535"),
            "-I" + str(ROOT / "src/raster/sgx545"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    if name == "scene":
        # As vm, plus poulsback_scene.c's UAPI header (libdrm's drm.h).
        libdrm = subprocess.check_output(["pkg-config", "--cflags", "libdrm"], text=True)
        return [
            "-I" + str(ROOT / "tests/kernel/vm-mocks"),
            *shlex.split(libdrm),
            "-I" + str(ROOT / "kernel/gem"),
            "-I" + str(ROOT / "include/uapi/poulsback"),
        ]
    return []


def component_link_options(name):
    return [
        # The encoder refusals of tests/unit/test_sgx535_window_programs.c.
        *(["-Wl,--wrap=sgx535_use_append"] if name == "window-programs" else []),
        *(
            ["-lm"]
            if name
            in (
                "frame-golden",
                "frame-lists",
                "frame-pbe",
                "fs-backend",
                "overlay-plane",
                "overlay-regs",
                "sgx545-frame",
                "sgx545-texture",
                "texture-words",
                "use-encode",
                "vertex",
            )
            else []
        ),
        *(["-lpixman-1"] if name in ("render-trap", "xorg-exa-access", "xorg-render-copy") else []),
        # poulsback_render.c's side that no case of the test reaches.
        *(["-Wl,--gc-sections"] if name in ("xorg-render-copy", "xorg-render-request") else []),
    ]


def compiler_input_module():
    path = ROOT / "tools/compiler_inputs.py"
    spec = importlib.util.spec_from_file_location("poulsback_compiler_inputs", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build_target_module():
    path = ROOT / "tools/build_targets.py"
    spec = importlib.util.spec_from_file_location("poulsback_cpu_build_targets", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def target_compiler_arguments(compiler, environment):
    """The i686 CPU build supports native GCC and its ordinary -m32 multilib."""
    if (
        not compiler
        or compiler[0].startswith(("-", "@"))
        or any(option != "-m32" for option in compiler[1:])
    ):
        raise ValueError("Target CPU compiler accepts only an executable and optional -m32")
    if compiler.count("-m32") > 1:
        raise ValueError("Duplicate target CPU ABI option")
    for name in (
        "CPATH",
        "C_INCLUDE_PATH",
        "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH",
        "LIBRARY_PATH",
        "COMPILER_PATH",
        "GCC_EXEC_PREFIX",
        "PKG_CONFIG_PATH",
        "PKG_CONFIG_LIBDIR",
        "PKG_CONFIG_SYSROOT_DIR",
        "LD_LIBRARY_PATH",
        "LD_PRELOAD",
        "LD_AUDIT",
    ):
        if environment.get(name):
            raise ValueError("Target CPU build refuses inherited search override: " + name)


def target_compiler_probe(targets, compiler, run_directory, run):
    inputs = compiler_input_module()
    source = run_directory / "target-abi.c"
    binary = run_directory / "target-abi"
    depfile = run_directory / "target-abi.d"
    source.write_text(targets.compiler_source())
    sysroot = run([*compiler, "-print-sysroot"], "target-compiler-sysroot").strip()
    if sysroot not in ("", "/"):
        raise ValueError("Target CPU cross sysroot is not qualified")
    run(
        [
            *compiler,
            *targets.I686_CPU_FLAGS,
            "-std=c11",
            "-MD",
            "-MT",
            inputs.TARGET,
            "-MF",
            str(depfile),
            str(source),
            "-o",
            str(binary),
        ],
        "target-compiler-abi",
        "prepare",
    )
    elf = targets.check_elf(binary)
    return {
        "scope": "CPU_BUILD_AND_TEST_ONLY_NOT_MESA_KERNEL_OR_GPU_QUALIFICATION",
        "sysroot": sysroot,
        "elf": elf,
        "output": inputs.file_identity(binary),
        "headers": [
            inputs.file_identity(path)
            for path in inputs.parse_make_dependencies(depfile.read_bytes(), ROOT)
        ],
    }


def host_output_abi(path):
    """Record the compiled host ABI, independently of the running kernel name."""
    with path.open("rb") as source:
        data = source.read(64)
    if (
        len(data) < 52
        or data[:4] != b"\x7fELF"
        or data[4] not in (1, 2)
        or data[5] not in (1, 2)
        or data[6] != 1
    ):
        raise ValueError("CPU output must be an ELF32 or ELF64 executable")
    elf_class = 32 if data[4] == 1 else 64
    endian = "little" if data[5] == 1 else "big"
    kind, machine, version = struct.unpack_from("<HHI" if endian == "little" else ">HHI", data, 16)
    header_size = 52 if elf_class == 32 else 64
    size_offset = 40 if elf_class == 32 else 52
    if (
        len(data) < header_size
        or kind not in (2, 3)
        or version != 1
        or int.from_bytes(data[size_offset : size_offset + 2], endian) != header_size
    ):
        raise ValueError("Malformed CPU output ELF header")
    return {"elf_class": elf_class, "endian": endian, "machine": machine, "type": kind}


class CommandRunner:
    """Keep each actual child, including timeout cleanup, in its run report."""

    # Wall-clock caps above the default for single commands: the fs-backend suite takes
    # most of the 120 s default to run, in both flavors, so its runs get a longer cap; under
    # AddressSanitizer it takes more than twice as long.
    TAG_TIMEOUTS = {
        "fs-backend-ubsan-test": 300,
        "fs-backend-strict-test": 300,
        "fs-backend-asan-test": 900,
    }

    def __init__(self, directory, report, save, *, cwd, timeout=120):
        self.directory = directory
        self.report = report
        self.save = save
        self.cwd = cwd
        # A slow host (a CI runner) multiplies every cap: `make CPU_TIME_SCALE=N`, a whole number from 1.
        self.timeout_scale = int(os.environ.get("POULSBACK_CPU_TIME_SCALE", "1"))
        self.timeout = timeout * self.timeout_scale
        self.environment = dict(os.environ)
        # i686 AddressSanitizer: the default quarantine exhausts the 32-bit address space in
        # the video suite's large kvmalloc loops; 8 MiB still catches a recent use after free.
        self.environment["ASAN_OPTIONS"] = "detect_leaks=0:quarantine_size_mb=8"

    def run(self, argv, tag, phase, *, required=True):
        begin = time.monotonic()
        try:
            child = subprocess.Popen(
                argv,
                cwd=self.cwd,
                env=self.environment,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                start_new_session=True,
            )
        except OSError as error:
            self.report["commands"].append(
                {
                    "argv": argv,
                    "pid": None,
                    "exit_code": None,
                    "elapsed_seconds": time.monotonic() - begin,
                    "phase": phase,
                    "timed_out": False,
                    "spawn_error": str(error),
                    "cleanup": [],
                }
            )
            self.save()
            raise
        timed_out = False
        cleanup = []
        output_complete = True
        try:
            stdout, stderr = child.communicate(
                timeout=self.TAG_TIMEOUTS[tag] * self.timeout_scale
                if tag in self.TAG_TIMEOUTS
                else self.timeout
            )
        except subprocess.TimeoutExpired as timeout_error:
            timed_out = True
            for sig in (signal.SIGTERM, signal.SIGKILL):
                try:
                    os.killpg(child.pid, sig)
                    cleanup.append({"signal": signal.Signals(sig).name, "error": None})
                except ProcessLookupError:
                    cleanup.append({"signal": signal.Signals(sig).name, "error": "already exited"})
                if sig == signal.SIGTERM:
                    # Do not reap the leader before the final group signal:
                    # its unreaped PID prevents signalling a recycled group.
                    time.sleep(0.2)
            try:
                stdout, stderr = child.communicate(timeout=0.2)
            except subprocess.TimeoutExpired as drain_error:
                # A detached descendant may retain the pipes after the owned
                # group dies. Keep captured bytes without waiting for its EOF.
                stdout = drain_error.output
                stderr = drain_error.stderr
                if stdout is None:
                    stdout = timeout_error.output or b""
                if stderr is None:
                    stderr = timeout_error.stderr or b""
                output_complete = False
                child.stdout.close()
                child.stderr.close()
                try:
                    child.wait(timeout=0.2)
                except subprocess.TimeoutExpired:
                    pass
        elapsed = time.monotonic() - begin
        out, err = (
            self.directory / (tag + ".stdout.txt"),
            self.directory / (tag + ".stderr.txt"),
        )
        out.write_bytes(stdout)
        err.write_bytes(stderr)
        self.report["commands"].append(
            {
                "argv": argv,
                "exit_code": child.returncode,
                "pid": child.pid,
                "stdout": str(out.relative_to(self.directory.parents[1])),
                "stderr": str(err.relative_to(self.directory.parents[1])),
                "elapsed_seconds": elapsed,
                "phase": phase,
                "timed_out": timed_out,
                "required": required,
                "cleanup": cleanup,
                "reaped": child.returncode is not None,
                "output_complete": output_complete,
            }
        )
        totals = self.report["phase_seconds"]
        totals[phase] = totals.get(phase, 0.0) + elapsed
        self.save()
        if timed_out or child.returncode:
            if not required:
                return None
            sys.stderr.buffer.write(stderr)
            # A killed child's last line may be unterminated: the error starts its own line.
            sys.stderr.buffer.write(stdout)
            if stdout and not stdout.endswith(b"\n"):
                sys.stderr.buffer.write(b"\n")
            raise RuntimeError(f"CPU command {'timed out' if timed_out else 'failed'}: {tag}")
        if phase == "test":
            sys.stdout.buffer.write(stdout)
        return stdout.decode(errors="strict")


def gcc_toolchain(compiler, version, run, output, report):
    """Only the checked GCC depfile contract can authorize object reuse."""
    if "Free Software Foundation" not in version or any(word.startswith("@") for word in compiler):
        return None
    macros = run(
        [*compiler, "-dM", "-E", "-x", "c", "/dev/null"],
        "compiler-predefines",
        "prepare",
        required=False,
    )
    if macros is None or "#define __GNUC__ " not in macros or "#define __clang__ " in macros:
        return None
    if (
        run(
            [*compiler, "-v", "-E", "-x", "c", "/dev/null"],
            "compiler-driver",
            "prepare",
            required=False,
        )
        is None
    ):
        return None
    verbose = (output / report["commands"][-1]["stderr"]).read_bytes()
    drivers = re.findall(rb"^COLLECT_GCC=(.+)$", verbose, re.M)
    if len(drivers) != 1:
        return None
    paths = [os.fsdecode(drivers[0])]
    for kind in ("cc1", "as", "specs"):
        option = "-print-file-name=" if kind == "specs" else "-print-prog-name="
        value = run([*compiler, option + kind], "compiler-" + kind, "prepare", required=False)
        if value is None:
            return None
        value = value.strip()
        if kind != "specs" or value != "specs":
            paths.append(value)
    paths += [
        word.split("=", 1)[1]
        for word in compiler
        if word.startswith(("-specs=", "--specs=", "-fplugin="))
    ]
    inputs = compiler_input_module()
    try:
        files = [
            inputs.file_identity(Path(shutil.which(name) or name).absolute())
            for name in dict.fromkeys(paths)
        ]
    except (OSError, ValueError):
        return None
    # A ccache prefix's own bytes do not identify the actual GCC driver.
    if Path(files[0]["resolved"]).name == "ccache":
        return None
    return dict(
        files=files,
        predefines_sha256=hashlib.sha256(macros.encode()).hexdigest(),
        driver_query_sha256=hashlib.sha256(verbose).hexdigest(),
    )


# The variables GCC and its driver read (search paths, dependency output, locale of
# diagnostics, reproducibility); the rest of the environment changes per run and reaches no object.
COMPILER_ENVIRONMENT = (
    "PATH", "GCC_EXEC_PREFIX", "COMPILER_PATH", "LIBRARY_PATH", "CPATH", "C_INCLUDE_PATH",
    "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "DEPENDENCIES_OUTPUT", "SUNPRO_DEPENDENCIES",
    "SOURCE_DATE_EPOCH", "GCC_COMPARE_DEBUG", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES",
)  # fmt: skip


def recipe_environment(environment):
    """The environment an object's key hashes: the compiler's variables."""
    return {name: environment[name] for name in COMPILER_ENVIRONMENT if name in environment}


class ObjectGraph:
    """Share exact TU configurations; test results and links are never cached."""

    def __init__(self, output, run_dir, compiler, version, command, report):
        self.output, self.run_dir = output, run_dir
        self.compiler, self.command, self.report = compiler, command, report
        self.inputs = compiler_input_module()
        self.finished = {}
        self.selections = {}
        self.observed = {}
        files = []
        for word in compiler:
            if word.startswith("-"):
                continue
            path = Path(shutil.which(word) or word)
            if path.is_file():
                files.append(self.inputs.file_identity(path.absolute()))
        environment = json.dumps(recipe_environment(command.environment), sort_keys=True).encode()
        self.recipe = {
            "compiler": compiler,
            "compiler_version": version,
            "compiler_files": files,
            "cwd": str(ROOT),
            "environment_sha256": hashlib.sha256(environment).hexdigest(),
        }
        self.recipe.update(
            schema="poulsback-exact-object-v1",
            builder=identity(Path(__file__).resolve()),
            dependency_helper=identity(Path(self.inputs.__file__).resolve()),
        )
        self.recipe["gcc_toolchain"] = report["gcc_toolchain"]
        self.recipe["compiler_files"] += report["gcc_toolchain"]["files"]
        self.report["object_toolchain"] = self.recipe

    def dependencies(self, depfile):
        return [
            self.inputs.file_identity(path)
            for path in self.inputs.parse_make_dependencies(depfile.read_bytes(), ROOT)
        ]

    def object(self, source, flags, flavor):
        recipe = dict(self.recipe, source=str(source), options=flags, flavor=flavor)
        key = hashlib.sha256(json.dumps(recipe, sort_keys=True).encode()).hexdigest()
        if key in self.finished:
            return self.finished[key]
        store = self.output / "objects" / flavor
        store.mkdir(parents=True, exist_ok=True)
        obj, state = store / (key + ".o"), store / (key + ".json")
        pending = self.run_dir / (key + ".o")
        dep_scan = self.run_dir / (key + ".scan.d")
        dep_compile = self.run_dir / (key + ".compile.d")
        tag = flavor + "-" + key[:16]
        # Scan again even for an unchanged object: a new or shadowing header
        # can alter include resolution without changing any old dependency.
        self.command.run(
            [
                *self.compiler,
                *flags,
                "-M",
                "-MF",
                str(dep_scan),
                "-MT",
                "poulsback_dependencies",
                str(source),
            ],
            tag + "-dependencies",
            "prepare",
        )
        before = self.dependencies(dep_scan)
        if str(source.absolute()) not in {entry["path"] for entry in before}:
            raise RuntimeError("Compiler omitted the translation unit dependency")
        volatile = any(
            any(
                token in Path(entry["path"]).read_bytes()
                for token in (b"__TIME__", b"__DATE__", b"__TIMESTAMP__")
            )
            for entry in before
        )
        old = None
        try:
            old = json.loads(state.read_bytes())
        except (OSError, ValueError):
            pass
        reused = (
            not volatile
            and type(old) is dict
            and old.get("recipe") == recipe
            and old.get("dependencies") == before
            and obj.is_file()
            and old.get("object") == self.inputs.file_identity(obj)
        )
        if not reused:
            self.command.run(
                [
                    *self.compiler,
                    *flags,
                    "-MD",
                    "-MF",
                    str(dep_compile),
                    "-MT",
                    "poulsback_dependencies",
                    "-c",
                    str(source),
                    "-o",
                    str(pending),
                ],
                tag + "-compile",
                "compile",
            )
            if self.dependencies(dep_compile) != before:
                raise RuntimeError("Actual compiler dependency closure changed during compilation")
        if [self.inputs.file_identity(Path(entry["path"])) for entry in before] != before:
            raise RuntimeError("Compiler input changed during object selection")
        for entry in before:
            previous = self.observed.setdefault(entry["path"], entry)
            if previous != entry:
                raise RuntimeError("Compiler input changed between translation units")
        if not reused:
            pending.replace(obj)
            record = dict(
                recipe=recipe,
                dependencies=before,
                object=self.inputs.file_identity(obj),
                volatile=volatile,
            )
            temporary = self.run_dir / (key + ".json")
            temporary.write_text(json.dumps(record, indent=2) + "\n")
            temporary.replace(state)
        self.report["objects"].append(
            {
                "key": key,
                "source": str(source),
                "flavor": flavor,
                "options": flags,
                "reused": reused,
                "volatile": volatile,
                "dependency_count": len(before),
                "dependencies_sha256": hashlib.sha256(
                    json.dumps(before, sort_keys=True).encode()
                ).hexdigest(),
                "object": self.inputs.file_identity(obj),
            }
        )
        self.finished[key] = obj
        self.selections[key] = (source, flags, flavor, before)
        return obj

    def verify_inputs(self):
        for key, (source, flags, flavor, selected) in self.selections.items():
            depfile = self.run_dir / (key + ".final.d")
            self.command.run(
                [
                    *self.compiler,
                    *flags,
                    "-M",
                    "-MF",
                    str(depfile),
                    "-MT",
                    "poulsback_dependencies",
                    str(source),
                ],
                flavor + "-" + key[:16] + "-final-dependencies",
                "prepare",
            )
            if self.dependencies(depfile) != selected:
                raise RuntimeError("Compiler dependency closure changed during CPU checks")
        dependencies = list(self.observed.values())
        if [
            self.inputs.file_identity(Path(entry["path"])) for entry in dependencies
        ] != dependencies:
            raise RuntimeError("Actual compiler input changed during CPU checks")
        self.report["actual_compiler_dependencies"] = dependencies
        for entry in self.recipe["compiler_files"]:
            if self.inputs.file_identity(Path(entry["path"])) != entry:
                raise RuntimeError("Compiler executable changed during CPU checks")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "build/userspace")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument(
        "--build-target",
        required=True,
        choices=("host", "i686"),
        help="Explicit host CPU or the i686 baseline; no implicit default",
    )
    parser.add_argument("--component", choices=sorted(COMPONENTS), action="append")
    parser.add_argument(
        "--flavor",
        choices=("strict", "ubsan", "asan"),
        action="append",
        help="asan is ubsan with AddressSanitizer for every suite; default: strict and ubsan",
    )
    parser.add_argument(
        "--libva-include",
        type=Path,
        help="Build poulsback-va and video-decode against these libva headers",
    )
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    compiler = shlex.split(args.cc)
    if not compiler:
        parser.error("--cc cannot be empty")
    with (output / ".build.lock").open("a+") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.error("output directory is already in use")
        return build(args, output, compiler)


def build(args, output, compiler):
    runs = output / "runs"
    runs.mkdir(exist_ok=True)
    run_dir = runs / str(
        max((int(p.name) for p in runs.iterdir() if p.name.isdigit()), default=0) + 1
    ).zfill(6)
    run_dir.mkdir(exist_ok=False)
    selected = args.component or list(COMPONENTS)
    # What a check reads. With gcc, verify_inputs also reruns -M for every object
    # and checks the actual closure; the uncached route (another compiler) has
    # only this list, so it takes every header and test source rather than a
    # per-component selection.
    source_inputs = {
        component_source(source) for name in selected for source in COMPONENTS[name][0]
    }
    for directory in ("src", "kernel", "include", "tests/unit", "tests/kernel"):
        source_inputs.update(
            path for path in (ROOT / directory).rglob("*") if path.suffix in (".h", ".inc")
        )
    source_inputs.update((ROOT / "tests/unit").glob("test_*.c"))
    # Data and references the suites read when they run.
    if "msvdx-proto" in selected:
        # The suites read the vectors relative to ROOT, the runner's directory.
        source_inputs.update((ROOT / "tests/vectors/msvdx-video").glob("*.txt"))
    if "native-2d-encoder" in selected:
        source_inputs.update((ROOT / "tests/vectors/2d-encoder").iterdir())
    if "video-decode" in selected:
        source_inputs.update((ROOT / "tests/vectors/video-decode").glob("*.case"))
    source_inputs.add(Path(__file__).resolve())
    source_inputs = sorted(source_inputs)
    report = {
        "schema": "poulsback-cpu-build-v1",
        "hardware_dispatch": False,
        "inputs": [identity(path) for path in source_inputs],
        "commands": [],
        "compiler": compiler,
        "status": "RUNNING",
        "selected_components": selected,
        "selected_flavors": args.flavor or ["strict", "ubsan"],
        "run_directory": str(run_dir),
        "phase_seconds": {},
        "objects": [],
        "tests_always_run": True,
        "links_always_run": True,
    }
    report_path = output / "report.json"

    def save():
        raw = json.dumps(report, indent=2) + "\n"
        (run_dir / "report.json").write_text(raw)
        temporary = output / "report.json.tmp"
        temporary.write_text(raw)
        temporary.replace(report_path)

    command = CommandRunner(run_dir, report, save, cwd=ROOT)

    def run(argv, tag, phase="identity", *, required=True):
        return command.run(argv, tag, phase, required=required)

    try:
        targets = None
        selection = getattr(args, "build_target", None)
        if not isinstance(selection, str) or not selection:
            raise ValueError("--build-target is required: choose host or i686")
        if selection == "host":
            report["build_target"] = {
                "id": "host",
                "scope": "HOST_CPU_ONLY_NO_TARGET_ABI_MESA_KERNEL_OR_GPU_QUALIFICATION",
            }
        else:
            targets = build_target_module()
            report["build_target"] = {
                "id": "i686",
                "cpu_flags": list(targets.I686_CPU_FLAGS),
                "scope": "CPU_BUILD_AND_TEST_ONLY_NOT_MESA_KERNEL_OR_GPU_QUALIFICATION",
            }
            target_compiler_arguments(compiler, command.environment)
        report["compiler_version"] = run([*compiler, "--version"], "compiler-version")
        report["host"] = run(["uname", "-a"], "host-identity")
        common = [
            "-std=c11",
            "-O2",
            "-g",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Werror",
            "-Wconversion",
            "-Wshadow",
            "-Wstrict-prototypes",
        ]
        if targets is not None:
            common += targets.I686_CPU_FLAGS
            report["target_compiler"] = target_compiler_probe(targets, compiler, run_dir, run)
        include = ["-I" + str(ROOT / "src" / directory) for directory in SRC_INCLUDES]
        include += [
            "-I" + str(ROOT / "kernel" / directory)
            for directory in ("source", "integration", "debug", "memory", "engine")
        ]
        report["gcc_toolchain"] = gcc_toolchain(
            compiler, report["compiler_version"], run, output, report
        )
        supported = report["gcc_toolchain"] is not None
        if targets is not None and not supported:
            raise ValueError("The selected CPU build target requires checked GCC inputs")
        report["object_cache_supported"] = supported
        report["dependency_manifest_scope"] = (
            "ACTUAL_GCC_DEPENDENCY_CLOSURE" if supported else "LEGACY_DECLARED_INPUTS_ONLY_UNCACHED"
        )
        graph = (
            ObjectGraph(output, run_dir, compiler, report["compiler_version"], command, report)
            if supported
            else None
        )
        for flavor in args.flavor or ("strict", "ubsan"):
            extra = (
                []
                if flavor == "strict"
                # float-cast-overflow: GCC's undefined leaves it out
                else [
                    "-O1",
                    "-fsanitize=undefined,float-cast-overflow",
                    "-fno-sanitize-recover=all",
                ]
            )
            for name in selected:
                sources, test = COMPONENTS[name]
                # An out-of-bounds read that returns plausible bytes passes UBSAN (leak checks off:
                # a HOLD keeps its memory). Only the flavor asan has it for fs-backend, the longest.
                sanitize = (
                    ["-fsanitize=address"]
                    if flavor == "asan" or (flavor == "ubsan" and name != "fs-backend")
                    else []
                )
                flags = [
                    *common,
                    *extra,
                    *sanitize,
                    *include,
                    *component_options(name, args.libva_include),
                ]
                binary = output / f"{name}-{flavor}"
                pending_binary = run_dir / f"{name}-{flavor}.pending"
                paths = [*[component_source(source) for source in sources], component_test(test)]
                if graph is not None:
                    objects = [graph.object(path, flags, flavor) for path in paths]
                    run(
                        [
                            *compiler,
                            *flags,
                            *map(str, objects),
                            *component_link_options(name),
                            "-o",
                            str(pending_binary),
                        ],
                        f"{name}-{flavor}-link",
                        "link",
                    )
                else:
                    # Other compilers compile and link in one step;
                    # no unverifiable dependency record becomes a cache hit.
                    run(
                        [
                            *compiler,
                            *flags,
                            *map(str, paths),
                            *component_link_options(name),
                            "-o",
                            str(pending_binary),
                        ],
                        f"{name}-{flavor}-build",
                        "uncached-build",
                    )
                abi = (
                    targets.check_elf(pending_binary)
                    if targets is not None
                    else host_output_abi(pending_binary)
                )
                report.setdefault("target_outputs", []).append(
                    {"component": name, "flavor": flavor, **abi}
                )
                pending_binary.replace(binary)
                run([str(binary)], f"{name}-{flavor}-test", "test")
        if graph is not None:
            graph.verify_inputs()
        report["object_compiles"] = sum(not row["reused"] for row in report["objects"])
        report["object_reuses"] = sum(row["reused"] for row in report["objects"])
        report["unique_object_configurations"] = len(report["objects"])
        for item in report["inputs"]:
            if identity(ROOT / item["path"]) != item:
                raise RuntimeError("Source changed during CPU checks")
        report["status"] = "PASS"
        save()
        print(f"PASS: {len(selected)} CPU suites; flavors={args.flavor or ['strict', 'ubsan']}")
        return 0
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        report["status"] = "FAIL"
        report["error"] = str(error)
        save()
        print(str(error), file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
