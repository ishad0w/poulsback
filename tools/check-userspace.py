#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Run both required host suite flavors with separate outputs, and the VA suite again against
another libva's headers when given (usage: check-userspace.py OUTPUT [LIBVA_INCLUDE])."""

import os
from pathlib import Path
import signal
import subprocess
import sys


SIGNALS = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)


def stop_tree(roots):
    """Freeze and kill only descendants of the owned builders, including new sessions."""
    owned = {}
    stopped = set()
    try:
        # The caller retains unreaped ownership of every builder root.
        for pid in roots:
            owned[pid] = os.pidfd_open(pid)
        while True:
            for pid in owned.keys() - stopped:
                try:
                    signal.pidfd_send_signal(owned[pid], signal.SIGSTOP)
                except ProcessLookupError:
                    pass
            stopped.update(owned)
            added = False
            for status in Path("/proc").glob("[0-9]*/status"):
                pid = int(status.parent.name)
                if pid in owned:
                    continue
                descriptor = None
                try:
                    # Acquire the candidate identity before inspecting ancestry.
                    descriptor = os.pidfd_open(pid)
                    lines = status.read_text().splitlines()
                    parent = next(
                        int(line.split()[1]) for line in lines if line.startswith("PPid:")
                    )
                    if parent in owned:
                        # A recycled parent number must not extend our subtree.
                        signal.pidfd_send_signal(owned[parent], 0)
                        owned[pid] = descriptor
                        descriptor = None
                        added = True
                except (FileNotFoundError, ProcessLookupError):
                    continue
                finally:
                    if descriptor is not None:
                        os.close(descriptor)
            if not added:
                break
        for descriptor in owned.values():
            try:
                signal.pidfd_send_signal(descriptor, signal.SIGKILL)
            except ProcessLookupError:
                pass
    finally:
        for descriptor in owned.values():
            os.close(descriptor)


def run(commands):
    children = []
    completed = False
    spawning = False
    pending = None

    def interrupted(signum, _frame):
        nonlocal pending
        if spawning:
            pending = signum
        else:
            raise SystemExit(128 + signum)

    previous = {sig: signal.signal(sig, interrupted) for sig in SIGNALS}
    try:
        for command in commands:
            # Do not leave a started process untracked if the gate is interrupted.
            spawning = True
            try:
                children.append(subprocess.Popen(command, start_new_session=True))
            finally:
                spawning = False
            if pending is not None:
                raise SystemExit(128 + pending)
        # WNOWAIT reserves every builder PID until cleanup can no longer signal it.
        # Reaping one here would allow its PID to be recycled while another is running.
        for child in children:
            os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOWAIT)
        completed = True
        statuses = [child.wait() for child in children]
        return int(any(statuses))
    finally:
        for sig in SIGNALS:
            signal.signal(sig, signal.SIG_IGN)
        if not completed:
            stop_tree([child.pid for child in children])
        for child in children:
            child.wait()
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def main():
    output = Path(sys.argv[1])
    builder = Path(__file__).with_name("build-userspace.py")
    command = [sys.executable, "-I", "-B", str(builder), "--build-target", "host", "--output"]
    builds = [
        [*command, str(output / flavor), "--flavor", flavor] for flavor in ("strict", "ubsan")
    ]
    if len(sys.argv) > 2:
        # The system libva may predate the suite's VA_CHECK_VERSION blocks; the locked one does not.
        builds.append(
            [
                *command, str(output / "libva"), "--component", "poulsback-va",
                "--flavor", "strict", "--flavor", "ubsan", "--libva-include", sys.argv[2],
            ]
        )  # fmt: skip
    return run(builds)


if __name__ == "__main__":
    sys.exit(main())
