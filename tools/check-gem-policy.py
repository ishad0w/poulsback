#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Execute the exact compiled Linux GEM entrypoint bodies with CPU policy mocks."""

import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from build_targets import I686_CPU_FLAGS  # noqa: E402
from kernel_fixture import item, pin  # noqa: E402


def extract(raw, name):
    """The one int or void function NAME of the compiled stage's RAW source."""
    pattern = r'(?:static\s+)?(?:int|void)\s+' + re.escape(name) + r'\s*\([^;{}]*\)\s*\{'
    return item(raw.decode('utf-8'), pattern, name).encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if platform.machine() != 'i686':
        parser.error("native i386 VM required")
    build = args.kernel_build.resolve(strict=True)
    output = args.output.absolute()
    if (
        output.exists()
        or output.parent.resolve() != output.parent
        or output.is_relative_to(ROOT)
        or output.is_relative_to(build)
    ):
        parser.error("new output beneath a canonical parent outside source/build required")
    report = json.loads((build / 'report.json').read_text())
    if (
        report['status'] != 'PASS_COMPILE_ONLY_REQUALIFICATION_REQUIRED'
        or 'physical/poulsback.ko' not in report['modules']
    ):
        raise ValueError("fresh successful physical compilation required; never load module")
    stage = build / 'physical'
    for name in ('gem.c', 'gem.h', 'power.c', 'poulsback_gem_hold.inc'):
        if pin(stage / name) != report['staged_sources'][name]:
            raise ValueError("compiled stage differs: " + name)
    if pin(ROOT / 'kernel/integration/poulsback_gem_hold.inc') != pin(
        stage / 'poulsback_gem_hold.inc'
    ):
        raise ValueError("current HOLD policy differs from compiled stage")
    if pin(ROOT / 'kernel/linux/6.1.193/gma500.patch') != report['integration_patch']:
        raise ValueError("current integration patch differs from compiled stage")
    output.mkdir()
    raw = (stage / 'gem.c').read_bytes()
    extracted = b'/* Exact compiled-stage production bodies; CPU mocks only. */\n'
    power = (stage / 'power.c').read_bytes()
    for name in ('gma_display_get', 'gma_display_put', 'gma_display_bind', 'gma_display_unbind'):
        extracted += extract(power, name)
    for name in (
        'psb_gem_pin_for',
        'psb_gem_pin',
        'psb_gem_unpin_for',
        'psb_gem_unpin',
        'psb_gem_free_object',
    ):
        extracted += extract(raw, name)
    (output / 'gem-entrypoints.inc').write_bytes(extracted)
    (output / 'poulsback_gem_hold.inc').write_bytes((stage / 'poulsback_gem_hold.inc').read_bytes())
    (output / 'drm').mkdir()
    (output / 'drm/drm_drv.h').write_text('/* Explicit CPU policy mocks supply the types. */\n')
    inputs = {
        str(path): pin(path)
        for path in (
            Path(__file__),
            ROOT / 'tools/kernel_fixture.py',
            ROOT / 'tests/kernel/test_legacy_gem.c',
            ROOT / 'kernel/linux/6.1.193/gma500.patch',
            ROOT / 'kernel/integration/poulsback_gem_hold.inc',
            build / 'report.json',
            stage / 'gem.c',
            stage / 'gem.h',
            stage / 'power.c',
            stage / 'poulsback_gem_hold.inc',
        )
    }
    result = {
        'schema': 'poulsback-legacy-gem-policy-v1',
        'state': 'RUNNING',
        'inputs': inputs,
        'compiled_functions_sha256': hashlib.sha256(extracted).hexdigest(),
        'commands': [],
        'hardware_accessed': False,
        'kernel_module_loaded': False,
        'scope': 'EXACT_COMPILED_PRODUCTION_BODIES_CPU_MOCK_REF_CACHE_LIFETIME_ONLY',
    }
    try:
        for flavor, extra in (
            ('strict', []),
            ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
        ):
            binary = output / flavor
            commands = [
                (
                    'compile-' + flavor,
                    [
                        'gcc',
                        '-std=gnu11',
                        '-O2',
                        *I686_CPU_FLAGS,
                        '-Wall',
                        '-Wextra',
                        '-Werror',
                        *extra,
                        '-I' + str(output),
                        '-I' + str(ROOT / 'kernel/debug'),
                        str(ROOT / 'tests/kernel/test_legacy_gem.c'),
                        '-o',
                        str(binary),
                    ],
                ),
                ('run-' + flavor, [str(binary)]),
            ]
            for label, argv in commands:
                done = subprocess.run(argv, capture_output=True)
                (output / (label + '.stdout.original')).write_bytes(done.stdout)
                (output / (label + '.stderr.original')).write_bytes(done.stderr)
                result['commands'].append(
                    {'label': label, 'argv': argv, 'returncode': done.returncode}
                )
                if done.returncode:
                    raise RuntimeError(label + ': ' + done.stderr.decode(errors='replace'))
        for name, expected in inputs.items():
            if pin(Path(name)) != expected:
                raise ValueError('source/stage changed during policy checks: ' + name)
        result['state'] = 'PASS_COMPILED_GEM_POLICY_CPU_ONLY'
    except Exception as error:
        result['state'] = 'REFUSED'
        result['error'] = str(error)
        raise
    finally:
        (output / 'report.json').write_text(json.dumps(result, sort_keys=True, indent=2) + '\n')
    print(json.dumps({'state': result['state'], 'hardware_accessed': False}))


if __name__ == '__main__':
    main()
