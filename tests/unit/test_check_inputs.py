# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402


import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/check-inputs.py"
SPEC = importlib.util.spec_from_file_location("check_inputs", SCRIPT)
INPUTS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(INPUTS)


class ToolArchives(unittest.TestCase):
    """prepare_tools takes from a release archive only the program its lock entry names."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        base = Path(self.temp.name)
        self.root, self.inputs, self.build = (base / name for name in ("root", "in", "b"))
        (self.root / "tools").mkdir(parents=True)
        self.inputs.mkdir()
        self.base = base

    def entry(self, path, **fields):
        data = path.read_bytes()
        return {
            "name": path.name,
            "bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "url": "https://example.invalid/" + path.name,
            **fields,
        }

    def release(self, name, mode, members):
        path = self.inputs / name
        with tarfile.open(path, mode) as tar:
            for member, text in members.items():
                data = text.encode()
                info = tarfile.TarInfo(member)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        return path

    def test_only_the_named_programs_are_written(self):
        wheel = self.inputs / "meson-0-py3-none-any.whl"
        wheel.write_bytes(b"wheel")
        shellcheck = self.release(
            "sc.tar.xz", "w:xz", {"sc-1/shellcheck": "sc", "sc-1/README": "r", "../escape": "no"}
        )
        actionlint = self.release("al.tar.gz", "w:gz", {"actionlint": "al", "LICENSE": "l"})
        lock = {
            "meson": self.entry(wheel),
            "shellcheck": self.entry(shellcheck, program="sc-1/shellcheck"),
            "actionlint": self.entry(actionlint, program="actionlint"),
            "i686": {},
            "x86_64": {},
        }
        (self.root / "tools/check-tools.lock.json").write_text(json.dumps(lock))

        def run(argv, check):
            if "venv" in argv:
                (Path(argv[-1]) / "bin").mkdir(parents=True)
            return subprocess.CompletedProcess(argv, 0)

        with mock.patch.object(INPUTS.subprocess, "run", side_effect=run) as calls:
            INPUTS.prepare_tools(self.root, self.inputs, self.build)
        self.assertEqual(calls.call_args_list[1].args[0][-1], str(wheel))  # pip: the wheel only
        written = sorted(
            p.relative_to(self.build).as_posix()
            for p in self.build.rglob("*")
            if p.is_file() and p.name != ".check-tools.lock"
        )
        self.assertEqual(
            written,
            ["check-tools/.inputs", "check-tools/bin/actionlint", "check-tools/bin/shellcheck"],
        )
        tool = self.build / "check-tools/bin/actionlint"
        self.assertEqual((tool.read_text(), tool.stat().st_mode & 0o777), ("al", 0o755))
        self.assertFalse((self.base / "escape").exists())


class LibvaHeaders(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.base = Path(self.temp.name)
        self.root, self.inputs, self.build = (self.base / name for name in ("root", "in", "b"))
        (self.root / "tools").mkdir(parents=True)
        self.inputs.mkdir()

    def tearDown(self):
        self.temp.cleanup()

    def archive(self, files):
        tree = self.base / "tree"
        for relative, text in files.items():
            path = tree / "libva-9.9.9" / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        archive = self.inputs / "libva-9.9.9.tar.bz2"
        with tarfile.open(archive, "w:bz2") as tar:
            tar.add(tree / "libva-9.9.9", arcname="libva-9.9.9")
        data = archive.read_bytes()
        lock = {
            "libva": {
                "name": archive.name,
                "bytes": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
                "url": "https://example.invalid/libva-9.9.9.tar.bz2",
            }
        }
        (self.root / "tools/check-tools.lock.json").write_text(json.dumps(lock))

    def test_public_headers_only_with_the_generated_version(self):
        self.archive(
            {
                "va/va.h": "va",
                "va/va_version.h": "#define VA_MINOR_VERSION 24",
                "va/va_version.h.in": "@VA_API_MINOR_VERSION@",
                "va/drm/va_drm.h": "drm",
                "va/va.c": "source",
            }
        )
        include = INPUTS.libva_headers(self.root, self.inputs, self.build)
        self.assertEqual(sorted(p.name for p in include.rglob("*")), ["va", "va.h", "va_version.h"])
        self.assertEqual((include / "va/va.h").read_text(), "va")
        # A second call reuses the extracted headers.
        self.assertEqual(INPUTS.libva_headers(self.root, self.inputs, self.build), include)

    def test_archive_without_generated_version_is_refused(self):
        self.archive({"va/va.h": "va", "va/va_version.h.in": "@VA_API_MINOR_VERSION@"})
        with self.assertRaisesRegex(ValueError, "no generated va/va_version.h"):
            INPUTS.libva_headers(self.root, self.inputs, self.build)
        self.assertEqual([p for p in self.build.iterdir() if p.is_dir()], [])

    def test_changed_archive_is_refused_before_extraction(self):
        self.archive({"va/va.h": "va", "va/va_version.h": "1"})
        (self.inputs / "libva-9.9.9.tar.bz2").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "differs from the locked input"):
            INPUTS.libva_headers(self.root, self.inputs, self.build)


class Fetch(unittest.TestCase):
    """fetch downloads every artifact over HTTPS only, never past a locked size."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)

    def fetch(self, artifact, body):
        opener = mock.Mock()
        opener.open.return_value = io.BytesIO(body)
        with (
            mock.patch.object(INPUTS, "inputs_for", return_value={"a": artifact}),
            mock.patch.object(INPUTS, "tool_inputs", return_value=[]),
            mock.patch.object(
                INPUTS.kernel_source.urllib.request, "build_opener", return_value=opener
            ),
        ):
            INPUTS.fetch(ROOT, self.directory)
        return opener

    def entry(self, body, **fields):
        return {
            "name": "a.tar",
            "sha256": hashlib.sha256(body).hexdigest(),
            "url": "https://example.invalid/a.tar",
            **fields,
        }

    def test_locked_and_unsized_artifacts_are_fetched(self):
        self.fetch(self.entry(b"abc", bytes=3), b"abc")
        self.assertEqual((self.directory / "a.tar").read_bytes(), b"abc")
        (self.directory / "a.tar").unlink()
        self.fetch(self.entry(b"wheel"), b"wheel")
        self.assertEqual((self.directory / "a.tar").read_bytes(), b"wheel")

    def test_a_body_past_the_locked_size_is_refused(self):
        with self.assertRaisesRegex(ValueError, "exceeds the locked size"):
            self.fetch(self.entry(b"abc", bytes=3), b"abcd")
        self.assertFalse((self.directory / "a.tar").exists())

    def test_plain_http_is_refused_before_any_request(self):
        entry = {**self.entry(b"abc", bytes=3), "url": "http://example.invalid/a.tar"}
        with self.assertRaisesRegex(ValueError, "requires HTTPS"):
            self.fetch(entry, b"abc")
        self.assertFalse((self.directory / "a.tar").exists())


if __name__ == "__main__":
    unittest.main()
