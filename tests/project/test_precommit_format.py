# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Exercise the staged export and the format gates the hook runs."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class HookFormatting(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='poulsback-hook-style-')
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name) / 'repo'
        self.repo.mkdir()
        self.git('init', '-q')
        self.git('config', 'user.name', 'Test')
        self.git('config', 'user.email', 'test@example.invalid')
        (self.repo / 'tools').mkdir()
        for name in ('style.py', 'check-project.py'):
            shutil.copyfile(ROOT / 'tools' / name, self.repo / 'tools' / name)
        shutil.copyfile(ROOT / 'ruff.toml', self.repo / 'ruff.toml')
        (self.repo / '.clang-format').write_text('BasedOnStyle: LLVM\n')
        (self.repo / 'source.c').write_text('int value(void) { return 1; }\n')
        self.git('add', '--', 'tools', 'ruff.toml', '.clang-format', 'source.c')
        self.git('commit', '-qm', 'baseline')

    def git(self, *args):
        return subprocess.run(
            ['git', *args], cwd=self.repo, check=True, capture_output=True, text=True
        )

    def exported_check(self, action, *args):
        export = Path(self.tmp.name) / 'export'
        export.mkdir(exist_ok=True)
        self.git('checkout-index', '--all', '--force', '--prefix=' + str(export) + '/')
        env = os.environ.copy()
        env.update(
            GIT_DIR=str(self.repo / '.git'),
            GIT_WORK_TREE=str(export),
            GIT_INDEX_FILE=str(self.repo / '.git/index'),
        )
        return subprocess.run(
            [sys.executable, '-I', '-B', str(export / 'tools/style.py'), action, *args],
            cwd=export,
            env=env,
            capture_output=True,
            text=True,
        )

    def stage_c(self):
        (self.repo / 'source.c').write_text('int value(void) { return 2; }\n')
        self.git('add', '--', 'source.c')

    def test_staged_configuration_ignores_unstaged_configuration(self):
        self.stage_c()
        (self.repo / '.clang-format').write_text('BasedOnStyle: LLVM\nColumnLimit: 10\n')
        naive = subprocess.run(
            ['git', 'clang-format', '--diff', '--staged'], cwd=self.repo, capture_output=True
        )
        self.assertEqual(naive.returncode, 1)
        result = self.exported_check('staged-lines')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_non_source_json_is_not_checked_by_hook(self):
        self.stage_c()
        (self.repo / 'data.json').write_text('{"bad":[1,2,3]}\n')
        self.git('add', '--', 'data.json')
        naive = subprocess.run(
            ['git', 'clang-format', '--diff', '--staged'], cwd=self.repo, capture_output=True
        )
        self.assertEqual(naive.returncode, 1)
        result = self.exported_check('staged-lines')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_staged_source_drift_is_rejected(self):
        (self.repo / 'source.c').write_text('int  value(void){return 2;}\n')
        self.git('add', '--', 'source.c')
        result = self.exported_check('staged-lines')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('git clang-format --staged', result.stderr)

    def test_staged_third_party_source_keeps_its_style(self):
        vendored = self.repo / 'benchmark/OpenGL/vendor.c'
        vendored.parent.mkdir(parents=True)
        vendored.write_text('int  value(void){return 2;}\n')
        self.git('add', '--', 'benchmark')
        for action in (('staged-lines',), ('format-check', '--all')):
            result = self.exported_check(*action)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_whole_tree_check_names_every_unformatted_source(self):
        # Committed, so nothing is staged or changed: only the whole-tree check can see them.
        (self.repo / 'source.c').write_text('int  value(void){return 2;}\n')
        (self.repo / 'script.py').write_text('x=1\n')
        self.git('add', '--', 'source.c', 'script.py')
        self.git('commit', '-qm', 'drift')
        self.assertEqual(self.exported_check('staged-lines').returncode, 0)
        result = self.exported_check('format-check', '--all')
        self.assertEqual(result.returncode, 1)
        self.assertIn('source.c', result.stderr)
        self.assertIn('script.py', result.stdout + result.stderr)

    def test_format_target_remains_phony(self):
        shutil.copyfile(ROOT / 'Makefile', self.repo / 'Makefile')
        (self.repo / 'check-format').touch()
        result = subprocess.run(
            ['make', '-n', 'check-format'],
            cwd=self.repo,
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn('tools/style.py format-check --all', result.stdout)

    def test_make_passes_no_git_variable_to_its_commands(self):
        # Git exports its repository to a hook; a test's own repository must not see it.
        shutil.copyfile(ROOT / 'Makefile', self.repo / 'Makefile')
        (self.repo / 'probe.mk').write_text('probe:\n\t@env\n')
        env = dict(os.environ, GIT_DIR=str(self.repo / '.git'), GIT_INDEX_FILE='index')
        result = subprocess.run(
            ['make', '-s', '-f', 'Makefile', '-f', 'probe.mk', 'probe'],
            cwd=self.repo,
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn('PATH=', result.stdout)
        self.assertNotIn('\nGIT_', '\n' + result.stdout)


if __name__ == '__main__':
    unittest.main()
