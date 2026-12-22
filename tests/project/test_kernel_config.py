# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The kernel configuration: the fragment check and the checked-in base, fragment and result."""

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SERIES = ROOT / "kernel/linux/6.1.193"


def load_kernel_config():
    path = ROOT / "tools/kernel_config.py"
    spec = importlib.util.spec_from_file_location("poulsback_kernel_config", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class FragmentCheck(unittest.TestCase):
    def setUp(self):
        self.kc = load_kernel_config()
        self.hardening = "".join(f"CONFIG_{name}=y\n" for name in self.kc.KEPT_HARDENING)

    def errors(self, fragment, config):
        return self.kc.fragment_errors(fragment + self.hardening, config + self.hardening)

    def test_values_that_took_pass(self):
        fragment = '# a comment\n# CONFIG_A is not set\nCONFIG_B=m\nCONFIG_S="x"\n'
        config = 'CONFIG_B=m\n# CONFIG_A is not set\nCONFIG_C=y\nCONFIG_S="x"\n'
        self.assertEqual(self.errors(fragment, config), [])

    def test_a_value_that_did_not_take_is_reported(self):
        for fragment, config, error in (
            (
                "# CONFIG_A is not set\n",
                "CONFIG_A=m\n",
                "# CONFIG_A is not set requested, CONFIG_A=m",
            ),
            ("CONFIG_A=m\n", "CONFIG_A=y\n", "CONFIG_A=m requested, CONFIG_A=y"),
            (
                "CONFIG_A=m\n",
                "# CONFIG_A is not set\n",
                "CONFIG_A=m requested, # CONFIG_A is not set",
            ),
            ('CONFIG_S="x"\n', 'CONFIG_S="y"\n', 'CONFIG_S="x" requested, CONFIG_S="y"'),
            # A symbol whose dependency is off leaves the result: merge_config.sh warns too.
            ("# CONFIG_A is not set\n", "", "# CONFIG_A is not set requested, absent"),
        ):
            with self.subTest(fragment=fragment, config=config):
                self.assertEqual(self.errors(fragment, config), [error + " in the result"])

    def test_only_merge_config_setting_lines_count(self):
        fragment = "# CONFIG_A is off\n#CONFIG_B is not set\n # CONFIG_C=y\n"
        self.assertEqual(self.errors(fragment, ""), [])

    def test_a_symbol_set_twice_is_refused(self):
        with self.assertRaisesRegex(ValueError, "CONFIG_A is set twice"):
            self.errors("CONFIG_A=y\n# CONFIG_A is not set\n", "CONFIG_A=y\n")

    def test_each_kept_hardening_option_must_be_set_in_the_fragment(self):
        for name in self.kc.KEPT_HARDENING:
            line = f"CONFIG_{name}=y\n"
            for replacement in ("", f"# CONFIG_{name} is not set\n"):
                with self.subTest(name=name, replacement=replacement):
                    text = self.hardening.replace(line, replacement)
                    self.assertEqual(
                        self.kc.fragment_errors(text, text),
                        [f"CONFIG_{name}: kept hardening, not set in the fragment"],
                    )


class Resolve(unittest.TestCase):
    """resolve() in a stub Linux tree: merge_config.sh -m concatenates, scripts/config sets the
    local version and olddefconfig drops the symbols named CONFIG_GONE_*, as Kconfig drops a
    symbol whose dependency is off."""

    RELEASE = "6.1.193-poulsback"
    BASE = 'CONFIG_LOCALVERSION=""\nCONFIG_A=y\n'

    def setUp(self):
        self.kc = load_kernel_config()
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.linux = Path(scratch.name) / "linux"
        self.series = Path(scratch.name) / "series"
        (self.linux / "scripts/kconfig").mkdir(parents=True)
        self.series.mkdir()
        (self.linux / "scripts/kconfig/merge_config.sh").write_text(
            'test "$1" = -m\ncat "$2" "$3" > .config\n'
        )
        (self.linux / "scripts/config").write_text(
            '#!/bin/sh\ntest "$*" = "--set-str LOCALVERSION -poulsback --disable LOCALVERSION_AUTO"\n'
            "sed -i 's/^CONFIG_LOCALVERSION=.*/CONFIG_LOCALVERSION=\"-poulsback\"/' .config\n"
        )
        (self.linux / "scripts/config").chmod(0o755)
        (self.linux / "Makefile").write_text(
            "olddefconfig:\n\t@sed -i /CONFIG_GONE_/d .config\n"
            "kernelversion:\n\t@echo 6.1.193\n"
            f"kernelrelease:\n\t@echo {self.RELEASE}\n"
        )
        (self.series / "sources.lock.json").write_text(
            json.dumps({"config": "r", "config_base": "b", "config_fragment": "f"})
        )
        self.hardening = "".join(f"CONFIG_{name}=y\n" for name in self.kc.KEPT_HARDENING)

    def resolve(self, base, fragment, resolved, **kwargs):
        (self.series / "b").write_text(base)
        (self.series / "f").write_text(fragment + self.hardening)
        (self.series / "r").write_text(resolved + self.hardening)
        env, log = {"PATH": os.environ["PATH"]}, self.linux / "log"
        self.kc.resolve(self.linux, self.series, self.RELEASE, env, log, **kwargs)
        return (self.linux / ".config").read_text()

    def test_the_expected_result_gets_the_local_version(self):
        config = self.resolve(
            self.BASE, "# CONFIG_B is not set\n", self.BASE + "# CONFIG_B is not set\n"
        )
        self.assertEqual(
            config,
            'CONFIG_LOCALVERSION="-poulsback"\nCONFIG_A=y\n# CONFIG_B is not set\n'
            + self.hardening,
        )

    def test_a_requested_value_that_does_not_take_stops(self):
        with self.assertRaisesRegex(ValueError, "CONFIG_GONE_X=y requested, absent"):
            self.resolve(self.BASE, "CONFIG_GONE_X=y\n", self.BASE)

    def test_the_module_gate_checks_the_fragment_only(self):
        """Its tree lacks the integration patch's Kconfig, so the results differ there."""
        self.resolve(self.BASE, "CONFIG_A=m\n", self.BASE, compare=False)
        with self.assertRaisesRegex(ValueError, "CONFIG_GONE_X=y requested, absent"):
            self.resolve(self.BASE, "CONFIG_GONE_X=y\n", self.BASE, compare=False)

    def test_a_different_result_stops_and_is_kept_without_the_local_version(self):
        with self.assertRaisesRegex(ValueError, "resolves to .config.resolved"):
            self.resolve(self.BASE, "CONFIG_A=m\n", self.BASE)
        self.assertEqual(
            (self.linux / ".config.resolved").read_text(),
            'CONFIG_LOCALVERSION=""\nCONFIG_A=y\nCONFIG_A=m\n' + self.hardening,
        )


class CheckedInConfiguration(unittest.TestCase):
    def setUp(self):
        self.kc = load_kernel_config()
        self.lock = json.loads((SERIES / "sources.lock.json").read_text())

    def read(self, key):
        return (SERIES / self.lock[key]).read_text()

    def test_the_resolved_configuration_has_every_fragment_value(self):
        """The build resolves base and fragment and requires `config`; here, without a Linux tree,
        `config` must already hold every fragment value and the kept hardening."""
        errors = self.kc.fragment_errors(self.read("config_fragment"), self.read("config"))
        self.assertEqual(errors, [])

    def test_the_kernel_reads_every_distribution_firmware_format(self):
        """Debian ships plain firmware files, Alpine and Void .zst, Gentoo plain, .xz or .zst by
        USE flag."""
        for format_name in ("XZ", "ZSTD"):
            self.assertIn(f"\nCONFIG_FW_LOADER_COMPRESS_{format_name}=y\n", self.read("config"))

    def test_hibernation_is_offered_only_with_every_driver_callback(self):
        """A kernel that offers hibernation lets logind's critical-battery action choose it, so
        the display driver must have each of its transitions."""
        patch = (SERIES / "gma500.patch").read_text()
        for callback, body in (
            ("freeze", "gma_system_freeze"),
            ("thaw", "gma_system_resume"),
            ("poweroff", "gma_system_poweroff"),
            ("restore", "gma_system_restore"),
        ):
            self.assertIn(f"+\t.{callback} = {body},\n", patch)
        self.assertIn("\nCONFIG_HIBERNATION=y\n", self.read("config"))

    def test_fragment_comments_name_no_symbol(self):
        """merge_config.sh greps the fragment for each symbol; a comment naming one would join
        that symbol's value in its messages."""
        for number, line in enumerate(self.read("config_fragment").splitlines(), 1):
            if line and not self.kc.SETTING.fullmatch(line):
                with self.subTest(line=number):
                    self.assertTrue(line == "#" or line.startswith("# "), line)
                    self.assertNotIn("CONFIG_", line)

    def test_the_base_is_the_named_debian_file(self):
        """The fragment's header names the base's SHA-256: the unchanged Debian file."""
        named = re.findall(r"^# ([0-9a-f]{64})\.?$", self.read("config_fragment"), re.M)
        base = (SERIES / self.lock["config_base"]).read_bytes()
        self.assertEqual(named, [hashlib.sha256(base).hexdigest()])


if __name__ == "__main__":
    unittest.main()
