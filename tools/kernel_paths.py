# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Whether a change touches the kernel paths, so that make check runs the module gate.

`staged` (the pre-commit hook, run in the checkout) judges the staged paths; `changed` (make
check with KERNEL=auto) judges the paths that differ from the merge base with main, staged,
unstaged and untracked included. Each prints `yes` when a path is a kernel path or the paths
cannot be determined, and `no` otherwise. Only make check-kernel and the kernel packaging build
build the full kernel.
"""

import importlib.util
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

# The one list: the module's own sources (kernel/ holds kernel/linux/6.1.193/gma500.patch and the
# configuration), the UAPI headers, and the kernel builder (with its module stager,
# stage_module) and configuration resolver the module gate imports. The src/ files the module also compiles come
# from that builder (shared_sources).
KERNEL_PATHS = (
    "kernel/",
    "include/uapi/",
    "tools/build-kernel.py",
    "tools/kernel_source.py",
    "tools/build_targets.py",
    "tools/kernel_config.py",
)
# The refs `changed` measures against: the first that exists.
MAIN_REFS = ("main", "origin/main")


def shared_sources(root=ROOT):
    """The src/ files the kernel module compiles, from the kernel builder itself."""
    path = root / "tools/build-kernel.py"
    spec = importlib.util.spec_from_file_location("poulsback_kernel_paths_builder", path)
    module = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(path.parent))
    try:
        spec.loader.exec_module(module)
    finally:
        sys.path.remove(str(path.parent))
    return {p.relative_to(root).as_posix() for p in module.project_sources(root=root)}


def needs_kernel(paths, shared=None):
    """True when any path is a kernel path; an undeterminable or empty list counts."""
    if not paths:
        return True
    try:
        shared = shared_sources() if shared is None else shared
    except Exception:  # noqa: BLE001 - failing closed is the point
        return True
    return any(
        path.startswith(tuple(p for p in KERNEL_PATHS if p.endswith("/")))
        or path in KERNEL_PATHS
        or path in shared
        for path in paths
    )


def git_names(argv, cwd=None):
    """The NUL- or line-separated names a git command prints, or None when it fails."""
    done = subprocess.run(["git", *argv], cwd=cwd, capture_output=True, check=False)
    if done.returncode != 0:
        return None
    separator = b"\0" if "-z" in argv else b"\n"
    return [
        name.decode("utf-8", "surrogateescape") for name in done.stdout.split(separator) if name
    ]


def staged_paths():
    """Staged paths, or None when git cannot list them."""
    return git_names(["diff", "--cached", "--name-only", "--no-renames", "-z"])


def changed_paths(root=ROOT):
    """Paths that differ from the merge base of HEAD and main, with staged, unstaged and
    untracked files; None when root is not the top of its own checkout or git cannot tell."""
    top = git_names(["rev-parse", "--show-toplevel"], root)
    if not top or Path(top[0]).resolve() != Path(root).resolve():
        return None
    for ref in MAIN_REFS:
        base = git_names(["merge-base", "HEAD", ref], root)
        if base:
            break
    else:
        return None
    changed = git_names(["diff", "--name-only", "--no-renames", "-z", base[0]], root)
    untracked = git_names(["ls-files", "-z", "--others", "--exclude-standard"], root)
    if changed is None or untracked is None:
        return None
    return changed + untracked


def main(argv):
    if argv not in (["staged"], ["changed"]):
        raise SystemExit("usage: kernel_paths.py staged|changed")
    paths = staged_paths() if argv == ["staged"] else changed_paths()
    print("yes" if needs_kernel(paths) else "no")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
