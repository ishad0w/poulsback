# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The notices of the boot packages (packaging/files/notice) and exclusive mode's udev rule
(packaging/files/exclusive) on stand-in tools and a stand-in sysfs: a sleep refusal the kernel
names is logged once per boot and held as a logind sleep inhibitor that says why (systemd, else
elogind); a desktop login hears once per boot that a GMA 500/600 runs without the Poulsback driver
or that sleep was refused, and nothing otherwise; every family installs the notices, and the
rules name the paths the packages ship."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import unittest

from test_packages import commands, script_under


ROOT = Path(__file__).resolve().parents[2]
NOTICE = ROOT / "packaging/files/notice"
BASE_TOOLS = ("sh", "cat", "tr", "readlink", "mkdir", "basename")


class Sandbox:
    def __init__(self, work):
        self.work = Path(work)
        self.bin = self.work / "bin"
        self.bin.mkdir()
        self.log = self.work / "calls"
        self.log.touch()
        for tool in BASE_TOOLS:
            (self.bin / tool).symlink_to(shutil.which(tool, path="/usr/bin:/bin"))
        self.sys = self.work / "sys"
        self.run_dir = self.work / "run"
        self.run_dir.mkdir()
        self.boot = self.work / "boot_id"
        self.boot.write_text("boot-1\n")
        self.home = self.work / "home"
        self.home.mkdir()
        for name in ("logger", "systemd-run", "notify-send", "elogind-inhibit", "setsid"):
            self.tool(name)
        (self.bin / "uname").write_text("#!/bin/sh\necho 6.1.0-54-686-pae\n")
        (self.bin / "uname").chmod(0o755)
        places = {
            "/run/poulsback-sleep": self.run_dir / "poulsback-sleep",
            "/run/systemd/system": self.run_dir / "systemd/system",
            "/sys/bus/pci/devices": self.sys,
            "/proc/sys/kernel/random/boot_id": self.boot,
        }
        self.script = script_under((NOTICE / "notice").read_text(), places, self.work / "notice")

    def tool(self, name):
        script = self.bin / name
        script.write_text(
            f'#!/bin/sh\nprintf "%s|" {name} "$@" >> {self.log}\necho >> {self.log}\n'
        )
        script.chmod(0o755)

    def device(self, name, vendor, device, driver=None):
        path = self.sys / name
        path.mkdir(parents=True)
        (path / "vendor").write_text(vendor + "\n")
        (path / "device").write_text(device + "\n")
        if driver:
            (path / "driver").symlink_to(f"../../../bus/pci/drivers/{driver}")

    def notice(self, *args, env=None):
        return subprocess.run(
            [str(self.script), *args],
            capture_output=True,
            text=True,
            env={"PATH": str(self.bin), "HOME": str(self.home), **(env or {})},
        )

    def calls(self, count=0):
        """The stand-ins' calls; with COUNT, wait for that many (elogind's runs detached)."""
        for _ in range(200):
            lines = self.log.read_text().splitlines()
            if len(lines) >= count:
                break
            time.sleep(0.01)
        return [line.rstrip("|").split("|") for line in lines]


class TestSleepNotice(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_systemd_inhibitor_names_the_reason_once_per_boot(self):
        (self.box.run_dir / "systemd/system").mkdir(parents=True)
        self.assertEqual(self.box.notice("sleep", "held").returncode, 0)
        self.assertEqual(self.box.notice("sleep", "video").returncode, 0)
        calls = self.box.calls()
        self.assertEqual([call[0] for call in calls], ["logger", "systemd-run"])
        self.assertIn("a reboot restores it", calls[0][-1])
        why = [arg for arg in calls[1] if arg.startswith("--why=")]
        self.assertEqual(why, ["--why=" + calls[0][-1]])
        self.assertIn("--what=sleep", calls[1])
        self.assertIn("--mode=block", calls[1])
        self.assertEqual((self.box.run_dir / "poulsback-sleep").read_text(), "held\n")

    def test_elogind_without_systemd(self):
        self.box.notice("sleep", "engine")
        calls = self.box.calls(2)
        self.assertEqual([call[0] for call in calls], ["logger", "setsid"])
        self.assertEqual(calls[1][1], "elogind-inhibit")
        self.assertIn("a reboot restores it", calls[0][-1])

    def test_a_refused_sleep_state_is_only_logged(self):
        """s2idle or another state, or a lit HDMI output on Oak Trail: the next request
        (deep suspend, HDMI off) works, so nothing is recorded or inhibited, and a
        later lasting refusal still is."""
        (self.box.run_dir / "systemd/system").mkdir(parents=True)
        for reason, text in (
            ("s2idle", "mem_sleep"),
            ("state", "deep sleep"),
            ("hdmi", "turn the HDMI output off first"),
        ):
            self.box.notice("sleep", reason)
            self.assertIn(text, self.box.calls()[-1][-1], reason)
        self.assertEqual({call[0] for call in self.box.calls()}, {"logger"})
        self.assertFalse((self.box.run_dir / "poulsback-sleep").exists())
        self.box.notice("sleep", "video")
        self.assertEqual(self.box.calls()[-1][0], "systemd-run")

    def test_unknown_reason_does_nothing(self):
        for reason in ("", "busy", "held;reboot"):
            self.assertEqual(self.box.notice("sleep", reason).returncode, 0)
        self.assertEqual(self.box.calls(), [])
        self.assertFalse((self.box.run_dir / "poulsback-sleep").exists())

    def test_every_kernel_reason_has_a_text(self):
        source = (ROOT / "kernel/integration/poulsback_sleep.c").read_text()
        reasons = set(re.findall(r'poulsback_sleep_refuse\(\s*dev, [^,]+, "([a-z0-9]+)"', source))
        reasons |= set(re.search(r'PM_SUSPEND_TO_IDLE \?\s*"(\w+)" : "(\w+)"', source).groups())
        lasting = {"board", "held", "display", "engine", "video"}
        self.assertEqual(reasons, lasting | {"s2idle", "state", "hdmi"})
        for reason in reasons:
            box = Sandbox(tempfile.mkdtemp(dir=self.tmp.name))
            box.notice("sleep", reason)
            expected = ["logger", "setsid"] if reason in lasting else ["logger"]
            self.assertEqual([call[0] for call in box.calls(len(expected))], expected, reason)


class TestSessionNotice(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def notified(self):
        return [call[-1] for call in self.box.calls() if call[0] == "notify-send"]

    def test_poulsback_bound_says_nothing(self):
        self.box.device("0000:00:02.0", "0x8086", "0x8108", "poulsback")
        self.box.device("0000:00:1d.0", "0x8086", "0x8114", "uhci_hcd")
        self.assertEqual(self.box.notice("session").returncode, 0)
        self.assertEqual(self.box.calls(), [])

    def test_stock_kernel_once_per_boot(self):
        self.box.device("0000:00:02.0", "0x8086", "0x4102", "gma500_gfx")
        self.box.notice("session")
        self.box.notice("session")
        (message,) = self.notified()
        self.assertIn("not running on this kernel (6.1.0-54-686-pae)", message)
        self.assertIn("GRUB", message)
        self.box.boot.write_text("boot-2\n")
        self.box.notice("session")
        self.assertEqual(len(self.notified()), 2)

    def test_no_driver_and_no_gma(self):
        self.box.device("0000:00:02.0", "0x8086", "0x8109")
        self.box.notice("session")
        self.assertEqual(len(self.notified()), 1)
        tunnel_creek = Sandbox(tempfile.mkdtemp(dir=self.tmp.name))
        tunnel_creek.device("0000:00:02.0", "0x8086", "0x4108")
        tunnel_creek.notice("session")
        self.assertEqual(len([c for c in tunnel_creek.calls() if c[0] == "notify-send"]), 1)
        other = Sandbox(tempfile.mkdtemp(dir=self.tmp.name))
        other.device("0000:00:02.0", "0x8086", "0x4109")  # no GMA 500/600 ID
        other.notice("session")
        self.assertEqual(other.calls(), [])

    def test_stamp_in_the_runtime_directory(self):
        self.box.device("0000:00:02.0", "0x8086", "0x4102", "gma500_gfx")
        runtime = self.box.work / "user-run"
        runtime.mkdir()
        self.box.notice("session", env={"XDG_RUNTIME_DIR": str(runtime)})
        self.assertEqual((runtime / "poulsback-notice").read_text(), "boot-1\n")
        self.assertFalse((self.box.home / ".cache").exists())

    def test_sleep_refusal_at_login(self):
        self.box.device("0000:00:02.0", "0x8086", "0x8108", "poulsback")
        (self.box.run_dir / "poulsback-sleep").write_text("engine\n")
        self.box.notice("session")
        (message,) = self.notified()
        self.assertTrue(message.startswith("System sleep unavailable"), message)
        self.assertNotIn("not running", message)


class TestRulesAndPackages(unittest.TestCase):
    def test_sleep_rule_runs_the_installed_notice(self):
        rule = (NOTICE / "70-poulsback-sleep.rules").read_text()
        install = (NOTICE / "install.sh").read_text()
        (program,) = re.findall(r'RUN\+="(\S+) sleep \$env\{POULSBACK_SLEEP\}"', rule)
        self.assertIn(f'"$1{program}"', install)
        self.assertIn('ENV{POULSBACK_SLEEP}=="?*"', rule)
        desktop = (NOTICE / "poulsback-notice.desktop").read_text()
        self.assertIn(f"Exec={program} session\n", desktop)

    def test_every_family_installs_the_notices(self):
        install = 'sh "$recipe/../../files/notice/install.sh"'
        script_key = "notice/install.sh"
        for script, key, line in (
            ("debian/package-kernel.sh", script_key, 'sh "$files/notice/install.sh" "$early"'),
            ("void/package-kernel.sh", script_key, f'{install} "$early"'),
            ("alpine/package-stack.sh", script_key, f'{install} "$output/payload/notice"'),
            (
                "alpine/APKBUILD.in",
                "payload/notice",
                'cp -a "$startdir/payload/notice/." "$subpkgdir/"',
            ),
            ("gentoo/package-stack.sh", script_key, f'{install} "$graphics/rootfs"'),
        ):
            with self.subTest(script=script):
                text = (ROOT / "packaging/targets" / script).read_text()
                # The one call: a second with other arguments would install it elsewhere too.
                calls = [command for command in commands(text) if key in command]
                self.assertEqual(calls, [line])

    def test_exclusive_rule_links_the_diverted_vendor(self):
        rule = (ROOT / "packaging/files/exclusive/70-poulsback-exclusive.rules").read_text()
        stack = (ROOT / "packaging/targets/debian/package-stack.py").read_text()
        (fallback,) = re.findall(r'EXCLUSIVE_FALLBACK = "([^"]+)"', stack)
        vendor = "/usr/share/glvnd/egl_vendor.d/50_mesa.json"
        self.assertIn(vendor, (ROOT / "packaging/packages.json").read_text())
        # divert_scripts' name: PATH.poulsback-exclusive.
        self.assertIn(f"/bin/ln -sfn {vendor}.poulsback-exclusive {fallback}", rule)
        self.assertIn(f"/bin/rm -f {fallback}", rule)
        self.assertIn(
            'ACTION=="add", SUBSYSTEM=="pci", ATTR{class}=="0x03*", DRIVER!="poulsback"', rule
        )
        self.assertIn('ACTION=="bind", SUBSYSTEM=="pci", DRIVER=="poulsback"', rule)


if __name__ == "__main__":
    unittest.main()
