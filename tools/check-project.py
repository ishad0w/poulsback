#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Check the documentation, device pages, patches and public text without touching hardware."""

import argparse
from fnmatch import fnmatchcase
from html.parser import HTMLParser
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import sys
import unicodedata
from urllib.parse import unquote, urlsplit


def require(condition, message):
    if not condition:
        raise ValueError(message)


def ordinary(root, relative):
    current = root
    for part in PurePosixPath(relative).parts:
        current /= part
        require(not current.is_symlink(), 'symlink in project input')
    require(current.is_file(), 'missing ordinary project file: ' + relative)
    return current


def scan_text(relative, text):
    # Reject developer-specific paths and credential material in text inputs.
    require(
        not re.search(r'/(?:home|Users)/[A-Za-z0-9_.-]+/', text),
        'developer absolute path in ' + relative,
    )
    require(
        not re.search(r'-----BEGIN (?:OPENSSH |RSA |EC |DSA )?PRIVATE KEY-----', text),
        'private key in ' + relative,
    )
    require(
        not re.search(r'\b(?:gh[pousr]_[A-Za-z0-9]{25,}|github_pat_[A-Za-z0-9_]{25,})\b', text),
        'credential token in ' + relative,
    )
    require(
        # A GitHub Actions expression (${{ github.token }}) names a credential, not its value.
        not re.search(
            r'(?im)^\s*(?:password|passwd|secret|token)\s*[:=]\s*["\']?(?!\$\{\{)[^\s"\']+', text
        ),
        'literal credential assignment in ' + relative,
    )


def markdown_prose(text):
    """Exclude fenced examples and HTML comments from document checks."""
    result, fence = [], None
    for line in text.splitlines():
        marker = re.match(r'^ {0,3}(`{3,}|~{3,})', line)
        if marker:
            value = marker[1]
            if fence is None:
                fence = value
            elif value[0] == fence[0] and len(value) >= len(fence):
                fence = None
            continue
        if fence is None:
            result.append(line)
    return re.sub(r'<!--.*?-->', '', '\n'.join(result), flags=re.S)


def markdown_anchors(text):
    """GitHub-style ATX heading anchors, including duplicate suffixes."""
    prose = markdown_prose(text)
    html = re.sub(r'(`+).*?\1(?!`)', '', prose, flags=re.S)
    explicit = []

    class AnchorParser(HTMLParser):
        def handle_starttag(self, tag, attrs):
            if tag != 'a':
                return
            names = [name for name, _ in attrs if name in ('id', 'name')]
            require(len(names) == len(set(names)), 'duplicate explicit anchor attribute')
            explicit.extend(value for name, value in attrs if name in names and value)

    AnchorParser().feed(html)
    require(len(explicit) == len(set(explicit)), 'duplicate explicit Markdown anchor')
    anchors = set(explicit)
    for heading in re.findall(r'^ {0,3}#{1,6}\s+(.+?)\s*#*\s*$', prose, re.M):
        heading = re.sub(r'\[([^\]]+)\]\([^)]*\)', r'\1', heading)
        heading = re.sub(r'<[^>]+>', '', heading).lower()
        slug = ''.join(
            c for c in heading if c in ' -_' or unicodedata.category(c)[0] in 'LN'
        ).replace(' ', '-')
        anchor, suffix = slug, 0
        while anchor in anchors:
            suffix += 1
            anchor = slug + '-' + str(suffix)
        anchors.add(anchor)
    return anchors


def markdown_targets(text):
    prose = markdown_prose(text)
    targets = re.findall(r'!?\[[^\]]*\]\(([^\n]+?)\)', prose)

    class LinkParser(HTMLParser):
        def handle_starttag(self, tag, attrs):
            attribute = {'a': 'href', 'img': 'src'}.get(tag)
            if attribute:
                targets.extend(value for name, value in attrs if name == attribute and value)

    LinkParser().feed(re.sub(r'(`+).*?\1(?!`)', '', prose, flags=re.S))
    for target in targets:
        target = target.strip()
        if target.startswith('<') and target.endswith('>'):
            target = target[1:-1]
        target = target.split(' "', 1)[0]
        yield target, urlsplit(target)


def markdown_links(root, relative, text):
    for target, parsed in markdown_targets(text):
        if parsed.scheme or parsed.netloc:
            require(
                parsed.scheme in ('http', 'https', 'mailto'),
                'unsupported Markdown URL scheme in ' + relative,
            )
            continue
        value = unquote(parsed.path)
        require(not Path(value).is_absolute(), 'absolute local Markdown link in ' + relative)
        destination = (root / relative).parent / value if value else root / relative
        resolved = destination.resolve()
        require(resolved.is_relative_to(root.resolve()), 'escaping Markdown link in ' + relative)
        require(destination.exists(), 'broken Markdown link in ' + relative + ': ' + target)
        if parsed.fragment and destination.suffix.lower() == '.md':
            contents = text if not value else destination.read_text(encoding='utf-8')
            require(
                unquote(parsed.fragment) in markdown_anchors(contents),
                'broken Markdown anchor in ' + relative + ': ' + target,
            )


DEVICE_INDEX = 'docs/devices/index.md'
DEVICE_METRICS = 'docs/development/device-metrics.md'
DEVICE_TEMPLATE = 'docs/development/adding-a-device.md'
DEVICE_SECTIONS = (
    'Identity',
    'Observed variants',
    'Boot and setup',
    'Support status',
    'Display',
    'Graphics',
    'Video',
    'Sleep and power',
    'Quirks',
    'Verification',
)
DEVICE_IDENTITY_FIELDS = (
    'Vendor',
    'Model',
    'Also sold as',
    'Platform',
    'CPU',
    'GPU PCI ID',
    'Subsystem ID',
    'Memory',
    'Panel and outputs',
    'Storage',
    'Radios and peripherals',
    'Firmware',
)
DEVICE_MEASUREMENT_COLUMNS = (
    'Metric ID',
    'Variant',
    'Value',
    'Unit',
    'OS / stack',
    'Conditions',
    'Version / Commit',
    'Notes',
)
DEVICE_MEASUREMENT_SECTIONS = {
    'Display': ('display.',),
    'Graphics': ('gfx.',),
    'Video': ('video.',),
    'Sleep and power': ('sleep.', 'power.'),
}
DEVICE_SLUG_RE = re.compile(r'^[a-z0-9]+(?:-[a-z0-9]+)*$')
DEVICE_VALUE_RE = re.compile(r'^(?:—|\d+(?:\.\d+)?)$')
DEVICE_COND_TOKEN_RE = re.compile(r'^([a-z0-9-]+)=([A-Za-z0-9._+/-]+)$')
DEVICE_VERSION_RE = re.compile(r'^(?:—|(?:v)?\d+\.\d+\.\d+(?:[.+~-][0-9A-Za-z]+)*)$')
DEVICE_HW_CLAIM_RE = re.compile(r'\bHW-[A-Z0-9]+-[A-Z0-9]+\b')
TABLE_SEP_RE = re.compile(r'^\s*\|?(?:\s*:?-+:?\s*\|)+\s*:?-+:?\s*\|?\s*$')


def documentation_routes(root):
    """Require readable routes to guides and a map entry for each docs owner."""
    root = root.resolve()

    def links(relative):
        text = ordinary(root, relative).read_text(encoding='utf-8')
        markdown_links(root, relative, text)
        result = set()
        for _, parsed in markdown_targets(text):
            if parsed.scheme or parsed.netloc:
                continue
            destination = ((root / relative).parent / unquote(parsed.path)).resolve()
            if parsed.path and destination.suffix == '.md':
                result.add(destination.relative_to(root).as_posix())
        return result

    guides = {p.relative_to(root).as_posix() for p in (root / 'docs').rglob('*.md')}
    visited, pending = set(), {'README.md'}
    while pending:
        relative = pending.pop()
        visited.add(relative)
        pending.update(links(relative) - visited)
    required = guides | {'AGENTS.md', 'MAP.md', 'MEMORY.md'}
    require(
        not required - visited,
        'documents unreachable from README: ' + ', '.join(sorted(required - visited)),
    )
    device_pages = {p for p in guides if p.startswith('docs/devices/') and p != DEVICE_INDEX}
    missing = (guides - device_pages) - links('MAP.md')
    require(not missing, 'documents missing from MAP: ' + ', '.join(sorted(missing)))


# The one symlink a project may hold: the root CLAUDE.md, pointing at AGENTS.md.
AGENT_ALIAS = Path('CLAUDE.md')


def project_files(root):
    # Portable source selection also works in release archives without .git.
    # Root outputs mirror .gitignore; a source directory named build is valid.
    root_outputs = {'.git', 'build', 'out', '.local', '.ruff_cache', '.cache'}
    generated = (
        '*.pyc',
        '*.o',
        '*.a',
        '*.so',
        '*.ko',
        '*.mod.c',
        '*.cmd',
        'Module.symvers',
        'modules.order',
        'compile_commands.json',
    )

    def omitted(relative):
        return (
            '__pycache__' in relative.parts
            or relative.parts[0] in root_outputs
            or len(relative.parts) == 1
            and (relative.name == '.env' or relative.name.startswith('.env.'))
            or any(fnmatchcase(relative.name, pattern) for pattern in generated)
        )

    def traversal_error(error):
        raise error

    selected = []
    for directory, directories, filenames in os.walk(
        root, topdown=True, onerror=traversal_error, followlinks=False
    ):
        parent = Path(directory)
        directories[:] = sorted(
            name for name in directories if not omitted((parent / name).relative_to(root))
        )
        for name in directories:
            require(not (parent / name).is_symlink(), 'symlinked project content')
        for name in filenames:
            path = parent / name
            relative = path.relative_to(root)
            if omitted(relative):
                continue
            if relative == AGENT_ALIAS and path.is_symlink() and os.readlink(path) == 'AGENTS.md':
                continue  # Claude Code's name for the agent guide; AGENTS.md is scanned itself
            require(not path.is_symlink(), 'symlinked project content')
            if path.is_file():
                selected.append((path, relative.as_posix()))
    yield from sorted(selected)


def tool_documentation(root):
    """Every maintained tool, including imported helpers, needs a reader route."""
    root = root.resolve()
    guide = 'docs/development/tools.md'
    text = ordinary(root, guide).read_text(encoding='utf-8')
    markdown_links(root, guide, text)
    linked = set()
    for _, parsed in markdown_targets(text):
        if parsed.scheme or parsed.netloc or not parsed.path:
            continue
        destination = (root / guide).parent / unquote(parsed.path)
        linked.add(destination.resolve().relative_to(root).as_posix())
    tools = {p.relative_to(root).as_posix() for p in (root / 'tools').rglob('*.py')}
    missing = tools - linked
    require(
        not missing,
        'tools missing from docs/development/tools.md: ' + ', '.join(sorted(missing)),
    )


# QC-stale: names a comment or document gives that nothing in the tree defines.
OWN_NAME = re.compile(
    r'\b(?:DRM_IOCTL_POULSBACK|DRM_POULSBACK|POULSBACK|SGX(?:535|545)?|poulsback|sgx(?:535|545)?)_\w*'
)
COMMENT_CALL = re.compile(r'\b([a-z][a-z0-9]*_[a-z0-9_]+)\(')
CODE_PATH = re.compile(
    r'`((?:kernel|tools|tests|include|spec|support|docs|src/(?:compiler|raster|gallium|video|xorg))'
    r'/[\w./-]+)`'
)
C_TEXT = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\\n]|\\.)*\'', re.S)
SCRIPT_SUFFIXES = {'.py', '.sh', '.build', '.mk', ''}


def quality_module(root):
    spec = importlib.util.spec_from_file_location('poulsback_quality', root / 'tools/quality.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def stale_names(root):
    """Hits {path:name or path:path: (1, detail)} of QC-stale.

    See docs/development/tests.md#quality-gates.
    """
    known, texts = set(), []
    for path, relative in project_files(root):
        if relative.startswith('benchmark/'):
            continue
        known.update((path.name, path.stem))
        try:
            text = path.read_text(encoding='utf-8')
        except UnicodeDecodeError:
            continue
        if path.suffix in ('.c', '.h', '.inc', '.cpp'):
            comments = []

            def code(match):
                value = match.group()
                if value.startswith(('//', '/*')):
                    comments.append(value)
                    return '\n' * value.count('\n')
                return value

            known.update(re.findall(r'\w+', C_TEXT.sub(code, text)))
            texts.append((relative, '\n'.join(comments), 'c'))
        elif path.suffix in ('.md', '.json', '.txt') and relative != 'quality-debts.txt':
            texts.append((relative, text, 'document'))
        elif path.suffix in SCRIPT_SUFFIXES or path.name == 'Makefile':
            lines = [re.sub(r'(?:^|\s)#.*$', '', line) for line in text.splitlines()]
            known.update(re.findall(r'\w+', '\n'.join(lines)))
            texts.append((relative, '\n'.join(re.findall(r'#.*$', text, re.M)), 'script'))
    hits = {}
    for relative, text, kind in texts:
        names = set(OWN_NAME.findall(text))
        if kind == 'c':
            names.update(COMMENT_CALL.findall(text))
        for name in names:
            if name in known or name.endswith('_') and any(k.startswith(name) for k in known):
                continue
            hits[f'{relative}:{name}'] = (1, 'names no symbol, string or file in the tree')
        if kind == 'document' and not relative.startswith('docs/re/'):
            for target in CODE_PATH.findall(text):
                target = target.rstrip('.,:;')
                if not any(c in target for c in '*{<') and not (root / target).exists():
                    hits[f'{relative}:{target}'] = (1, 'names a path that does not exist')
    return hits


def _strip_cell(value):
    text = value.strip()
    if len(text) >= 2 and text.startswith('`') and text.endswith('`'):
        text = text[1:-1].strip()
    if len(text) >= 4 and text.startswith('**') and text.endswith('**'):
        text = text[2:-2].strip()
    return text


def _table_cells(line):
    stripped = line.strip()
    if stripped.startswith('|'):
        stripped = stripped[1:]
    if stripped.endswith('|') and not stripped.endswith(r'\|'):
        stripped = stripped[:-1]
    return [cell.strip() for cell in re.split(r'(?<!\\)\|', stripped)]


def _markdown_tables(text):
    """Extract GitHub-flavored Markdown tables from prose (outside fences/comments)."""
    lines = markdown_prose(text).splitlines()
    tables, index = [], 0
    while index + 1 < len(lines):
        if '|' in lines[index] and TABLE_SEP_RE.match(lines[index + 1]):
            headers = _table_cells(lines[index])
            rows = []
            index += 2
            while index < len(lines) and '|' in lines[index] and lines[index].strip():
                rows.append(_table_cells(lines[index]))
                index += 1
            tables.append((headers, rows))
            continue
        index += 1
    return tables


def _split_h2_sections(text):
    """Split Markdown prose into (heading, body) pairs for all level-2 headings."""
    sections, current, body = [], None, []
    for line in markdown_prose(text).splitlines():
        match = re.match(r'^##\s+(.+?)\s*#*\s*$', line)
        if match:
            if current is not None:
                sections.append((current, '\n'.join(body)))
            current, body = match.group(1), []
        elif current is not None:
            body.append(line)
    if current is not None:
        sections.append((current, '\n'.join(body)))
    return sections


def _device_metrics(root):
    text = ordinary(root, 'docs/development/device-metrics.md').read_text(encoding='utf-8')
    metrics = {}
    for headers, rows in _markdown_tables(text):
        if headers[:4] != ['Metric ID', 'Section', 'Unit', 'Status']:
            continue
        for row in rows:
            require(len(row) >= 4, 'short row in docs/development/device-metrics.md')
            metric_id = _strip_cell(row[0])
            section = row[1].strip()
            unit = _strip_cell(row[2])
            status = _strip_cell(row[3])
            require(metric_id and metric_id not in metrics, 'duplicate metric ID: ' + metric_id)
            require(
                section in DEVICE_MEASUREMENT_SECTIONS,
                'unknown metric section in docs/development/device-metrics.md: ' + section,
            )
            require(
                metric_id.startswith(DEVICE_MEASUREMENT_SECTIONS[section]),
                f'metric ID prefix mismatch for {metric_id} in section {section}',
            )
            require(bool(unit), 'empty unit for metric ID: ' + metric_id)
            require(
                status in {'active', 'deprecated'},
                f'invalid status for metric {metric_id}: {status}',
            )
            metrics[metric_id] = dict(section=section, unit=unit, status=status)
    require(bool(metrics), 'no metrics defined in docs/development/device-metrics.md')
    return metrics


def _mkdocs_device_nav(root):
    """Extract all devices/*.md paths under nav -> Devices in mkdocs.yml without PyYAML."""
    lines = ordinary(root, 'mkdocs.yml').read_text(encoding='utf-8').splitlines()
    in_nav, devices_indent, pages = False, None, []
    for raw in lines:
        stripped = raw.strip()
        if not stripped or stripped.startswith('#'):
            continue
        indent = len(raw) - len(raw.lstrip(' '))
        if not in_nav:
            if indent == 0 and stripped == 'nav:':
                in_nav = True
            continue
        if indent == 0:
            break
        if devices_indent is None:
            if re.match(r'^-\s+Devices:\s*$', stripped):
                devices_indent = indent
            continue
        if indent <= devices_indent:
            break
        match = re.search(r':\s*["\']?(devices/[^\s#"\']+\.md)["\']?(?:\s+#.*)?\s*$', stripped)
        if match:
            pages.append('docs/' + match.group(1))
    require(devices_indent is not None, 'mkdocs.yml nav is missing the Devices section')
    return pages


def _validate_conditions(raw, label):
    if raw == 'baseline':
        return 'baseline'
    parts = [part.strip() for part in raw.split(',')]
    keys = []
    for part in parts:
        match = DEVICE_COND_TOKEN_RE.fullmatch(part)
        require(match is not None, f'invalid condition token in {label}: {raw}')
        keys.append(match.group(1))
    require(
        len(keys) == len(set(keys)) and keys == sorted(keys),
        f'conditions must use unique sorted key=value pairs in {label}: {raw}',
    )
    return ', '.join(parts)


def _validate_device_body(relative, text, metrics, register_claims):
    sections = _split_h2_sections(text)
    headings = [heading for heading, _ in sections]
    require(
        headings == list(DEVICE_SECTIONS),
        f'canonical ## sections mismatch in {relative}: got {headings}',
    )
    by_name = dict(sections)

    identity_tables = [
        rows
        for headers, rows in _markdown_tables(by_name['Identity'])
        if headers == ['Field', 'Value']
    ]
    require(len(identity_tables) == 1, 'Identity must contain one Field/Value table in ' + relative)
    identity_fields = [_strip_cell(row[0]) for row in identity_tables[0]]
    require(
        identity_fields == list(DEVICE_IDENTITY_FIELDS),
        f'Identity fields mismatch in {relative}: got {identity_fields}',
    )
    for row in identity_tables[0]:
        require(len(row) == 2 and bool(row[1].strip()), 'empty Identity value in ' + relative)

    variant_tables = [
        rows
        for headers, rows in _markdown_tables(by_name['Observed variants'])
        if headers and headers[0] == 'Variant'
    ]
    require(
        len(variant_tables) == 1 and bool(variant_tables[0]),
        'Observed variants must contain a non-empty Variant table in ' + relative,
    )
    variants = []
    for row in variant_tables[0]:
        variant = _strip_cell(row[0])
        require(bool(variant), 'empty Variant cell in ' + relative)
        variants.append(variant)
    require(len(variants) == len(set(variants)), 'duplicate Variant in ' + relative)
    variant_set = set(variants)

    seen_keys = set()
    for heading, body in sections:
        for headers, rows in _markdown_tables(body):
            if headers and _strip_cell(headers[0]) == 'Metric ID':
                require(
                    tuple(headers) == DEVICE_MEASUREMENT_COLUMNS,
                    f'malformed measurement table header in {heading} of {relative}: {headers}',
                )
            elif tuple(headers) != DEVICE_MEASUREMENT_COLUMNS:
                continue
            require(
                heading in DEVICE_MEASUREMENT_SECTIONS,
                f'measurement table in unsupported section {heading} of {relative}',
            )
            for row in rows:
                require(
                    len(row) == len(DEVICE_MEASUREMENT_COLUMNS), 'short metric row in ' + relative
                )
                metric_id = _strip_cell(row[0])
                variant = _strip_cell(row[1])
                value = _strip_cell(row[2])
                unit = _strip_cell(row[3])
                os_stack = _strip_cell(row[4])
                conditions = _strip_cell(row[5])
                version = _strip_cell(row[6])
                label = f'{relative}:{metric_id}'
                require(metric_id in metrics, 'unknown Metric ID: ' + label)
                meta = metrics[metric_id]
                require(
                    meta['section'] == heading,
                    f'Metric ID {metric_id} belongs in {meta["section"]}, '
                    f'not {heading} ({relative})',
                )
                require(
                    unit == meta['unit'],
                    f'unit mismatch for {label}: expected {meta["unit"]}, got {unit}',
                )
                require(
                    variant == '—' or variant in variant_set,
                    f'unknown Variant {variant!r} in {label} (not in Observed variants)',
                )
                require(
                    DEVICE_VALUE_RE.fullmatch(value) is not None,
                    f'non-numeric Value in {label}: {value}',
                )
                require(bool(os_stack), 'empty OS / stack in ' + label)
                norm_conditions = _validate_conditions(conditions, label)
                require(
                    DEVICE_VERSION_RE.fullmatch(version) is not None,
                    f'invalid Version / Commit in {label}: {version}',
                )
                key = (metric_id, variant, os_stack, norm_conditions)
                require(key not in seen_keys, f'duplicate measurement key in {label}: {key}')
                seen_keys.add(key)

    for claim in DEVICE_HW_CLAIM_RE.findall(markdown_prose(text)):
        require(claim in register_claims, f'unknown hardware claim in {relative}: {claim}')


def _template_markdown_block(root):
    text = ordinary(root, 'docs/development/adding-a-device.md').read_text(encoding='utf-8')
    lines = text.splitlines()
    blocks, index = [], 0
    while index < len(lines):
        match = re.match(r'^(`{3,}|~{3,})\s*(md|markdown)\s*$', lines[index].strip())
        if match:
            fence = match.group(1)
            index += 1
            body = []
            while index < len(lines):
                if re.match(rf'^{re.escape(fence[0])}{{{len(fence)},}}\s*$', lines[index].strip()):
                    break
                body.append(lines[index])
                index += 1
            blocks.append('\n'.join(body))
        index += 1
    require(
        len(blocks) == 1,
        'docs/development/adding-a-device.md must contain one fenced markdown template',
    )
    return blocks[0]


def validate_devices(root):
    """Validate docs/devices/ schema, 3-way registration and metric conformance."""
    root = root.resolve()
    for meta_page in (DEVICE_INDEX, DEVICE_METRICS, DEVICE_TEMPLATE):
        ordinary(root, meta_page)
    devices_dir = root / 'docs/devices'
    disk_all = sorted(p.relative_to(root).as_posix() for p in devices_dir.rglob('*.md'))
    disk_devices = []
    for relative in disk_all:
        if relative == DEVICE_INDEX:
            continue
        path = root / relative
        require(
            path.parent.parent == devices_dir,
            'device page must be in docs/devices/<form factor>/: ' + relative,
        )
        require(
            DEVICE_SLUG_RE.fullmatch(path.parent.name) is not None,
            'invalid device directory name: ' + relative,
        )
        require(
            DEVICE_SLUG_RE.fullmatch(path.stem) is not None,
            'invalid device filename slug: ' + relative,
        )
        disk_devices.append(relative)
    require(bool(disk_devices), 'no device pages found under docs/devices/')

    metrics = _device_metrics(root)
    register_claims = set()
    for page in ('docs/re/register.md', 'docs/re/register-sgx545.md'):
        register_claims.update(
            DEVICE_HW_CLAIM_RE.findall(ordinary(root, page).read_text(encoding='utf-8'))
        )

    index_text = ordinary(root, 'docs/devices/index.md').read_text(encoding='utf-8')
    index_sections = dict(_split_h2_sections(index_text))
    require(
        'Device catalog' in index_sections,
        'docs/devices/index.md must contain a ## Device catalog section',
    )
    catalog_tables = _markdown_tables(index_sections['Device catalog'])
    require(
        len(catalog_tables) == 1,
        'docs/devices/index.md ## Device catalog must contain one table',
    )
    catalog_devices, catalog_rows = [], set()
    for row in catalog_tables[0][1]:
        targets = []
        for _, parsed in markdown_targets(' '.join(row)):
            if parsed.scheme or parsed.netloc or not parsed.path:
                continue
            destination = (devices_dir / unquote(parsed.path)).resolve()
            if destination.suffix == '.md' and destination.is_relative_to(root):
                rel = destination.relative_to(root).as_posix()
                if rel.startswith('docs/devices/') and rel != DEVICE_INDEX:
                    targets.append(rel)
        require(len(targets) == 1, f'Device catalog row must link one device page: {row}')
        device_name = _strip_cell(row[0])
        require(bool(device_name), 'empty Device cell in docs/devices/index.md Device catalog')
        row_key = (device_name, targets[0])
        require(
            row_key not in catalog_rows,
            f'duplicate device row in docs/devices/index.md Device catalog: {row_key}',
        )
        catalog_rows.add(row_key)
        catalog_devices.append(targets[0])
    require(
        set(catalog_devices) == set(disk_devices),
        'docs/devices/index.md device list mismatch: '
        f'missing={sorted(set(disk_devices) - set(catalog_devices))}, '
        f'extra={sorted(set(catalog_devices) - set(disk_devices))}',
    )
    require(
        catalog_devices == sorted(catalog_devices),
        'docs/devices/index.md Device catalog must be sorted by page path',
    )

    nav_pages = _mkdocs_device_nav(root)
    require(len(nav_pages) == len(set(nav_pages)), 'duplicate Devices entries in mkdocs.yml')
    expected_nav = {*disk_devices, DEVICE_INDEX}
    require(
        set(nav_pages) == expected_nav,
        'mkdocs.yml Devices nav mismatch: '
        f'missing={sorted(expected_nav - set(nav_pages))}, '
        f'extra={sorted(set(nav_pages) - expected_nav)}',
    )
    nav_devices = [p for p in nav_pages if p != DEVICE_INDEX]
    require(
        nav_devices == sorted(nav_devices),
        'mkdocs.yml Devices entries must be sorted by page path',
    )

    for relative in disk_devices:
        text = ordinary(root, relative).read_text(encoding='utf-8')
        _validate_device_body(relative, text, metrics, register_claims)

    _validate_device_body(
        'docs/development/adding-a-device.md (fenced template)',
        _template_markdown_block(root),
        metrics,
        register_claims,
    )


def validate_stale(root):
    quality = quality_module(root)
    debts, closed = quality.load_debts(root)
    errors = quality.compare(['stale'], {'stale': stale_names(root)}, debts, closed)
    require(not errors, 'QC-stale:\n' + '\n'.join(errors))


# A hexadecimal word of commit length with a letter and a digit. The public history is not the
# development history, so a commit hash under docs/ names nothing; an external source's revision
# is listed here with its source.
COMMIT_HASH = re.compile(
    r'(?<![0-9A-Za-z_/#.x-])(?=[0-9a-f]*[a-f])(?=[0-9a-f]*[0-9])[0-9a-f]{7,40}(?![0-9A-Za-z_-])'
)
EXTERNAL_REVISIONS = {'dfc4b4b': 'AOSP psb_video'}


def commit_hashes(relative, text):
    """The commit hashes a document under docs/ names, as `path:line: hash`."""
    if not relative.startswith('docs/') or not relative.endswith('.md'):
        return []
    return [
        f'{relative}:{number}: {match.group(0)}'
        for number, line in enumerate(text.splitlines(), 1)
        for match in COMMIT_HASH.finditer(line)
        if match.group(0) not in EXTERNAL_REVISIONS
    ]


GPL_ONLY = re.compile(r'SPDX-License-Identifier:\s*GPL-2\.0-only\s*(?:\*/)?\s*$', re.M)
NOTICES_GPL = 'The following files declare `GPL-2.0-only`'


def validate_notices(root, declared):
    """NOTICES.md lists exactly the files whose SPDX line is `GPL-2.0-only`."""
    text = (root / 'NOTICES.md').read_text(encoding='utf-8')
    require(NOTICES_GPL in text, f'NOTICES.md has no "{NOTICES_GPL}" list')
    listed = []
    for line in text.split(NOTICES_GPL, 1)[1].splitlines()[1:]:
        match = re.fullmatch(r'- `([^`]+)`', line)
        if not match:
            if listed:
                break
            continue
        listed.append(match.group(1))
    require(listed == sorted(set(listed)), 'NOTICES.md GPL-2.0-only list: not sorted or repeated')
    missing = sorted(set(declared) - set(listed))
    extra = sorted(set(listed) - set(declared))
    require(not missing, 'NOTICES.md GPL-2.0-only list lacks ' + ', '.join(missing))
    require(
        not extra,
        'NOTICES.md GPL-2.0-only list names files without that SPDX line: ' + ', '.join(extra),
    )


# What names a file in a patch: the two header lines before its first hunk, or git's own line, which
# a rename, a new mode and binary data have alone.
PATCH_FILES = re.compile(
    r'^--- ([^\t\n]+).*\n\+\+\+ ([^\t\n]+).*\n@@ |^diff --git (\S+) (\S+)$', re.M
)


def patched_files(text):
    """The files a patch changes, by the names that the builds' `patch -p1` looks for."""
    names = {name for match in PATCH_FILES.finditer(text) for name in match.groups() if name}
    return {name.partition('/')[2] for name in names - {'/dev/null'}}


def validate_patches(root):
    """No patch changes a file of ours: that file is changed itself. In another project's tree ours are
    the driver's directory in Mesa and the kernel's gma500 directory, which the module's sources replace."""
    quality = quality_module(root)
    staged = (
        quality.load_tool(root, '../packaging/tools/mesa.py').OVERLAY,
        quality.load_tool(root, 'kernel_source.py').GMA500,
    )
    files = {relative: path for path, relative in project_files(root)}
    # Another project has a Makefile and a README.md too, so a name without a directory is its own.
    own = {name for name in files if '/' in name}
    errors = []
    for relative, path in files.items():
        if path.suffix not in ('.patch', '.diff'):
            continue
        patched = patched_files(path.read_text(encoding='utf-8', errors='replace'))
        require(patched, 'patch that names no file: ' + relative)
        errors += [
            f'{relative} changes {name}'
            for name in sorted(patched)
            if name in own or any(PurePosixPath(name).is_relative_to(path) for path in staged)
        ]
    require(not errors, 'patch of a file of ours, change the file itself: ' + ', '.join(errors))


def check(root):
    declared, hashes = [], []
    for path, relative in project_files(root):
        raw = path.read_bytes()
        if b'\0' in raw:
            continue
        try:
            text = raw.decode('utf-8')
        except UnicodeDecodeError:
            continue
        scan_text(relative, text)
        if path.suffix == '.md':
            markdown_anchors(text)
            markdown_links(root, relative, text)
            hashes += commit_hashes(relative, text)
        elif path.suffix != '.patch' and GPL_ONLY.search(text):
            declared.append(relative)
    require(
        not hashes, 'commit hash under docs/ (name a release or describe it): ' + ', '.join(hashes)
    )
    validate_notices(root, declared)
    validate_patches(root)
    documentation_routes(root)
    tool_documentation(root)
    validate_devices(root)
    validate_stale(root)
    return dict(status='PASS_DOCUMENTS')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=('check',))
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args(argv)
    try:
        report = check(args.root.resolve())
    except (ValueError, OSError, KeyError, TypeError) as error:
        print(json.dumps(dict(status='INVALID', error=str(error))))
        return 1
    print(json.dumps(report, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
