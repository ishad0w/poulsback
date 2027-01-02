# Building

The [CPU libraries](#cpu-libraries) are the first build: they need no external driver sources. The
[Debian 12 i386 VM](#debian-12-i386-vm) is the environment for everything else.

The [tool index](tools.md) explains individual entry points. [Tests](tests.md)
owns fixture selection and the meaning of their results.

## Build environment

Host tools and CPU checks run on a Linux workstation. Target compilation uses the explicitly
selected ABI, toolchain and locked inputs.

Debian 12 i386 is the current build environment; an ABI-compatible build environment is separate
from the environment used to qualify kernel runtime or physical GPU behavior.

These recipes require no particular host path or physical device.

## Upstream Linux kernel packages

The [standalone kernel build](#kernel-dependencies) produces the payload for
the kernel image and headers packages. On Debian i386, run the repository's
package recipe with that payload (release, package version, payload, output
directory, the userspace API level from `packages.json` and Debian's architecture). The release must be the one the payload
holds under `modules/`, the Linux version of the [source lock](../../kernel/linux/6.1/sources.lock.json) with `-poulsback`:

```sh
version=$(python3 -I -B -c 'import json; print(json.load(open("kernel/linux/6.1/sources.lock.json"))["version"])')
sh packaging/targets/debian/package-kernel.sh "$version-poulsback" "$version-1~ID" \
  ../kernel-build/payload ../bookworm-kernel-debs 1 i386
```

Each target uses its distro's stock kernel layout and hooks, so the stock boot
loader, initramfs and old-kernel cleanup handle our kernel like any other:

| Target | Layout | Hooks and cleanup |
| --- | --- | --- |
| Debian 12 / 13 | `linux-image-<rel>`: `/boot/vmlinuz-<rel>`, `config-`, `System.map-`, `/usr/lib/modules/<rel>` (Debian 12: `/lib/modules/<rel>`); `linux-headers-<rel>` | `linux-base` and `/etc/kernel/{pre,post}{inst,rm}.d`, `header_postinst.d`; `apt autoremove` keeps the running and the newest kernels |
| Void | one `linux-poulsback` package per release, created with `--preserve` | `kernel-hooks` runs `/etc/kernel.d`; `vkpurge` removes old releases |
| Gentoo | overlay `sys-kernel/poulsback-kernel-bin` (`kernel-install`, `SLOT=${PV}`) | `installkernel`; `emerge --depclean` |
| Alpine | `/boot/vmlinuz-<rel>` and `/lib/modules/<rel>` | the triggers of Alpine's `kmod` (`depmod`), `mkinitfs` (`/boot/initramfs-<rel>`) and boot loader (`syslinux`: `update-extlinux`; `grub`: `update-grub`) |

The recipes above use their distribution's kernel hooks and leave the boot default to the
administrator.

The early driver load lives in one unversioned package, because every installed release would own a
path in its own kernel package.

- **Debian and Void:** each kernel package depends on `poulsback-initramfs`.
- **Gentoo:** the unslotted `poulsback-bin` ships the same files for every kernel slot.

An initramfs-tools hook (`/usr/share/initramfs-tools/hooks/poulsback`, Debian) and a dracut module
(`/usr/lib/dracut/modules.d/90poulsback`, all three) copy `poulsback.ko` into the image of a kernel
that carries it. They do nothing for any other kernel.

The package's postinst (Gentoo: `pkg_postinst`) runs `packaging/files/initramfs/refresh.sh`. That
script rebuilds the image of each installed kernel with the module whose image lacks it. It uses the
image's own generator: `update-initramfs -u -k`, or `dracut --force` for an image dracut made.

The package's removal (Debian's postrm on remove and purge, Void's REMOVE, Gentoo's `pkg_postrm`
once the module is unmerged) runs `drop.sh`, which rebuilds the images holding the module the same
way.

Alpine's unversioned `poulsback-boot` installs `/usr/lib/modules-load.d/poulsback.conf` for OpenRC's
`modules` service.

Nothing blocks `gma500_gfx`, and no package edits a user's initramfs or display manager
configuration ([driver start at boot](../using/troubleshooting.md#driver-start-at-boot)).

**Alpine boot loaders.** The packages depend on no boot loader. The installed one lists the kernel
through its own trigger, with the options of Alpine's own entry, after every change in `/boot`:

- **extlinux** (the installer's default on BIOS): `/etc/update-extlinux.conf` gives the options.
  `/usr/share/kernel/poulsback/kernel.release` in `poulsback-boot` names the newest Poulsback
  kernel, so its entry has the label `poulsback` in every release.
- **GRUB** (the installer's default on EFI): `10_linux` lists it.
- **Neither:** the kernel's install hook prints the two files to name in an entry of your own.

**Owner of the files.** The builds run as the calling user. `packaging/tools/package-native.sh`
gives the whole payload to root before a recipe packages it, and `dpkg-deb --root-owner-group` does
so on Debian. Void's and Alpine's kernel packages also run `packaging/files/kept-files.sh`: it gives
root the files that an upgrade keeps from releases up to 0.20261217, which belong to uid 1000.

Use a new output directory for each package version.

The same unversioned package (`poulsback-initramfs`; Alpine's `poulsback-boot`; Gentoo's
`poulsback-bin`) carries the notices from `packaging/files/notice`:

- the script `/usr/libexec/poulsback/notice`;
- the udev rule `70-poulsback-sleep.rules` that runs it when the driver refuses system sleep (a
  `POULSBACK_SLEEP` change event on the card);
- the XDG autostart entry `poulsback-notice.desktop` that tells a desktop user, once per boot, that
  a kernel without the driver runs or that sleep was refused.

For a refusal that lasts until reboot, the sleep notice holds a logind (or elogind) sleep inhibitor
naming the reason ([when suspend is refused](../using/limits.md#when-suspend-is-refused)); any other
refusal is only logged. The notices change neither the boot entry nor a user's configuration.

The same package carries the boot script and the systemd unit of the
[CPU power settings](../hardware/cpu-power.md) (`packaging/files/cpu-power-control`), which stay off
until the administrator configures and enables them.

### Signed release candidates

The [kernel package builder](../../packaging/build.py) uses the signed Linux archive
of the packaged [series](#kernel-series), 6.1. The
[source lock](../../kernel/linux/6.1/sources.lock.json) records the archive, signing key and
config.

The [package lock](../../packaging/release.lock.json) names the locally loaded i386 build image by
digest. Those images exist only where they were built: elsewhere, build them first and add
`--images ../images.json` to the command ([packages on GitHub](#packages-on-github) shows how).

The command takes a directory containing the locked Linux tarball and its detached signature.

```sh
python3 -I -B packaging/build.py --target debian-12-i386 --series 6.1 \
  --inputs ../kernel-inputs --output ../bookworm-kernel --kernel-only
```

A target that the lock disables is in no `--matrix`, no release and no GitHub run; it builds only by
its name (`--target`).

The checkout must be clean. Preparation verifies the upstream signature and
patch application. Compilation runs with the container network disabled.
The output contains kernel image and headers DEBs, a locally signed APT
candidate, their receipt and corresponding source.

For the full stack, the same `--inputs` directory also needs the Mesa archive
([graphics lock](../../src/gallium/graphics.lock.json)) and, from the
[package lock](../../packaging/release.lock.json), the Wayland protocol archive, the archive of each
application under the target's `apps`, and the three files listed under `xlibre`.
`tools/check-inputs.py release` fetches all of them and the pinned Meson package
([packages on GitHub](#packages-on-github)). The `xlibre` files:

- `xorgproto-2025.1.tar.xz`
- `xlibre-xserver-25.2.3.tar.gz`
- `xlibre-xf86-input-libinput-25.0.1.tar.gz`

Pass the pinned Meson Python package directory as `--meson` and omit `--kernel-only`. Full builds
verify all three XLibre inputs, including on targets that only stage an XLibre SDK.

The targets share a Mesa source pin, Poulsback checkout, and Linux source and patch set.
Each uses its own userspace SDK. The candidate signing keys are for local validation.

Shared build helpers live in `packaging/tools/`, the application patches in
`packaging/patches/`, the Mesa patches in `src/gallium/mesa/patches/`, and shared install files in
`packaging/files/`.
`packaging/targets/` holds native package recipes, repository indexes and
distro-specific install hooks. Guest fixtures live in `packaging/tests/`.

Build options:

- `--jobs` (1 to 16) bounds the parallel jobs.
- `--build-epoch` fixes the shared UTC timestamp.
- `--prepare-only` stops after input verification and source preparation.
- `--ccache DIR` compiles the kernel through [ccache](#kernel-compiler-cache).
- `--arch` is for `--stage kernel` alone, a job of the [packages workflow](#packages-on-github):
  `x86_64` instead of `i686`.

Use `--matrix` in place of `--target` and `--series` to run the enabled targets and kernel series
with one UTC build timestamp. The runner compiles each series' kernel once for each architecture
(`linux-<series>` for i686, `linux-x86_64-<series>`) and passes a read-only kernel payload to every
target adapter of it. Native headers include host tools compatible with the target
libc. The matrix currently uses Linux 6.1.

The runner also writes `release-linux-<series>.json` with the one release id and the manifest digest
of every target. A release id `YYYYMMDD-<commit7>-<seconds>` is rendered in each version grammar:

- **Debian:** `0~utc<day>.<seconds>+g<commit>~debNN` (kernels `<kver>-1~utc…`; the suite suffix lets
  a dist-upgrade move to the newer suite's build)
- **XBPS:** `0.<day>.<seconds>_1`
- **Gentoo:** `0.<day>.<seconds>`
- **Alpine:** `0.<day>.<seconds>-r0`, the kernel packages included

The Void and Gentoo kernel packages put the kernel version in place of the leading `0`
(`<kver>.<day>.<seconds>`).

The lock also enables Alpine. The target adapter builds and indexes its APKs. An enabled
recipe establishes the available build target. Use a signed candidate from a build or
publisher for installation.

| Target | Candidate repository | Recovery kernel |
| --- | --- | --- |
| Debian 12 i386 | APT suite `bookworm` | Standard Bookworm 686 PAE kernel |
| Debian 13 i386 | APT suite `trixie` | None: Debian 13 has no i386 kernel; experimental full i386 installation |
| Debian 12 and 13 amd64 | APT suites `bookworm` and `trixie` | Debian's amd64 kernel |
| Void i686 and x86_64 | Signed XBPS index | Void stock kernel |
| Alpine x86 and x86_64 | Signed APK index | Alpine LTS kernel; `poulsback-mesa` replaces the system Mesa (no libglvnd on Alpine) |
| Gentoo i686 | Signed overlay (Manifest via gemato) with prebuilt `distfiles/<release-id>/` (binaries only) | Gentoo merged-usr OpenRC with the stock Gentoo kernel |

Alpine packages no libglvnd, so `poulsback-mesa` there is a complete Mesa (`libGL`, `libEGL`, GLES,
`libgbm`, DRI) that provides and replaces Alpine's `mesa`, `mesa-egl`, `mesa-gl`, `mesa-gles`,
`mesa-gbm` and `mesa-dri-gallium`, with softpipe as the software renderer without a Poulsback GPU.

Remove `mesa-dev`, `mesa-rusticl`, `mesa-va-gallium` and `mesa-vulkan-*` first: they require
Alpine's exact Mesa version.

`poulsback-mesa` provides the Mesa names, so apk keeps it for them after the stack goes, and prefers it
to Alpine's Mesa while its version is newer. Without the Poulsback repository,
`apk add '!poulsback-mesa'` and then `apk del poulsback-mesa` swap Alpine's Mesa back
([Remove Poulsback](../using/install.md#remove-poulsback)).

The DDX package's `10-poulsback.conf` selects the Poulsback DDX for a DRM device of the kernel's
Poulsback driver, so the recovery kernel's device keeps the server's default driver. A local
`Device` section with `Driver "poulsback"` overrides that; remove it before using Xorg on the
recovery kernel.

The package keeps the administrator's Xorg files.

Boot the recovery kernel before removing or replacing kernel packages on Alpine.

See [Video](../internals/video/va-driver.md) for the MSVDX firmware (poulsback, built into the module).

Enable the local candidate repository and trust its test key before installing.
Install `poulsback` via APT, XBPS or APK.

In the Gentoo merged-usr OpenRC profile, add the
overlay, accept its `~x86` keyword and install `x11-drivers/poulsback-bin` (it pulls the
slotted `sys-kernel/poulsback-kernel-bin`; nothing is compiled). Keep the stock kernel as the
recovery entry.

On targets with libglvnd, `poulsback-mesa` installs the `poulsback` vendor
alongside system Mesa, which continues serving other GPUs.

Select the installed Poulsback kernel at boot. The distribution's boot loader scripts list
installed kernels.

- **Alpine:** the stock kernel stays the default, in extlinux while `default=` names an installed
  one (`default=lts`) and in GRUB because `lts` sorts above a version number.
- **Debian 12:** the Poulsback kernel (6.1.N, a point release above 0) sorts above the stock
  6.1.0-NN kernels, so GRUB
  boots it first.
- **Debian 13 i386:** it has no kernel of its own.
- **Debian 13 amd64:** Debian's kernel (6.12) sorts above the Poulsback one, so GRUB boots Debian's first.

If a newer stock kernel sorts first, select `Linux <release>` for Poulsback under
**Advanced options** (on Alpine, in the top-level menu). This applies to
the Void stock kernel and to newer kernels on systems such as MX Linux and antiX.

### Packages on GitHub

The [packages workflow](../../.github/workflows/packages.yml) builds every enabled target of the
release lock after each merge to `main` that changes packaged inputs; documentation and test-only
changes start no run.

A run is the same build as `--matrix`, split into jobs:

1. The kernel once per series and architecture in that architecture's Debian 12 image, and each
   target's userspace stack in parallel with it. The next step waits for all kernels. Where one failed,
   the targets of the other architecture are still packaged, and the run fails.
2. Then, per target:

    - the packages;
    - the format's linter (lintian, `apk verify`, gemato; pkgcheck reports without failing; for
      XBPS the index, the signature files and each package's
      [configuration files](#graphics-packages));
    - an install of the recommended selection into a clean container of the distribution
      ([package-check.py](../../packaging/tests/package-check.py)), where every installed module must
      still carry the kernel build's signature. On Void also an upgrade over an
      edited configuration file; on Alpine also the menus of extlinux and GRUB, the switch between
      Xorg and XLibre, the removal and an install without either boot loader.

One build epoch, the merge commit's time, gives every job the same versions; a rerun of the same
commit gives the same versions.

The jobs cache the release inputs (`build/inputs`, keyed by the locks) and the kernel job its
[compiler cache](#kernel-compiler-cache). Each kernel job restores its kernel's newest cache,
builds with `--ccache build/ccache` and a 1 GB limit (`max_size` in the directory's `ccache.conf`),
prints the statistics and saves its cache under the run's own key. GitHub keeps 10 GB per
repository and evicts the least recently used caches past that, so the inputs and the newest kernel
caches stay. A run without a cache (the first, or after an eviction or 7 days unused) compiles the
whole kernel; a later run compiles the sources that changed and the objects that include the
release string (`init/version.o`, every module's `.mod.o`), which changes with every commit. The
release string is also part of the kernel configuration, so ccache preprocesses every other source
again before it finds the object.

The artifacts keep the `--matrix` layout, one per target, plus the release index, `SHA256SUMS` and
the corresponding sources, and are kept for 90 days.

The index covers every target that built, also when another target failed; the run's summary gives
each planned target's verdict. A target that did not build or failed its checks makes the run fail,
and so does a built target whose kernel or graphics sources, or the sources of the applications it
built, are not named in its manifest or not among the run's archives.

Nothing is published. The candidates are signed with throwaway keys made by the run; the release
keys sign only at publication.

The build images come from recipes under [packaging/images](../../packaging/images/), one directory
per target:

- a multi-stage Dockerfile with the base image pinned by digest and the distribution's archive read
  at a fixed snapshot where it has one;
- `images.json`, which maps each image role of the release lock to a stage.

[images.py](../../packaging/images/images.py) tags each stage
`REGISTRY/poulsback-build:TARGET-STAGE-HASH`, where the hash covers the target's recipe directory
and the tool's recipe format version; a run after a merge builds and pushes the tags its registry
lacks before the builds start. A run started by hand (`workflow_dispatch`) only uses images that
exist. Of the merges that wait behind a running build, only the newest is built.

`images.py copy --from OLD --registry NEW` moves the images to another registry without rebuilding
them (same tags and digests), for example when the repository moves to another owner; make the new
packages public and connect them to the repository before its first run.

The same images build locally. Build the images of every enabled target:

```sh
python3 -I -B packaging/images/images.py build --registry localhost/poulsback
```

To build for one target, give `build` and `refs` the options `--target TARGET --target
debian-12-i386` (the Debian 12 image builds the kernel; for
[amd64](#64-bit-systems) it is the target's own), and give `build.py` `--target TARGET
--series 6.1` in place of `--matrix`.

Write their references to a file:

```sh
python3 -I -B packaging/images/images.py refs --registry localhost/poulsback > ../images.json
```

Fetch the locked release inputs:

```sh
python3 -I -B tools/check-inputs.py release --inputs ../inputs
```

Build the packages:

```sh
python3 -I -B packaging/build.py --matrix --images ../images.json --inputs ../inputs \
  --meson ../inputs/meson/mesonbuild --output ../packages
```

Only the image job logs in to the registry, to push. The other jobs pull anonymously, which public
packages allow; while the repository is private they log in too.

`--images` replaces the release lock's local image IDs with those references and records the digest
of each image in the receipts.

Changing a recipe changes its tags, so the next run builds the new images; old tags stay until
removed from the registry.

#### Kernel compiler cache

`--ccache DIR` compiles the kernel (the kernel stage or a build with `--target`/`--matrix`) through
ccache with its cache in `DIR`, created when missing and mounted into the build container. It needs
`--images` with the Debian 12 images of the architectures it builds: their kernel image holds ccache,
the release lock's local images do not. Without the option no compiler cache is used.

```sh
python3 -I -B packaging/images/images.py build --registry localhost/poulsback --target debian-12-i386
python3 -I -B packaging/images/images.py refs --registry localhost/poulsback \
  --target debian-12-i386 > ../images.json
python3 -I -B packaging/build.py --stage kernel --series 6.1 --build-epoch "$(date +%s)" \
  --images ../images.json --inputs ../inputs --output ../kernel --ccache ../ccache
```

Kbuild's `gcc` (also `HOSTCC`) resolves to the image's ccache links. A hit is the object that the
same compiler made from the same preprocessed source and flags in the same container path, so the
outputs equal those of a build without the cache; a source that includes a file with `.incbin` (the
module-signing certificate) always compiles. The per-build signing key still differs between any two
builds. `DIR/ccache.conf` sets the cache's limits (`max_size = 1G`); the kernel receipt records
`"kernel_ccache": true` and `ccache-stats.log` beside it gives this build's statistics.

### Module version

The package build gives the module the version `0.<day>.<seconds>`, for example `0.20261220.3723`,
from the release id that every package's version carries in its own grammar, and records it as
`release` in its receipts. `modinfo -F version poulsback` and `/sys/module/poulsback/version` show
it. The commit is in the packaged kernel's release (`uname -r`).

`tools/build-kernel.py`, run by hand in a Git checkout, gives the module the version `git-<commit>`
(the commit's first eight digits), for example `git-0123abcd`, so that a report about it names its
source. `-changed` follows when a file that goes into the build differs from that commit: a module
source, the series' configuration, or the builder itself. The build report records it as
`module_version`. `--no-module-version` leaves it out, to compare the modules of two commits.

Any other module has no version: one built outside a Git checkout, as in the
[reference container](#reference-kernel-container), or by a tool that loads the builder without
naming one, as `make check` and `make check-kernel` do. The program says so when it finds no commit.

This checks a candidate:

```sh
python3 -I -B packaging/tests/check-candidate.py CELL OUTPUT --manifest-sha256 SHA \
  --key-sha256 SHA --upstream-kernel ARCHIVE
```

It does the following:

- verifies every package's signature chain against the pinned repository key and manifest digest;
- checks that every package has the release's version (the pinned XLibre packages keep their own;
  Gentoo's replacement applications add the release to the upstream version);
- checks the packaged kernel and module against the shared payload;
- refuses shipped source other than the stock kernel headers;
- checks that each DDX package (not on Gentoo) ships `10-poulsback.conf`;
- checks that every package carries its copyright file (and the GPL-2 text where that file points to
  Debian's copy);
- checks that every packaged file and directory belongs to root, that nobody else can write it, and
  that only the X server's wrapper is setuid;
- builds a probe from the packaged headers using the target SDK.

Three helpers prepare the guest disks:

- **`build-vm-disk.sh`** writes a root filesystem archive into the partition of an existing disk
  image of exactly 8 GiB (8589934592 bytes) with one DOS partition at sector 2048, which you create
  first (run the script as root in a disposable container):

    ```sh
    sh packaging/tests/build-vm-disk.sh ARCHIVE DISK OWNER
    ```

- **`install-vm-grub.py`** boots that disk once in QEMU to install GRUB natively:

    ```sh
    python3 -I -B packaging/tests/install-vm-grub.py GUEST --kernel K --initrd I
    ```

    For a 64-bit system add `--arch x86_64`.

- **`seed-bookworm.py`** gives the pinned Debian 12 disk an overlay with an isolated test login:

    ```sh
    python3 -I -B packaging/tests/seed-bookworm.py DISK OUTPUT
    ```

`release-path.py` takes the probe and a disposable installed QEMU guest (Debian 12, Debian 13, Void,
Gentoo or Alpine) and walks a user's path (see `--help` for the guest, key, probe and work
arguments; `--kvm` uses KVM):

```sh
packaging/tests/release-path.py TARGET MODE --cell CELL ...
```

The guest disks of the 32-bit targets are pinned under `qemu_inputs` in the package lock, by hash
only: the lock gives no download address, and the script refuses any other disk. For a target
without a pin, which the 64-bit ones are, it takes any disk of that distribution and says so.

The modes:

- **`upgrade`** has these steps:

    1. Installs the common `poulsback` package (which must pull `poulsback-xorg`) and boots the
       candidate.
    2. The first of six newer releases from `synthetic-kernels.py` upgrades that Xorg stack, which
       must move every Poulsback package to the new version and keep the graphics layout.
    3. The Xorg/XLibre and Wayland switches (on Gentoo, before step 2 and without XLibre: only the
       `xorg` USE flag off and on).
    4. The other five releases while the candidate's kernel runs.
    5. The distro's stock kernel cleanup.
    6. Purge.

    Alpine updates its kernel from the stock kernel, and Xwayland stays installed across the XLibre
    switch, which must report no apk error. The Alpine guest boots with GRUB. extlinux's menu is
    checked only in the [package check](#packages-on-github); no test boots from it.

- **Early load (`fresh`, `upgrade`):**

    - After the boot into the candidate kernel, its initramfs holds `poulsback.ko`, and a dracut
      image also the `poulsback` dracut module: Void's own `drm` module already copies every KMS
      driver into its generic images.
    - A rebuild of the stock kernel's image names nothing of Poulsback and adds no module.
    - On Alpine, `poulsback.conf` is in `modules-load.d`, `modules` is in the boot runlevel and
      loaded the module (the guest has no GMA500, so nothing else does), and the stock kernel's
      `modprobe -q` is silent.
    - The Debian and Void upgrades also check that removing `poulsback-initramfs` (forced past the
      kernels that depend on it) takes our addition out of the kernel's image (the module on Debian,
      the `poulsback` dracut module on Void, whose own `drm` module keeps every KMS driver) and its
      reinstall puts it back.
    - The Gentoo and Alpine upgrades run the early-load checks after the boot into the candidate.
    - The guests have no GMA500, so binding before the display manager is checked on the boards.

- **`fresh`:** installs on the stock system.

    On Debian it then adds a repository of file-less stand-ins for antiX's XLibre server
    (`xserver-xlibre-core` 2:25.2.2 and a later 2:25.2.9, with its commons and their XLibre-only
    `xorg.conf.d` conffile) and switches to XLibre and back:

    - the Poulsback server must win through the `poulsback` package's apt pin;
    - `x11-common` and `xserver-common` must stay;
    - no antiX package or conffile may remain;
    - no package may be left in the config-files state except Debian 12's `xserver-xorg`
      metapackage, which the XLibre switch removes.

- **`dist-upgrade`:** moves Debian 12 with the stack to Debian 13.
- **`piuparts`:** runs Debian's piuparts on each selection in a clean chroot in the guest.

The `fresh` and `upgrade` modes start from a system with the distribution's Mesa installed and end
with the purge that [Remove Poulsback](../using/install.md#remove-poulsback) describes:

- No Poulsback package may remain.
- The same Mesa packages must be installed and own the system GL files (`libEGL_mesa`,
  `libGLX_mesa`, `libgbm` and Mesa's EGL vendor file; Alpine's `libGL`, `libEGL`, `libGLESv2` and
  `libgbm`) as before the install.
- Every pre-existing `/etc` file and GRUB's configuration must be unchanged afterwards.

Only the test guest runs `grub-reboot`.

`package-check.py --relations` checks the server and DDX relations of a Debian or Void matrix
candidate in containers. The packages run on GitHub does not ask for it, because the check has not
yet run on real packages; its last line and `result.txt` name the relations only when they were
checked. `release-path.py` walks the Xorg/XLibre switch on every target except Gentoo, where it
turns the `xorg` USE flag off and on again and does not test XLibre.

Hardware graphics qualification uses the target GPU.

## Reference kernel container

The [kernel container](../../tools/ci/Dockerfile.kernel) builds Poulsback Linux
6.1 and its i686 module through `tools/build-kernel.py`. It uses the locked
upstream sources and kernel build flags. An x86-64 Linux host with 32-bit
execution support can run the i386 build without using a device.

From the repository root, with Docker Buildx installed:

```sh
docker buildx build --platform linux/386 \
  --file tools/ci/Dockerfile.kernel \
  --build-arg SOURCE_REVISION="$(git rev-parse HEAD)" \
  --output type=local,dest=../kernel-artifacts .
```

The source revision identifies the base checkout. The build report records the actual source hashes,
including uncommitted changes. The output contains the module, report, package list, build evidence
and SHA-256 checksums. Check those checksums from the output directory:

```sh
sha256sum -c SHA256SUMS
```

Dependency retrieval needs network access. The container copies the driver
sources and build tools. Compilation uses the files pinned by the [Linux
source lock](../../kernel/linux/6.1/sources.lock.json) with networking disabled. Kernel
runtime, GPU and suspend behavior require separate device checks.

## Build targets and compatibility

`--build-target i686` selects the explicit i686 baseline
(`I686_CPU_FLAGS` in [build_targets.py](../../tools/build_targets.py)) for CPU
builds. `--build-target host` selects ordinary host CPU checks. The kernel
builder uses the checked-in i686 PAE configuration for the project kernel.
The Mesa/DDX build route is described [below](#mesa).

The module's sources are also built and checked for x86_64, which Tunnel Creek's Atom E640 and the
Cedar Trail processors can run: [`make check-series ARCH=x86_64`](tests.md#other-kernel-series).
The packages for [64-bit systems](#64-bit-systems) are x86_64. `ARCHITECTURES` in `build_targets.py` is the one list of what the builds, checks
and packages have to know of an architecture: its ELF class, machine and relocations, the CPU flags
and library directory of the user space, the size of a kernel stack, the container platform and
Debian's and Alpine's names.

The common compiler, raster, UAPI and renderer are shared across targets.
`kernel/gma500/` and `kernel/integration/` own Linux API/KMS integration, and
`kernel/linux/<series>/` the Linux inputs; the existing
Mesa overlay owns the matched Gallium integration. One i686 kernel ABI and its shared
build inputs serve the distro-specific package adapters.

The kernel builder records the hash of every project source, recipe file and licence text before it
creates the output directory. It verifies and extracts the locked Linux archive and puts the module's
sources in the place of its `drivers/gpu/drm/gma500`. After the build it compares
each input and each staged source with its recorded hash and fails when one has changed.

Two different records have different purposes:

| Record | Owner and meaning |
| --- | --- |
| Reference lock | [Linux](../../kernel/linux/6.1/sources.lock.json) and [graphics](../../src/gallium/graphics.lock.json) locks own exact external versions, bytes and hashes. |
| Build receipt | The CPU builder records the selected target (`id`, the i686 `cpu_flags` and `scope`), the compiler and host identity, actual commands and outputs; the kernel builder records the source, recipe and toolchain identities, actual commands and outputs. Dirty source files must be identified by their actual bytes; HEAD alone is insufficient. |

The [build_targets.py](../../tools/build_targets.py) helper holds the CPU baseline of each
architecture (`cpu-flags` and `libdir` print it for shell scripts), the loop flags of
the [Mesa build](#mesa) (`mesa-loop-flags`), the ELF/ABI checks
and the compiler guard (`check-c` and `check-c++` for shell scripts). The user-space builds take
their architecture from the environment variable `POULSBACK_ARCH`, which `build.py` sets to the
target's; without it they build i686. Package dependencies and install hooks stay in the
packaging recipes.

The first portability boundary preserves the following guarantees:

| Existing assumption | Current treatment |
| --- | --- |
| Locked kernel source and configuration | Retained exactly; the build generates `Module.symvers` and the headers from them. Different headers require a compatible source base and API/ownership review, followed by their own checks. |
| Kernel source and configuration | The signed upstream Linux archive and the repository configuration determine the module ABI. Kernel build dependencies are standard system packages. |
| Native i686 kernel build | Still required for the kernel that is released. `ARCH=x86`, baseline flags, final ELF32/EM_386 and the existing stack/warning gates are enforced. Cross-kernel builds are not qualified. |
| Compilation environment | Compile eligibility uses actual 32-bit native userspace and C/C++ ABI/ELF probes. Runtime fixture isolation and device qualification are separate test scopes. |
| Mesa and Xorg inputs | The graphics lock records the Mesa release source. The i686 quality checks build Mesa and its generated headers and compile against the declared Xorg development package. |
| Cross/sysroot Mesa builds | Not supported: Mesa builds natively in an environment of the target's architecture. Changing `pkg-config` paths alone would not isolate headers, linker inputs and runtime libraries. |
| Non-GLVND Mesa runtime | Only for a distribution without libglvnd: the `system` layout of `build-mesa.sh` replaces the system Mesa (Alpine). |

The source lock owns the stack policy of each architecture and its source basis. The selected
configuration binds the build. The builder checks the resulting module
and preserves per-function and aggregate stack limits.

Validation fixtures run in designated isolated environments under their own
admission checks. Those checks describe where a test may execute; they are not
a requirement that end users run the reference distro or a virtual machine.
The [test guide](tests.md#kernel-runtime) owns runtime verification. A new build
manifest does not qualify another executing kernel or GPU.

[build_targets.py](../../tools/build_targets.py) defines the CPU flags
`-march=bonnell -mtune=bonnell -mfpmath=sse -mstackrealign
-mmemcpy-strategy=unrolled_loop:64:align,libcall:-1:noalign` and the multiarch library directory
`lib/i386-linux-gnu`. The CPU, Mesa, graphics and package builds read these settings. For x86_64 the
flags are the same without `-mfpmath=sse` and `-mstackrealign`, which its ABI makes needless, and the
directory is `lib/x86_64-linux-gnu`.

The minimum CPU is the first Atom core (Bonnell: SSE2, SSE3, SSSE3 and MOVBE), that of the Z5xx, Z6xx
and E6xx. Cedar Trail's N2000 and D2000 have the next one, Saltwell.

Floating point uses SSE, not x87, and `-mstackrealign` keeps SSE code safe on callers' stacks
without 16-byte alignment (the X server loads the DDX, any VA-API application the VA driver).

The copy strategy keeps copies of variable size or of more than 64 bytes on libc's `memcpy`:
`-mtune=bonnell` alone inlines them as `rep movsl`, whose 4-byte reads halve readback from
write-combined GPU maps; copies of up to 64 known bytes stay unrolled moves. Mesa needs one more
flag for that, because of its [profile](#the-profile).

The kernel is built for the same core (`MATOM`, GCC's `-march=atom`, see
[Kernel configuration](#kernel-configuration)) and stops at boot on a CPU without
MOVBE, which Bonnell and Saltwell Atoms, Silvermont and later Atoms, and Haswell and
later Core processors have.

The same helper's guard compiles a probe with each product build's compiler command (the CPU build's
i686 target, Mesa's C and C++ flags, the DDX and the VA driver) and stops the build unless it:

- targets Linux i386 (any libc), or x86_64 for that architecture, with SSSE3, MOVBE and SSE floating
  point;
- compiles a variable-size copy at `-O2` to a `memcpy` call rather than `rep movs`, as GCC does for
  x86_64 without the copy strategy, too.

So a build that loses the flags fails instead of shipping x87 code or inlined copies.

Every Debian package that ships our machine code, the kernel image included, has a `preinst` with
the one [check](../../packaging/files/cpu-preinst.sh) that refuses to install unless the `flags`
line of `/proc/cpuinfo` lists both `movbe` and `ssse3`, and refuses when `/proc/cpuinfo` cannot be
read (a chroot without `/proc`).

The other targets run the same check before their kernel package unpacks: Void's `INSTALL pre`,
Alpine's `pre-install` and `pre-upgrade`, and Gentoo's `pkg_pretend` (on the running system only,
`ROOT` empty); the `poulsback` package that pulls the graphics stack depends on that kernel. On
Alpine it only warns: apk 3 prints the failure, installs the package and ends with an error code.

The package tests' 32-bit QEMU guests run the `n270` CPU model, which has both; the
[64-bit ones](#64-bit-systems) get them by name.

No distributed artifact uses `-march=native`. ELF32/EM_386 and ILP32 are checked for all i386 ones,
ELF64/EM_X86_64 and LP64 for those of amd64; x32 is accepted for neither.

A 64-bit build machine may run the explicitly selected CPU-only suites with a working multilib
compiler, for example:

```sh
python3 -I -B tools/build-userspace.py --build-target i686 \
  --cc 'gcc -m32' --component use-encode --output /path/to/cpu-check
```

This does not enable kernel or Mesa cross compilation. Build-machine tools, target userspace,
executing kernel and physical GPU remain separate identities. A container uses its host kernel; it
cannot qualify another kernel's runtime.

No build command loads a module, changes loader defaults, starts GPU work or removes a
stock/recovery driver.

The [package recipes](#upstream-linux-kernel-packages) cover installation and rollback for the
project kernel. Add support through trusted inputs, actual builds and dependency checks, appropriate
runtime and package tests, then separate device qualification before extending the claimed scope.

Report BUILD, CPU TESTED, KERNEL RUNTIME TESTED, HARDWARE and PRESENTATION separately.

### 64-bit systems

The targets `debian-12-amd64`, `debian-13-amd64`, `void-x86_64` and `alpine-x86_64` build the kernel,
Mesa, the VA driver, the DDX modules and their packages. The 64-bit boards are those with GMA 3600 and GMA 3650
([Cedar Trail](../using/limits.md#cedar-trail)) and Tunnel Creek's Atom
E640. A Fujitsu STYLISTIC Q552 has run the kernel, Mesa and the DDX module for Xorg from the Debian 12
packages; no other board has run any of them, and no board those of the other three. The
[release lock](../../packaging/release.lock.json) names no images of these targets, so a build of one,
and with it `--matrix`, needs `--images`. This example is for Debian 12. With Docker and the [release inputs](#packages-on-github) in `../inputs`, this builds the images and all packages;
`--kernel-only` in place of `--meson` leaves out the user space:

```sh
python3 -I -B packaging/images/images.py build --registry localhost/poulsback --target debian-12-amd64
python3 -I -B packaging/images/images.py refs --registry localhost/poulsback \
  --target debian-12-amd64 > ../images-amd64.json
python3 -I -B packaging/build.py --target debian-12-amd64 --series 6.1 \
  --images ../images-amd64.json --inputs ../inputs --meson ../inputs/meson/mesonbuild \
  --output ../bookworm-amd64
```

The build is the i686 one with `x86_64` as the architecture in the target's lock entry, and the kernel
is built once, in the Debian 12 image, for all four: the same
scripts, sources, checks and maintainer scripts. It differs in these points:

- The user space has the [x86_64 CPU flags](#build-targets-and-compatibility) and lies, on Debian, in
  `/usr/lib/x86_64-linux-gnu`. libglvnd's entrypoints are not patched, as that patch is i386 code.
- The [configuration](#kernel-configuration) is Debian's amd64 one with the project's fragments. The
  kernel is built for the same Bonnell core and needs MOVBE as well.
- A [patch](#kernel-configuration) offers the drivers of Tunnel Creek's companion chip, the EG20T.
- The headers package also has `objtool`, which an external module's build runs on x86_64.
- Debian 12 has no `poulsback-xfwm4`: that [patched application](#patched-mpv-xfwm4-and-labwc-opt-in)
  is built for its i386 alone. The other three have the applications of their 32-bit counterparts.

Mesa and the VA driver of both architectures can be installed side by side, for i386 programs on an
amd64 system. `multi_arch` in the lock makes `poulsback-mesa` and
`poulsback-vaapi` `Multi-Arch: same` and `poulsback-initramfs` `Multi-Arch: foreign`. Debian also
wants the same version of both, so they come from one release: the same commit and `--build-epoch`.
The two Debian 12 targets have `multi_arch` and the two of Debian 13 have not, so this works on
Debian 12 alone. All targets of one suite must agree on it: they share the one file of
`poulsback-initramfs`, which is `Architecture: all`.

The Debian kernel package has the name of the i386 one, `linux-image-<release>`, so a system holds one of
the two.

`check-candidate.py`, `package-check.py` and the upgrade tests in a virtual machine
([release-path.py](#packages-on-github)) take the packages of either architecture. QEMU has no model of
a 64-bit Atom; the guest gets a generic processor with SSSE3 and MOVBE.

### Adding a build target

Use the same build entry points and preserve existing locked kernel inputs when adding a target.

1. **Define the first scope:** userspace compilation/tests, a kernel integration, or a complete
   installed system. Record build-machine architecture, target ABI/CPU minimum, executing kernel and
   intended device separately. A successful i386 application on amd64 does not qualify the module
   there.
2. **Prepare a disposable real userspace** from trusted repository inputs. Record its package/tool
   identities and check actual C/C++ headers, linker inputs, ELF and runtime dependencies.

    Missing tools/packages are blockers. Fetch dependencies first, then build offline. Leave the
    working host, active VM and device outside installer tests.

3. **Select compatible inputs.** Reuse an existing lock and patch when their exact source/API scope
   is intended.

    New Linux inputs need a separately checked lock, matching source base and configuration; the
    build generates their headers and `Module.symvers`. Review the overlay, patches and internal ABI
    for new Mesa inputs. Record exact source versions and hashes in the locks.

4. **For a package target,** add the target ID, output format, kernel-series selection and build
   image identity to the [release lock](../../packaging/release.lock.json).

    Describe dependencies in [packages.json](../../packaging/packages.json) and use the target
    adapter and package hooks for the selected distribution. Use an explicit release or snapshot
    from the scope described in [candidate systems](#candidate-systems).

5. **Close concrete integration gaps in the existing tools.** A new kernel lock supplies the exact
   source inventory, archive root, ABI/configuration pins and reviewed stack policy. A different
   package format needs its own bounded source adapter; a different Linux/Mesa API needs compatible
   integration.

    These are checked extensions, not removed guards or a second builder. Mesa cross compilation
    needs real native/cross files and verified host/target separation; a new build selector does not
    implement them.

6. **Run target/schema and malformed-input tests,** affected strict/UBSAN suites, actual Mesa
   fixtures and representative Kbuild as applicable.

    Recheck the existing i686 path. Preserve ABI/ELF, stack/warning, receipt-publication and
    source-extraction gates. Verify fresh offline inputs and dependency-safe object reuse; rerun
    tests on cache hits. Record unsupported scopes explicitly.

7. **Accept runtime separately:** isolated library loading first, the applicable
   [CPU checks on the kernel sources](tests.md#kernel-runtime), then device and presentation
   qualification.

    There is no detached kernel fixture module. Package lifecycle and CI are not implied by a build
    target.

8. **Update this guide's claimed scope** and keep full source/build/test receipts in the build
   outputs.

    A candidate or successful compile does not declare distro support. No target-specific driver
    copy, global loader override or implicit device activation is introduced.

### Candidate systems

The [packaging description](../../packaging/packages.json) and
[target recipes](../../packaging/targets) produce packages for Debian 12 and 13, Void and Alpine, each
in 32 and 64 bits, and for Gentoo i686. Each recipe selects the userspace libraries, server ABI and package
dependencies for its distribution.

The kernel build uses the project's locked Linux source and configuration. An ELF32 module needs the
matching kernel ABI even on a host that can run 32-bit applications.

The [repository page](https://repo.poulsback.in/) gives the package-manager commands. Keep the build
receipt, package identity and kernel configuration with the result when comparing distributions.

A successful package build establishes the inputs and ABI that were built. Boot, client rendering
and scanout require their own checks against the installed packages.

The build targets produce signed candidates. Public feed availability and the level of runtime
verification are separate questions.

On Debian 13 i386, distinguish an experimental full i386 system, whose only kernel is Poulsback's,
from i386 applications on an amd64 kernel. The
[Debian i386 release notes](https://www.debian.org/releases/trixie/release-notes/issues.html#reduced-support-for-i386)
explain the stock userspace, kernel and installer scope.

Record a dated userspace snapshot and its dependency set for rolling targets such as Void. For other
distributions, including antiX, specify the exact release and init edition, then test the selected
kernel, package hooks, activation and rollback.

Running the packaged kernel on another distribution establishes only that tested combination. Its
stock kernel needs its own integration and ABI checks.

### Display server metapackages (Xorg, XLibre, Wayland)

Package metadata for every target (`debian-12-i386`, `debian-13-i386`, `void-i686`,
`debian-12-amd64`, `debian-13-amd64`, `void-x86_64`, `alpine-x86`, `alpine-x86_64`, `gentoo-i686`) is rendered from one shared description in
[packaging/packages.json](../../packaging/packages.json) by
[packaging/tools/render-packages.py](../../packaging/tools/render-packages.py).

Each target offers three user-facing selections on top of the common `poulsback` stack: the
kernel, its
headers, `poulsback-mesa` and `poulsback-vaapi`.

| Selection | Adds to the common stack | DDX module |
| --- | --- | --- |
| `poulsback-xorg` | Xorg DDX, video ABI 25 | `/usr/lib/xorg/modules/drivers/poulsback_drv.so` |
| `poulsback-xlibre` | XLibre DDX, video ABI 28.0, and the XLibre input driver `xf86-input-libinput` | `/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so` |
| `poulsback-wayland` | Nothing: no DDX and no X server | None |

How each target handles the selections:

- **Debian:** neither `poulsback-xorg` nor `poulsback-xlibre` conflicts with
  `poulsback-wayland`.
- **Void:** the three selections replace each other, because xbps cannot remove one provider of the
  selection while another stays. This switches in one command:

    ```sh
    xbps-install poulsback-wayland
    ```

- **Alpine:** only one selection can be installed: all three provide the versioned
  `poulsback-session-mode`. The old selection is excluded in the same command, for example
  `apk add poulsback-wayland '!poulsback-xorg'`.
- **Gentoo:** one ebuild, `x11-drivers/poulsback-bin`, with `IUSE="+xorg xlibre"` and
  `REQUIRED_USE="?? ( xorg xlibre )"`. Disabling both flags gives Wayland only.

The common `poulsback` package needs one selection and pulls `poulsback-xorg` by default, so
installing `poulsback` alone gives the Xorg stack, while a `poulsback-xlibre` or
`poulsback-wayland` install satisfies it with itself and pulls no other X server or DDX:

| Target | Default selection |
| --- | --- |
| Debian | `poulsback-xorg` \| `poulsback-xlibre` \| `poulsback-wayland`; apt takes the first |
| Alpine | `poulsback-session-mode`, which the selections provide, `poulsback-xorg` at the highest priority |
| Void | `poulsback-session-mode`, whose default provider `poulsback-default-mode` depends on `poulsback-xorg`; the other selections replace it |
| Gentoo | The default `+xorg` USE flag |

#### Switch between Xorg and XLibre

The [repository page](https://repo.poulsback.in/) owns the switch commands for each target. The
table shows where each target's XLibre server comes from.

| Target | Where the XLibre server comes from |
| --- | --- |
| Debian 12 and 13 | XLibre 25.2.3 (package version `2:25.2.3-1~pb3` with the suite suffix `~deb12` or `~deb13`: epoch 2, as Debian's X servers and antiX's XLibre carry) and its libinput driver 25.0.1, built from pinned sources and included in the APT candidate output. `xlibre-debian` ships only amd64/arm64 Trixie. |
| Void | XLibre 25.2.3 (with Void's suid `Xorg.wrap`) and its libinput driver 25.0.1, built from pinned sources in the Void SDK (`packaging/tools/build-xlibre.sh`) and signed into the XBPS candidate as `xlibre-xserver` 25.2.3_3 and `xlibre-xf86-input-libinput` 25.0.1_3 (the lock's `xlibre.void_versions`). Void packages no XLibre. |
| Alpine | XLibre 25.2.3 and its libinput driver 25.0.1, built from pinned sources in the Alpine SDK (`packaging/tools/build-xlibre.sh`) and signed into the APK candidate index as `xlibre-xserver` and `xlibre-xf86-input-libinput` (both version 25.2.3-r2, the lock's `xlibre.alpine_version`). Alpine has no upstream XLibre port. Like Debian's `xserver-xlibre-core` with `xserver-common`, the server depends on `xorg-server-common` for `/usr/lib/xorg/protocol.txt` (Xwayland keeps it installed; Xorg's copy adds only the removed DMX extension's names). |
| Gentoo i686 | The `X11Libre/ports-gentoo` overlay: `x11-base/xlibre-server`, `x11-drivers/xlibre-drivers`. |

#### Graphics packages

- **libglvnd targets:** `poulsback-mesa` holds the vendor files listed in [Mesa](#mesa) and
  uses the system libglvnd and libgbm (>= 22.3).
- **Debian, Void and Alpine:** the DDX packages ship `/usr/share/X11/xorg.conf.d/10-poulsback.conf`
  (OutputClass `MatchDriver "poulsback"`), which Xorg and XLibre read there.
  `check-candidate.py` checks it in each DDX package. Except on Alpine, the VA-API packages include
  `poulsback_glx_drv_video.so`, the name libva < 2.20 asks DRI2 for.
- **Alpine:** Mesa is built as a replacement for the system libraries. The VA subpackage installs
  `poulsback_drv_video.so`.
- **Every target:** the VA package also carries `packaging/files/env`: `poulsback-env`, its
  `gstreamer-va` (on by default) and `gtk3-gles` (off) sets and the session hooks that apply the sets
  ([session environment](../using/environment.md)):

    - `/etc/profile.d/poulsback-env.sh`;
    - Debian's `/etc/X11/Xsession.d/60poulsback-env` or the other targets' `xinitrc.d` script;
    - on Debian and Gentoo the systemd user environment generator.

    `/etc/poulsback` belongs to the administrator.
- **Configuration files:** an upgrade, or a switch between Xorg and XLibre, keeps an edited file
  in `/etc`. Alpine and Gentoo protect that directory themselves; the Debian and Void recipes
  declare every file a package ships there (conffiles, `conf_files`).

    XBPS leaves the package's own version beside a kept file as `<file>.new-<version>`. Its record
    of the Void graphics packages, XLibre and the applications of 0.20261217 and earlier holds no
    `conf_files`, so the packages' `INSTALL` script
    ([conf-files.sh](../../packaging/targets/void/conf-files.sh)) keeps the edited file in an
    upgrade from those. After an interrupted upgrade, `xbps-reconfigure -a` or the next upgrade
    finishes this; an older edit found then is moved to `<file>.old-<version>`.

The release of 2026-11-26 put its graphics libraries first with an `ld.so.conf.d` override, which
`poulsback-desktop`, or on Gentoo the all-in-one `x11-drivers/poulsback`, installed. On upgrade,
Debian's empty `poulsback-desktop` drops the override, Void's `poulsback-mesa` replaces the old
package, and Gentoo's `poulsback-bin` blocks the old one. Alpine's old packages had no override.
The [repository page](https://repo.poulsback.in/) gives the commands.

#### Exclusive mode (opt-in)

`poulsback-exclusive` makes Poulsback the only EGL vendor, so no EGL client falls back to
Mesa's software renderer. No metapackage pulls it in. The system libgbm stays in place.

| Target | What it changes |
| --- | --- |
| Debian | Diverts Mesa's `/usr/share/glvnd/egl_vendor.d/50_mesa.json` and puts a link to `/run/poulsback-egl-mesa.json` in its place. The udev rule `70-poulsback-exclusive.rules` points that link at the diverted file when a display device boots with another driver (a stock or recovery kernel), and removes it when the Poulsback driver binds, so glvnd skips the dangling link. |
| Void | Replaces `mesa`, `mesa-dri` and `mesa-libgallium`. Mesa-based DDXes such as `xf86-video-intel` depend on `mesa-dri` and must be removed first. |
| Alpine, Gentoo | No exclusive package. |

To undo it on Debian, remove the package. On Void, put the three Mesa packages back; `mesa` alone
leaves out the DRI drivers, and GLX has no visual:

```sh
xbps-remove poulsback-exclusive && xbps-install mesa mesa-dri mesa-libgallium
```

#### Patched mpv, xfwm4 and labwc (opt-in)

`poulsback-mpv`, `poulsback-xfwm4` and `poulsback-labwc` are each distribution's own mpv, xfwm4 and
labwc releases. They are built from the upstream archives pinned in `packaging/release.lock.json`
(`apps`), with the patches in `packaging/patches/`, against the target's own libraries in its
`apps_image`.

labwc builds in its own image (`apps_images.labwc`), so its build dependencies leave the other
builds unchanged. Each patch file starts with its rationale.

- **mpv** (`gl2-single-pass-defaults.patch`): below GLSL 1.30 (OpenGL 2.x, OpenGL ES 2.0), vo=gpu
  renders in one pass without dithering, as mpv 0.35 did. This applies while the scaler,
  linear-light and dither options keep their defaults. `--gpu-dumb-mode=no`, or any other value of
  those options (also from a `--profile`), is followed as in stock mpv. These defaults cost the same
  as `--profile=fast`, and one info line names them.

    mpv 0.40 and 0.41 also get `es2-texture-rg-formats.patch`, which backports the OpenGL ES 2.0
    `r`/`rg` formats from mpv 0.42. Without it, NV12 chroma is sampled as luminance-alpha.

    mpv 0.41 and 0.42 also get `wayland-window-geometry.patch` (`-0.41.patch` for 0.41). It sets the
    xdg_surface window geometry with each resize again, as mpv 0.40 did. Without it, Weston 15 and
    16 disconnect `--vo=dmabuf-wayland --fs` when the video is larger than the output.

    `mpv --version` prints `mpv v<version>-poulsback`.

- **xfwm4** (`fullscreen-bypass-unredirect.patch`): a fullscreen window that sets
  `_NET_WM_BYPASS_COMPOSITOR` to 1, as mpv does by default, is unredirected, and the composite
  overlay window is unmapped, while it covers the whole X screen and no composited window is above
  it. A window that covers one monitor of several stays composited.

    Stock xfwm4 reads the hint from the frame, decides only when a window is mapped, and leaves the
    overlay mapped. Leaving fullscreen, clearing the hint or unmapping the window makes the
    compositor redirect it again.

    Both versions also get `signal-safe-quit.patch`, which handles SIGTERM, SIGINT, SIGHUP and
    SIGUSR1 in the main loop (`g_unix_signal_add`). Stock xfwm4 calls `gtk_main_quit()` from a plain
    signal handler, which can deadlock, so a SIGTERM sometimes never ends it.

- **labwc** (`unmanaged-fullscreen-top-layer.patch`): an override-redirect Xwayland window that
  covers a whole output hides that output's top layer (panels), as a fullscreen window does.

    Old X11 games (SDL 1.2) put their fullscreen window up this way. Stock labwc keeps such windows
    below the top layer, so a panel stays drawn over the game and the compositor cannot scan the
    game's buffer out.

    The covered area is the size of the window's Wayland surface, so a 640×480 game in an
    Xwayland-emulated mode counts. Menus and other smaller override-redirect windows leave the panel
    in place.

| Target | mpv | xfwm4 | labwc | How it replaces the system package |
| --- | --- | --- | --- | --- |
| Debian 12 i386 | none (its mpv 0.35 is the reference) | 4.18.0 | none | Diverts `/usr/bin/xfwm4`; the system package stays installed. |
| Debian 13 | 0.40.0 | 4.20.0 | none | Diverts `/usr/bin/mpv` or `/usr/bin/xfwm4`; the system package stays installed. |
| Void | 0.42.0 | 4.20.0 | 0.20.3 | Replaces the system package and provides its name and version. |
| Alpine | 0.42.0 | 4.20.0 | none | Provides the system package's name and version; `apk add` swaps them. |
| Gentoo | 0.41.0 | 4.20.0 | none | The same atom with a `_p<release>` suffix, masked in the overlay. |

On Gentoo, to opt in, write `media-video/mpv::poulsback` to
`/etc/portage/package.unmask/poulsback-mpv` (create the directory if needed), then run:

```sh
emerge -1 media-video/mpv
```

To go back to the distribution's package, here with mpv as the example:

- **Debian 12:** remove the package.
- **Debian 13:** purge the package, which also removes its `/etc/mpv/mpv.conf`:

    ```sh
    apt purge poulsback-mpv
    ```

- **Void:**

    ```sh
    xbps-remove poulsback-mpv && xbps-install mpv
    ```

- **Alpine:** the world still names `mpv`, so it comes back:

    ```sh
    apk del poulsback-mpv
    ```

- **Gentoo:** delete the unmask file, then run:

    ```sh
    emerge -1 media-video/mpv
    ```

`poulsback-mpv` also ships `/etc/mpv/mpv.conf` with `hwdec=vaapi`, with a comment that says why
and how to override it. No distribution mpv package owns that file. The user's
`~/.config/mpv/mpv.conf` and command-line options are read after it and win.

No metapackage pulls them in: each one replaces an application the user chose, and Debian 12's mpv
needs no change.

The Gentoo mpv build has no libmpv, so a package that needs `media-video/mpv[libmpv]` keeps Gentoo's
build. On Gentoo, a newer distribution release of the package moves to that release, unpatched. On
every target, a release-lock bump moves to the newly pinned version.

The `fresh` scenarios of `packaging/tests/release-path.py` check each package:

1. Install the system package, then swap in the replacement.
2. Test the replacement:

    - **mpv:** play a clip with `--vo=null --hwdec=no`, then check that mpv reads `hwdec=vaapi` from
      `/etc/mpv/mpv.conf`.
    - **xfwm4:** start it under Xvfb, then run `packaging/tests/xfwm4-unredirect-probe.c`: it
      toggles a window's fullscreen state and hint, and checks redirection and the overlay at each
      step (not on Gentoo).
    - **labwc:** run `packaging/tests/labwc-top-layer-check.sh`: labwc on the headless backend with
      Xwayland, a top-layer panel and override-redirect windows (root-sized, a 640×480 emulated
      mode, a small one, one grown after mapping); `grim` reads the pixel under the panel at each
      step.

3. Update the system package.
4. Remove the replacement and check that the system binary is back and that
   `/etc/mpv/mpv.conf` is gone.

#### X module ABIs

How each target ties the DDX to its server:

- **Debian:** `xorg-video-abi-25` for Xorg, `xorg-video-abi-28` for XLibre.
- **Void:** the Xorg DDX depends on the server and `xserver-abi-video-25_1`; the XLibre DDX
  depends on `xlibre-xserver`.
- **Alpine:** the XLibre selection requires `xlibre-xserver>=25.0`. The XLibre server and input
  driver provide `xorg-server` and `xf86-input-libinput` at version 0: a world that names these, as
  `setup-xorg-base` writes it, stays valid through the switch, and apk never installs both servers.
- **Gentoo:** slot dependencies (`:=`) on the selected server.

Our Debian `xserver-xlibre-core` provides only `xorg-video-abi-28` and `xorg-input-abi-26`
and conflicts with `xserver-xorg-core`. When you switch to XLibre, Debian's ABI 25/24
drivers are therefore removed or refused by their own dependencies.

Gentoo uses upstream XLibre without version caps; Void and Alpine install the pinned server
from the Poulsback repository. The build stages its ABI 28.0 SDK from the same pinned source.

#### Kernel and userspace of different releases

Two fields of [packages.json](../../packaging/packages.json) name what Mesa, VA-API and the DDX need of
the kernel, and the kernel of them:

- **`kernel_uapi`, for an older kernel under newer userspace:** the level of the kernel interface.
  Raise it when new userspace stops working on an older kernel. On Void the kernel package has one
  name and provides `poulsback-kernel-uapi`; Mesa, VA-API and the DDX refuse an older one. The other
  targets have no such relation. Debian must not: each of its kernels is a package of its own, and an
  upgrade keeps the previous one.
- **`kernel_uapi_since`, for older userspace under a newer kernel:** the first package version that
  works with the kernel, as `<day>.<second of the day>` (UTC) like the versions themselves: one second
  after the last release whose userspace a kernel change stopped. On every target the kernel package
  refuses Mesa, VA-API and the DDX (Gentoo: `poulsback-bin`) below it. A build older than that would
  refuse its own userspace, so `packaging/build.py` stops it.

`poulsback` (Gentoo: `poulsback-bin`) depends on the kernel package of its own release, so an upgrade
brings the new kernel. The previous one works with the new userspace, before the reboot and, where it
was [kept](../using/install.md#keep-the-previous-poulsback-kernel), when it is chosen in the boot menu
([shader code writes](../internals/mesa/frames.md#shader-code-writes)).

## CPU libraries

The standalone CPU checks need GNU Make, Git, Python 3.11 or later, GCC with
UndefinedBehaviorSanitizer and AddressSanitizer support, binutils, `pkg-config` and the development
headers of libdrm, libva, pixman and the X11 protocol. On Debian 12, install these build
dependencies in the build environment:

```sh
sudo apt-get install build-essential ca-certificates git python3 pkg-config \
  libdrm-dev libpixman-1-dev libva-dev x11proto-dev
```

On a 64-bit host also install `gcc-multilib`: a project test compiles with `-m32`.

The tests of the packages' scripts change into a [root of their own](tests.md#script-roots): with
`chroot` as root, which a default Docker container allows, else with util-linux's `unshare` as a user
who may create user namespaces. A host may refuse those (Ubuntu's
`kernel.apparmor_restrict_unprivileged_userns`, Docker's default seccomp profile); the tests then
fail and say so.

To compile and run the standalone C suites directly, use:

```sh
python3 -I -B tools/build-userspace.py --build-target host
```

The direct entry point builds CPU fixtures with the dependencies above. The broader Make checks also
require a Python virtual environment and locked inputs.

Install `python3-venv`, then prepare the
[locked Linux archive](../../kernel/linux/6.1/sources.lock.json) and the
[host wheels](../../tools/check-tools.lock.json) for Meson, Ruff and clang-format, with the
ShellCheck, actionlint and libva releases locked beside them, in `INPUTS` (default `build/inputs`).

From the checkout root, fetch the inputs:

```sh
make fetch-check-inputs
```

Then run the checks:

```sh
make check-project check-project-tests check-tool-tests check-userspace
```

The project fixtures need Linux source restored from the verified archive. The project and tool test
targets prepare the check-tool virtual environment from the pinned wheels.

The bare `check-project` target reads the documentation and catalog directly.

`check-userspace` runs both C flavors in separate caches. It also builds the VA suite, in both
flavors, against the locked libva release's headers: the system's `libva-dev` (Debian 12: VA-API
1.17) leaves out the suite's and the driver's `VA_CHECK_VERSION(1, 21, 0)` code.

Read these reports under the selected `BUILD_DIR`; all must pass:

- `build/userspace/strict/report.json`
- `build/userspace/ubsan/report.json`
- `build/userspace/libva/report.json`

The [quality gates](tests.md#quality-gates) build the module, Mesa archive and DDX from the
checkout. Run `make test` and `make check` in a native i386 development environment.
`make check-userspace` also runs on x86_64: the suites have to pass at both pointer sizes, because
the [module is built for both](#build-targets-and-compatibility).

On Debian 12 i386, install the [kernel build dependencies](#kernel-dependencies) and the additional
development packages:

```sh
sudo apt-get install libdrm-dev libexpat1-dev libglvnd-dev libpixman-1-dev \
  libudev-dev libunwind-dev libva-dev libwayland-bin libwayland-dev libwayland-egl-backend-dev \
  libx11-xcb-dev libxcb-dri2-0-dev libxcb-dri3-dev libxcb-glx0-dev \
  libxcb-present-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-sync-dev \
  libxcb-xfixes0-dev libxext-dev libxrandr-dev libxshmfence-dev libxxf86vm-dev \
  libzstd-dev ninja-build pkg-config python3-mako python3-packaging python3-venv \
  python3-yaml util-linux xserver-xorg-dev zlib1g-dev
```

The reference Xorg development package supplies Xorg 21.1.7 headers. The repository pins the Linux
and [graphics](../../src/gallium/graphics.lock.json) archives and the
[Meson, formatter and ShellCheck tools](../../tools/check-tools.lock.json).

Install `clang` to run the alternate-compiler test cases, and `valgrind` to count the
[price of a plain draw](tests.md#price-of-a-plain-draw).

Fetch the locked inputs once, as above:

```sh
make fetch-check-inputs
```

Then run the checks and the tests ([Run checks](tests.md#run-checks)):

```sh
make check
```

```sh
make test
```

The fetch command checks the hashes and stores the files in `build/inputs`.
Set `INPUTS` to use another directory containing the same files. The checks can
then run offline. They do not start GPU work.

Package preparation and the isolation probes also use `apt-utils`, `curl`, `dpkg-dev`,
`fakeroot`, `gzip`, `openssh-client`, and the `clang-format` package for the staged-line
check's Git helper.

The CPU builder reuses objects in the same `--output` directory when the GNU compiler, options,
environment and compiler-reported dependencies match. Strict and UBSAN objects, and components with
different options, stay separate.

Every invocation scans dependencies again, relinks and runs the selected tests; an object hit is not
a cached PASS. Other compilers keep the uncached build path.

The output directory is locked against competing builders. Each invocation retains its report and
command output below the selected output directory. Remove `objects/` for a clean build.

After the CPU builder's command timeout, cleanup has a separate bounded allowance: up to 200 ms for
TERM, 200 ms to drain output after KILL, and 200 ms to reap the direct child if needed. The report
records `reaped` and `output_complete` independently.

Partial output is retained when an escaped descendant keeps a pipe open; that descendant is outside
the owned process group. A timed-out command fails even if its direct child returned zero.

These bounds cover subprocess waits, not filesystem latency or OS scheduling.

`build-userspace.py` runs C suites. Python project and tool regressions are
separate Make targets, included by both the standalone sequence and `make check`.

CPU test results establish only the tested contracts. They do not qualify
hardware acceleration or a graphics/video API.

`--component vertex-dma --component vertex-use` selects the separate bounded
vertex word projections and their CPU checks. They provide no GPU upload path.

## Kernel dependencies

Use an i386 build environment. On Debian 12 i386, refresh the package lists:

```sh
sudo apt-get update
```

Install the kernel compiler and tools from the system package repositories:

```sh
sudo apt-get install build-essential bc bison dwarves flex libelf-dev libssl-dev \
  ca-certificates python3 patch xz-utils zstd gpg gpgv git kmod cpio rsync openssl
```

The [source lock](../../kernel/linux/6.1/sources.lock.json) pins the exact Linux 6.1
release: its archive, detached signature and signing key. The build uses the headers and
symbols generated from that source and the [configuration](#kernel-configuration).

Each Linux series has one input directory, `kernel/linux/<series>/`: its source lock, the
configuration files and the [EG20T patch](#kernel-configuration) for x86_64. What the series share,
the kernel.org signing key, the Debian base
configuration and the common fragment, is in 6.1's directory, and every lock names it there.

Only the source lock names the exact release, so the tree always names one release per series and
an upgrade to another point release changes no path. The upgrade edits the source lock (version,
archive and signature names, URLs, sizes and hashes), refreshes the EG20T patch if it no longer
applies without fuzz or offset, and replaces the
[resolved configuration](#kernel-configuration) with the build's, whose header names the new
release. [Kernel series](#kernel-series) lists the series and how to add one.

Fetch the declared inputs:

```sh
python3 -I -B tools/fetch-kernel.py --output ../kernel-inputs
```

Then build:

```sh
python3 -I -B tools/build-kernel.py --inputs ../kernel-inputs \
  --output ../kernel-build --jobs 2
```

Both take `--series` for [another series](#kernel-series) than the packaged one.

The build produces:

- `payload/boot/vmlinuz`;
- the matching headers under `payload/headers/`;
- the signed `poulsback.ko` in the Linux module hierarchy under
  `payload/modules/<version>-poulsback/`, `<version>` the locked release.

The `physical/` link exposes the compiler outputs and stack evidence. The module relies on the
matching kernel's DRM, KMS, scheduler, video and I²C bit-banging modules. The package includes the
kernel module tree and its dependency metadata.

The build records compiler stack usage and retains every warning. Before accepting a
module, its mandatory gate checks every ordinary C object. These refuse publication:

- missing or malformed records;
- unbounded dynamic frames;
- a per-function frame of 4096 bytes or more.

Empty records are accepted only for objects whose ELF symbols prove they contain no functions. The
kernel's warning threshold stays enabled: 1024 bytes on i686, 2048 on x86_64.

The module also has a cumulative gate. For every function the compiler emitted, called or only named
by a pointer, it sums the GCC frames along the deepest chain of direct calls inside the module, plus
the IRQ route's executor callback; a missing record never implies zero use. Recursion is refused,
except a self-call that `STACK_RECURSION` in the tool bounds: its frame counts for each call.
`kernel-stack.json` lists the deepest chains.

The limit is three quarters of the kernel stack: 6144 of 8192 bytes on i686, 12288 of 16384 on
x86_64. The other quarter is an explicit reserve for indirect calls and kernel frames, a policy and
not a measurement.

Missing, ambiguous or unbounded evidence refuses publication. The build retains the object
identities, call paths, stack sums and failure diagnostics.

Each staging directory retains the project's licence and notices under
`licensing/`; their identities are checked and recorded alongside the per-file
terms in the build report.

The module's DRM and PCI driver name is `poulsback`. It has one product build, with no CPU fixture
module or experiment profiles. The only compile-time selector is `POULSBACK_SELFCHECK`, which
`build-kernel.py --selfcheck` turns on for a debug build and packages never set.

### Kernel series

| Series | State |
| --- | --- |
| 6.1 | The packaged series (`kernel_series` in the [package lock](../../packaging/release.lock.json)) and the default of every tool. A device result in these documents is from it unless it names another |
| 6.6, 6.12, 6.18, 7.3 | Built and checked, not packaged. The full test set has run with each of them on Poulsbo and Oak Trail boards (the Tunnel Creek board has run 6.1 only) and found no fault of the driver that 6.1 does not have. A frame costs more processor time than on 6.1: 1 to 14 % more for X11 windows, least on 6.6 and most on 7.3. A device result of 6.1 says nothing about them |

The sources under `kernel/` are the same for every series and use the newest series' interfaces.
Two headers give those to the older series: `kernel/compat/poulsback_compat.h` and, for the GPU
scheduler, `kernel/compat/poulsback_sched_compat.h`. Outside them, a source compares kernel versions
only where the driver itself must do something else on a series (the next table).
`kernel/gma500/fbdev_6_1.c` is 6.1's console and `fbdev.c` that of the other series;
`kernel/Kbuild` chooses.

What the driver does differently where the kernel does:

| Series | Difference from 6.1 |
| --- | --- |
| 6.6 and later | The DRM core would start the poll of a VGA output by itself, which holds up page flips, so the driver does not mark the output for it; Tunnel Creek's HDMI is polled on every series, and on 6.1 the driver starts that poll itself ([SDVO detection](../internals/kernel/display.md#sdvo-detection)). The console is a DRM client of the module's own ([the console](../internals/kernel/display.md#xs-death-lastclose-sleep-and-legacy-changes)). One that fits stolen memory only without the cursors' pages is made at 16 bpp, not refused ([cursor memory](../internals/kernel/display.md#cursor-memory)). A GPU scheduler starts the oldest waiting job of all contexts first; `gpu_sched.sched_policy=0` on the kernel command line gives 6.1's round robin between contexts |
| 6.12 and later | The GPU scheduler runs on a work queue of high priority, not on a thread with a real-time policy, and its timer starts over at every job start ([deciding the loss](../internals/kernel/execution.md#deciding-the-loss)). Its bound is fixed, so the 2D scheduler keeps its four credits ([scheduler credits](../internals/kernel/engine.md#overlapping-passes)) |
| 6.18 and later | Blanking the console no longer reaches the backlight devices in this configuration (`CONFIG_FB_BACKLIGHT` is off). The panel still goes dark by DPMS; only an Oak Trail board whose light `poulsback-acpi` drives without a `_DSM` no longer dims that light |
| 6.18 | `set_pages_array_wc` and `set_pages_array_wb` flush the TLB as if the pages were contiguous, so up to 33 pages change one at a time. 7.3 flushes them right |
| 7.3 | x86 offers no voluntary preemption: the configuration selects lazy preemption. SysRq+V goes through the console's restore callback. Hibernation's prepare, which parks the driver, runs before the kernel reclaims memory for the image, not after. The primary and cursor planes have a `pixel blend mode` property, which 7.3 wants on each plane with an alpha format |

[`make check-series`](tests.md#other-kernel-series) checks the module on every series.

To add a series:

1. Add its directory with a source lock of a signed release and copies of the previous series' two
   configuration files. `make fetch-series SERIES=<series>` downloads the release. Carry
   `x86_64-eg20t.patch` over, too, unless the release offers these drivers itself.
2. Read every upstream commit to `drivers/gpu/drm/gma500` between the two releases and carry the
   fixes that apply into `kernel/gma500/`, for every series.
3. Resolve the copied [configuration](#kernel-configuration) in the kernel build's Linux tree with
   `kernel_config.py` and compare the result with the previous series' `i686-pae.config`: each
   option that went away, was renamed or has a new default is either right as it is or set in the
   series' own fragment. A common setting the release does not have moves to the own fragments of the
   series that have it.
4. Build it with `make check-series SERIES=<series>`. Move the shared source to a changed
   interface and give that interface to the older series in the `kernel/compat/` header. An
   interface whose meaning changed under the same name still compiles, so read the upstream
   commits to each interface the module uses (the GPU scheduler, atomic modesetting, fbdev, dma-fence, page
   attributes, shrinkers).
5. Build the full kernel with `tools/build-kernel.py --series <series>`. Only this build resolves
   the module's symbols.
6. Add the series to the [workflow's matrix](../../.github/workflows/kernel-series.yml). Move the
   host suites of the newest series (`SERIES_SUITES` in
   [build-userspace.py](../../tools/build-userspace.py),
   [test_compat.py](../../tests/project/test_compat.py)) to it.

A series is packaged by its entry in `kernel_series`, after the
[kernel runtime procedure](tests.md#kernel-runtime) has passed on boards. Its archive then also goes
into the release inputs (`inputs_for` in [check-inputs.py](../../tools/check-inputs.py)) and the
candidate check (`KERNEL_LOCK` in
[check-candidate.py](../../packaging/tests/check-candidate.py)), and its directory into
the [packages workflow](../../.github/workflows/packages.yml)'s paths; these know 6.1's only.

### Kernel configuration

The packaged configuration is Debian 12's 686-pae kernel configuration, unchanged
([base](../../kernel/linux/6.1/config/debian-6.1.0-54-686-pae.config)), with two fragments over it:
the [common one](../../kernel/linux/6.1/config/common.fragment), which has the settings that are the
same in every series and on both architectures, and the series' own
([6.1's](../../kernel/linux/6.1/config/i686-pae.fragment)). Every series has the same base, so all
of them keep the same choices.

The fragments list each change grouped by its reason and pin the kept hardening options. A series'
own fragment has the options that not every series has and those whose names or defaults changed
since the base. No symbol is in both.

The kernel build ([build-kernel.sh](../../packaging/tools/build-kernel.sh)) and the
[module gate](tests.md#module-gate) of `make check` resolve them with
[kernel_config.py](../../tools/kernel_config.py) in the Linux tree:
`scripts/kconfig/merge_config.sh -m`, the release's local version, then `olddefconfig`. They stop:

- when a fragment value is not in the result (what `merge_config.sh` only warns about, for example a
  symbol whose dependency is off);
- when a kept hardening option is not set in a fragment;
- when a symbol is set twice, in one fragment or in both.

The kernel build, whose tree has the module's `Kconfig`, also stops when the result, without its
local version, differs from the checked-in
[resolved configuration](../../kernel/linux/6.1/config/i686-pae.config).

For x86_64 the base is Debian 12's amd64 configuration of the same kernel package, unchanged
([base](../../kernel/linux/6.1/config/debian-6.1.0-54-amd64.config)), with the common fragment and an
`x86_64.fragment`: [one](../../kernel/linux/6.1/config/x86_64.fragment) for 6.1 and 6.6, whose names
of the hardening options differ from [that of 6.12 and
later](../../kernel/linux/6.12/config/x86_64.fragment). It is named under `x86_64` in the source lock
and resolved with the same stops; the last, the comparison with a checked-in
[resolved file](../../kernel/linux/6.1/config/x86_64.config), is there for 6.1, the only series with
[amd64 packages](#64-bit-systems). A setting that only 32-bit x86 has goes into each series'
`i686-pae.fragment`, not into the common one. The fragment of 6.1 and 6.6 also selects the i686
kernel's core (`MATOM`); the later series keep Debian's generic x86_64.

Linux offers the drivers of the EG20T, the companion chip of Tunnel Creek with its Ethernet, serial
ports, GPIO, I2C, SPI and DMA, on 32-bit x86 only. A small patch for each series
([6.1's](../../kernel/linux/6.1/x86_64-eg20t.patch), `linux_patch` in the source lock) lets their
Kconfig entries be chosen on x86_64, too; the drivers' code is as it was. Only an x86_64 build applies
it, so the i686 tree does not know it. No board has run these drivers on x86_64.

The resolved files are generated: after a fragment change, replace each with the `.config.resolved` the failed
build leaves in the Linux tree, so the change's whole effect is in the diff. A change to the common
fragment does this in every [series](#kernel-series): only `tools/build-kernel.py --series <series>`
compares the file, `make check-series` does not.

The kernel image package installs the resolved configuration with the local version as
`/boot/config-<release>`.

## Kernel checks

`make check` builds the kernel host suites; the
[kernel host tests](../../tests/kernel/README.md) list them with the separate
checks on the kernel sources. The [kernel runtime procedure](tests.md#kernel-runtime)
owns module verification.

## Mesa

The [graphics source lock](../../src/gallium/graphics.lock.json) records the Mesa archive and the
Xorg server version; the [graphics component](../internals/mesa/index.md) owns the overlay
(`src/gallium/mesa/poulsback`), which builds inside that Mesa tree.

A driver built for another Mesa internal ABI is not a supported substitute.

[packaging/tools/build-mesa.sh](../../packaging/tools/build-mesa.sh) builds the runtime in the
pinned image of the target from the staged source ([mesa.py](../../packaging/tools/mesa.py)): the locked
archive with every patch in `src/gallium/mesa/patches/` applied in the order of its
[series](../../src/gallium/mesa/patches/series) file, then the overlay.

Staging refuses a patch the series does not list and a listed patch that is missing.

Each patch starts with a `Description` line and a `Forwarded` line:

- `no` marks a driver-agnostic fix that is a candidate for upstream Mesa;
- `not-needed` marks a change only this driver or its libglvnd vendor build needs, or a backport.

A backport also names its author (`From`) and the Mesa commit it comes from (`Origin`). It goes when
the pinned Mesa contains that commit.

| Patch | Change | Forwarded |
| --- | --- | --- |
| `poulsback-driver.patch` | registers the `poulsback` Gallium driver and its `poulsback-selfcheck` and `poulsback-asan-fixtures` options in Mesa's build options, pipe loader, DRM target helpers, DRI and DRIL targets and the loader's PCI map | not-needed |
| `glvnd-vendor-layout.patch` | names and places the libglvnd vendor files in the table below | not-needed |
| `gpu-only-vendor.patch` | claims only Poulsback displays and devices, with no software fallback | not-needed |
| `glvnd-entrypoint-patching.patch` | lets libglvnd patch its i386 entrypoints | not-needed |
| `wayland-window-mark.patch` | marks the window images a Wayland compositor shows | not-needed |
| `dril-accum-configs.patch` | gives the DRIL stub's fbconfigs an accumulation-buffer copy | not-needed |
| `copytex-validation.patch` | `glCopyTexImage` refuses an internal format its target cannot hold before allocating, as `glTexImage` does | no |
| `loader-render-fd.patch` | the loader's display fd when the render node cannot be opened | no |
| `dma-buf-float-formats.patch` | the dma-buf format query lists only importable float formats | no |
| `vbo-vertex-alignment.patch` | aligns the immediate-mode current vertex to 16 bytes | no |
| `fbo-force-alpha.patch` | forces destination alpha to one for more colour buffers without alpha | no |
| `arb-instruction-limit.patch` | an ARB vertex or fragment program longer than `MAX_PROGRAM_INSTRUCTIONS_ARB` fails to load | no |
| `s3tc-srgb-fallback.patch` | decodes sRGB S3TC on upload when the driver has S3TC but not its sRGB formats | no |
| `backbuffer-size-limit.patch` | lets a window's back buffer past DRI image creation's 2048 texture limit | not-needed |
| `glsl-cache-compile-key.patch` | keys the on-disk cache's "this source compiled" record by stage, API, versions and options too, and fails the link when a compile it skipped fails there | no |
| `disk-cache-damaged-entry.patch` | removes a damaged entry of the on-disk cache, so that it is written again | no |
| `index-bounds.patch` | leaves out the index scan of a draw from client vertex arrays for a driver that does not read its result | no |
| `ff-program-draw-buffers.patch` | makes the fixed-function fragment program again after a change of the draw buffers that `glClear` sees first | no |
| `ff-program-lighting-pop.patch` | makes the fixed-function fragment program again after `glPopAttrib(GL_LIGHTING_BIT)` | no |
| `two-sided-program.patch` | lets the fragment shader follow every change of two-sided colour | no |
| `opaque-colour-rows.patch` | converts 8-bit RGB and BGR into opaque four-channel pixels a word at a time | no |
| `bitmap-discard.patch` | `glBitmap` discards the texture it is about to fill | no |
| `bitmap-hold.patch` | `glBitmap` draws the bitmaps it holds back before a change of what they are drawn with, and before one too large to hold | no |
| `bitmap-no-memory.patch` | `glBitmap` without memory raises `GL_OUT_OF_MEMORY` | no |
| `generic0-client-array.patch` | a draw without a program takes generic attribute 0 from the client's memory | no |
| `hud-no-uniforms.patch` | `GALLIUM_HUD` starts in a build with assertions | no |
| `arb-program-reload.patch` | an ARB vertex program object can be loaded more than once; a backport | not-needed |
| `linked-samplers.patch` | a program links with more textures than `GL_MAX_TEXTURE_IMAGE_UNITS` reports, up to the driver's sixteen | not-needed |
| `es-shadow-precision.patch` | an ES shader with `GL_EXT_shadow_samplers` may set the default precision of `sampler2DShadow` and need not | no |
| `integer-precision.patch` | reports the range of integers that a driver computes in floats | no |
| `lit-zero-power.patch` | LIT and the specular term of the fixed function's lighting give 1 for 0 to the power of 0 | not-needed |
| `es-half-float-vertex.patch` | `GL_OES_vertex_half_float` can be hidden without `GL_ARB_half_float_vertex` | no |
| `late-cached-program.patch` | a program from the on-disk cache or a program binary that contexts share is compiled for the GPU at its first draw instead of at its link | no |
| `whole-screen-swap.patch` | tells the driver at a GLX swap that the window covers the whole screen | not-needed |
| `display-list-pool.patch` | keeps one shared buffer of display lists for new lists, whatever memory size the driver reports | not-needed |
| `texture-gradients.patch` | a texture read with the derivatives of its own coordinate becomes a plain read for a driver whose derivatives are one per quad, but not under a projector | no |
| `vertex-buffer-mapped.patch` | keeps the buffer of `glBegin` vertices mapped from draw to draw | not-needed |
| `varying-whole-vec4.patch` | an option of the varying packing that keeps a vec4 in one slot | no |

The libglvnd build configures `poulsback` as the vendor and the sole Gallium driver. Alpine instead
builds the system Mesa layout with the Poulsback driver and softpipe.

The libglvnd runtime files below are relative to the target's library directory.

| File | Role |
| --- | --- |
| `libEGL_poulsback.so.0`, `libGLX_poulsback.so.0` | libglvnd EGL and GLX vendor libraries |
| `poulsback/libgallium-poulsback-VERSION.so` | the private Mesa core; its own soname, found through the vendor libraries' RUNPATH |
| `gbm/poulsback_gbm.so` | the GBM backend the system libgbm loads by DRM driver name |
| `dri/poulsback_glx_dri.so` | Mesa's DRIL stub, which the X server's AIGLX opens for fbconfigs (the DDX's DRI2 driver name `poulsback_glx`, unique so no system Mesa ever loads it as a driver) |
| `10_poulsback.json` | the EGL vendor file for `/usr/share/glvnd/egl_vendor.d` |

`gpu-only-vendor.patch` keeps every request on the GPU. An EGL display is claimed only on a
Poulsback device, read from the device's kernel driver in sysfs (no node is opened, so no suspended
GPU wakes):

- **X11:** the DRI3 device of the X screen Mesa's X11 init uses;
- **GBM:** the GBM device named `poulsback`;
- **Wayland:** the compositor's main device (its default linux-dmabuf feedback, the device Mesa's
  Wayland init uses; a compositor without one is claimed only when every DRM device is a Poulsback
  device);
- **Surfaceless and an implicit GBM device:** any Poulsback device.

libglvnd picks the vendor when the display is created and does not retry another after a failed
eglInitialize, so every other display goes to the next vendor at creation.

EGL and GBM have no software or zink retry and GLX accepts only DRI3 screens.

- **EGL:** `LIBGL_ALWAYS_SOFTWARE` makes EGL decline the display with one log line.
- **GLX:** `LIBGL_ALWAYS_SOFTWARE` and `LIBGL_ALWAYS_INDIRECT` fail the display with one log line
  (libglvnd's GLX tries no other vendor; `__GLX_VENDOR_LIBRARY_NAME=mesa` selects system Mesa).
  Indirect GLX contexts are not available.

These GPU-only rules are compiled only into the libglvnd vendor (`#if USE_LIBGLVND`). A build with
`-Dglvnd=disabled`, where our Mesa replaces the system Mesa on a distribution without libglvnd,
keeps Mesa's own behaviour, so a software Gallium driver built in serves every other device and
QEMU. That behaviour is:

- every display is claimed and every DRM device is listed;
- EGL retries zink and then software, and honours `LIBGL_ALWAYS_SOFTWARE`;
- GBM's backend is named `drm` and falls back to software;
- GLX keeps its software and indirect screens.

The patches below apply to both builds, except `glvnd-entrypoint-patching.patch`.

`loader-render-fd.patch` changes `src/loader/loader.c`. Mesa 26.3's `loader_get_user_preferred_fd`
always opens the render node itself. When that open fails, it returns with the display fd left at -1
(as it does when `drmGetDevice2` fails on that fd). GLX then takes the PRIME path for a display GPU
it believes is another device, and our driver refuses those linear scanout buffers (-22).

The patch sets `original_fd` to the render fd until a different device is chosen, which restores
26.2.4's result: a failure there means no offloading.

A session without permission to open the render node or a failed `drmGetDevice2` call can take this
path. Check the session's device permissions.

`dma-buf-float-formats.patch`, in the DRI frontend's `dri_query_dma_buf_formats`, keeps EGL's
dma-buf format list (`eglQueryDmaBufFormatsEXT`) to formats a dma-buf can be imported as. Mesa lists
every format a screen samples, and our driver samples RGBA16F but refuses a dma-buf of it, so the
query skips a float format the screen neither renders nor shares.

`vbo-vertex-alignment.patch` (`src/mesa/vbo/vbo.h`) aligns the immediate-mode current vertex
(`vtx.vertex`) to 16
bytes. Mesa 26.3's larger `gl_context` placed it at 52 mod 64 of the 16-byte-aligned context,
so every 16-byte attribute store (`glColor4f` and the like) split a cache line on the Atom.

`wayland-window-mark.patch`, in the Wayland EGL platform (`platform_wayland.c`), the DRI3 loader
(`loader_dri3_helper.c`), `mesa_interface.h` and the Gallium DRI frontend (`dri2.c`), marks the
window images a Wayland compositor shows with a vendor use (`__DRI_IMAGE_USE_POULSBACK_WL_WINDOW`)
and passes that use to their creation as `PIPE_BIND_CUSTOM`:

- a Wayland EGL window's images;
- the DRI3 back buffers of an X11 window when the server has the `XWAYLAND` extension (Xwayland 23.1
  and later).

The driver then places such a back buffer in write-combined pages, also when it is bound for scanout
([owned image client](../internals/mesa/index.md#owned-image-client)).

`dril-accum-configs.patch` (`dril_target.c`) gives each single-sampled fbconfig of the stub a second
copy with a 16-bit-per-channel accumulation buffer, the variant `dri_fill_in_modes` gives the
driver's own configs. Upstream's stub lists none, so with the DDX's DRI2 provider no fbconfig had an
accumulation buffer (freeglut's `GLUT_ACCUM` found no config; the swrast provider before it listed
them).

The copy follows the config without one, so the X server's built-in visuals keep the configs without
an accumulation buffer.

`fbo-force-alpha.patch` (`src/mesa/main/fbobject.c`) lets Mesa force destination alpha to one in
blend factors for an FBO colour buffer whose GL format has no alpha but whose storage does: upstream
does so only for RGB, luminance and intensity and only with independent blend functions, which one
render target does not need.

GL_R16 and GL_RG16 render into an RGBA8 surface here (no 16-bit colour target), so without the patch
`GL_DST_ALPHA` read the stored alpha instead of 1.

`arb-instruction-limit.patch` (`src/mesa/program/program_parse.y`) makes `glProgramStringARB` fail
with `GL_INVALID_OPERATION` for an ARB vertex or fragment program with more instructions than the
`MAX_PROGRAM_INSTRUCTIONS_ARB` the driver reports, as ARB_vertex_program and ARB_fragment_program
require. Upstream's parser checks only the temporaries, so such a program loaded and its draws were
skipped.

`s3tc-srgb-fallback.patch` (`src/mesa/state_tracker`) gives st a separate `has_s3tc_srgb`. GL takes
GL_COMPRESSED_SRGB*_S3TC_DXT* through EXT_texture_sRGB wherever S3TC is exposed, but upstream
decodes S3TC on upload only when no S3TC format is supported at all, so a driver with S3TC and
without its sRGB formats left those uploads with no format.

The patch decodes them into R8G8B8A8_SRGB, or B8G8R8A8_SRGB when the driver samples only that one:
four times the memory of the blocks. Poulsback claims no sRGB S3TC format
([resources](../internals/mesa/resources.md#gamma-and-dxt-decoding)).

`backbuffer-size-limit.patch` (Mesa's DRI frontend, `dri2.c`) lets an image with
`__DRI_IMAGE_USE_BACKBUFFER` past `dri_create_image`'s `max_texture_2d_size` check. Without it a GL
window wider or taller than 2048 got no back buffer and drew nothing.

The driver's resource creation bounds such a buffer (up to 4064 × 4095 and 16 MiB, what the 2D core
moves, drawn through a stage: [wide window stage](../internals/mesa/frames.md#wide-window-stage)).
Every other image keeps the 2048 limit.

`glsl-cache-compile-key.patch` (Mesa's GLSL front end) adds the stage, the API,
the GL and GLSL versions, `MESA_EXTENSION_OVERRIDE` and the driconf options to the key under which
Mesa's [program cache](../internals/mesa/index.md#program-cache) records that a source compiled.
Upstream hashes the source alone, so a fragment shader that GL accepts was reported compiled in an
OpenGL ES context that must refuse it, and linking it crashed.

A compile that the record skipped runs at link when the program is not in the cache. It can fail
there, because the link may be in another context of the share group than the compile. With the patch
that is a failed link with a message; upstream links the missing shader and crashes.

`disk-cache-damaged-entry.patch` (Mesa's `disk_cache_os.c`) removes a program file whose header,
checksum or compressed data is wrong. Upstream ignores such a file and never writes over an existing
one, so that program missed the cache in every later run.

`index-bounds.patch` (`p_defines.h`, `st_draw.c`) adds the capability `ignores_index_bounds`. For a
draw with client vertex arrays Mesa scans the indices for the vertices they name, which a driver may
read as `min_index` and `max_index`. Poulsback scans them itself, because Mesa passes a wrong range of
`glDrawRangeElements` on in the same members, so it sets the capability and Mesa's scan is left out.
Feedback and selection, which Mesa draws on the CPU, still scan. So does Mesa's `u_vbuf` for client
arrays of a vertex format that the driver lacks (double): it converts the vertices of one
sub-draw at a time and scans each for its range.

`ff-program-draw-buffers.patch` (`src/mesa/main/state.c`). The generated fragment program depends on
the number of draw buffers, which only `_NEW_BUFFERS` announces, and `glClear` consumes that flag.
Upstream therefore draws with a program that writes no colour after a draw without colour buffers,
another framebuffer or draw buffer and a clear, until something else, such as a texture change, asks
for the program.

`ff-program-lighting-pop.patch` (`src/mesa/main/attrib.c`). `glPopAttrib(GL_LIGHTING_BIT)` restores
`GL_LIGHT_MODEL_COLOR_CONTROL`, which the generated fragment program depends on, but upstream asks for
the vertex program alone. Behind a vertex shader the secondary colour then stays on or off.

`two-sided-program.patch` (`src/mesa/main/enable.c`, `src/mesa/state_tracker/st_context.c`). The
driver leaves the choice between front and back colour to Mesa (`caps.two_sided_color` is false), which
puts it into the fragment shader. Upstream keeps the shader of the draw before in three cases:
`glPopAttrib(GL_LIGHTING_BIT)` restores `GL_LIGHT_MODEL_TWO_SIDE`; a vertex shader and fixed-function
lighting, which have an enable each, follow one another in front of the same fragment program; and
`GL_VERTEX_PROGRAM_TWO_SIDE` changes. A texture change in between repairs none of them.

`opaque-colour-rows.patch` (`src/mesa/main/format_utils.c`). RGB and BGR bytes that become RGBA or
BGRA with alpha one (`glTexImage2D` from `GL_RGB` data) take one loop of 32-bit words. Upstream
converts them channel by channel.

`bitmap-discard.patch` (`src/mesa/state_tracker/st_cb_bitmap.c`). `glBitmap` sets every texel of the
texture it maps, but its map does not say so, and a driver whose maps are copies reads the texture
first.

`bitmap-hold.patch` (`src/mesa/state_tracker/st_cb_bitmap.c`, `src/mesa/vbo/vbo_exec_api.c`). Mesa
holds bitmaps of up to 512 × 32 pixels and draws them together at the next draw or flush, in
upstream with the textures and program constants of that time: it crashes after a change that leaves
the program without a texture, such as `glDisable(GL_TEXTURE_2D)`, and reads the wrong one after
another `glBindTexture`, or the wrong value after another `glUniform4f` or fog colour. With the
patch the held bitmaps are drawn before the change, by the flush of stored vertices that precedes
every change of state. Bitmaps with nothing but `glRasterPos`, `glWindowPos` or `glPixelStore`
between them still share a draw. Those of a fixed-function program without textures and fog read
no texture and stay held through other changes, as in upstream, so blending enabled between two of
them, or another `GL_TEXTURE_ENV_COLOR`, applies to both. A bitmap too large to hold is drawn after
the held ones, upstream before them.

`bitmap-no-memory.patch` (`src/mesa/state_tracker/st_cb_bitmap.c`). Upstream writes through the null
pointer of a refused texture map, and loses a bitmap without memory for its texture silently. With
the patch a bitmap that cannot be held gets a texture of its own size, and `GL_OUT_OF_MEMORY` when
that is refused too. A null image pointer without a pixel buffer draws nothing and is no error, as in
upstream.

`generic0-client-array.patch` (`src/mesa/main/arrayobj.h`). An array of generic attribute 0 is also the
position. For a draw without a program, upstream filters the generic attributes out before it maps
that one to the position, so an array in the client's memory was taken for one in a buffer. The draw
crashed when it read no other array from the client's memory. A program that did not link leads
there when no other was in use. The patch maps first.

`hud-no-uniforms.patch` (`hud_context.c`). The driver takes a fragment shader's uniforms packed and
not lowered to a UBO, which upstream's `GALLIUM_HUD` asserts away for each of its shaders: a client
with the overlay aborted in a build with assertions. The overlay's fragment shaders read no uniform,
so the patch asserts it only of shaders that do. A build without assertions is the same. Fixture
`poulsback-hud`.

`arb-program-reload.patch` (`src/mesa/state_tracker/st_program.c`). A second `glProgramStringARB` on
a vertex program object freed Mesa's copy of the old program and kept the pointer: the next load, the
object's deletion or the context's end freed it again, and `glRasterPos` read it. The patch clears
the pointer. Fixture `poulsback-program-reload`.

`linked-samplers.patch` (`gl_nir_link_uniforms.c`, `cso_context.c`, `consts_exts.h`,
`st_extensions.c`). GL has one number for the textures that a fragment shader is told it can read
and for those it may link with. The driver reports eight, since programs that size themselves by the
number get long with more ([textures of a
program](../internals/compiler/fragment.md#texture-reads-and-derivatives)). The patch lets a program
link with up to the driver's `max_sampler_views`, sixteen: some games use more than eight without
asking. After a draw of its own, `glDrawPixels` for one, st/mesa unbinds that many too, so that a
deleted texture of the units 8 to 15 is freed. `GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS` is sixteen, so
`glActiveTexture` and a sampler's uniform take the units 0 to 15. An ARB fragment program keeps to
eight. Fixture `poulsback-program-reload`.

`es-shadow-precision.patch` (the GLSL compiler's `glsl_parser.yy` and `builtin_types.cpp`).
GL_EXT_shadow_samplers adds `precision lowp sampler2DShadow;` to the default precisions of GLSL ES
1.00. Upstream has no such default and refuses the statement itself, so a shader that relies on
the one or writes the other did not compile. Fixture `poulsback-es2`.

`integer-precision.patch` (`src/mesa/state_tracker/st_extensions.c`, `p_defines.h`). A driver with
integer opcodes has 32-bit integers for upstream, and `glGetShaderPrecisionFormat` answers 31 30 0.
This driver takes the opcodes and computes them in floats, exact up to 2^24, so it sets a capability
with which the answer is 24 24 0. Fixture `poulsback-es2`.

`lit-zero-power.patch` (`src/mesa/program/prog_to_nir.c`, `src/mesa/main/ffvertex_prog.c`,
`nir_builder.h` and `nir_opt_algebraic.py`). LIT's third component is 1 for 0 to the power of 0.
This driver has no power instruction, and exp2(log2(0) * 0) is a NaN: without the patch, in the
model of the shader unit, a highlight with it is black from an ARB fragment program, from an ARB
vertex program whose base is a literal 0, and from two-sided lighting, for whose power the driver
itself does not look. The patch writes LIT's power with a logarithm of at least -2^100, before Mesa
folds or joins it with other arithmetic, and takes the bound away again where it finds the exponent
a constant other than 0; -1, of which Mesa first makes a negation, keeps it. Powers of GLSL and of
the ARB instruction `POW` stay as they are. Fixture
`poulsback-lit`.

`es-half-float-vertex.patch` (`src/mesa/main/`: `consts_exts.h`, `extensions.c`,
`extensions_table.h`, `varray.c`). Upstream has one enable for `GL_ARB_half_float_vertex`,
`GL_NV_half_float` and `GL_OES_vertex_half_float`, so an extension override hides all three or none.
The patch gives the ES name its own, on for every driver as before, and an ES 2 context takes the
type by it. The versions of OpenGL and OpenGL ES still follow the shared one. Why this driver hides
the name: [GL extension policy](../internals/mesa/index.md#gl-extension-policy). Fixture
`poulsback-half-floats`.

`late-cached-program.patch` (`src/mesa/state_tracker/st_program.c`). st/mesa compiles a program for
the GPU at its link, in the context that links it. This driver's shaders belong to one context, so a
toolkit that links in one context of a share group and draws in another had each program it draws
compiled twice, and each other one once for nothing. A program from the on-disk cache or from a
program binary has linked before, so its link has nothing to report: while the context shares its
objects, the first draw compiles it. A program that the cache does not hold, and every program of a
context that shares nothing, is compiled at its link, so that a game's first draw with it does not
wait. The price: an application that draws in the context it links in, while another context shares
its objects (to load textures, say), waits at the first draw with a cached program instead of at its
link. Fixture `poulsback-disk-cache`.

`whole-screen-swap.patch` (`loader_dri3_helper.c`, `dri_drawable.c`, `st_manager.c` and the flags in
`mesa_interface.h`, `frontend/api.h` and `p_defines.h`). At a GLX swap the X11 loader adds a flag that
reaches the driver as `PIPE_FLUSH_POULSBACK_WHOLE_SCREEN` when the window covers the whole screen, as
far as the server has told: it flipped to the last frame it completed, and the window has the size
and place of the root window. The X server flips to no other window, but Xwayland does, so the loader
asks for both, once whenever flips begin. The events of a copied frame, of a move and of a new size
end it. EGL's swap goes another way and never has the flag. What the driver does with it:
[GLX swaps over the whole screen](../internals/mesa/frames.md#glx-swaps-over-the-whole-screen).
Fixture `poulsback-swap-mark`.

`display-list-pool.patch` (`src/mesa/vbo/vbo_save.c`). Mesa packs small display lists into buffers of
1 MiB and keeps some of these for new lists, one for each 10 MiB of video memory that the driver
reports: 28 here. The space of a deleted list is then used again soon, while queued frames still
read the buffer, and each such write copies the rest of its 1 MiB. With one buffer kept, new lists
go mostly into space that was never used. In the fixture `poulsback-buffer-writes`, 100 lists of
which four are recorded again in each frame, 0.05 MiB are copied a frame, and 2.2 MiB with 28 buffers
kept. The price can be memory, since a buffer stays until its last list is gone.

`vertex-buffer-mapped.patch` (`src/mesa/vbo/vbo_exec_draw.c`). Mesa keeps the buffer of `glBegin`
vertices mapped only on a driver with persistent maps, which the screen does not offer to programs.
On ours it unmapped the buffer before each draw and mapped it again after. The driver draws from a
buffer whose map names its writes with flushes
([Maps beside open calls](../internals/mesa/draw-state.md#maps-beside-open-calls)), so the map stays
and each draw only flushes what it wrote. The map discards nothing. It waits where the driver has to,
for a refill without memory for new storage. With the option `force_gl_map_buffer_synchronized` every
map waits for the GPU, and the buffer is unmapped for each draw as before. Fixture
`poulsback-buffer-writes`.

`varying-whole-vec4.patch` (`nir_opt_varyings.c`) adds the option `max_fs_inputs_keep_vec4s`, which the
driver sets for fragment shaders. Mesa packs the components of a linked program's varyings without a
gap, in the order of their locations, so a colour declared after a `vec2` and a `float` lay in two
slots: the program iterated both and had no [byte form](../internals/compiler/fragment.md#byte-forms)
for it. With the option the smooth varyings of which all four components are read and differ by vertex
get their slots first, and the rest is packed after them. Mesa assigns as many slots as before: it
reads no varying at a variable index for this driver. But it counts components as read that the driver
drops after the packing, so a program with such vec4s can keep one varying or more beyond what it had.
The option is therefore a number, the slots a program may read before the packing. The driver sets five
of its ten, so that two back colours, a line stipple's coordinate and the two slots of SGX545's clip
planes still fit; a program that reads more is packed in the old order.
Fixture `poulsback-fs-nir` (`check_whole_colour`).

GBM is limited by the system libgbm. When `poulsback_gbm.so` declines a device (no GPU screen, or
`GBM_ALWAYS_SOFTWARE`) it prints one line
(`poulsback: no GPU screen on this device; no software fallback`). libgbm then falls back to its own
`dri` backend, system Mesa, which has no Poulsback driver and renders that device in software
(kms_swrast) with system Mesa's EGL. That line is the only sign.

With `glvnd-entrypoint-patching.patch`, on i386 both vendor libraries let libglvnd patch its
entrypoints: each stub then loads Mesa's current dispatch table and jumps through Mesa's slot, the
cost of a call through Mesa's own stubs.

The trade-off is libglvnd's: while one thread has a context current, no other thread can make a
context of another vendor ID current (eglMakeCurrent or glXMakeCurrent fails), and our EGL and GLX
vendors have distinct IDs. So:

- with a poulsback EGL context current on one thread, a GLX context (ours or system Mesa's) cannot
  become current on another;
- one thread switching between EGL and GLX contexts re-patches the stubs on each switch.

`__GLVND_DISALLOW_PATCHING=1` turns patching off for a process (each call then goes through
libglvnd's stub and then Mesa's).

Both setups build Mesa with `-Doptimization=2 -ftree-vectorize -funswitch-loops` in place of the
release build's `-O3`. The code a draw runs is then smaller, by a quarter as estimated from its
source lines, for the Atom's 32 KiB code cache. `-O2` alone is not enough: with it GCC 12 vectorises
no loop whose length it does not know, such as the scans of a draw's indices and the conversion of
pixels. A loop that tests the size of its elements in every pass can only be vectorised once
`-funswitch-loops` has taken the test out.

The functions that a program's processor time goes to lie side by side at the start of `libgallium`.
Scattered over its 9 MiB of code they need more pages than the Atom's code TLB holds, and
more sets of its second-level cache. The setups compile with `-ffunction-sections`, and the linker
script `packaging/tools/mesa-order.ld` names some 900 of them. They were found by
sampling the processor under games, and those with the most samples a byte come first, as not
all of them fit the TLB either. The script changes no code: a function that a compiler inlines or names
otherwise stays in the rest. `readelf -SW` shows them as the section `.text.first`, 630 KiB in the
product, where many of the driver's are inlined into others.

The build stops when `libgallium` has less than 512 KiB in that section. The linker flags hold for
every library of the build: each has a few of the functions, at least the compiler's
`__x86.get_pc_thunk.bx`, and pays up to a page of padding for them. The script needs GNU ld (gold
and mold refuse it). A Mesa that is built without it, as by a distribution, works the same, only
slower. `make check` fails when a listed function has no section and no source file names it any
more; then its line goes too, or gets the new name.

#### The profile

`build-mesa.sh` builds Mesa twice. The first build counts how often each branch of the code is taken
(`-fprofile-generate`), and five of the driver's [Gallium fixtures](tests.md#gallium-fixtures) run
with it: they draw through a real GL context, but the kernel under it is a model, so no GPU is
needed. The second build is the product and is compiled with these counts (`-fprofile-use`). The
compiler then lays the usual way through a draw out in one line, moves what is rare out of it, and
inlines calls where they run often.

The counts are taken anew in every build. A file of counts fits one version of the compiler and one
state of the sources only, so none is kept in the repository, and nobody has to renew it.

- The script's list `fixtures` names what runs, and how often: plain draws first, then kept draws,
  uploads of textures and writes to buffers, as games do them. A fixture that includes a source file
  of the driver counts into its own object, not into the product's, and is of no use here.
- GCC calls code hot when its count reaches a fraction of the largest count. The script leaves the
  fixtures' own sources out (`-fprofile-exclude-files`), as a loop that checks a picture runs a
  hundred times as often as anything in a draw.
- A function that no fixture runs is compiled for speed as before, not for size
  (`-fprofile-partial-training`).
- `-fprofile-use` turns on most of what `-O3` has beyond `-O2`, and some more. The script turns off
  three of these passes: unrolled and peeled loops and `-ftracer`, which copies the ends of paths.
  With GCC 12 they make the code a quarter larger and the games up to 4 % slower on the Atoms.
- With counts GCC writes a copy that it finds rare or short as `rep movs`, whatever
  `-mmemcpy-strategy` says. With `-mstringop-strategy=libcall` every copy and clear that does not
  become a few plain moves is a call of `memcpy` or `memset`. The build stops when `libgallium` has
  one `rep movs`.
- The compiler moves functions that run often to sections `.text.hot.NAME`. The script adds these
  names to a copy of `mesa-order.ld`.
- The counts of one thread are exact. Those of Mesa's compile threads may miss some
  (`-fprofile-correction`), so two builds can differ in a few places.
- The fixtures of `make check-gallium` are built without the profile, and so are the instructions that
  `draw-price.txt` keeps. `POULSBACK_MESA_BUILD_TESTS=true` builds all of them with it.

#### The driver as one piece

The driver's files are compiled as one piece when `libgallium` is linked (`-flto=auto` in the
driver's `meson.build`), with the counts of the profile at hand. A draw passes through many of them:
only now can the compiler inline calls from one file into another and drop arguments that never
change.

- Mesa's own files are compiled one by one as before. Mesa takes no reports about builds with
  link-time optimisation, and its setup stops at `-Db_lto=true`.
- The driver's objects hold plain code as well (`-ffat-lto-objects`), so each is compiled twice. The
  DDX and the VA driver need that: they link the driver's archive `libpoulsback.a` and are compiled
  and linked without it (`-fno-lto`).
- The limit of 64 KiB for a function's stack frame is given to the link, too, as functions that are
  joined there have a larger one.
- The compiler renames functions that it splits or copies (`.part.0`, `.constprop.0`,
  `.lto_priv.0`). `mesa-order.ld` takes a name with any ending, so nearly all stay with their
  function. A few that the counts call rare go to the end of the code.
- Many of the driver's fixtures replace functions of it by name (`--wrap`), and a call that is inlined
  passes by that. So with `-Dbuild-tests=true` the driver is compiled file by file, in
  `make check-gallium` and with `POULSBACK_MESA_BUILD_TESTS=true`. Any other compiler than GCC does
  the same.
- So `make check` does not see what only the joined code shows, such as a stack frame above the limit
  or a warning of the link. The package build does.

#### Layouts and options

Both setups build Mesa with `-Dlegacy-wayland=bind-wayland-display`: the compositor's EGL display
then offers `EGL_WL_bind_wayland_display`, so Weston creates the `wl_drm` global through which a
Wayland VA client finds the DRM device
([Wayland desktop](../internals/mesa/wayland.md#wayland-desktop)).

The option needs no other build dependency (wayland-server is already required with the Wayland
platform). The glvnd build fails unless `libEGL_poulsback.so.0` dispatches `eglBindWaylandDisplayWL`
and calls `wl_global_create`, and `poulsback_gbm.so` calls `wl_resource_instance_of` (its `wl_drm`
buffer import).

The `make check` quality gate builds the libglvnd Mesa configuration and uses its linker flags, with
`--buildtype=debugoptimized`, `-Db_ndebug=false`, `-Dtools=glsl` and the driver
[file by file](#the-driver-as-one-piece). The libglvnd package build uses
release settings with `-Db_ndebug=true` and runs `poulsback-glvnd-patch` (i686 only) and
`poulsback-loader-refusal` on the product.

Alpine's system Mesa release branch runs `poulsback-loader-refusal` and checks the system library
sonames and DRI modules.

Fixtures that use `assert()` can undefine `NDEBUG` to keep those checks active.

`build-mesa.sh` takes these environment variables for direct runs of the script, such as a debug
or self-check build of the driver. Of these the [package builder](../../packaging/build.py) passes
only `POULSBACK_ARCH`, the target's, into the Mesa container. Any other value
of a `true`/`false` variable stops the build:

| Variable | Default | Effect |
| --- | --- | --- |
| `POULSBACK_MESA_NDEBUG` | `true` | Mesa's `-Db_ndebug`; `false` keeps Mesa's assertions in a debug test build |
| `POULSBACK_MESA_SELFCHECK` | `false` | `-Dpoulsback-selfcheck`; `true` builds the driver and its fixtures with `POULSBACK_SELFCHECK=1` (the driver re-verifies its own data) |
| `POULSBACK_MESA_BUILD_TESTS` | `false` | Mesa's `-Dbuild-tests`; `true` also builds the driver's other host fixtures, which `meson test -C mesa-build --suite poulsback` runs, and compiles [the driver file by file](#the-driver-as-one-piece) |
| `POULSBACK_MESA_TARGETS` | unset | space-separated ninja targets, for example the driver's static library in Mesa's build tree; of the product only they are built, after the counts, and the script ends before the fixtures and the staging |
| `POULSBACK_ARCH` | `i686` | the architecture whose CPU flags and compiler check apply, `i686` or `x86_64` |
| `POULSBACK_BUILD_TARGETS` | `../../tools/build_targets.py` beside the script | the `build_targets.py` that checks the compilers, for a script run outside its tree |

The loader fixture's capability dump checks the `pipe_caps` and `pipe_shader_caps` layouts.
A Mesa update can change a default in `u_init_pipe_screen_caps` without changing the
layout, so review the screen's caps against the new defaults; `make check-gallium` runs the
loader fixture with the other [Gallium fixtures](tests.md#gallium-fixtures).
Package fixture passes, Gallium fixture runs and device results each have their own scope.

## Debian 12 i386 VM

Use an x86 Linux host with QEMU/KVM and a Debian 12 **i386** guest. An amd64
guest with a 32-bit compiler is useful for some userspace checks, but does not
replace a native i386 environment. The public CPU checks can run in a fresh
guest built from the distribution's i386 installer.

### Create and install the guest

1. On a Debian-based host, install `qemu-system-x86` and `qemu-utils`, and verify that your user can
   access `/dev/kvm`.
2. Download a Debian 12 i386 installer from the
   [Debian image archive](https://cdimage.debian.org/cdimage/archive/).
3. Verify the ISO using Debian's signed checksum files and
   [verification instructions](https://www.debian.org/CD/verify).

The [i386 installation guide](https://www.debian.org/releases/bookworm/i386/) describes the
installer choices.

In a new directory outside the checkout, create a sparse virtual disk. The command overwrites an
existing `build-i386.qcow2`:

```sh
qemu-img create -f qcow2 build-i386.qcow2 48G
```

Set `DEBIAN_I386_ISO` to the verified ISO's absolute path, then run on the host:

```sh
qemu-system-i386 \
  -machine pc,accel=kvm -cpu host -smp 8 -m 16384 \
  -drive file=build-i386.qcow2,if=none,id=os,format=qcow2 \
  -device virtio-blk-pci,drive=os,disable-modern=on \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2230-:22 \
  -device virtio-net-pci,netdev=net0 \
  -cdrom "$DEBIAN_I386_ISO" -boot once=d
```

Port 2230 is an example; select an unused loopback port.

Install a minimal system with SSH and standard utilities, without a desktop. Give the build account
sudo access inside this disposable guest.

After installation, start with the same command minus `-cdrom` and `-boot`, and connect:

```sh
ssh -p 2230 YOUR_GUEST_USER@127.0.0.1
```

No PCI or USB passthrough is required.

The 48-GiB disk is a capacity allowance, not an initial 48-GiB allocation.
Sixteen GiB RAM and eight vCPUs leave room for builds; each 32-bit process and
the kernel's low-memory zone still have their own limits. QEMU's
[invocation reference](https://www.qemu.org/docs/master/system/invocation.html)
describes these device and memory options.

### Prepare and identify the environment

Work inside the guest. Refresh the package lists:

```sh
sudo apt-get update
```

Install the build packages:

```sh
sudo apt-get install \
  build-essential git python3 python3-venv python3-mako python3-yaml \
  python3-packaging pkg-config libdrm-dev patch binutils kmod ccache \
  ninja-build meson bison flex libexpat1-dev zlib1g-dev libzstd-dev \
  libx11-dev libx11-xcb-dev libxext-dev libxfixes-dev libxrandr-dev libxrender-dev \
  libxshmfence-dev libxxf86vm-dev libxcb1-dev libxcb-shm0-dev libxcb-glx0-dev \
  libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev \
  libxcb-xfixes0-dev libxcb-randr0-dev libpixman-1-dev libelf-dev libudev-dev
```

Check the architecture of the build userspace; this must print `i386`:

```sh
dpkg --print-architecture
```

Check the pointer size; this must print `32`:

```sh
python3 -c 'import struct; print(struct.calcsize("P") * 8)'
```

The kernel builder generates headers
and `Module.symvers` from the locked upstream source and project config.

These packages prepare a general i386 development environment. Install the
remaining [kernel](#kernel-dependencies) and [check](#cpu-libraries)
dependencies before building and testing.

Clone the repository in the guest and select the commit being checked. Create a separate output
parent, then follow the [CPU](#cpu-libraries), [kernel](#kernel-dependencies) and [Mesa](#mesa)
recipes.

The [separate checks on the display sources](tests.md#kernel-runtime) need their selected inputs;
no kernel fixture module is loaded. The guest has no SGX535, so those results have CPU scope.

### Resources and reproducibility

Limit all concurrent builds in one guest to eight total jobs. Check `MemAvailable`, `LowFree` and
the Normal zone in `/proc/zoneinfo`.

A full kernel build or cold `make check` needs space for the extracted sources, debug objects and
linked outputs. Allow about 20 GiB per cold build.

For an optional compiler cache, run in the guest:

```sh
ccache --max-size=2G
```

Check the disk space in the guest:

```sh
df -h
```

Check the image's size on the host; deleted guest files do not necessarily shrink it:

```sh
du -h build-i386.qcow2
```

Remove only disposable build outputs whose results and unique inputs have been saved.

Stop the VM before making a whole-disk archival copy; a copy of a running disk is not a consistent
snapshot.

Keep these together:

- the selected commit and any diff;
- the ISO identity and the QEMU command/version;
- the `dpkg-query -W` package manifest and the compiler/Meson versions;
- the source locks, build reports and test outputs.

Record a Python environment's package list as well if one was used.

These records let another developer recreate the tested inputs; a fresh install from moving package
mirrors alone cannot promise byte-identical binaries.

## Target flags and outputs

Use explicit i686/target flags rather than `-march=native` for laptop artifacts.
The build VM exposes a modern host CPU. Keep qualification runs in new output
directories and retain command, source, toolchain and result identities.

Retain compiler flags, source identities, the unstripped binary and its build
report when resolving device addresses. Debug-prefix mappings must be recorded
with the build rather than assumed from another tool's output layout. The
CPU builder's [object reuse](#cpu-libraries) never reuses a test verdict.

Installation, boot images and hardware trials are separately qualified steps.
A successful compilation alone is not permission to dispatch GPU work.

## Source formatting

Formatting is a review aid, separate from compiler warnings and correctness tests. Ruff also checks
Python imports, names and common errors.

Use four spaces in Python and userspace C/C++, and kernel-style tabs with width eight under
`kernel/`. `.editorconfig`, the root and kernel `.clang-format` files, and `ruff.toml` define those
defaults. C fragments in `.inc` files follow the directory that they are in.

`make check-format`, part of `make check`, checks the format of every C, C++ and Python source of
ours in the tree, changed or not, and the Ruff lint rules on Python (`style.py format-check --all`,
about a second).

Vendored sources keep their upstream style: `THIRD_PARTY` in
[`tools/style.py`](../../tools/style.py) is the one list of them, and it follows the
[benchmark notices](../../NOTICES.md#benchmark-tools). Add a path there only with a notice that
names its upstream.

The MSVDX firmware and microkernel assembly sources have no formatter.

Use [Ruff](https://docs.astral.sh/ruff/formatter/) 0.11.13 for Python and clang-format 23.1.4 for
C/C++. They can run on the development host; they do not need to run in the i386 guest, and the
driver build requires neither.

After `make fetch-check-inputs` the Make targets below install both into `build/check-tools`.

To run them directly, check only the files being reviewed. The format of a Python file:

```sh
ruff format --no-cache --check tools/check-project.py
```

The lint rules of a Python file:

```sh
ruff check --no-fix --no-cache tools/check-project.py
```

The format of a C or C++ file:

```sh
clang-format --dry-run --Werror src/compiler/use_encode.c
```

To apply formatting to an agreed file set, use one of these, then inspect the diff. For Python:

```sh
ruff format --no-cache FILE
```

For C/C++:

```sh
clang-format -i FILE
```

Preserve numeric tables, shader fixtures, macro boundaries, ABI declarations and exact-source test
extracts.

Include ordering and comment reflow are disabled in the C configuration; Ruff preserves quote style
and does not rewrite code examples in docstrings. Source-sensitive fixtures still need their
affected checks after formatting.

The developer commands `make lint`, `make format` and `make format-check` share one file selector.
Pass `FILES="path/to/file.py kernel/component.c"` for your owned changes; without `FILES` they
select staged sources only.

- `lint` runs the existing Ruff rules without fixes.
- `format-check` checks Python/C/C++ formatting and the Ruff lint rules without writes.
- `format` changes only the selected working files and never stashes, stages or commits them.

C correctness diagnostics remain in strict component builds. Set `RUFF` or `CLANG_FORMAT` to an
executable path to use another copy of the pinned version. They are used for source formatting.

The selector recognizes C++ sources and headers as well as C and included C fragments. An explicitly
requested recognized source must reach its formatter or produce a refusal; it must not disappear
silently from the selection.

A vendored source is refused when named and left out of the staged selection.

`make check-shell`, also part of `make check`, runs [ShellCheck](https://www.shellcheck.net/) 0.12.0
at its default severity on every shell script of ours: each `.sh` file, and each file without a
suffix that has a shell shebang or a `# shellcheck shell=` line (`style.py shellcheck --all`). A
fragment that another script sources or embeds carries that line instead of a shebang.

Fix a finding, or disable it in the script, at the line it is about, with a short reason; never for
a directory.

The package templates (`*.in`, `xlibre.APKBUILD`) are not shell until they are rendered, and are not
checked.

ShellCheck publishes no 32-bit x86 program: the pinned one is x86-64, which an i386 container on a
64-bit kernel runs. Under a 32-bit kernel the check says that it was skipped.

`make check-actions`, also part of `make check`, runs
[actionlint](https://github.com/rhysd/actionlint) 1.7.12 on the GitHub workflows
(`style.py actionlint`):

- their syntax, expressions and the actions they use, an action too old for GitHub's runners
  included;
- ShellCheck on each `run:` block (left out under a 32-bit kernel, as above).

Every action a workflow uses is pinned to the full commit of a release, with that release's version
in a comment (`uses: actions/checkout@<commit> # v7.0.1`); a new version is a new pin.

For prose, use short paragraphs and headings that describe the interface or operation. Long guides
have a small set of local links; short README files do not need a full table of contents. Keep
existing heading anchors when adding subsections.

Use Mermaid for connected flows and text blocks for commands or literal layouts.

The [documentation checks](tests.md#documentation-checks) validate local paths, anchors, device
pages and stale names; they do not assess prose quality or verify external websites.

Markdown uses `.markdownlint.json`: prose lines target 100 columns; command
blocks and tables keep their natural width. Repeated headings are allowed under
different parents. The permitted HTML covers logo images and centering, collapsible details
and explicit anchors for stable links.

Mark a warning with a GitHub alert, a blockquote whose first line is the alert type alone:

```markdown
> [!CAUTION]
> **Short statement of the danger.** What can go wrong, in plain words.
```

Use:

- `[!CAUTION]` (red) for a risk of damage, data loss or a hang;
- `[!WARNING]` (amber) for something that can stop a step from working;
- `[!NOTE]` (blue) for a fact a reader must not miss.

`[!TIP]` and `[!IMPORTANT]` are also accepted.

Start the alert at the beginning of a line and begin every line of it with `>`. GitHub renders it as
a coloured callout, and the site hook `tools/mkdocs_site_links.py` turns it into the site's
admonition of the same colour.

Keep alerts few and short; other MkDocs admonition syntax such as `!!!` does not render on GitHub.

### Preview the documentation site

[Documentation checks](tests.md#documentation-checks) owns the pinned MkDocs setup,
the strict preview and repository checks. Use the preview to follow changed links
and inspect rendered diagrams.
