# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The packages workflow's host side: image recipes and tags, the run plan, the install-log check
and packaging/build.py's CI stages."""

import importlib.util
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
    def run_release(self, cells):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            out, sources = tmp / "out", tmp / "sources"
            out.mkdir()
            sources.mkdir()
            return subprocess.run(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    str(ROOT / "tools/ci/release.py"),
                    str(out),
                    str(sources),
                    "--series",
                    "[]",
                    "--build-epoch",
                    "1",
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
        result = self.run_release([{"target": "void-i686", "series": "6.1"}])
        self.assertEqual(result.returncode, 1)
        self.assertIn("| void-i686-linux-6.1 | not built | not checked | |", result.stdout)

    def test_nothing_planned_and_nothing_built_fails_the_release(self):
        result = self.run_release([])
        self.assertEqual(result.returncode, 1)
        self.assertIn("(no target built)", result.stdout)


if __name__ == "__main__":
    unittest.main()
