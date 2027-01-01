# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""The kernel configuration: the fragment check and the checked-in base, fragments and result."""

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SERIES = sorted(path.parent for path in (ROOT / "kernel/linux").glob("*/sources.lock.json"))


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

    def test_each_kept_hardening_option_must_be_set_in_a_fragment(self):
        for name in self.kc.KEPT_HARDENING:
            line = f"CONFIG_{name}=y\n"
            for replacement in ("", f"# CONFIG_{name} is not set\n"):
                with self.subTest(name=name, replacement=replacement):
                    text = self.hardening.replace(line, replacement)
                    self.assertEqual(
                        self.kc.fragment_errors(text, text),
                        [f"CONFIG_{name}: kept hardening, not set in a fragment"],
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
            'test "$1" = -m\ncat "$2" "$3" "$4" > .config\n'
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
            json.dumps(
                {
                    "config": "r",
                    "config_base": "b",
                    "config_common": "c",
                    "config_fragment": "f",
                    "x86_64": {"config_base": "b64", "config_fragment": "f64"},
                }
            )
        )
        self.hardening = "".join(f"CONFIG_{name}=y\n" for name in self.kc.KEPT_HARDENING)

    def resolve(self, fragment, expected, **kwargs):
        """The hardening is in the common fragment. FRAGMENT: the series' own; EXPECTED: what the
        checked-in result has of it."""
        (self.series / "b").write_text(self.BASE)
        (self.series / "c").write_text(self.hardening)
        (self.series / "f").write_text(fragment)
        (self.series / "r").write_text(self.BASE + self.hardening + expected)
        env, log = {"PATH": os.environ["PATH"]}, self.linux / "log"
        self.kc.resolve(self.linux, self.series, self.RELEASE, env, log, **kwargs)
        return (self.linux / ".config").read_text()

    def test_the_expected_result_gets_the_local_version(self):
        config = self.resolve("# CONFIG_B is not set\n", "# CONFIG_B is not set\n")
        self.assertEqual(
            config,
            'CONFIG_LOCALVERSION="-poulsback"\nCONFIG_A=y\n'
            + self.hardening
            + "# CONFIG_B is not set\n",
        )

    def test_a_requested_value_that_does_not_take_stops(self):
        with self.assertRaisesRegex(ValueError, "CONFIG_GONE_X=y requested, absent"):
            self.resolve("CONFIG_GONE_X=y\n", "")

    def test_a_symbol_that_both_fragments_set_stops(self):
        with self.assertRaisesRegex(ValueError, "CONFIG_SECCOMP_FILTER is set twice"):
            self.resolve("CONFIG_SECCOMP_FILTER=y\n", "")

    def test_the_module_gate_checks_the_fragments_only(self):
        """Its tree has Linux's own gma500 Kconfig, so the results differ there."""
        self.resolve("CONFIG_A=m\n", "", compare=False)
        with self.assertRaisesRegex(ValueError, "CONFIG_GONE_X=y requested, absent"):
            self.resolve("CONFIG_GONE_X=y\n", "", compare=False)

    def test_x86_64_has_its_own_base_and_fragment(self):
        (self.series / "b64").write_text(self.BASE + "CONFIG_64BIT=y\n")
        (self.series / "f64").write_text("CONFIG_C=y\n")
        config = self.resolve("CONFIG_B=y\n", "", arch="x86_64", compare=False)
        self.assertIn("CONFIG_64BIT=y\n", config)
        self.assertTrue(config.endswith(self.hardening + "CONFIG_C=y\n"))

    def test_an_architecture_without_a_checked_in_result_compares_none(self):
        (self.series / "b64").write_text(self.BASE)
        (self.series / "f64").write_text("CONFIG_C=y\n")
        self.assertIn("CONFIG_C=y\n", self.resolve("", "CONFIG_OTHER=y\n", arch="x86_64"))

    def test_a_different_result_stops_and_is_kept_without_the_local_version(self):
        with self.assertRaisesRegex(ValueError, "resolves to .config.resolved"):
            self.resolve("CONFIG_A=m\n", "")
        self.assertEqual(
            (self.linux / ".config.resolved").read_text(),
            'CONFIG_LOCALVERSION=""\nCONFIG_A=y\n' + self.hardening + "CONFIG_A=m\n",
        )


class CheckedInConfiguration(unittest.TestCase):
    """What holds in every series' directory."""

    def setUp(self):
        self.kc = load_kernel_config()

    def each(self, arch="i686"):
        """(directory, {lock key: its file's text}) of every series."""
        for directory in SERIES:
            lock = self.kc.kernel_source.load_lock(directory, arch)
            keys = [key for key in self.kc.kernel_source.CONFIG_INPUTS if key in lock]
            yield directory, {key: (directory / lock[key]).read_text() for key in keys}

    def test_the_resolved_configuration_has_every_fragment_value(self):
        """The build resolves base and fragments and requires `config`; here, without a Linux tree,
        `config` must already hold every fragment value and the kept hardening."""
        for directory, read in (*self.each(), *self.each("x86_64")):
            if "config" not in read:  # an x86_64 series without a package
                continue
            with self.subTest(series=directory.name):
                fragments = read["config_common"] + read["config_fragment"]
                errors = self.kc.fragment_errors(fragments, read["config"])
                self.assertEqual(errors, [])

    def test_the_kernel_reads_every_distribution_firmware_format(self):
        """Debian ships plain firmware files, Alpine and Void .zst, Gentoo plain, .xz or .zst by
        USE flag."""
        for directory, read in self.each():
            for format_name in ("XZ", "ZSTD"):
                with self.subTest(series=directory.name, format=format_name):
                    self.assertIn(f"\nCONFIG_FW_LOADER_COMPRESS_{format_name}=y\n", read["config"])

    def test_hibernation_is_offered_only_with_every_driver_callback(self):
        """A kernel that offers hibernation lets logind's critical-battery action choose it, so
        the display driver must have each of its transitions."""
        driver = (ROOT / "kernel/gma500/psb_drv.c").read_text()
        for callback, body in (
            ("freeze", "gma_system_freeze"),
            ("thaw", "gma_system_resume"),
            ("poweroff", "gma_system_poweroff"),
            ("restore", "gma_system_restore"),
        ):
            with self.subTest(callback=callback):
                self.assertIn(f"\t.{callback} = {body},\n", driver)
        for directory, read in self.each():
            with self.subTest(series=directory.name):
                self.assertIn("\nCONFIG_HIBERNATION=y\n", read["config"])

    def test_fragment_comments_name_no_symbol(self):
        """merge_config.sh greps a fragment for each symbol; a comment naming one would join
        that symbol's value in its messages."""
        for directory, read in (*self.each(), *self.each("x86_64")):
            for line in (read["config_common"] + read["config_fragment"]).splitlines():
                if line and not self.kc.SETTING.fullmatch(line):
                    with self.subTest(series=directory.name, line=line):
                        self.assertTrue(line == "#" or line.startswith("# "), line)
                        self.assertNotIn("CONFIG_", line)

    def test_the_base_is_the_named_debian_file(self):
        """A fragment's header names the base's SHA-256, the unchanged Debian file: the common one
        i686's, x86_64.fragment the other."""
        for arch, header in (("i686", "config_common"), ("x86_64", "config_fragment")):
            for directory, read in self.each(arch):
                named = re.findall(r"^# ([0-9a-f]{64})\.?$", read[header], re.M)
                base = hashlib.sha256(read["config_base"].encode()).hexdigest()
                with self.subTest(series=directory.name, arch=arch):
                    self.assertEqual(named, [base])


if __name__ == "__main__":
    unittest.main()
