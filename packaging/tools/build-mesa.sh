#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run in the pinned i386 Mesa build image at the graphics output directory.
set -eu
export PYTHONPATH=/tool
export PYTHONDONTWRITEBYTECODE=1
# Build parameters (docs/development/building.md#mesa); a release build sets none of them.
# POULSBACK_MESA_NDEBUG: Mesa's b_ndebug, true for a release; false keeps Mesa's assertions.
# POULSBACK_MESA_SELFCHECK: -Dpoulsback-selfcheck, false for a release; true builds the
#   self-check driver and fixtures.
# POULSBACK_MESA_BUILD_TESTS: Mesa's build-tests, false for a release; true also builds the
#   driver's other host fixtures (meson test -C mesa-build --suite poulsback runs them).
# POULSBACK_MESA_TARGETS: ninja targets (space-separated); when set, only they are built and
#   the script ends after them, before the fixtures and the staging.
# POULSBACK_BUILD_TARGETS: tools/build_targets.py, by default the one of this script's tree.
boolean() {
    case $2 in
    true | false) ;;
    *)
        echo "$1 must be true or false, not '$2'" >&2
        exit 2
        ;;
    esac
}
ndebug=${POULSBACK_MESA_NDEBUG:-true}
boolean POULSBACK_MESA_NDEBUG "$ndebug"
selfcheck=${POULSBACK_MESA_SELFCHECK:-false}
boolean POULSBACK_MESA_SELFCHECK "$selfcheck"
build_tests=${POULSBACK_MESA_BUILD_TESTS:-false}
boolean POULSBACK_MESA_BUILD_TESTS "$build_tests"
build() {
    if test -n "${POULSBACK_MESA_TARGETS:-}"; then
        # shellcheck disable=SC2086  # the target list splits at spaces
        ninja -j "$1" -C mesa-build $POULSBACK_MESA_TARGETS
        exit 0
    fi
    ninja -j "$1" -C mesa-build
}
deps=$PWD/mesa-deps
export PKG_CONFIG_PATH="$deps/lib/pkgconfig:$deps/share/pkgconfig"
targets=${POULSBACK_BUILD_TARGETS:-$(dirname -- "$0")/../../tools/build_targets.py}
cpu_flags=$(python3 -I -B "$targets" cpu-flags)  # a plain assignment: set -e stops on a helper failure
export CFLAGS="$cpu_flags -D_FILE_OFFSET_BITS=64"
export CXXFLAGS="$CFLAGS"
# Meson's C and C++ compilers with these flags must target the baseline. Word splitting
# is intended: Meson splits CC and CXX too (CC="ccache gcc").
# shellcheck disable=SC2086  # split as Meson splits them
python3 -I -B "$targets" check-c ${CC:-cc} $CFLAGS
# shellcheck disable=SC2086  # split as Meson splits them
python3 -I -B "$targets" check-c++ ${CXX:-c++} $CXXFLAGS

# Mesa needs only the protocol XML. Without pkg-config the optional wayland-scanner
# is not found, so 1.49 skips its enum headers, whose --strict run fails on
# scanners older than 1.24 (Debian 13: 1.23 lacks the "frozen" attribute).
PKG_CONFIG_LIBDIR=/nonexistent PKG_CONFIG_PATH='' python3 -m mesonbuild.mesonmain setup \
    wl-build wayland-protocols --prefix="$deps" --libdir=lib -Dtests=false --wrap-mode=nofallback
ninja -C wl-build install

# -Doptimization=2 below, in place of the release build's -O3, and what -O2 leaves out
# (MESA_LOOP_FLAGS in build_targets.py).
loop_flags=$(python3 -I -B "$targets" mesa-loop-flags)
export CFLAGS="$CFLAGS $loop_flags -ffunction-sections" CXXFLAGS="$CXXFLAGS $loop_flags -ffunction-sections"
order=$(cd -- "$(dirname -- "$0")" && pwd)/mesa-order.ld
test -f "$order"
# The library $1 has the listed functions side by side: 700 KiB of them, not a stray few.
ordered() {
    size=$(readelf -SW "$1" | sed -n 's/.* \.text\.first *PROGBITS *[0-9a-f]* [0-9a-f]* \([0-9a-f]*\) .*/\1/p')
    test $((0x${size:-0})) -ge 524288 || {
        echo "build-mesa: $1 has 0x${size:-0} bytes in .text.first (mesa-order.ld)" >&2
        exit 1
    }
}

# alpine-x86 (lock "mesa_layout": "system"): Alpine packages no libglvnd, so this Mesa
# replaces the system Mesa set (libGL, libEGL, GLES, libgbm, DRI) with matching sonames.
# softpipe (no LLVM) is the software fallback without a GMA 500/600 and in QEMU.
# The glvnd entrypoint fixture does not apply; the loader fixture still runs, and the
# soname check below replaces the glvnd vendor layout check.
if test "${POULSBACK_MESA_LAYOUT:-glvnd}" = system; then
    export LDFLAGS="-Wl,-Bsymbolic-functions -Wl,-T,$order"
    python3 -m mesonbuild.mesonmain setup mesa-build mesa-source \
        --prefix=/usr --libdir=lib --buildtype=release -Doptimization=2 \
        -Db_ndebug="$ndebug" -Dpoulsback-selfcheck="$selfcheck" \
        -Dgallium-drivers=poulsback,softpipe '-Dvulkan-drivers=[]' \
        -Dplatforms=x11,wayland -Dlegacy-wayland=bind-wayland-display \
        -Dglx=dri -Degl=enabled -Dgbm=enabled \
        -Dopengl=true -Dgles1=enabled -Dgles2=enabled -Dglvnd=disabled \
        -Dllvm=disabled -Dgallium-va=disabled -Dbuild-tests="$build_tests" -Dwrap_mode=nofallback
    build "$1"
    python3 -m mesonbuild.mesonmain test -C mesa-build --no-rebuild --print-errorlogs \
        poulsback-loader-refusal
    DESTDIR=$PWD/mesa-install python3 -m mesonbuild.mesonmain install -C mesa-build --no-rebuild --quiet
    # The runtime as a /usr tree (symlinks kept); packaging installs it as is. libgallium
    # goes to /usr/lib as in Alpine's Mesa, so GLES (no RUNPATH) finds it too.
    mkdir -p mesa/lib mesa/share
    cp -a mesa-install/usr/lib/gbm mesa-install/usr/lib/dri mesa/lib/
    cp -L "mesa-install/usr/lib/poulsback/libgallium-poulsback-$(cat mesa-source/VERSION).so" mesa/lib/
    ordered mesa/lib/libgallium-poulsback-*.so
    # libgbm falls back to the "dri" backend for any other DRM driver (QEMU, softpipe).
    ln -s poulsback_gbm.so mesa/lib/gbm/dri_gbm.so
    cp -a mesa-install/usr/share/drirc.d mesa/share/
    # Replaces the glvnd vendor layout check: each system library keeps its soname.
    for so in libGL.so.1 libEGL.so.1 libGLESv1_CM.so.1 libGLESv2.so.2 libgbm.so.1; do
        cp -a mesa-install/usr/lib/"${so%.so.*}".so.* mesa/lib/
        soname=$(readelf -d "mesa/lib/$so" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
        test "$soname" = "$so" || { echo "build-mesa: $so has soname '$soname'" >&2; exit 1; }
    done
    test -f mesa/lib/dri/swrast_dri.so -a -f mesa/lib/dri/poulsback_glx_dri.so
    exit 0
fi

# The glvnd vendor "poulsback": libEGL/libGLX vendor libraries, the GBM backend
# and the DRIL stub find the private libgallium through their RUNPATH.
# -Bsymbolic-functions: each library's calls to its own exported functions bind
# inside it, with no PLT hop and no interposition by a same-named export of
# another Mesa (system libEGL_mesa, libgallium) loaded in the same process.
# -Dlegacy-wayland=bind-wayland-display: a compositor's EGL display (Weston 10) offers the
# wl_drm global, the only way libva 2.17's Wayland backend learns the DRM device.
export LDFLAGS="-Wl,-Bsymbolic-functions -Wl,-T,$order"
python3 -m mesonbuild.mesonmain setup mesa-build mesa-source \
    --prefix=/usr --libdir=lib --buildtype=release -Doptimization=2 \
    -Db_ndebug="$ndebug" -Dpoulsback-selfcheck="$selfcheck" \
    -Dgallium-drivers=poulsback '-Dvulkan-drivers=[]' \
    -Dplatforms=x11,wayland -Dlegacy-wayland=bind-wayland-display \
    -Dglx=dri -Degl=enabled -Dgbm=enabled \
    -Dopengl=true -Dgles1=enabled -Dgles2=enabled \
    -Dglvnd=enabled -Dglvnd-vendor-name=poulsback \
    -Dllvm=disabled -Dgallium-va=disabled -Dbuild-tests="$build_tests" -Dwrap_mode=nofallback

build "$1"
# The libglvnd entrypoint patch fixture and the loader fixture, whose ledger dump
# tiles this Mesa's pipe_caps, run on every release build.
python3 -m mesonbuild.mesonmain test -C mesa-build --no-rebuild --print-errorlogs \
    poulsback-glvnd-patch poulsback-loader-refusal
DESTDIR=$PWD/mesa-install python3 -m mesonbuild.mesonmain install -C mesa-build --no-rebuild --quiet

# The runtime, relative to the target's library directory (egl_vendor.d goes
# to /usr/share/glvnd); packaging owns the final paths.
mesa_version=$(cat mesa-source/VERSION)
lib=mesa-install/usr/lib
mkdir -p mesa/poulsback mesa/gbm mesa/dri mesa/egl_vendor.d
cp -L "$lib/libEGL_poulsback.so.0" "$lib/libGLX_poulsback.so.0" mesa/
cp -L "$lib/poulsback/libgallium-poulsback-$mesa_version.so" mesa/poulsback/
ordered "mesa/poulsback/libgallium-poulsback-$mesa_version.so"
cp -L "$lib/gbm/poulsback_gbm.so" mesa/gbm/
cp -L "$lib/dri/poulsback_glx_dri.so" mesa/dri/
cp mesa-install/usr/share/glvnd/egl_vendor.d/10_poulsback.json mesa/egl_vendor.d/
# The wl_drm support is in: EGL dispatches eglBindWaylandDisplayWL and creates the wl_drm global,
# GBM imports its buffers (wayland-server calls appear only with -Dlegacy-wayland).
# shellcheck disable=SC2015  # the report is meant for any of the three failing
grep -q eglBindWaylandDisplayWL mesa/libEGL_poulsback.so.0 &&
    readelf --dyn-syms -W mesa/libEGL_poulsback.so.0 | grep -qw wl_global_create &&
    readelf --dyn-syms -W mesa/gbm/poulsback_gbm.so | grep -qw wl_resource_instance_of || {
    echo "build-mesa: libEGL_poulsback or poulsback_gbm lacks wl_drm (-Dlegacy-wayland)" >&2
    exit 1
}
