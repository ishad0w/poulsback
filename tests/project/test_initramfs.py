# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The early-load files of the kernel packages (packaging/files/initramfs) on stand-in tools: the
initramfs-tools hook and the dracut module take poulsback.ko only for a kernel that carries it and
say nothing for any other; the refresh in the packages' scripts rebuilds only an image of such a
kernel that lacks the module, through the generator that made it, and the removal's script only
one that holds it; and every family ships them where its tools read them."""

import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_packages import commands, script_under


ROOT = Path(__file__).resolve().parents[2]
FILES = ROOT / "packaging/files/initramfs"
# Kernels whose module tree has poulsback.ko (the stand-in modinfo answers for these only).
OURS = ("6.1.193-poulsback-a", "6.1.193-poulsback-b", "6.1.193-poulsback-c")
STOCK = "6.1.0-54-686-pae"
# The base tools the scripts use besides the stand-ins; nothing else is on PATH.
BASE_TOOLS = ("sh", "bash", "basename", "grep", "cat")


class Sandbox:
    """A scratch directory with a PATH of the base tools and logging stand-ins."""

    def __init__(self, work):
        self.work = Path(work)
        self.bin = self.work / "bin"
        self.bin.mkdir()
        self.log = self.work / "calls"
        self.log.touch()
        for tool in BASE_TOOLS:
            (self.bin / tool).symlink_to(shutil.which(tool, path="/usr/bin:/bin"))
        # modinfo -k RELEASE poulsback: found only in our kernels' trees.
        self.tool(
            "modinfo",
            'test "$1" = -k && test "$3" = poulsback || exit 2\n'
            f'case "$2" in {"|".join(OURS)}) exit 0 ;; esac\n'
            'echo "modinfo: ERROR: Module poulsback not found." >&2\nexit 1\n',
        )

    def tool(self, name, body, log=False):
        script = self.bin / name
        record = f'echo "{name} $*" >> {self.log}\n' if log else ""
        script.write_text(f"#!/bin/sh\n{record}{body}")
        script.chmod(0o755)

    def run(self, argv, env=None, text=None):
        return subprocess.run(
            argv,
            input=text,
            capture_output=True,
            text=True,
            env={"PATH": str(self.bin), **(env or {})},
            cwd=self.work,
        )

    def calls(self):
        return self.log.read_text().splitlines()


class TestInitramfsToolsHook(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)
        functions = self.box.work / "hook-functions"
        functions.write_text(
            f'manual_add_modules() {{ echo "manual_add_modules $*" >> {self.box.log}; }}\n'
        )
        hook = (FILES / "initramfs-tools-hook").read_text()
        places = {"/usr/share/initramfs-tools/hook-functions": functions}
        self.hook = script_under(hook, places, self.box.work / "hook")

    def tearDown(self):
        self.tmp.cleanup()

    def test_prereqs_names_none(self):
        done = self.box.run([self.hook, "prereqs"], env={"version": OURS[0]})
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
        self.assertEqual(self.box.calls(), [])

    def test_a_poulsback_kernel_gets_the_module_copied(self):
        done = self.box.run([self.hook], env={"version": OURS[0]})
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
        self.assertEqual(self.box.calls(), ["manual_add_modules poulsback"])

    def test_another_kernel_gets_nothing_and_no_message(self):
        done = self.box.run([self.hook], env={"version": STOCK})
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
        self.assertEqual(self.box.calls(), [])

    def test_copied_never_forced(self):
        """A force-load (modules.d, force_drivers, an initramfs modprobe) would ignore
        modprobe.blacklist= and fail on stock kernels."""
        for name in ("initramfs-tools-hook", "dracut-module-setup.sh"):
            text = (FILES / name).read_text()
            for forced in ("force_drivers", "add_drivers", "modprobe", "force_load"):
                self.assertNotIn(forced, "\n".join(commands(text)), name)


class TestDracutModule(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def dracut(self, kernel, step):
        """Source the module as dracut does (bash, $kernel set, hostonly on) and run one step."""
        script = (
            f'instmods() {{ echo "instmods hostonly=[$hostonly] $*" >> {self.box.log}; }}\n'
            f'hostonly=yes kernel={kernel}\n. {FILES / "dracut-module-setup.sh"}\n{step}\n'
        )
        return self.box.run(["bash", "-c", script])

    def test_check_includes_it_only_for_a_kernel_with_the_module(self):
        done = self.dracut(OURS[1], "check")
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
        # 255: dracut leaves the module out unless asked for it; no message either way.
        done = self.dracut(STOCK, "check")
        self.assertEqual((done.returncode, done.stdout, done.stderr), (255, "", ""))
        self.assertEqual(self.dracut(STOCK, "depends").returncode, 0)

    def test_installkernel_installs_it_whatever_the_host_loaded(self):
        done = self.dracut(OURS[1], "installkernel")
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(self.box.calls(), ["instmods hostonly=[] poulsback"])


class TestRefresh(unittest.TestCase):
    """packaging/files/initramfs/refresh.sh with /lib/modules and /boot under a scratch root."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)
        self.root = self.box.work / "root"
        for release in (*OURS, STOCK):
            (self.root / "lib/modules" / release).mkdir(parents=True)
        (self.root / "boot").mkdir()
        text = "#!/bin/sh\nset -e\n" + (FILES / "refresh.sh").read_text()
        places = {path: f"{self.root}{path}" for path in ("/lib/modules/", "/boot/")}
        self.script = script_under(text, places, self.box.work / "refresh")
        # A listing stand-in prints the image's own text, one path per line.
        for lister in ("lsinitramfs", "lsinitrd"):
            self.box.tool(lister, 'cat "$1"\n')

    def tearDown(self):
        self.tmp.cleanup()

    def image(self, name, *paths):
        (self.root / "boot" / name).write_text("".join(f"{p}\n" for p in paths))

    def test_initramfs_tools_rebuilds_only_images_without_the_module(self):
        a, b, c = OURS
        self.box.tool("update-initramfs", "exit 0\n", log=True)
        self.image(f"initrd.img-{a}", "usr/lib/modules/x/kernel/drivers/gpu/drm/i915/i915.ko")
        self.image(
            f"initrd.img-{b}", f"usr/lib/modules/{b}/kernel/drivers/gpu/drm/gma500/poulsback.ko"
        )
        self.image(
            f"initrd.img-{STOCK}", "usr/lib/modules/x/kernel/drivers/gpu/drm/gma500/gma500_gfx.ko"
        )
        # c has no image yet: its own kernel postinst makes one, with the hook in place.
        done = self.box.run([self.script])
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(self.box.calls(), [f"update-initramfs -u -k {a}"])

    def test_dracut_rebuilds_only_its_own_images(self):
        a, b, c = OURS
        self.box.tool("dracut", "exit 0\n", log=True)
        self.image(f"initramfs-{a}.img", "usr/lib/dracut/build-parameter.txt")
        self.image(f"initramfs-{b}.img", "usr/lib/dracut/x", f"lib/modules/{b}/poulsback.ko")
        # Another generator's image (genkernel) stays as it is.
        self.image(f"initramfs-{c}.img", "lib/modules/x/kernel/fs/ext4/ext4.ko")
        self.image(f"initramfs-{STOCK}.img", "usr/lib/dracut/x")
        done = self.box.run([self.script])
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(
            self.box.calls(), [f"dracut --force {self.root}/boot/initramfs-{a}.img {a}"]
        )

    def test_a_failed_rebuild_warns_and_goes_on(self):
        a, b, _ = OURS
        self.box.tool("update-initramfs", "exit 1\n", log=True)
        self.image(f"initrd.img-{a}", "x")
        self.image(f"initrd.img-{b}", "x")
        done = self.box.run([self.script])
        self.assertEqual(done.returncode, 0)
        self.assertEqual(
            self.box.calls(), [f"update-initramfs -u -k {a}", f"update-initramfs -u -k {b}"]
        )
        self.assertEqual(done.stderr.count("could not rebuild"), 2)

    def test_no_generator_no_change(self):
        self.image(f"initrd.img-{OURS[0]}", "x")
        done = self.box.run([self.script])
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))


class TestDrop(unittest.TestCase):
    """packaging/files/initramfs/drop.sh, the removal's script, under a scratch root: it rebuilds
    the images refresh.sh would have given the module, once hook and dracut module are gone."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)
        self.root = self.box.work / "root"
        for release in (*OURS, STOCK):
            (self.root / "lib/modules" / release).mkdir(parents=True)
        (self.root / "boot").mkdir()
        text = "#!/bin/sh\nset -e\n" + (FILES / "drop.sh").read_text()
        paths = ("/lib/modules/", "/boot/", "/usr/share/initramfs-tools/", "/usr/lib/dracut/")
        places = {path: f"{self.root}{path}" for path in paths}
        self.script = script_under(text, places, self.box.work / "drop")
        # A listing stand-in prints the image's own text; lsinitrd -m prints its dracut modules,
        # here the lines of the image that start with "module:".
        self.box.tool("lsinitramfs", 'cat "$1"\n')
        self.box.tool(
            "lsinitrd",
            'if [ "$1" = -m ]; then grep "^module:" "$2" | while read -r m; do echo "${m#module:}";'
            ' done; else cat "$1"; fi\n',
        )

    def tearDown(self):
        self.tmp.cleanup()

    def image(self, name, *paths):
        (self.root / "boot" / name).write_text("".join(f"{p}\n" for p in paths))

    def test_initramfs_tools_rebuilds_only_images_with_the_module(self):
        a, b, _ = OURS
        self.box.tool("update-initramfs", "exit 0\n", log=True)
        self.image(
            f"initrd.img-{a}", f"usr/lib/modules/{a}/kernel/drivers/gpu/drm/gma500/poulsback.ko"
        )
        self.image(f"initrd.img-{b}", "usr/lib/modules/x/kernel/fs/ext4/ext4.ko")
        # A stock kernel never carries it.
        self.image(f"initrd.img-{STOCK}", "x/poulsback.ko")
        done = self.box.run([self.script])
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(self.box.calls(), [f"update-initramfs -u -k {a}"])

    def test_dracut_rebuilds_images_with_its_module_not_only_the_ko(self):
        a, b, c = OURS
        self.box.tool("dracut", "exit 0\n", log=True)
        self.image(
            f"initramfs-{a}.img",
            "usr/lib/dracut/x",
            "module:drm",
            "module:poulsback",
            "p/poulsback.ko",
        )
        # Void's drm module copies every KMS driver: the .ko alone is not ours.
        self.image(f"initramfs-{b}.img", "usr/lib/dracut/x", "module:drm", "p/poulsback.ko")
        # Another generator's image stays as it is.
        self.image(f"initramfs-{c}.img", "lib/modules/x/poulsback.ko")
        done = self.box.run([self.script])
        self.assertEqual((done.returncode, done.stderr), (0, ""))
        self.assertEqual(
            self.box.calls(), [f"dracut --force {self.root}/boot/initramfs-{a}.img {a}"]
        )

    def test_nothing_while_the_hook_or_the_module_is_installed(self):
        """An upgrade (Debian's postrm upgrade, an xbps update, Portage's unmerge of the old
        version after the new one merged) keeps the files: the images stay."""
        self.box.tool("update-initramfs", "exit 0\n", log=True)
        self.image(f"initrd.img-{OURS[0]}", "x/poulsback.ko")
        for path in (
            "usr/share/initramfs-tools/hooks/poulsback",
            "usr/lib/dracut/modules.d/90poulsback/module-setup.sh",
        ):
            with self.subTest(path=path):
                kept = self.root / path
                kept.parent.mkdir(parents=True, exist_ok=True)
                kept.touch()
                done = self.box.run([self.script])
                self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
                self.assertEqual(self.box.calls(), [])
                kept.unlink()

    def test_a_failed_rebuild_warns_and_goes_on(self):
        a, b, _ = OURS
        self.box.tool("update-initramfs", "exit 1\n", log=True)
        self.image(f"initrd.img-{a}", "x/poulsback.ko")
        self.image(f"initrd.img-{b}", "x/poulsback.ko")
        done = self.box.run([self.script])
        self.assertEqual(done.returncode, 0)
        self.assertEqual(done.stderr.count("could not rebuild"), 2)


class TestFamilies(unittest.TestCase):
    """Where each family's packages put the files and run the refresh."""

    def test_the_kernel_builds_poulsback_in_place_of_gma500_gfx(self):
        """The hooks name the module the kernel builds, and no package blocks gma500_gfx: the
        Poulsback kernel never has it, and a stock kernel needs it."""
        patch = (ROOT / "kernel/linux/6.1/gma500.patch").read_text()
        self.assertIn("\n-obj-$(CONFIG_DRM_GMA500) += gma500_gfx.o\n", patch)
        self.assertIn("\n+obj-$(CONFIG_DRM_GMA500) += poulsback.o\n", patch)
        self.assertIn(
            "manual_add_modules poulsback\n", (FILES / "initramfs-tools-hook").read_text()
        )
        self.assertIn("instmods poulsback\n", (FILES / "dracut-module-setup.sh").read_text())

    def test_debian_and_void_kernels_depend_on_one_unversioned_package(self):
        debian = (ROOT / "packaging/targets/debian/package-kernel.sh").read_text()
        # One line: lintian refuses a folded Depends in a binary package (multiline-field).
        self.assertRegex(debian, r"\nDepends: kmod, linux-base [^\n]*, poulsback-initramfs\n")
        dracut = '"$early/usr/lib/dracut/modules.d/90poulsback/module-setup.sh"'
        lines = commands(debian)
        self.assertIn(
            'install -Dm755 "$files/initramfs/initramfs-tools-hook"'
            ' "$early/usr/share/initramfs-tools/hooks/poulsback"',
            lines,
        )
        self.assertIn(f'install -Dm755 "$files/initramfs/dracut-module-setup.sh" {dracut}', lines)
        self.assertIn('cat "$files/initramfs/refresh.sh"', lines)
        void = (ROOT / "packaging/targets/void/package-kernel.sh").read_text()
        void_lines = commands(void)
        kernel = 'xbps-create -A i686 -n "linux-poulsback-$version" '
        (create,) = (line for line in void_lines if line.startswith(kernel))
        self.assertIn(' -D "poulsback-initramfs>=0" ', create)
        self.assertIn(
            f'install -Dm755 "$recipe/../../files/initramfs/dracut-module-setup.sh" {dracut}',
            void_lines,
        )
        self.assertIn('cat "$recipe/../../files/initramfs/refresh.sh"', void_lines)
        # The removal: Debian's postrm on remove and purge only, Void's REMOVE after the files.
        self.assertIn('case "$1" in remove | purge) ;; *) exit 0 ;; esac', debian)
        self.assertIn('cat "$files/initramfs/drop.sh"', lines)
        self.assertIn('} > "$early/DEBIAN/postrm"', lines)
        self.assertIn('cat "$recipe/../../files/initramfs/drop.sh"', void_lines)
        self.assertIn('} > "$early/REMOVE"', void_lines)
        # Neither ships modules-load.d (the initramfs loads it) nor a gma500 blacklist.
        for text in (debian, void):
            self.assertNotIn("modules-load.d", text)
            self.assertNotIn("blacklist", text)

    def test_gentoo_ships_the_dracut_module_and_refreshes_in_postinst(self):
        stack = (ROOT / "packaging/targets/gentoo/package-stack.sh").read_text()
        self.assertIn(
            'install -Dm755 "$recipe/../../files/initramfs/dracut-module-setup.sh"'
            ' "$graphics/rootfs/usr/lib/dracut/modules.d/90poulsback/module-setup.sh"',
            commands(stack),
        )
        spec = json.loads((ROOT / "packaging/packages.json").read_text())
        render = _renderer()
        values = render.render_gentoo_vars(
            spec, kernel_release="6.1.193-p", kernel_version="6.1.193.1", release_id="x"
        )
        refresh = values["@INITRAMFS_REFRESH@"]
        self.assertIn('modinfo -k "$release" poulsback', refresh)
        self.assertNotIn("SPDX", refresh)
        ebuild = (ROOT / "packaging/targets/gentoo/poulsback-bin.ebuild.in").read_text()
        self.assertIn("pkg_postinst() {\n", ebuild)
        self.assertIn(
            "[[ -z ${ROOT} ]] || return 0\n\tlocal modules release image\n@INITRAMFS_REFRESH@\n}",
            ebuild,
        )
        drop = values["@INITRAMFS_DROP@"]
        self.assertIn("lsinitrd -m", drop)
        self.assertNotIn("SPDX", drop)
        self.assertIn(
            "pkg_postrm() {\n",
            ebuild,
        )
        self.assertIn(
            "[[ -z ${ROOT} ]] || return 0\n\tlocal modules release image\n@INITRAMFS_DROP@\n}",
            ebuild,
        )

    def test_alpine_loads_it_from_modules_load_d_in_the_unversioned_boot_package(self):
        template = (ROOT / "packaging/targets/alpine/APKBUILD.in").read_text()
        boot = template.split("_boot() {", 1)[1].split("\n}", 1)[0]
        self.assertIn(
            'install -Dm644 "$startdir/payload/modules-load.conf"'
            ' "$subpkgdir/usr/lib/modules-load.d/poulsback.conf"',
            commands(boot),
        )
        lines = [
            line
            for line in (FILES / "modules-load.conf").read_text().splitlines()
            if line and not line.startswith("#")
        ]
        self.assertEqual(lines, ["poulsback"])
        # The user's mkinitfs.conf is never edited.
        self.assertNotIn("mkinitfs.conf", "\n".join(commands(template)))


def _renderer():
    import importlib.util

    path = ROOT / "packaging/tools/render-packages.py"
    spec = importlib.util.spec_from_file_location("poulsback_render_packages_initramfs", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


if __name__ == "__main__":
    unittest.main()
