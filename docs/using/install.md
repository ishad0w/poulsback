# Install

<a id="add-the-repository"></a>
**The repository page, <https://repo.poulsback.in/>, gives every command** for your distribution:
adding the repository and checking its key, installing, switching the X server, upgrading and
returning to an earlier release. This page says what the packages are, what to check after the
first boot, and how to remove them.

- Debian 12 i386, Void i686, Alpine x86 and Gentoo i686 are supported.
- Debian 12 amd64 is experimental. Its packages are for the 64-bit processors with a GMA 3600 or 3650
  ([Cedar Trail](limits.md#cedar-trail)) and also fit the Atom E640 of
  [Tunnel Creek](../hardware/platforms.md), where nobody has tried them. Such a computer can run
  the i386 packages instead, on Debian i386.
- Debian 13 amd64, Void x86_64 and Alpine x86_64 are experimental, too, for the same processors. Their
  packages were installed, started, upgraded and removed in virtual machines only, which have no GMA;
  nobody has tried them on a computer.
- Debian 13 i386 is experimental. It has no i386 kernel of its own: the Poulsback kernel is the only
  one, and the advice on a recovery kernel below does not apply.

The packages must match the installed system, not the processor. On Debian this prints `amd64` or
`i386`:

```sh
dpkg --print-architecture
```

The CPU must have MOVBE and SSSE3 (an Intel Atom of the Bonnell generation or later). Core 2 and the
first three generations of Core i do not work: they lack MOVBE. The packages refuse such a CPU
before they unpack a file. Alpine's `apk` cannot be stopped that way: it prints that the CPU lacks
`movbe` and installs all the same. Remove the packages then, or OpenGL programs crash; Alpine's
kernel still starts. Read [your device's page](../devices/index.md) before the first boot: some
machines need a kernel parameter. To build the packages yourself, see
[building](../development/building.md#upstream-linux-kernel-packages).

## Select the packages

<a id="metapackages"></a>
The common `poulsback` package brings the kernel and its headers, `poulsback-mesa` (OpenGL) and
`poulsback-vaapi` (video decoding). One selection comes with it and fits your display server;
the Xorg and XLibre selections exclude each other.

- `poulsback-xorg` is for a desktop on the Xorg server, and the default. It brings the generic VESA
  driver, a fallback for when Poulsback does not bind. VESA works only after a BIOS boot, not UEFI;
  from its version 2.6 (all but Debian 12) it also refuses when the boot left a framebuffer device,
  `/dev/fb0`. On Gentoo keep `vesa` in `VIDEO_CARDS`.
- `poulsback-xlibre` is for a desktop on the XLibre server. It has no VESA fallback.
- `poulsback-wayland` is for Wayland alone. Install the compositor and Xwayland from your
  distribution; Xwayland needs no DDX.
- On Gentoo the `xorg` (default) and `xlibre` USE flags of `x11-drivers/poulsback-bin` make this
  choice; for Wayland alone switch both off (`USE="-xorg -xlibre"`).
- `poulsback-mpv`, `poulsback-xfwm4` and `poulsback-labwc` are optional
  [patched applications](../development/building.md#patched-mpv-xfwm4-and-labwc-opt-in). Which of
  them exist depends on the distribution; Debian 12 has `poulsback-xfwm4` on i386 and none on amd64.

<a id="install-the-stack"></a>
`poulsback-exclusive` makes Poulsback the only EGL vendor, so a missing or broken driver shows an
error instead of slow software rendering. On Debian it stands aside under a kernel without the
Poulsback module. On Void EGL applications do not start under such a kernel while it is installed.

If Xorg stops with "no screens found" after a switch back from antiX's XLibre packages on Debian, run
this command; a configuration file they leave uses XLibre-only syntax:

```sh
apt purge xserver-xlibre-core xserver-xlibre-common xlibre-x11-common
```

<a id="debian-packages-in-a-folder"></a>
**Debian, from `.deb` files in a folder** instead of the repository: go to the folder, which holds the
packages of one release and one architecture, and run as root:

```sh
apt install ./linux-image-*.deb ./linux-headers-*.deb ./poulsback_*.deb ./poulsback-initramfs_*.deb \
  ./poulsback-mesa_*.deb ./poulsback-vaapi_*.deb ./poulsback-xorg_*.deb \
  ./xserver-xorg-video-poulsback_*.deb
```

This is the selection for Xorg. `apt` takes what else they need from Debian. Updates do not come by
themselves this way: install the next release's files with the same command.

**i386 programs on Debian 12 amd64** need the i386 Mesa beside the amd64 one, both of the same
version. With the repository set up for both architectures, run:

```sh
dpkg --add-architecture i386
apt update
apt install poulsback-mesa:i386
```

Add `poulsback-vaapi:i386` for an i386 player.

## The Poulsback kernel

The packages install Poulsback's own Linux 6.1.y kernel. Its `poulsback.ko` replaces the stock
`gma500_gfx`, so the driver runs only on that kernel; distribution kernels are not supported. For a
GMA 3600 or 3650 read [Cedar Trail](limits.md#cedar-trail) first. Linux fixes, security
fixes included, arrive only with new Poulsback kernel packages. Upstream maintains Linux 6.1 until
December 2027.

<a id="keep-the-previous-poulsback-kernel"></a>
Keep two other kernels in the boot menu: a distribution kernel for recovery and the last Poulsback
kernel that worked.

In this release the previous kernel works with the newer packages too: on a kernel without the
checked shader code request, Mesa writes shader code directly, as before.

The new kernel package refuses older packages. To return to an earlier release:

1. Start another kernel.
2. Install the earlier version of all Poulsback packages, the kernel's included, in one command that
   names each version: `apt install <package>=<version> ...`, `apk add <package>=<version> ...` or
   `xbps-install -f <package>-<version> ...`. The earlier packages must still be in the repository.
3. On Void run `vkpurge rm <release>` for the new kernel: its files stay in the boot menu, and it
   does not work with the earlier packages.

Debian and Void keep the previous one after an upgrade. `apt autoremove` can remove it unless you
run:

```sh
apt-mark manual linux-image-<release>
```

To keep it elsewhere, run this before the upgrade:

- **Alpine**, while the Poulsback kernel to keep is running:

    ```sh
    apk add linux-poulsback-$(uname -r)
    ```

    A kernel of release 0.20261217 or older kept this way cannot be started from the boot menu
    after the upgrade (extlinux may show an entry for it that does not start). Alpine's own kernel
    can.

- **Gentoo:**

    ```sh
    emerge --noreplace sys-kernel/poulsback-kernel-bin:<version>
    ```

An upgrade keeps the files in `/etc` that you edited. The package's own version, if it changed, lies
beside each one, as `<file>.new-<version>` on Void, `<file>.apk-new` on Alpine and
`._cfg0000_<file>` on Gentoo; Debian asks. After an interrupted upgrade on Void run
`xbps-reconfigure -a`.

## Boot and check the stack

The packages never change the boot loader's settings.

**GRUB.** If it starts another kernel, choose the Poulsback entry under **Advanced options**, or in
the top-level menu on Alpine (hold Shift or press Esc at power-on if the menu is hidden). To make it
the default:

1. Set `GRUB_DEFAULT=saved` in `/etc/default/grub`.
2. Regenerate the menu: `grub-mkconfig -o /boot/grub/grub.cfg`.
3. Run `grub-set-default` with the entry's title in quotes (`"submenu title>entry title"`; on
   Alpine the entry's title alone). The title names the release, so repeat this step after every
   kernel upgrade.

Kernel parameters go into `GRUB_CMDLINE_LINUX_DEFAULT` in `/etc/default/grub`; regenerate the menu
after each change.

**extlinux,** which Alpine's installer sets up on BIOS machines, starts Alpine's kernel after one
second. Press a key as soon as it counts down, then choose the entry with `poulsback` in its name.
To make it the default, also after upgrades:

1. Set `default=poulsback` in `/etc/update-extlinux.conf`. `default=lts` brings Alpine's kernel
   back.
2. Rewrite the menu:

    ```sh
    update-extlinux
    ```

Go back to `default=lts` the same way before you return to release 0.20261217 or older: those have
no `poulsback` entry, and the computer may then not start by itself. After an upgrade that was cut
off, choose Alpine's kernel in the menu and repeat the upgrade.

Kernel parameters go into `default_kernel_opts` in `/etc/update-extlinux.conf`, for every kernel; run
`update-extlinux` after each change.

**Room in `/boot` on Alpine:** keep 25 MB free (`df -h /boot`); the kernel and its initramfs take
13 MB, and an upgrade needs 6 MB more while it runs. After `No space left on device`, do not reboot:
the menu may be empty. Make room, then finish the installation (with GRUB, `apk fix` alone):

```sh
apk fix && update-extlinux
```

**Another boot loader on Alpine:** copy the entry of Alpine's kernel and name
`/boot/vmlinuz-<release>` and `/boot/initramfs-<release>` in it. Repeat this after each upgrade, as
their names change.

Under a kernel without the module, a notification after login says so. An
Xorg configuration of your own that forces the `poulsback` driver must go before you use Xorg on the
recovery kernel.

This shows the Poulsback release:

```sh
uname -r
```

This shows `poulsback` as the driver in use:

```sh
lspci -k -s 00:02.0
```

In the desktop session this shows direct rendering and the Poulsback renderer:

```sh
glxinfo -B
```

And this lists the video profiles:

```sh
vainfo
```

If one differs, see [troubleshooting](troubleshooting.md); otherwise go on to
[desktops](desktops.md) and [playback](playback.md).

## Remove Poulsback

1. Boot the recovery kernel.
2. If you use XLibre, switch back to Xorg. On Debian also install `xserver-xorg`, which the switch to
   XLibre removed:

    ```sh
    apt install xserver-xorg
    ```

3. Undo the [applications](../development/building.md#patched-mpv-xfwm4-and-labwc-opt-in) and
   [exclusive mode](../development/building.md#exclusive-mode-opt-in).
4. Remove the stack with the commands for your distribution below.
5. Remove the repository and its key: delete the files that the first step of the
   [repository page](https://repo.poulsback.in/) created and, on Alpine, its line in
   `/etc/apk/repositories`. Void keeps the key in `/var/db/xbps/keys/`, in the `.plist` file named
   after the fingerprint on that page.
6. On Alpine, bring back Alpine's Mesa. `apk` keeps `poulsback-mesa` while its version is newer than
   Alpine's. The second command refuses it, which installs Alpine's; the third takes the refusal out
   of `/etc/apk/world` again:

    ```sh
    apk update
    apk add '!poulsback-mesa'
    apk del poulsback-mesa
    ```

Settings you made yourself stay: delete `/etc/poulsback`, and undo the
[CPU power settings](../hardware/cpu-power.md#switching-the-controls-off) if you set any.

The clean-up commands also remove packages orphaned earlier.

- **Debian.** On Debian 13 i386 this removes the only kernel, and the machine no longer boots on its own.

    ```sh
    apt-get purge 'poulsback*' 'xserver-*-video-poulsback' 'linux-image-*poulsback*' 'linux-headers-*poulsback*'
    ```

    On amd64 that leaves the packages for i386 programs, if you installed any. Remove them too:

    ```sh
    apt-get purge 'poulsback*:i386'
    ```

    Then clean up:

    ```sh
    apt-get autoremove --purge
    ```

- **Void.** Use one command, and name only the installed ones of these packages:

    ```sh
    xbps-remove -R poulsback-xorg poulsback-xlibre poulsback-wayland poulsback-default-mode poulsback linux-poulsback linux-poulsback-headers
    ```

    Then clean up:

    ```sh
    xbps-remove -o
    ```

    Then list the Poulsback kernels:

    ```sh
    vkpurge list '*-poulsback-*'
    ```

    Remove each kernel that it shows:

    ```sh
    vkpurge rm <release>
    ```

- **Alpine.** For `<packages>`, name every Poulsback entry of `/etc/apk/world` (one written after
  `!` too, without the `!`). `poulsback-mesa` must be named as well: apk keeps it for Alpine's Mesa
  names otherwise.

    ```sh
    apk del <packages> poulsback-mesa
    ```

    If you set `default=poulsback` for extlinux, set `default=lts` back and run `update-extlinux`.

- **Gentoo.** Deselect the package:

    ```sh
    emerge --deselect x11-drivers/poulsback-bin
    ```

    Then clean up:

    ```sh
    emerge --depclean
    ```

    Delete the release's `/lib/modules` directory, `/boot` files and `package.use` entry, then
    regenerate the boot menu:

    ```sh
    grub-mkconfig -o /boot/grub/grub.cfg
    ```
