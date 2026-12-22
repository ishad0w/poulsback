#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Build poulsback_drv.so against an Xorg or XLibre SDK selected via pkg-config."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def pkg_config(pc_name, flag, env):
    out = subprocess.check_output(["pkg-config", flag, pc_name], env=env, text=True)
    return shlex.split(out)


def probe_compile(cc, cflags, code, env):
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as tmp:
        tmp.write(code)
        src = Path(tmp.name)
    try:
        res = subprocess.run(
            [cc, "-std=gnu11", "-fsyntax-only", *cflags, str(src)],
            env=env,
            capture_output=True,
            text=True,
        )
        return res.returncode == 0
    finally:
        src.unlink(missing_ok=True)


def detect_server_backend(cc, sdk_cflags, env):
    has_present_flip = probe_compile(
        cc,
        sdk_cflags,
        '#include "xorg-server.h"\n'
        '#include "xf86.h"\n'
        '#include "present.h"\n'
        "Bool (*probe_flip)(WindowPtr) = present_can_window_flip;\n",
        env,
    )
    has_dispatch_exc = probe_compile(
        cc,
        sdk_cflags,
        '#include "xorg-server.h"\n'
        '#include "xf86.h"\n'
        '#include "opaque.h"\n'
        "int probe_exc(void) { return dispatchException & DE_TERMINATE; }\n",
        env,
    )
    if has_present_flip and has_dispatch_exc:
        return "xorg"

    has_xlibre_api = probe_compile(
        cc,
        sdk_cflags,
        '#include "xorg-server.h"\n'
        '#include "xf86.h"\n'
        '#include "windowstr.h"\n'
        '#include "regionstr.h"\n'
        "CARD32 (*probe_ver)(void) = xorgGetVersion;\n"
        "int probe_win(WindowPtr w) { return w->redirectDraw == RedirectDrawNone; }\n",
        env,
    )
    if not has_xlibre_api:
        raise RuntimeError("SDK failed both Xorg and XLibre feature probes")

    no_legacy_nvidia = probe_compile(
        cc,
        sdk_cflags,
        '#include "xorg-server.h"\n'
        "#ifdef CONFIG_LEGACY_NVIDIA_PADDING\n"
        "#error legacy_nvidia_padding breaks ABI 28.0\n"
        "#endif\n",
        env,
    )
    if not no_legacy_nvidia:
        raise RuntimeError(
            "XLibre SDK has CONFIG_LEGACY_NVIDIA_PADDING enabled (ABI 28.1); ABI 28.0 required"
        )

    return "xlibre"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", required=True, type=Path)
    parser.add_argument("--raster", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--server",
        choices=("auto", "xorg", "xlibre"),
        default="auto",
        help="Expected server family (verified by feature probes)",
    )
    parser.add_argument(
        "--pc-name",
        default="",
        help="Explicit pkg-config package name (defaults to xlibre-server for xlibre, xorg-server for xorg)",
    )
    parser.add_argument("--pkg-config-path", default="", help="Prepend to PKG_CONFIG_PATH")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()

    driver = args.driver.resolve()
    raster = args.raster.resolve()
    output = args.output.resolve()
    if not raster.is_file():
        raise FileNotFoundError(f"Missing raster archive: {raster}")

    env = os.environ.copy()
    if args.pkg_config_path:
        old = env.get("PKG_CONFIG_PATH", "")
        env["PKG_CONFIG_PATH"] = f"{args.pkg_config_path}:{old}" if old else args.pkg_config_path

    pc_name = args.pc_name
    if not pc_name:
        if args.server == "xlibre":
            pc_name = "xlibre-server"
        elif args.server == "xorg":
            pc_name = "xorg-server"
        else:
            has_xlibre = (
                subprocess.run(["pkg-config", "--exists", "xlibre-server"], env=env).returncode == 0
            )
            pc_name = "xlibre-server" if has_xlibre else "xorg-server"

    sdk_cflags = pkg_config(pc_name, "--cflags", env)
    pixman_cflags = pkg_config("pixman-1", "--cflags", env)
    drm_cflags = pkg_config("libdrm", "--cflags", env)
    drm_libs = pkg_config("libdrm", "--libs", env)

    backend = detect_server_backend(args.cc, [*sdk_cflags, *pixman_cflags], env)
    if args.server != "auto" and backend != args.server:
        raise RuntimeError(
            f"Configured for {args.server} ({pc_name}), but feature probes detected {backend}"
        )

    targets = [sys.executable, "-I", "-B", str(driver / "tools/build_targets.py")]
    compiler = [args.cc, *shlex.split(subprocess.check_output([*targets, "cpu-flags"], text=True))]
    subprocess.run([*targets, "check-c", *compiler], check=True)
    sources = sorted((driver / "src/xorg").glob("*.c"))
    sources.append(driver / f"src/xorg/server/{backend}/compat.c")

    output.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        *compiler,
        "-std=gnu11",
        "-O2",
        "-fPIC",
        "-shared",
        "-fvisibility=hidden",
        # 64-bit off_t, as Mesa's build and the server's: mmap offsets and dma-buf sizes whole
        "-D_FILE_OFFSET_BITS=64",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
        "-Wno-missing-field-initializers",
        *sdk_cflags,
        *pixman_cflags,
        *drm_cflags,
        f"-I{driver}/src/xorg",
        f"-I{driver}/src/raster",
        f"-I{driver}/src/compiler",
        f"-I{driver}/src/gallium/mesa/poulsback",
        f"-I{driver}/include/uapi/poulsback",
        "-o",
        str(output),
        *(str(s) for s in sources),
        "-Wl,-z,lazy",
        "-Wl,--exclude-libs,libpoulsback.a",
        str(raster),
        *drm_libs,
        "-lm",
        "-pthread",
    ]
    subprocess.run(cmd, env=env, check=True)
    print(f"OK build-ddx ({backend}, {pc_name}) -> {output}")


if __name__ == "__main__":
    main()
