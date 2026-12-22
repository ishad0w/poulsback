#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Check the VC-1 VLC codebooks and convert them into MSVDX VLC symbols.

Input: the data files in src/video/vc1-vlc/ (codewords restated from SMPTE ST
421:2013). Each codebook starts with a line

    table NAME FAMILY SPEC_TABLE SECTION COUNT KRAFT

and lists COUNT codewords, one per line: the key fields of the family, then the
codeword as a bit string. KRAFT is the codebook's Kraft sum (1, or a fraction
for a codebook the spec leaves incomplete). '#' starts a comment.

The self-test checks every codebook: the declared count, the family's complete
key set, the prefix-free property, the exact Kraft sum, codeword lengths and the
range of the hardware symbols. The output is the C codebook list
src/video/msvdx_vlc_vc1_codes.{c,h}: each codeword with the symbol the MSVDX
entropy decoder returns for it (docs/internals/video/va-driver.md), ready for the
shared VLC RAM compiler (msvdx_vlc_compile_table). --check compares the
checked-in output instead of writing it.
"""

import argparse
from fractions import Fraction
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / 'src/video/vc1-vlc'
OUT_C = ROOT / 'src/video/msvdx_vlc_vc1_codes.c'
OUT_H = ROOT / 'src/video/msvdx_vlc_vc1_codes.h'
FILES = ('cbpcy', 'mvbp', 'mv', 'mbmode', 'transform', 'dc', 'ac')
MAX_LEN = 26
MAX_SYMBOL = 511

# Field picture MB modes, SMPTE ST 421:2013 Tables 111/112: MBMODE index ->
# (MB type, CBP present, MV data present).
FIELD_MBMODE = (
    ('intra', 0, 0),
    ('intra', 1, 0),
    ('1mv', 0, 0),
    ('1mv', 0, 1),
    ('1mv', 1, 0),
    ('1mv', 1, 1),
    ('4mv', 0, 0),
    ('4mv', 1, 0),
)
# Hardware MB mode symbol: bits 1:0 MV type, 2 intra, 3 CBP present, 4 field
# transform, 5 MV data present.
MV_TYPE = {'1mv': 0, '2mvf': 1, '4mv': 2, '4mvf': 3, 'intra': 0}
TX_TYPE = {'8x8': 0, '8x4': 1, '4x8': 2, '4x4': 3}
SUBBLOCKS = {
    '8x8': {'-': 0},
    '4x4': {'-': 0},
    '8x4': {'bottom': 1, 'top': 2, 'both': 3},
    '4x8': {'right': 1, 'left': 2, 'both': 3},
}
DC_ESCAPE = 254
AC_ESCAPE = 508


class DataError(Exception):
    pass


def mbmode_symbol(mb_type, cbp, field_tx, mv_data):
    return MV_TYPE[mb_type] | (mb_type == 'intra') << 2 | cbp << 3 | field_tx << 4 | mv_data << 5


def frame_mbmode(key):
    mb_type, mv_data, transform = key
    if mb_type == 'intra':
        if (mv_data, transform) != ('-', '-'):
            raise DataError('intra takes no MV data or transform')
        return mbmode_symbol('intra', 0, 0, 0)
    if (mv_data == '-') != (mb_type != '1mv') or transform not in ('frame', 'field', 'nocbp'):
        raise DataError('bad frame MB mode ' + ' '.join(key))
    cbp = transform != 'nocbp'
    # Without a CBP the field flag follows the field MV types (2MV, 4MV field).
    field = transform == 'field' or (not cbp and mb_type.endswith('f'))
    return mbmode_symbol(mb_type, cbp, field, mv_data == '1')


def frame_mbmode_keys(four_mv):
    keys = [('1mv', mv, tx) for mv in '10' for tx in ('frame', 'field', 'nocbp')]
    keys.remove(('1mv', '0', 'nocbp'))
    types = ('2mvf', '4mv', '4mvf') if four_mv else ('2mvf',)
    keys += [(t, '-', tx) for t in types for tx in ('frame', 'field', 'nocbp')]
    return keys + [('intra', '-', '-')]


def subblock_keys(with_level):
    levels = ('block', 'mb') if with_level else (None,)
    keys = []
    for tx, patterns in SUBBLOCKS.items():
        for level in levels:
            keys += [(tx, level, p) if level else (tx, p) for p in patterns]
    return keys


def transform_symbol(key):
    """TTBLK: type << 2 | sub-blocks; TTMB: type << 3 | macroblock level << 2 | sub-blocks."""
    tx, pattern = key[0], key[-1]
    if len(key) == 2:
        return TX_TYPE[tx] << 2 | SUBBLOCKS[tx][pattern]
    return TX_TYPE[tx] << 3 | (key[1] == 'mb') << 2 | SUBBLOCKS[tx][pattern]


def table_range(first, last, keys):
    return {table: keys for table in range(first, last + 1)}


# Keys of the index-coded codebooks per spec table: 4MVBP, interlaced CBPCY (0
# is never coded), MV tables, I and P/B CBPCY, SUBBLKPAT (0 is never coded).
INDEX_KEYS = {
    **table_range(116, 119, range(16)),
    **table_range(124, 131, range(1, 64)),
    **table_range(132, 139, range(126)),
    **table_range(140, 143, range(72)),
    **table_range(168, 172, range(64)),
    **table_range(246, 249, range(73)),
    **table_range(65, 67, range(1, 16)),
}
# Run/level indices (escape excluded) of the DC and AC codebooks per spec table.
INDEX_COUNT = {
    **table_range(173, 176, 119),
    177: 185,
    184: 168,
    191: 132,
    198: 148,
    205: 102,
    212: 102,
    219: 162,
    226: 174,
}


def field_mbmode(key):
    mb_type, cbp, mv_data = FIELD_MBMODE[int(key[0])]
    return mbmode_symbol(mb_type, cbp, 0, mv_data)


def family_rules(family, table):
    """(expected keys, key -> [(suffix bits, symbol)])."""
    if family == 'index':
        return [(str(i),) for i in INDEX_KEYS[table]], lambda k: [('', int(k[0]))]
    if family == 'mvbp2':
        keys = [(a, b) for a in '01' for b in '01']
        return keys, lambda k: [('', int(k[0]) << 1 | int(k[1]))]
    if family == 'mbmode_field':
        keys = [(str(i),) for i in range(8 if table < 152 else 6)]
        return keys, lambda k: [('', field_mbmode(k))]
    if family == 'mbmode_frame':
        return frame_mbmode_keys(table < 164), lambda k: [('', frame_mbmode(k))]
    if family == 'ttmb':
        return subblock_keys(True), lambda k: [('', transform_symbol(k))]
    if family == 'ttblk':
        return subblock_keys(False), lambda k: [('', transform_symbol(k))]
    if family in ('dc', 'ac'):
        keys = [(str(i),) for i in range(INDEX_COUNT[table])] + [('esc',)]
        if family == 'dc':
            return keys, lambda k: [('', DC_ESCAPE if k[0] == 'esc' else int(k[0]))]
        # AC: a sign bit follows every codeword but the escape; symbol = 2 * index + sign.
        return keys, lambda k: (
            [('', AC_ESCAPE)] if k[0] == 'esc' else [('0', 2 * int(k[0])), ('1', 2 * int(k[0]) + 1)]
        )
    raise DataError('unknown family ' + family)


def check_codebook(book):
    name, family, table, count = book['name'], book['family'], book['table'], book['count']
    rows = book['rows']
    if len(rows) != count:
        raise DataError(f'{name}: {len(rows)} codewords, header says {count}')
    keys, convert = family_rules(family, table)
    seen = [k for k, _ in rows]
    if len(set(seen)) != len(seen) or set(seen) != set(keys):
        raise DataError(f'{name}: keys differ from the {family} key set')
    codes = sorted(bits for _, bits in rows)
    for a, b in zip(codes, codes[1:]):
        if b.startswith(a):
            raise DataError(f'{name}: {a} is a prefix of {b}')
    kraft = sum(Fraction(1, 2 ** len(c)) for c in codes)
    if kraft != book['kraft']:
        raise DataError(f'{name}: Kraft sum {kraft}, header says {book["kraft"]}')
    out = []
    for key, bits in rows:
        for suffix, symbol in convert(key):
            code = bits + suffix
            if not 0 < len(code) <= MAX_LEN or not 0 <= symbol <= MAX_SYMBOL:
                raise DataError(f'{name}: {" ".join(key)} out of range')
            out.append((int(code, 2), len(code), symbol))
    if len({s for _, _, s in out}) != len(out):
        raise DataError(f'{name}: two codewords share a symbol')
    return out


def parse(path):
    books = []
    for number, raw in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        line = raw.split('#', 1)[0].split()
        if not line:
            continue
        where = f'{path.name}:{number}'
        if line[0] == 'table':
            if len(line) != 7:
                raise DataError(where + ': table NAME FAMILY SPEC_TABLE SECTION COUNT KRAFT')
            books.append(
                {
                    'name': line[1],
                    'family': line[2],
                    'table': int(line[3]),
                    'section': line[4],
                    'count': int(line[5]),
                    'kraft': Fraction(line[6]),
                    'rows': [],
                }
            )
        elif not books or set(line[-1]) - set('01'):
            raise DataError(where + ': expected a codeword line')
        else:
            books[-1]['rows'].append((tuple(line[:-1]), line[-1]))
    return books


def load(data_dir):
    books = [b for name in FILES for b in parse(data_dir / f'{name}.vlc')]
    names = [b['name'] for b in books]
    if len(set(names)) != len(names):
        raise DataError('duplicate codebook name')
    for book in books:
        book['codes'] = check_codebook(book)
    return books


HEADER = (
    '// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors\n'
    '// SPDX-License-Identifier: MIT\n\n'
    '/* Generated by tools/vc1-vlc-gen.py from src/video/vc1-vlc/; do not edit. */\n'
)


def render(books):
    enum = '\n'.join(f'    MSVDX_VC1_CB_{b["name"].upper()},' for b in books)
    h = (
        HEADER + '\n#ifndef MSVDX_VLC_VC1_CODES_H\n#define MSVDX_VLC_VC1_CODES_H\n'
        '#include "msvdx_vlc.h"\n\n'
        '/* VC-1 codebooks with their MSVDX symbols, one per SMPTE ST 421:2013 table. */\n'
        f'enum msvdx_vc1_codebook {{\n{enum}\n    MSVDX_VC1_CB_COUNT\n}};\n\n'
        'struct msvdx_vc1_span {\n    uint16_t first; /* index into msvdx_vc1_codes */\n'
        '    uint16_t count;\n};\n\n'
        'extern const struct msvdx_vlc_code msvdx_vc1_codes[];\n'
        'extern const struct msvdx_vc1_span msvdx_vc1_codebooks[MSVDX_VC1_CB_COUNT];\n'
        '#endif\n'
    )
    body, index, first = [], [], 0
    for b in books:
        body.append(f'    /* {b["name"]}: Table {b["table"]}, {b["section"]} */')
        cells = [f'{{0x{c:x}u, {n}, {s}}},' for c, n, s in b['codes']]
        body += ['    ' + ' '.join(cells[i : i + 4]) for i in range(0, len(cells), 4)]
        index.append(f'    {{{first}, {len(b["codes"])}}}, /* {b["name"]} */')
        first += len(b['codes'])
    c = (
        HEADER + '\n#include "msvdx_vlc_vc1_codes.h"\n\n// clang-format off\n'
        f'const struct msvdx_vlc_code msvdx_vc1_codes[{first}] = {{\n'
        + '\n'.join(body)
        + '\n};\n\nconst struct msvdx_vc1_span msvdx_vc1_codebooks[MSVDX_VC1_CB_COUNT] = {\n'
        + '\n'.join(index)
        + '\n};\n// clang-format on\n'
    )
    return c, h


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--check', action='store_true', help='compare instead of writing')
    parser.add_argument('--data', type=Path, default=DATA, help='codebook data directory')
    args = parser.parse_args(argv)
    try:
        books = load(args.data)
    except (DataError, OSError, ValueError) as err:
        print(f'vc1-vlc-gen: {err}', file=sys.stderr)
        return 1
    c, h = render(books)
    if args.check:
        stale = [
            p.name for p, t in ((OUT_C, c), (OUT_H, h)) if not p.is_file() or p.read_text() != t
        ]
        if stale:
            print('vc1-vlc-gen: stale ' + ', '.join(stale), file=sys.stderr)
            return 1
    else:
        OUT_C.write_text(c)
        OUT_H.write_text(h)
    codes = sum(len(b['codes']) for b in books)
    print(f'vc1-vlc-gen: {len(books)} codebooks, {codes} codewords checked')
    return 0


if __name__ == '__main__':
    sys.exit(main())
