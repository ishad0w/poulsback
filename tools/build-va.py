#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Build the standalone VA-API 1.x driver shared library poulsback_drv_video.so."""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
_SPEC = importlib.util.spec_from_file_location(
    "poulsback_va_build_targets", ROOT / "tools/build_targets.py"
)
TARGETS = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(TARGETS)

VA_SOURCES = [
    "src/va/va_driver.c",
    "src/va/va_drm.c",
    "src/va/va_surface.c",
    "src/va/va_x11.c",
    "src/va/va_x11_xcb.c",
    "src/va/va_xv_wire.c",
    "src/va/va_bob.c",
    "src/va/va_vpp.c",
    "src/va/codec_mpeg2.c",
    "src/va/codec_h264.c",
    "src/va/codec_mpeg4.c",
    "src/va/codec_vc1.c",
    "src/video/msvdx_proto.c",
    "src/video/msvdx_cmd.c",
    "src/video/msvdx_vlc.c",
    "src/video/msvdx_vlc_mpeg4.c",
    "src/video/msvdx_vlc_vc1.c",
    "src/video/msvdx_vlc_vc1_codes.c",
]

CFLAGS = [
    "-std=c11",
    "-pthread",
    "-fPIC",
    "-fvisibility=hidden",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wconversion",
    "-Wshadow",
    "-Wstrict-prototypes",
    "-Wmissing-prototypes",
    "-O2",
    "-fno-lto",  # libpoulsback.a holds both forms: take the plain code
    *TARGETS.target().cpu_flags,
]


# vaPutSurface's 3D draw and VPP, always built in (they call into the Mesa archive).
DRAW_SOURCES = ["src/va/va_draw.c", "src/va/va_bob_ir.c"]

X11_LIBS = ["-lX11-xcb", "-lxcb", "-lxcb-dri3", "-lxcb-present", "-lxcb-xfixes"]


def pkg_cflags(pkg):
    out = subprocess.check_output(["pkg-config", "--cflags", pkg], text=True)
    return shlex.split(out)


def draw_options(raster_lib):
    """vaPutSurface's 3D draw (src/va/va_draw.c) over the same tree's Mesa archive: its engine,
    fences and raster/compiler builders, hidden from the driver's exports so that a player that
    also loads Mesa keeps two separate copies."""
    raster = Path(raster_lib).resolve()
    if not raster.is_file():
        raise FileNotFoundError(f"Missing raster archive: {raster}")
    compile_options = [
        "-I" + str(ROOT / "src/raster"),
        "-I" + str(ROOT / "src/raster/sgx535"),
        "-I" + str(ROOT / "src/raster/sgx545"),
        "-I" + str(ROOT / "src/compiler"),
        "-I" + str(ROOT / "src/gallium/mesa/poulsback"),
        *(str(ROOT / src) for src in DRAW_SOURCES),
    ]
    link = ["-Wl,--exclude-libs,libpoulsback.a", str(raster), "-ldrm", "-lm"]
    return compile_options, link


def build(output_dir, raster_lib, cc="cc"):
    out_dir = Path(output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / "poulsback_drv_video.so"
    draw_compile, draw_link = draw_options(raster_lib)
    TARGETS.check_compiler([cc, *CFLAGS], arch=TARGETS.target_name())
    cmd = [
        cc,
        *CFLAGS,
        "-shared",
        "-I" + str(ROOT / "include/uapi/poulsback"),
        "-I" + str(ROOT / "src/video"),
        "-I" + str(ROOT / "src/va"),
        *pkg_cflags("libva"),
        *pkg_cflags("libdrm"),
        *pkg_cflags("x11-xcb"),
        *pkg_cflags("xcb-dri3"),
        *pkg_cflags("xcb-present"),
        *(str(ROOT / src) for src in VA_SOURCES),
        *draw_compile,
        # vaPutSurface's X transport (va_x11_xcb.c); libva-x11 and our own GL runtime need the
        # same four libraries, so every device that runs them has them. The overlay's Xv requests
        # go through libxcb itself (va_xv_wire.c): no libxcb-xv.
        *X11_LIBS,
        *draw_link,
        "-o",
        str(target),
    ]
    subprocess.run(cmd, check=True)
    # The build record: which archive the draw links (and that it is hidden), or none.
    record = {"raster_lib": None, "link": draw_link[:1]}
    if raster_lib is not None:
        data = Path(raster_lib).read_bytes()
        record["raster_lib"] = {
            "path": str(Path(raster_lib).resolve()),
            "sha256": hashlib.sha256(data).hexdigest(),
        }
    (out_dir / "build-va.json").write_text(json.dumps(record, indent=1) + "\n")
    return target


def main(argv=None):
    parser = argparse.ArgumentParser(description="Build poulsback_drv_video.so")
    parser.add_argument(
        "--output", required=True, help="Output directory for poulsback_drv_video.so"
    )
    parser.add_argument("--cc", default="cc", help="C compiler")
    # The driver always has the draw (vaPutSurface, VPP): one product build.
    parser.add_argument(
        "--raster-lib",
        required=True,
        help="the same tree's Mesa libpoulsback.a, for vaPutSurface's 3D draw and VPP",
    )
    args = parser.parse_args(argv)
    target = build(args.output, args.raster_lib, args.cc)
    print(f"PASS build-va: {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
