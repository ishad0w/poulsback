#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Pull request titles and labels (CONTRIBUTING.md#pull-request-titles), from .github/areas.json.

`check` judges a title against the paths a branch changes, before the pull request is opened.
`ci` does the same for the pull request of a GitHub event and sets its labels
(.github/workflows/pr-title.yml). `labels` creates or updates a repository's labels."""

import argparse
from fnmatch import fnmatchcase
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
CONFIG = json.loads((ROOT / '.github/areas.json').read_text(encoding='utf-8'))
AREAS, SGX, TYPES = CONFIG['areas'], CONFIG['sgx'], CONFIG['types']
KINDS = {'area': AREAS, 'sgx': SGX, 'type': TYPES}
TITLE = re.compile(r'(?P<type>[a-z]+)(?:\((?P<area>[a-z]+)\))?: \S.*')
# Documentation and tests follow the code they belong to: alone they are an area of their own, and
# their titles may name their subject instead, or nothing.
FOLLOWERS = {'docs', 'devices', 'tests'}
SUBJECT_TYPES = {'docs', 'test'}


def path_areas(path, areas=AREAS):
    """The AREAS with the longest entry that names PATH, a pattern of it or a directory above it."""
    best, found = 0, set()
    for area, entry in areas.items():
        for prefix in entry['paths']:
            if not fnmatchcase(path, prefix + '*' if prefix.endswith('/') else prefix):
                continue
            if len(prefix) > best:
                best, found = len(prefix), set()
            if len(prefix) == best:
                found.add(area)
    return found


def touched(paths, areas=AREAS):
    return set().union(*(path_areas(path, areas) for path in paths))


def labels(title, paths):
    areas = touched(paths)
    areas = areas - FOLLOWERS or areas
    match = TITLE.fullmatch(title)
    # Most changes for one core are in files that serve both: there only the title can name it.
    named = {core for core in SGX if re.search(rf'\bsgx{core}\b', title, re.I)}
    wanted = {'sgx:' + core for core in touched(paths, SGX) | named}
    if match:
        if match['area'] in AREAS and (
            match['type'] in SUBJECT_TYPES or match['area'] in touched(paths)
        ):
            areas = areas | {match['area']}
        if match['type'] in TYPES:
            wanted.add('type:' + match['type'])
    return wanted | {'area:' + area for area in areas}


def problem(title, paths):
    """What is wrong with TITLE for a change of PATHS, or None."""
    match = TITLE.fullmatch(title)
    if not match:
        return 'the title is not of the form type(area): summary'
    if match['type'] not in TYPES:
        return f'{match["type"]!r} is no type; use one of {", ".join(TYPES)}'
    if match['area'] is None:
        if match['type'] in SUBJECT_TYPES:
            return None
        return f'a {match["type"]} title names its area: {match["type"]}(area): summary'
    if match['area'] not in AREAS:
        return f'{match["area"]!r} is no area; use one of {", ".join(AREAS)}'
    areas = touched(paths)
    if match['type'] not in SUBJECT_TYPES and match['area'] not in areas:
        return f'nothing in {match["area"]} changes; this change touches {", ".join(sorted(areas))}'
    return None


def suggestion(title, paths):
    """A title of the right form: the area most paths are in, and the type where it is certain."""
    summary = re.sub(r'^[\w(][\w/, ()+!-]{0,30}: *', '', title).strip() or 'summary'
    areas = touched(paths)
    if areas == {'docs'}:
        return f'docs: {summary}'
    if areas and areas <= {'docs', 'devices'}:
        return f'docs(devices): {summary}'
    if areas and areas <= FOLLOWERS:
        return f'test: {summary}'
    match = re.match(r'\s*([a-z]+)\s*[(:!]', title, re.I)
    kind = match[1].lower() if match and match[1].lower() in TYPES else 'type'
    candidates = areas - FOLLOWERS - {'tools'} or areas - FOLLOWERS
    counts = {area: 0 for area in AREAS if area in candidates}
    for path in paths:
        for area in path_areas(path) & counts.keys():
            counts[area] += 1
    return f'{kind}({max(counts, key=counts.get, default="area")}): {summary}'


def message(title, paths):
    found = problem(title, paths)
    return found and (
        f'{found}. Suggested: "{suggestion(title, paths)}" (types: {", ".join(TYPES)}). '
        'See CONTRIBUTING.md#pull-request-titles'
    )


def changed(base):
    raw = subprocess.check_output(
        ['git', 'diff', '--name-only', '--no-renames', '-z', f'{base}...HEAD'], cwd=ROOT
    )
    return [os.fsdecode(name) for name in raw.split(b'\0') if name]


def gh(*arguments):
    return subprocess.run(['gh', *arguments], check=True, capture_output=True, text=True).stdout


def set_labels(repository, number, wanted):
    """Make the area:, sgx: and type: labels of the pull request WANTED; others are left alone."""
    issue = f'repos/{repository}/issues/{number}/labels'
    present = set(gh('api', '--paginate', issue, '--jq', '.[].name').splitlines())
    derived = {name for name in present if name.startswith(tuple(kind + ':' for kind in KINDS))}
    for name in sorted(derived - wanted):
        gh('api', '--method', 'DELETE', f'{issue}/{quote(name, safe="")}')
    if wanted - present:
        fields = [item for name in sorted(wanted - present) for item in ('-f', f'labels[]={name}')]
        gh('api', '--method', 'POST', issue, *fields)


def annotate(level, title, text):
    escaped = text.replace('%', '%25').replace('\r', '%0D').replace('\n', '%0A')
    print(f'::{level} title={title}::{escaped}')


def ci(event):
    """Judge the title of the event's pull request, then label it. A contributor's title only gets
    advice, and labels that GitHub refuses are no fault of the title."""
    request, repository = event['pull_request'], event['repository']['full_name']
    number, title = request['number'], request['title']
    files = f'repos/{repository}/pulls/{number}/files'
    names = '.[] | .filename, (.previous_filename // empty)'
    paths = gh('api', '--paginate', files, '--jq', names).splitlines()
    found = message(title, paths)
    ours = (request['head']['repo'] or {}).get('full_name') == repository
    if found:
        annotate('error' if ours else 'notice', 'Pull request title', found)
    try:
        set_labels(repository, number, labels(title, paths))
    except subprocess.CalledProcessError as error:
        annotate('warning', 'Pull request labels', f'not set: {error.stderr or error}')
    return 1 if found and ours else 0


def create_labels(repository):
    for kind, entries in KINDS.items():
        for name, entry in entries.items():
            gh(
                'label', 'create', f'{kind}:{name}', '--repo', repository, '--force',
                '--color', entry['color'], '--description', entry['description'],
            )  # fmt: skip


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    check = commands.add_parser('check', help='judge a title against the changed paths')
    check.add_argument('title')
    check.add_argument('--base', default='origin/main', help='the branch to merge into')
    commands.add_parser('ci', help='label and judge the pull request of GITHUB_EVENT_PATH')
    create = commands.add_parser('labels', help='create or update the labels of a repository')
    create.add_argument('repository', help='OWNER/NAME')
    args = parser.parse_args()
    if args.command == 'ci':
        return ci(json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text(encoding='utf-8')))
    if args.command == 'labels':
        create_labels(args.repository)
        return 0
    paths = changed(args.base)
    found = message(args.title, paths)
    if found:
        print(f'pr-title: {found}', file=sys.stderr)
        return 1
    print('Labels: ' + ', '.join(sorted(labels(args.title, paths))))
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except subprocess.CalledProcessError as error:
        raise SystemExit(f'pr-title: {error}\n{error.stderr or ""}') from error
