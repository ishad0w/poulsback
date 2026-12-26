#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Runs resident-main.use, one event task at a time, against a model of memory and registers.

The model has no timing: a load, store or register access takes effect at once. It checks which
registers a task writes, what it leaves in the scratch page and where it fences its stores, not
what a fence or the hardware does."""

from collections import defaultdict
from pathlib import Path
import re
import unittest

SOURCE = Path(__file__).resolve().parents[2] / "kernel/engine/mk/resident-main.use"
MASK = 0xFFFFFFFF
RING, SLOTS, SCRATCH = 0xE0400100, 0xE0400200, 0xE0401000
TA_NOTIFY_SEQ = RING + 64
TWOD, ACTIONS = 0xE0404000, 0xE0408000
IR0_TWOD = 0x4000
IR1_KICK, IR1_TA_FINISHED, IR1_3D = 0x100, 0x200, 0x400010
# struct poulsback_mk_scratch_page, word indices
COMPLETED, KICKS_SERVED, TA3D_JOBS, ACT_ABORT = 0, 1, 9, 10
PENDING_COUNT, PENDING_VA, R3D_DONE_SEQ, CHAIN_LATE = 18, 19, 21, 75
# registers
EVENT_STATUS, HOST_CLEAR, SW_EVENT_REG = 0x12C, 0x134, 75 * 4
TWOD_STATUS, TWOD_ROOM, TWOD_PORT = 0xE04, 0xE18, 0x4000
TA_KICK, R3D_KICK, EVENT_PDS_ENABLE = 0x200, 0x428, 0xA58
PDS_BASE, PDS_TA3D = 0x08040001, 0x08042001
# USE task slots and pixel queues, read as idle
IDLE = {0xAA4: 0xAAAAAAAA, 0xAA8: 0xAAAAAAAA, 0xB08: 0x10000, 0xB14: 0x10000}
NOP = 0x80000000
FENCE = None


def load():
    program, labels, budget = [], {}, False
    for line in SOURCE.read_text().splitlines():
        budget = budget or line.startswith("; Budget 0x40000 iterations")
        text = line.split(";")[0].strip()
        if text.endswith(":"):
            labels[text[:-1]] = len(program)
        elif text:
            # a wait that never ends gives up at once: the budget itself is check-mk.py's
            if budget and text.startswith("limm"):
                text, budget = re.sub(r"#0x40000$", "#0x4", text), False
            program.append(text)
    return program, labels


def write(reg, value, reg2=None, value2=0):
    return (reg >> 2, value, NOP if reg2 is None else reg2 >> 2, value2)


def wait(reg, mask, value):
    return (NOP | 2 << 16 | reg >> 2, mask, value, 0)


class Model:
    PROGRAM, LABELS = load()

    def __init__(self):
        self.memory = defaultdict(int)
        self.registers = defaultdict(int)
        self.writes = []
        # ("store" or "load", address) in the task's order, FENCE where it waits for the stores
        self.order = []

    def scratch(self, index):
        return self.memory[SCRATCH + 4 * index]

    def set_scratch(self, index, value):
        self.memory[SCRATCH + 4 * index] = value

    def quads(self, address, quads):
        for i, word in enumerate(w for quad in quads for w in quad):
            self.memory[address + 4 * i] = word

    def order_of(self, first, last):
        """FIRST, LAST and the fences between them."""
        order = self.order[self.order.index(first) :]
        return [x for x in order[: order.index(last) + 1] if x in (first, FENCE, last)]

    def command(self, *words):
        index = self.memory[RING]
        self.quads(SLOTS + 16 * (index & 63), [words])
        self.memory[RING] = index + 1

    def task(self, ir0=0, ir1=0):
        """One event task; returns the registers it wrote, in order."""
        first = len(self.writes)
        reg = dict(pa0=ir0, pa1=ir1, sa1=RING, sa2=SLOTS, sa3=SCRATCH, sa6=TWOD, sa7=ACTIONS)
        # a loaded register may be read only after the next wdf
        reg["loading"] = {}
        # the task's USE slot
        reg["g22"] = 0
        fence = False
        pc = predicate = 0
        for _ in range(100000):
            text = self.PROGRAM[pc]
            pc += 1
            guard = re.match(r"(!?)p0 ", text)
            if guard:
                if bool(predicate) == bool(guard[1]):
                    continue
                text = text[guard.end() :]
            op, _, rest = text.partition(" ")
            name, *flags = op.split(".")
            args = re.split(r", (?![^\[]*\])", rest)
            if op == "nop.end":
                return self.writes[first:]
            if name == "br":
                pc = self.LABELS[args[0]]
            elif name in ("limm", "mov"):
                reg[args[0]] = self.value(reg, args[1])
            elif name == "imae":
                a, b, c = (self.value(reg, x) for x in args[1:4])
                reg[args[0]] = (a * b + c) & MASK
            elif name in ("and", "or", "xor", "shl", "shr"):
                predicate = self.logic(reg, name, flags, args, predicate)
            elif name in ("ldad", "stad"):
                self.access(reg, name, flags, args)
            elif name == "ldr":
                reg["loading"][args[0]] = self.registers[self.register(reg, args[1])]
            elif name == "str":
                offset, value = self.register(reg, args[0]), self.value(reg, args[1])
                self.writes.append((offset, value))
                self.registers[offset] = value
            elif name == "wdf":
                reg.update(reg["loading"])
                reg["loading"] = {}
                if fence:
                    self.order.append(FENCE)
                fence = False
            elif op == "idf" and args[-1] == "st":
                fence = True
            else:
                # a plain nop too: the source has them only where no task gets
                raise ValueError(f"unknown instruction: {text}")
        raise AssertionError("the task does not end")

    @staticmethod
    def value(reg, text):
        low = text.endswith(".lo")
        text = text.removesuffix(".lo")
        name = text.lstrip("~")
        if name in reg["loading"]:
            raise AssertionError(f"{name} is read before its load is fenced")
        value = int(name[1:], 0) & MASK if name.startswith("#") else reg[name]
        if text.startswith("~"):
            value = ~value & MASK
        return value & 0xFFFF if low else value

    def register(self, reg, text):
        return self.value(reg, text.split("[")[0]) * 4

    def logic(self, reg, name, flags, args, predicate):
        test = next((f for f in flags if f[0] == "t"), None)
        target = args.pop(0) if args[0] != "p0" else None
        if test:
            args.remove("p0")
        a, b = (self.value(reg, x) for x in args)
        result = {
            "and": a & b,
            "or": a | b,
            "xor": a ^ b,
            "shl": a << (b & 31) & MASK,
            "shr": a >> (b & 31),
        }[name]
        if target:
            reg[target] = result
        if test:
            return {"tzero": result == 0, "tnz": result != 0, "tneg": result >> 31}[test]
        return predicate

    def access(self, reg, name, flags, args):
        where, data = (args[1], args[0]) if name == "ldad" else (args[0], args[1])
        base, index = re.fullmatch(r"\[(\w+), #(\d+)\]", where).groups()
        if name == "stad":
            address = self.value(reg, base) + 4 * int(index)
            self.memory[address] = self.value(reg, data)
            self.order.append(("store", address))
            return
        count = 4 if "fetch4" in flags else 1
        address = self.value(reg, base) + (0 if "postinc" in flags else 4 * int(index))
        if "postinc" in flags:
            reg[base] = address + 4 * (count if count > 1 else int(index))
        self.order.append(("load", address))
        for i in range(count):
            reg["loading"][f"r{int(data[1:]) + i}"] = self.memory[address + 4 * i]


class FullPort(defaultdict):
    """Registers whose 2D port has room for 16 words at every third look only."""

    looks = 0

    def __getitem__(self, offset):
        if offset != TWOD_ROOM:
            return super().__getitem__(offset)
        self.looks += 1
        return 0 if self.looks % 3 else 16


class MkProgramTests(unittest.TestCase):
    def test_a_2d_feed_holds_the_commands_behind_it(self):
        # why no host wait may depend on a command sent while a 2D job is fed
        mk = Model()
        mk.registers = FullPort(int)
        mk.quads(TWOD, [(i, i + 1, i + 2, i + 3) for i in range(0, 1024, 4)])
        mk.quads(ACTIONS, [write(R3D_KICK, 1)])
        mk.command(4, 0, 2, 1024)
        mk.command(5, 0, 1, 1)
        writes = mk.task(ir1=IR1_KICK)
        self.assertEqual(writes[:1024], [(TWOD_PORT, i) for i in range(1024)])
        self.assertIn((R3D_KICK, 1), writes[1024:])
        self.assertEqual(mk.registers.looks, 3 * 64)
        self.assertEqual(mk.memory[RING + 4], 2)

    def test_no_register_write_after_an_abort(self):
        mk = Model()
        # TA finished of a job whose Phase 2 waits for an event that never comes
        mk.registers[EVENT_PDS_ENABLE] = PDS_TA3D
        mk.quads(ACTIONS, [wait(EVENT_STATUS, 0x400, 0x400), write(R3D_KICK, 1)])
        mk.set_scratch(PENDING_COUNT, 2)
        mk.set_scratch(PENDING_VA, ACTIONS)
        writes = mk.task(ir1=IR1_TA_FINISHED)
        self.assertEqual(mk.scratch(ACT_ABORT), 0xDEAD0001)
        self.assertEqual(writes, [(EVENT_PDS_ENABLE, 0), (SW_EVENT_REG, 0x4000)])
        # a command the host kicked before it saw the abort: EXEC_TA3D
        mk.quads(ACTIONS + 0x1000, [write(EVENT_PDS_ENABLE, PDS_TA3D, TA_KICK, 1)])
        mk.command(7, 0x1000, 1, 0)
        self.assertEqual(mk.task(ir1=IR1_KICK), [])
        self.assertEqual(mk.memory[RING + 4], 0)
        # no event acts either, and each task only counts itself
        before = dict(mk.memory)
        for ir0, ir1 in ((0, IR1_TA_FINISHED), (0, IR1_3D), (IR0_TWOD, 0), (IR0_TWOD, 0x400310)):
            self.assertEqual(mk.task(ir0, ir1), [])
            before[SCRATCH + 4 * KICKS_SERVED] += 1
        self.assertEqual(dict(mk.memory), before)
        # after the re-arm the same command runs
        mk.set_scratch(ACT_ABORT, 0)
        self.assertIn((TA_KICK, 1), mk.task(ir1=IR1_KICK))
        self.assertEqual(mk.memory[RING + 4], 1)

    def test_a_2d_port_without_room_ends_in_an_abort(self):
        aborted = [(EVENT_PDS_ENABLE, 0), (SW_EVENT_REG, 0x4000)]
        # a ring command is retired
        mk = Model()
        mk.command(4, 0, 2, 16)
        mk.command(4, 0, 2, 16)
        self.assertEqual(mk.task(ir1=IR1_KICK), aborted)
        self.assertEqual((mk.scratch(ACT_ABORT), mk.memory[RING + 4]), (0xDEAD0001, 1))
        # a queued job that starts at the 2D end of the one before it was retired already
        mk = Model()
        mk.registers[TWOD_ROOM] = 16
        mk.command(4, 0, 2, 16)
        mk.command(4, 0, 2, 16)
        self.assertEqual(mk.task(ir1=IR1_KICK), [(TWOD_PORT, 0)] * 16)
        mk.registers.update({TWOD_ROOM: 0, TWOD_STATUS: 2})
        self.assertEqual(mk.task(ir0=IR0_TWOD)[-2:], aborted)
        self.assertEqual((mk.scratch(ACT_ABORT), mk.memory[RING + 4]), (0xDEAD0001, 2))

    def test_a_command_that_aborts_is_retired_and_nothing_behind_it_runs(self):
        # The host waits for read_idx, then looks at act_abort: the word is stored and fenced first.
        for opcode, args in ((5, (0, 2)), (7, (2, 1)), (8, (1, 1))):
            with self.subTest(opcode=opcode):
                mk = Model()
                mk.quads(ACTIONS, [wait(EVENT_STATUS, 0x400, 0x400), write(R3D_KICK, 1)])
                mk.command(opcode, 1, *args)
                mk.command(5, 1, 0, 2)
                writes = mk.task(ir1=IR1_KICK)
                self.assertEqual(writes, [(EVENT_PDS_ENABLE, 0), (SW_EVENT_REG, 0x4000)])
                self.assertEqual(mk.scratch(ACT_ABORT), 0xDEAD0001)
                self.assertEqual((mk.memory[RING + 4], mk.scratch(COMPLETED)), (1, 0))
                abort, index = ("store", SCRATCH + 4 * ACT_ABORT), ("store", RING + 4)
                self.assertEqual(mk.order_of(abort, index), [abort, FENCE, index])

    def test_a_hand_off_is_counted_and_fenced_before_the_doorbell_is_read(self):
        # The host does the reverse: it writes ta_notify_seq, then reads ta3d_jobs.
        for wanted, last in ((1, [(SW_EVENT_REG, 0x4000)]), (2, [])):
            with self.subTest(wanted=wanted):
                mk = Model()
                mk.registers[EVENT_PDS_ENABLE] = PDS_TA3D
                mk.set_scratch(PENDING_COUNT, 1)
                mk.set_scratch(PENDING_VA, ACTIONS)
                mk.quads(ACTIONS, [write(R3D_KICK, 1)])
                mk.memory[TA_NOTIFY_SEQ] = wanted
                self.assertEqual(mk.task(ir1=IR1_TA_FINISHED), [(R3D_KICK, 1), *last])
                jobs, doorbell = ("store", SCRATCH + 4 * TA3D_JOBS), ("load", TA_NOTIFY_SEQ)
                self.assertEqual(mk.scratch(TA3D_JOBS), 1)
                self.assertEqual(mk.order_of(jobs, doorbell), [jobs, FENCE, doorbell])

    def test_arm_next_3d_runs_one_quad(self):
        # Phase 2 stands right behind it, for the end of the raster and the TA
        mk = Model()
        kick = write(EVENT_PDS_ENABLE, PDS_TA3D, TA_KICK, 1)
        mk.quads(ACTIONS, [kick, write(R3D_KICK, 1)])
        mk.command(8, 0, 1, 1)
        self.assertEqual(mk.task(ir1=IR1_KICK), [(EVENT_PDS_ENABLE, PDS_TA3D), (TA_KICK, 1)])
        self.assertEqual((mk.scratch(PENDING_COUNT), mk.scratch(PENDING_VA)), (1, ACTIONS + 16))
        self.assertEqual((mk.memory[RING + 4], mk.scratch(COMPLETED)), (1, 1))

    def test_a_late_chain_command_is_retired_after_phase_1(self):
        # its completion has passed: it starts at once and the ring goes on behind it
        mk = Model()
        mk.registers.update({**IDLE, EVENT_PDS_ENABLE: PDS_BASE})
        mk.set_scratch(R3D_DONE_SEQ, 5)
        mk.quads(ACTIONS, [write(TA_KICK, 1), write(R3D_KICK, 1)])
        mk.quads(ACTIONS + 0x1000, [write(TWOD_PORT, 7)])
        mk.command(9, 1 << 16, 1 | 1 << 16, 5)
        mk.command(5, 0x1000, 0, 1)
        writes = mk.task(ir1=IR1_KICK)
        self.assertEqual(writes, [(TA_KICK, 1), (TWOD_PORT, 7), (SW_EVENT_REG, 0x4000)])
        self.assertEqual((mk.scratch(CHAIN_LATE), mk.scratch(PENDING_COUNT)), (1, 1))
        self.assertEqual((mk.memory[RING + 4], mk.scratch(COMPLETED)), (2, 2))


if __name__ == "__main__":
    unittest.main()
