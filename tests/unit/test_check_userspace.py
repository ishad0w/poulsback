# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402


import contextlib
import importlib.util
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/check-userspace.py"
SPEC = importlib.util.spec_from_file_location("check_userspace", SCRIPT)
GATE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GATE)


class CheckUserspace(unittest.TestCase):
    def test_both_flavors_use_distinct_outputs_and_no_component_selection(self):
        with (
            patch.object(GATE, "run", return_value=0) as run,
            patch.object(sys, "argv", [str(SCRIPT), "/tmp/check-output"]),
        ):
            self.assertEqual(GATE.main(), 0)
        commands = run.call_args.args[0]
        self.assertEqual(len(commands), 2)
        for command, flavor in zip(commands, ("strict", "ubsan")):
            self.assertEqual(
                command[-4:], ["--output", f"/tmp/check-output/{flavor}", "--flavor", flavor]
            )
            self.assertNotIn("--component", command)

    def test_libva_headers_add_one_va_build_of_both_flavors(self):
        with (
            patch.object(GATE, "run", return_value=0) as run,
            patch.object(sys, "argv", [str(SCRIPT), "/tmp/check-output", "/tmp/libva"]),
        ):
            self.assertEqual(GATE.main(), 0)
        commands = run.call_args.args[0]
        self.assertEqual(len(commands), 3)
        self.assertEqual(
            commands[2][-10:],
            [
                "--output", "/tmp/check-output/libva", "--component", "poulsback-va",
                "--flavor", "strict", "--flavor", "ubsan", "--libva-include", "/tmp/libva",
            ],
        )  # fmt: skip

    def test_each_failure_propagates_and_both_are_waited(self):
        with tempfile.TemporaryDirectory() as directory:
            for failed in (0, 1):
                markers = [Path(directory) / f"{failed}-{i}" for i in range(2)]
                commands = [
                    [
                        sys.executable,
                        "-c",
                        "import pathlib,sys,time; time.sleep(.1); pathlib.Path(sys.argv[1]).touch(); sys.exit(int(sys.argv[2]))",
                        str(marker),
                        str(int(i == failed)),
                    ]
                    for i, marker in enumerate(markers)
                ]
                self.assertEqual(GATE.run(commands), 1)
                self.assertTrue(all(marker.exists() for marker in markers))

    def test_interruption_keeps_exited_builder_pid_owned_until_cleanup(self):
        # The first builder finishes while the second still runs. A real WNOWAIT
        # must leave it as our zombie, so a replacement process cannot receive its PID.
        for signum in GATE.SIGNALS:
            with self.subTest(signal=signum), tempfile.TemporaryDirectory() as directory:
                marker = Path(directory) / "ownership"
                harness = """
import importlib.util, os, pathlib, signal, sys
spec = importlib.util.spec_from_file_location('gate', sys.argv[1])
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)
original = os.waitid
observed = []
def waitid(kind, pid, options):
    if not observed:
        result = original(kind, pid, options)
        observed.append(pid)
        return result
    first = observed[0]
    state = pathlib.Path(f'/proc/{first}/stat').read_text().rsplit(') ', 1)[1].split()[0]
    pathlib.Path(sys.argv[2]).write_text(state)
    os.kill(os.getpid(), int(sys.argv[3]))
gate.os.waitid = waitid
sys.exit(gate.run([[sys.executable, '-c', 'pass'],
                   [sys.executable, '-c', 'import time; time.sleep(60)']]))
"""
                process = subprocess.run(
                    [sys.executable, "-c", harness, str(SCRIPT), str(marker), str(signum)],
                    timeout=5,
                )
                self.assertEqual(process.returncode, 128 + signum)
                self.assertEqual(marker.read_text(), "Z")

    def test_cleanup_never_signals_simulated_recycled_builder_pid(self):
        # Model PID reuse deterministically: a reaped builder's PID immediately
        # belongs to an unrelated process. No real unrelated process is signaled.
        class Builder:
            def __init__(self, pid):
                self.pid = pid
                self.reaped = False

            def wait(self):
                self.reaped = True
                return 0

        builders = [Builder(100), Builder(200)]
        observations = []

        def observe(_kind, pid, options):
            self.assertEqual(options, os.WEXITED | os.WNOWAIT)
            observations.append(pid)
            if pid == 200:
                raise SystemExit(128 + signal.SIGTERM)

        def stop(roots):
            self.assertEqual(roots, [100, 200])
            self.assertFalse(any(builder.reaped for builder in builders), "PID recycled")

        with (
            patch.object(GATE.subprocess, "Popen", side_effect=builders),
            patch.object(GATE.os, "waitid", side_effect=observe),
            patch.object(GATE, "stop_tree", side_effect=stop) as cleanup,
            self.assertRaises(SystemExit),
        ):
            GATE.run([["first"], ["second"]])
        self.assertEqual(observations, [100, 200])
        cleanup.assert_called_once()
        self.assertTrue(all(builder.reaped for builder in builders))

    def test_cleanup_does_not_signal_recycled_descendant_or_follow_its_children(self):
        dead = set()
        handles = {100: 10, 200: 20, 300: 30}
        opened = []
        sent = []

        def acquire(pid):
            opened.append(pid)
            return handles[pid]

        def status(pid, parent):
            path = Mock()
            path.parent.name = str(pid)

            def read():
                self.assertIn(pid, opened, "Ancestry read before acquiring identity")
                if pid == 300:
                    # The original descendant 200 has been reaped and replaced;
                    # 300 now belongs to that unrelated replacement's subtree.
                    dead.add(20)
                return f"PPid: {parent}\n"

            path.read_text.side_effect = read
            return path

        def send(handle, signum):
            sent.append((handle, signum))
            if handle in dead:
                raise ProcessLookupError()

        proc = Mock()
        proc.glob.side_effect = lambda _pattern: [status(200, 100), status(300, 200)]
        with (
            patch.object(GATE, "Path", return_value=proc),
            patch.object(GATE.os, "pidfd_open", side_effect=acquire),
            patch.object(GATE.os, "close") as close,
            patch.object(GATE.os, "kill") as numeric_signal,
            patch.object(GATE.signal, "pidfd_send_signal", side_effect=send),
        ):
            GATE.stop_tree([100])
        numeric_signal.assert_not_called()
        self.assertIn((20, 0), sent)  # stale parent identity is checked, not its reused PID
        self.assertFalse(any(handle == 30 for handle, _signum in sent))
        self.assertEqual(sorted(call.args[0] for call in close.call_args_list), [10, 20, 30, 30])

    @staticmethod
    def alive(groups):
        """The stat fields of each process that is in GROUPS or in a process group of theirs.
        Zombies awaiting init reaping are dead and cannot execute."""
        found = {}
        for stat in Path("/proc").glob("[0-9]*/stat"):
            try:
                fields = stat.read_text().rsplit(") ", 1)[1].split()
            except (FileNotFoundError, ProcessLookupError):
                continue
            pid = int(stat.parent.name)
            if (pid in groups or int(fields[2]) in groups) and fields[0] != "Z":
                found[pid] = fields
        return found

    def test_term_cleans_both_owned_process_trees(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            child = "import os,pathlib,subprocess,sys,time; p=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)'], start_new_session=True); new=pathlib.Path(sys.argv[1] + '.new'); new.write_text(str(os.getpid()) + ' ' + str(p.pid)); new.rename(sys.argv[1]); time.sleep(60)"
            harness = "import importlib.util,sys; s=importlib.util.spec_from_file_location('gate',sys.argv[1]); m=importlib.util.module_from_spec(s); s.loader.exec_module(m); sys.exit(m.run([[sys.executable,'-c',sys.argv[2],sys.argv[3]],[sys.executable,'-c',sys.argv[2],sys.argv[4]]]))"
            markers = [root / "a", root / "b"]
            process = subprocess.Popen(
                [sys.executable, "-c", harness, str(SCRIPT), child, *map(str, markers)]
            )
            groups, handles = [], []
            try:
                end = time.monotonic() + 5
                while not all(path.exists() for path in markers) and time.monotonic() < end:
                    time.sleep(0.01)
                self.assertTrue(all(path.exists() for path in markers))
                groups = [int(pid) for path in markers for pid in path.read_text().split()]
                for pid in groups:
                    handles.append(os.pidfd_open(pid))
                process.send_signal(signal.SIGTERM)
                self.assertEqual(process.wait(timeout=5), 128 + signal.SIGTERM)
                # The gate waits for its builders only: their descendants have their SIGKILL
                # when it ends, but may still be on their way out.
                end = time.monotonic() + 5
                while (alive := self.alive(groups)) and time.monotonic() < end:
                    time.sleep(0.01)
                self.assertEqual(alive, {})
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
                # A survivor stays frozen and would hold the output of this test open. Its number
                # may have a new owner by now, its handle not.
                for handle in handles:
                    with contextlib.suppress(ProcessLookupError):
                        signal.pidfd_send_signal(handle, signal.SIGKILL)
                    os.close(handle)


if __name__ == "__main__":
    unittest.main()
