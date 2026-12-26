# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The CPU power settings' boot script (packaging/files/cpu-power-control) on a stand-in sysfs and state
directory: without the user's configuration it does nothing; after a clean shutdown it writes
each setting to its control and marks the boot running before the first write; after an unclean
end (the mark still there) it keeps the BIOS values and says why until a clean shutdown clears
the mark; a voltage waits for the CPU's P-states; an unknown or refused setting is reported and the service still stays up; the settings
it accepts are the writable controls the kernel makes; the unit is opt-in and every family
installs both files; the module parameter is off by default, and with it off the script says so
at once instead of waiting for the controls."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_packages import commands, script_under


ROOT = Path(__file__).resolve().parents[2]
CPU_POWER = ROOT / "packaging/files/cpu-power-control"
KERNEL = ROOT / "kernel/cpu/poulsback_cpu_power_control.c"
TOOLS = ("sh", "mkdir", "rm", "cat")
CONTROLS = ("external_prochot", "voltage_max_mV", "pstate_mV")


class Sandbox:
    def __init__(self, work):
        self.work = Path(work)
        self.bin = self.work / "bin"
        self.bin.mkdir()
        for tool in TOOLS:
            (self.bin / tool).symlink_to(shutil.which(tool, path="/usr/bin:/bin"))
        self.log = self.work / "log"
        self.log.touch()
        self.writes = self.work / "writes"
        self.writes.touch()
        self.tool("logger", f'printf "%s\\n" "$*" >> {self.log}')
        self.tool("sync", f'echo sync >> {self.writes}')
        self.tool("sleep", "exit 0")
        self.conf = self.work / "etc/cpu-power-control.conf"
        self.conf.parent.mkdir()
        self.controls = self.work / "sys/poulsback_cpu_power_control"
        self.mark = self.work / "var/lib/poulsback/cpu-power-control-running"
        self.param = self.work / "sys/module/poulsback/parameters/cpu_power_control"
        text = (CPU_POWER / "cpu-power-control").read_text()
        places = {
            "/etc/poulsback/cpu-power-control.conf": self.conf,
            "/sys/devices/system/cpu/poulsback_cpu_power_control": self.controls,
            "/var/lib/poulsback/cpu-power-control-running": self.mark,
            "/sys/module/poulsback/parameters/cpu_power_control": self.param,
        }
        self.script = script_under(text, places, self.work / "cpu_power_control")

    def tool(self, name, body):
        path = self.bin / name
        path.write_text(f"#!/bin/sh\n{body}\n")
        path.chmod(0o755)

    def driver(self):
        """The controls as the driver makes them; each write is logged in order."""
        self.controls.mkdir(parents=True)
        for name in CONTROLS:
            (self.controls / name).touch()
        (self.controls / "pstates").write_text("1600000 1100.0 1100.0\n800000 850.0 850.0\n")

    def run(self, *args):
        return subprocess.run(
            [str(self.script), *args], capture_output=True, text=True, env={"PATH": str(self.bin)}
        )

    def value(self, name):
        return (self.controls / name).read_text()


class TestCpuPowerGuard(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.box = Sandbox(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_no_configuration_does_nothing(self):
        self.box.driver()
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertFalse(self.box.mark.exists())
        self.assertEqual([self.box.value(name) for name in CONTROLS], ["", "", ""])
        self.assertEqual(self.box.log.read_text(), "")

    def test_clean_boot_marks_then_applies(self):
        self.box.driver()
        self.box.conf.write_text(
            "# lower the top state\nexternal_prochot 0\n\nvoltage_max_mV 950\npstate_mV 800000 850\n"
        )
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertTrue(self.box.mark.exists())
        self.assertIn("sync", self.box.writes.read_text())
        self.assertEqual(self.box.value("external_prochot"), "0\n")
        self.assertEqual(self.box.value("voltage_max_mV"), "950\n")
        self.assertEqual(self.box.value("pstate_mV"), "800000 850\n")
        self.assertIn("applied", self.box.log.read_text())

    def test_unclean_end_keeps_bios_values_until_a_clean_shutdown(self):
        self.box.driver()
        self.box.conf.write_text("voltage_max_mV 950\n")
        self.box.run("boot")
        (self.box.controls / "voltage_max_mV").write_text("")
        # A hang: no shutdown, the next boot finds the mark.
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertEqual(self.box.value("voltage_max_mV"), "")
        self.assertIn("not clean", self.box.log.read_text())
        self.assertTrue(self.box.mark.exists())
        # That boot ends cleanly: the one after applies again.
        self.assertEqual(self.box.run("shutdown").returncode, 0)
        self.assertFalse(self.box.mark.exists())
        self.box.run("boot")
        self.assertEqual(self.box.value("voltage_max_mV"), "950\n")

    def test_shutdown_puts_back_the_bios_values_before_the_mark_goes(self):
        self.box.driver()
        self.box.conf.write_text("external_prochot 0\nvoltage_max_mV 950\n")
        self.box.run("boot")
        self.assertEqual(self.box.run("shutdown").returncode, 0)
        self.assertEqual(self.box.value("pstate_mV"), "reset\n")
        self.assertEqual(self.box.value("external_prochot"), "1\n")
        self.assertFalse(self.box.mark.exists())

    def test_shutdown_without_the_prochot_switch(self):
        self.box.driver()
        (self.box.controls / "external_prochot").unlink()  # a board whose BIOS cleared bit 17
        self.assertEqual(self.box.run("shutdown").returncode, 0)
        self.assertEqual(self.box.value("pstate_mV"), "reset\n")
        self.assertFalse((self.box.controls / "external_prochot").exists())

    def test_shutdown_without_voltage_controls_writes_no_reset(self):
        self.box.driver()
        (self.box.controls / "pstates").write_text("")  # no table accepted: writes give ENODEV
        self.assertEqual(self.box.run("shutdown").returncode, 0)
        self.assertEqual(self.box.value("pstate_mV"), "")
        self.assertEqual(self.box.value("external_prochot"), "1\n")
        self.assertEqual(self.box.log.read_text(), "")

    def test_a_stop_during_boot_ends_the_writes(self):
        # The stop ran while boot waited: the mark is gone before the first write.
        self.box.driver()
        self.box.conf.write_text("voltage_max_mV 950\n")
        self.box.tool("sync", f"rm -f {self.box.mark}")
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertEqual(self.box.value("voltage_max_mV"), "")
        self.assertIn("nothing more applied", self.box.log.read_text())

    def test_last_line_without_a_newline_applies(self):
        self.box.driver()
        self.box.conf.write_text("external_prochot 0\nvoltage_max_mV 950")
        self.assertEqual(self.box.run("apply").returncode, 0)
        self.assertEqual(self.box.value("voltage_max_mV"), "950\n")
        self.assertIn("applied", self.box.log.read_text())

    def test_a_refused_write_is_reported(self):
        # The control opens but the write fails, as a value the kernel answers with EINVAL.
        self.box.driver()
        (self.box.controls / "voltage_max_mV").unlink()
        (self.box.controls / "voltage_max_mV").symlink_to("/dev/full")
        self.box.conf.write_text("voltage_max_mV 840\n")
        self.assertEqual(self.box.run("apply").returncode, 1)
        log = self.box.log.read_text()
        self.assertIn("voltage_max_mV 840 refused", log)
        self.assertNotIn("applied", log)

    def test_apply_ignores_the_mark(self):
        self.box.driver()
        self.box.conf.write_text("external_prochot 0\n")
        self.box.mark.parent.mkdir(parents=True)
        self.box.mark.touch()
        self.assertEqual(self.box.run("apply").returncode, 0)
        self.assertEqual(self.box.value("external_prochot"), "0\n")

    def test_unknown_and_refused_settings_are_reported(self):
        self.box.driver()
        (self.box.controls / "pstate_mV").unlink()
        (self.box.controls / "pstate_mV").mkdir()  # a write the kernel refuses
        self.box.conf.write_text("fan_speed 3\npstate_mV 1600000 900\nvoltage_max_mV 950\n")
        self.assertEqual(self.box.run("boot").returncode, 0)
        log = self.box.log.read_text()
        self.assertIn("unknown setting 'fan_speed'", log)
        self.assertIn("pstate_mV 1600000 900 refused", log)
        self.assertNotIn("applied", log)
        self.assertEqual(self.box.value("voltage_max_mV"), "950\n")
        self.assertEqual(self.box.run("apply").returncode, 1)

    def test_no_driver_applies_nothing_and_stays_up(self):
        self.box.conf.write_text("voltage_max_mV 950\n")
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertIn("nothing applied", self.box.log.read_text())
        self.assertTrue(self.box.mark.exists())

    def test_parameter_off_says_so_at_once(self):
        # The module is loaded with cpu_power_control off: the directory never comes.
        self.box.param.parent.mkdir(parents=True)
        self.box.param.write_text("N\n")
        self.box.tool("sleep", f"echo sleep >> {self.box.writes}")
        self.box.conf.write_text("voltage_max_mV 950\n")
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertNotIn("sleep", self.box.writes.read_text())
        self.assertIn(
            "off (the default): set poulsback.cpu_power_control=1", self.box.log.read_text()
        )
        self.assertEqual(self.box.run("apply").returncode, 1)

    def test_parameter_on_waits_for_the_controls(self):
        self.box.param.parent.mkdir(parents=True)
        self.box.param.write_text("Y\n")
        self.box.conf.write_text("voltage_max_mV 950\n")
        self.assertEqual(self.box.run("apply").returncode, 1)
        log = self.box.log.read_text()
        self.assertIn("after 60 s", log)
        self.assertNotIn("the default", log)

    def late_pstates(self, seconds):
        """The controls are there; pstates fills after so many sleeps (acpi-cpufreq comes late)."""
        self.box.driver()
        pstates, count = self.box.controls / "pstates", self.box.work / "slept"
        pstates.write_text("")
        self.box.tool(
            "sleep",
            f'echo x >> {count}\nn=0\nwhile read -r _; do n=$((n + 1)); done < {count}\n'
            f'[ "$n" -lt {seconds} ] || echo "800000 850.0 850.0" > {pstates}\n'
            f'test -s {self.box.controls / "voltage_max_mV"} && echo early >> {self.box.writes}',
        )
        return lambda: len(count.read_text().split()) if count.exists() else 0

    def test_a_voltage_setting_waits_for_the_pstates(self):
        slept = self.late_pstates(3)
        self.box.conf.write_text("external_prochot 0\nvoltage_max_mV 950")
        self.assertEqual(self.box.run("boot").returncode, 0)
        self.assertEqual(slept(), 3)
        self.assertNotIn("early", self.box.writes.read_text())
        self.assertEqual(self.box.value("voltage_max_mV"), "950\n")
        self.assertIn("applied", self.box.log.read_text())

    def test_settings_without_a_voltage_do_not_wait_for_the_pstates(self):
        slept = self.late_pstates(3)
        self.box.conf.write_text("# voltage_max_mV 950\nexternal_prochot 0\n")
        self.assertEqual(self.box.run("apply").returncode, 0)
        self.assertEqual(slept(), 0)
        self.assertEqual(self.box.value("external_prochot"), "0\n")

    def test_a_board_without_pstates_still_gets_the_other_settings(self):
        slept = self.late_pstates(1000)
        self.box.conf.write_text("pstate_mV 800000 850\nexternal_prochot 0\n")
        self.box.run("apply")
        self.assertEqual(slept(), 60)
        self.assertEqual(self.box.value("external_prochot"), "0\n")
        self.assertIn("no P-states after 60 s", self.box.log.read_text())

    def test_kernel_default_is_off(self):
        kernel = KERNEL.read_text()
        default = re.search(r"^static bool cpu_power_control_enabled( = (\w+))?;$", kernel, re.M)
        self.assertIsNotNone(default)
        self.assertIn(default.group(2), (None, "false"))
        self.assertIn(
            "module_param_named(cpu_power_control, cpu_power_control_enabled, bool, 0444)", kernel
        )
        desc = re.search(r"MODULE_PARM_DESC\(\s*cpu_power_control,\s*\"([^\"]*)\"\)", kernel)
        self.assertTrue(desc.group(1).endswith("(default off)"))

    def test_settings_are_the_kernels_writable_controls(self):
        kernel = KERNEL.read_text()
        writable = set(re.findall(r"__ATTR_(?:RW|WO)\((\w+)\)", kernel))
        self.assertEqual(writable, set(CONTROLS))
        self.assertIn('kobject_create_and_add("poulsback_cpu_power_control"', kernel)
        script = (CPU_POWER / "cpu-power-control").read_text()
        accepted = re.search(r"^\s*([\w |]+)\) ;;$", script, re.M).group(1)
        self.assertEqual({name.strip() for name in accepted.split("|")}, set(CONTROLS))

    def test_unit_is_opt_in_and_every_family_installs_it(self):
        unit = (CPU_POWER / "poulsback-cpu-power-control.service").read_text()
        self.assertIn("ConditionPathExists=/etc/poulsback/cpu-power-control.conf", unit)
        self.assertIn("ExecStart=/usr/libexec/poulsback/cpu-power-control boot", unit)
        self.assertIn("ExecStop=/usr/libexec/poulsback/cpu-power-control shutdown", unit)
        self.assertIn("RemainAfterExit=yes", unit)
        self.assertIn("poulsback.cpu_power_control=1", unit)
        install = 'sh "$recipe/../../files/cpu-power-control/install.sh"'
        # Alpine's shares the notices' tree (test_notice.py checks that the package takes it).
        for script, line in (
            ("debian/package-kernel.sh", 'sh "$files/cpu-power-control/install.sh" "$early"'),
            ("void/package-kernel.sh", f'{install} "$early"'),
            ("gentoo/package-stack.sh", f'{install} "$graphics/rootfs"'),
            ("alpine/package-stack.sh", f'{install} "$output/payload/notice"'),
        ):
            with self.subTest(script=script):
                text = (ROOT / "packaging/targets" / script).read_text()
                # The one call: a second with other arguments would install it elsewhere too.
                calls = [
                    command
                    for command in commands(text)
                    if "cpu-power-control/install.sh" in command
                ]
                self.assertEqual(calls, [line])
        with tempfile.TemporaryDirectory() as root:
            subprocess.run(["sh", str(CPU_POWER / "install.sh"), root], check=True)
            installed = sorted(
                str(path.relative_to(root)) for path in Path(root).rglob("*") if path.is_file()
            )
            self.assertEqual(
                installed,
                [
                    "usr/lib/systemd/system/poulsback-cpu-power-control.service",
                    "usr/libexec/poulsback/cpu-power-control",
                ],
            )
            self.assertFalse((Path(root) / "etc").exists())


if __name__ == "__main__":
    unittest.main()
