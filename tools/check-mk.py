#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Assemble and verify Poulsback SGX535 USSE microkernel mnemonic sources.

Builds the resident microkernel image from the `.use` and `.pds` sources in
`kernel/engine/mk/`, checks every artifact listed in its `manifest.json` for clean
assembly, canonical round-trip disassembly, exact byte length and SHA-256 digest,
and checks `kernel/engine/poulsback_mk_image.h` against the built pages. Runs as
part of `make check`; `--write-manifest` regenerates the manifest and the header
(docs/hardware/microkernel.md#developer-workflow).
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import pds535_assemble as pds_asm  # noqa: E402
import pds535_decode as pds_isa  # noqa: E402
import usse535_assemble as use_asm  # noqa: E402
import usse535_decode as use_isa  # noqa: E402

MK_DIR = ROOT / "kernel" / "engine" / "mk"
MANIFEST = MK_DIR / "manifest.json"
IMAGE_HEADER = ROOT / "kernel" / "engine" / "poulsback_mk_image.h"
RING_HEADER = ROOT / "kernel" / "engine" / "poulsback_mk_ring.h"
PDS_VA = 0xE0008000
PAGE_SIZE = 4096
# The resident USE code spans the two USE code pages (PTE 0 and PTE 1).
USE_WINDOW = 2 * PAGE_SIZE

RESIDENT_PDS_SECONDARY_OFF = 0x000
RESIDENT_PDS_PRIMARY2_OFF = 0x090
RESIDENT_PDS_EVENT_OFF = 0x100
RESIDENT_PDS_PRIMARY1_OFF = 0x180
RESIDENT_USE_PRIMARY1_OFF = 0x000
RESIDENT_USE_SECONDARY_OFF = 0x050
RESIDENT_USE_PRIMARY2_OFF = 0x060
RESIDENT_USE_EVENT_OFF = 0x100
# One register-poll iteration of resident-main.use, measured on Dell and LOOX
# (SGX535 rev 121). Every MK wait gives up between the host's 100 ms register
# wait and its 200 ms synchronous MK wait (docs/hardware/microkernel.md#waits-and-failures).
WAIT_NS_PER_ITERATION = 576.5
WAIT_BUDGET_MS = (100.0, 200.0)
WAIT_LOOPS = 3
BRANCH = re.compile(r"(?:!?p[\dn] )?b[ra]\b")
# The scratch page's words: the table in resident-main.use and the driver's struct.
SCRATCH_TABLE = re.compile(r"^; Scratch page words .*\n((?:;   .*\n)+)", re.M)
SCRATCH_WORDS = re.compile(r"#(\d+)(?:\.\.#(\d+))? (\w+)")
SCRATCH_STRUCT = re.compile(r"^struct poulsback_mk_scratch_page \{\n(.*?)^\};", re.M | re.S)
SCRATCH_FIELD = re.compile(r"poulsback_mk_u32 (\w+)(?:\[(\d+)\])?;")
WAIT_BUDGET = re.compile(
    r"^limm (r\d+), #(0x[0-9a-f]+)\nxor\.tzero p0, r\d+, \1\np0 br \w*timeout$", re.M
)


def check_wait_budgets(source):
    budgets = [int(m.group(2), 16) for m in WAIT_BUDGET.finditer(source)]
    if len(budgets) != WAIT_LOOPS:
        raise ValueError(f"expected {WAIT_LOOPS} bounded MK wait loops, found {len(budgets)}")
    for n in budgets:
        ms = n * WAIT_NS_PER_ITERATION / 1e6
        if not WAIT_BUDGET_MS[0] <= ms < WAIT_BUDGET_MS[1]:
            raise ValueError(
                f"MK wait budget {n:#x} iterations is {ms:.0f} ms, outside "
                f"{WAIT_BUDGET_MS[0]:.0f}..{WAIT_BUDGET_MS[1]:.0f} ms"
            )


def check_scratch_words(source, header):
    """The word numbers resident-main.use documents are the offsets of the driver's struct."""
    table, struct = SCRATCH_TABLE.search(source), SCRATCH_STRUCT.search(header)
    if not table or not struct:
        raise ValueError(
            "no scratch page table in resident-main.use or no struct in the ring header"
        )
    fields, word = [], 0
    for line in re.sub(r"/\*.*?\*/", "", struct.group(1), flags=re.S).splitlines():
        if not line.strip():
            continue
        field = SCRATCH_FIELD.fullmatch(line.strip())
        if not field:
            raise ValueError(f"scratch page words: not a u32 or a counted array: {line.strip()}")
        name, count = field.groups()
        last = word + int(count or 1) - 1
        fields.append((word, last, name))
        word = last + 1
    words = [
        (int(first), int(last or first), name)
        for first, last, name in SCRATCH_WORDS.findall(table.group(1))
    ]
    if words != fields:
        wrong = sorted(set(words) ^ set(fields)) or "the order"
        raise ValueError(
            f"scratch page words (first, last, name) differ between resident-main.use and "
            f"struct poulsback_mk_scratch_page: {wrong}"
        )


def check_branch_pairs(blob):
    """No two branches share an instruction pair (an even index and the next).

    Hypothesis: such a pair misbehaves, whatever the predicates. The fragment compiler pads its
    branches for the same reason (docs/internals/compiler/fragment.md#branch-padding-and-comparisons).
    """
    text = [use_isa.decode(low, high, pc)[1] for pc, (low, high) in enumerate(use_isa.words(blob))]
    for pc in range(0, len(text) - 1, 2):
        if BRANCH.match(text[pc]) and BRANCH.match(text[pc + 1]):
            raise ValueError(
                f"two branches share the instruction pair at {pc * 8:#x}: {text[pc]} | {text[pc + 1]}"
            )


def doutu_address(offset):
    if offset % 16 or not 0 <= offset < PAGE_SIZE:
        raise ValueError(f"USE entry offset {offset:#x} must be 16-byte aligned within 4 KiB")
    return 0x0020000F | ((offset // 16) << 8)


def append_region(page, offset, content, window=PAGE_SIZE):
    if len(page) > offset or offset + len(content) > window:
        raise ValueError(
            f"region at {offset:#x} ({len(content)} B) overlaps or crosses {window // 1024} KiB"
        )
    page.extend(bytes(offset - len(page)))
    page.extend(content)


def assemble_use(source_text):
    blob = use_asm.assemble(source_text)
    words = use_isa.words(blob)
    for pc, (low, high) in enumerate(words):
        status, text, _ = use_isa.decode(low, high, pc)
        if status != "ok":
            raise ValueError(f"USE instruction {pc:#x} decode failed: {status} ({text})")
        re_low, re_high = use_asm.encode(use_asm.parse(text), pc)
        if (re_low, re_high) != (low, high):
            raise ValueError(
                f"USE instruction {pc:#x} round-trip mismatch: {text} -> ({re_low:#x}, {re_high:#x})"
            )
    return blob


def assemble_pds(source_text, *, target_offset, secondary=False, event=False):
    text = source_text.format(target=hex(doutu_address(target_offset)))
    data, code = pds_asm.assemble(text)
    for pc, word in enumerate(code):
        status, text_out = pds_isa.decode(word, pc)
        if status != "ok":
            raise ValueError(f"PDS instruction {pc:#x} decode failed: {status} ({text_out})")
    if secondary:
        # Verify Machine branch behavior on IR0=0 (DMA+DOUTU) vs IR0=1 (DOUTU only)
        sims = [pds_isa.Machine(code, data, ir0=0).run(), pds_isa.Machine(code, data, ir0=1).run()]
        out0, out1 = ([port for port, _ in sim] for sim in sims)
        if out0 != ["doutd", "doutu"] or out1 != ["doutu"]:
            raise ValueError(f"secondary PDS route check failed: ir0=0 -> {out0}, ir0=1 -> {out1}")
    elif event:
        sims = [pds_isa.Machine(code, data, ir0=0x4000, ir1=0x200).run()]
        sim = sims[0]
        ports = [port for port, _ in sim]
        if (
            ports != ["douta", "douta", "doutu"]
            or sim[0][1][:2] != [0x4000, 0]
            or sim[1][1][:2] != [0x200, 0x100]
        ):
            raise ValueError(f"event PDS route check failed: {sim}")
    else:
        sims = [pds_isa.Machine(code, data, ir0=0).run()]
        out0 = [port for port, _ in sims[0]]
        if out0 != ["doutu"]:
            raise ValueError(f"primary PDS route check failed: {out0}")
    # Every route launches the USE program at the target: the DOUTU word is {target}.
    want = doutu_address(target_offset)
    for sim in sims:
        for port, lanes in sim:
            if port == "doutu" and lanes[0] != want:
                raise ValueError(f"PDS DOUTU word {lanes[0]:#x}, expected the target {want:#x}")
    return pds_asm.binary(data, code)


def build_all():
    def src(name):
        return (MK_DIR / name).read_text()

    # Digests of the sources the image is built from, then of the two resident
    # pages the kernel image holds (resident.use, resident.pds).
    built = {}
    built["launch.pds"] = assemble_pds(src("launch.pds"), target_offset=0)
    built["event.pds"] = assemble_pds(
        src("event.pds"), target_offset=RESIDENT_USE_EVENT_OFF, event=True
    )

    # Resident USE + PDS pages
    built["resident-init2.use"] = assemble_use(src("resident-init2.use"))
    built["resident-main.use"] = assemble_use(src("resident-main.use"))
    check_wait_budgets(src("resident-main.use"))
    check_scratch_words(src("resident-main.use"), RING_HEADER.read_text())
    # Verify that every USE_CACHE write (str #642) in resident-main.use is part
    # of the single str/ldr/wdf invalidation triple inside one 128-byte aligned
    # USE instruction-cache line.
    main_words = use_isa.words(built["resident-main.use"])
    main_text = [use_isa.decode(lo, hi, pc)[1] for pc, (lo, hi) in enumerate(main_words)]
    all_use_inv_writes = [pc for pc, line in enumerate(main_text) if line.startswith("str #642")]
    use_inv_hits = [
        pc
        for pc in all_use_inv_writes
        if pc + 2 < len(main_text)
        and main_text[pc + 1].startswith("ldr r6, #642")
        and main_text[pc + 2] == "wdf drc0"
    ]
    if len(all_use_inv_writes) != 1 or len(use_inv_hits) != 1:
        raise ValueError(
            f"expected 1 guarded USE_CACHE invalidation triple, found {len(all_use_inv_writes)} writes / {len(use_inv_hits)} triples"
        )
    inv_off = RESIDENT_USE_EVENT_OFF + use_inv_hits[0] * 8
    if (inv_off // 128) != ((inv_off + 23) // 128):
        raise ValueError(
            f"USE_CACHE invalidation triple at {inv_off:#x}..{inv_off + 23:#x} straddles 128-byte cache line"
        )
    res_use, res_pds = bytearray(), bytearray()
    res_primary1 = assemble_use(
        src("init-emit.use").format(
            secondary_pds=hex((PDS_VA + RESIDENT_PDS_SECONDARY_OFF) >> 4),
            primary2_pds=hex((PDS_VA + RESIDENT_PDS_PRIMARY2_OFF) >> 4),
            secondary_input=0,
        )
    )
    res_secondary = assemble_use("nop.end\n")
    append_region(res_use, RESIDENT_USE_PRIMARY1_OFF, res_primary1)
    append_region(res_use, RESIDENT_USE_SECONDARY_OFF, res_secondary)
    append_region(res_use, RESIDENT_USE_PRIMARY2_OFF, built["resident-init2.use"])
    append_region(res_use, RESIDENT_USE_EVENT_OFF, built["resident-main.use"], USE_WINDOW)
    check_branch_pairs(res_use)
    append_region(
        res_pds,
        RESIDENT_PDS_SECONDARY_OFF,
        assemble_pds(
            src("secondary.pds"), target_offset=RESIDENT_USE_SECONDARY_OFF, secondary=True
        ),
    )
    append_region(
        res_pds,
        RESIDENT_PDS_PRIMARY2_OFF,
        assemble_pds(src("launch.pds"), target_offset=RESIDENT_USE_PRIMARY2_OFF),
    )
    append_region(
        res_pds,
        RESIDENT_PDS_EVENT_OFF,
        built["event.pds"],
    )
    append_region(
        res_pds,
        RESIDENT_PDS_PRIMARY1_OFF,
        assemble_pds(src("launch.pds"), target_offset=RESIDENT_USE_PRIMARY1_OFF),
    )
    built["resident.use"] = bytes(res_use)
    built["resident.pds"] = bytes(res_pds)
    return built


def _format_u8_array(name, blob):
    # One object reads the pages; DRM builds every other one with -Wunused-const-variable.
    lines = [f"static const unsigned char {name}[] __attribute__((unused)) = {{"]
    for i in range(0, len(blob), 15):
        chunk = ", ".join(f"0x{b:02x}" for b in blob[i : i + 15])
        lines.append(f"\t{chunk},")
    lines.append("};")
    return "\n".join(lines)


def render_image_header(built):
    use_blob = built["resident.use"]
    pds_blob = built["resident.pds"]
    return (
        "/* SPDX-License-Identifier: MIT */\n"
        "/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */\n"
        "/* Generated by tools/check-mk.py --write-manifest from kernel/engine/mk/. */\n"
        "#ifndef POULSBACK_MK_IMAGE_H\n"
        "#define POULSBACK_MK_IMAGE_H\n"
        "\n"
        f"#define POULSBACK_MK_PDS_SECONDARY_VA 0x{PDS_VA + RESIDENT_PDS_SECONDARY_OFF:08x}U\n"
        f"#define POULSBACK_MK_PDS_PRIMARY2_VA 0x{PDS_VA + RESIDENT_PDS_PRIMARY2_OFF:08x}U\n"
        f"#define POULSBACK_MK_PDS_EVENT_VA 0x{PDS_VA + RESIDENT_PDS_EVENT_OFF:08x}U\n"
        f"#define POULSBACK_MK_PDS_PRIMARY1_VA 0x{PDS_VA + RESIDENT_PDS_PRIMARY1_OFF:08x}U\n"
        "#define POULSBACK_MK_PDS_DATA_CHUNKS 3U\n"
        f"#define POULSBACK_MK_RESIDENT_USE_BYTES {len(use_blob)}U\n"
        f"#define POULSBACK_MK_RESIDENT_PDS_BYTES {len(pds_blob)}U\n"
        "\n"
        + _format_u8_array("poulsback_mk_resident_use", use_blob)
        + "\n\n"
        + _format_u8_array("poulsback_mk_resident_pds", pds_blob)
        + "\n\n#endif\n"
    )


def check(manifest_path=MANIFEST, header_path=IMAGE_HEADER):
    expected = json.loads(manifest_path.read_text())
    built = build_all()
    if set(built) != set(expected["artifacts"]):
        raise ValueError(
            f"manifest artifact set mismatch: built={sorted(built)} expected={sorted(expected['artifacts'])}"
        )
    for name, blob in sorted(built.items()):
        rec = expected["artifacts"][name]
        digest = hashlib.sha256(blob).hexdigest()
        if len(blob) != rec["bytes"] or digest != rec["sha256"]:
            raise ValueError(
                f"{name}: expected {rec['bytes']} B ({rec['sha256']}), got {len(blob)} B ({digest})"
            )
    expected_hdr = render_image_header(built)
    actual_hdr = header_path.read_text() if header_path.exists() else ""
    if actual_hdr != expected_hdr:
        raise ValueError(
            f"{header_path}: out of sync with kernel/engine/mk/ (run tools/check-mk.py --write-manifest)"
        )
    return len(built)


def write_manifest():
    built = build_all()
    doc = {
        "schema": "poulsback-mk-manifest-v1",
        "artifacts": {
            name: {"bytes": len(blob), "sha256": hashlib.sha256(blob).hexdigest()}
            for name, blob in sorted(built.items())
        },
    }
    MANIFEST.write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n")
    IMAGE_HEADER.write_text(render_image_header(built))
    return len(built)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write-manifest", action="store_true", help="regenerate manifest.json")
    args = parser.parse_args()
    if args.write_manifest:
        count = write_manifest()
        print(f"mk: wrote manifest for {count} artifacts")
        return 0
    count = check()
    print(f"mk: {count} USSE/PDS artifacts assembled and round-trip verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
