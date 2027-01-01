# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Regression tests for the documentation checks and public/private boundaries."""

import importlib.util
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('project_checker', ROOT / 'tools/check-project.py')
CHECKER = importlib.util.module_from_spec(SPEC)
exec(compile(Path(SPEC.origin).read_bytes(), SPEC.origin, 'exec'), CHECKER.__dict__)


class PublicBoundaryTests(unittest.TestCase):
    def test_generated_trees_are_pruned_and_new_sources_checked_without_git(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ('build', 'out', '.local', '.ruff_cache', '.cache'):
                path = root / name
                path.mkdir()
                (path / 'local.md').write_text('[not project content](missing.md)')
                (path / 'alias').symlink_to(root / 'missing')
            (root / 'src' / '__pycache__').mkdir(parents=True)
            (root / 'src' / '__pycache__' / 'alias').symlink_to(root / 'missing')
            (root / 'src' / 'build').mkdir()
            (root / 'src' / 'build' / 'source.c').write_text('int value;')
            (root / 'src' / 'new.c').write_text('int other;')
            (root / '.env').write_text('local environment')
            (root / '.env.local').write_text('local environment')
            (root / 'README.md').write_text('project')
            (root / 'src' / 'temporary.o').write_bytes(b'generated')
            # A release archive need not have .git; no Git inventory is consulted.
            scandir = os.scandir

            def project_scandir(path):
                relative = Path(path).relative_to(root)
                self.assertFalse(
                    relative.parts
                    and relative.parts[0] in {'build', 'out', '.local', '.ruff_cache', '.cache'}
                )
                self.assertNotIn('__pycache__', relative.parts)
                return scandir(path)

            with mock.patch.object(os, 'scandir', side_effect=project_scandir):
                selected = list(CHECKER.project_files(root))
            self.assertEqual(
                {relative for _, relative in selected},
                {'README.md', 'src/build/source.c', 'src/new.c'},
            )

    def test_source_symlinks_are_still_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'source').mkdir()
            (root / 'source' / 'alias').symlink_to(root / 'missing')
            with self.assertRaisesRegex(ValueError, 'symlinked project content'):
                list(CHECKER.project_files(root))

    def test_agent_guide_alias_is_the_only_symlink(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'AGENTS.md').write_text('# Agents\n', encoding='utf-8')
            (root / 'CLAUDE.md').symlink_to('AGENTS.md')
            self.assertEqual(
                {relative for _, relative in CHECKER.project_files(root)}, {'AGENTS.md'}
            )
            (root / 'CLAUDE.md').unlink()
            (root / 'README.md').write_text('# Readme\n', encoding='utf-8')
            (root / 'CLAUDE.md').symlink_to('README.md')
            with self.assertRaisesRegex(ValueError, 'symlinked project content'):
                list(CHECKER.project_files(root))
            (root / 'CLAUDE.md').unlink()
            (root / 'docs').mkdir()
            (root / 'docs' / 'CLAUDE.md').symlink_to('../AGENTS.md')
            with self.assertRaisesRegex(ValueError, 'symlinked project content'):
                list(CHECKER.project_files(root))

    def test_factual_source_attribution_allowed(self):
        CHECKER.scan_text('example.md', 'Linux and Mesa retain their source notices.')

    def test_developer_path_refused(self):
        with self.assertRaises(ValueError):
            CHECKER.scan_text('example.md', '/' + 'home/developer/work/file.c')

    def test_private_key_refused(self):
        with self.assertRaises(ValueError):
            CHECKER.scan_text('example.txt', '-----BEGIN ' + 'OPENSSH PRIVATE KEY-----')

    def test_token_refused(self):
        with self.assertRaises(ValueError):
            CHECKER.scan_text('example.txt', 'gh' + 'p_' + 'a' * 30)

    def test_credential_assignment_refused(self):
        with self.assertRaises(ValueError):
            CHECKER.scan_text('example.txt', 'pass' + 'word = literal')
        with self.assertRaises(ValueError):
            CHECKER.scan_text('w.yml', '          pass' + 'word:\n            literal')

    def test_actions_expression_is_not_a_literal_credential(self):
        CHECKER.scan_text('w.yml', '          pass' + 'word: ${{ github.token }}')

    def test_local_markdown_link_checks_target_and_escape(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs/development').mkdir(parents=True)
            (root / 'README.md').write_text('readme')
            CHECKER.markdown_links(root, 'docs/test.md', '[root](../README.md)')
            (root / 'docs/test.md').write_text('# Here\n')
            CHECKER.markdown_links(root, 'docs/test.md', '# Here\n[anchor](#here)')
            CHECKER.markdown_links(root, 'docs/test.md', '[web](https://example.org/doc)')
            with self.assertRaises(ValueError):
                CHECKER.markdown_links(root, 'docs/test.md', '[missing](no-file.md)')
            with self.assertRaises(ValueError):
                CHECKER.markdown_links(root, 'docs/test.md', '[escape](../../outside.md)')

    def test_markdown_anchors_case_duplicates_and_examples(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            text = (
                '# Shared `image`\n# Shared image\n```md\n# Not an anchor\n[x](missing.md)\n```\n'
            )
            (root / 'Source File.md').write_text(text)
            CHECKER.markdown_links(root, 'README.md', '[ok](Source%20File.md#shared-image-1)')
            CHECKER.markdown_links(root, 'Source File.md', text)
            for target in (
                'source%20file.md',
                'Source%20File.md#Shared-image',
                'Source%20File.md#not-an-anchor',
                'file:///tmp/example.md',
            ):
                with self.subTest(target=target), self.assertRaises(ValueError):
                    CHECKER.markdown_links(root, 'README.md', '[bad](' + target + ')')

    def test_html_logo_links_and_images_use_local_link_checks(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'logo.svg').write_text('<svg/>')
            (root / 'logo.md').write_text('# Meaning\n')
            CHECKER.markdown_links(
                root,
                'README.md',
                '<a href="logo.md#meaning"><img src="logo.svg#gh-light-mode-only"></a>',
            )
            for target in ('missing.md', 'logo.md#missing', '../outside.md', 'file:///tmp/x'):
                for tag, attribute in (('a', 'href'), ('img', 'src')):
                    with self.subTest(target=target, tag=tag), self.assertRaises(ValueError):
                        CHECKER.markdown_links(root, 'README.md', f'<{tag} {attribute}="{target}">')
            CHECKER.markdown_links(
                root,
                'README.md',
                '```html\n<img src="missing.svg">\n```\n'
                '<!-- <a href="missing.md"> -->\n`<img src="missing.svg">`',
            )

    def test_ordinary_input_cannot_be_symlink(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'target').write_text('data')
            (root / 'alias').symlink_to('target')
            with self.assertRaises(ValueError):
                CHECKER.ordinary(root, 'alias')

    def test_duplicate_explicit_anchors_are_refused(self):
        with self.assertRaisesRegex(ValueError, 'duplicate explicit'):
            CHECKER.markdown_anchors('<a id="same"></a>\n<a id="same"></a>\n')
        with self.assertRaisesRegex(ValueError, 'duplicate explicit anchor attribute'):
            CHECKER.markdown_anchors('<a id="first" id="second"></a>')
        self.assertEqual(
            CHECKER.markdown_anchors('```html\n<a id="same"></a>\n```\n<a id="same"></a>'),
            {'same'},
        )

    def test_anchor_attributes_in_examples_or_comments_are_not_targets(self):
        for text in (
            '`id="integration.bootstrap"`',
            'The old field was id="integration.bootstrap".',
            '`<a id="integration.bootstrap"></a>`',
            '<!-- <a id="integration.bootstrap"></a> -->',
            '<a title=\'id="integration.bootstrap"\'></a>',
        ):
            with self.subTest(text=text):
                self.assertNotIn('integration.bootstrap', CHECKER.markdown_anchors(text))
        self.assertIn(
            'integration.bootstrap',
            CHECKER.markdown_anchors('<a id="integration.bootstrap"></a>'),
        )
        self.assertNotIn(
            'acceptance-rules',
            CHECKER.markdown_anchors('<!--\n## Acceptance rules\n-->'),
        )

    def test_document_routes_follow_transitive_links_and_cycles(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs/sub').mkdir(parents=True)
            (root / 'README.md').write_text('[agents](AGENTS.md)')
            (root / 'AGENTS.md').write_text('[map](MAP.md) [memory](MEMORY.md)')
            (root / 'MEMORY.md').write_text('[root](README.md)')
            (root / 'MAP.md').write_text('[guide](docs/sub/Guide%20One.md#usage)')
            (root / 'docs/sub/Guide One.md').write_text('# Usage\n[root](../../README.md)')
            CHECKER.documentation_routes(root)

    def test_new_document_requires_both_reader_route_and_owner_map(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs/development').mkdir(parents=True)
            (root / 'README.md').write_text('[agents](AGENTS.md)')
            (root / 'AGENTS.md').write_text('[map](MAP.md) [memory](MEMORY.md)')
            (root / 'MAP.md').write_text('# Map\n')
            (root / 'MEMORY.md').write_text('# Memory\n')
            (root / 'docs/new.md').write_text('# New\n')
            with self.assertRaisesRegex(ValueError, 'unreachable.*docs/new.md'):
                CHECKER.documentation_routes(root)
            with (root / 'README.md').open('a') as output:
                output.write('\n[new](docs/new.md)')
            with self.assertRaisesRegex(ValueError, 'missing from MAP.*docs/new.md'):
                CHECKER.documentation_routes(root)
            (root / 'MAP.md').write_text('[owner](docs/new.md)')
            CHECKER.documentation_routes(root)

    def test_examples_and_remote_links_do_not_supply_a_document_route(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs/development').mkdir(parents=True)
            (root / 'README.md').write_text(
                '```md\n[agents](AGENTS.md)\n```\n[remote](https://example.org/AGENTS.md)'
            )
            for name in ('AGENTS.md', 'MAP.md', 'MEMORY.md'):
                (root / name).write_text('# Guide\n')
            with self.assertRaisesRegex(ValueError, 'unreachable.*AGENTS.md'):
                CHECKER.documentation_routes(root)

    def test_authored_docs_are_read_only(self):
        import shutil

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'project'
            shutil.copytree(
                ROOT, root, ignore=shutil.ignore_patterns('.git', 'build', '.cache', '__pycache__')
            )
            readme = root / 'README.md'
            authored = '# A directly edited introduction\n\n' + readme.read_text()
            readme.write_text(authored)
            report = CHECKER.check(root)
            self.assertEqual(readme.read_text(), authored)
            self.assertEqual(report, {'status': 'PASS_DOCUMENTS'})
            tests = root / 'docs/development/tests.md'
            # An editorial change must not require regenerating the document.
            with tests.open('a') as output:
                output.write('\nA human-maintained explanation.\n')
            CHECKER.check(root)
            with readme.open('a') as output:
                output.write('\n[broken](missing.md)\n')
            with self.assertRaisesRegex(ValueError, 'broken Markdown link'):
                CHECKER.check(root)

    def test_tool_index_covers_commands_and_nested_helpers(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'tools/helpers').mkdir(parents=True)
            (root / 'docs/development').mkdir(parents=True)
            (root / 'tools/run.py').write_text('')
            (root / 'tools/helpers/inputs.py').write_text('')
            guide = root / 'docs/development/tools.md'
            guide.write_text('[run](../../tools/run.py)\n')
            with self.assertRaisesRegex(ValueError, 'missing.*tools/helpers/inputs.py'):
                CHECKER.tool_documentation(root)
            guide.write_text('[run](../../tools/run.py)\n[inputs](../../tools/helpers/inputs.py)\n')
            CHECKER.tool_documentation(root)

    def test_notices_gpl_list_equals_the_spdx_declarations(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            notices = root / 'NOTICES.md'
            head = 'The following files declare `GPL-2.0-only`, as below.\n\n'
            notices.write_text(head + '- `kernel/a.c`\n- `kernel/b.h`\n\nNext paragraph.\n')
            CHECKER.validate_notices(root, ['kernel/b.h', 'kernel/a.c'])
            with self.assertRaisesRegex(ValueError, 'lacks kernel/cpu/c.c'):
                CHECKER.validate_notices(root, ['kernel/a.c', 'kernel/b.h', 'kernel/cpu/c.c'])
            with self.assertRaisesRegex(ValueError, 'without that SPDX line: kernel/b.h'):
                CHECKER.validate_notices(root, ['kernel/a.c'])
            notices.write_text(head + '- `kernel/b.h`\n- `kernel/a.c`\n')
            with self.assertRaisesRegex(ValueError, 'not sorted'):
                CHECKER.validate_notices(root, ['kernel/a.c', 'kernel/b.h'])
        self.assertTrue(CHECKER.GPL_ONLY.search('/* SPDX-License-Identifier: GPL-2.0-only */'))
        self.assertTrue(CHECKER.GPL_ONLY.search('// SPDX-License-Identifier: GPL-2.0-only'))
        self.assertFalse(
            CHECKER.GPL_ONLY.search('/* SPDX-License-Identifier: MIT OR GPL-2.0-only */')
        )
        self.assertFalse(
            CHECKER.GPL_ONLY.search(
                '// SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note'
            )
        )

    def test_no_patch_changes_a_file_of_ours(self):
        def change(name, lines='-old\n+new\n', stamp=''):
            return f'--- a/{name}{stamp}\n+++ b/{name}{stamp}\n@@ -1 +1 @@\n{lines}'

        mesa, linux = 'src/gallium/mesa/patches/a.patch', 'kernel/linux/6.1/a.patch'
        screen = 'src/gallium/mesa/poulsback/poulsback_screen.c'
        overlay, gma500 = 'src/gallium/drivers/poulsback/', 'drivers/gpu/drm/gma500/'
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # The builders themselves say where they put our files.
            for source in [
                *ROOT.glob('tools/*.py'),
                ROOT / 'packaging/tools/mesa.py',
                ROOT / 'kernel/linux/6.1/sources.lock.json',
            ]:
                copy = root / source.relative_to(ROOT)
                copy.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, copy)
            for name in ('Makefile', screen, 'kernel/engine/poulsback_a.c', mesa, linux):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text('')

            def judge(patch, text):
                (root / mesa).write_text(change('src/mesa/main/state.c'))
                (root / linux).write_text(change('Makefile') + change('drivers/gpu/drm/gem.c'))
                CHECKER.validate_patches(root)
                (root / patch).write_text('Description: a change.\n\n' + text)
                CHECKER.validate_patches(root)

            # a removed and an added line that look like one header each
            judge(mesa, change('src/mesa/main/a.c', f'--- a/{screen}\n+++ b/{screen}\n'))
            for patch, text, name in (
                (mesa, change(screen), screen),
                (mesa, change(overlay + 'new.c'), overlay + 'new.c'),
                (mesa, change('src/mesa/main/a.c') + change(overlay + 'uapi/a.h'), overlay),
                (mesa, change(screen).replace(f'+++ b/{screen}', '+++ /dev/null'), screen),
                (mesa, f'diff --git a/src/a.c b/{screen}\nrename from src/a.c\n', screen),
                (linux, change('Makefile') + change(gma500 + 'gem.c'), gma500 + 'gem.c'),
                (linux, change(gma500 + 'a.h', stamp='\t2026-01-01 00:00:00'), gma500 + 'a.h'),
                (linux, change('kernel/engine/poulsback_a.c'), 'kernel/engine/poulsback_a.c'),
            ):
                with self.subTest(patch=patch, name=name):
                    with self.assertRaisesRegex(ValueError, f'{patch} changes {name}'):
                        judge(patch, text)
            with self.assertRaisesRegex(ValueError, 'names no file: ' + mesa):
                judge(mesa, '')

    def test_docs_name_no_commit_hash(self):
        text = 'main `897ca1e8`\nregister `0x1d9c`, `0xdead0001`, 1600000 kHz\nAOSP `psb_video` `dfc4b4b`\n'
        self.assertEqual(CHECKER.commit_hashes('docs/a.md', text), ['docs/a.md:1: 897ca1e8'])
        self.assertEqual(CHECKER.commit_hashes('README.md', text), [])
        self.assertEqual(CHECKER.commit_hashes('docs/b.md', 'sha256 ' + 'ab12' * 16), [])

    def test_tool_index_rejects_deleted_links_and_example_only_coverage(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'tools').mkdir()
            (root / 'docs/development').mkdir(parents=True)
            tool = root / 'tools/run.py'
            tool.write_text('')
            guide = root / 'docs/development/tools.md'
            guide.write_text('```md\n[run](../../tools/run.py)\n```\n')
            with self.assertRaisesRegex(ValueError, 'missing.*tools/run.py'):
                CHECKER.tool_documentation(root)
            guide.write_text('[run](../../tools/run.py)\n')
            tool.unlink()
            with self.assertRaisesRegex(ValueError, 'broken Markdown link'):
                CHECKER.tool_documentation(root)

    def test_device_pages_are_exempt_from_map_but_validated_strictly(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs/devices/umpc').mkdir(parents=True)
            (root / 'docs/development').mkdir(parents=True)
            (root / 'docs/re').mkdir(parents=True)
            (root / 'README.md').write_text(
                '[agents](AGENTS.md) [devices](docs/devices/index.md)\n'
            )
            (root / 'AGENTS.md').write_text('[map](MAP.md) [memory](MEMORY.md)\n')
            (root / 'MEMORY.md').write_text('# Memory\n')
            (root / 'MAP.md').write_text(
                '[index](docs/devices/index.md) [metrics](docs/development/device-metrics.md) '
                '[template](docs/development/adding-a-device.md) [reg](docs/re/register.md) '
                '[sgx545](docs/re/register-sgx545.md)\n'
            )
            (root / 'docs/re/register.md').write_text('# Register\n\nHW-BOOT-001\n')
            (root / 'docs/re/register-sgx545.md').write_text('# SGX545\n\nHW-545-001\n')
            (root / 'docs/devices/index.md').write_text(
                '# Devices\n\n'
                '## Device catalog\n\n'
                '| Device | Page |\n'
                '| --- | --- |\n'
                '| Acme Board 1A | [Acme Board 1](umpc/acme-board-1.md) |\n'
                '| Acme Board 1B | [Acme Board 1](umpc/acme-board-1.md) |\n\n'
                '[metrics](../development/device-metrics.md) [template](../development/adding-a-device.md)\n'
            )
            (root / 'docs/development/device-metrics.md').write_text(
                '# Metrics\n\n'
                '| Metric ID | Section | Unit | Status | Command |\n'
                '| --- | --- | --- | --- | --- |\n'
                '| `gfx.3d.poulscube-timed` | Graphics | fps | active | probe |\n'
                '| `video.wc-read.sse2` | Video | MB/s | active | probe |\n'
            )
            valid_page = (
                '# Acme Board 1\n\n'
                '## Identity\n\n'
                '| Field | Value |\n'
                '| --- | --- |\n'
                '| Vendor | Acme |\n'
                '| Model | Board 1 |\n'
                '| Also sold as | — |\n'
                '| Platform | Poulsbo (GMA 500) |\n'
                '| CPU | Atom Z520 |\n'
                '| GPU PCI ID | `8086:8108` |\n'
                '| Subsystem ID | `1234:5678` |\n'
                '| Memory | 1 GiB DDR2 |\n'
                '| Panel and outputs | 1280×800 LVDS |\n'
                '| Storage | PATA |\n'
                '| Radios and peripherals | Wi-Fi |\n'
                '| Firmware | BIOS 1.0 |\n\n'
                '## Observed variants\n\n'
                '| Variant | CPU | Notes |\n'
                '| --- | --- | --- |\n'
                '| `B1-A` | Atom Z520 | Base |\n\n'
                '## Boot and setup\n\nNone.\n\n'
                '## Support status\n\nOK.\n\n'
                '## Display\n\nNot yet measured.\n\n'
                '## Graphics\n\nNot yet measured.\n\n'
                '## Video\n\n'
                '| Metric ID | Variant | Value | Unit | OS / stack | Conditions '
                '| Version / Commit | Notes |\n'
                '| --- | --- | --- | --- | --- | --- | --- | --- |\n'
                '| `video.wc-read.sse2` | `B1-A` | `98` | MB/s | Debian 12 '
                '| `a=1, b=2` | `0.20261217.39941-1~deb12u1` | N=7 \\| median |\n\n'
                '## Sleep and power\n\nNot yet measured.\n\n'
                '## Quirks\n\nNo known quirks.\n\n'
                '## Verification\n\nHW-BOOT-001, HW-545-001.\n'
            )
            (root / 'docs/devices/umpc/acme-board-1.md').write_text(valid_page)
            (root / 'docs/development/adding-a-device.md').write_text(
                '# Template\n\n```markdown\n' + valid_page + '```\n'
            )
            (root / 'mkdocs.yml').write_text(
                'site_name: Poulsback\n'
                'nav:\n'
                '  - Devices:\n'
                '      - Overview: devices/index.md\n'
                '      - Acme Board 1: devices/umpc/acme-board-1.md\n'
            )
            CHECKER.documentation_routes(root)
            CHECKER.validate_devices(root)

            bad_pages = (
                (valid_page.replace('`B1-A` | `98`', '`UNKNOWN` | `98`'), 'unknown Variant'),
                (valid_page.replace('`a=1, b=2`', '`z=1, a=2`'), 'unique sorted key=value'),
                (valid_page.replace('`98`', '`98 / 100`'), 'non-numeric Value'),
                (valid_page.replace('HW-BOOT-001', 'HW-FAKE-999'), 'unknown hardware claim'),
                (valid_page.replace('MB/s', 'fps'), 'unit mismatch'),
                (
                    valid_page.replace('`video.wc-read.sse2`', '`gfx.3d.poulscube-timed`'),
                    'belongs in Graphics, not Video',
                ),
                (
                    valid_page.replace('Version / Commit', 'Commit'),
                    'malformed measurement table header',
                ),
                (
                    valid_page.replace(
                        '## Sleep and power',
                        '| Metric ID | Variant | Value | Unit | OS / stack | Conditions '
                        '| Version / Commit | Notes |\n'
                        '| --- | --- | --- | --- | --- | --- | --- | --- |\n'
                        '| `video.wc-read.sse2` | `B1-A` | `99` | MB/s | `Debian 12` '
                        '| `a=1,b=2` | `v0.1.0` | dup |\n\n## Sleep and power',
                    ),
                    'duplicate measurement key',
                ),
                (
                    valid_page.replace('`0.20261217.39941-1~deb12u1`', '`fc5e4f04`'),
                    'invalid Version / Commit',
                ),
            )
            for mutated, error in bad_pages:
                (root / 'docs/devices/umpc/acme-board-1.md').write_text(mutated)
                with self.subTest(error=error), self.assertRaisesRegex(ValueError, error):
                    CHECKER.validate_devices(root)

            # A page outside a form factor directory fails.
            stray = root / 'docs/devices/acme-board-1.md'
            stray.write_text(valid_page)
            with self.assertRaisesRegex(ValueError, 'must be in docs/devices/<form factor>/'):
                CHECKER.validate_devices(root)
            stray.unlink()

            # Duplicate or empty Device catalog rows fail.
            (root / 'docs/devices/umpc/acme-board-1.md').write_text(valid_page)
            (root / 'docs/devices/index.md').write_text(
                '# Devices\n\n'
                '## Device catalog\n\n'
                '| Device | Page |\n'
                '| --- | --- |\n'
                '| Acme Board 1A | [Acme Board 1](umpc/acme-board-1.md) |\n'
                '| Acme Board 1A | [Acme Board 1](umpc/acme-board-1.md) |\n\n'
                '[metrics](../development/device-metrics.md) [template](../development/adding-a-device.md)\n'
            )
            with self.assertRaisesRegex(ValueError, 'duplicate device row'):
                CHECKER.validate_devices(root)
            (root / 'docs/devices/index.md').write_text(
                '# Devices\n\n'
                '## Device catalog\n\n'
                '| Device | Page |\n'
                '| --- | --- |\n'
                '|  | [Acme Board 1](umpc/acme-board-1.md) |\n\n'
                '[metrics](../development/device-metrics.md) [template](../development/adding-a-device.md)\n'
            )
            with self.assertRaisesRegex(ValueError, 'empty Device cell'):
                CHECKER.validate_devices(root)

            # Unsorted catalog and mkdocs nav fail.
            (root / 'docs/devices/umpc/acme-board-0.md').write_text(valid_page)
            (root / 'docs/devices/index.md').write_text(
                '# Devices\n\n'
                '## Device catalog\n\n'
                '| Device | Page |\n'
                '| --- | --- |\n'
                '| Acme Board 1 | [Acme Board 1](umpc/acme-board-1.md) |\n'
                '| Acme Board 0 | [Acme Board 0](umpc/acme-board-0.md) |\n\n'
                '[metrics](../development/device-metrics.md) [template](../development/adding-a-device.md)\n'
            )
            with self.assertRaisesRegex(ValueError, 'Device catalog must be sorted'):
                CHECKER.validate_devices(root)
            (root / 'docs/devices/index.md').write_text(
                '# Devices\n\n'
                '## Device catalog\n\n'
                '| Device | Page |\n'
                '| --- | --- |\n'
                '| Acme Board 0 | [Acme Board 0](umpc/acme-board-0.md) |\n'
                '| Acme Board 1 | [Acme Board 1](umpc/acme-board-1.md) |\n\n'
                '[metrics](../development/device-metrics.md) [template](../development/adding-a-device.md)\n'
            )
            (root / 'mkdocs.yml').write_text(
                'site_name: Poulsback\n'
                'nav:\n'
                '  - Devices:\n'
                '      - Overview: devices/index.md\n'
                '      - Acme Board 1: devices/umpc/acme-board-1.md\n'
                '      - Acme Board 0: devices/umpc/acme-board-0.md\n'
            )
            with self.assertRaisesRegex(ValueError, 'entries must be sorted by page path'):
                CHECKER.validate_devices(root)


if __name__ == '__main__':
    unittest.main()
