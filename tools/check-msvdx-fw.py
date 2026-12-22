#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Assemble and verify the Poulsback MSVDX (MTX) firmware.

Builds both variants of the image from `kernel/video/fw/` (the shipped image, whose
RENDER decodes and answers COMPLETED, and a fault-injection image that answers
CMD_FAILED to every RENDER for the recovery path), then checks:
every instruction decodes and re-encodes bit for bit; the image fits its code
and data windows; safety rule S1 (no register store into the MMU or another
host-owned block, every register store at a constant address except in the
functions of COMPUTED_STORE_FUNCTIONS); the device-ready mark matches the host-interrupt path;
every expired bounded wait names a distinct wait site (HW_PANIC +4);
the byte lengths and SHA-256 digests of every source and image against
`kernel/video/fw/manifest.json`; and `kernel/video/poulsback_msvdx_fw_image.h`
against the shipped variant. Runs as part of `make check`; `--write` regenerates
the manifest and the header (docs/hardware/video-firmware.md#developer-workflow).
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

import mtx_assemble as mtx  # noqa: E402
import mtx_decode  # noqa: E402

FW_DIR = ROOT / "kernel" / "video" / "fw"
ENTRY = "msvdx-fw.s"
MANIFEST = FW_DIR / "manifest.json"
IMAGE_HEADER = ROOT / "kernel" / "video" / "poulsback_msvdx_fw_image.h"
SCHEMA = "poulsback-msvdx-fw-manifest-v1"
# RENDER_STUB_REPLY per variant; the header carries SHIPPED unless --variant says otherwise.
VARIANTS = {"completed": "MSVDX_COMPLETED_ID", "failed": "MSVDX_FAILED_ID"}
# The product ships the decoding image; the CMD_FAILED variant is the
# fault-injection test image (--write --variant failed).
SHIPPED = "completed"
REG_WINDOW = (0x04800000, 0x04810000)

# Safety rule S1 (docs/hardware/video-firmware.md#failures-and-safety):
# register blocks the firmware never stores into, with the named registers of
# each block it may use. MMU state is the host's alone; the MTX, DMAC and SYS
# blocks hold host-owned state except the listed registers.
# Command registers the image itself writes directly (HEADER only keeps its
# words; these are used by VDEB flush-and-reset and VC-1 context replay).
CMDS_STORES = (
    "CMDS_OPERATING_MODE",
    "CMDS_VC1_LUMA_RANGE_BASE",
    "CMDS_VC1_CHROMA_RANGE_BASE",
    "CMDS_VC1_RANGE_FLAGS",
    "CMDS_SLICE_PARAMS",
    "CMDS_END_SLICE_PICTURE",
    "CMDS_MACROBLOCK_NUMBER",
    "CMDS_FLUSH_EXTRA",
)
FORBIDDEN_BLOCKS = (
    ("MMU", 0x0680, 0x06DF, ()),
    ("MTX", 0x0000, 0x03FF, ("MTX_CDMAC", "MTX_CDMAA")),
    # The image may store only inside 0x0500..0x057f, the window of the
    # channel registers, and there only to channels 0 and 2 (channels 1 and 3
    # are never started); SOFT_RESET at 0x0580 is never written.
    (
        "DMAC",
        0x0500,
        0x05FF,
        tuple(
            f"DMAC{ch}_{reg}"
            for ch in (0, 2)
            for reg in ("SETUP", "COUNT", "PERIPH", "IRQ_STAT", "PER_HOLD")
        ),
    ),
    (
        "SYS",
        0x0600,
        0x06FF,
        (
            "MSVDX_INTERRUPT_CLEAR",
            "MSVDX_INTERRUPT_STATUS",
            "MSVDX_CONTROL",
            # FE/BE decode watchdog control and timer (rule S1); the
            # host-seeded compare values 0x066c/0x0678 stay off the list.
            "FE_MSVDX_WDT_CONTROL",
            "FE_MSVDX_WDTIMER",
            "BE_MSVDX_WDT_CONTROL",
            "BE_MSVDX_WDTIMER",
        ),
    ),
    # The decoder's command window is not host-owned, but the image's own
    # (constant-address) stores there are a named list; REGVALPAIR reaches the
    # rest under S2.
    ("command window", 0x1000, 0x1FFF, CMDS_STORES),
)
# Allowed registers that take one constant value from one routine only, with
# at most one store site: register -> (value, routine). MSVDX_INTERRUPT_STATUS
# is the MTX -> host interrupt: a store of MSVDX_IRQ_MTX alone sets that bit
# (set-only bit); any other value could set or clear host-owned bits.
VALUE_STORES = {
    "MSVDX_INTERRUPT_STATUS": ("MSVDX_IRQ_MTX", "reply_send"),
}
# MSVDX_CONTROL is stored as the DMAC channel-0 select (rule S1): one site, in
# this routine, storing the register's own read-back with bit 12 alone changed.
# The check follows the value: the read-back, OR the bit, SUB the bit (exact
# once it is set), ADD (x AND 1) << 12; any other step loses the proof.
# Interrupts are masked around it because the image runs at interrupt level for
# good after its one RTH, in reset (checked below).
CONTROL_SELECT = ("MSVDX_CONTROL", "dma_start", "MSVDX_CONTROL_DMAC_CH0_SELECT")
SELECT_TAGS = ("read-back", "bit 12 set", "bit 12 clear", "bit 12 chosen")
# Soft-reset pulses (rule S1): each bit has one routine, which stores
# MSVDX_CONTROL exactly twice, the read-back with that bit set, then with it
# clear. The value is followed as for the select: the read-back, a copy shifted
# right by the bit, AND 1, shifted back (the bit as read), SUB from the
# read-back (clear), then ADD a known 1 << bit (set).
CONTROL_PULSES = {"vdeb_reset": 21, "fe_reset": 16, "codec_reset": 20}
# Core (CT/TR) registers the image may write: the kick enable in the interrupt-
# level trigger mask (TXMASKI). Every other core register (thread enable, mode,
# status, the background mask) stays as reset or the host left it.
CORE_WRITES = {("TR", 3): "TXMASKI"}
# Readiness marks (macros.s): the image is device-ready only when all are 1.
READY_MARKS = ("HOST_IRQ_READY", "KICK_READY")
# Functions that may hold a register store with a computed address, and why the
# address stays in its window (rule S1 c).
COMPUTED_STORE_FUNCTIONS = {
    "reply_send": "to-host ring: address from the firmware-owned write index",
    "ctrl_regvalpair": "rule S2: host register writes, every offset checked against the decode windows first",
    "ctx_save": "the register log block in our data: at most 80 values and their index words",
    "ctx_restore": "log replay: command window 0x1400/0x1600 + 2 x an even index byte (at most 0x1fe)",
}
# Base registers written once, at reset, from a constant: role -> expected value.
BASE_ROLES = {
    "REGS": "MTX_REG_WINDOW + REG_BIAS",
    "GLOBALS": "DATA_ADDR",
    "SP": "stack_base",
}


class CheckError(ValueError):
    pass


def build(fw_dir=FW_DIR, variant=SHIPPED):
    asm = mtx.Assembler({"RENDER_STUB_REPLY": VARIANTS[variant]})
    return asm.assemble_file(fw_dir / ENTRY)


def check_round_trip(image):
    decoded = mtx.decode(image.text)
    placed = {i.address: i for i in image.insns}
    if len(decoded) != len(placed):
        raise CheckError(f"decoded {len(decoded)} instructions, assembled {len(placed)}")
    for address, units, form, fields in decoded:
        if form is None:
            raise CheckError(f"{address:#010x}: {units} does not decode")
        insn = placed.get(address)
        if insn is None or insn.form is not form or form.encode(fields) != units:
            raise CheckError(f"{address:#010x}: decode/re-encode mismatch")
        text = mtx.format_insn(form, fields, address)
        stmt = mtx.Stmt("round trip", None, text.split()[0], text.partition(" ")[2], text)
        again = mtx.Assembler()
        refields, _ = again.parse(form, stmt, final=True)
        if form.encode(again.finish_fields(form, refields, address, stmt)) != units:
            raise CheckError(f"{address:#010x}: {text!r} does not assemble back to {units}")
    return decoded


def _reg_of(form, fields, kind_field, reg_field, kind):
    if kind == "X":
        unit = mtx.XCODE_UNIT[fields[kind_field]]
    elif kind == "U":
        unit = mtx.CODE_UNIT[fields[kind_field]]
    else:
        unit = f"{kind}{fields[kind_field]}"
    return (unit, fields[reg_field])


# Co-processor 0 forms: fixed registers. CPRL writes both of its pair;
# written_register names the first, EXTRA_WRITES the second.
EXTRA_WRITES = {"cprl": (mtx.REGISTERS["D1AR3"],)}
# Rule S1: the co-processor port is used at one site per form, in ctrl_next
# (the SR_SETUP path).
COPRO_FORMS, COPRO_ROUTINE = ("cpwl", "cprl"), "ctrl_next"


def written_register(form, fields):
    """The register an instruction writes, or None."""
    templ = form.operands.split(",")[0].strip() if form.operands else ""
    if form.key in ("setd", "bcc", "nop", "mov_pc", "rth", "cpwl") or form.key.startswith(
        ("cmp_", "tst_")
    ):
        return None
    if templ.startswith("="):
        return mtx.REGISTERS[templ[1:].upper()]
    if form.key == "callr":
        return _reg_of(form, fields, "bu", "rr", "U")
    kind, uf, rf = templ.split(":")
    return _reg_of(form, fields, uf, rf, kind)


def _alu(form, fields, known, dst):
    """Value an ALU instruction leaves in dst, given known register values, or None."""
    key, i = form.key, fields.get("i")
    src = known.get(dst)
    unit = dst[0]
    if key in ("mov_d_i5", "mov_d_i16", "mov_a_i16"):
        return i
    if key in ("movt_d_i16", "movt_a_i16"):
        return i << 16
    if key == "mov_d_rr":
        return known.get((unit, fields["rt"]))
    if key in ("add_d_rr", "sub_d_rr"):
        a, b = known.get((unit, fields["rs"])), known.get((unit, fields["rt"]))
        if a is None or b is None:
            return None
        return (a + b if key == "add_d_rr" else a - b) & 0xFFFFFFFF
    if src is None or i is None:
        return None
    ops = {
        "add": lambda: src + i,
        "sub": lambda: src - i,
        "and": lambda: src & i,
        "or": lambda: src | i,
        "lsl": lambda: src << i,
        "lsr": lambda: src >> i,
    }
    op = key.split("_")[0]
    return ops[op]() & 0xFFFFFFFF if op in ops else None


def check_safety(image, decoded):
    """Safety rule S1: resolve every store; returns the computed stores found."""
    consts = image.constants
    data_lo, data_hi = consts["DATA_ADDR"], consts["DATA_LIMIT"]
    bases = {}
    for role, expr in BASE_ROLES.items():
        name = image.aliases.get(role)
        if name is None:
            raise CheckError(f"register role {role} is not defined")
        bases[mtx.REGISTERS[name]] = (role, expr)
    expected = {}
    for reg, (role, expr) in bases.items():
        sym = mtx.Symbols()
        sym.values = {**consts, **{k: v for k, (_, v) in image.symbols.items()}}
        expected[reg] = sym.evaluate(expr, "check") & 0xFFFFFFFF
    targets = set(addr for addr, _ in image.functions())
    for address, _, form, fields in decoded:
        if form.key in ("bcc", "callr"):
            disp = mtx._sext(fields["o"], form.widths["o"])
            targets.add(address + 4 * disp)
    base_writes = {reg: [] for reg in bases}
    known, computed, problems = {}, [], []
    value_regs = {consts[name]: name for name in VALUE_STORES}
    value_sites = {name: [] for name in VALUE_STORES}
    control_reg, control_routine, select_name = CONTROL_SELECT
    control_reg, select = consts[control_reg], consts.get(select_name)
    tags, control_sites, rth_sites, copro_sites = {}, [], [], {}
    fresh = False
    for address, _, form, fields in decoded:
        if address in targets or fresh:
            known = {r: v for r, v in known.items() if r in bases}
            tags = {}
        fresh = _ends_flow(form, fields)
        dst = written_register(form, fields)
        if form.key == "rth":
            rth_sites.append((address, image.function_at(address)))
        if form.key in COPRO_FORMS:
            copro_sites.setdefault(form.key, []).append((address, image.function_at(address)))
        for extra in EXTRA_WRITES.get(form.key, ()):
            known.pop(extra, None)
            tags.pop(extra, None)
        tag = _select_tag(form, fields, dst, tags, known, bases, expected, control_reg, select)
        if dst is not None:
            tags.pop(dst, None)
            if tag:
                tags[dst] = tag
        if form.key == "callr":
            tags = {}
        if dst is not None and dst[0] in mtx.CORE_REGS and dst not in CORE_WRITES:
            where = f"{address:#010x} ({image.function_at(address)})"
            problems.append(
                f"{where}: write to core register {dst[0]}.{dst[1]}; only "
                f"{', '.join(CORE_WRITES.values())} is allowed"
            )
        if dst in bases:
            base_writes[dst].append((address, form.key))
        if form.key == "setd":
            base = _reg_of(form, fields, "ba", "rb", "U")
            off = 4 * mtx._sext(fields["o"], form.widths["o"])
            value = expected[base] if base in bases else known.get(base)
            where = f"{address:#010x} ({image.function_at(address)})"
            if value is None:
                function = image.function_at(address)
                if function not in COMPUTED_STORE_FUNCTIONS:
                    problems.append(f"{where}: register store with a computed address")
                computed.append((address, function))
            else:
                target = (value + off) & 0xFFFFFFFF
                problem = classify_store(target, data_lo, data_hi, consts)
                if problem:
                    problems.append(f"{where}: store to {target:#010x}: {problem}")
                if target - REG_WINDOW[0] == control_reg:
                    data = _reg_of(form, fields, "bd", "rd", "U")
                    control_sites.append((address, image.function_at(address), tags.get(data)))
                name = value_regs.get(target - REG_WINDOW[0])
                if name is not None:
                    data = _reg_of(form, fields, "bd", "rd", "U")
                    value_sites[name].append((address, image.function_at(address), known.get(data)))
        if dst is not None and dst not in bases:
            value = _alu(form, fields, known, dst) if form.key != "getd" else None
            if form.key == "callr":
                known = {r: v for r, v in known.items() if r in bases}
            elif value is None:
                known.pop(dst, None)
            else:
                known[dst] = value
    for reg, writes in base_writes.items():
        role = bases[reg][0]
        keys = [k for _, k in writes]
        if keys not in (["movt_a_i16", "add_a_i16"], ["mov_a_i16"]) or (
            len(writes) == 2 and writes[1][0] - writes[0][0] != 8
        ):
            problems.append(
                f"{role} ({mtx.UNIT_REGS[reg[0]][reg[1]]}) must be set once from a constant, got {writes}"
            )
            continue
        value = 0
        for address, key in writes:
            fields = next(f for a, _, _, f in decoded if a == address)
            value = (
                fields["i"] << 16 if key.startswith("movt") else (value + fields["i"]) & 0xFFFFFFFF
            )
        if value != expected[reg]:
            problems.append(f"{role} is set to {value:#010x}, expected {expected[reg]:#010x}")
    for name, sites in value_sites.items():
        want_name, routine = VALUE_STORES[name]
        want = consts[want_name]
        if len(sites) > 1:
            problems.append(f"{name}: {len(sites)} store sites, one allowed")
        for address, function, value in sites:
            where = f"{address:#010x} ({function})"
            if function != routine:
                problems.append(f"{where}: {name} is stored only by {routine}")
            if value is None:
                problems.append(
                    f"{where}: {name} takes the constant {want_name}, got a computed value"
                )
            elif value != want:
                problems.append(
                    f"{where}: {name} takes only {want_name} ({want:#x}), got {value:#x}"
                )
    pulses = {f: [t for _, fn, t in control_sites if fn == f] for f in CONTROL_PULSES}
    for function, bit in CONTROL_PULSES.items():
        got = pulses[function]
        if got and got != [f"bit {bit} set", f"bit {bit} clear"]:
            problems.append(
                f"{function}: MSVDX_CONTROL takes its read-back with bit {bit} set, then "
                f"clear (two stores), got {got}"
            )
    control_sites = [s for s in control_sites if s[1] not in CONTROL_PULSES]
    if len(control_sites) > 1:
        problems.append(f"MSVDX_CONTROL: {len(control_sites)} store sites, one allowed")
    for address, function, tag in control_sites:
        where = f"{address:#010x} ({function})"
        if function != control_routine:
            pulse = ", ".join(f"{f} (bit {b} pulse)" for f, b in CONTROL_PULSES.items())
            problems.append(
                f"{where}: MSVDX_CONTROL is stored only by {control_routine} (select) and {pulse}"
            )
        if tag not in SELECT_TAGS:
            problems.append(
                f"{where}: MSVDX_CONTROL takes only its own read-back with bit 12 changed"
            )
    for key, sites in copro_sites.items():
        if len(sites) > 1 or sites[0][1] != COPRO_ROUTINE:
            problems.append(
                f"{key.upper()}: the co-processor port is used once per form, in {COPRO_ROUTINE}; got {sites}"
            )
    if [f for _, f in rth_sites] != ["reset"]:
        problems.append(
            f"RTH must appear once, in reset (the image stays at interrupt level), got {rth_sites}"
        )
    if problems:
        raise CheckError("safety rule S1: " + "; ".join(problems))
    image.value_sites = {name: len(sites) for name, sites in value_sites.items()}
    return computed


def _select_tag(form, fields, dst, tags, known, bases, expected, control_reg, select):
    """The MSVDX_CONTROL proof state (SELECT_TAGS) dst holds after this
    instruction, or None."""
    key, i = form.key, fields.get("i")
    if key == "getd":
        base = _reg_of(form, fields, "ba", "rb", "U")
        value = expected[base] if base in bases else known.get(base)
        off = 4 * mtx._sext(fields["o"], form.widths["o"])
        if value is not None and (value + off) & 0xFFFFFFFF == REG_WINDOW[0] + control_reg:
            return "read-back"
        return None
    if dst is None or select is None:
        return None
    src = tags.get(dst)
    for bit in CONTROL_PULSES.values():
        if key == "lsr_d_i5" and i == bit and src == "read-back":
            return f"read-back >> {bit}"
        if key == "and_d_i5" and i == 1 and src == f"read-back >> {bit}":
            return f"bit {bit} at 0"
        if key == "lsl_d_i5" and i == bit and src == f"bit {bit} at 0":
            return f"bit {bit} as read"
        if key == "sub_d_rr":
            unit = dst[0]
            if (
                tags.get((unit, fields["rs"])) == "read-back"
                and tags.get((unit, fields["rt"])) == f"bit {bit} as read"
            ):
                return f"bit {bit} clear"
        if key == "add_d_rr":
            unit = dst[0]
            if (
                tags.get((unit, fields["rs"])) == f"bit {bit} clear"
                and known.get((unit, fields["rt"])) == 1 << bit
            ):
                return f"bit {bit} set"
    if key in ("or_d_i5", "or_d_i16") and i == select and src == "read-back":
        return "bit 12 set"
    if key in ("sub_d_i5", "sub_d_i16") and i == select and src == "bit 12 set":
        return "bit 12 clear"
    if key == "and_d_i5" and i == 1:
        return "bit 0"
    if key == "lsl_d_i5" and i == 12 and src == "bit 0":
        return "bit 12 alone"
    if key == "add_d_rr":
        unit = dst[0]
        if (
            tags.get((unit, fields["rs"])) == "bit 12 clear"
            and tags.get((unit, fields["rt"])) == "bit 12 alone"
        ):
            return "bit 12 chosen"
    if key == "mov_d_rr":
        return tags.get((dst[0], fields["rt"]))
    return None


def classify_store(target, data_lo, data_hi, consts):
    if data_lo <= target < data_hi:
        return None
    if not REG_WINDOW[0] <= target < REG_WINDOW[1]:
        return "outside the register window and the data window"
    reg = target - REG_WINDOW[0]
    for block, lo, hi, allowed in FORBIDDEN_BLOCKS:
        if lo <= reg <= hi:
            if block != "MMU" and reg in {consts[name] for name in allowed if name in consts}:
                return None
            if block == "command window":
                return f"register {reg:#06x} is not on the {block} allow list"
            return f"register {reg:#06x} is in the host-owned {block} block"
    return None


def check_image(image):
    decoded = check_round_trip(image)
    consts = image.constants
    if len(image.text) > consts["MSVDX_FW_MAX_REGION_BYTES"]:
        raise CheckError(f"text is {len(image.text)} B, over the code region")
    # Code and data share the MTX's one local RAM at the same offsets: the text
    # must end below the data image, or a data store or a core-DMA transfer into
    # data would overwrite code.
    data_offset = consts["DATA_ADDR"] - consts["MSVDX_FW_DATA_BASE"]
    if len(image.text) > data_offset:
        raise CheckError(
            f"text is {len(image.text)} B, past the data image at RAM offset {data_offset:#x}"
        )
    if (
        image.data_base != consts["DATA_ADDR"]
        or image.data_base + len(image.data) > consts["DATA_LIMIT"]
    ):
        raise CheckError("data image is outside the data window")
    computed = check_safety(image, decoded)
    return decoded, computed


def _digest(blob):
    return {"bytes": len(blob), "sha256": hashlib.sha256(blob).hexdigest()}


def _words_blob(words):
    return b"".join(w.to_bytes(4, "little") for w in words)


def check_wait_sites(image, fw_dir=FW_DIR):
    """HW_PANIC +4 of an expired wait names its site (WAIT_SITE_*, macros.s) in
    bits 15:12 beside the register in 11:0 (ctrl.s WAIT_FAIL, ctrl_fail): the
    sites are distinct and 1..15, each is used, and every WAIT_FAIL names one."""
    consts = image.constants
    if consts.get("WAIT_SITE_SHIFT") != 12:
        raise CheckError("WAIT_SITE_SHIFT is not 12 (HW_PANIC +4 layout)")
    sites = {
        k: v for k, v in consts.items() if k.startswith("WAIT_SITE_") and k != "WAIT_SITE_SHIFT"
    }
    if not sites:
        raise CheckError("no WAIT_SITE_* constants")
    for name, value in sites.items():
        if not 1 <= value <= 15:
            raise CheckError(f"{name} = {value} is outside 1..15")
    if len(set(sites.values())) != len(sites):
        raise CheckError("two wait sites share one id")
    text = "\n".join(p.read_text() for p in sorted(fw_dir.glob("*.s")))
    code_text = "\n".join(line.split(";", 1)[0] for line in text.splitlines())
    in_macro = False
    for line in code_text.splitlines():
        code = line.strip()
        if code.startswith(".macro"):
            in_macro = True
        elif code.startswith(".endm"):
            in_macro = False
        elif code.startswith("WAIT_FAIL"):
            args = [a.strip() for a in code[len("WAIT_FAIL") :].split(",")]
            if len(args) != 2 or not (args[1] in sites or (in_macro and args[1].startswith("\\"))):
                raise CheckError(f"WAIT_FAIL without a wait site: {code}")
    for name in sites:
        uses = len(re.findall(rf"\b{name}\b", code_text)) - 1  # less its .equ
        if uses < 1:
            raise CheckError(f"{name} is never used")


def build_all(fw_dir=FW_DIR):
    images = {}
    for variant in VARIANTS:
        image = build(fw_dir, variant)
        check_image(image)
        images[variant] = image
    check_wait_sites(images[SHIPPED], fw_dir)
    for mark in READY_MARKS:
        ready = images[SHIPPED].constants[mark]
        if any(img.constants[mark] != ready for img in images.values()):
            raise CheckError(f"variants disagree on {mark}")
    for name, image in images.items():
        # HOST_IRQ is the one interrupt store: present exactly when it is ready.
        sites = image.value_sites["MSVDX_INTERRUPT_STATUS"]
        if sites != image.constants["HOST_IRQ_READY"]:
            raise CheckError(
                f"{name}: {sites} host-interrupt store sites with HOST_IRQ_READY = "
                f"{image.constants['HOST_IRQ_READY']}"
            )
    return images


def device_ready(image):
    return all(image.constants[mark] == 1 for mark in READY_MARKS)


def manifest_doc(images, fw_dir=FW_DIR, variant=SHIPPED):
    sources = {p.name: _digest(p.read_bytes()) for p in sorted(fw_dir.glob("*.s"))}
    return {
        "schema": SCHEMA,
        "device_ready": device_ready(images[variant]),
        "shipped_variant": variant,
        "sources": sources,
        "images": {
            name: {
                "text": _digest(_words_blob(img.text_words())),
                "data": _digest(_words_blob(img.data_words())),
            }
            for name, img in sorted(images.items())
        },
    }


# The header is laid out as clang-format lays it out (kernel/.clang-format: tabs,
# 100 columns), so the pre-commit format check passes on a regenerated header.
WORDS_PER_LINE = 7


def _format_words(name, words):
    lines = [f"static const uint32_t {name}[] = {{"]
    for i in range(0, len(words), WORDS_PER_LINE):
        lines.append("\t" + ", ".join(f"0x{w:08x}" for w in words[i : i + WORDS_PER_LINE]) + ",")
    lines.append("};")
    return "\n".join(lines)


def _define_string(name, value):
    # Too long for one line: clang-format breaks after the name, the backslash
    # at column 100 and the string on a tab-indented line.
    return f"#define {name}".ljust(99) + f'\\\n\t"{value}"\n'


def container_words(image):
    """The image as the v2 container the driver's loader takes
    (src/video/msvdx_firmware.h): version, text words, data words, data address,
    then the text and data words."""
    text, data = image.text_words(), image.data_words()
    head = [image.constants["MSVDX_OURS_FW_VER"], len(text), len(data), image.data_base]
    return head + text + data


def render_image_header(image, doc):
    variant = doc["shipped_variant"]
    words = container_words(image)
    return (
        "/* SPDX-License-Identifier: MIT */\n"
        "/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */\n"
        "/* Generated by tools/check-msvdx-fw.py --write from kernel/video/fw/:\n"
        f" * the {variant} variant (RENDER_STUB_REPLY = {VARIANTS[variant]}) as a v2\n"
        " * container: version MSVDX_OURS_FW_VER, text words, data words, data address,\n"
        " * then the little-endian MTX RAM words. */\n"
        "#ifndef POULSBACK_MSVDX_FW_IMAGE_H\n"
        "#define POULSBACK_MSVDX_FW_IMAGE_H\n"
        "\n"
        "/* The kernel includes it; the host unit test plans the same words. */\n"
        "#ifdef __KERNEL__\n"
        "#include <linux/types.h>\n"
        "#else\n"
        "#include <stdint.h>\n"
        "#endif\n"
        "\n"
        "/* 1 when the host interrupt and the kick wait are in (the readiness marks). */\n"
        f"#define POULSBACK_MSVDX_FW_DEVICE_READY {int(doc['device_ready'])}\n"
        "\n" + _format_words("poulsback_msvdx_fw_image", words) + "\n\n#endif\n"
    )


def check(manifest_path=MANIFEST, fw_dir=FW_DIR, header_path=IMAGE_HEADER):
    images = build_all(fw_dir)
    expected = json.loads(manifest_path.read_text())
    variant = expected.get("shipped_variant", SHIPPED)
    if variant not in VARIANTS:
        raise CheckError(f"{manifest_path.name}: unknown shipped_variant {variant!r}")
    built = manifest_doc(images, fw_dir, variant)
    if expected.get("device_ready") is not False and not built["device_ready"]:
        raise CheckError(
            f"manifest marks the image device-ready, but not all of {', '.join(READY_MARKS)} are 1"
        )
    for section in ("schema", "device_ready", "shipped_variant", "sources", "images"):
        if expected.get(section) != built[section]:
            raise CheckError(
                f"{manifest_path.name}: {section} out of date (run tools/check-msvdx-fw.py --write)"
            )
    if header_path is not None:
        actual = header_path.read_text() if header_path.exists() else ""
        if actual != render_image_header(images[variant], built):
            raise CheckError(
                f"{header_path}: out of sync with kernel/video/fw/ (run tools/check-msvdx-fw.py --write)"
            )
    return images


def write(manifest_path=MANIFEST, fw_dir=FW_DIR, header_path=IMAGE_HEADER, variant=SHIPPED):
    images = build_all(fw_dir)
    doc = manifest_doc(images, fw_dir, variant)
    manifest_path.write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n")
    if header_path is not None:
        header_path.write_text(render_image_header(images[variant], doc))
    return images


def _ends_flow(form, fields):
    """No fall-through: what follows is reached only by a jump (MOV PC return,
    unconditional branch, RTH), so no register value carries into it."""
    return form.key in ("mov_pc", "rth") or (form.key == "bcc" and fields["cc"] == 0)


def raw_scan(text, text_base, data=b"", data_base=None):
    """Rule S1 on an image that is not ours (for example a reference image as a
    negative test): decode what our subset decodes, follow constants, resolve
    every store. A base loaded from DATA counts as known only when the scan
    proves no store can reach that word: no computed store, no undecoded unit,
    and no resolved store into the word (a fixpoint). Returns
    {"violations", "computed", "unknown_units", "insns", "data_trusted"}: the
    stores into host-owned blocks (no allow list of ours applies to another
    image), the stores whose address is not a constant (S1 FAIL: another image
    declares no S2 path), and the units the subset cannot decode (stores among
    them are not seen, so a clean scan is inconclusive)."""
    if data and data_base is None:
        raise CheckError("a data image needs its base address (--data-base)")
    if data_base is not None and (data_base & 3 or data_base + len(data) > 1 << 32):
        raise CheckError(f"data base {data_base:#x} is unaligned or the image overruns 4 GiB")
    decoded = []
    for off, kind, units in mtx_decode.frame_tolerant(text):
        form, fields = mtx_decode.decode_units(kind, units) if kind else (None, None)
        decoded.append((text_base + 2 * off, units, form, fields))  # as mtx_decode.decode
    targets = set()
    writes = {}
    for i, (address, _, form, fields) in enumerate(decoded):
        if form is None:
            continue
        if form.key in ("bcc", "callr"):
            targets.add(address + 4 * mtx._sext(fields["o"], form.widths["o"]))
        dst = written_register(form, fields)
        if form.key == "getd":
            dst = _reg_of(form, fields, "bd", "rd", "U")
        for reg in (dst, *EXTRA_WRITES.get(form.key, ())):
            if reg is not None:
                writes.setdefault(reg, []).append(i)
    # Code entered through a data pointer (jump tables, handler lists): any data
    # word that points into the text is a jump target.
    for rel in range(0, len(data) - 3, 4):
        word = int.from_bytes(data[rel : rel + 4], "little")
        if text_base <= word < text_base + 2 * len(text):  # addresses as mtx.decode
            targets.add(word)
    # Base registers: set once from a constant (MOV, or MOVT then ADD on the next
    # instruction) on the straight-line entry path and never written again keep
    # that value from the defining site on. The entry path ends at the first
    # branch, call, flow end or jump target, so the site dominates every later
    # instruction; a constant set after that is followed only by _raw_pass.
    straight = len(decoded)
    for i, (address, _, form, fields) in enumerate(decoded):
        if (i and address in targets) or (
            form is not None and (form.key in ("bcc", "callr") or _ends_flow(form, fields))
        ):
            straight = i
            break
    pinned = {}
    for reg, sites in writes.items():
        if sites[-1] >= straight:
            continue
        keys = [decoded[i][2].key for i in sites]
        if keys in (["mov_a_i16"], ["mov_d_i16"], ["mov_d_i5"]) or (
            len(sites) == 2
            and sites[1] == sites[0] + 1
            and keys[0].startswith("movt")
            and keys[1].startswith("add_")
            and keys[1].endswith("_i16")
        ):
            value = None
            for i in sites:
                _, _, form, fields = decoded[i]
                value = _alu(form, fields, {reg: value}, reg)
            if value is not None:
                pinned[reg] = (value, sites[-1] + 1)
    trusted = data if data_base is not None else b""
    untrusted = set()
    while True:
        out = _raw_pass(decoded, targets, pinned, trusted, data_base, untrusted)
        if trusted and (out["computed"] or out["unknown_units"]):
            trusted = b""  # a store we cannot place may reach any data word
            continue
        if out["data_stores"] <= untrusted:
            break
        untrusted |= out["data_stores"]
    out["unknown_units"] += len(text) & 1  # an unpaired trailing byte is not a unit
    out["data_trusted"] = bool(trusted)
    del out["data_stores"]
    return out


def _raw_pass(decoded, targets, pins, data, data_base, untrusted):
    """pins: register -> (value, index of the first instruction it holds at)."""
    pinned = {}
    known, out = {}, {"violations": [], "computed": [], "unknown_units": 0, "insns": 0}
    out["data_stores"] = set()
    fresh = False
    for i, (address, units, form, fields) in enumerate(decoded):
        for reg, (value, live) in pins.items():
            if live == i:
                pinned[reg] = known[reg] = value
        if address in targets or fresh:
            known = dict(pinned)
        fresh = False
        if form is None:
            out["unknown_units"] += len(units)
            known = dict(pinned)
            continue
        out["insns"] += 1
        if form.key in ("setd", "getd"):
            base = _reg_of(form, fields, "ba", "rb", "U")
            off = 4 * mtx._sext(fields["o"], form.widths["o"])
            target = None if known.get(base) is None else (known[base] + off) & 0xFFFFFFFF
            if form.key == "setd":
                if target is None:
                    out["computed"].append(address)
                elif REG_WINDOW[0] <= target < REG_WINDOW[1]:
                    reg = target - REG_WINDOW[0]
                    for block, lo, hi, _ in FORBIDDEN_BLOCKS[:4]:
                        if lo <= reg <= hi:
                            out["violations"].append((address, reg, block))
                            break
                elif data_base is not None and 0 <= target - data_base < len(data) + 4:
                    out["data_stores"].add(target & ~3)
                continue
            dst = _reg_of(form, fields, "bd", "rd", "U")
            word = None
            if target is not None and data_base is not None and target not in untrusted:
                rel = target - data_base
                if 0 <= rel <= len(data) - 4 and not rel & 3:
                    word = int.from_bytes(data[rel : rel + 4], "little")
            if word is None:
                known.pop(dst, None)
            else:
                known[dst] = word
            continue
        dst = written_register(form, fields)
        for extra in EXTRA_WRITES.get(form.key, ()):
            known.pop(extra, None)
        if form.key == "callr":
            known = dict(pinned)
        elif dst is not None and dst not in pinned:
            value = _alu(form, fields, known, dst)
            if value is None:
                known.pop(dst, None)
            else:
                known[dst] = value
        fresh = _ends_flow(form, fields)
    return out


RAW_CLEAN, RAW_FAIL, RAW_INCONCLUSIVE, RAW_TOOL_ERROR = 0, 1, 2, 3


def raw_main(args):
    try:
        text = args.raw_text.read_bytes()
        data = args.raw_data.read_bytes() if args.raw_data else b""
        scan = raw_scan(text, args.text_base, data, args.data_base)
    except Exception as exc:  # a crash must never read as FAIL or clean
        print(f"msvdx-fw raw: tool error: {type(exc).__name__}: {exc}", file=sys.stderr)
        return RAW_TOOL_ERROR
    for address, reg, block in scan["violations"]:
        print(f"msvdx-fw raw: {address:#010x}: store to register {reg:#06x} ({block} block)")
    for address in scan["computed"]:  # all: a reader must see every site
        print(f"msvdx-fw raw: {address:#010x}: store at a computed address")
    print(
        f"msvdx-fw raw: {scan['insns']} instructions decoded, {scan['unknown_units']} units not "
        f"in our subset, {len(scan['violations'])} stores into host-owned blocks, "
        f"{len(scan['computed'])} stores at computed addresses, data bases "
        f"{'trusted' if scan['data_trusted'] else 'not trusted'}"
    )
    if scan["violations"] or scan["computed"]:
        print("msvdx-fw raw: S1 FAIL")
        return RAW_FAIL
    if scan["unknown_units"] or not scan["insns"]:
        print("msvdx-fw raw: S1 inconclusive (units outside our subset or no instruction)")
        return RAW_INCONCLUSIVE
    print("msvdx-fw raw: S1 clean")
    return RAW_CLEAN


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--write", action="store_true", help="regenerate manifest.json and the header"
    )
    parser.add_argument(
        "--map", type=Path, help="also write the shipped variant's symbol map and listing"
    )
    parser.add_argument(
        "--raw-text",
        type=Path,
        help="check another image's text instead (rule S1 only; exit 1 FAIL, 2 inconclusive, 3 tool error)",
    )
    parser.add_argument(
        "--raw-data", type=Path, help="with --raw-text: its data image (needs --data-base)"
    )
    parser.add_argument(
        "--text-base", type=lambda v: int(v, 0), default=mtx.TEXT_BASE, help="raw text address"
    )
    parser.add_argument("--data-base", type=lambda v: int(v, 0), help="raw data address")
    parser.add_argument(
        "--variant",
        choices=sorted(VARIANTS),
        help="with --write: the variant the header carries (default: the product's, "
        f"{SHIPPED}; failed only for a fault-injection test image)",
    )
    try:
        args = parser.parse_args()
        if args.variant and not args.write:
            parser.error(
                "--variant needs --write (the check follows the manifest's shipped_variant)"
            )
    except SystemExit as exc:
        if exc.code and "--raw-text" in sys.argv:
            return RAW_TOOL_ERROR  # 2 is "inconclusive" in raw mode
        raise
    if args.raw_text:
        return raw_main(args)
    try:
        images = write(variant=args.variant or SHIPPED) if args.write else check()
    except (CheckError, mtx.AssemblyError, ValueError) as exc:
        print(f"msvdx-fw: {exc}", file=sys.stderr)
        return 1
    variant = (
        (args.variant or SHIPPED)
        if args.write
        else json.loads(MANIFEST.read_text())["shipped_variant"]
    )
    if args.map:
        args.map.write_text(images[variant].map_text())
    img = images[variant]
    verb = "wrote manifest and header for" if args.write else "verified"
    print(
        f"msvdx-fw: {verb} {len(images)} variants; shipped {variant}: "
        f"text {len(img.text)} B, data {len(img.data)} B, S1 clean"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
