# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Pull request titles and labels: the area list, the title rule and the event handler."""

import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


PR = load("pr_title", "tools/pr-title.py")
PROJECT = load("check_project", "tools/check-project.py")


class Areas(unittest.TestCase):
    def test_every_project_file_has_an_area(self):
        missing = [name for _, name in PROJECT.project_files(ROOT) if not PR.path_areas(name)]
        self.assertEqual(missing, [], "add it to .github/areas.json, or remove a stray file")

    def test_every_entry_names_an_existing_path(self):
        for area, entry in [*PR.AREAS.items(), *PR.SGX.items()]:
            for name in entry["paths"]:
                found = list(ROOT.glob(name))
                kind = Path.is_dir if name.endswith("/") else Path.is_file
                self.assertTrue(found and all(map(kind, found)), name)
            self.assertRegex(entry["color"], r"^[0-9a-f]{6}$", area)
            self.assertLessEqual(len(entry["description"]), 100, area)  # GitHub's limit

    def test_the_longest_entry_wins_and_gma500_is_shared(self):
        for path, areas in {
            "kernel/engine/poulsback_engine.c": {"kernel"},
            "kernel/display/poulsback_hdmi.c": {"display"},
            "kernel/gma500/gem.c": {"kernel", "display"},
            "kernel/video/poulsback_video.c": {"video"},
            "include/poulsback/poulsback_pbs1.h": {"xorg", "video"},
            "docs/devices/netbooks/dell-inspiron-1210.md": {"devices"},
            "LICENSE": {"docs"},
            "LICENSE.new": set(),
        }.items():
            self.assertEqual(PR.path_areas(path), areas, path)

    def test_gpu_code_has_one_core_or_both(self):
        for _, name in PROJECT.project_files(ROOT):
            cores = {core for core in ("535", "545") if "sgx" + core in name}
            if cores:
                self.assertEqual(PR.path_areas(name, PR.SGX), cores, name)
        for path, cores in {
            "src/raster/poulsback_frame.c": {"core"},
            "src/compiler/sgx_fs.h": {"core"},
            "src/gallium/mesa/poulsback/poulsback_texture.c": {"core"},
            "kernel/engine/poulsback_engine.c": {"core"},
            "kernel/integration/poulsback_engine_irq.c": {"core"},
            "kernel/memory/poulsback_code_check.c": {"core"},
            "kernel/memory/poulsback_vm_layout.c": {"core"},
            "src/va/va_bob_ir.c": {"core"},
            "src/va/va_draw.c": {"core"},
            "src/xorg/poulsback_render_trap.c": {"core"},
            "kernel/engine/poulsback_twod.c": {"535"},
            "src/raster/sgx535/sgx535_zls.h": {"535"},
            "src/compiler/sgx535_pds_use_link.c": {"535"},
            "src/raster/sgx545/sgx545_spm.c": {"545"},
            "docs/re/register-sgx545.md": {"545"},
            "kernel/memory/poulsback_wcpool.c": set(),
            "kernel/gma500/cdv_device.c": set(),
            "src/gallium/mesa/poulsback/tests/test_frame_gpu.c": set(),
            "tests/unit/test_sgx_fs.c": set(),
            "docs/hardware/3d.md": set(),
        }.items():
            self.assertEqual(PR.path_areas(path, PR.SGX), cores, path)


class Titles(unittest.TestCase):
    VIDEO = ["src/va/va_driver.c", "src/va/codec_mpeg4.c", "tests/unit/test_poulsback_va.c"]

    def test_accepted_titles(self):
        for title, paths in (
            ("perf(video): scan MPEG-4 packets in cached memory", self.VIDEO),
            ("fix(tests): read the open driver's counters", self.VIDEO),
            ("docs: audit", ["docs/index.md"]),
            (
                "docs(devices): add Dell Inspiron 1210",
                ["docs/devices/netbooks/dell-inspiron-1210.md"],
            ),
            ("docs(video): the VC-1 limit", ["docs/using/limits.md"]),
            ("test(mesa): cover the cube path", ["tests/unit/test_a.c"]),
        ):
            self.assertIsNone(PR.problem(title, paths), title)

    def test_refused_titles_say_why(self):
        for title, reason in (
            ("Video: cached MPEG-4 packet scan", "not of the form"),
            ("Fix(video): x", "not of the form"),
            ("fix(video):x", "not of the form"),
            ("fix(video): ", "not of the form"),
            ("tidy(video): x", "no type"),
            ("fix: x", "names its area"),
            ("fix(va): x", "no area"),
            ("fix(kernel): x", "nothing in kernel changes"),
        ):
            self.assertIn(reason, PR.problem(title, self.VIDEO) or "", title)

    def test_suggestions_are_accepted_once_the_type_is_chosen(self):
        for title, paths, suggested in (
            ("Video: cached scan", self.VIDEO, "type(video): cached scan"),
            ("fix(va): cached scan", self.VIDEO, "fix(video): cached scan"),
            ("scan", [*self.VIDEO, "tools/a.py", "tools/b.py", "Makefile"], "type(video): scan"),
            ("fix(video):x", self.VIDEO, "fix(video): x"),
            ("Fix(video): x", self.VIDEO, "fix(video): x"),
            ("fix(video)!: x", self.VIDEO, "fix(video): x"),
            ('Revert "fix(video): x"', self.VIDEO, 'type(video): Revert "fix(video): x"'),
            ("Update docs", ["docs/index.md"], "docs: Update docs"),
            (
                "Add device page",
                ["docs/devices/netbooks/dell-inspiron-1210.md", "mkdocs.yml"],
                "docs(devices): Add device page",
            ),
            ("more cases", ["tests/unit/a.c", "docs/index.md"], "test: more cases"),
        ):
            found = PR.suggestion(title, paths)
            self.assertEqual(found, suggested)
            self.assertIsNone(PR.problem(found.replace("type(", "fix("), paths))

    def test_labels_come_from_the_paths_and_follow_the_code(self):
        self.assertEqual(
            PR.labels("perf(video): x", self.VIDEO + ["docs/index.md", "docs/devices/umpc/a.md"]),
            {"type:perf", "area:video"},
        )
        self.assertEqual(
            PR.labels("docs(devices): add board", ["docs/devices/umpc/a.md", "mkdocs.yml"]),
            {"type:docs", "area:docs", "area:devices"},
        )
        self.assertEqual(
            PR.labels("docs(video): x", ["docs/index.md"]),
            {"type:docs", "area:docs", "area:video"},
        )
        self.assertEqual(PR.labels("no form", ["src/xorg/a.c"]), {"area:xorg"})
        self.assertEqual(PR.labels("feat(kernel): x", self.VIDEO), {"type:feat", "area:video"})

    def test_core_labels_come_from_the_paths_and_the_title(self):
        shared, own = "src/raster/poulsback_frame.c", "src/raster/sgx545/sgx545_spm.c"
        for title, paths, cores in (
            ("fix(raster): x", [shared], {"sgx:core"}),
            ("fix(raster): x", [own], {"sgx:545"}),
            ("fix(raster): x", [shared, own], {"sgx:core", "sgx:545"}),
            ("fix(raster): keep the depth on the SGX545", [shared], {"sgx:core", "sgx:545"}),
            ("perf(raster): SGX535 and SGX545", [shared], {"sgx:core", "sgx:535", "sgx:545"}),
            ("fix(raster): rename sgx545_spm_build", [shared], {"sgx:core"}),
        ):
            kind = "type:" + title[: title.index("(")]
            self.assertEqual(PR.labels(title, paths), cores | {"area:raster", kind}, title)
        self.assertEqual(
            PR.labels("fix(display): x", ["kernel/display/poulsback_hdmi.c"]),
            {"area:display", "type:fix"},
        )


class Event(unittest.TestCase):
    def run_event(self, title, head="own/repo", present=(), refuse=False):
        event = {
            "repository": {"full_name": "own/repo"},
            "pull_request": {"number": 7, "title": title, "head": {"repo": head}},
        }
        if head is not None:
            event["pull_request"]["head"]["repo"] = {"full_name": head}

        def gh(*arguments):
            if any(argument.endswith("/files") for argument in arguments):
                return "src/va/va_driver.c\n"
            if refuse:
                raise subprocess.CalledProcessError(1, "gh", stderr="HTTP 403")
            return "" if "--method" in arguments else "".join(f"{name}\n" for name in present)

        output = io.StringIO()
        with (
            mock.patch.object(PR, "gh", side_effect=gh) as calls,
            contextlib.redirect_stdout(output),
        ):
            code = PR.ci(event)
        writes = [call.args[2:] for call in calls.call_args_list if "--method" in call.args]
        return code, output.getvalue(), writes

    def test_labels_are_corrected_and_others_left_alone(self):
        code, output, writes = self.run_event(
            "fix(video): x", present=("area:mesa", "bug", "sgx", "sgx:545", "area:video")
        )
        issue = "repos/own/repo/issues/7/labels"
        self.assertEqual((code, output), (0, ""))
        self.assertEqual(
            writes,
            [
                ("DELETE", f"{issue}/area%3Amesa"),
                ("DELETE", f"{issue}/sgx%3A545"),
                ("POST", issue, "-f", "labels[]=type:fix"),
            ],
        )

    def test_a_bad_title_fails_ours_and_advises_a_contributor(self):
        code, output, _ = self.run_event("fix 100% of it")
        self.assertEqual(code, 1)
        self.assertTrue(output.startswith("::error title=Pull request title::"))
        self.assertIn("type(video): fix 100%25 of it", output)
        for head in ("someone/fork", None):
            code, output, writes = self.run_event("fix it", head=head)
            self.assertEqual(code, 0)
            self.assertTrue(output.startswith("::notice "))
            self.assertIn("area:video", str(writes))

    def test_refused_labels_do_not_hide_or_fail_the_title(self):
        code, output, _ = self.run_event("fix(video): x", refuse=True)
        self.assertEqual(code, 0)
        self.assertTrue(output.startswith("::warning title=Pull request labels::not set: HTTP 403"))
        code, output, _ = self.run_event("fix it", refuse=True)
        self.assertEqual(code, 1)
        self.assertTrue(output.startswith("::error title=Pull request title::"))
        self.assertIn("::warning ", output)


if __name__ == "__main__":
    unittest.main()
