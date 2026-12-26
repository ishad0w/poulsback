# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The packages workflow's host side: image recipes and tags, the run plan, the install-log check
and packaging/build.py's CI stages."""

import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import unittest.mock


ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class TestImages(unittest.TestCase):
    def setUp(self):
        self.images = load("poulsback_images_test", "packaging/images/images.py")
        self.build = load("poulsback_build_test", "packaging/build.py")
        self.lock = json.loads((ROOT / "packaging/release.lock.json").read_text())

    def test_every_enabled_target_has_a_recipe_for_each_role(self):
        for name in self.images.enabled_targets():
            with self.subTest(target=name):
                spec = self.images.spec(name)
                roles = self.build.image_roles(self.lock["targets"][name])
                self.assertEqual(set(spec["stages"]), set(roles))
                dockerfile = (ROOT / "packaging/images" / name / "Dockerfile").read_text()
                for stage in set(spec["stages"].values()):
                    self.assertRegex(dockerfile, rf"(?m)^FROM \S+ AS {stage}$")
                # Every base is pinned by digest or is an earlier stage.
                froms = [
                    [w for w in line.split() if not w.startswith("--platform=")]
                    for line in dockerfile.splitlines()
                    if line.startswith("FROM ")
                ]
                for index, words in enumerate(froms):
                    earlier = {w[-1] for w in froms[:index]}
                    self.assertTrue("@sha256:" in words[1] or words[1] in earlier, words)
                test = spec["test"]
                self.assertTrue(test in spec["stages"] or "@sha256:" in test, test)

    def test_tags_are_content_addressed(self):
        with tempfile.TemporaryDirectory() as temporary:
            recipes = Path(temporary)
            shutil.copytree(ROOT / "packaging/images/debian-12-i386", recipes / "t")
            with unittest.mock.patch.object(self.images, "RECIPES", recipes):
                first = self.images.references("ghcr.io/owner", "t")
                self.assertEqual(first, self.images.references("ghcr.io/owner", "t"))
                kernel = first["roles"]["image"]
                self.assertRegex(kernel, r"^ghcr\.io/owner/poulsback-build:t-kernel-[0-9a-f]{12}$")
                with (recipes / "t/Dockerfile").open("a") as stream:
                    stream.write("# changed\n")
                second = self.images.references("ghcr.io/owner", "t")
                self.assertNotEqual(first["roles"]["image"], second["roles"]["image"])
                self.assertEqual(first["test"], second["test"])

    def test_copy_keeps_tags_and_skips_present_images(self):
        calls = []
        present = {"ghcr.io/new/poulsback-build:debian-12-i386-kernel-"}

        def exists(reference):
            return any(reference.startswith(p) for p in present)

        def run(command, check):
            calls.append(command)

        with unittest.mock.patch.object(self.images, "exists", side_effect=exists):
            with unittest.mock.patch.object(self.images.subprocess, "run", side_effect=run):
                self.images.copy("ghcr.io/old", "ghcr.io/new", "debian-12-i386")
        tag = self.images.recipe_hash("debian-12-i386")
        stages = self.images.stages("debian-12-i386")
        self.assertEqual(len(calls), len(stages) - 1)
        for command, stage in zip(calls, [s for s in stages if s != "kernel"]):
            name = f"poulsback-build:debian-12-i386-{stage}-{tag}"
            self.assertEqual(
                command[-4:], ["create", "--tag", f"ghcr.io/new/{name}", f"ghcr.io/old/{name}"]
            )

    def test_registry_is_lowercased(self):
        result = subprocess.run(
            [sys.executable, "-I", "-B", "packaging/images/images.py", "refs", "--registry",
             "ghcr.io/Owner/", "--target", "debian-12-i386"],
            cwd=ROOT, check=True, capture_output=True, text=True,
        )  # fmt: skip
        refs = json.loads(result.stdout)["debian-12-i386"]["roles"]
        self.assertTrue(all(r.startswith("ghcr.io/owner/poulsback-build:") for r in refs.values()))


# make check also runs in an exported tree without .git (such as a release archive): the plan
# tests pass the revision instead of reading the checkout's.
COMMIT, EPOCH = "0123456789abcdef0123456789abcdef01234567", 1797700000


class TestPlan(unittest.TestCase):
    def test_offline_plan_covers_every_enabled_cell(self):
        plan = load("poulsback_plan_test", "tools/ci/plan.py")
        result = plan.plan("ghcr.io/owner", check_registry=False, commit=COMMIT, epoch=EPOCH)
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        expected = [
            {"target": name, "series": series}
            for name, target in lock["targets"].items()
            if target.get("enabled", True)
            for series in target["kernel_series"]
        ]
        self.assertEqual(result["cells"], expected)
        self.assertEqual(result["series"], sorted({c["series"] for c in expected}))
        self.assertEqual(result["missing"], [])
        self.assertEqual(result["epoch"], EPOCH)
        self.assertRegex(result["release_id"], r"^\d{8}-0123456-\d+$")

    def test_a_given_revision_needs_no_git_checkout(self):
        plan = load("poulsback_plan_no_git_test", "tools/ci/plan.py")
        refuse = AssertionError("the plan ran a command")
        with unittest.mock.patch.object(plan.subprocess, "check_output", side_effect=refuse):
            result = plan.plan("ghcr.io/owner", check_registry=False, commit=COMMIT, epoch=EPOCH)
        self.assertEqual(result["epoch"], EPOCH)

    def test_a_target_subset_keeps_the_kernel_images(self):
        plan = load("poulsback_plan_subset_test", "tools/ci/plan.py")
        result = plan.plan(
            "ghcr.io/owner", check_registry=False, only=["alpine-x86"], commit=COMMIT, epoch=EPOCH
        )
        self.assertEqual(result["cells"], [{"target": "alpine-x86", "series": "6.1"}])
        real = plan.load

        def absent_registry(name, path):
            module = real(name, path)
            if path.endswith("images.py"):
                module.exists = lambda reference: False
            return module

        with unittest.mock.patch.object(plan, "load", side_effect=absent_registry):
            missing = plan.plan("ghcr.io/owner", only=["alpine-x86"], commit=COMMIT, epoch=EPOCH)[
                "missing"
            ]
        self.assertEqual(missing, ["alpine-x86", "debian-12-i386"])


class TestPackageCheck(unittest.TestCase):
    def setUp(self):
        self.check = load("poulsback_package_check_test", "packaging/tests/package-check.py")

    def test_install_log_lines(self):
        log = "\n".join(
            [
                "Setting up poulsback (0) ...",
                "W: Possible missing firmware /lib/firmware/x.bin for module poulsback",
                "dpkg: warning: something odd",
                "depmod: WARNING: could not open modules.order",
            ]
        )
        allowed = {"W: Possible missing firmware /lib/firmware/x.bin for module poulsback"}
        self.assertEqual(
            self.check.unclean_lines("deb", log, allowed),
            ["dpkg: warning: something odd", "depmod: WARNING: could not open modules.order"],
        )
        self.assertEqual(
            self.check.unclean_lines("apk", "(1/3) Installing poulsback\nOK", set()), []
        )
        self.assertEqual(
            self.check.unclean_lines("ebuild", "!!! Fetched file is corrupt", set()),
            ["!!! Fetched file is corrupt"],
        )

    def test_every_format_has_a_script(self):
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        for form in {target["format"] for target in lock["targets"].values()}:
            self.assertIn(form, self.check.UNCLEAN)
            self.assertTrue((ROOT / "packaging/tests/formats" / f"{form}.sh").is_file(), form)

    def test_a_failed_relations_case_is_a_problem(self):
        cases = []

        def docker(*arguments, **kwargs):
            cases.append(arguments[-2:])
            status = int(arguments[-1] == "wayland")
            return subprocess.CompletedProcess(arguments, status, "out\n", "FAIL x\n")

        with (
            tempfile.TemporaryDirectory() as work,
            unittest.mock.patch.object(self.check, "docker", docker),
        ):
            problems = self.check.relations("deb", Path(work), "image", "trixie", Path(work))
            self.assertEqual(Path(work, "relations-wayland.log").read_text(), "out\nFAIL x\n")
        script = "/check/deb-relations.sh"
        self.assertEqual(cases, [(script, "switch"), (script, "wayland")])
        self.assertEqual(problems, ["relations wayland failed (relations-wayland.log)"])

    def test_the_result_names_the_relations_only_when_they_were_checked(self):
        for options, checked in (
            ([], "lint, install"),
            (["--relations"], "lint, install, relations"),
        ):
            with (
                self.subTest(checked=checked),
                tempfile.TemporaryDirectory() as work,
                unittest.mock.patch.multiple(
                    self.check,
                    lint=lambda *_: True,
                    install=lambda *_: [],
                    relations=lambda *_: [],
                ),
                contextlib.redirect_stdout(io.StringIO()) as printed,
            ):
                Path(work, "manifest.json").write_text('{"target": "debian-13-i386"}')
                output = Path(work, "checks").resolve()
                arguments = ["package-check.py", work, str(output), "--test-image", "i", *options]
                with (
                    unittest.mock.patch.object(sys, "argv", arguments),
                    self.assertRaises(SystemExit) as end,
                ):
                    self.check.main()
                self.assertEqual(end.exception.code, 0)
                self.assertEqual((output / "result.txt").read_text(), f"PASS ({checked})\n")
                self.assertEqual(
                    printed.getvalue(), f"debian-13-i386: PASS ({checked}; logs in {output})\n"
                )


class TestBuildStages(unittest.TestCase):
    def run_build(self, *arguments):
        return subprocess.run(
            [sys.executable, "-I", "-B", "packaging/build.py", "--inputs", "/nonexistent",
             "--output", "/nonexistent/out", *arguments],
            cwd=ROOT, capture_output=True, text=True,
        )  # fmt: skip

    def test_stage_arguments(self):
        refused = {
            "series and epoch": ("--stage", "kernel"),
            "target on kernel": ("--stage", "kernel", "--series", "6.1", "--build-epoch", "1",
                                 "--target", "alpine-x86"),
            "no target on package": ("--stage", "package", "--series", "6.1", "--build-epoch", "1"),
            "matrix": ("--stage", "release", "--matrix", "--series", "6.1", "--build-epoch", "1"),
            "meson": ("--stage", "userspace", "--target", "alpine-x86", "--series", "6.1",
                      "--build-epoch", "1"),
            "ccache without images": ("--stage", "kernel", "--series", "6.1", "--build-epoch", "1",
                                      "--ccache", "/nonexistent/ccache"),
            "ccache without a kernel": ("--stage", "userspace", "--target", "alpine-x86",
                                        "--series", "6.1", "--build-epoch", "1", "--meson", "/m",
                                        "--images", "/i", "--ccache", "/nonexistent/ccache"),
        }  # fmt: skip
        for name, arguments in refused.items():
            with self.subTest(name):
                result = self.run_build(*arguments)
                self.assertEqual(result.returncode, 2, result.stderr)

    def test_apply_images_replaces_roles_and_records_digests(self):
        build = load("poulsback_build_images_test", "packaging/build.py")
        lock = json.loads((ROOT / "packaging/release.lock.json").read_text())
        refs = {"alpine-x86": {"roles": {"image": "r/b:a-1", "apps_image": "r/b:b-1"}, "test": "x"}}

        def docker(command, **kwargs):
            reference = command[-1]
            if command[1] == "pull":
                return subprocess.CompletedProcess(command, 0)
            image = {"Id": "sha256:local", "RepoDigests": [f"{reference.split(':')[0]}@sha256:d"]}
            return subprocess.CompletedProcess(command, 0, json.dumps(image), "")

        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary, "images.json")
            path.write_text(json.dumps(refs))
            with unittest.mock.patch.object(build.subprocess, "run", side_effect=docker):
                digests = build.apply_images(lock, path)
        self.assertEqual(lock["targets"]["alpine-x86"]["image"], "r/b:a-1")
        self.assertEqual(lock["targets"]["alpine-x86"]["apps_image"], "r/b:b-1")
        self.assertEqual(digests, {"r/b:a-1": "r/b@sha256:d", "r/b:b-1": "r/b@sha256:d"})


class TestRelease(unittest.TestCase):
    CELL = {"target": "void-i686", "series": "6.1"}

    def run_release(self, cells, archives=None, result="PASS (lint, install)\n"):
        """Close a run with CELLS planned; ARCHIVES builds CELL, whose manifest names one source
        archive per key: its value is the file handed over, None for a lost one. RESULT is what
        package-check.py wrote for it."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            out, sources = tmp / "out", tmp / "sources"
            out.mkdir()
            sources.mkdir()
            if archives is not None:
                cell = out / "void-i686-linux-6.1"
                (cell / "checks").mkdir(parents=True)
                if result is not None:
                    (cell / "checks/result.txt").write_text(result)
                manifest = dict.fromkeys(("release_id", "release", "commit", "kernel_release"), "r")
                if "apps_source" in archives:
                    manifest["apps"] = {"mpv": {}}
                for key, name in archives.items():
                    manifest[key] = hashlib.sha256(key.encode()).hexdigest()
                    if name:
                        (sources / name).write_text(key)
                (cell / "manifest.json").write_text(json.dumps(manifest))
            return subprocess.run(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    str(ROOT / "tools/ci/release.py"),
                    str(out),
                    str(sources),
                    "--series",
                    json.dumps(["6.1"] if archives is not None else []),
                    "--build-epoch",
                    "1800000000",
                    "--release-dir",
                    str(tmp / "release"),
                    "--sources-dir",
                    str(tmp / "release-sources"),
                    "--cells",
                    json.dumps(cells),
                ],
                capture_output=True,
                text=True,
            )

    def test_a_planned_target_that_did_not_build_fails_the_release(self):
        result = self.run_release([self.CELL])
        self.assertEqual(result.returncode, 1)
        self.assertIn("| void-i686-linux-6.1 | not built | not checked | |", result.stdout)

    def test_a_missing_source_archive_fails_the_release(self):
        archives = {"corresponding_source": "k.tar", "graphics_source": "g.tar"}
        apps = {**archives, "apps_source": "a.tar"}
        for complete in (archives, apps):
            result = self.run_release([self.CELL], complete)
            self.assertEqual((result.returncode, result.stderr), (0, ""), result.stdout)
        for key in apps:
            with self.subTest(key):
                result = self.run_release([self.CELL], {**apps, key: None})
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(f"| void-i686-linux-6.1 | no archive for {key} | | |", result.stdout)
        # A manifest that does not name the archive at all
        result = self.run_release([self.CELL], {"corresponding_source": "k.tar"})
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("no archive for graphics_source", result.stdout)

    def test_a_target_with_problems_fails_the_release(self):
        archives = {"corresponding_source": "k.tar", "graphics_source": "g.tar"}
        relations = "relations switch failed (relations-switch.log)"
        for text, shown, status in (
            ("PASS (lint, install, relations)\n", "PASS (lint, install, relations)", 0),
            (relations + "\n", relations, 1),
            ("PASS\n", "PASS", 1),
            ("PASS (lint, install", "PASS (lint, install", 1),
            ("PASS (lint, install)\nx failed\n", "PASS (lint, install)", 1),
            ("", "not checked", 1),
            (None, "not checked", 1),
        ):
            with self.subTest(text):
                result = self.run_release([self.CELL], archives, text)
                self.assertEqual((result.returncode, result.stderr), (status, ""), result.stdout)
                self.assertIn(f" | {shown} | ", result.stdout)

    def test_nothing_planned_and_nothing_built_fails_the_release(self):
        result = self.run_release([])
        self.assertEqual(result.returncode, 1)
        self.assertIn("(no target built)", result.stdout)


if __name__ == "__main__":
    unittest.main()
