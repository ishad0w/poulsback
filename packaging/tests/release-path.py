#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Walk a user's package path for one matrix cell in a disposable QEMU guest.

Scenarios (each from a fresh overlay on the prepared guest disk):
  upgrade       the candidate installed and booted; a module built from its
                headers loads; the stock upgrade to a newer synthetic
                release; Xorg -> XLibre -> Xorg; Wayland only; five more
                releases while running the candidate's kernel; the distro's
                stock kernel cleanup; purge.
  fresh         install the candidate on the stock system, boot it, purge; Debian
                also switches Xorg -> XLibre -> Xorg beside antiX's XLibre server.
  dist-upgrade  Debian 12 with the stack -> Debian 13 with the stack.
  piuparts      Debian's piuparts on each selection (clean chroot in the guest).
Alpine's kernel updates run from the stock kernel, as its users do, and
Xwayland stays installed across the XLibre switch.
Every pre-existing /etc file must be byte-identical at the end (apart from files
the base system itself rewrites), and GRUB's own configuration must not change.
Only the test guest ever runs grub-reboot.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from guest import Guest  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from build_targets import ARCHITECTURES  # noqa: E402


# Files the base system rewrites by itself (caches its triggers regenerate, such as
# Void's udev hardware database), and this test's own feed files.
GENERATED = re.compile(
    r"^/etc/(ld\.so\.cache|udev/hwdb\.bin|adjtime|resolv\.conf|machine-id|mtab|"
    r"apt/apt\.conf\.d/01autoremove-kernels|xbps\.d/pb-[a-z0-9]+\.conf|"
    r"apt/sources\.list\.d/pb-[a-z0-9]+\.list|apk/repositories\.d/pb-[a-z0-9]+\.list)$"
)
SNAPSHOT = "find /etc -xdev -type f -print0 | sort -z | xargs -0 sha256sum"
# GRUB's configuration and saved default. An empty next_entry is what this test's own
# grub-reboot leaves behind once GRUB has consumed it.
GRUB_STATE = (
    "cat /etc/default/grub; ls /etc/default/grub.d 2>/dev/null; "
    "grub-editenv list | grep -vx 'next_entry='"
)
# The GRUB path (submenu>entry id) of the normal entry booting kernel `rel`.
ENTRY_AWK = r"""
/^submenu / { match($0, /menuentry_id_option '[^']*'/); s = substr($0, RSTART + 21, RLENGTH - 22) }
/^[ \t]*menuentry / && index($0, "with Linux " rel "'") {
    match($0, /menuentry_id_option '[^']*'/); id = substr($0, RSTART + 21, RLENGTH - 22)
    print (/^[ \t]/ ? s ">" : "") id; exit
}
"""


def check(condition, message):
    if not condition:
        raise AssertionError(f"FAIL {message}")
    print(f"PASS {message}", flush=True)


def etc_snapshot(guest):
    rows = (line.split("  ", 1) for line in guest.run(SNAPSHOT).splitlines() if line)
    return {path: digest for digest, path in rows}


def module_trees(guest):
    """Installed Poulsback kernels: their module trees."""
    listing = guest.run(
        "for d in /usr/lib/modules/*-poulsback-*/kernel; do "
        "test -d $d && basename ${d%/kernel}; done",
        check=False,
    )
    return sorted(listing.split())


class Distro:
    """What differs between APT and XBPS; the scenarios are shared."""

    xorg_back = ("poulsback-xorg",)  # the documented switch back from XLibre
    # The system Mesa of a desktop user (installed before the baseline), the names that
    # count as its packages, and the system GL files they own.
    desktop_mesa = ()
    stock_mesa = r"media-libs/mesa"
    mesa_libraries = ("libEGL_mesa.so.0", "libGLX_mesa.so.0", "libgbm.so.1")

    def __init__(self, guest, options):
        self.guest, self.options = guest, options

    def stock_mesa_installed(self):
        return sorted(
            name for name in self.installed_names() if re.fullmatch(self.stock_mesa, name)
        )

    def mesa_state(self):
        """The installed system Mesa packages and the owner of each system GL file present."""
        paths = [f"{self.libdir}/{name}" for name in self.mesa_libraries] + [MESA_VENDOR]
        owners = {path: self.owner(path) for path in paths if present(self.guest, path)}
        return self.stock_mesa_installed(), owners

    def entry(self, release):
        path = self.guest.run(
            f"awk -v rel={release} -f /dev/stdin /boot/grub/grub.cfg", data=ENTRY_AWK.encode()
        )
        check(bool(path), f"GRUB has an entry for {release}")
        return path

    def boot(self, release, entry=None):
        return self.guest.reboot(release, entry=entry or self.entry(release))

    def prepare_apps(self, systems):
        pass  # binary distributions: each system package installs in one step below


class Apt(Distro):
    # The guest's own apt runs (its daily timers) hold the dpkg lock for a while after boot.
    apt_options = (
        "-y -q -o DPkg::Lock::Timeout=600 "
        "-o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold"
    )
    run_apt = f"DEBIAN_FRONTEND=noninteractive apt-get {apt_options}"
    kernel_glob = "'linux-image-*poulsback*'"
    xorg_core, xlibre_core = "xserver-xorg-core", "xserver-xlibre-core"
    system_mesa = "libegl-mesa0"
    desktop_mesa = ("libgl1-mesa-dri", "libegl-mesa0", "libglx-mesa0", "libgbm1")
    stock_mesa = r"libgl1-mesa-dri|libegl-mesa0|libglx-mesa0|libgbm1|libglapi-mesa|mesa-libgallium"
    # Distro packages that any Debian Xorg install pulls in (Recommends) and whose own
    # maintainer scripts edit /etc: dbus adds the messagebus user, libpam-systemd runs
    # pam-auth-update. They join the baseline, so /etc is compared against Debian's state.
    baseline_packages = ("dbus-user-session",)

    @property
    def libdir(self):
        return f"/usr/{ARCHITECTURES[self.options.arch].libdir}"

    def add_feed(self, name, tree, keyring, suite):
        self.guest.put_tree(tree, f"/var/tmp/pb-{name}")
        self.guest.run(
            f"echo 'deb [signed-by=/var/tmp/pb-{name}/{keyring}] file:/var/tmp/pb-{name} {suite} main'"
            f" > /etc/apt/sources.list.d/pb-{name}.list && apt-get update -q",
            timeout=900,
        )

    def drop_feeds(self):
        self.guest.run(
            "rm -rf /etc/apt/sources.list.d/pb-*.list /var/tmp/pb-* && apt-get update -q"
        )

    def refresh(self):
        self.guest.run(
            f"apt-get update -q && {self.run_apt} upgrade && "
            f"{self.run_apt} install {' '.join(self.baseline_packages)}",
            timeout=3600,
        )

    def install(self, *packages):
        self.guest.run(f"{self.run_apt} install {' '.join(packages)}", timeout=1800)

    def remove(self, *packages):
        self.guest.run(f"{self.run_apt} remove {' '.join(packages)}", timeout=1800)

    def upgrade(self):
        # apt (not apt-get) upgrade installs the new dependencies of upgraded metapackages.
        self.guest.run(
            f"DEBIAN_FRONTEND=noninteractive apt {self.apt_options} upgrade", timeout=1800
        )

    def autoremove(self):
        self.guest.run(f"{self.run_apt} autoremove", timeout=1800)

    def restore_mesa(self):
        pass  # removing poulsback-exclusive removes its diversion

    def owner(self, path):
        diverted = self.guest.run(f"dpkg-divert --listpackage {path}", check=False)
        return diverted or self.guest.run(f"dpkg-query -S {path} | cut -d: -f1", check=False)

    def take_app(self, key, system):
        self.install(key)

    def restore_app(self, key, system):
        # Its postrm removes the diversion: the system binary is back. Purged, so that its
        # conffile (/etc/mpv/mpv.conf) goes too, as the documentation tells users.
        self.guest.run(f"{self.run_apt} purge {key}", timeout=1800)

    def system_update(self, system):
        """The distribution ships the package again (a point release)."""
        self.guest.run(f"{self.run_apt} install --reinstall {system}", timeout=1800)

    def installed(self, package):
        status = self.guest.run(f"dpkg-query -W -f='${{db:Status-Abbrev}}' {package}", check=False)
        return status.startswith("ii")

    def installed_names(self):
        rows = self.guest.run("dpkg-query -W -f='${db:Status-Abbrev} ${Package}\\n'", check=False)
        return [row.split()[1] for row in rows.splitlines() if row.startswith("ii")]

    def stack_versions(self):
        rows = self.guest.run(
            "dpkg-query -W -f='${db:Status-Abbrev} ${Package} ${Version}\\n' "
            "'poulsback*' 'xserver-*-video-poulsback'",
            check=False,
        )
        return dict(row.split()[1:3] for row in rows.splitlines() if row.startswith("ii"))

    def kernels(self):
        rows = self.guest.run(
            f"dpkg-query -W -f='${{db:Status-Abbrev}} ${{Package}}\\n' {self.kernel_glob}",
            check=False,
        )
        prefix = len("linux-image-")
        return sorted(r.split()[1][prefix:] for r in rows.splitlines() if r.startswith("ii"))

    def candidate(self):
        self.add_feed(
            "new", self.options.cell / "candidate", "test-keyring.gpg", self.options.suite
        )

    def synthetic(self, index, feed):
        self.add_feed(f"syn{index}", feed / "candidate", "test-keyring.gpg", self.options.suite)
        self.upgrade()

    def cleanup(self):
        self.autoremove()

    def purge(self):
        self.guest.run(
            f"{self.run_apt} purge 'poulsback*' 'xserver-*-video-poulsback' {self.kernel_glob} "
            f"'linux-headers-*poulsback*' && {self.run_apt} autoremove --purge",
            timeout=1800,
        )
        self.drop_feeds()


class Xbps(Distro):
    xorg_core, xlibre_core = "xorg-server", "xlibre-xserver"
    libdir, system_mesa = "/usr/lib", "mesa"
    desktop_mesa = ("mesa-dri",)
    stock_mesa = r"mesa|mesa-dri|mesa-libgallium|libgbm"
    # XBPS reinstalls a swapped-out xorg-server as a dependency; naming it keeps a manually
    # installed server manual (docs/using/install.md).
    xorg_back = ("poulsback-xorg", "xorg-server")

    def add_feed(self, name, tree):
        self.guest.put_tree(tree, f"/var/tmp/pb-{name}")
        self.guest.run(
            # xbps takes a package from the first repository that has it, not the newest
            # version, so the guest sees one Poulsback feed at a time, as a user whose feed
            # URL moves to the next release. xbps asks on stdin whether to trust a new
            # repository key; the test trusts it.
            "rm -f /etc/xbps.d/pb-*.conf && "
            f"echo repository=/var/tmp/pb-{name} > /etc/xbps.d/pb-{name}.conf && "
            "yes | xbps-install -S",
            timeout=900,
        )

    def drop_feeds(self):
        self.guest.run("rm -rf /etc/xbps.d/pb-*.conf /var/tmp/pb-* && xbps-install -S", timeout=600)

    def refresh(self):
        # The stock kernels stay at the guest's release (held in the package database).
        self.guest.run(
            "for p in $(xbps-query -l | awk '{print $2}' | grep -E '^linux[0-9.]+(-headers)?-[0-9]'"
            " | sed 's/-[^-]*$//'); do xbps-pkgdb -m hold $p; done; "
            "yes | xbps-install -Su xbps; xbps-install -yu",
            timeout=3600,
        )

    def install(self, *packages):
        self.guest.run(f"xbps-install -y {' '.join(packages)}", timeout=1800)

    def remove(self, *packages):
        self.guest.run(f"xbps-remove -Ry {' '.join(packages)}", timeout=1800)

    def upgrade(self):
        self.guest.run("xbps-install -Syu", timeout=1800)

    def autoremove(self):
        self.guest.run("xbps-remove -oy", timeout=1800)

    def restore_mesa(self):
        # The documented undo reinstalls every package poulsback-exclusive replaced (removed):
        # `mesa` alone leaves out the DRI drivers, and GLX then has no visual.
        packages = json.loads((Path(__file__).resolve().parents[1] / "packages.json").read_text())
        replaced = packages["packages"]["poulsback-exclusive"]["xbps"]["replaces"]
        self.install(*(re.split(r"[<>=]", name, maxsplit=1)[0] for name in replaced))

    def owner(self, path):
        owner = self.guest.run(f"xbps-query -o {path} | sed -n '1s/: .*//p'", check=False)
        return owner.rsplit("-", 1)[0]

    def take_app(self, key, system):
        self.install(key)  # it replaces (removes) the system package

    def restore_app(self, key, system):
        self.remove(key)
        self.install(system)  # as for poulsback-exclusive: reinstall what it replaced

    def system_update(self, system):
        self.upgrade()

    def installed(self, package):
        return self.guest.run(f"xbps-query {package} >/dev/null && echo yes", check=False) == "yes"

    def installed_names(self):
        rows = self.guest.run("xbps-query -l | awk '{print $2}'", check=False)
        return [row.rsplit("-", 1)[0] for row in rows.split()]

    def stack_versions(self):
        rows = self.guest.run("xbps-query -l | awk '{print $2}'", check=False).split()
        return dict(row.rsplit("-", 1) for row in rows if row.startswith("poulsback"))

    def kernels(self):
        return module_trees(self.guest)

    def candidate(self):
        self.add_feed("new", self.options.cell / "candidate")

    def synthetic(self, index, feed):
        self.add_feed(f"syn{index}", feed / "candidate")
        self.upgrade()

    def cleanup(self):
        # Void's stock path: orphans go with xbps-remove -o, old kernels with vkpurge.
        self.autoremove()
        self.guest.run("vkpurge rm all", timeout=900)

    def purge(self):
        self.guest.run(
            # One transaction: poulsback needs a session selection, so neither goes alone.
            "set --; for p in poulsback-exclusive poulsback-xorg poulsback-xlibre "
            "poulsback-wayland poulsback-default-mode poulsback linux-poulsback "
            'linux-poulsback-headers; do xbps-query $p >/dev/null && set -- "$@" $p; done; '
            # Releases that earlier updates kept (--preserve) go with vkpurge, as the docs say.
            'xbps-remove -Ry "$@" && xbps-remove -oy && '
            "k=$(vkpurge list '*-poulsback-*'); [ -z \"$k\" ] || vkpurge rm $k",
            timeout=1800,
        )
        self.drop_feeds()


class Portage(Distro):
    """Gentoo: one overlay of binary ebuilds; USE flags pick the X server."""

    xorg_core, xlibre_core = "x11-base/xorg-server", "x11-base/xlibre-server"
    libdir = "/usr/lib"
    package = "x11-drivers/poulsback-bin"
    emerge = "FEATURES='-news' emerge --color=n --quiet-build=y --nospinner"

    def add_feed(self, name, tree):
        # One Poulsback overlay at a time (repository name poulsback), keyworded as the
        # install guide says; its distfiles go to DISTDIR as if fetched from SRC_URI, and
        # Portage checks them against the overlay Manifest.
        self.guest.put_tree(tree, f"/var/tmp/pb-{name}")
        self.guest.run(
            "rm -f /etc/portage/repos.conf/pb-*.conf && mkdir -p /etc/portage/repos.conf && "
            f"printf '[poulsback]\\nlocation = /var/tmp/pb-{name}/overlay\\nauto-sync = no\\n' "
            f"> /etc/portage/repos.conf/pb-{name}.conf && "
            "echo '*/*::poulsback ~x86' > /etc/portage/package.accept_keywords/pb-poulsback && "
            f"cp /var/tmp/pb-{name}/distfiles/*/* /var/cache/distfiles/"
        )

    def drop_feeds(self):
        self.guest.run(
            "rm -rf /etc/portage/repos.conf/pb-*.conf /etc/portage/package.accept_keywords/pb-* "
            "/etc/portage/package.use/pb-* /var/tmp/pb-* /var/cache/distfiles/poulsback-* "
            "/var/cache/binpkgs/x11-drivers /var/cache/binpkgs/Packages"
        )

    def refresh(self):
        pass  # the guest keeps its pinned Portage tree (no sync: that rebuilds the world)

    def use(self, flags):
        """The user's server choice, in package.use; a reinstall applies it."""
        self.guest.run(
            f"echo '{self.package} {flags}' > /etc/portage/package.use/pb-poulsback && "
            f"{self.emerge} --update --newuse {self.package}",
            timeout=3600,
        )

    def install(self, *atoms):
        self.guest.run(f"{self.emerge} --noreplace {' '.join(atoms)}", timeout=3600)

    def remove(self, *atoms):
        self.guest.run(f"{self.emerge} --deselect {' '.join(atoms)}", timeout=600)
        self.autoremove()

    def upgrade(self):
        self.guest.run(f"{self.emerge} --update --deep --newuse @world", timeout=3600)

    def autoremove(self):
        self.guest.run(f"{self.emerge} --depclean", timeout=1800)

    def cleanup(self):
        self.autoremove()

    def installed(self, atom):
        return self.guest.run(f"qlist -ICe {atom}", check=False) != ""

    def installed_names(self):
        return self.guest.run("qlist -IC", check=False).split()

    def stack_versions(self):
        version = self.guest.run(f"qlist -ICv {self.package}", check=False)
        return {self.package: version.removeprefix(f"{self.package}-")} if version else {}

    def kernels(self):
        # Package-owned trees: the kernel sources poulsback-kernel-bin installs. Portage keeps
        # /lib/modules/* on unmerge (UNINSTALL_IGNORE).
        listing = self.guest.run("ls -d /usr/src/linux-[0-9]*-poulsback-* 2>/dev/null", check=False)
        return sorted(row.removeprefix("/usr/src/linux-") for row in listing.split())

    def leftovers(self):
        """Module trees of kernels no package owns any more, but the running one."""
        kept = {*self.kernels(), self.guest.run("uname -r")}
        return [r for r in module_trees(self.guest) if r not in kept]

    def remove_leftovers(self):
        # The handbook's step after emerge --depclean: delete the removed kernels' files
        # and let GRUB's stock script list what is left.
        stale = self.leftovers()
        if stale:
            self.guest.run(
                "; ".join(
                    # installkernel keeps a reinstalled release's previous files as *.old
                    f"rm -rf /usr/lib/modules/{r} /boot/vmlinuz-{r} /boot/System.map-{r} "
                    f"/boot/config-{r} /boot/initramfs-{r}.img /boot/vmlinuz-{r}.old "
                    f"/boot/System.map-{r}.old /boot/config-{r}.old /boot/initramfs-{r}.img.old"
                    for r in stale
                )
                + "; grub-mkconfig -o /boot/grub/grub.cfg"
            )

    def owner(self, path):
        return self.guest.run(f"qfile -qC {path}", check=False)

    def prepare_apps(self, systems):
        """The USE flags the overlay's application builds were made with (their apps image, whose
        zz-pb-glamor turns Mesa's vaapi off again: the last flag of a file wins), then the system
        packages, from the binary host or built: hours, not one install's hour."""
        image = Path(__file__).resolve().parents[1] / "images/gentoo-i686/package.use"
        use = b"".join((image / name).read_bytes() for name in ("zz-pb-apps", "apps-autounmask"))
        use += b"media-libs/mesa wayland -vaapi\n"
        self.guest.run("cat > /etc/portage/package.use/zz-pb-apps", data=use)
        self.guest.run(f"{self.emerge} --noreplace {' '.join(systems)}", timeout=6 * 3600)

    def take_app(self, key, system):
        # The overlay masks its builds of distribution packages; the user unmasks one.
        self.guest.run(
            "mkdir -p /etc/portage/package.unmask && "
            f"echo '{system}::poulsback' > /etc/portage/package.unmask/pb-{key}"
        )
        self.guest.run(f"{self.emerge} --oneshot {system}", timeout=3600)

    def restore_app(self, key, system):
        self.guest.run(f"rm -f /etc/portage/package.unmask/pb-{key}")
        self.guest.run(f"{self.emerge} --oneshot {system}", timeout=7200)

    def system_update(self, system):
        # The pinned tree holds no newer build; an update of the package keeps ours.
        self.guest.run(f"{self.emerge} --oneshot --update {system}", timeout=3600)

    def candidate(self):
        self.add_feed("new", self.options.cell / "candidate")

    def synthetic(self, index, feed):
        self.add_feed(f"syn{index}", feed / "candidate")
        self.upgrade()

    def purge(self):
        self.guest.run(
            f"{self.emerge} --deselect {self.package}; {self.emerge} --depclean",
            timeout=1800,
        )
        self.remove_leftovers()
        self.drop_feeds()


class Apk(Distro):
    """Alpine: apk keeps exactly what /etc/apk/world needs, so a kernel package nothing needs
    any more goes in the same transaction; stock GRUB entries are named by kernel flavour."""

    xorg_core, xlibre_core = "xorg-server", "xlibre-xserver"
    libdir = "/usr/lib"
    stock_mesa = r"mesa(-[a-z-]+)?"
    desktop_mesa = ("mesa-dri-gallium",)
    # No libglvnd: poulsback-mesa takes the system library names themselves.
    mesa_libraries = ("libGL.so.1", "libEGL.so.1", "libGLESv2.so.2", "libgbm.so.1")

    def add_feed(self, name, tree, key):
        # One Poulsback line at a time, as a user whose feed moves to the next release; its key
        # goes where apk trusts keys.
        self.guest.put_tree(tree, f"/var/tmp/pb-{name}")
        self.guest.run(f"cat > /etc/apk/keys/{shlex.quote(key.name)}", data=key.read_bytes())
        self.guest.run(
            "rm -f /etc/apk/repositories.d/pb-*.list && mkdir -p /etc/apk/repositories.d && "
            f"echo /var/tmp/pb-{name} > /etc/apk/repositories.d/pb-{name}.list && apk update -q",
            timeout=900,
        )

    @staticmethod
    def feed_key(candidate):
        keys = sorted(candidate.glob("*.rsa.pub"))
        check(len(keys) == 1, f"one candidate key in {candidate}: {[k.name for k in keys]}")
        return keys[0]

    def drop_feeds(self):
        keys = [*Path(self.options.cell, "candidate").glob("*.rsa.pub")]
        if self.options.synthetic:
            keys += self.options.synthetic.glob("feed*/candidate/*.rsa.pub")
        self.guest.run(
            "rm -rf /etc/apk/repositories.d/pb-*.list /var/tmp/pb-* "
            + " ".join(shlex.quote(f"/etc/apk/keys/{k.name}") for k in keys)
            + "; rmdir /etc/apk/repositories.d 2>/dev/null; apk update -q",
            timeout=600,
        )

    @staticmethod
    def module_release(files):
        """The kernel release in a package's file list (apk info -L)."""
        return re.search(r"^lib/modules/([^/\s]+)/", files, re.M).group(1)

    def stock_release(self):
        """The release of the installed linux-lts (the stock kernel)."""
        return self.module_release(self.guest.run("apk info -qL linux-lts"))

    def track_stock(self):
        """An Alpine update replaces linux-lts in place: the stock entry boots the new one."""
        self.options.stock = self.stock_release()

    def refresh(self):
        self.guest.run("apk upgrade -q --available", timeout=3600)
        if self.stock_release() != self.options.stock:
            self.track_stock()
            self.guest.reboot(self.options.stock)

    def entry(self, release):
        # 10_linux names an entry by the image: 'Alpine Linux ..., with Linux lts'.
        return super().entry("lts" if release == self.options.stock else release)

    def install(self, *packages):
        self.guest.run(f"apk add -q {' '.join(map(shlex.quote, packages))}", timeout=1800)

    def remove(self, *packages):
        self.guest.run(f"apk del -q {' '.join(packages)}", timeout=1800)

    def upgrade(self):
        self.guest.run("apk upgrade -q --available", timeout=1800)

    def autoremove(self):
        pass  # apk removes what nothing needs in every transaction

    def installed(self, package):
        return self.guest.run(f"apk info -e {package}", check=False) == package

    def installed_names(self):
        return self.guest.run("apk info -q", check=False).split()

    def stack_versions(self):
        versions = {}
        for row in self.guest.run("apk info -v", check=False).split():
            if row.startswith("poulsback"):
                name, version, revision = row.rsplit("-", 2)  # poulsback-xorg-1.2-r0
                versions[name] = f"{version}-{revision}"
        return versions

    def kernels(self):
        listing = self.guest.run("ls /boot/vmlinuz-*-poulsback-* 2>/dev/null", check=False)
        return sorted(row.removeprefix("/boot/vmlinuz-") for row in listing.split())

    @staticmethod
    def kernel_files(release):
        """What a kernel package and Alpine's triggers leave in /boot and /lib/modules."""
        return f"/lib/modules/{release} /boot/vmlinuz-{release} /boot/initramfs-{release}"

    def candidate(self):
        candidate = self.options.cell / "candidate"
        self.add_feed("new", candidate / "alpine", self.feed_key(candidate))

    def synthetic(self, index, feed):
        candidate = feed / "candidate"
        self.add_feed(f"syn{index}", candidate / "alpine", self.feed_key(candidate))
        self.upgrade()

    def owner(self, path):
        return self.guest.run(f"apk info -qW {path}", check=False)

    def take_app(self, key, system):
        self.install(key)  # it provides the system package's name: one transaction swaps them

    def restore_app(self, key, system):
        self.remove(key)  # the world still names the system package, which comes back

    def system_update(self, system):
        self.upgrade()

    @staticmethod
    def world_names(world):
        """Every Poulsback name in /etc/apk/world: selections and the user's '!' choices."""
        names = (re.match(r"!?((linux-)?poulsback[^<>=~]*)", row) for row in world.split())
        return [name.group(1) for name in names if name]

    def purge(self):
        names = self.world_names(self.guest.run("cat /etc/apk/world"))
        # poulsback-mesa provides the system Mesa names at their version, so apk keeps it for
        # them until it is named (docs/using/install.md "Remove Poulsback").
        if "poulsback-mesa" not in names and self.installed("poulsback-mesa"):
            names.append("poulsback-mesa")
        if names:
            self.guest.run(f"apk del -q {' '.join(names)}", timeout=1800)
        self.drop_feeds()
        # apk keeps a poulsback-mesa that is newer than Alpine's Mesa until the world refuses it.
        self.guest.run(
            "apk update -q && apk add -q '!poulsback-mesa' && apk del -q poulsback-mesa",
            timeout=1800,
        )


def probe(guest, options):
    guest.put_tree(options.probe.parent, "/var/tmp/probe")
    guest.run(f"insmod /var/tmp/probe/{options.probe.name} && rmmod {options.probe.stem}")
    check(True, "a module built from the packaged headers loads")


MESA_VENDOR = "/usr/share/glvnd/egl_vendor.d/50_mesa.json"


def present(guest, *paths):
    """Each path exists; a dangling link does not count (-L), as glvnd skips it."""
    return guest.run(f"ls -dL {' '.join(paths)} 2>/dev/null | wc -l", check=False) == str(
        len(paths)
    )


def initramfs_has_driver(guest, distro, release):
    """Whether the release's initramfs carries poulsback.ko through our hook: in an initramfs-tools
    image the module itself; in a dracut image also the 90poulsback module, since Void's own drm
    module (00-void.conf) already copies every KMS driver in its generic images."""
    if isinstance(distro, Apt):
        listing, modules = f"lsinitramfs /boot/initrd.img-{release}", None
    else:
        listing = f"lsinitrd /boot/initramfs-{release}.img"
        modules = f"lsinitrd -m /boot/initramfs-{release}.img | grep -cx poulsback"
    count = guest.run(f"{listing} | grep -c '/poulsback\\.ko$'", timeout=300, check=False)
    if not count.isdigit() or int(count) == 0:
        return False
    return modules is None or int(guest.run(modules, timeout=300, check=False) or 0) > 0


def early_load(guest, distro, options, release):
    """The driver loads before any display manager: from the initramfs of each Poulsback kernel,
    on Alpine from OpenRC's modules service in the boot runlevel. The stock kernel's image build
    and module load say nothing of it (no GMA500 in the guest, so nothing binds here)."""
    stock = options.stock
    if isinstance(distro, Apk):
        check(
            present(guest, "/usr/lib/modules-load.d/poulsback.conf")
            and " modules " in f" {guest.run('rc-update show boot')} ",
            "poulsback.conf in modules-load.d and modules in the boot runlevel",
        )
        # The guest has no GMA500: only the modules service loads it (pci_register_driver).
        check(
            guest.run("grep -c '^poulsback ' /proc/modules", check=False) == "1",
            "OpenRC's modules service loaded poulsback in the boot",
        )
        quiet = guest.run(f"modprobe -q -S {stock} poulsback 2>&1", check=False)
        check(not quiet, f"OpenRC's modprobe -q is silent on the stock kernel {stock} {quiet}")
        return
    check(
        initramfs_has_driver(guest, distro, release), f"poulsback.ko in the initramfs of {release}"
    )
    rebuild = (
        f"update-initramfs -u -k {stock}"
        if isinstance(distro, Apt)
        else f"dracut --force /boot/initramfs-{stock}.img {stock}"
    )
    said = [
        line
        for line in guest.run(f"{rebuild} 2>&1", timeout=1800).splitlines()
        if "poulsback" in line
    ]
    check(not said, f"the stock kernel's initramfs build says nothing of poulsback {said}")
    check(
        not initramfs_has_driver(guest, distro, stock), f"no poulsback.ko in the image of {stock}"
    )


def early_load_removal(guest, distro, releases):
    """poulsback-initramfs's removal rebuilds each Poulsback kernel's image without our addition (the
    module; on Void the poulsback dracut module, as initramfs_has_driver counts it); its reinstall
    adds it back. The removal is forced past the kernels that depend on it, so that they stay
    installed without it."""
    if isinstance(distro, Apt):
        guest.run("dpkg --purge --force-depends poulsback-initramfs", timeout=1800)
    else:
        guest.run("xbps-remove -Fy poulsback-initramfs", timeout=1800)
    for release in releases:
        check(
            not initramfs_has_driver(guest, distro, release),
            f"removing poulsback-initramfs takes our addition out of {release}'s image",
        )
    distro.install("poulsback-initramfs")
    # Back to a dependency of the kernels, as it was: the purge's orphan removal takes it then.
    if isinstance(distro, Apt):
        guest.run("apt-mark auto poulsback-initramfs")
    else:
        guest.run("xbps-pkgdb -m auto poulsback-initramfs")
    for release in releases:
        check(
            initramfs_has_driver(guest, distro, release),
            f"reinstalling poulsback-initramfs puts it back in {release}'s image",
        )


def graphics_layout(guest, distro):
    check(
        present(
            guest,
            "/usr/share/glvnd/egl_vendor.d/10_poulsback.json",
            f"{distro.libdir}/libEGL_poulsback.so.0",
            f"{distro.libdir}/libGLX_poulsback.so.0",
            f"{distro.libdir}/gbm/poulsback_gbm.so",
            f"{distro.libdir}/dri/poulsback_glx_dri.so",
            f"{distro.libdir}/dri/poulsback_drv_video.so",
            "/usr/share/X11/xorg.conf.d/10-poulsback.conf",
        ),
        "glvnd vendor, GBM backend, DRI stub, VA driver and OutputClass installed",
    )
    # The private libgallium resolves only through the vendor libraries' RUNPATH.
    unresolved = guest.run(
        f"ldd {distro.libdir}/libEGL_poulsback.so.0 {distro.libdir}/gbm/poulsback_gbm.so "
        f"{distro.libdir}/dri/poulsback_glx_dri.so | grep 'not found'",
        check=False,
    )
    check(not unresolved, f"vendor libraries resolve every library {unresolved}")


# Debian's exclusive mode: where the diverted Mesa vendor comes back while no display device runs
# the Poulsback driver (packaging/files/exclusive), and whether EGL then loads Mesa's vendor.
EXCLUSIVE_FALLBACK = "/run/poulsback-egl-mesa.json"
# Whether glvnd loads Mesa's vendor library: eglinfo prints no renderer string before
# mesa-utils 9 (Debian 12 has 8.5), so the dynamic loader says which vendors initialise.
MESA_LOADED = "LD_DEBUG=files eglinfo 2>&1 >/dev/null | grep -c 'calling init: .*/libEGL_mesa[.]so'"


def exclusive_on_off(guest, distro, options, release):
    distro.install(distro.system_mesa)
    check(present(guest, MESA_VENDOR), "the system Mesa EGL vendor is installed")
    distro.install("poulsback-exclusive")
    if isinstance(distro, Apt):
        exclusive_fallback(guest, distro, options, release)
    else:
        check(not present(guest, MESA_VENDOR), "exclusive mode hides the Mesa EGL vendor")
    check(present(guest, f"{distro.libdir}/libgbm.so.1"), "exclusive mode keeps system libgbm")
    distro.remove("poulsback-exclusive")
    distro.restore_mesa()
    check(present(guest, MESA_VENDOR), "leaving exclusive mode restores the Mesa EGL vendor")


def exclusive_fallback(guest, distro, options, release):
    """Exclusive mode hides Mesa's EGL vendor only while the Poulsback driver runs a display
    device. The guest's display device never runs it (no GMA500), as on a recovery kernel: the
    stock kernel boots with the package installed and EGL reaches Mesa. Removing the link, as the
    driver's bind does, hides Mesa again."""
    distro.install("mesa-utils")
    guest.run("udevadm settle")
    check(
        guest.run(f"readlink {MESA_VENDOR}") == EXCLUSIVE_FALLBACK and present(guest, MESA_VENDOR),
        "exclusive mode on a display device without the Poulsback driver: Mesa's vendor is back",
    )
    distro.boot(options.stock)
    check(present(guest, MESA_VENDOR), f"the stock kernel {options.stock} boots with Mesa's vendor")
    check(guest.run(MESA_LOADED, check=False) != "0", "EGL on the stock kernel loads Mesa's vendor")
    guest.run(f"rm {EXCLUSIVE_FALLBACK}")
    check(not present(guest, MESA_VENDOR), "with the driver bound, exclusive mode hides Mesa")
    check(guest.run(MESA_LOADED, check=False) == "0", "and EGL no longer loads it")
    distro.boot(release)
    distro.remove("mesa-utils")
    distro.autoremove()


def notices(guest, distro):
    """The boot package's notices are installed. A sleep refusal the kernel names (here the
    udev rule's program run by hand) leaves a logind inhibitor that says why, where logind runs."""
    check(
        present(
            guest,
            "/usr/libexec/poulsback/notice",
            "/etc/xdg/autostart/poulsback-notice.desktop",
            "/usr/lib/udev/rules.d/70-poulsback-sleep.rules",
        ),
        "stock-kernel and sleep notices installed",
    )
    # The CPU power settings stay off: the unit ships disabled and no configuration exists.
    check(
        present(
            guest,
            "/usr/libexec/poulsback/cpu-power-control",
            "/usr/lib/systemd/system/poulsback-cpu-power-control.service",
        )
        and not present(guest, "/etc/poulsback/cpu-power-control.conf"),
        "CPU power settings' boot script installed, no configuration",
    )
    # The rules directory is one the distribution's udev reads (its own rules live there too).
    # Alpine's default mdev runs no udev rules: there only the kernel's line remains (limits.md).
    if guest.run("command -v udevadm", check=False):
        others = guest.run(
            "ls /usr/lib/udev/rules.d | grep -v poulsback | grep -c '[.]rules$'", check=False
        )
        check(others not in ("", "0"), f"/usr/lib/udev/rules.d holds the system's rules ({others})")
    else:
        print("INFO no udev in this guest (mdev): the sleep rule has no reader", flush=True)
    if not isinstance(distro, Apt):
        return
    guest.run("/usr/libexec/poulsback/notice sleep held")
    inhibitors = guest.run("systemd-inhibit --list --no-legend --no-pager", check=False)
    check(
        "Poulsback" in inhibitors and "a reboot restores it" in inhibitors,
        f"a refused sleep leaves an inhibitor that says why {inhibitors!r}",
    )
    journal = guest.run("journalctl -b -t poulsback --no-pager -q", check=False)
    check("sleep unavailable" in journal, "and a journal line")
    guest.run("systemctl stop poulsback-sleep-inhibit && rm /run/poulsback-sleep")


def session_environment(guest, distro):
    """poulsback-env's default gstreamer-va set reaches a fresh login shell, an X session's hook
    and, under systemd, the user manager; disabled it reaches none; enabled again, it is back.
    The gtk3-gles set is off; enabled, it reaches a login shell."""
    unset = "${GST_VA_ALL_DRIVERS-unset}"
    xhook = (
        "/etc/X11/Xsession.d/60poulsback-env"
        if isinstance(distro, Apt)
        else "/etc/X11/xinit/xinitrc.d/60-poulsback-env.sh"
    )
    systemd = guest.run("test -d /run/systemd/system && echo y", check=False) == "y"

    def seen():
        login = guest.run(f"env -i HOME=/root TERM=dumb sh -lc 'echo {unset}'", check=False)
        xsession = guest.run(f"env -i sh -c '. {xhook}; echo {unset}'", check=False)
        user = None
        if systemd:
            user = guest.run(
                "systemctl --user daemon-reload && systemctl --user show-environment "
                "| sed -n 's/^GST_VA_ALL_DRIVERS=//p'",
                check=False,
            )
        return login, xsession, user

    if not isinstance(distro, Apt):
        check(
            guest.run(f"test -x {xhook} && echo y", check=False) == "y",
            "the xinitrc.d hook is executable (xinitrc sources only those)",
        )
    login, xsession, user = seen()
    check(
        login == "1" and xsession == "1",
        f"gstreamer-va on by default (login {login!r}, X {xsession!r})",
    )
    if systemd:
        check(user == "1", f"and in the systemd user manager {user!r}")
    gtk = "env -i HOME=/root TERM=dumb sh -lc 'echo ${GDK_GL-unset}'"
    check(guest.run(gtk, check=False) == "unset", "gtk3-gles is off by default")
    guest.run("poulsback-env enable gtk3-gles")
    login = guest.run(gtk, check=False)
    check(login == "gles:legacy", f"gtk3-gles enabled: in a login shell {login!r}")
    guest.run("poulsback-env disable gstreamer-va")
    login, xsession, user = seen()
    check(
        login == "unset" and xsession == "unset" and user in (None, ""),
        f"poulsback-env disable gstreamer-va turns it off ({login!r}, {xsession!r}, {user!r})",
    )
    guest.run("poulsback-env enable gstreamer-va")
    check(seen()[0] == "1", "poulsback-env enable gstreamer-va turns it on again")
    # The administrator's directory, which no package writes.
    guest.run("rm -rf /etc/poulsback")


# Replacement applications (release.lock apps): package key, system package per target family,
# and the binary the system package and ours share.
APPS = {
    "labwc": ("poulsback-labwc", {"gentoo": "gui-wm/labwc"}, "/usr/bin/labwc"),
    "mpv": ("poulsback-mpv", {"gentoo": "media-video/mpv"}, "/usr/bin/mpv"),
    "xfwm4": ("poulsback-xfwm4", {"gentoo": "xfce-base/xfwm4"}, "/usr/bin/xfwm4"),
}
# Xvfb and a D-Bus session bus (xfwm4 reads its settings from xfconfd) per family.
XVFB = {
    "debian": ("xvfb", "dbus"),
    "void": ("xorg-server-xvfb", "dbus"),
    "alpine": ("xvfb", "dbus"),
}
# The labwc check's screenshot tool and the X libraries of its override-redirect window.
LABWC_CHECK = {
    "debian": ("grim", "libx11-6", "libxrandr2"),
    "void": ("grim", "libX11", "libXrandr"),
    "alpine": ("grim", "libx11", "libxrandr"),
}
LABWC_TOOLS = ("labwc-top-layer-check", "labwc-layer-panel", "labwc-or-window")
CLIP = "/var/tmp/pb-clip.mkv"
MPV_CONFIG = "/etc/mpv/mpv.conf"  # poulsback-mpv's own (packages.json config)


def mpv_plays(guest, label):
    """mpv encodes a 2 s test clip with libavcodec's own MPEG-4 encoder, then plays it with
    software decoding and no video or audio output."""
    guest.run(
        f"rm -f {CLIP}; mpv --no-config --really-quiet 'av://lavfi:testsrc2=d=2:s=320x240:r=30' "
        f"--of=matroska --ovc=mpeg4 --o={CLIP}",
        timeout=300,
    )
    played = guest.run(
        f"mpv --no-config --vo=null --ao=null --hwdec=no --term-status-msg='' {CLIP} 2>&1; echo rc=$?",
        timeout=300,
    )
    check(
        # The track line's spacing differs between releases (0.35 "Video --vid=1 (mpeg4",
        # 0.40 "Video  --vid=1  (mpeg4").
        played.endswith("rc=0") and re.search(r"Video\s+--vid=1\s+\(mpeg4", played),
        f"{label} plays an MPEG-4 clip headless {played.splitlines()[-3:]}",
    )


def xfwm4_unredirects(guest, label, probe):
    """xfwm4 with its compositor runs under Xvfb, with its settings daemon on a session bus,
    and unredirects exactly the fullscreen windows that ask to bypass it: PROBE
    (tests/xfwm4-unredirect-probe.c, built with xfwm4) toggles a window's fullscreen state
    and hint and checks its redirection and the overlay window at each step."""
    guest.run("cat > /tmp/pb-unredirect-probe && chmod +x /tmp/pb-unredirect-probe", data=probe)
    result = guest.run(
        "Xvfb :9 -screen 0 1024x768x24 -nolisten tcp >/dev/null 2>&1 & x=$!; sleep 2; "
        "DISPLAY=:9 dbus-run-session -- sh -c "
        "'xfwm4 --compositor=on --sm-client-disable >/dev/null 2>&1 & p=$!; sleep 3; "
        "if kill -0 $p; then echo running; /tmp/pb-unredirect-probe; echo probe=$?; kill $p; fi; "
        "wait $p' 2>/dev/null; kill $x",
        timeout=120,
    )
    lines = result.splitlines()
    check("running" in lines, f"{label} runs under Xvfb with compositing")
    for line in lines:
        if line.startswith(("ok ", "FAIL ")):
            check(line.startswith("ok "), f"{label}: {line[3:] if line[0] == 'o' else line[5:]}")
    check("probe=0" in lines, f"{label} unredirect probe passes ({lines[-1:]})")


def labwc_hides_panel(guest, label, tools):
    """labwc runs headless with Xwayland and a top-layer panel; override-redirect windows that
    cover the output (root-sized, a 640x480 RandR-emulated mode, grown after mapping) hide
    the panel until they unmap, and a small one leaves it: TOOLS (tests/labwc-*, built with
    labwc) check the pixel under the panel at each step."""
    for name in LABWC_TOOLS:
        guest.run(f"mkdir -p /tmp/pb-labwc && cat > /tmp/pb-labwc/{name}", data=tools[name])
    guest.run("chmod +x /tmp/pb-labwc/*")
    result = guest.run("sh /tmp/pb-labwc/labwc-top-layer-check /tmp/pb-labwc", timeout=240)
    lines = result.splitlines()
    for line in lines:
        if line.startswith(("ok ", "FAIL ")):
            check(line.startswith("ok "), f"{label}: {line[3:] if line[0] == 'o' else line[5:]}")
    check("probe=0" in lines, f"{label} top-layer check passes ({lines[-1:]})")


def app_systems(options):
    """{application: system package} for the candidate's replacement applications."""
    family = options.target.split("-")[0]
    apps = json.loads((options.cell / "manifest.json").read_text()).get("apps", {})
    return {name: APPS[name][1].get(family, name) for name in sorted(apps)}


def install_app_systems(distro, options):
    """A user who replaces an application already has the system's build (and, for the
    xfwm4 check, Xvfb and a session bus; for the labwc check, grim and the X libraries):
    installed before the /etc baseline is taken."""
    systems = app_systems(options)
    family = options.target.split("-")[0]
    distro.prepare_apps(list(systems.values()))
    extra = XVFB[family] if "xfwm4" in systems and family in XVFB else ()
    extra += LABWC_CHECK[family] if "labwc" in systems and family in LABWC_CHECK else ()
    if systems:
        distro.install(*systems.values(), *extra)


def apps_on_off(guest, distro, options):
    """Each replacement application in the candidate takes the system package's place,
    works, survives a system update, and removal restores the system build."""
    family = options.target.split("-")[0]
    apps = json.loads((options.cell / "manifest.json").read_text()).get("apps", {})
    systems = app_systems(options)
    for name in sorted(apps):
        key, _, binary = APPS[name]
        system = systems[name]
        stock = guest.run(f"sha256sum {binary}").split()[0]
        check(name in distro.owner(binary), f"the system {name} owns {binary}")
        distro.take_app(key, system)
        owner = distro.owner(binary)
        if family == "gentoo":
            ours = "_p" in guest.run(f"qlist -ICv {system}", check=False)
        else:
            ours = owner == key
        check(ours, f"{key} provides {binary} ({owner})")
        check(
            guest.run(f"sha256sum {binary}").split()[0] != stock, f"{binary} is the patched build"
        )
        if name == "mpv":
            version = guest.run("mpv --no-config --version | head -n1")
            check(
                f"v{apps[name]['version']}-poulsback " in version,
                f"mpv --version is ours: {version}",
            )
            mpv_plays(guest, key)
            config = guest.run(
                f"grep -x 'hwdec=vaapi' {MPV_CONFIG}; mpv -v --vo=null --ao=null --frames=1 "
                f"{CLIP} 2>&1 | grep -c 'Setting option .hwdec. = .vaapi.'",
                check=False,
            )
            check(
                config.splitlines() == ["hwdec=vaapi", "1"],
                f"{key} ships {MPV_CONFIG} with hwdec=vaapi, which mpv reads",
            )
        elif name == "xfwm4" and family in XVFB:
            probe = options.cell / "apps/xfwm4/unredirect-probe"
            xfwm4_unredirects(guest, key, probe.read_bytes())
        elif name == "labwc" and family in LABWC_CHECK:
            tools = {
                tool: (options.cell / "apps/labwc" / tool).read_bytes() for tool in LABWC_TOOLS
            }
            labwc_hides_panel(guest, key, tools)
        distro.system_update(system)
        check(distro.owner(binary) == owner, f"{key} keeps {binary} through a system update")
        distro.restore_app(key, system)
        if family == "gentoo":  # Portage may build the system package again
            back = "_p" not in guest.run(f"qlist -ICv {system}", check=False)
        else:
            back = guest.run(f"sha256sum {binary}").split()[0] == stock
        check(back and name in distro.owner(binary), f"removing {key} restores the system {name}")
        if name == "mpv":
            gone = guest.run(f"test -e {MPV_CONFIG} || echo gone", check=False)
            check(gone == "gone", f"removing {key} removes {MPV_CONFIG}")
            check(
                "-poulsback" not in guest.run("mpv --no-config --version | head -n1"),
                "mpv --version is the system's",
            )
            mpv_plays(guest, "the system mpv")


def system_graphics_layout(guest, distro):
    """Lock mesa_layout "system" (Alpine, no libglvnd): poulsback-mesa is the system Mesa."""
    libraries = [
        f"{distro.libdir}/{name}"
        for name in ("libEGL.so.1", "libGL.so.1", "libGLESv2.so.2", "libgbm.so.1")
    ]
    drivers = [
        f"{distro.libdir}/gbm/poulsback_gbm.so",
        f"{distro.libdir}/dri/poulsback_glx_dri.so",
        f"{distro.libdir}/dri/poulsback_drv_video.so",
    ]
    check(present(guest, *libraries, *drivers), "system GL/EGL/GBM, GBM backend, DRI and VA driver")
    conf = "/usr/share/X11/xorg.conf.d/10-poulsback.conf"
    owner = guest.run(f"apk info -qW {conf}", check=False)
    check(owner == "poulsback-ddx", f"the Xorg DDX ships its OutputClass {conf}: {owner!r}")
    owners = {guest.run(f"apk info -qW {path}", check=False) for path in libraries}
    check(owners == {"poulsback-mesa"}, f"poulsback-mesa owns the system GL libraries {owners}")
    stock = distro.stock_mesa_installed()
    check(not stock, f"poulsback-mesa replaces the stock Mesa packages {stock}")
    unresolved = guest.run(
        f"ldd {' '.join(libraries + drivers)} 2>&1 | grep -E 'not found|Error'", check=False
    )
    check(not unresolved, f"the libraries resolve every library {unresolved}")


# antiX's XLibre server (repo.antixlinux.com trixie main, 2:25.2.2-1.0antix1): the relations
# and the conffile that matter here, as file-less stand-ins in a repository of their own, with
# a later antiX upload (2:25.2.9) that outranks the Poulsback server's version.
ANTIX_CONFFILE = "/etc/X11/xorg.conf.d/10-nvidia-modules-debian.conf"
ANTIX_CORE = (
    "Conflicts: xserver-xorg-core, xserver-xorg-video-modesetting",
    "Replaces: xserver-xorg-video-modesetting",
    "Provides: xorg-input-abi-26, xorg-video-abi-25, xorg-video-abi-28, "
    "xserver-xorg-core (= 2:21.98), xserver-xorg-video-modesetting",
)
ANTIX_XLIBRE = (
    (
        "xserver-xlibre-core",
        "2:25.2.2-1.0antix1",
        *ANTIX_CORE,
        "Depends: xserver-xlibre-common (>= 2:25.2.2-1.0antix1)",
    ),
    (
        "xserver-xlibre-core",
        "2:25.2.9-1.0antix1",
        *ANTIX_CORE,
        "Depends: xserver-xlibre-common (>= 2:25.2.2-1.0antix1)",
    ),
    (
        "xserver-xlibre-common",
        "2:25.2.2-1.0antix1",
        "Depends: xlibre-x11-common",
        "Conflicts: xserver-common",
        "Provides: xserver-common (= 2:25.2.2-1.0antix1)",
    ),
    (
        "xlibre-x11-common",
        "1:7.8+5.0antix1",
        "Conflicts: x11-common",
        "Provides: x11-common (= 1:7.8+5.0antix1)",
    ),
)
ANTIX_NAMES = sorted({name for name, *_ in ANTIX_XLIBRE})
# XLibre-only syntax (Module in an OutputClass): Xorg 21 stops on it with "no screens found".
ANTIX_CONFFILE_TEXT = (
    'Section "OutputClass"\n    Identifier "nvidia"\n    MatchDriver "nvidia-drm"\n'
    '    Module "glxserver_nvidia"\nEndSection\n'
)
CONFIG_FILES_STATE = (
    "dpkg-query -W -f='${db:Status-Abbrev} ${Package}\\n' | awk '$1 == \"rc\" { print $2 }'"
)


def antix_feed(guest):
    """A repository with antiX's XLibre server beside the candidate, as antiX users have."""
    repo, packages = "/var/tmp/pb-antix", []
    for name, version, *fields in ANTIX_XLIBRE:
        root = f"/var/tmp/antix-{name}-{version.replace(':', '_')}"
        control = [f"Package: {name}", f"Version: {version}", *fields, "Architecture: all"]
        control += ["Maintainer: test <test@invalid>", "Description: antiX stand-in"]
        guest.run(
            f"mkdir -p {root}/DEBIAN {repo} && cat > {root}/DEBIAN/control",
            data=("\n".join(control) + "\n").encode(),
        )
        if name == "xserver-xlibre-common":
            guest.run(
                f"mkdir -p {root}{ANTIX_CONFFILE.rsplit('/', 1)[0]} && "
                f"cat > {root}{ANTIX_CONFFILE} && echo {ANTIX_CONFFILE} > {root}/DEBIAN/conffiles",
                data=ANTIX_CONFFILE_TEXT.encode(),
            )
        deb = f"{repo}/{root.rsplit('/', 1)[1]}.deb"
        size, digest = guest.run(
            f"dpkg-deb -b {root} {deb} >/dev/null && stat -c %s {deb} && sha256sum < {deb}"
        ).split()[:2]
        packages.append(
            "\n".join(control) + f"\nFilename: ./{deb.rsplit('/', 1)[1]}\nSize: {size}\n"
            f"SHA256: {digest}\n"
        )
    guest.run(f"cat > {repo}/Packages", data="\n".join(packages).encode())
    guest.run(
        f"echo 'deb [trusted=yes] file:{repo} ./' > /etc/apt/sources.list.d/pb-antix.list && "
        "apt-get update -q",
        timeout=900,
    )


def apt_switch_back(guest, distro):
    """With antiX's XLibre server in a configured repository, Xorg -> XLibre -> Xorg takes
    the Poulsback server and leaves Debian's x11-common and xserver-common alone."""
    before = set(guest.run(CONFIG_FILES_STATE).split())
    manual = set(guest.run("apt-mark showmanual").split())
    antix_feed(guest)
    distro.install("poulsback-xlibre")
    core = guest.run("dpkg-query -W -f='${Version}' xserver-xlibre-core")
    check("antix" not in core, f"switch to XLibre takes the Poulsback server {core}")
    taken = [name for name in ANTIX_NAMES if name != distro.xlibre_core and distro.installed(name)]
    commons = all(distro.installed(name) for name in ("x11-common", "xserver-common"))
    check(commons and not taken, f"x11-common and xserver-common stay {taken}")
    distro.install("poulsback-xorg")
    check(
        distro.installed(distro.xorg_core) and not distro.installed(distro.xlibre_core),
        "switch back to Xorg",
    )
    known = guest.run(
        f"dpkg-query -W -f='${{db:Status-Abbrev}}${{Package}}\\n' {' '.join(ANTIX_NAMES)} "
        "2>/dev/null | grep -v '^[up]n'",
        check=False,
    )
    check(not known and not present(guest, ANTIX_CONFFILE), f"no antiX XLibre package {known}")
    # Debian 12's xserver-xorg metapackage needs xserver-xorg-core, which the XLibre server does
    # not provide: the XLibre switch removes it and poulsback-xorg does not depend on it
    # (docs/using/install.md).
    left = sorted(set(guest.run(CONFIG_FILES_STATE).split()) - before - {"xserver-xorg"})
    check(not left, f"no packages left in config-files state {left}")
    # The XLibre switch removes the user's xserver-xorg-core (and Debian 13's
    # xserver-xorg-video-fbdev); the switch back reinstalls it as automatic, so the purge's
    # autoremove would take its dependencies' /etc files. The user's marks come back first.
    lost = sorted(manual - set(guest.run("apt-mark showmanual").split()))
    print(f"INFO manual marks the round trip dropped: {lost}", flush=True)
    if lost:
        guest.run(f"apt-mark manual {' '.join(lost)}")


def scenario_fresh(guest, distro, options, release):
    distro.candidate()
    distro.install("poulsback-xorg")
    check(release in distro.kernels(), f"kernel {release} installed")
    graphics_layout(guest, distro)
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)
    notices(guest, distro)
    session_environment(guest, distro)
    exclusive_on_off(guest, distro, options, release)
    if isinstance(distro, Apt):
        apt_switch_back(guest, distro)
    apps_on_off(guest, distro, options)


def stack_upgrade(guest, distro, options, layout):
    """The first synthetic release over the installed Xorg stack: every Poulsback userspace
    package moves to the new version, and the graphics layout still holds."""
    before = distro.stack_versions()
    check(bool(before), f"installed Poulsback packages {sorted(before)}")
    distro.synthetic(1, options.synthetic / "feed1")
    after = distro.stack_versions()
    stale = sorted(name for name, version in before.items() if after.get(name) in (None, version))
    check(not stale, f"the upgrade moves every Poulsback package to the new release {stale}")
    check(distro.installed("poulsback-xorg"), "the Xorg selection stays installed")
    layout(guest, distro)


def scenario_upgrade(guest, distro, options, release):
    distro.candidate()
    distro.install("poulsback")
    check(distro.installed("poulsback-xorg"), "poulsback pulls the Xorg selection by default")
    check(release in distro.kernels(), f"kernel {release} installed")
    graphics_layout(guest, distro)
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)
    early_load_removal(guest, distro, (release,))
    feeds = json.loads((options.synthetic / "releases.json").read_text())
    stack_upgrade(guest, distro, options, graphics_layout)
    kernels = distro.kernels()
    check(
        feeds[0] in kernels and release in kernels,
        f"synthetic release 1 installed beside the running {release}",
    )

    # The candidate carries the XLibre server on every target; no other repository is added.
    distro.install("poulsback-xlibre")
    check(
        distro.installed(distro.xlibre_core) and not distro.installed(distro.xorg_core),
        "switch to XLibre",
    )
    module = "/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so"
    check(guest.run(f"test -f {module} && echo ok", check=False) == "ok", "XLibre DDX installed")
    distro.install(*distro.xorg_back)
    check(
        distro.installed(distro.xorg_core) and not distro.installed(distro.xlibre_core),
        "switch back to Xorg",
    )
    distro.install("poulsback-wayland")
    if distro.installed("poulsback-xorg"):  # Debian lets the selections coexist; XBPS swaps
        distro.remove("poulsback-xorg")
    distro.autoremove()
    ddx = guest.run(
        "ls /usr/lib/xorg/modules/drivers/poulsback_drv.so "
        "/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so 2>/dev/null",
        check=False,
    )
    check(not ddx, "Wayland only: no DDX left")

    for index, newer in enumerate(feeds[1:], 2):
        distro.synthetic(index, options.synthetic / f"feed{index}")
        kernels = distro.kernels()
        check(
            newer in kernels and release in kernels,
            f"synthetic release {index} installed beside the running {release}",
        )
    grub = guest.run("cat /boot/grub/grub.cfg")
    check(
        release in grub and feeds[-1] in grub, "GRUB boots both the running and the newest kernel"
    )
    distro.cleanup()
    kept = distro.kernels()
    expected = sorted({release, feeds[-1]})
    check(kept == expected, f"stock cleanup keeps the running and the newest kernel: {kept}")


def scenario_dist_upgrade(guest, distro, options, release):
    distro.candidate()
    distro.install("poulsback-xorg")
    distro.boot(release)
    trixie = json.loads((options.trixie_cell / "manifest.json").read_text())["kernel_release"]
    guest.run(
        "for f in /etc/apt/sources.list /etc/apt/sources.list.d/*.sources; do "
        "test -f $f && sed -i 's/bookworm/trixie/g' $f; done; "
        "rm /etc/apt/sources.list.d/pb-new.list && apt-get update -q",
        timeout=900,
    )
    distro.add_feed("trixie", options.trixie_cell / "candidate", "test-keyring.gpg", "trixie")
    guest.run(distro.run_apt + " full-upgrade", timeout=3600)
    check(trixie in distro.kernels(), "dist-upgrade moves the stack to the Debian 13 build")
    check(distro.installed("poulsback-xorg"), "the Xorg stack stays installed")
    check(
        guest.run("grep -c trixie /etc/os-release", check=False) != "0", "the system is Debian 13"
    )
    distro.boot(trixie)
    probe(guest, options)


def scenario_piuparts(guest, distro, options, release):
    """Debian's piuparts on each selection: install, remove, purge in a clean chroot."""
    distro.candidate()
    distro.install("piuparts", "debootstrap")
    repo = "/var/tmp/pb-new"
    # The chroots and their initramfs builds outgrow the guest image: work on the scratch disk.
    guest.run(
        "test -z \"$(blkid /dev/sdb)\" && mkfs.ext4 -q /dev/sdb && "
        "mkdir -p /srv/piuparts && mount /dev/sdb /srv/piuparts"
    )
    # piuparts itself ignores the depmod leftovers under /lib/modules (its "HACKS" list);
    # merged-/usr Debian 13 kernels use /usr/lib/modules. /usr/lib/udev/ stays from Debian's
    # udev and X server packages on a merged-/usr chroot.
    stock = "--ignore-regex='/usr/lib/modules/([^/]*/(modules.*)?)?' --ignore=/usr/lib/udev/"
    for selection in (
        "poulsback-xorg",
        "poulsback-xlibre",
        "poulsback-wayland",
        "poulsback-exclusive",
    ):
        log = f"/var/tmp/piuparts-{selection}.log"
        result = guest.run(
            f"piuparts -d {options.suite} -m http://deb.debian.org/debian "
            f"--bindmount={repo} --extra-repo='deb [signed-by={repo}/test-keyring.gpg] "
            f"file:{repo} {options.suite} main' --tmpdir=/srv/piuparts {stock} -l {log} "
            f"--apt {selection} "
            ">/dev/null 2>&1; "
            f"echo rc=$?; tail -n 3 {log}",
            timeout=3600,
            check=False,
        )
        (options.work / f"piuparts-{options.target}-{selection}.log").write_text(
            guest.run(f"cat {log}", check=False) + "\n"
        )
        check(result.startswith("rc=0"), f"piuparts {selection}: {result.splitlines()[-1:]}")


def gentoo_fresh(guest, distro, options, release):
    distro.candidate()
    distro.install(distro.package)
    check(release in distro.kernels(), f"kernel {release} installed")
    graphics_layout(guest, distro)
    check(present(guest, MESA_VENDOR), "the system Mesa stays the EGL vendor for other GPUs")
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)
    notices(guest, distro)
    session_environment(guest, distro)
    apps_on_off(guest, distro, options)


def gentoo_upgrade(guest, distro, options, release):
    distro.candidate()
    distro.install(distro.package)
    check(release in distro.kernels(), f"kernel {release} installed")
    graphics_layout(guest, distro)
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)

    distro.use("-xorg -xlibre")
    ddx = guest.run("ls /usr/lib/xorg/modules/drivers/poulsback_drv.so 2>/dev/null", check=False)
    check(not ddx, "Wayland only (USE=-xorg): no DDX")
    distro.use("xorg -xlibre")
    check(present(guest, "/usr/lib/xorg/modules/drivers/poulsback_drv.so"), "USE=xorg: DDX back")

    feeds = json.loads((options.synthetic / "releases.json").read_text())
    before = distro.stack_versions()
    for index, newer in enumerate(feeds, 1):
        distro.synthetic(index, options.synthetic / f"feed{index}")
        check(newer in distro.kernels(), f"synthetic release {index} installed")
        if index == 1:
            after = distro.stack_versions()
            check(
                bool(before) and after.keys() == before.keys() and after != before,
                f"the upgrade moves poulsback-bin to the new release {before} -> {after}",
            )
            graphics_layout(guest, distro)
    distro.cleanup()
    kept = distro.kernels()
    check(kept == [feeds[-1]], f"emerge --depclean keeps the slot poulsback-bin needs: {kept}")
    stale = distro.leftovers()
    print(f"INFO module trees Portage keeps (UNINSTALL_IGNORE): {stale}", flush=True)
    distro.remove_leftovers()
    check(not distro.leftovers(), "the handbook's manual step removes them")


def alpine_fresh(guest, distro, options, release):
    distro.candidate()
    distro.install("poulsback-xorg")
    check(release in distro.kernels(), f"kernel {release} installed")
    system_graphics_layout(guest, distro)
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)
    notices(guest, distro)
    session_environment(guest, distro)
    apps_on_off(guest, distro, options)


def alpine_kernel_files(guest, release):
    return guest.run(f"ls -d {Apk.kernel_files(release)} 2>/dev/null", check=False).split()


def alpine_upgrade(guest, distro, options, release):
    distro.candidate()
    distro.install("poulsback")
    check(distro.installed("poulsback-xorg"), "poulsback pulls the Xorg selection by default")
    check(distro.kernels() == [release], f"kernel {release} installed")
    system_graphics_layout(guest, distro)
    boot = guest.run("apk info -e -v poulsback-boot", check=False).removeprefix("poulsback-boot-")
    stack = guest.run("apk info -e -v poulsback-xorg", check=False).removeprefix("poulsback-xorg-")
    check(boot == stack, f"poulsback-boot {boot} is this release's {stack}")
    distro.boot(release)
    probe(guest, options)
    early_load(guest, distro, options, release)
    # apk retires a kernel package in the transaction that stops needing it, so the install
    # guide boots the stock kernel before a kernel update.
    distro.boot(options.stock)
    feeds = json.loads((options.synthetic / "releases.json").read_text())
    stack_upgrade(guest, distro, options, system_graphics_layout)
    check(distro.kernels() == [feeds[0]], "synthetic release 1 replaces the kernel")

    # Xwayland keeps xorg-server-common, whose protocol.txt XLibre uses too: apk reports no error.
    distro.install("xwayland")
    distro.install("poulsback-xlibre", "!poulsback-xorg")
    check(
        distro.installed(distro.xlibre_core) and not distro.installed(distro.xorg_core),
        "switch to XLibre",
    )
    module = "/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so"
    check(present(guest, module), "XLibre DDX installed")
    owner = guest.run("apk info -qW /usr/share/X11/xorg.conf.d/10-poulsback.conf", check=False)
    check(owner == "poulsback-ddx-xlibre", f"the XLibre DDX ships its OutputClass: {owner!r}")
    distro.install("poulsback-xorg", "!poulsback-xlibre")
    check(
        distro.installed(distro.xorg_core) and not distro.installed(distro.xlibre_core),
        "switch back to Xorg",
    )
    owner = guest.run("apk info -qW /usr/lib/xorg/protocol.txt", check=False)
    check(owner == "xorg-server-common", f"protocol.txt stays xorg-server-common's: {owner!r}")
    distro.remove("xwayland")
    # The selections provide one versioned poulsback-session-mode: one transaction swaps them.
    distro.install("poulsback-wayland", "!poulsback-xorg")
    ddx = guest.run(
        "ls /usr/lib/xorg/modules/drivers/poulsback_drv.so "
        "/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so 2>/dev/null",
        check=False,
    )
    check(not ddx and not distro.installed(distro.xorg_core), "Wayland only: no X server or DDX")

    for index, newer in enumerate(feeds[1:], 2):
        distro.synthetic(index, options.synthetic / f"feed{index}")
        check(distro.kernels() == [newer], f"synthetic release {index} replaces the kernel")
    leftover = [path for rel in [release, *feeds[:-1]] for path in alpine_kernel_files(guest, rel)]
    check(not leftover, f"replaced kernels leave no files {leftover}")


SCENARIOS = {
    "piuparts": scenario_piuparts,
    "fresh": scenario_fresh,
    "upgrade": scenario_upgrade,
    "dist-upgrade": scenario_dist_upgrade,
}
GENTOO_SCENARIOS = {"fresh": gentoo_fresh, "upgrade": gentoo_upgrade}
ALPINE_SCENARIOS = {"fresh": alpine_fresh, "upgrade": alpine_upgrade}
TARGET_SCENARIOS = {"gentoo": GENTOO_SCENARIOS, "alpine": ALPINE_SCENARIOS}


def check_guest_base(base, target, inputs):
    """The guest disk's raw base must be the image pinned in the release lock, if it pins one."""
    chain = json.loads(
        subprocess.check_output(
            ["qemu-img", "info", "--backing-chain", "--output=json", base], text=True
        )
    )
    raw = Path(chain[-1]["filename"])
    disk = "disk.img"
    if not inputs:
        print(f"INFO the release lock pins no guest disk of {target}", flush=True)
        return
    pinned = inputs[disk]
    with raw.open("rb") as stream:
        actual = hashlib.file_digest(stream, "sha256").hexdigest()
    check(actual == pinned, f"guest disk {raw} is the pinned {target} {disk}")
    layer = inputs.get("guest.qcow2")
    if layer:  # a prepared user layer on the raw disk (Gentoo: the desktop runtime)
        with open(base, "rb") as stream:
            actual = hashlib.file_digest(stream, "sha256").hexdigest()
        check(actual == layer, f"guest layer {base} is the pinned {target} layer")


def run(options):
    manifest = json.loads((options.cell / "manifest.json").read_text())
    release = manifest["kernel_release"]
    lock = json.loads((Path(__file__).resolve().parents[1] / "release.lock.json").read_text())
    target = lock["targets"][manifest["target"]]
    options.arch = target["arch"]
    check_guest_base(options.guest_base, manifest["target"], target.get("qemu_inputs"))
    work = Path(tempfile.mkdtemp(prefix=f"{options.target}-{options.scenario}-", dir=options.work))
    print(f"guest work directory {work}", flush=True)
    scratch = 16 if options.scenario == "piuparts" else 0
    with Guest(
        work,
        options.guest_base,
        options.key,
        arch=options.arch,
        kvm=options.kvm,
        scratch_gib=scratch,
    ) as guest:
        guest.wait_boot(options.stock)
        # Guest images made from container root filesystems: a resolver for QEMU's user
        # network, and no container marker (with /.dockerenv systemd-detect-virt reports a
        # container and Debian's zz-update-grub deliberately does nothing).
        guest.run(
            "rm -f /.dockerenv /run/.containerenv; grep -q nameserver /etc/resolv.conf || "
            "echo 'nameserver 10.0.2.3' > /etc/resolv.conf"
        )
        distro = {"debian": Apt, "void": Xbps, "gentoo": Portage, "alpine": Apk}[
            options.target.split("-")[0]
        ](guest, options)
        # The guest images are dated snapshots: bring the base system current first, so
        # that the baseline below holds the distro's own updates and the comparison only
        # sees what the Poulsback packages do.
        distro.refresh()
        if options.scenario == "fresh":
            install_app_systems(distro, options)
        purges = options.scenario in ("fresh", "upgrade")
        if purges and distro.desktop_mesa:
            distro.install(*distro.desktop_mesa)
        mesa_before = distro.mesa_state() if purges else None
        before = etc_snapshot(guest)
        guest.run("tar -C / -cf /var/tmp/etc-before.tar etc")
        grub_before = guest.run(GRUB_STATE, check=False)
        stock_entry = distro.entry(options.stock)
        TARGET_SCENARIOS.get(options.target, SCENARIOS)[options.scenario](
            guest, distro, options, release
        )
        if options.scenario in ("dist-upgrade", "piuparts"):
            return  # the base system itself moved on; the other scenarios check /etc
        distro.boot(options.stock, entry=stock_entry)
        distro.purge()
        check(not distro.kernels(), "purge leaves no Poulsback kernel")
        leftover = guest.run("ls -d /boot/*poulsback* 2>/dev/null", check=False)
        check(not leftover, f"purge leaves no Poulsback boot files {leftover.split()}")
        left = [name for name in distro.installed_names() if "poulsback" in name]
        check(not left, f"purge leaves no Poulsback package {left}")
        mesa_after = distro.mesa_state()
        check(
            mesa_after == mesa_before,
            f"the system Mesa is back after the purge {mesa_before} -> {mesa_after}",
        )
        after = etc_snapshot(guest)
        changed = [
            p for p, d in sorted(before.items()) if after.get(p) != d and not GENERATED.match(p)
        ]
        if changed:
            # Evidence: what changed, and which packages the run installed.
            print(
                guest.run(
                    "mkdir -p /var/tmp/etc-before && tar -C /var/tmp/etc-before -xf "
                    "/var/tmp/etc-before.tar; "
                    + "; ".join(f"diff -u /var/tmp/etc-before{p} {p} | head -n 20" for p in changed)
                    + "; grep -h ' install ' /var/log/dpkg.log 2>/dev/null | awk '{print $4}' | "
                    "tr '\\n' ' '",
                    check=False,
                ),
                flush=True,
            )
        check(not changed, f"pre-existing /etc files unchanged ({len(before)} files): {changed}")
        grub_after = guest.run(GRUB_STATE, check=False)
        detail = "" if grub_after == grub_before else f": {grub_before!r} -> {grub_after!r}"
        check(grub_after == grub_before, f"GRUB configuration unchanged{detail}")
        distro.boot(options.stock, entry=stock_entry)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("target", choices=("debian-12", "debian-13", "void", "gentoo", "alpine"))
    parser.add_argument("scenario", choices=tuple(SCENARIOS))
    parser.add_argument("--cell", type=Path, required=True, help="Matrix target output directory")
    parser.add_argument("--synthetic", type=Path, help="synthetic-kernels.py output for this cell")
    parser.add_argument("--trixie-cell", type=Path, help="Debian 13 cell, for dist-upgrade")
    parser.add_argument("--guest-base", type=Path, required=True)
    parser.add_argument("--key", type=Path, required=True)
    parser.add_argument("--stock", required=True, help="Stock kernel release the guest boots")
    parser.add_argument("--probe", type=Path, required=True, help="Module built by check-candidate")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--kvm", action="store_true")
    options = parser.parse_args()
    options.suite = {"debian-12": "bookworm", "debian-13": "trixie"}.get(options.target)
    needs = {
        "upgrade": ("synthetic",),
        "dist-upgrade": ("trixie_cell",),
        "fresh": (),
        "piuparts": (),
    }
    for name in needs[options.scenario]:
        if getattr(options, name) is None:
            parser.error(f"{options.scenario} needs --{name.replace('_', '-')}")
    if options.scenario == "dist-upgrade" and options.target != "debian-12":
        parser.error("dist-upgrade starts from debian-12")
    if options.scenario == "piuparts" and not options.target.startswith("debian"):
        parser.error("piuparts is Debian's")
    if options.scenario not in TARGET_SCENARIOS.get(options.target, SCENARIOS):
        parser.error(f"{options.target} has no {options.scenario} scenario")
    run(options)


if __name__ == "__main__":
    main()
