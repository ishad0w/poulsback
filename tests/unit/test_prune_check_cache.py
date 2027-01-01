# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402


import importlib.util
import json
import os
import shutil
import subprocess
import time
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "prune_check_cache", ROOT / "tools/prune-check-cache.py"
)
PRUNE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PRUNE)
NOW = 1_800_000_000.0


class PruneCheckCache(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.cache = Path(temp.name)

    def run_dir(self, number, minutes_ago, keys=None):
        path = self.cache / "runs" / f"{number:06d}"
        path.mkdir(parents=True)
        if keys is not None:
            (path / "report.json").write_text(
                json.dumps({"objects": [{"key": key} for key in keys]})
            )
        os.utime(path, (NOW - minutes_ago * 60,) * 2)
        return path

    def object(self, key, minutes_ago, flavor="strict"):
        for suffix in (".o", ".json"):
            path = self.cache / "objects" / flavor / (key + suffix)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(key)
            os.utime(path, (NOW - minutes_ago * 60,) * 2)

    def left(self):
        return (
            sorted(path.name for path in (self.cache / "runs").iterdir()),
            sorted({path.stem for path in (self.cache / "objects").glob("*/*")}),
        )

    def test_hook_prunes_legacy_and_flavor_caches_under_its_lock(self):
        # Exercise the real hook and its checkout-local cache in a tiny repository.
        repo = self.cache / "repo"
        repo.mkdir()
        tools = repo / "tools"
        tools.mkdir()
        hook = tools / "pre-commit"
        shutil.copyfile(ROOT / "tools/pre-commit", hook)
        shutil.copy(ROOT / "tools/prune-check-cache.py", tools)
        for tool in ("style.py", "quality.py", "check-inputs.py"):
            (tools / tool).write_text("import sys; sys.exit(0)\n")
        # make check records its environment: the hook passes it no GIT_* variable.
        (repo / "Makefile").write_text('check:\n\t@env > "$(BUILD_DIR)/../check-env"\n')
        subprocess.run(["git", "init", "-q", "-b", "prune-test", str(repo)], check=True)
        subprocess.run(["git", "-C", str(repo), "add", "tools", "Makefile"], check=True)
        cache = repo / "build/precommit"
        layouts = [cache / "build/userspace"]
        layouts += [layouts[0] / flavor for flavor in ("strict", "ubsan")]
        for layout in layouts:
            for number in (1, 2):
                run = layout / "runs" / f"{number:06d}"
                run.mkdir(parents=True)
                key = f"object-{number}"
                (run / "report.json").write_text(json.dumps({"objects": [{"key": key}]}))
                obj = layout / "objects/strict" / f"{key}.o"
                obj.parent.mkdir(parents=True, exist_ok=True)
                obj.write_text(key)
                for path in (run, obj):
                    os.utime(path, (time.time() - 7200,) * 2)
        result = subprocess.run(
            ["sh", str(hook)],
            cwd=repo,
            env=dict(os.environ, GIT_DIR=str(repo / ".git"), GIT_PREFIX=""),
            capture_output=True,
            text=True,
            timeout=5 * int(os.environ.get("POULSBACK_CPU_TIME_SCALE", "1")),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        variables = (cache / "check-env").read_text().splitlines()
        self.assertTrue(variables)
        self.assertFalse([line for line in variables if line.startswith("GIT_")])
        self.assertTrue((cache / "lock").is_file())
        self.assertTrue((cache / "check.log").is_file())
        self.assertFalse((cache / "tree").exists())
        for layout in layouts:
            self.assertFalse((layout / "runs/000001").exists(), str(layout))
            self.assertFalse((layout / "objects/strict/object-1.o").exists(), str(layout))
            self.assertTrue((layout / "runs/000002").is_dir(), str(layout))
            self.assertTrue((layout / "objects/strict/object-2.o").is_file(), str(layout))

    def test_runs_and_objects_of_the_last_hour_and_those_a_kept_run_names_stay(self):
        self.run_dir(1, 300, ["a"])
        self.run_dir(2, 61)
        self.run_dir(3, 10, ["b", "c"])
        self.object("a", 300)
        self.object("b", 10)
        self.object("c", 600, flavor="ubsan")  # reused by run 3: old, but named
        self.object("d", 120)
        self.object("e", 5)
        self.assertEqual(PRUNE.prune(self.cache, 60, NOW), (2, 4))
        self.assertEqual(self.left(), (["000003"], ["b", "c", "e"]))

    def test_the_newest_run_and_its_objects_stay_however_old(self):
        self.run_dir(9, 500, ["a"])
        self.run_dir(10, 400, ["b"])  # numeric order, not name length
        self.object("a", 500)
        self.object("b", 400)
        self.assertEqual(PRUNE.prune(self.cache, 60, NOW), (1, 2))
        self.assertEqual(self.left(), (["000010"], ["b"]))

    def test_an_unreadable_report_names_nothing_and_a_missing_cache_is_empty(self):
        (self.run_dir(4, 5) / "report.json").write_text("{")
        self.object("a", 120)
        self.assertEqual(PRUNE.prune(self.cache, 60, NOW), (0, 2))
        self.assertEqual(PRUNE.prune(self.cache / "absent", 60, NOW), (0, 0))


if __name__ == "__main__":
    unittest.main()
