# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""poulsback-env (packaging/files/env), the resolver every session hook calls, on a staged
package root: a default set is on; `disable` masks it and `enable` undoes that; an administrator's
own set adds variables or replaces the package's set of that name; a variable the session already
has is never replaced; a missing /etc or share directory is no error; the profile, X session and
systemd generator hooks export the same; every family's VA package installs it."""

from pathlib import Path
import os
import subprocess
import sys
import tempfile
import unittest

from test_packages import commands


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/project"))
from script_root import ScriptRoot  # noqa: E402

ENV = ROOT / "packaging/files/env"


class Root(ScriptRoot):
    def __init__(self, work, family="debian"):
        super().__init__(work, ("sh", "env", "id", "ln", "mkdir", "readlink", "rm", "sed", "sort"))
        subprocess.run(["sh", str(ENV / "install.sh"), work, family], check=True)
        self.share = self.path("/usr/share/poulsback/env")
        self.etc = self.path("/etc/poulsback/env.d")

    def env(self, *args, env=None, check=True):
        return self.run("/usr/bin/poulsback-env", *args, env=env, check=check)

    def exported(self, env=None, hook='eval "$(/usr/bin/poulsback-env export)"'):
        """What a POSIX shell has after HOOK."""
        out = self.run("sh", "-c", f"{hook}; env", env=env, check=True)
        return dict(line.split("=", 1) for line in out.stdout.splitlines() if "=" in line)


class TestPoulsbackEnv(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.r = Root(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_default_set_is_on(self):
        self.assertEqual(self.r.exported().get("GST_VA_ALL_DRIVERS"), "1")
        self.assertRegex(
            self.r.env("list").stdout, r"gstreamer-va +on .*gstreamer-va\.env \(default\)"
        )
        self.assertEqual(
            self.r.env("environment").stdout,
            "GST_VA_ALL_DRIVERS=1\nGST_PLUGIN_FEATURE_RANK=vah264dec:MAX\n",
        )

    def test_missing_etc_is_no_error(self):
        self.assertFalse(self.r.etc.exists())
        self.assertEqual(self.r.env("export").returncode, 0)

    def test_disable_masks_and_enable_restores(self):
        out = self.r.env("disable", "gstreamer-va").stdout
        self.assertIn("off", out)
        self.assertEqual(os.readlink(self.r.etc / "gstreamer-va"), "/dev/null")
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported())
        self.assertEqual(self.r.env("environment").stdout, "")
        self.r.env("enable", "gstreamer-va")
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va"))
        # A default set needs no link of its own once unmasked.
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va.env"))
        self.assertEqual(self.r.exported().get("GST_VA_ALL_DRIVERS"), "1")

    def test_enable_a_set_that_is_off_by_default(self):
        (self.r.share / "default/gstreamer-va").unlink()
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported())
        self.r.env("enable", "gstreamer-va")
        self.assertEqual(
            os.readlink(self.r.etc / "gstreamer-va.env"),
            "/usr/share/poulsback/env/gstreamer-va.env",
        )
        self.assertEqual(self.r.exported().get("GST_VA_ALL_DRIVERS"), "1")
        self.r.env("disable", "gstreamer-va")
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va.env"))
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va"))
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported())

    def test_administrator_set_adds_and_replaces(self):
        self.r.etc.mkdir(parents=True)
        (self.r.etc / "mine.env").write_text("# mine\nFOO=it's here\n\nnot a pair\n1BAD=x\n")
        (self.r.etc / "gstreamer-va.env").write_text("GST_VA_ALL_DRIVERS=yes\n")
        env = self.r.exported()
        self.assertEqual(env.get("FOO"), "it's here")
        self.assertEqual(env.get("GST_VA_ALL_DRIVERS"), "yes")
        self.assertNotIn("1BAD", env)
        # Disabling masks the administrator's own set and keeps its file.
        self.r.env("disable", "gstreamer-va")
        self.assertTrue((self.r.etc / "gstreamer-va.env").is_file())
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported())

    def test_session_value_wins(self):
        self.assertEqual(
            self.r.exported({"GST_VA_ALL_DRIVERS": "0"}).get("GST_VA_ALL_DRIVERS"), "0"
        )
        self.assertEqual(
            self.r.env("environment", env={"GST_VA_ALL_DRIVERS": "x"}).stdout,
            "GST_PLUGIN_FEATURE_RANK=vah264dec:MAX\n",
        )

    def test_gstreamer_set_ranks_the_decoder_first(self):
        """GStreamer 1.22 (Debian 12) gives vah264dec no rank: players then decode in software."""
        self.assertEqual(
            self.r.exported().get("GST_PLUGIN_FEATURE_RANK"),
            "vah264dec:MAX",
        )
        own = {"GST_PLUGIN_FEATURE_RANK": "vah264dec:NONE"}
        self.assertEqual(self.r.exported(own)["GST_PLUGIN_FEATURE_RANK"], "vah264dec:NONE")

    def test_gtk3_set_is_off_until_enabled(self):
        self.assertRegex(self.r.env("list").stdout, r"gtk3-gles +off .*\(not enabled\)")
        self.assertNotIn("GDK_GL", self.r.exported())
        self.r.env("enable", "gtk3-gles")
        # Without "legacy" GTK 3 aborts a program that asks for OpenGL 3.
        self.assertEqual(self.r.exported().get("GDK_GL"), "gles:legacy")
        self.assertIn("GDK_GL=gles:legacy\n", self.r.env("environment").stdout)
        self.assertEqual(self.r.exported({"GDK_GL": "disable"})["GDK_GL"], "disable")
        self.r.env("disable", "gtk3-gles")
        self.assertNotIn("GDK_GL", self.r.exported())

    def test_root_own_choice_is_not_everyones(self):
        (self.r.share / "default/gstreamer-va").unlink()
        env = {"HOME": "/root"}
        self.r.env("enable", "--user", "gstreamer-va", env=env)
        self.r.env("enable", "gstreamer-va", env=env)
        self.assertEqual(
            os.readlink(self.r.etc / "gstreamer-va.env"),
            "/usr/share/poulsback/env/gstreamer-va.env",
        )
        self.r.env("disable", "gstreamer-va", env=env)
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va.env"))
        self.assertFalse(os.path.lexists(self.r.etc / "gstreamer-va"))
        self.assertEqual(self.r.exported(env).get("GST_VA_ALL_DRIVERS"), "1")

    def test_a_user_opts_out_for_themselves(self):
        user = {"HOME": "/user-home"}
        out = self.r.env("disable", "--user", "gstreamer-va", env=user).stdout
        self.assertIn("off", out)
        mask = self.r.path("/user-home/.config/poulsback/env.d/gstreamer-va")
        self.assertEqual(os.readlink(mask), "/dev/null")
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported(user))
        # Other users, and sessions without a home, keep the default.
        self.assertEqual(self.r.exported().get("GST_VA_ALL_DRIVERS"), "1")
        self.r.env("enable", "--user", "gstreamer-va", env=user)
        self.assertFalse(os.path.lexists(mask))
        self.assertEqual(self.r.exported(user).get("GST_VA_ALL_DRIVERS"), "1")
        # A user can turn on what the administrator turned off.
        self.r.env("disable", "gstreamer-va")
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported(user))
        self.r.env("enable", "--user", "gstreamer-va", env=user)
        self.assertEqual(self.r.exported(user).get("GST_VA_ALL_DRIVERS"), "1")
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported())
        self.assertEqual(self.r.env("enable", "--user", "x", check=False).returncode, 1)

    def test_only_root_changes_everyones_sets(self):
        self.r.tool("id", 'test "$*" = -u && echo 1000')
        for verb, name in (("enable", "gtk3-gles"), ("disable", "gstreamer-va")):
            done = self.r.env(verb, name, check=False)
            self.assertEqual(done.returncode, 1, verb)
            self.assertEqual(done.stderr, f"poulsback-env: {verb} needs root\n")
        self.assertFalse(self.r.etc.exists())
        home = {"HOME": "/user-home"}
        self.r.env("disable", "--user", "gstreamer-va", env=home)
        self.assertNotIn("GST_VA_ALL_DRIVERS", self.r.exported(home))

    def test_unknown_names_are_refused(self):
        self.assertEqual(self.r.env("enable", "nothing", check=False).returncode, 1)
        self.assertEqual(self.r.env("enable", "../x", check=False).returncode, 2)
        self.assertEqual(self.r.env("bogus", check=False).returncode, 2)

    def test_hooks_call_the_installed_tool(self):
        for hook in ("/etc/profile.d/poulsback-env.sh", "/etc/X11/Xsession.d/60poulsback-env"):
            exported = self.r.exported(hook=f". {hook}")
            self.assertEqual(exported.get("GST_VA_ALL_DRIVERS"), "1", hook)
        generator = "/usr/lib/systemd/user-environment-generators/20-poulsback-env"
        self.assertEqual(self.r.run(generator, check=True).stdout, self.r.env("environment").stdout)
        # Sourced files, not programs.
        self.assertFalse(os.access(self.r.root / "etc/profile.d/poulsback-env.sh", os.X_OK))

    def test_families(self):
        for family, xhook, generator in (
            ("gentoo", "etc/X11/xinit/xinitrc.d/60-poulsback-env.sh", True),
            ("void", "etc/X11/xinit/xinitrc.d/60-poulsback-env.sh", False),
            ("alpine", "etc/X11/xinit/xinitrc.d/60-poulsback-env.sh", False),
        ):
            with tempfile.TemporaryDirectory() as work:
                r = Root(work, family)
                self.assertTrue((r.root / xhook).is_file(), family)
                # xinit and the display managers source only executable xinitrc.d scripts.
                self.assertTrue(os.access(r.root / xhook, os.X_OK), family)
                self.assertFalse((r.root / "etc/X11/Xsession.d").exists(), family)
                self.assertEqual(
                    (
                        r.root / "usr/lib/systemd/user-environment-generators/20-poulsback-env"
                    ).exists(),
                    generator,
                    family,
                )
        self.assertNotEqual(
            subprocess.run(
                ["sh", str(ENV / "install.sh"), self.tmp.name + "/x", "arch"]
            ).returncode,
            0,
        )

    def test_every_family_installs_it(self):
        install = 'sh "$recipe/../../files/env/install.sh"'
        script_key = "env/install.sh"
        for script, key, line in (
            (
                "debian/package-stack.py",
                script_key,
                'ENV_INSTALL = Path(__file__).resolve().parents[2] / "files/env/install.sh"',
            ),
            (
                "debian/package-stack.py",
                "str(ENV_INSTALL)",
                'subprocess.run(["sh", str(ENV_INSTALL), str(root), "debian"], check=True)',
            ),
            ("void/package-stack.sh", script_key, f'{install} "$stage/va" void'),
            ("alpine/package-stack.sh", script_key, f'{install} "$output/payload/env" alpine'),
            ("alpine/APKBUILD.in", "payload/env", 'cp -a "$startdir/payload/env/." "$subpkgdir/"'),
            ("gentoo/package-stack.sh", script_key, f'{install} "$graphics/rootfs" gentoo'),
        ):
            with self.subTest(script=script, line=line):
                text = (ROOT / "packaging/targets" / script).read_text()
                # The one call: a second with other arguments would install it elsewhere too.
                calls = [command for command in commands(text) if key in command]
                self.assertEqual(calls, [line])

    def test_gstreamer_set_follows_the_va_driver_vendor_string(self):
        """GStreamer's va plugin refuses the driver by its vendor string; the set names the
        string it was measured with, so a vendor change revisits the set."""
        va = (ROOT / "src/va/va_driver.c").read_text()
        vendor = va.split("pb_va_vendor_str[] = ", 1)[1].split(";", 1)[0].strip('"')
        self.assertTrue(vendor.startswith("Poulsback"), vendor)
        text = (ENV / "gstreamer-va.env").read_text().replace("\n#   ", " ")
        self.assertIn(f'"Unsupported driver: {vendor}"', text)

    def test_set_file_says_what_why_when_and_how_off(self):
        for name in ("gstreamer-va", "gtk3-gles"):
            text = (ENV / f"{name}.env").read_text()
            for word in ("Why:", "On:", "Off", f"poulsback-env disable {name}"):
                self.assertIn(word, text, name)


if __name__ == "__main__":
    unittest.main()
