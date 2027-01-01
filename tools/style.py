#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Source formatting, Python lint and ShellCheck: explicit paths, staged sources or the whole tree."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import errno
import importlib.util
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
VERSIONS = {
    'RUFF': ('ruff', '0.11.13'),
    'CLANG_FORMAT': ('clang-format', '23.1.4'),
    'SHELLCHECK': ('shellcheck', '0.12.0'),
    'ACTIONLINT': ('actionlint', '1.7.12'),
}
C_SUFFIXES = frozenset(('.c', '.h', '.inc'))
CPP_SUFFIXES = frozenset(
    ('.cc', '.cpp', '.cxx', '.c++', '.C', '.hh', '.hpp', '.hxx', '.h++', '.H', '.ipp', '.tpp')
)
C_FAMILY_SUFFIXES = C_SUFFIXES | CPP_SUFFIXES
# The one list of vendored sources, which keep their upstream style (NOTICES.md "Benchmark
# tools"; Linux's gma500, so that its fixes apply): directories end in a slash. Everything else in the tree is ours and is checked.
THIRD_PARTY = (
    'benchmark/2D/rendercheck/',
    'benchmark/2D/x11perf/',
    'benchmark/3D/gears/',
    'benchmark/3D/geometry/',
    'benchmark/3D/metrics/glxgears.c',
    'benchmark/OpenGL/',
    'kernel/gma500/',
)
ACTIONS = ('lint', 'format', 'format-check', 'staged-lines', 'shellcheck', 'actionlint')
BATCH = 8  # files per clang-format process: starting one costs more than formatting a file
WORKERS = min(8, os.cpu_count() or 1)


def supported(path):
    return path.suffix == '.py' or path.suffix in C_FAMILY_SUFFIXES


# A shebang, or the directive a fragment without one carries (packaging/files/env/xsession).
SHELL = re.compile(rb'^#(!.*\b(ba|da|a)?sh\b| shellcheck shell=)', re.MULTILINE)


def shell_script(path):
    if path.suffix:
        return path.suffix == '.sh'
    with path.open('rb') as stream:
        return SHELL.search(stream.read(512)) is not None


def third_party(relative):
    return any(
        relative.startswith(entry) if entry.endswith('/') else relative == entry
        for entry in THIRD_PARTY
    )


def tree_paths(accept=supported):
    """Every source of ours that ACCEPT takes, by check-project.py's own walk: an export or a release archive has no
    .git to list files from."""
    spec = importlib.util.spec_from_file_location('check_project', ROOT / 'tools/check-project.py')
    project = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(project)
    return [
        path
        for path, relative in project.project_files(ROOT)
        if accept(path) and not third_party(relative)
    ]


def selected_paths(names, accept=supported):
    explicit = bool(names)
    if not names:
        raw = subprocess.check_output(
            ['git', 'diff', '--cached', '--name-only', '--diff-filter=ACMR', '-z'], cwd=ROOT
        )
        names = [os.fsdecode(name) for name in raw.split(b'\0') if name]
    paths = []
    for name in names:
        path = Path(name)
        path = path if path.is_absolute() else ROOT / path
        if not accept(path):
            continue
        resolved = path.resolve(strict=True)
        if not resolved.is_relative_to(ROOT) or resolved != path or not path.is_file():
            raise ValueError('Select an ordinary file inside the checkout: ' + name)
        if third_party(path.relative_to(ROOT).as_posix()):
            if explicit:
                raise ValueError('Third-party source keeps its upstream style: ' + name)
            continue
        paths.append(path)
    return sorted(set(paths))


# An explicit PB_TOOLS points to a pinned pip --target tree for local developer calls.
# The check targets put their own verified tool environment on PATH.
PINNED = {
    'CLANG_FORMAT': ('clang_format/data/bin/clang-format', 'bin/clang-format'),
    'RUFF': ('bin/ruff',),
    'SHELLCHECK': ('bin/shellcheck',),
    'ACTIONLINT': ('bin/actionlint',),
}


def pinned(key):
    default, version = VERSIONS[key]
    directory = os.environ.get('PB_TOOLS')
    if directory is None:
        return
    tools = Path(directory) / f'{default}-{version}'
    for relative in PINNED[key]:
        path = tools / relative
        if path.is_file() and os.access(path, os.X_OK):
            yield str(path)


def reports(command, version):
    result = subprocess.run(
        [*command, '--version'], check=True, capture_output=True, text=True, timeout=10
    )
    found = re.search(r'(?<![\d.])' + re.escape(version) + r'(?![\d.])', result.stdout)
    return found is not None, result.stdout.strip()


def tool(key):
    default, version = VERSIONS[key]
    name = os.environ.get(key, default)
    executable = shutil.which(name)
    command = [executable] if executable else None
    seen = None
    if command:
        ok, seen = reports(command, version)
        if ok:
            return executable or command
    if key not in os.environ:  # an explicit KEY is the developer's choice: no fallback
        for path in pinned(key):
            ok, _ = reports([path], version)
            if ok:
                return path
    if seen is not None:
        raise ValueError(f'Expected {default} {version}; received {seen!r}')
    raise ValueError(f'{default} {version} is required; set {key} to its executable path')


def clang_format_commands(formatter, paths, mode):
    """Batches of one directory and language: --assume-filename names both for the whole batch (a
    .h or .inc is C here, and the directory selects its .clang-format)."""
    groups = {}
    for path in paths:
        name = path if path.suffix in CPP_SUFFIXES else path.with_suffix('.c')
        groups.setdefault((name.parent, name.suffix), (name, []))[1].append(str(path))
    return [
        [formatter, f'--assume-filename={name}', *mode, *files[start : start + BATCH]]
        for name, files in groups.values()
        for start in range(0, len(files), BATCH)
    ]


def shellcheck_or_none():
    """The pinned ShellCheck, or None where this kernel cannot run it (32-bit: there is no build)."""
    try:
        return tool('SHELLCHECK')
    except OSError as error:
        if error.errno != errno.ENOEXEC or platform.machine() == 'x86_64':
            raise
        return None


def actionlint():
    """The workflows under .github/workflows, with ShellCheck on their run: blocks."""
    workflows = sorted(str(p) for p in (ROOT / '.github/workflows').glob('*.y*ml'))
    shellcheck = shellcheck_or_none()
    if shellcheck is None:
        print('actionlint: run: blocks not checked; ShellCheck has no 32-bit x86 build.')
    command = [tool('ACTIONLINT'), '-shellcheck', shellcheck or '', '-pyflakes', '', *workflows]
    if subprocess.run(command, cwd=ROOT).returncode:
        raise ValueError('Workflow check failed; see building.md#source-formatting')


def run_all(commands):
    """Run every command, so one report names every file; whether all passed."""

    def run(command):
        return subprocess.run(command, cwd=ROOT).returncode == 0

    with ThreadPoolExecutor(WORKERS) as pool:
        return all(list(pool.map(run, commands)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=ACTIONS)
    parser.add_argument('--all', action='store_true', help='every source of ours in the tree')
    parser.add_argument('paths', nargs='*')
    args = parser.parse_args()
    if args.action == 'actionlint':
        if args.all or args.paths:
            parser.error('actionlint checks every workflow and takes no paths')
        actionlint()
        return
    if args.all and (args.paths or args.action not in ('format-check', 'shellcheck')):
        parser.error('--all checks the whole tree and takes no paths')
    accept = shell_script if args.action == 'shellcheck' else supported
    paths = tree_paths(accept) if args.all else selected_paths(args.paths, accept)
    if args.action == 'staged-lines':
        c = [str(p.relative_to(ROOT)) for p in paths if p.suffix in C_FAMILY_SUFFIXES]
        if not c:
            return
        formatter = tool('CLANG_FORMAT')
        extensions = ','.join(sorted({s[1:].lower() for s in C_FAMILY_SUFFIXES}))
        result = subprocess.run(
            [
                'git',
                'clang-format',
                '--diff',
                '--staged',
                '--binary',
                formatter,
                '--extensions',
                extensions,
                '--',
                *c,
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        if result.returncode == 1:
            print(result.stdout, file=sys.stderr, end='')
            raise ValueError('Staged lines need formatting; run git clang-format --staged')
        result.check_returncode()
        return
    python = [str(p) for p in paths if p.suffix == '.py']
    c = [p for p in paths if p.suffix in C_FAMILY_SUFFIXES]
    if not paths:
        print('No selected source files. Pass FILES="path ..." or stage the intended patch.')
        return
    commands = []
    if args.action == 'shellcheck':
        shellcheck = shellcheck_or_none()
        if shellcheck is None:
            print('ShellCheck skipped: it has no 32-bit x86 build and this kernel runs no other.')
            return
        commands.append([shellcheck, '--', *map(str, paths)])
    if python and args.action == 'lint':
        commands.append([tool('RUFF'), 'check', '--no-fix', '--no-cache', '--', *python])
    elif python:
        ruff = tool('RUFF')
        mode = ['--check'] if args.action == 'format-check' else []
        commands.append([ruff, 'format', '--no-cache', *mode, '--', *python])
        if args.action == 'format-check':  # the check also holds Python to the Ruff lint rules
            commands.append([ruff, 'check', '--no-fix', '--no-cache', '--', *python])
    if c and args.action != 'lint':
        mode = ['-i'] if args.action == 'format' else ['--dry-run', '--Werror']
        commands += clang_format_commands(tool('CLANG_FORMAT'), c, mode)
    if not run_all(commands):
        raise ValueError('Style check failed; see building.md#source-formatting')
    if c and args.action == 'lint':
        print(
            'C/C++ diagnostics belong to the selected strict build/tests; no C/C++ source was rewritten.'
        )


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1) from error
