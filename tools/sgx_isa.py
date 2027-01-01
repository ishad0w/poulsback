# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""What differs between the SGX cores' USSE and PDS instruction sets.

The assemblers and decoders take one of these records and read the difference from it; none of
them asks which core it works for. Fields have no default: a new core states each of them.
"w1 n" is bit n of an instruction's high word.
"""

from dataclasses import dataclass


@dataclass(frozen=True)
class Core:
    name: str
    # Bits of a branch target. BA counts from the task's code base, BR from the branch.
    pc_bits: int
    # A branch with SYNCEND needs an even target.
    syncend_even: bool
    # Hardware mutexes; LOCK and RELEASE name one only where there are several.
    mutexes: int
    # The largest step of the output partition that EMIT and WOP take.
    partition_step: int
    # What EMIT to the MTE sends, by w1 13:12.
    mte_forms: tuple
    # Float mnemonic and register sources by (opcode, w1 10:9).
    float_ops: dict
    # Opcode 1's mnemonics by w1 10:9, with w1 16 above them where there are more than four.
    scalar_ops: tuple
    # Opcodes 0 and 2-4 repeat up to four times, and w1 15, 14 and 8 step src0, src1 and src2, or
    # w1 21 all of them. They have no write mask and src0 has |x| only. Opcode 6 repeats twice, and
    # each source names its halves. Elsewhere w1 21 tells a repeat count from a write mask.
    float_steps: bool
    # Opcode 7's products (m0, m1) by w1 15:14 and sums (a0, a1) by w1 17:16; None: not decoded.
    efo: tuple
    # Opcodes the core does not have, and what the decoder's message calls them.
    absent: dict
    # NOSCHED also in tests, bitwise instructions, samples and stores (w1 22), register
    # increments (w1 18) and every control instruction (w1 11). A 16-bit test then saturates with
    # w1 18 and an 8-bit one not at all (otherwise with w1 22), w1 22 of a load selects a short form,
    # which the tools refuse, and w1 0 of a store omits the read of the line.
    nosched_all: bool
    # The high-word bits that bypass the data cache and force a line fill.
    bypass_bit: int
    fill_bit: int
    # PCK has a rounding mode and rounds float to float.
    pack_rounds: bool
    # SMP compares with a reference and returns raw samples or information about them.
    sample_queries: bool
    # A program is a chain of phases, each naming the next by PHAS. Such a core also has cache
    # control, monitors, register sources for the increments and an EMIT to the vertex cache.
    phases: bool
    # A local-mode access with an immediate offset needs an increment.
    local_increment: bool
    # Dwords in a row of a PDS program's data; rows of DS0 and DS1 alternate.
    pds_row: int
    # PDS mnemonics and conditions the assembler takes; None: all it knows.
    pds_forms: frozenset


_FLOAT_OPS = {
    (0, 0): ("fmad", 3),
    (0, 1): ("fadm", 3),
    (0, 2): ("fmsa", 3),
    (0, 3): ("fsubflr", 2),
    (2, 0): ("fdp", 2),
    (4, 0): ("fdsx", 2),
    (4, 1): ("fdsy", 2),
}

SGX535 = Core(
    name="sgx535",
    pc_bits=12,
    syncend_even=True,
    mutexes=1,
    partition_step=3,
    mte_forms=("st", "vtx", "prim", None),
    float_ops=_FLOAT_OPS
    | {
        (2, 1): ("fddp", 2),
        (2, 2): ("fddpc", 2),
        (3, 0): ("fmin", 2),
        (3, 1): ("fmax", 2),
        (6, 0): ("fmad16", 3),
    },
    scalar_ops=("frcp", "frsq", "flog", "fexp"),
    float_steps=False,
    efo=None,
    absent={26: "op26", 27: "fnrm"},
    nosched_all=False,
    bypass_bit=19,
    fill_bit=1,
    pack_rounds=False,
    sample_queries=False,
    phases=False,
    local_increment=True,
    pds_row=8,
    pds_forms=None,
)

SGX545 = Core(
    name="sgx545",
    pc_bits=18,
    syncend_even=False,
    mutexes=8,
    partition_step=5,
    mte_forms=("st", "vtx", None, "vtxcut"),
    float_ops=_FLOAT_OPS
    | {
        (2, 1): ("fddp", 3),
        (2, 2): ("fddpc", 3),
        # max(min(s0, s2), s1) and min(max(s0, s1), s2): SGX535's FMIN and FMAX words mean these here.
        (3, 0): ("fmaxmin", 3),
        (3, 1): ("fminmax", 3),
    },
    scalar_ops=("frcp", "frsq", "flog", "fexp", "fsqrt", "fsin", "fcos"),
    float_steps=True,
    efo=(
        (("s0*s2", "s1*s2"), ("s2*s1", "s2*s2"), ("s1*s0", "s2*s2"), ("s1*i0", "s2*i1")),
        (("m0", "m1", "i1", "i0"), ("m0", "s0", "i1", "i0"), ("m0", "i0", "i1", "m1"))
        + (("s0", "s2", "s1", "s2"),),
    ),
    absent={},
    nosched_all=True,
    bypass_bit=1,
    fill_bit=19,
    pack_rounds=True,
    sample_queries=True,
    phases=True,
    local_increment=False,
    pds_row=2,
    pds_forms=frozenset(
        ("", "p0", "if0", "movs", "movsa", "mov32", "add", "mul", "and", "or", "xor", "not")
        + ("shl", "shr", "tstz", "bra", "halt", "alum.u", "alum.s")
    ),
)

CORES = {core.name: core for core in (SGX535, SGX545)}


def add_core_argument(parser):
    parser.add_argument("--core", choices=CORES, required=True, help="the core of the program")
