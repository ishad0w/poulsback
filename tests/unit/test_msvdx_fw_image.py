#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Behaviour of the MSVDX firmware image against a host model.

A small model of the MTX runs the assembled image instruction by instruction
(the subset of tools/mtx_assemble.py; condition flags as the Meta HTP reference
defines them, carry set = unsigned lower). The host side follows the driver's
contract: msvdx_ring_plan_words padding on the to-MTX ring and the per-word
wrapping reader of poulsback_msvdx_hw_pop_reply (docs/internals/video/protocol.md).
"""

import importlib.util
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import mtx_assemble as mtx  # noqa: E402

spec = importlib.util.spec_from_file_location("check_msvdx_fw", TOOLS / "check-msvdx-fw.py")
check_fw = importlib.util.module_from_spec(spec)
sys.modules["check_msvdx_fw"] = check_fw
spec.loader.exec_module(check_fw)

# The model runs the shipped sources with the slice engine's event-wait bound
# scaled down (slice.s EVENT_POLLS, 0x400000 reads) to MODEL_EVENT_POLLS, so an
# expired wait costs seconds of model time; EventBoundTests proves the two
# images differ only in the loads of that constant.
SHIPPED_EVENT_POLLS = 0x400000
MODEL_EVENT_POLLS = 0x40000
EVENT_POLLS_LINE = ".equ EVENT_POLLS, {:#x}"
_MODEL_TREE = tempfile.TemporaryDirectory(prefix="pb-msvdx-model.")


def _model_sources():
    """kernel/video/fw with the scaled bound, beside the headers abi.s reads."""
    root = Path(_MODEL_TREE.name)
    fw = root / "kernel/video/fw"
    if not fw.exists():
        shutil.copytree(check_fw.FW_DIR, fw)
        shutil.copy(check_fw.FW_DIR.parent / "poulsback_msvdx_regs.h", fw.parent)
        (root / "src/video").mkdir(parents=True)
        for header in ("msvdx_proto.h", "msvdx_firmware.h", "msvdx_cmd.h"):
            shutil.copy(ROOT / "src/video" / header, root / "src/video")
        slice_s = fw / "slice.s"
        text = slice_s.read_text()
        shipped = EVENT_POLLS_LINE.format(SHIPPED_EVENT_POLLS)
        if text.count(shipped) != 1:
            raise AssertionError(f"slice.s lacks {shipped!r}")
        slice_s.write_text(text.replace(shipped, EVENT_POLLS_LINE.format(MODEL_EVENT_POLLS)))
    return fw


def model_build(variant="completed"):
    return check_fw.build(_model_sources(), variant)


MASK = 0xFFFFFFFF
RENDER, INIT = 0x81, 0x80
COMPLETED, FAILED, UNSUPPORTED, PANIC = 0xC0, 0xC5, 0xC6, 0xC7
NO_RESPONSE, HOST_INT, VLD = 0x2000, 0x4000, 0x800
IRQ_MTX = 0x4000  # MSVDX_IRQ_MTX
PD = 0x0123_4000  # the page directory the host model binds and stamps
DESC_VA = 0x4A28_1230  # byte VA of a render's control-allocation descriptor list
# DMA (spec A5, dma.s).
CONTROL, SELECT = 0x0600, 0x1000  # MSVDX_CONTROL, DMAC_CH0_SELECT
CDMAC, CDMAA, CDMAC_ENABLE, CDMAC_TO_MEMORY = 0x0340, 0x0344, 0x10000, 0x20000
LIST_IRQ, LIST_START = 0x8040_0000, 0x8044_0000
LIST_FIN = 1 << 21
DMAC = {
    0: 0x0500,
    2: 0x0540,
}  # channel base; SETUP +0, COUNT +4, PERIPH +8, IRQ_STAT +0xc, PER_HOLD +0x18
SR_CONTROL, SR_BYTES, SR_RESP, SR_CMD = 0x0818, 0x081C, 0x085C, 0x0864  # VEC shift register
INTERRUPT_CLEAR = 0x060C
# Slice engine (spec A6): status/clear, RENDEC read port, ENTDEC information.
STATUS, CLEAR = 0x0608, 0x060C
RENDEC_READ, ENTDEC_INFO = 0x0898, 0x08AC
EV_FE_END, EV_MTXBLOCK = 0x1, 0x40
EV_PICTURE_DONE, EV_SLICE_DONE, EV_FLUSH_DONE = 0x20000, 0x40000, 0x80000
EVENT_BITS = EV_FE_END | EV_MTXBLOCK | EV_PICTURE_DONE | EV_SLICE_DONE | EV_FLUSH_DONE


class Mtx:
    """The MTX core for our instruction subset, with MMIO and data RAM."""

    def __init__(self, image):
        self.image = image
        self.code = {a: (f, fl, len(u)) for a, u, f, fl in mtx.decode(image.text)}
        self.c = image.constants
        self.regs = {}
        self.flags = dict(z=0, n=0, c=0, v=0)
        self.mmio = {}
        self.writes = []  # (register offset, value) in order
        self.ram = bytearray(image.data) + bytes(
            self.c["DATA_LIMIT"] - image.data_base - len(image.data)
        )
        self.pc = mtx.TEXT_BASE
        # Trigger unit (spec A9): the level flag, the interrupt-level kick
        # count (the host's MSVDX_MTX_KICKI writes) and the interrupt-level mask.
        self.istat = 0  # reset leaves the MTX at background level (boot.s checks it)
        self.kicks = 0
        self.txmaski = 0
        self.blocked = False
        # Command window (spec A4): MSVDX_COMMAND_SPACE reads 0 for the
        # next cmd_space_wait reads, then 1 (room); 0 for good once cmd_room
        # (if set) reads of 1 are used up.
        self.cmd_space_wait = 0
        self.cmd_room = None
        # RENDEC write port (spec A6): MSVDX_RENDEC_SPACE shows bit 0 (room
        # for one word) unless rendec_wait reads are still due or rendec_room
        # (if set) is used up; other bits read as rendec_other_bits.
        self.rendec_wait = 0
        # DMA controller: a list start (COUNT <- LIST_START) on a channel. A
        # channel-0 start with DMAC_CH0_SELECT clear is a core-DMA transfer: the
        # list at SETUP (lists: byte VA -> words) lands in local RAM at the
        # window offset in CDMAA, CDMAC's word count of it. Then LIST_FIN is
        # set, unless dma_hang (True: every start; "stream": starts with the
        # select bit set). dma_starts records (channel, PER_HOLD, SETUP,
        # PERIPH, select bit) per start.
        self.lists = {}
        # Co-processor 0 port (video-firmware-isa.md): writes in order; the read
        # port's pair (what it returns is inferred; the image discards it).
        self.copro_writes = []
        self.copro_read = (0, 0)
        # VEC_SHIFTREG_COPRO_RESP_MSWRD shows SR_RESP_VALID (bit 31) once
        # copro_resp_wait reads are used up; never while copro_resp_hang.
        self.copro_resp_wait = 0
        self.copro_resp_hang = False
        self.dma_starts = []
        self.dma_hang = False
        self.rendec_room = None
        self.rendec_other_bits = 0x20  # not room (bit 0), not a word to read (bit 4)
        # Slice engine (spec A6): the words written to the RENDEC, the words
        # waiting at its read port, and the events a front-end start sets off.
        # events: None = the normal order (FE end, each pending token back,
        # slice done, picture done when the FE reached the last macroblock), or
        # a list of status masks and "token" (the next token comes back with
        # bit 6). An event appears on a status read with no event bit set.
        self.rendec_written = []
        self.rendec_returned = 0
        self.rendec_read = []
        self.events = None
        self.event_queue = []
        self.entdec_script = []
        # A codec-change token pushed while no front end runs (the back end is
        # idle between jobs) comes straight back once a RENDEC flush
        # (RENDEC_CONTROL0 <- 2) followed it; a test's event list then counts
        # only the job's other tokens (early_tokens are taken off it).
        self.early_tokens = 0
        self.rendec_flushed = 0  # RENDEC words written before the last flush
        # False: a codec-change token comes back only after the front end
        # started (the back end still busy at COMPLETION).
        self.codec_early = True
        # Slice overlap (spec A6): a job may return before its
        # VDEB slice done. That slice done stays due: at the next front-end
        # start it comes first, before the new job's events (the default
        # order). event_jobs: per front-end start, a whole event list instead
        # (taken in order before events; a pending slice's done is then
        # wherever the list puts it). clear_log: each INTERRUPT_CLEAR write
        # with the words then waiting at the RENDEC read port.
        self.event_jobs = []
        self.clear_log = []
        # True: the next queued event is released once its own bit is clear,
        # with other event bits still latched (bits 0, 6 and 18
        # latch independently). False: only when no event bit is latched.
        self.independent = False
        # A sync later slice's events start at the flush after its
        # restore-point token, before its front end (spec A6 step 4): the back
        # end reaches its tokens without front-end data. Until the front-end
        # start (fe_held), a queued EV_FE_END is not released.
        self.fe_held = False

    def start_front_end(self, front_end=True):
        """The job's events from here: at its front-end start, or (front_end
        False) at its restore-point token's flush, its tokens then first."""
        self.fe_held = not front_end
        if self.entdec_script:  # the macroblock this job's front end reaches
            self.mmio[ENTDEC_INFO] = self.entdec_script.pop(0) << 16
        pending = self.rendec_written[self.rendec_returned :]
        tokens = sum(1 for w in pending if w == 0x0001001B)
        carry = [e for e in self.event_queue if e == EV_SLICE_DONE]
        if self.event_jobs or self.events is not None:
            self.event_queue = list(self.event_jobs.pop(0) if self.event_jobs else self.events)
            for _ in range(self.early_tokens):
                if "token" in self.event_queue:
                    self.event_queue.remove("token")
            self.early_tokens = 0
            return
        self.early_tokens = 0
        info = self.mmio.get(ENTDEC_INFO, 0) >> 16
        last = self.load(self.image.symbols["msg_buf"][1] + 24) >> 16
        back = ["token"] * tokens
        fe = [EV_FE_END] + back if front_end else back + [EV_FE_END]
        self.event_queue = carry + fe + [EV_SLICE_DONE]
        if info == last:
            self.event_queue.append(EV_PICTURE_DONE)

    def next_event(self):
        status = self.mmio.get(STATUS, 0)
        if self.fe_held and self.event_queue and self.event_queue[0] == EV_FE_END:
            return
        if self.independent and self.event_queue:
            first = self.event_queue[0]
            if status & (EV_MTXBLOCK if first == "token" else first):
                return
        elif status & EVENT_BITS:
            return
        if not self.event_queue:
            if not self.codec_early:
                return
            words = self.rendec_written[self.rendec_returned : self.rendec_flushed]
            for i in range(len(words) - 1):
                if words[i] == 0x0001001B and words[i + 1] == 0x10000000:  # codec change, idle
                    self.rendec_read += words[i : i + 5]
                    self.rendec_returned += i + 5
                    self.early_tokens += 1
                    self.mmio[STATUS] = status | EV_MTXBLOCK
                    return
            return
        event = self.event_queue.pop(0)
        if event == "token":
            words = self.rendec_written[self.rendec_returned :]
            start = words.index(0x0001001B)
            self.rendec_read += words[start : start + 5]
            self.rendec_returned += start + 5
            event = EV_MTXBLOCK
        self.mmio[STATUS] = status | event

    def core_read(self, unit, idx):
        if (unit, idx) == ("CT", 2):  # TXSTATUS: ISTAT is bit 16
            return self.istat << 16
        if unit == "TR" and idx in (2, 3):  # TXSTATI, TXMASKI
            if not self.istat:
                raise AssertionError(
                    f"interrupt-level register read at background level, pc {self.pc:#x}"
                )
            if idx == 3:
                return self.txmaski
            if not self.txmaski & 0x2:
                raise AssertionError(
                    "TXSTATI wait with the kick trigger disabled: it never returns"
                )
            if not self.kicks:
                return None  # blocks until a kick
            self.kicks -= 1
            return self.kicks << 16 | 0x2
        raise AssertionError(f"model has no rule for reading {unit}.{idx}")

    def core_write(self, unit, idx, value):
        if (unit, idx) != ("TR", 3) or not self.istat:
            raise AssertionError(f"core register write {unit}.{idx} at level {self.istat}")
        self.txmaski = value

    def dma_start(self, ch, base):
        get = self.mmio.get
        select = get(CONTROL, 0) & SELECT
        self.dma_starts.append((ch, get(base + 0x18), get(base), get(base + 8), select))
        if self.dma_hang is True or (self.dma_hang == "stream" and select):
            return
        if ch == 0 and not select:
            control = get(CDMAC, 0)
            if not control & CDMAC_ENABLE:
                raise AssertionError("core-DMA start without the core DMA enabled")
            n = control & 0xFFFF
            at = self.c["MSVDX_FW_DATA_BASE"] + get(CDMAA, 0) - self.image.data_base
            if control & CDMAC_TO_MEMORY:  # a context save: local RAM to the list's memory
                self.lists[get(base)] = list(struct.unpack_from(f"<{n}I", self.ram, at))
            else:
                words = (self.lists.get(get(base), []) + [0] * n)[:n]
                for i, w in enumerate(words):
                    struct.pack_into("<I", self.ram, at + 4 * i, w & MASK)
            self.mmio[CDMAC] = control & 0xFFFF  # enable clears when it is done
        self.mmio[base + 0xC] = get(base + 0xC, 0) | LIST_FIN

    def reg(self, unit, idx):
        return self.regs.get((unit, idx), 0)

    def load(self, addr):
        if addr & 3:
            raise AssertionError(f"unaligned load {addr:#x}")
        if 0x04800000 <= addr < 0x04810000:
            reg = addr - 0x04800000
            if reg == SR_RESP:
                if self.copro_resp_hang or self.copro_resp_wait:
                    self.copro_resp_wait = max(0, self.copro_resp_wait - 1)
                    return 0x0000_1234
                return 0x8000_1234
            if reg == self.c["MSVDX_RENDEC_SPACE"]:
                read = 0x10 if self.rendec_read else 0
                if self.rendec_room == 0 or self.rendec_wait:
                    self.rendec_wait = max(0, self.rendec_wait - 1)
                    return self.rendec_other_bits | read
                if self.rendec_room is not None:
                    self.rendec_room -= 1
                return self.rendec_other_bits | read | 1
            if reg == RENDEC_READ:
                if not self.rendec_read:
                    raise AssertionError("RENDEC read with no word waiting")
                return self.rendec_read.pop(0)
            if reg == STATUS:
                self.next_event()
            if reg == self.c["MSVDX_COMMAND_SPACE"]:
                if self.cmd_room == 0 or self.cmd_space_wait:
                    self.cmd_space_wait = max(0, self.cmd_space_wait - 1)
                    return 0
                if self.cmd_room is not None:
                    self.cmd_room -= 1
                return 1
            return self.mmio.get(reg, 0)
        off = addr - self.image.data_base
        if not 0 <= off < len(self.ram):
            raise AssertionError(f"load outside the windows {addr:#x} at {self.pc:#x}")
        return struct.unpack_from("<I", self.ram, off)[0]

    def store(self, addr, value):
        if addr & 3:
            raise AssertionError(f"unaligned store {addr:#x}")
        if 0x04800000 <= addr < 0x04810000:
            reg = addr - 0x04800000
            if reg == self.c["MSVDX_INTERRUPT_STATUS"]:
                # An MTX store sets the bits written and leaves the others
                # (spec A9, inferred).
                value |= self.mmio.get(reg, 0)
            prev = self.mmio.get(reg)
            self.mmio[reg] = value
            self.writes.append((reg, value))
            if reg == CLEAR:
                self.mmio[STATUS] = self.mmio.get(STATUS, 0) & ~value
                self.clear_log.append((value, len(self.rendec_read)))
            if reg == RENDEC_DATA:
                self.rendec_written.append(value)
            if reg == RENDEC_CONTROL0 and value == 2:
                pushed = self.rendec_written[self.rendec_flushed :]
                self.rendec_flushed = len(self.rendec_written)
                if pushed[-5:-3] == [0x0001001B, RESTORE_POINT]:
                    self.start_front_end(front_end=False)
            if reg == VEC_CONTROL and value & 1:
                if self.fe_held:
                    self.fe_held = False
                else:
                    self.start_front_end()
            for ch, base in DMAC.items():
                if reg == base + 4 and value == LIST_START:
                    if prev != LIST_IRQ:
                        raise AssertionError(
                            f"channel {ch} started without the list-interrupt write"
                        )
                    self.dma_start(ch, base)
            return
        off = addr - self.image.data_base
        if not 0 <= off < len(self.ram):
            raise AssertionError(f"store outside the windows {addr:#x} at {self.pc:#x}")
        struct.pack_into("<I", self.ram, off, value)

    def compare(self, a, b, subtract=True):
        r = (a - b) & MASK if subtract else a & b
        self.flags = dict(
            z=int(r == 0),
            n=r >> 31,
            c=int(subtract and a < b),
            v=int(subtract and ((a ^ b) & (a ^ r)) >> 31),
        )

    def taken(self, cc):
        z, n, c, v = (self.flags[k] for k in "zncv")
        return (
            True, z, not z, c, not c, n, not n, v, not v,
            not c and not z, c or z, n == v, n != v, not z and n == v, z or n != v, False,
        )[cc]  # fmt: skip

    def step(self):
        form, f, n = self.code[self.pc]
        nxt = self.pc + 4 * n  # one 16-bit unit = 4 execution addresses
        key = form.key
        dunit = f"D{f['du']}" if "du" in f else None
        self.blocked = False
        if key == "nop":
            pass
        elif key == "rth":
            self.istat ^= 1
        elif key == "mov_uu":
            dst = (mtx.XCODE_UNIT[f["ud"]], f["rd"])
            src = (mtx.XCODE_UNIT[f["us"]], f["rs"])
            if src[0] in mtx.CORE_REGS:
                value = self.core_read(*src)
                if value is None:
                    self.blocked = True
                    return
                self.regs[dst] = value
            else:
                self.core_write(*dst, self.regs.get(src, 0))
        elif key in ("bcc", "callr"):
            target = self.pc + 4 * mtx._sext(f["o"], form.widths["o"])
            if key == "callr":
                self.regs[(mtx.CODE_UNIT[f["bu"]], f["rr"])] = nxt
                nxt = target
            elif self.taken(f["cc"]):
                nxt = target
        elif key == "mov_pc":
            nxt = self.reg(mtx.CODE_UNIT[f["bu"]], f["rs"])
        elif key in ("getd", "setd"):
            base = self.reg(mtx.CODE_UNIT[f["ba"]], f["rb"])
            addr = (base + 4 * mtx._sext(f["o"], form.widths["o"])) & MASK
            data = (mtx.CODE_UNIT[f["bd"]], f["rd"])
            if key == "getd":
                self.regs[data] = self.load(addr)
            else:
                self.store(addr, self.regs.get(data, 0))
        elif key == "cpwl":  # co-processor 0 write of {D0FrT, D1Ar5}
            self.copro_writes.append((self.reg("D0", 4), self.reg("D1", 1)))
        elif key == "cprl":  # co-processor 0 read port into {D0Ar6, D1Ar3}
            self.regs[("D0", 1)], self.regs[("D1", 2)] = self.copro_read
        elif key.startswith(("cmp_", "tst_")):
            a = self.reg(dunit, f["rs"])
            b = self.reg(dunit, f["rt"]) if key.endswith("_rr") else f["i"]
            self.compare(a, b, key.startswith("cmp"))
        else:
            unit = dunit or f"A{f['au']}"
            dst = (unit, f["rd"])
            value = check_fw._alu(form, f, self.regs, dst)
            if value is None:
                raise AssertionError(f"model has no rule for {key}")
            self.regs[dst] = value & MASK
        self.pc = nxt

    def run(self, until, budget=200000):
        for _ in range(budget):
            if until(self):
                return
            self.step()
        raise AssertionError(f"no progress: pc {self.pc:#x} ({self.image.function_at(self.pc)})")


class Host:
    """The driver's side of the comms area and both rings."""

    def __init__(self, variant="completed", stale_status=0):
        self.image = model_build(variant)
        self.mtx = Mtx(self.image)
        c = self.image.constants
        self.c = c
        # Bits the previous firmware left latched in INTERRUPT_STATUS (a reload).
        self.mtx.mmio[STATUS] = stale_status
        # The host binds the directory before it starts the MTX (hw_setup_mmu_rendec).
        self.mtx.mmio[c["MSVDX_MMU_DIR_LIST_BASE0"]] = PD
        self.mtx.lists[DESC_VA] = list(HOST_STREAM)
        self.mtx.run(lambda m: m.mmio.get(c["COMMS_SIGNATURE"]) == c["MSVDX_FW_SIGNATURE"])
        self.to_mtx_words = c["TO_MTX_WORDS"]
        self.to_host_words = c["TO_HOST_WORDS"]
        self.to_mtx_off = c["COMMS_FW_STATUS"] - 4 * self.to_mtx_words
        self.to_host_off = self.to_mtx_off - 4 * self.to_host_words
        self.wr = 0
        self.settle()

    def comms(self, name):
        return self.mtx.mmio.get(self.c[name], 0)

    def idle_wait(self, m):
        return m.blocked and not m.kicks  # asleep, with no kick to wake it

    def settle(self):
        """Run the firmware until it polls an empty ring again, then take the
        interrupt like the driver's handler (clear through INTERRUPT_CLEAR)."""
        self.mtx.run(
            lambda m: self.idle_wait(m)
            and self.comms("COMMS_TO_MTX_RD") == self.wr
            and self.comms("COMMS_FW_STATUS") == 1
        )
        self.ack()

    def ack(self):
        status = self.c["MSVDX_INTERRUPT_STATUS"]
        self.mtx.mmio[status] = self.mtx.mmio.get(status, 0) & ~self.c["MSVDX_IRQ_MTX"]

    def irqs(self):
        """Host interrupts raised so far: stores into MSVDX_INTERRUPT_STATUS."""
        return [v for r, v in self.mtx.writes if r == self.c["MSVDX_INTERRUPT_STATUS"]]

    def send(self, words, wait=True):
        """Plan like msvdx_ring_plan_words: pad to the ring end when the envelope would wrap."""
        n, k = self.to_mtx_words, len(words)
        rd = self.comms("COMMS_TO_MTX_RD")
        pad = n - self.wr if self.wr + k > n else 0
        free = (rd + n - self.wr - 1) % n
        assert pad + k <= free, "to-MTX ring full in the model"
        out = ([4 * pad] + [0] * (pad - 1) if pad else []) + list(words)
        w = self.wr
        for word in out:
            self.mtx.mmio[self.to_mtx_off + 4 * w] = word
            w = (w + 1) % n
        self.wr = w
        self.mtx.mmio[self.c["COMMS_TO_MTX_WRT"]] = w
        self.mtx.kicks += 1  # MSVDX_MTX_KICKI after the write index
        if wait:
            self.settle()

    def replies(self):
        """Drain the to-host ring like poulsback_msvdx_hw_pop_reply."""
        out, n = [], self.to_host_words
        while True:
            rd, wr = self.comms("COMMS_TO_HOST_RD"), self.comms("COMMS_TO_HOST_WRT")
            if rd == wr:
                return out
            w0 = self.mtx.mmio[self.to_host_off + 4 * rd]
            words = []
            for _ in range((w0 & 0xFF) // 4):
                words.append(self.mtx.mmio[self.to_host_off + 4 * rd])
                rd = (rd + 1) % n
            self.mtx.mmio[self.c["COMMS_TO_HOST_RD"]] = rd
            out.append(words)


# The stream every render of the host model carries unless a test sets its own:
# SR_SETUP (flags, bit offset, bytes, list) and COMPLETION (spec A4).
HOST_STREAM = [0xB << 28 | 1, 0, 0x400, 0xA << 28 | 0x300, 0x6 << 28]


# The default render is async (ASYNC_MODE 1, as our VA driver's MPEG-2): no
# context save or restore; the save/restore tests pass a sync mode.
ASYNC1 = 1 << 13


def render(fence, flags=VLD | HOST_INT, ptd=PD, ctrl_bytes=4 * len(HOST_STREAM), context=1,
           mode=ASYNC1, lldma=DESC_VA):  # fmt: skip
    return [32 | RENDER << 8 | ctrl_bytes << 16, ptd, lldma, context, fence, mode, 0, flags]


class BootTests(unittest.TestCase):
    def test_boot_writes_its_own_words_then_the_signature(self):
        host = Host()
        c = host.c
        writes = [r for r, _ in host.mtx.writes]
        sig = writes.index(c["COMMS_SIGNATURE"])
        # Only main_loop's idle bit follows the signature.
        self.assertEqual(writes[sig + 1 :], [c["COMMS_FW_STATUS"]])
        self.assertEqual((host.to_mtx_words, host.to_host_words), (194, 97))
        self.assertEqual(host.to_mtx_off, 0x2FD0 - 4 * 194)
        # Boot writes only comms words the firmware owns, and clears every
        # interrupt status bit (measured on a device).
        owned = {c[n] for n in ("COMMS_FW_STATUS", "COMMS_SIGNATURE",
                                "COMMS_TO_HOST_WRT", "COMMS_TO_MTX_RD")}  # fmt: skip
        owned.add(CLEAR)
        # The decoding variant also sets the VEC local-RAM layout once, in
        # Intel's order (spec A1): VDMC residual control, the circular
        # buffer, bitplane and command-store bases, the store size, VEC_CONTROL.
        layout = [(0x0434, 0), (0x08DC, 0x740), (0x08E0, 0x6C0), (0x08E4, 0x440), (0x08E8, 0x50),
                  (0x0800, 0x100)]  # fmt: skip
        self.assertEqual([w for w in host.mtx.writes if w[0] not in owned], layout)
        self.assertLess(writes.index(0x0800), writes.index(CLEAR))
        self.assertEqual(host.comms("COMMS_FW_STATUS"), 1)
        self.assertEqual(host.replies(), [])


class MessageTests(unittest.TestCase):
    def test_render_completes_with_its_fence(self):
        host = Host()
        host.send(render(0x1234))
        # The status word is the render's flags word; HOST_INT asks for the interrupt.
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 0x1234, VLD | HOST_INT]])
        self.assertEqual(host.irqs(), [IRQ_MTX])
        self.assertEqual(host.comms("COMMS_MSG_COUNTER"), 1)
        self.assertEqual(host.comms("COMMS_FW_STATUS"), 1)

    def test_a_completed_job_clears_the_fatal_mark(self):
        # Every failure after the first token is fatal; a job
        # that ends well clears the mark, so the next failure is judged anew.
        host = Host()
        host.send(render(0x1234))
        host.send(render(0x1235))
        self.assertEqual([r[0] for r in host.replies()], [12 | COMPLETED << 8] * 2)
        self.assertEqual(host.mtx.load(host.image.symbols["ctrl_fatal"][1]), 0)

    def test_a_timeout_after_the_first_token_is_fatal(self):
        # A bounded wait in the slice engine (here the RENDEC
        # flush) fails with CMD_FAILED, then HW_PANIC, then park.
        host = Host()
        host.mtx.mmio[0x089C] = 0x400  # the RENDEC never ready to flush
        host.send(render(7), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt", budget=20_000_000)
        replies = host.replies()
        self.assertEqual([r[0] >> 8 for r in replies], [FAILED, PANIC])
        # PANIC +4 (ours): the expired wait's site << 12 | register, << 8, then
        # CTRL_E_TIMEOUT: TOKEN_FLUSH's ready wait (site 7) on MSVDX_RENDEC_STATUS,
        # before any slice event (slice_state 0), no slice pending.
        self.assertEqual(replies[1][1], (7 << 12 | 0x089C) << 8 | 7)

    def test_boot_clears_bits_the_previous_firmware_left(self):
        # Measured: after Intel's decode and a reload, latched event
        # bits (a token, slice and picture done) must not reach the first job.
        # Boot clears every bit, as Intel's init does (spec A6).
        host = Host(stale_status=EV_MTXBLOCK | EV_SLICE_DONE | EV_PICTURE_DONE | 1 << 20)
        self.assertIn((CLEAR, 0xFFFFFFFF), host.mtx.writes)
        host.send(render(3, VLD | HOST_INT))
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 3, VLD | HOST_INT]])

    def test_the_codec_reset_lands_before_the_front_end_starts(self):
        # Spec A6: the codec-change token back by
        # COMPLETION has its codec_reset (bit 20, VEC_CONTROL <- 0x100) before
        # COMPLETION's VEC_CONTROL write, which keeps bit 8 and sets bit 0.
        host = Host()
        host.send(render(0x1234))
        writes = host.mtx.writes
        reset = writes.index((VEC_CONTROL, 0x100))
        start = next(i for i, (r, v) in enumerate(writes) if r == VEC_CONTROL and v & 1)
        self.assertLess(reset, start)
        self.assertEqual(writes[start][1] & 0x101, 0x101)

    def test_no_response_renders_stay_silent(self):
        host = Host()
        host.send(render(1, VLD | NO_RESPONSE | 1))
        host.send(render(2, VLD | NO_RESPONSE))
        host.send(render(3, VLD | HOST_INT))
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 3, VLD | HOST_INT]])
        self.assertEqual(host.irqs(), [IRQ_MTX])
        # The counter counts replies written, not envelopes taken (spec A2).
        self.assertEqual(host.comms("COMMS_MSG_COUNTER"), 1)

    def test_completed_without_host_int_does_not_interrupt(self):
        host = Host()
        host.send(render(4, VLD))
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 4, VLD]])
        self.assertEqual(host.irqs(), [])

    def test_failed_variant_never_signals_completion(self):
        host = Host("failed")
        host.send(render(7, VLD | NO_RESPONSE | 1))
        host.send(render(8))
        # The status word is the interrupt status snapshot: clear, the host acked.
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 7, 0], [12 | FAILED << 8, 8, 0]])
        self.assertEqual(host.irqs(), [IRQ_MTX, IRQ_MTX])
        # The fault-injection image touches no decode hardware.
        decode = [r for r, _ in host.mtx.writes if 0x0340 <= r < 0x0348 or 0x0400 <= r < 0x0600
                  or r in (0x0600, 0x0664, 0x0670) or 0x0800 <= r < 0x2000]  # fmt: skip
        self.assertEqual((decode, host.mtx.dma_starts), ([], []))

    def test_failed_status_is_the_interrupt_snapshot(self):
        host = Host("failed")
        host.send(render(1), wait=False)
        host.send(render(2), wait=False)
        host.settle()  # the host takes the interrupt only after both replies
        self.assertEqual([w[2] for w in host.replies()], [0, IRQ_MTX])

    def test_interrupt_is_one_set_only_store_after_the_write_index(self):
        host = Host()
        # A host-owned bit outside the error set (bit 5; bit 8 would be an MMU fault).
        host.mtx.mmio[host.c["MSVDX_INTERRUPT_STATUS"]] = 0x0020
        before = len(host.mtx.writes)
        host.send(render(5), wait=False)
        host.mtx.run(lambda m: host.irqs())
        regs = [r for r, _ in host.mtx.writes[before:]]
        c = host.c
        self.assertLess(regs.index(c["COMMS_TO_HOST_WRT"]), regs.index(c["MSVDX_INTERRUPT_STATUS"]))
        self.assertEqual(host.mtx.mmio[c["MSVDX_INTERRUPT_STATUS"]], 0x0020 | IRQ_MTX)

    def test_other_messages_are_unsupported(self):
        host = Host()
        host.send([8 | INIT << 8, 0x55])
        host.send([4 | 0x84 << 8])
        host.send(render(9))
        self.assertEqual(
            host.replies(),
            [
                [4 | UNSUPPORTED << 8 | INIT << 16],
                [4 | UNSUPPORTED << 8 | 0x84 << 16],
                [12 | COMPLETED << 8, 9, VLD | HOST_INT],
            ],
        )
        self.assertEqual(host.irqs(), [IRQ_MTX])  # UNSUPPORTED never interrupts

    def test_host_deblock_is_unsupported_never_deblock_required(self):
        # Spec A6: ours never sends DEBLOCK_REQUIRED (0xc2); a host
        # DEBLOCK (0x82, 8 bytes, context at +4) takes the unknown-ID path.
        host = Host()
        host.send([8 | 0x82 << 8, 0x0123_4501])
        self.assertEqual(host.replies(), [[4 | UNSUPPORTED << 8 | 0x82 << 16]])
        self.assertEqual(host.irqs(), [])

    def test_short_render_is_unsupported(self):
        host = Host()
        host.send([8 | RENDER << 8, 1])
        self.assertEqual(host.replies(), [[4 | UNSUPPORTED << 8 | RENDER << 16]])

    def test_rings_wrap(self):
        host = Host()
        fences = list(range(100, 160))
        for fence in range(100, 160):
            host.send(render(fence))
            # Drain in bursts so the to-host ring wraps with unread words in it.
            if fence % 7 == 0:
                for words in host.replies():
                    self.assertEqual(words[1], fences.pop(0))
        for words in host.replies():
            self.assertEqual(words[1], fences.pop(0))
        self.assertEqual(fences, [])
        self.assertEqual(host.comms("COMMS_MSG_COUNTER"), 60)

    def test_full_to_host_ring_waits_for_the_host(self):
        host = Host()
        for fence in range(32):  # 32 replies of 3 words: 96 of 97 words, one stays free
            host.send(render(fence))
        host.send(render(32), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "reply_send")
        for _ in range(2000):
            host.mtx.step()
        self.assertEqual(host.comms("COMMS_TO_HOST_WRT"), 96)  # no unread word overwritten
        self.assertEqual([w[1] for w in host.replies()], list(range(32)))
        host.settle()
        self.assertEqual([w[1] for w in host.replies()], [32])

    def test_malformed_envelope_panics_and_stops(self):
        host = Host()
        host.mtx.mmio[host.to_mtx_off] = 3 | RENDER << 8  # 3 bytes: no host writes that
        host.wr = 1
        host.mtx.mmio[host.c["COMMS_TO_MTX_WRT"]] = 1
        host.mtx.kicks += 1
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt")
        self.assertEqual(host.replies(), [[12 | PANIC << 8, 0, 0]])
        self.assertEqual(host.irqs(), [IRQ_MTX])
        before = len(host.mtx.writes)
        for _ in range(100):
            host.mtx.step()
        self.assertEqual(len(host.mtx.writes), before)


class KickTests(unittest.TestCase):
    """Spec A9: the firmware sleeps on the interrupt-level kick count."""

    def test_boot_enters_interrupt_level_and_enables_the_kick(self):
        host = Host()
        self.assertEqual(host.mtx.istat, 1)
        self.assertEqual(host.mtx.txmaski & 0x2, 0x2)
        self.assertTrue(host.mtx.blocked)

    def test_reset_at_interrupt_level_stops_before_the_signature(self):
        image = model_build()
        m = Mtx(image)
        m.istat = 1  # another reset state: the boot RTH would drop to background level
        m.run(lambda m: m.image.function_at(m.pc) == "fw_halt")
        self.assertNotIn(image.constants["COMMS_SIGNATURE"], m.mmio)
        self.assertEqual(m.txmaski, 0)

    def test_without_a_kick_the_firmware_sleeps(self):
        host = Host()
        host.send(render(1), wait=False)
        host.mtx.kicks -= 1  # the host published the index but did not kick
        for _ in range(1000):
            host.mtx.step()
        self.assertTrue(host.mtx.blocked)
        self.assertEqual(host.comms("COMMS_TO_MTX_RD"), 0)
        host.mtx.kicks += 1
        host.settle()
        self.assertEqual([w[1] for w in host.replies()], [1])

    def test_a_kick_during_a_job_is_not_lost(self):
        host = Host()
        host.send(render(1), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "on_render")
        host.send(render(2), wait=False)  # arrives while the first render runs
        host.settle()
        self.assertEqual([w[1] for w in host.replies()], [1, 2])
        self.assertEqual(host.mtx.kicks, 0)

    def test_surplus_kicks_cost_one_empty_pass_each(self):
        host = Host()
        before = len(host.mtx.writes)
        host.mtx.kicks += 3
        host.settle()
        self.assertEqual(host.mtx.kicks, 0)
        self.assertEqual(host.replies(), [])
        writes = {r for r, _ in host.mtx.writes[before:]}
        self.assertLessEqual(writes, {host.c["COMMS_FW_STATUS"]})


class PageDirectoryTests(unittest.TestCase):
    """Spec A3: a render's page directory must be the one the host bound."""

    def test_bound_directory_passes(self):
        host = Host()
        host.send(render(1))
        host.send(render(2))
        flags = VLD | HOST_INT
        self.assertEqual(
            host.replies(), [[12 | COMPLETED << 8, 1, flags], [12 | COMPLETED << 8, 2, flags]]
        )

    def test_a_saved_decode_error_status_is_the_failure_snapshot_once(self):
        host = Host()
        at = host.image.symbols["ctrl_error_status"][1]
        host.mtx.store(at, 0x5)  # as the slice engine leaves it (A8)
        host.send(render(3, ptd=PD + 0x1000))
        host.send(render(4, ptd=PD + 0x1000))
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 3, 0x5], [12 | FAILED << 8, 4, 0]])
        self.assertEqual(host.mtx.load(at), 0)

    def test_fatal_failure_sends_failed_then_panic_and_parks(self):
        host = Host()
        sym = host.image.symbols
        host.mtx.store(sym["ctrl_error_status"][1], 0x2)
        host.mtx.store(sym["ctrl_fatal"][1], 1)  # as the slice engine leaves it
        host.send(render(3, ptd=PD + 0x1000), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt")
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 3, 0x2], [12 | PANIC << 8, 0, 0x2]])
        self.assertEqual(host.irqs(), [IRQ_MTX])

    def test_a_stuck_control_fetch_parks_before_the_first_token(self):
        # The fetch's DMA wait expires before any token. The
        # channel's progress is unknown, so the failure is fatal: CMD_FAILED
        # without interrupt, HW_PANIC naming the DMA wait site (the word
        # poulsback_msvdx_hw_panic_action holds on), then park. A queued
        # envelope of the same picture is never taken.
        host = Host()
        c = host.image.constants
        host.mtx.dma_hang = True
        host.send(render(7, VLD | NO_RESPONSE), wait=False)
        host.send(render(7), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt", budget=20_000_000)
        replies = host.replies()
        self.assertEqual([r[:2] for r in replies], [
            [12 | FAILED << 8, 7],
            [12 | PANIC << 8, (c["WAIT_SITE_DMA"] << 12 | DMAC[0] + 0xC) << 8 | 7],
        ])  # fmt: skip
        self.assertEqual(c["WAIT_SITE_DMA"], 11)  # poulsback_msvdx_hw.h MSVDX_PANIC_SITE_DMA
        self.assertEqual(host.irqs(), [IRQ_MTX])  # the HW_PANIC alone interrupts
        taken = host.comms("COMMS_TO_MTX_RD")
        for _ in range(20_000):
            host.mtx.step()
        self.assertEqual(host.mtx.image.function_at(host.mtx.pc), "fw_halt")
        self.assertEqual((host.comms("COMMS_TO_MTX_RD"), host.replies()), (taken, []))
        self.assertNotEqual(taken, host.wr)  # the second envelope stays in the ring

    def test_a_known_refusal_replies_and_takes_the_next_job(self):
        # Control: a stream refusal before any DMA (an empty
        # control stream, CTRL_E_SIZE) is no progress failure: CMD_FAILED with
        # the interrupt, ctrl_fatal clear, and the next render completes.
        host = Host()
        host.send(render(5, ctrl_bytes=0))
        self.assertEqual([r[:2] for r in host.replies()], [[12 | FAILED << 8, 5]])
        self.assertEqual(host.irqs(), [IRQ_MTX])
        self.assertEqual(host.mtx.load(host.image.symbols["ctrl_fatal"][1]), 0)
        host.send(render(6))
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 6, VLD | HOST_INT]])

    def test_other_directory_fails_with_the_fence_and_writes_no_register(self):
        host = Host()
        before = len(host.mtx.writes)
        host.send(render(3, VLD | NO_RESPONSE, ptd=PD + 0x1000))
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 3, 0]])
        mmu = range(0x0680, 0x06E0)
        self.assertFalse([r for r, _ in host.mtx.writes[before:] if r in mmu])

    def test_low_bits_of_the_directory_word_are_compared_too(self):
        host = Host()
        host.send(render(3, ptd=PD | 1))
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 3, 0]])


# Control-stream commands (src/video/msvdx_cmd.h).
def regvalpair(*pairs, flags=0):
    """(offset, value) pairs as the host emits them: the MTX bus address 0x04800000 + offset."""
    return [0x1 << 28 | flags << 20 | len(pairs)] + [w for r, v in pairs for w in (MTX_BUS + r, v)]


MTX_BUS = 0x04800000


def rendec(*words):
    return [0x2 << 28 | len(words)] + list(words)


def skip(body, cond=1):
    return [0x8 << 28 | cond << 20 | len(body)] + body


HEADER = [0x7 << 28 | 0x42, 0xA1, 0x1000, 0x2000]
HEADER_VC1 = [0x9 << 28 | 0x42, 0x5003, 0x6000, 0xB2, 0x1000, 0x2000]
SR_SETUP = [0xB << 28 | 1, 0, 0x400, 0xA << 28 | 0x300]  # flags, bit offset, bytes, list
SLLDMA, COMPLETION = 0xC << 28 | 0x200, 0x6 << 28
OK, E_SIZE, E_BOUNDS, E_OPCODE, E_FIELD, E_RANGE, E_END, E_TIMEOUT, E_NO_SR = range(9)
E_DECODE, E_TOKEN, E_ORDER, E_NO_HEADER, E_RESTORE = 9, 10, 11, 12, 13
FIRST_SLICE, MBAFF, VC1_BITPLANE = 0x1, 0x2, 0x8000
# Command registers (spec A4): offsets in the MSVDX register window.
SLICE_PARAMS, LUMA_RANGE, CHROMA_RANGE, RANGE_FLAGS = 0x1400, 0x1028, 0x102C, 0x1030
RENDEC_DATA = 0x0894  # MSVDX_RENDEC_WRITE_DATA
RENDEC_CONTROL0 = 0x0868  # MSVDX_RENDEC_CONTROL0
CODEC_CHANGE, BE_START, RESTORE_POINT = 0x10000000, 0x20000000, 0x40000000
VEC_CONTROL = 0x0800
FE_WDTIMER = 0x0668  # FE_MSVDX_WDTIMER: the slice engine's first write
# spec A6
MPEG4_VLR = [(0x0E20, 0), (0x0E14, 0x6C0), (0x0EE4, 0x440)]


def codec_reset(control):
    """The codec-change token back (MTXBLOCK cleared), then codec_reset:
    MSVDX_CONTROL bit 20 set and cleared from its read-back, VEC_CONTROL <- 0x100."""
    return [
        (0x060C, 0x40),
        (0x0600, control | 1 << 20),
        (0x0600, control & ~(1 << 20)),
        (VEC_CONTROL, 0x100),
    ]


def token(kind, fence=9):
    """A RENDEC token's five words (spec A6), the fence as our record reference,
    then the RENDEC flush every token push ends with (A6)."""
    words = [(RENDEC_DATA, w) for w in (0x0001001B, kind, 0x00010003, fence, 7)]
    return words + [(RENDEC_CONTROL0, 2)]


def codec(mode):
    return mode >> 16 & 7


OPERATING_MODE, END_SLICE_PICTURE = 0x1008, 0x1404
MODE = 0x6A31  # an operating mode word with bits 14:13 set


class ControlStreamTests(unittest.TestCase):
    """Spec A4 and rule S2: ctrl_run on a stream in control RAM, called directly
    (on_render calls it; the end-to-end path is in DecodeTests)."""

    def setUp(self):
        self.host = Host()
        self.image = self.host.image

    def stream_dma(self, va):
        """An SLLDMA's start on channel 0 (spec A5): DMAC_CH0_SELECT set."""
        control = self.host.mtx.mmio.get(CONTROL, 0) | SELECT
        return [(CONTROL, control), (0x0518, 7), (0x0500, va), (0x0508, 0),
                (0x0504, LIST_IRQ), (0x0504, LIST_START)]  # fmt: skip

    def sr_writes(self, flags, nbytes, list_word, first=True):
        """SR_SETUP's register writes (spec A6); first = channel 2 never
        started yet, else its previous list's FIN is acknowledged first."""
        v = 0x100 | 0x4 | (flags & 1) << 3
        control = self.host.mtx.mmio.get(CONTROL, 0) | SELECT
        return ([] if first else [(DMAC[2] + 0xC, 0)]) + [
            (SR_CONTROL, v | 1), (SR_CONTROL, v), (SR_BYTES, nbytes & 0xFFFFFF),
            (CONTROL, control), (DMAC[2] + 0x18, 7), (DMAC[2], (list_word << 4) & MASK),
            (DMAC[2] + 8, 0), (DMAC[2] + 4, LIST_IRQ), (DMAC[2] + 4, LIST_START),
            (SR_CONTROL, v | 0x300), (SR_CONTROL, v), (INTERRUPT_CLEAR, 2),
        ]  # fmt: skip

    def vld_completion(self, setup_flags, offset, flags=VLD | HOST_INT, mode=MODE, vec=0,
                       codec_control=None):  # fmt: skip
        """A VLD job's COMPLETION writes after SR_SETUP (spec A6): the
        restore-point token for a sync job that is not its picture's first slice,
        (offset >> 4) 16-bit peeks and one skip of the rest, SR_MASTER_SELECT 2,
        with codec_control the codec-change token already back and its handler
        (codec_reset from that MSVDX_CONTROL) before the front end starts, then
        VEC_CONTROL with bit 16 from VC1_BITPLANE and bit 0 set, unless the
        restore-point token defers that to the slice engine."""
        v = 0x100 | 0x4 | (setup_flags & 1) << 3
        restore = (mode >> 13 & 3) == 0 and not flags & FIRST_SLICE
        bitplane = 1 << 16 if flags & VC1_BITPLANE else 0
        return (
            (token(RESTORE_POINT) if restore else [])
            + [(SR_CMD, 0x81)] * (offset >> 4)
            + [(SR_CMD, (offset & 0xF) << 3 | 1), (SR_CONTROL, v + 0x100)]
            + ([] if codec_control is None else codec_reset(codec_control))
            + ([] if restore else [(VEC_CONTROL, vec & ~(1 << 16) | bitplane | 1)])
        )

    def vc1_reset_writes(self):
        """VC-1 in a new context (spec A6): bit-16 pulse, RENDEC_CONTROL1
        bit 27 set, RENDEC_CONTROL0 0x20 with the write addresses kept, bit 27
        clear."""
        get = self.host.mtx.mmio.get
        control = get(CONTROL, 0) & ~SELECT  # the fetch cleared the select
        r1 = get(0x086C, 0) & ~(1 << 27)
        a0, a1 = get(0x087C, 0), get(0x0880, 0)
        return [
            (CONTROL, control | 1 << 16), (CONTROL, control & ~(1 << 16)),
            (0x086C, r1 | 1 << 27), (0x0868, 0x20), (0x087C, a0), (0x0880, a1), (0x086C, r1),
        ]  # fmt: skip

    def fetch_writes(self, size):
        """The control fetch's register writes (spec A5): core DMA, the channel-0
        select cleared, the channel block, the list start, the FIN bit cleared."""
        c = self.image.constants
        control = self.host.mtx.mmio.get(CONTROL, 0) & ~SELECT & MASK
        return [
            (CDMAA, self.image.symbols["ctrl_buf"][1] - c["MSVDX_FW_DATA_BASE"]),
            (CDMAC, CDMAC_ENABLE | size // 4),
            (CONTROL, control),
            (0x0518, 7), (0x0500, DESC_VA), (0x0508, 0),
            (0x0504, LIST_IRQ), (0x0504, LIST_START),
            (0x050C, 0),
        ]  # fmt: skip

    def run_ctrl(
        self,
        stream,
        context=1,
        ctrl_bytes=None,
        mode=MODE,
        setup=True,
        flags=VLD | HOST_INT,
        budget=600000,
        fence=9,
    ):  # the budget covers a full window's bounded wait
        """Returns (result, register writes) of one ctrl_run call. The stream
        reaches ctrl_buf through the control fetch; with setup, the fetch, the
        interpreter-start tokens (spec A6) must come first and are left out."""
        m, sym = self.host.mtx, self.image.symbols
        size = 4 * len(stream) if ctrl_bytes is None else ctrl_bytes
        for i, w in enumerate(
            render(fence, ctrl_bytes=size, context=context, mode=mode, flags=flags)
        ):
            m.store(sym["msg_buf"][1] + 4 * i, w)
        m.lists[DESC_VA] = list(stream)
        # Earlier jobs' tokens are gone: such a job either ran its slice
        # engine or failed fatally, and the host's reset emptied the RENDEC.
        m.rendec_returned = len(m.rendec_written)
        m.fe_held = False
        fetch = self.fetch_writes(size)
        prev = m.load(sym["ctrl_prev_codec"][1])
        start = []
        if codec(mode) == 2 and m.load(sym["ctrl_prev_context"][1]) != 0x100 | context:
            start = self.vc1_reset_writes()
        # A codec change pushes its token; its handler runs at COMPLETION
        # (spec A6).
        start += [] if prev == 0x100 | codec(mode) else token(CODEC_CHANGE, fence)
        start += token(BE_START, fence) + (MPEG4_VLR if codec(mode) == 4 else [])
        before = len(m.writes)
        back = sym["main_loop"][1]
        m.regs[mtx.REGISTERS["D1RTP"]] = back
        m.pc = sym["ctrl_run"][1]
        m.run(lambda m: m.pc == back, budget=budget)
        result, writes = m.regs[mtx.REGISTERS["D1RE0"]], m.writes[before:]
        if setup and result != E_SIZE:
            self.assertEqual(writes[: len(fetch)], fetch)
            writes = writes[len(fetch) :]
            self.assertEqual(writes[: len(start)], start)
            writes = writes[len(start) :]
        # The slice events (from the slice engine's first write, the FE
        # watchdog timer reset) are kept apart in self.slice_writes.
        starts = [i for i, w in enumerate(writes) if w == (FE_WDTIMER, 0)]
        self.slice_writes = writes[starts[0] :] if starts else []
        if starts:
            writes = writes[: starts[0]]
        return result, writes

    def run_commands(self, commands, flags=VLD | HOST_INT | FIRST_SLICE, **kw):
        """run_ctrl on commands with a slice after them (SR_SETUP, COMPLETION);
        the register writes are those of the commands alone. The slice is its
        picture's first, so it needs no restore in a sync mode."""
        result, writes = self.run_ctrl(commands + SR_SETUP + [COMPLETION], flags=flags, **kw)
        ends = [i for i, (r, _) in enumerate(writes) if r == SR_CONTROL]
        if result == OK:
            self.assertTrue(ends)
        if ends:
            writes = writes[: ends[0]]
            if writes and writes[-1] == (DMAC[2] + 0xC, 0):  # an earlier job's list
                writes = writes[:-1]
        return result, writes

    def test_producer_stream_runs_and_writes_its_pairs_in_order(self):
        pairs = [(0x0400, 1), (0x04FC, 2), (0x0700, 3), (0x0FFC, 4), (0x1000, 5), (0x1FFC, 6)]
        stream = (
            HEADER
            + SR_SETUP
            + regvalpair(*pairs)
            + rendec(0x0001000B, 0, 7)
            + [SLLDMA, SLLDMA + 0x100, COMPLETION]
        )
        rendec_words = [(RENDEC_DATA, w) for w in (0x0001000B, 0, 7)]
        dma = (
            self.stream_dma(0x2000)
            + [(DMAC[0] + 0xC, 0)]
            + self.stream_dma(0x3000)
            + [(DMAC[0] + 0xC, 0)]
        )
        sr = self.sr_writes(SR_SETUP[0], SR_SETUP[2], SR_SETUP[3])
        result = self.run_ctrl(stream)
        # The codec-change token came back while the job ran: its handler at
        # COMPLETION, before the front end starts (spec A6).
        control = self.host.mtx.mmio.get(CONTROL, 0)
        done = self.vld_completion(SR_SETUP[0], SR_SETUP[1], vec=0x100, codec_control=control)
        # HEADER writes nothing.
        self.assertEqual(result, (OK, sr + pairs + rendec_words + dma + done))
        self.assertEqual(self.run_commands(HEADER_VC1 + regvalpair()), (OK, []))

    def test_interpreter_start_announces_the_codec_and_the_back_end(self):
        m, sym = self.host.mtx, self.image.symbols
        # run_ctrl checks the tokens: a codec change only when CODEC_MODE
        # (OPERATING_MODE bits 18:16) differs from the previous job's.
        for mode in (MODE, MODE, 1 << 16, 1 << 16, 4 << 16 | 0x6000, 4 << 16, 0, 7 << 16):
            with self.subTest(mode=hex(mode)):
                # An MPEG-4 slice saves its front-end state: it needs a HEADER.
                commands = HEADER if codec(mode) == 4 else []
                self.assertEqual(self.run_commands(commands, mode=mode), (OK, []))
                self.assertEqual(m.load(sym["ctrl_prev_codec"][1]), 0x100 | codec(mode))
        # A failed job forgets the codec: the next one announces it again.
        self.assertEqual(self.run_ctrl([0xF << 28, COMPLETION], mode=0)[0], E_OPCODE)
        self.assertEqual(m.load(sym["ctrl_prev_codec"][1]), 0)
        self.assertEqual(self.run_commands([], mode=0), (OK, []))

    def test_vld_completion_skips_the_offset_and_starts_the_front_end(self):
        m = self.host.mtx
        vld = VLD | HOST_INT
        for offset in (0, 5, 16, 0x37, 0x100):
            for mode, flags in ((MODE, vld), (0, vld), (0, vld | FIRST_SLICE),
                                (0x2000, vld), (MODE, vld | VC1_BITPLANE)):  # fmt: skip
                with self.subTest(offset=offset, mode=hex(mode), flags=hex(flags)):
                    m.mmio[VEC_CONTROL] = 0x0001_0F00
                    # A known context and an unsaved previous job: a sync later
                    # slice otherwise needs a restore (SaveRestoreTests), which
                    # this job has no HEADER for.
                    m.store(self.image.symbols["ctrl_prev_context"][1], 0x101)
                    m.store(self.image.symbols["ctx_prev_saved"][1], 0)
                    setup = [SR_SETUP[0], offset, SR_SETUP[2], SR_SETUP[3]]
                    # A codec change's handler resets VEC_CONTROL to 0x100 at
                    # COMPLETION, before the front end starts.
                    changed = m.load(self.image.symbols["ctrl_prev_codec"][1]) != 0x100 | codec(
                        mode
                    )
                    result, writes = self.run_ctrl(setup + [COMPLETION], mode=mode, flags=flags)
                    vec = 0x100 if changed else 0x0001_0F00
                    control = m.mmio.get(CONTROL, 0) if changed else None
                    done = self.vld_completion(setup[0], offset, flags, mode, vec, control)
                    self.assertEqual((result, writes[-len(done) :]), (OK, done))

    def test_vld_job_without_sr_setup_fails_at_completion(self):
        m = self.host.mtx
        result = self.run_ctrl(regvalpair((0x0400, 1)) + [COMPLETION], flags=VLD | HOST_INT)
        self.assertEqual(result, (E_NO_SR, [(0x0400, 1)]))
        # SR_SETUP from an earlier job does not count for this one.
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], flags=VLD | HOST_INT)[0], OK)
        self.assertEqual(self.run_ctrl([COMPLETION], flags=VLD | HOST_INT), (E_NO_SR, []))
        # A stuck shift-register response fails the job within its bound.
        m.copro_resp_hang = True
        result, _ = self.run_ctrl(SR_SETUP + [COMPLETION], flags=VLD | HOST_INT, budget=20_000_000)
        self.assertEqual(result, E_TIMEOUT)
        m.copro_resp_hang = False

    def test_sr_setup_offset_stays_inside_the_slice(self):
        vld = VLD | HOST_INT
        for offset, nbytes, ok in ((0x1FFF, 0x400, True), (0x2000, 0x400, False),
                                   (7, 1, True), (0, 0, False), (8, 1, False),
                                   (0xFFFFFFFF, 0xFFFFFF, False),
                                   # only the low 24 bits are the byte count
                                   (0x1FF, 0xFF00_0040, True), (0x200, 0xFF00_0040, False)):  # fmt: skip
            with self.subTest(offset=hex(offset), nbytes=hex(nbytes)):
                setup = [SR_SETUP[0], offset, nbytes, SR_SETUP[3]]
                result, writes = self.run_ctrl(setup + [COMPLETION], flags=vld)
                if ok:
                    self.assertEqual(result, OK)
                else:  # refused before any write
                    self.assertEqual((result, writes), (E_FIELD, []))

    def slice_expect(self, new_context=True, tokens=1, picture_end=True, control=0,
                     armed=False, fe_armed=False):  # fmt: skip
        """The slice engine's writes in the normal event order (spec
        A6): the FE watchdog arm; FE end (watchdog off, the five picture-end
        words when the FE reached the last macroblock, RENDEC flush, master
        select 1, command 4); each token back (a codec change pulses bit 20 and
        sets VEC_CONTROL 0x100; the back-end start pulses bit 21 in a new
        context and sets the VDMC/watchdog registers); slice done; picture done.
        tokens = 2: a codec-change token came first (handled at COMPLETION)."""
        v = 0x100 | 0x4 | (SR_SETUP[0] & 1) << 3
        arm = [(0x0668, 0), (0x0664, 0x10117 if fe_armed else 0)]
        end = [(RENDEC_DATA, w) for w in (0x0001000B, 0, 0x00015013, 1, 7)]
        fe = [(CLEAR, EV_FE_END), (0x0664, 0)] + (end if picture_end else [])
        fe += [(0x0868, 2), (SR_CONTROL, v), (SR_CMD, 4)]

        def pulse(bit):
            return [(CONTROL, control | 1 << bit), (CONTROL, control & ~(1 << bit))]

        be = [(CLEAR, EV_MTXBLOCK)] + (pulse(21) if new_context else []) + [
            (0x0414, 0), (0x0674, 0), (0x0670, 0x101D7 if armed else 0), (0x0434, 0)
        ]  # fmt: skip
        back = be  # an early codec change is handled at COMPLETION (vld_completion)
        done = [(CLEAR, EV_SLICE_DONE), (0x0670, 0)]
        return arm + fe + back + done + ([(CLEAR, EV_PICTURE_DONE)] if picture_end else [])

    def run_vld(self, stream=None, **kw):
        return self.run_ctrl(SR_SETUP + [COMPLETION] if stream is None else stream, **kw)

    def test_vld_job_replies_after_its_slice_events(self):
        m = self.host.mtx
        # First job: a new context and a new codec (two tokens; the codec-change
        # one is only checked); the FE reached the last macroblock (both 0), so
        # the reply waits for picture done (A8 case c).
        self.assertEqual(self.run_vld()[0], OK)
        control = m.mmio[CONTROL]  # the SR_SETUP start left bit 12 set
        self.assertEqual(self.slice_writes, self.slice_expect(tokens=2, control=control))
        self.assertEqual(m.mmio.get(STATUS, 0) & EVENT_BITS, 0)
        self.assertEqual(m.rendec_read, [])
        # Same context and codec: one token, no bit-21 pulse.
        self.assertEqual(self.run_vld()[0], OK)
        self.assertEqual(self.slice_writes, self.slice_expect(new_context=False))
        # Another context: the pulse keeps every other MSVDX_CONTROL bit.
        m.mmio[CONTROL] = 0x0021_1F05
        self.assertEqual(self.run_vld(context=2)[0], OK)
        self.assertEqual(self.slice_writes, self.slice_expect(control=0x0021_1F05))
        self.assertEqual(m.mmio[CONTROL], 0x0001_1F05)
        # A seeded back-end compare value arms the back-end watchdog.
        m.mmio[0x0678] = 0xBB80
        self.assertEqual(self.run_vld(context=2)[0], OK)
        self.assertEqual(self.slice_writes, self.slice_expect(new_context=False, armed=True))

    def test_slice_short_of_the_last_macroblock_replies_at_slice_done(self):
        m = self.host.mtx
        m.mmio[ENTDEC_INFO] = 0x0005_0000  # reached MB 5; the render's last is 0
        self.assertEqual(self.run_vld()[0], OK)
        expect = self.slice_expect(tokens=2, picture_end=False, control=m.mmio[CONTROL])
        self.assertEqual(self.slice_writes, expect)
        self.assertEqual(m.event_queue, [])

    def test_a_codec_change_token_not_back_at_completion_is_waited_for(self):
        # Spec A6: the codec-change handler
        # completes before the new codec's first front-end enable. A token that
        # never comes back fails the job within the event bound, fatally, and
        # the front end is never enabled.
        m = self.host.mtx
        m.codec_early = False
        m.store(self.image.symbols["ctrl_prev_codec"][1], 0)  # a codec change
        result, writes = self.run_vld(budget=40_000_000)
        self.assertEqual(result, E_TIMEOUT)
        self.assertFalse(any(r == VEC_CONTROL and v & 1 for r, v in writes))
        self.assertNotIn((VEC_CONTROL, 0x100), writes)
        self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)
        # Without the flush after its push the token would not come back early
        # (the model returns only flushed words): every push ends with one.
        m.codec_early = True
        m.store(self.image.symbols["ctrl_prev_codec"][1], 0)
        first = len(m.writes)
        self.assertEqual(self.run_vld()[0], OK)
        writes = m.writes[first:]
        heads = [i for i, w in enumerate(writes) if w == (RENDEC_DATA, 0x0001001B)]
        self.assertTrue(heads)
        for i in heads:
            self.assertEqual(writes[i + 5], (RENDEC_CONTROL0, 2))
        reset = writes.index((VEC_CONTROL, 0x100))
        start = next(i for i, (r, v) in enumerate(writes) if r == VEC_CONTROL and v & 1)
        self.assertLess(reset, start)

    def test_a_codec_change_token_in_the_slice_engine_fails_the_job(self):
        # COMPLETION takes this job's codec-change token; one in the slice
        # engine is never this job's (CTRL_E_TOKEN), fatally.
        m = self.host.mtx
        m.events = [EV_MTXBLOCK]
        m.rendec_read = [0x0001001B, CODEC_CHANGE, 0x00010003, 9, 7]
        m.store(self.image.symbols["ctrl_prev_codec"][1], 0x100 | codec(MODE))  # no codec token
        self.assertEqual(self.run_vld()[0], E_TOKEN)
        self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)
        m.rendec_read = []
        m.rendec_returned = len(m.rendec_written)

    def test_events_in_another_order(self):
        m = self.host.mtx
        m.events = ["token", "token", EV_FE_END, EV_SLICE_DONE, EV_PICTURE_DONE]
        self.assertEqual(self.run_vld()[0], OK)
        writes = self.slice_writes
        self.assertEqual(writes[2], (CLEAR, EV_MTXBLOCK))  # after the FE watchdog arm
        self.assertEqual(
            writes.count((CLEAR, EV_MTXBLOCK)), 1
        )  # the codec change came back at intake
        self.assertNotIn((VEC_CONTROL, 0x100), writes)
        self.assertEqual(
            writes[-3:], [(CLEAR, EV_SLICE_DONE), (0x0670, 0), (CLEAR, EV_PICTURE_DONE)]
        )
        # Two event bits at once: the lower one first, the other stays set.
        m.events = [EV_FE_END | EV_MTXBLOCK]
        m.rendec_read = []
        result = self.run_vld(budget=20_000_000)
        self.assertEqual(result[0], E_TIMEOUT)  # bit 6 with no word waiting: the read wait ends

    def test_events_out_of_order_fail(self):
        m = self.host.mtx
        for events in ([EV_SLICE_DONE], [EV_FE_END, EV_SLICE_DONE], [EV_FE_END, "token", "token",
                       EV_PICTURE_DONE], [EV_FLUSH_DONE]):  # fmt: skip
            with self.subTest(events=events):
                m.events = events
                self.assertEqual(self.run_vld()[0], E_ORDER)
                self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)  # then PANIC
                m.store(self.image.symbols["ctrl_fatal"][1], 0)
                m.rendec_read = []
                m.rendec_returned = len(m.rendec_written)

    def test_decode_error_is_fatal_with_the_masked_status(self):
        m, sym = self.host.mtx, self.image.symbols
        for error in (0x2, 0x4 | 0x1, 0x1000, 0x0100_0000, 0x2000_0000, 0x1000_0000 | 0x2):
            with self.subTest(error=hex(error)):
                m.mmio[STATUS] = 0
                m.events = [EV_FE_END, error | 0x4000_0000]  # bit 30 is not an error
                self.assertEqual(self.run_vld()[0], E_DECODE)
                self.assertEqual(m.load(sym["ctrl_error_status"][1]), error & 0x2F811F0E)
                self.assertEqual(m.load(sym["ctrl_fatal"][1]), 1)
                m.store(sym["ctrl_error_status"][1], 0)
                m.store(sym["ctrl_fatal"][1], 0)
                m.rendec_returned = len(m.rendec_written)
        # Bits outside the error set are not errors (bit 14: the host interrupt).
        m.mmio[STATUS] = IRQ_MTX
        m.events = None
        self.assertEqual(self.run_vld()[0], OK)
        self.assertEqual(m.mmio[STATUS], IRQ_MTX)

    def test_missing_event_fails_within_its_bound(self):
        m = self.host.mtx
        for events in ([], [EV_FE_END, "token", "token"]):
            with self.subTest(events=events):
                m.events = events
                self.assertEqual(self.run_vld(budget=20_000_000)[0], E_TIMEOUT)
                m.rendec_returned = len(m.rendec_written)

    def test_foreign_token_fails(self):
        m = self.host.mtx
        good = [0x0001001B, BE_START, 0x00010003, 9, 7]
        for i, bad in ((0, 0x0001001C), (1, 0x80000000), (2, 0), (3, 8), (4, 6)):
            with self.subTest(word=i):
                words = list(good)
                words[i] = bad
                if i == 1:
                    words[1] = 0x80000000
                if i == 4:
                    words[1] = RESTORE_POINT  # a checked tail
                m.events = [EV_MTXBLOCK]
                m.rendec_read = words
                m.store(
                    self.image.symbols["ctrl_prev_codec"][1], 0x100 | codec(MODE)
                )  # no codec token
                self.assertEqual(self.run_vld()[0], E_TOKEN)
                m.rendec_read = []
                m.rendec_returned = len(m.rendec_written)

    def test_rendec_flush_waits_and_stops_on_error(self):
        m = self.host.mtx
        m.mmio[0x089C] = 0x400  # never ready to flush: the first token's flush times out
        self.assertEqual(self.run_vld(budget=20_000_000, setup=False)[0], E_TIMEOUT)
        m.rendec_returned = len(m.rendec_written)
        m.mmio[0x089C] = 0x800 | 0x200  # flushing, stopped by the RENDEC error bit
        self.assertEqual(self.run_vld()[0], OK)
        fe = self.slice_writes[2:5]
        self.assertEqual(fe, [(CLEAR, EV_FE_END), (0x0664, 0)] + [(RENDEC_DATA, 0x0001000B)])
        self.assertIn((0x0868, 2), self.slice_writes)
        self.assertNotIn((SR_CMD, 4), self.slice_writes)  # no command 4 unfinished
        m.mmio[0x089C] = 0x800  # flushing for good
        self.assertEqual(self.run_vld(budget=20_000_000, setup=False)[0], E_TIMEOUT)

    def test_token_push_flush_is_bounded_and_ignores_a_token_back(self):
        # Spec A6: every token push ends with the
        # FE-end flush procedure. A flush that never ends fails the job at
        # intake (CTRL_E_TIMEOUT, fatal) before any front-end enable; MTXBLOCK
        # (a token back) does not end the wait, RENDEC status bit 9 does.
        m = self.host.mtx
        m.mmio[0x089C] = 0x800  # flushing for good
        m.mmio[STATUS] = EV_MTXBLOCK
        first = len(m.writes)
        self.assertEqual(self.run_vld(budget=20_000_000, setup=False)[0], E_TIMEOUT)
        writes = m.writes[first:]
        self.assertEqual(writes.count((RENDEC_CONTROL0, 2)), 1)  # the first token's flush
        self.assertFalse(any(r == VEC_CONTROL and v & 1 for r, v in writes))
        self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)
        m.mmio[STATUS] = 0
        m.rendec_read = []
        m.rendec_returned = len(m.rendec_written)
        m.mmio[0x089C] = 0x800 | 0x200  # stopped by bit 9: each push goes on
        self.assertEqual(self.run_vld()[0], OK)
        m.mmio[0x089C] = 0

    def test_vc1_new_context_resets_the_front_end_and_rendec_encoder(self):
        m = self.host.mtx
        m.mmio.update({0x086C: 0x0905_0000, 0x087C: 0x1234_5670, 0x0880: 0x0ABC_DEF0})
        for context in (1, 1, 2):  # run_ctrl checks the reset writes on new contexts
            with self.subTest(context=context):
                self.assertEqual(self.run_commands([], context=context, mode=2 << 16)[0], OK)
        self.assertEqual(m.mmio[0x086C], 0x0105_0000)  # bit 27 as read is left clear
        # Not VC-1 (CODEC_MODE 2): no reset in a new context, H.264 (1) included.
        for context, mode in ((3, 0), (4, 1 << 16), (5, 3 << 16)):
            before = len(m.writes)
            self.assertEqual(self.run_commands([], context=context, mode=mode)[0], OK)
            self.assertNotIn((0x0868, 0x20), m.writes[before:])

    def test_seeded_fe_watchdog_is_armed_after_the_interpreter(self):
        m = self.host.mtx
        m.mmio[0x066C] = 0x334
        self.assertEqual(self.run_vld()[0], OK)
        self.assertEqual(self.slice_writes[:2], [(0x0668, 0), (0x0664, 0x10117)])
        self.assertIn((0x0664, 0), self.slice_writes[2:])  # disarmed at FE end

    def test_mpeg4_jobs_set_the_vlr_bases(self):
        result, _ = self.run_commands(HEADER, mode=4 << 16)  # run_ctrl checks the writes
        self.assertEqual(result, OK)

    def test_mpeg4_new_context_restores_its_front_end_at_header(self):
        # Spec A4: channel 0 from the HEADER's restore VA (descriptors to the
        # MSVDX registers: DMAC_CH0_SELECT set), MMU group 0, before the next word.
        m = self.host.mtx
        result, _ = self.run_commands(HEADER, mode=4 << 16)
        self.assertEqual(result, OK)
        self.assertIn((0, 7, 0x2000, 0, SELECT), m.dma_starts)
        # The same context again: no restore.
        m.dma_starts.clear()
        self.assertEqual(self.run_commands(HEADER, mode=4 << 16)[0], OK)
        self.assertNotIn((0, 7, 0x2000, 0, SELECT), m.dma_starts)

    def test_mpeg4_new_context_without_header_fails(self):
        self.assertEqual(self.run_ctrl([COMPLETION], mode=4 << 16)[0], E_NO_HEADER)

    def test_header_keeps_its_words_and_writes_nothing(self):
        # Spec A4: HEADER and HEADER_VC1 only keep their words
        # with the job; the context id in the command word is not used.
        m, sym = self.host.mtx, self.image.symbols

        def kept():
            names = ("job_header", "job_param", "job_save_va", "job_restore_va",
                     "job_range_y", "job_range_uv")  # fmt: skip
            return [m.load(sym[n][1]) for n in names]

        for word in (0x7 << 28, 0x7FFFFFFF):
            stream = [word, 0x12345678, 0xFFFFFFF0, 0x40]
            self.assertEqual(self.run_commands(stream), (OK, []))
            self.assertEqual(kept()[:4], [1, 0x12345678, 0xFFFFFFF0, 0x40])
        self.assertEqual(self.run_commands(HEADER_VC1), (OK, []))
        self.assertEqual(kept(), [1, 0xB2, 0x1000, 0x2000, 0x5003, 0x6000])
        # A job without a HEADER does not see the last one's.
        self.assertEqual(self.run_commands([]), (OK, []))
        self.assertEqual(kept()[0], 0)

    def test_no_mode_or_macroblock_writes_on_the_normal_path(self):
        # Spec A4: OPERATING_MODE, END_SLICE_PICTURE and
        # MACROBLOCK_NUMBER come from the host's RENDEC data on a normal render.
        for mode in (0, 0x1, 0x2000, 0x4000, 0x6000, 0xFFFFFFFF):
            with self.subTest(mode=hex(mode)):
                self.assertEqual(self.run_commands([], mode=mode), (OK, []))
        cmds = [
            r for r, _ in self.host.mtx.writes if r in (OPERATING_MODE, END_SLICE_PICTURE, 0x1408)
        ]
        self.assertEqual(cmds, [])
        # A refused size writes nothing.
        self.assertEqual(self.run_ctrl([COMPLETION], ctrl_bytes=2), (E_SIZE, []))

    def test_command_writes_wait_for_room(self):
        m = self.host.mtx
        m.cmd_space_wait = 50
        stream = regvalpair((0x1400, 0xA1))
        self.assertEqual(self.run_commands(stream), (OK, [(SLICE_PARAMS, 0xA1)]))
        self.assertEqual(m.cmd_space_wait, 0)

    def test_pairs_into_the_command_window_wait_for_room(self):
        m = self.host.mtx
        reads = []
        load = m.load

        def counted(addr):
            if addr == 0x04800000 + m.c["MSVDX_COMMAND_SPACE"]:
                reads.append(m.pc)
            return load(addr)

        m.load = counted
        pairs = [(0x0400, 1), (0x0FFC, 2), (0x1000, 3), (0x1FFC, 4)]
        m.cmd_space_wait = 5
        self.assertEqual(self.run_commands(regvalpair(*pairs)), (OK, pairs))
        # One check per command-window pair: 2 + 5 empty reads.
        self.assertEqual(len(reads), 2 + 5)
        m.cmd_room = 1  # the first window pair
        result = self.run_commands(regvalpair(*pairs, (0x0404, 5)))
        self.assertEqual(result, (E_TIMEOUT, pairs[:3]))  # earlier pairs stay written
        m.cmd_room = None

    def test_full_command_window_fails_the_job_unwritten(self):
        m = self.host.mtx
        stream = skip(regvalpair((0x0400, 7)))
        self.assertEqual(self.run_commands(stream, context=1), (OK, [(0x0400, 7)]))
        m.cmd_room = 0  # full: the command-window pair fails the job, nothing written
        result = self.run_commands(regvalpair((0x1400, 1), (0x0400, 1)))
        self.assertEqual(result, (E_TIMEOUT, []))
        m.cmd_room = None
        stream = skip(regvalpair((0x0400, 7)))
        self.assertEqual(self.run_commands(stream, context=1), (OK, [(0x0400, 7)]))  # reloads

    def test_s2_refuses_every_offset_outside_the_decode_windows(self):
        for off in (0x0000, 0x03FC, 0x0500, 0x05FC, 0x0608, 0x0680, 0x0694, 0x06FC, 0x2000, 0x2FEC,
                    0xFFFC, 0x10000, 0xFFFFFFFC, 0x0402, 0x0701):  # fmt: skip
            with self.subTest(offset=hex(off)):
                # A refused command writes none of its pairs, even the valid ones.
                stream = regvalpair((0x0400, 1), (off, 2), (0x0800, 3)) + [COMPLETION]
                self.assertEqual(self.run_ctrl(stream), (E_RANGE, []))

    def test_pairs_carry_the_mtx_bus_address(self):
        # Measured: the host emits each pair's register as its MTX bus
        # address (0x04800000 + offset; src/video/msvdx_validate.c checks it so),
        # and intel stores to it. A bare offset is outside the window: refused.
        raw = [0x1 << 28 | 1, 0x08EC, 5]  # VEC VLC_ADDR0 as a bare offset
        self.assertEqual(self.run_commands(raw), (E_RANGE, []))
        raw = [0x1 << 28 | 1, MTX_BUS + 0x08EC, 5]  # what the host writes
        self.assertEqual(self.run_commands(raw), (OK, [(0x08EC, 5)]))
        raw = [0x1 << 28 | 1, 0x04900000 + 0x08EC, 5]  # another bus block
        self.assertEqual(self.run_commands(raw), (E_RANGE, []))

    def test_rendec_words_go_to_the_write_port_in_order(self):
        m = self.host.mtx
        words = [0x0001000B, 0, 0x00230013, 0xFFFFFFFF, 7]
        self.assertEqual(self.run_commands(rendec(*words)), (OK, [(RENDEC_DATA, w) for w in words]))
        self.assertEqual(self.run_commands(rendec()), (OK, []))  # no words, no write
        # A word waits for room (bit 0); other set bits are not room.
        m.rendec_wait = 40
        self.assertEqual(
            self.run_commands(rendec(5, 6)), (OK, [(RENDEC_DATA, 5), (RENDEC_DATA, 6)])
        )
        self.assertEqual(m.rendec_wait, 0)
        m.rendec_room = 6  # the back-end-start token's five words and one more
        self.assertEqual(self.run_commands(rendec(5, 6)), (E_TIMEOUT, [(RENDEC_DATA, 5)]))
        m.rendec_room = None

    def test_control_fetch_brings_the_stream_through_channel_0(self):
        m = self.host.mtx
        m.mmio[CONTROL] = 0x0021_1F05  # other bits of MSVDX_CONTROL survive the select
        stream = regvalpair((0x0400, 0xAB))
        self.assertEqual(self.run_commands(stream), (OK, [(0x0400, 0xAB)]))
        # One core-DMA start: PER_HOLD 7, the render's descriptor VA, MMU group
        # 0, DMAC_CH0_SELECT clear; the stream reached ctrl_buf from it.
        starts = [s for s in m.dma_starts if s[0] == 0]
        self.assertEqual(starts, [(0, 7, DESC_VA, 0, 0)])
        controls = [v for r, v in m.writes if r == CONTROL]
        self.assertEqual(controls[0], 0x0021_0F05)

    def test_fetch_waits_for_list_fin_and_clears_it(self):
        m = self.host.mtx
        reads = {"n": 0}
        load = m.load

        def slow(addr):  # IRQ_STAT shows LIST_FIN only from the 30th read on
            if addr == 0x04800000 + DMAC[0] + 0xC:
                reads["n"] += 1
                if reads["n"] < 30:
                    return 0x0000_0003
            return load(addr)

        m.load = slow
        self.assertEqual(self.run_commands([]), (OK, []))
        self.assertGreaterEqual(reads["n"], 30)
        # Other status bits are written back as read; only TRANSFER_FIN/LIST_FIN go.
        m.mmio[DMAC[0] + 0xC] = 0
        m.load = lambda addr: 0x0022_0003 if addr == 0x04800000 + DMAC[0] + 0xC else load(addr)
        result, writes = self.run_commands([], setup=False)
        self.assertEqual((result, writes[8]), (OK, (DMAC[0] + 0xC, 0x0000_0003)))

    def test_stuck_fetch_fails_the_job_within_its_bound(self):
        m = self.host.mtx
        m.dma_hang = True
        result, writes = self.run_ctrl([COMPLETION], setup=False, budget=20_000_000)
        # Nothing after the start: no job setup, no command ran.
        self.assertEqual((result, writes), (E_TIMEOUT, self.fetch_writes(4)[:8]))
        # The channel stays busy: the next job waits for it first and fails
        # before any write; the host's reset (S4) is what clears it.
        self.assertEqual(
            self.run_ctrl([COMPLETION], setup=False, budget=20_000_000), (E_TIMEOUT, [])
        )

    def test_slldma_starts_channel_0_and_completion_waits_for_it(self):
        m = self.host.mtx
        va, ack = 0x0ABC_DEF0, [(DMAC[0] + 0xC, 0)]
        slldma = 0xC << 28 | va >> 4
        self.assertEqual(self.run_commands([slldma]), (OK, self.stream_dma(va)))
        self.assertIn((0, 7, va, 0, SELECT), m.dma_starts)
        # Two in a row: the second waits for the first (its FIN is cleared).
        self.assertEqual(self.run_commands([slldma, slldma]),
                         (OK, self.stream_dma(va) + ack + self.stream_dma(va)))  # fmt: skip
        # A job that is refused before its COMPLETION leaves its list running:
        # the next job's fetch waits for that list first.
        self.assertEqual(self.run_ctrl([slldma, 0xF << 28])[0], E_OPCODE)
        result, writes = self.run_ctrl(SR_SETUP + [COMPLETION], setup=False)
        self.assertEqual((result, writes[:1]), (OK, ack))
        # The last one's wait is at COMPLETION, before the front end's first step.
        result, writes = self.run_ctrl(SR_SETUP + [slldma, COMPLETION])
        done = self.vld_completion(SR_SETUP[0], SR_SETUP[1], vec=0x100)
        dma = self.stream_dma(va) + ack + done
        self.assertEqual((result, writes[-len(dma) :]), (OK, dma))
        # A stuck SLLDMA (the fetch works) fails the job at COMPLETION's wait.
        m.dma_hang = "stream"
        result = self.run_ctrl([slldma, COMPLETION], budget=20_000_000)
        self.assertEqual(result, (E_TIMEOUT, self.stream_dma(va)))
        m.dma_hang = False

    def test_sr_setup_takes_four_words_ending_in_its_list(self):
        m = self.host.mtx
        for n, flags in enumerate((0, 1, 4, 5)):
            with self.subTest(flags=flags):
                stream = [0xB << 28 | flags, 3, 0x1ABCDEF, 0xA << 28 | 0x300, COMPLETION]
                want = self.sr_writes(flags, 0x1ABCDEF, 0xA << 28 | 0x300, first=n == 0)
                result, writes = self.run_ctrl(stream)
                self.assertEqual((result, writes[: len(want)]), (OK, want))
                self.assertEqual(writes[len(want)][0], SR_CMD)  # COMPLETION's bit skip
                self.assertEqual(m.copro_writes[-1], (0, 8))
                self.assertEqual(m.dma_starts[-1], (2, 7, 0x3000, 0, SELECT))
        for name, stream in {
            "flag bit 1": [0xB << 28 | 2, 3, 0x400, 0xA << 28 | 0x300],
            "flag bit 3": [0xB << 28 | 8, 3, 0x400, 0xA << 28 | 0x300],
            "high flag": [0xB << 28 | 1 << 27, 3, 0x400, 0xA << 28 | 0x300],
            "SLLDMA list": [0xB << 28, 3, 0x400, 0xC << 28 | 0x300],
            "no list": [0xB << 28, 3, 0x400, 0x0],
        }.items():
            with self.subTest(name):
                self.assertEqual(self.run_ctrl(stream + [COMPLETION]), (E_FIELD, []))

    def test_sr_setup_waits_for_the_response_and_keeps_the_stream(self):
        m = self.host.mtx
        m.copro_read = (0xDEAD_BEEF, 0x1234_5678)  # the read-back lands in D0Ar6/D1Ar3
        m.copro_resp_wait = 25
        stream = SR_SETUP + regvalpair((0x0400, 9)) + [COMPLETION]
        result, writes = self.run_ctrl(stream)
        self.assertEqual(result, OK)
        self.assertIn((0x0400, 9), writes)  # the stream went on
        self.assertEqual(m.copro_resp_wait, 0)
        m.copro_resp_hang = True
        result, writes = self.run_ctrl(SR_SETUP + [COMPLETION], budget=20_000_000)
        self.assertEqual(result, E_TIMEOUT)
        self.assertEqual(writes[-1][0], DMAC[2] + 4)  # stopped after the channel-2 start
        m.copro_resp_hang = False

    def test_commands_before_a_refused_one_have_run(self):
        stream = regvalpair((0x0400, 1)) + regvalpair((0x0680, 0)) + [COMPLETION]
        self.assertEqual(self.run_ctrl(stream), (E_RANGE, [(0x0400, 1)]))

    def test_operands_never_run_past_the_stream(self):
        cases = {
            "pairs": [0x1 << 28 | 2, 0x0400, 1, 0x0404],
            "header": HEADER[:3],
            "vc1 header": HEADER_VC1[:5],
            "sr setup": SR_SETUP[:3],
            "rendec": [0x2 << 28 | 3, 0, 0],
            "skip to the end": skip([0x0, 0x0]),
            "huge count": [0x1 << 28 | 0xFFFFF, 0x0400, 1],
        }
        for name, stream in cases.items():
            with self.subTest(name):
                self.assertEqual(self.run_ctrl(stream), (E_BOUNDS, []))

    def test_unknown_opcodes_fail(self):
        for op in (
            0x3,
            0x4,
            0x5,
            0xA,
            0xD,
            0xE,
            0xF,
        ):  # NEXT_SEG, an LLDMA of its own, unassigned: the validator refuses them
            with self.subTest(opcode=op):
                self.assertEqual(self.run_ctrl([op << 28, COMPLETION]), (E_OPCODE, []))

    def test_nop_is_a_one_word_no_op(self):
        # The host validator accepts NOP with no operands; its low 28 bits are ignored.
        stream = [0x0, 0x0FFFFFFF] + regvalpair((0x0400, 1)) + [0x0]
        self.assertEqual(self.run_commands(stream), (OK, [(0x0400, 1)]))
        self.assertEqual(self.run_ctrl([0x0]), (E_END, []))  # still needs its COMPLETION

    def test_reserved_fields_fail(self):
        for stream in (regvalpair((0x0400, 1), flags=1) + [COMPLETION],
                       [0x2 << 28 | 1 << 20 | 1, 0, COMPLETION],
                       skip([SLLDMA], cond=0) + [COMPLETION],
                       skip([SLLDMA], cond=2) + [COMPLETION],
                       [0x8 << 28 | 1 << 24 | 1 << 20 | 1, SLLDMA, COMPLETION],
                       [0x8 << 28 | 1 << 20, COMPLETION]):  # fmt: skip
            with self.subTest(stream=[hex(w) for w in stream]):
                self.assertEqual(self.run_ctrl(stream), (E_FIELD, []))

    def test_stream_ends_with_its_completion(self):
        self.assertEqual(self.run_ctrl(regvalpair((0x0400, 1))), (E_END, [(0x0400, 1)]))
        self.assertEqual(self.run_ctrl([COMPLETION, SLLDMA]), (E_END, []))
        self.assertEqual(self.run_commands([]), (OK, []))

    def test_stream_size_is_checked(self):
        for size in (0, 2, 6, 2052, 4092):
            with self.subTest(size=size):
                self.assertEqual(self.run_ctrl([COMPLETION], ctrl_bytes=size), (E_SIZE, []))
        self.assertEqual(self.run_commands([0x0] * 507), (OK, []))  # 2048 B, most of them NOPs

    def test_skip_body_runs_unless_the_context_is_still_loaded(self):
        stream = skip(regvalpair((0x0400, 7))) + regvalpair((0x0404, 8))
        both, tail = [(0x0400, 7), (0x0404, 8)], [(0x0404, 8)]
        self.assertEqual(self.run_commands(stream, context=3), (OK, both))  # no previous job
        self.assertEqual(self.run_commands(stream, context=3), (OK, tail))  # same context
        self.assertEqual(self.run_commands(stream, context=4), (OK, both))  # another context
        self.assertEqual(self.run_commands(stream, context=4 | 0x100), (OK, tail))  # tag is 8 bits
        self.assertEqual(self.run_ctrl([0x3 << 28], context=4)[0], E_OPCODE)
        self.assertEqual(self.run_commands(stream, context=4), (OK, both))  # a refused job reloads

    # Context save and restore (spec A4, context.s). A sync job (ASYNC_MODE 0)
    # saves at slice done unless its front end reached the picture's last
    # macroblock; the next sync later slice restores.
    SYNC_H264, SYNC_VC1 = 1 << 16, 2 << 16
    SAVE_VA, RESTORE_VA = 0x1000, 0x2000  # HEADER's descriptor addresses

    def vlr(self, start, entries):
        """The VLR command ring in VEC RAM (0x440..0x6c0, 8-byte entries) from
        byte offset start, wrapping, and its pointer register."""
        m, off = self.host.mtx, start
        m.mmio[0x08D8] = start
        for reg, value in entries:
            m.mmio[0x2000 + off], m.mmio[0x2000 + off + 4] = reg, value
            off = 0x440 if off + 8 == 0x6C0 else off + 8

    def sync_slice(
        self, stream, mode=SYNC_H264, flags=VLD | HOST_INT, events=None, context=1, budget=600000
    ):
        m = self.host.mtx
        m.mmio[ENTDEC_INFO] = 5 << 16  # short of the last macroblock (0)
        m.events = events
        return self.run_ctrl(stream, mode=mode, flags=flags, context=context, budget=budget)

    def after(self, first):
        """The slice writes from the first occurrence of `first` on."""
        return self.slice_writes[self.slice_writes.index(first) :]

    LOG = [(0x0408, 1), (0x0420, 0xAA), (0x0408, 2), (0x0424, 0xBB), (0x0408, 3),
           (0x0428, 0xCC), (0x0404, 0), (0x0430, 0xDD)]  # fmt: skip

    def test_sync_slice_saves_its_register_log(self):
        m = self.host.mtx
        self.vlr(0x6A8, self.LOG)  # wraps after three entries
        events = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION],
                                    flags=VLD | HOST_INT | FIRST_SLICE, events=events)  # fmt: skip
        self.assertEqual(result, OK)
        # The VDEB flush, then the block out: MTX RAM -> memory, 0x66 words.
        self.assertIn((END_SLICE_PICTURE, 2), self.slice_writes)
        cdmaa = self.image.symbols["ctx_log_block"][1] - 0x82880000
        self.assertIn((CDMAA, cdmaa), self.slice_writes)
        self.assertIn((CDMAC, CDMAC_ENABLE | CDMAC_TO_MEMORY | 0x66), self.slice_writes)
        block = m.lists[self.SAVE_VA]
        # From the second MACROBLOCK_NUMBER entry to END_SLICE_PICTURE: tag (codec 1 at bit 12),
        # count, the index bytes (offset >> 1) packed, the values at +0x58.
        self.assertEqual(block[:3], [0x1101, 4, 0x14041204])
        self.assertEqual(block[22:26], [2, 0xBB, 3, 0xCC])
        self.assertEqual(m.load(self.image.symbols["ctx_prev_saved"][1]), 1)

    def test_mbaff_or_ending_on_the_first_mb_opens_the_gate_earlier(self):
        m = self.host.mtx
        # N = 2, one less with MBAFF, one less again when the front end ended
        # on the job's first macroblock (0): from the N-th MACROBLOCK_NUMBER on.
        for flags, info, count in ((0, 5, 4), (MBAFF, 5, 6), (0, 0, 6), (MBAFF, 0, 7)):
            with self.subTest(mbaff=bool(flags), first_mb=info == 0):
                self.host = Host()
                self.image, m = self.host.image, self.host.mtx
                self.vlr(0x440, [(0x0420, 0xA0)] + self.LOG)
                events = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
                m.events = events
                m.mmio[ENTDEC_INFO] = info << 16
                stream = HEADER + SR_SETUP + [COMPLETION]
                size = 4 * len(stream)
                for i, w in enumerate(render(9, ctrl_bytes=size, mode=self.SYNC_H264,
                                             flags=VLD | HOST_INT | FIRST_SLICE | flags)):  # fmt: skip
                    m.store(self.image.symbols["msg_buf"][1] + 4 * i, w)
                # The render's last macroblock 9: info 0 is not the picture end.
                m.store(self.image.symbols["msg_buf"][1] + 24, 9 << 16)
                m.lists[DESC_VA] = stream
                back = self.image.symbols["main_loop"][1]
                m.regs[mtx.REGISTERS["D1RTP"]] = back
                m.pc = self.image.symbols["ctrl_run"][1]
                m.run(lambda m: m.pc == back, budget=600000)
                self.assertEqual(m.regs[mtx.REGISTERS["D1RE0"]], OK)
                self.assertEqual(m.lists[self.SAVE_VA][1], count)

    def test_next_slice_restores_and_replays_the_log(self):
        m = self.host.mtx
        self.vlr(0x6A8, self.LOG)
        save = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
        self.sync_slice(HEADER + SR_SETUP + [COMPLETION], flags=VLD | HOST_INT | FIRST_SLICE,
                        events=save)  # fmt: skip
        # The next slice, same context: the back-end start sees the saved job;
        # the restore point replays the block still in MTX RAM (no load), then
        # the front end starts.
        events = ["token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE]
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events)
        self.assertEqual(result, OK)
        replay = self.after((OPERATING_MODE, self.SYNC_H264 | 3 << 13))
        self.assertEqual(replay[:9], [
            (OPERATING_MODE, self.SYNC_H264 | 3 << 13),
            (0x1408, 2), (0x1424, 0xBB),
            (0x1608, 2),  # the second MACROBLOCK_NUMBER at i = 2: entry 0 to bank 0x600
            (0x1408, 3), (0x1428, 0xCC),
            (END_SLICE_PICTURE, 0), (OPERATING_MODE, self.SYNC_H264), (SLICE_PARAMS, 0xA1),
        ])  # fmt: skip
        self.assertNotIn((CDMAC, CDMAC_ENABLE | 0x66), self.slice_writes)
        self.assertEqual(m.rendec_read, [])  # the token's last word was popped

    def test_restore_into_a_new_context_loads_the_block_and_resets_the_vdeb(self):
        m = self.host.mtx
        # Saved under the context's earlier tag: the host gives a returning
        # context a new one, so the block's tag is never the job's.
        m.lists[self.RESTORE_VA] = [0x1101, 1, 0x04] + [0] * 19 + [7] + [0] * 79
        self.vlr(0x440, [(0x0404, 0)])
        # The flush-and-reset waits for slice done and flush done together.
        events = ["token", "token", "token", EV_SLICE_DONE | EV_FLUSH_DONE, EV_FE_END,
                  EV_SLICE_DONE, EV_FLUSH_DONE]  # fmt: skip
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events, context=2)
        self.assertEqual(result, OK)
        load = self.after((CDMAC, CDMAC_ENABLE | 0x66))
        self.assertEqual(load[0], (CDMAC, CDMAC_ENABLE | 0x66))  # memory -> MTX RAM
        self.assertIn((CLEAR, EV_SLICE_DONE | EV_FLUSH_DONE), load)
        flush_mode = self.SYNC_H264 & ~(7 << 16) | 1 << 16 | 2 << 13
        self.assertIn((OPERATING_MODE, flush_mode), load)
        replay = self.after((OPERATING_MODE, self.SYNC_H264 | 3 << 13))
        self.assertEqual(replay[1], (0x1408, 7))

    def test_restore_into_a_new_context_ignores_a_block_in_mtx_ram(self):
        # Another context's block left in MTX RAM under this job's tag (the
        # 8-bit tag wrapped): a new context always loads its own page.
        m = self.host.mtx
        block = self.image.symbols["ctx_log_block"][1]
        for i, w in enumerate([0x1102, 1, 0x04] + [0] * 19 + [9]):
            m.store(block + 4 * i, w)
        m.lists[self.RESTORE_VA] = [0x117F, 1, 0x04] + [0] * 19 + [7] + [0] * 79
        self.vlr(0x440, [(0x0404, 0)])
        events = ["token", "token", "token", EV_SLICE_DONE | EV_FLUSH_DONE, EV_FE_END,
                  EV_SLICE_DONE, EV_FLUSH_DONE]  # fmt: skip
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events, context=2)
        self.assertEqual(result, OK)
        self.assertIn((CDMAC, CDMAC_ENABLE | 0x66), self.slice_writes)
        replay = self.after((OPERATING_MODE, self.SYNC_H264 | 3 << 13))
        self.assertEqual(replay[1], (0x1408, 7))

    def test_restore_into_a_new_context_writes_no_earlier_range_map(self):
        # An earlier VC-1 job's range words do not reach
        # the flush-and-reset of an H.264 restore.
        m = self.host.mtx
        m.store(self.image.symbols["job_range_y"][1], 0xDEAD0003)
        m.store(self.image.symbols["job_range_uv"][1], 0xBEEF0000)
        m.lists[self.RESTORE_VA] = [0x1102, 1, 0x04] + [0] * 19 + [7] + [0] * 79
        self.vlr(0x440, [(0x0404, 0)])
        events = ["token", "token", "token", EV_SLICE_DONE | EV_FLUSH_DONE, EV_FE_END,
                  EV_SLICE_DONE, EV_FLUSH_DONE]  # fmt: skip
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events, context=2)
        self.assertEqual(result, OK)
        for reg in (LUMA_RANGE, CHROMA_RANGE, RANGE_FLAGS):
            self.assertIn((reg, 0), self.slice_writes)
            self.assertFalse([w for w in self.slice_writes if w[0] == reg and w[1]], hex(reg))

    def test_a_flush_and_reset_timeout_is_fatal(self):
        # A save or replay failure stops the firmware.
        m = self.host.mtx
        m.lists[self.RESTORE_VA] = [0x1102, 1, 0x04] + [0] * 19 + [7] + [0] * 79
        self.vlr(0x440, [(0x0404, 0)])
        events = ["token", "token", "token"]  # slice and flush done never come
        result, _ = self.sync_slice(
            HEADER + SR_SETUP + [COMPLETION], events=events, context=2, budget=20_000_000
        )
        self.assertEqual(result, E_TIMEOUT)
        self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)

    def test_a_good_save_and_replay_complete(self):
        # ctrl_fatal stays set from the job's first token to its end; the
        # dispatcher clears it on success (MessageTests).
        m = self.host.mtx
        self.vlr(0x6A8, self.LOG)
        save = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
        self.sync_slice(HEADER + SR_SETUP + [COMPLETION], flags=VLD | HOST_INT | FIRST_SLICE,
                        events=save)  # fmt: skip
        self.assertEqual(m.load(self.image.symbols["ctx_prev_saved"][1]), 1)
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION],
                                    events=["token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE])  # fmt: skip
        self.assertEqual(result, OK)
        self.assertEqual(m.rendec_read, [])

    def test_vc1_saves_three_words_and_replays_them(self):
        m = self.host.mtx
        events = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
        result, _ = self.sync_slice(HEADER_VC1 + SR_SETUP + [COMPLETION], mode=self.SYNC_VC1,
                                    flags=VLD | HOST_INT | FIRST_SLICE, events=events)  # fmt: skip
        self.assertEqual(result, OK)
        self.assertEqual(m.lists[self.SAVE_VA], [0x2101, 0xB2, 5])
        self.assertIn((CDMAC, CDMAC_ENABLE | CDMAC_TO_MEMORY | 3), self.slice_writes)
        events = ["token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE]
        result, _ = self.sync_slice(HEADER_VC1 + SR_SETUP + [COMPLETION], mode=self.SYNC_VC1,
                                    events=events)  # fmt: skip
        self.assertEqual(result, OK)
        replay = self.after((OPERATING_MODE, self.SYNC_VC1 | 3 << 13))
        self.assertEqual(replay[:6], [
            (OPERATING_MODE, self.SYNC_VC1 | 3 << 13), (SLICE_PARAMS, 0xB2), (0x1408, 5),
            (END_SLICE_PICTURE, 0), (OPERATING_MODE, self.SYNC_VC1), (SLICE_PARAMS, 0xB2),
        ])  # fmt: skip

    def test_mpeg4_fe_end_saves_its_front_end(self):
        # Spec A4: every MPEG-4 FE end of slice, sync or not,
        # after the whole end-of-slice sequence (command 4 last), MMU group 0.
        m = self.host.mtx
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], mode=4 << 16 | 1 << 13,
                                    flags=VLD | HOST_INT | FIRST_SLICE)  # fmt: skip
        self.assertEqual(result, OK)
        self.assertIn((0, 7, 0x1000, 0, SELECT), m.dma_starts)
        writes = self.slice_writes
        start = max(i for i, w in enumerate(writes) if w == (DMAC[0] + 4, LIST_START))
        self.assertLess(writes.index((SR_CMD, 4)), start)

    def test_a_queued_render_of_this_context_skips_the_save(self):
        # Spec A4: the first unread to-MTX message decides; it stays
        # in the ring.
        for context, saves in ((1, False), (2, True)):
            with self.subTest(next_context=context):
                self.host = Host()
                self.image, m = self.host.image, self.host.mtx
                self.host.send(render(10, context=context, mode=self.SYNC_H264), wait=False)
                self.vlr(0x440, self.LOG)
                events = [EV_FE_END, "token", "token", EV_SLICE_DONE] + (
                    [EV_FLUSH_DONE] if saves else [])  # fmt: skip
                result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION],
                                            flags=VLD | HOST_INT | FIRST_SLICE, events=events)  # fmt: skip
                self.assertEqual(result, OK)
                self.assertEqual((END_SLICE_PICTURE, 2) in self.slice_writes, saves)
                self.assertEqual(m.load(self.image.symbols["tomtx_rd"][1]), 0)

    def test_async_or_picture_end_does_not_save(self):
        # The front end stops at macroblock 5 or at the render's last one (0).
        for mode, info in ((self.SYNC_H264 | 1 << 13, 5), (self.SYNC_H264, 0)):
            with self.subTest(mode=hex(mode), info=info):
                self.host = Host()
                self.image = self.host.image
                self.host.mtx.mmio[ENTDEC_INFO] = info << 16
                result, _ = self.run_ctrl(HEADER + SR_SETUP + [COMPLETION], mode=mode,
                                          flags=VLD | HOST_INT | FIRST_SLICE)  # fmt: skip
                self.assertEqual(result, OK)
                self.assertNotIn((END_SLICE_PICTURE, 2), self.slice_writes)
                self.assertNotIn(self.SAVE_VA, self.host.mtx.lists)

    def test_empty_log_only_pops(self):
        m = self.host.mtx
        m.lists[self.RESTORE_VA] = [0x1101, 0] + [0] * 100
        events = ["token", "token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE]
        self.vlr(0x440, [(0x0404, 0)])
        result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events)
        self.assertEqual(result, OK)
        self.assertNotIn((OPERATING_MODE, self.SYNC_H264 | 3 << 13), self.slice_writes)
        self.assertEqual(m.rendec_read, [])

    def test_restore_failures_are_fatal(self):
        cases = (
            ("no HEADER", SR_SETUP + [COMPLETION], None, E_NO_HEADER),
            ("never saved", HEADER + SR_SETUP + [COMPLETION], [0] * 102, E_RESTORE),
            # The slot's earlier VC-1 block: the codec bits (12 up) are not H.264's.
            (
                "another codec",
                HEADER + SR_SETUP + [COMPLETION],
                [0x2101, 1, 0x04] + [0] * 99,
                E_RESTORE,
            ),
            (
                "over 80 pairs",
                HEADER + SR_SETUP + [COMPLETION],
                [0x1101, 81] + [0] * 100,
                E_RESTORE,
            ),
            (
                "odd index",
                HEADER + SR_SETUP + [COMPLETION],
                [0x1101, 1, 0x05] + [0] * 99,
                E_RESTORE,
            ),
        )
        for name, stream, block, reason in cases:
            with self.subTest(name):
                self.host = Host()
                self.image, m = self.host.image, self.host.mtx
                if block is not None:
                    m.lists[self.RESTORE_VA] = block
                # A new context: the replay's flush-and-reset sees its two bits.
                events = ["token", "token", "token", EV_SLICE_DONE | EV_FLUSH_DONE]
                result, _ = self.sync_slice(stream, events=events)
                self.assertEqual(result, reason)
                self.assertEqual(m.load(self.image.symbols["ctrl_fatal"][1]), 1)

    def test_a_restore_ends_before_the_front_end_starts(self):
        # COMPLETION leaves a sync later slice's front end off; the replay's last
        # writes come first (device: an FE running during the replay shifted
        # VDEB's above-row writeback).
        m = self.host.mtx
        self.vlr(0x6A8, self.LOG)
        save = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
        self.sync_slice(HEADER + SR_SETUP + [COMPLETION], flags=VLD | HOST_INT | FIRST_SLICE,
                        events=save)  # fmt: skip
        m.mmio[VEC_CONTROL] = 0x0001_0F00
        events = ["token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE]
        result, writes = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events)
        self.assertEqual(result, OK)
        self.assertNotIn(VEC_CONTROL, [reg for reg, _ in writes])
        fe_on = (VEC_CONTROL, 0x0F01)
        self.assertEqual([w for w in self.slice_writes if w[0] == VEC_CONTROL], [fe_on])
        self.assertEqual(self.after((END_SLICE_PICTURE, 0))[:5], [
            (END_SLICE_PICTURE, 0), (OPERATING_MODE, self.SYNC_H264), (SLICE_PARAMS, 0xA1),
            fe_on, (CLEAR, EV_FE_END),
        ])  # fmt: skip

    def test_without_a_restore_the_front_end_starts_after_the_token_tail(self):
        # A sync later slice in a known context after an unsaved job: the
        # restore point's tail check alone, then the front end.
        m, sym = self.host.mtx, self.image.symbols
        m.store(sym["ctrl_prev_context"][1], 0x101)
        m.store(sym["ctrl_prev_codec"][1], 0x100 | codec(self.SYNC_H264))
        m.store(sym["ctx_prev_saved"][1], 0)
        m.mmio[VEC_CONTROL] = 0x0001_0F00
        events = ["token", "token", EV_FE_END, EV_SLICE_DONE, EV_FLUSH_DONE]
        result, writes = self.sync_slice(HEADER + SR_SETUP + [COMPLETION], events=events)
        self.assertEqual(result, OK)
        self.assertEqual(m.load(sym["job_restore"][1]), 0)
        self.assertNotIn(VEC_CONTROL, [reg for reg, _ in writes])
        self.assertNotIn((OPERATING_MODE, self.SYNC_H264 | 3 << 13), self.slice_writes)
        # The back-end start's writes, the restore point's clear, the front end.
        tokens = [i for i, w in enumerate(self.slice_writes) if w == (CLEAR, EV_MTXBLOCK)]
        self.assertEqual(len(tokens), 2)
        self.assertEqual(self.slice_writes[tokens[1] :][:3], [
            (CLEAR, EV_MTXBLOCK), (VEC_CONTROL, 0x0F01), (CLEAR, EV_FE_END),
        ])  # fmt: skip

    def test_the_log_walk_wraps_from_any_start_outside_the_ring(self):
        # VEC_VLR_COMMANDS_BUF_POINTER & 0xffc is 4-byte granular: a start 4
        # mod 8 steps over the ring end (0x6c0) without meeting it, and a start
        # outside the ring never meets it. Both go on at the ring start
        # (0x440); the entries there (decoys here) are not the log's.
        ring = [(0x0420, 0xAA), (0x0408, 2), (0x0424, 0xBB), (0x0404, 0)]
        decoys = [(0x0408, 1), (0x0408, 7), (0x0428, 0xEE), (0x0404, 0)]
        log4 = ([0x1101, 4, 0x14041204], [2, 0xBB, 3, 0xCC])
        cases = (
            (0x6BC, decoys, ring, ([0x1101, 2, 0x1204], [2, 0xBB])),  # not [7, 0xEE]
            (0x6C0, [(0x0404, 0)], self.LOG, log4),  # at the end: not an empty log
            (0x700, [(0x0404, 0)], self.LOG, log4),
            (0x438, [(0x0404, 0)], self.LOG, log4),
        )
        for start, there, log, (head, values) in cases:
            with self.subTest(start=hex(start)):
                self.host = Host()
                self.image, m = self.host.image, self.host.mtx
                self.vlr(0x440, log)
                for i, (reg, value) in enumerate(there):
                    at = 0x2000 + start + 8 * i
                    m.mmio[at], m.mmio[at + 4] = reg, value
                m.mmio[0x08D8] = start
                events = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
                result, _ = self.sync_slice(HEADER + SR_SETUP + [COMPLETION],
                                            flags=VLD | HOST_INT | FIRST_SLICE, events=events)  # fmt: skip
                self.assertEqual(result, OK)
                block = m.lists[self.SAVE_VA]
                self.assertEqual((block[:3], block[22 : 22 + len(values)]), (head, values))


# Slice overlap (spec A6): an MPEG-2 render
# (CODEC_MODE 3, ASYNC_MODE 1, as our VA driver's) whose front end stops short
# of RENDER +26 (here MB 5 of 0x200).
MPEG2 = 3 << 16 | ASYNC1
SHORT_MB, LAST_MB = 5, 0x200
FE_WDT, BE_WDT, BE_CM0 = 0x0664, 0x0670, 0x0678
EVENT_POLLS = MODEL_EVENT_POLLS  # slice.s, scaled for the model


def mpeg2(fence, flags, last=LAST_MB, **kw):
    words = render(fence, VLD | flags, mode=MPEG2, **kw)
    words[6] = last << 16
    return words


class OverlapTests(unittest.TestCase):
    """Spec A6: the early return, its six conditions, the
    pending slice's one handler (prev_resolve) at resolve points (a)-(e), and
    the counter ovl_early (also COMMS_SCRATCH); `polls` counts prev_resolve's
    INTERRUPT_STATUS reads in the interpreter."""

    def setUp(self):
        ControlStreamTests.setUp(self)
        m = self.host.mtx
        lo, hi = (self.image.symbols[n][1] for n in ("prev_resolve", "vdeb_reset"))
        status = 0x04800000 + m.c["MSVDX_INTERRUPT_STATUS"]
        load = m.load
        self.polls = 0

        def counted(addr):
            if addr == status and lo <= m.pc < hi:
                self.polls += 1
            return load(addr)

        m.load = counted

    run_ctrl = ControlStreamTests.run_ctrl
    fetch_writes = ControlStreamTests.fetch_writes
    vc1_reset_writes = ControlStreamTests.vc1_reset_writes
    slice_expect = ControlStreamTests.slice_expect

    def ld(self, name):
        return self.host.mtx.load(self.image.symbols[name][1])

    def st(self, name, value):
        self.host.mtx.store(self.image.symbols[name][1], value)

    def early(self, **kw):
        """One MPEG-2 NO_RESPONSE job through ctrl_run that returns early."""
        self.host.mtx.mmio[ENTDEC_INFO] = SHORT_MB << 16
        kw.setdefault("flags", VLD | NO_RESPONSE)
        kw.setdefault("mode", MPEG2)
        result = self.run_ctrl(SR_SETUP + [COMPLETION], **kw)
        self.assertEqual(result[0], OK)
        self.assertEqual(self.ld("prev_pending"), 1)
        return result

    # --- The early return ---------------------------------------------------

    def test_mpeg2_no_reply_job_returns_before_its_slice_done(self):
        m, c = self.host.mtx, self.image.constants
        m.mmio[BE_CM0] = 0xBB80  # a seeded back-end watchdog
        self.early()
        # FE end and back-end start only: no slice done, no BE watchdog disarm.
        expect = self.slice_expect(tokens=2, picture_end=False, control=m.mmio[CONTROL],
                                   armed=True)[:-2]  # fmt: skip
        self.assertEqual(self.slice_writes, expect + [(c["COMMS_SCRATCH"], 1)])
        self.assertEqual(m.event_queue, [EV_SLICE_DONE])  # still due in hardware
        self.assertEqual(
            [self.ld(n) for n in ("prev_tag", "prev_fence", "ctx_prev_saved", "ovl_early")],
            [0x101, 9, 0, 1],
        )
        self.assertEqual(m.mmio[c["COMMS_SCRATCH"]], 1)
        # The next render of the picture goes on (a); its loop takes the
        # pending slice's done first (one read), then returns early itself.
        self.early()
        self.assertEqual(self.slice_writes[2:4], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])
        self.assertEqual((self.ld("ovl_early"), self.polls), (2, 1))
        self.assertEqual(m.mmio[c["COMMS_SCRATCH"]], 2)
        scratch = [v for r, v in m.writes if r == c["COMMS_SCRATCH"]]
        self.assertEqual(scratch, [1, 2])

    def test_early_return_comes_after_both_fe_end_and_back_end_start(self):
        # Condition 4: with the back-end start not yet back at FE
        # end, the job waits for it, then returns; in the other order it
        # returns at FE end. Without it the job stays in its loop: a slice
        # done then is out of order, as before.
        m = self.host.mtx
        self.st("ctrl_prev_codec", 0x100 | 3)  # no codec-change token
        for events, last in (([EV_FE_END, "token", EV_SLICE_DONE], (0x0434, 0)),
                             (["token", EV_FE_END, EV_SLICE_DONE], (SR_CMD, 4))):  # fmt: skip
            with self.subTest(events=events):
                before = self.ld("ovl_early")
                m.events = events
                self.early()
                queue, m.event_queue = m.event_queue, []
                self.st("prev_pending", 0)  # as if resolved: the next run starts clean
                self.assertEqual(self.slice_writes[-2], last)
                self.assertEqual(queue, [EV_SLICE_DONE])
                self.assertEqual(self.ld("ovl_early"), before + 1)
        m.events = [EV_FE_END, EV_SLICE_DONE]
        m.mmio[ENTDEC_INFO] = SHORT_MB << 16
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | NO_RESPONSE)[0], E_ORDER)  # fmt: skip

    def test_each_condition_blocks_the_early_return(self):
        mpeg2_no_reply = (MPEG2, VLD | NO_RESPONSE)
        cases = {
            "sync": (3 << 16, VLD | NO_RESPONSE | FIRST_SLICE),
            "mpeg4": (4 << 16 | ASYNC1, VLD | NO_RESPONSE),
            "h264": (1 << 16 | ASYNC1, VLD | NO_RESPONSE),
            "vc1": (2 << 16 | ASYNC1, VLD | NO_RESPONSE),
            "reply due": (MPEG2, VLD | HOST_INT),
            "picture end": mpeg2_no_reply,
            "pending": mpeg2_no_reply,
        }
        for name, (mode, flags) in cases.items():
            with self.subTest(name):
                self.setUp()
                m, sym = self.host.mtx, self.image.symbols
                m.mmio[ENTDEC_INFO] = (0 if name == "picture end" else SHORT_MB) << 16
                stream = SR_SETUP + [COMPLETION]
                if name in ("mpeg4", "sync"):  # both save a context
                    stream = HEADER + stream
                if name == "sync":
                    m.events = [EV_FE_END, "token", "token", EV_SLICE_DONE, EV_FLUSH_DONE]
                if name == "pending":
                    # Condition 6, unreachable through events ((b) and (c)
                    # resolve first): a slice marked pending at the check.
                    # No early return; its bit 18 after the back-end start is
                    # then out of order (A6 (b2)): CTRL_E_ORDER, fatal.
                    m.events = [EV_FE_END, "token", "token", EV_SLICE_DONE]
                    at, step, poked = sym["slice_events__L_ovl_try"][1], m.step, []

                    def poke(at=at, step=step, m=m, poked=poked):
                        if m.pc == at and not poked and self.ld("slice_state") & 0x22 == 0x22:
                            poked.append(1)  # FE end sequence and back-end start both done
                            self.st("prev_pending", 1)
                        step()

                    m.step = poke
                result = self.run_ctrl(stream, mode=mode, flags=flags)
                self.assertEqual(self.ld("ovl_early"), 0)
                self.assertEqual(m.event_queue, [])
                if name == "pending":
                    self.assertEqual((result[0], self.ld("ctrl_fatal")), (E_ORDER, 1))
                    continue
                self.assertEqual(result[0], OK)
                self.assertEqual(self.ld("prev_pending"), 0)
                self.assertIn((CLEAR, EV_SLICE_DONE), self.slice_writes)

    # --- Resolve points -------------------------------------------------------

    def test_a_ctrl_run_entry_resolves_unless_the_same_picture_goes_on(self):
        others = {
            "context": dict(context=2),
            "fence": dict(fence=10),
            "codec": dict(mode=1 << 16 | ASYNC1),
            "sync": dict(mode=3 << 16, flags=VLD | HOST_INT | FIRST_SLICE),
        }
        for name, kw in others.items():
            with self.subTest(name):
                self.setUp()
                m = self.host.mtx
                self.early()
                before = len(m.writes)
                kw = {"mode": MPEG2, "flags": VLD | NO_RESPONSE, **kw}
                if name == "sync":  # reaches the picture's end: no context to save
                    m.mmio[ENTDEC_INFO] = 0
                stream = SR_SETUP + [COMPLETION]
                self.assertEqual(self.run_ctrl(stream, setup=False, **kw)[0], OK)
                # The pending slice's done before the control fetch.
                self.assertEqual(
                    m.writes[before : before + 2], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0)]
                )
                self.assertEqual(m.writes[before + 2][0], CDMAA)
                self.assertEqual(self.polls, 1)
        # The same picture: no resolve before the front end starts.
        self.setUp()
        self.early()
        result, writes = self.early()
        self.assertNotIn((CLEAR, EV_SLICE_DONE), writes)

    def test_a_failed_resolve_at_entry_is_fatal_before_the_fetch(self):
        m = self.host.mtx
        self.early()
        m.event_queue = [0x2]  # the pending slice ends in an error
        before = len(m.dma_starts)
        result = self.run_ctrl(SR_SETUP + [COMPLETION], context=2, setup=False,
                               mode=MPEG2, flags=VLD | NO_RESPONSE)  # fmt: skip
        self.assertEqual(result, (E_DECODE, []))
        self.assertEqual(len(m.dma_starts), before)
        self.assertEqual((self.ld("ctrl_fatal"), self.ld("ctrl_error_status")), (1, 0x2))

    def test_b_back_end_start_waits_for_the_pending_slice(self):
        # Words 0-3 popped, the slice done resolved,
        # then the fifth word and the set-up.
        m = self.host.mtx
        self.early()
        m.event_jobs = [["token", EV_SLICE_DONE, EV_FE_END, EV_SLICE_DONE]]
        m.clear_log = []
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | HOST_INT)[0], OK)  # fmt: skip
        self.assertEqual(self.slice_writes[2:6], [(CLEAR, EV_MTXBLOCK), (CLEAR, EV_SLICE_DONE),
                                                  (BE_WDT, 0), (0x0414, 0)])  # fmt: skip
        events = [e for e in m.clear_log if e[0] in (EV_MTXBLOCK, EV_SLICE_DONE)]
        self.assertEqual(events[:2], [(EV_MTXBLOCK, 5), (EV_SLICE_DONE, 1)])
        self.assertEqual(self.slice_writes[-2:], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])
        self.assertEqual((self.ld("prev_pending"), self.ld("ovl_early")), (0, 1))

    def test_c_fe_end_resolves_after_its_watchdog_is_disarmed(self):
        m = self.host.mtx
        self.early()
        m.event_jobs = [[EV_FE_END, EV_SLICE_DONE, "token", EV_SLICE_DONE]]
        self.early()  # and returns early itself after its back-end start
        self.assertEqual(self.slice_writes[2:6], [(CLEAR, EV_FE_END), (FE_WDT, 0),
                                                  (CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])  # fmt: skip
        self.assertEqual(self.ld("ovl_early"), 2)

    def test_b2_a_slice_done_while_pending_before_the_back_end_start(self):
        # Spec A6 (b2): the pending slice's done before this job's back-end
        # start; after it (b) has resolved it, so both at once is out of order.
        m = self.host.mtx
        self.early()
        # Token first: (b) resolves inside .Lbe_start, before the set-up.
        m.event_jobs = [["token", EV_SLICE_DONE, EV_FE_END, EV_SLICE_DONE]]
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | HOST_INT)[0], OK)  # fmt: skip
        self.assertEqual(self.slice_writes[2:6], [(CLEAR, EV_MTXBLOCK), (CLEAR, EV_SLICE_DONE),
                                                  (BE_WDT, 0), (0x0414, 0)])  # fmt: skip
        # The pending done first in the loop: .Lprev_done, then the token.
        self.early()
        m.event_jobs = [[EV_SLICE_DONE, "token", EV_FE_END, EV_SLICE_DONE]]
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | HOST_INT)[0], OK)  # fmt: skip
        self.assertEqual(self.slice_writes[2:5], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0),
                                                  (CLEAR, EV_MTXBLOCK)])  # fmt: skip
        self.assertEqual(self.ld("prev_pending"), 0)

    def test_b2_pending_after_the_back_end_start_is_out_of_order(self):
        # Unreachable by construction: a slice marked pending after this job's
        # back-end start, then bit 18: CTRL_E_ORDER, the fatal replies.
        m, sym = self.host.mtx, self.image.symbols
        m.events = ["token", "token", EV_SLICE_DONE]  # one token: the codec change, early
        at, step = sym["slice_events__L_slice_done"][1], m.step

        def poke():
            if m.pc == at and self.ld("slice_state") & 0x2 and not self.ld("prev_pending"):
                self.st("prev_pending", 1)
            step()

        m.step = poke
        self.host.send(render(5), wait=False)
        self.assertEqual(
            self.run_fatal(),
            [[12 | FAILED << 8, 5, EV_SLICE_DONE], [12 | PANIC << 8, 11, EV_SLICE_DONE]],
        )

    def test_latched_token_or_fe_end_survives_a_resolve(self):
        # prev_resolve leaves bits 6 and 0 latched for the current
        # job, which handles them after the resolve.
        m = self.host.mtx
        m.independent = True
        self.early()
        # At (b): the token, then the FE end latched while (b) waits.
        m.event_jobs = [["token", EV_FE_END, EV_SLICE_DONE, EV_SLICE_DONE]]
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | HOST_INT)[0], OK)  # fmt: skip
        w = self.slice_writes
        self.assertEqual(w[2:5], [(CLEAR, EV_MTXBLOCK), (CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])
        self.assertGreater(w.index((CLEAR, EV_FE_END)), w.index((0x0434, 0)))
        self.assertEqual(w[-2:], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])
        self.assertEqual(self.polls, 2)  # FE end latched, then the done
        # At (c): the FE end, then the token latched while (c) waits.
        self.early()
        m.event_jobs = [[EV_FE_END, "token", EV_SLICE_DONE, EV_SLICE_DONE]]
        self.assertEqual(self.run_ctrl(SR_SETUP + [COMPLETION], mode=MPEG2,
                                       flags=VLD | HOST_INT)[0], OK)  # fmt: skip
        w = self.slice_writes
        self.assertEqual(w[2:6], [(CLEAR, EV_FE_END), (FE_WDT, 0), (CLEAR, EV_SLICE_DONE),
                                  (BE_WDT, 0)])  # fmt: skip
        self.assertGreater(w.index((CLEAR, EV_MTXBLOCK)), w.index((SR_CMD, 4)))
        self.assertIn((0x0434, 0), w)  # the token's back-end start ran
        self.assertEqual(w[-2:], [(CLEAR, EV_SLICE_DONE), (BE_WDT, 0)])
        self.assertEqual((self.polls, self.ld("prev_pending")), (4, 0))
        self.assertEqual(m.rendec_read, [])

    def send_early(self, fence=1, **kw):
        """An MPEG-2 NO_RESPONSE render through the ring (not settled)."""
        self.host.mtx.mmio[ENTDEC_INFO] = SHORT_MB << 16
        self.host.send(mpeg2(fence, NO_RESPONSE, **kw), wait=False)

    def reply_after_resolve(self, before):
        """The pending slice's done precedes the reply's write index."""
        writes, c = self.host.mtx.writes[before:], self.host.c
        done = writes.index((CLEAR, EV_SLICE_DONE))
        reply = [i for i, (r, _) in enumerate(writes) if r == c["COMMS_TO_HOST_WRT"]]
        self.assertTrue(reply)
        self.assertLess(done, reply[0])
        self.assertEqual(self.ld("prev_pending"), 0)

    def test_d_refusals_before_the_first_token_resolve_first(self):
        # CMD_FAILED with ctrl_fatal 0 (a page-directory mismatch,
        # a stream size refusal) and UNSUPPORTED wait for the pending slice.
        for name, words in (("ptd", mpeg2(1, HOST_INT, ptd=PD + 0x1000)),
                            ("size", mpeg2(1, HOST_INT, ctrl_bytes=6)),
                            ("unsupported", [8 | INIT << 8, 0x55])):  # fmt: skip
            with self.subTest(name):
                self.setUp()
                before = len(self.host.mtx.writes)
                self.send_early()
                self.host.send(words, wait=False)
                self.host.settle()
                self.reply_after_resolve(before)
                head = [4 | UNSUPPORTED << 8 | INIT << 16] if name == "unsupported" else [
                    12 | FAILED << 8, 1, 0]  # fmt: skip
                self.assertEqual([r[: len(head)] for r in self.host.replies()], [head])
                self.assertEqual(self.polls, 1)

    def test_d_completed_resolves_first(self):
        # Unreachable through events ((c) runs first in a replying job): a slice
        # marked pending at the reply.
        m, sym = self.host.mtx, self.image.symbols
        at, step = sym["prev_resolve"][1], m.step

        def poke():
            if m.pc == at and m.image.function_at(m.reg("D1", 5)) == "on_render":
                if not self.ld("prev_pending") and not self.polls:
                    self.st("prev_pending", 1)
                    m.event_queue = [EV_SLICE_DONE]
            step()

        m.step = poke
        before = len(m.writes)
        self.host.send(render(4))
        self.reply_after_resolve(before)
        self.assertEqual(self.host.replies(), [[12 | COMPLETED << 8, 4, VLD | HOST_INT]])

    def run_fatal(self):
        self.host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt", budget=20_000_000)
        return self.host.replies()

    def test_d_a_failed_resolve_turns_the_reply_fatal(self):
        # A page-directory refusal (before ctrl_run), and a refusal in ctrl_run
        # (CTRL_E_SIZE, a same-picture continuation): HW_PANIC +4 is the
        # resolve's reason alone, CTRL_E_DECODE (not 0x109).
        for name, fence, kw in (("ptd", 2, dict(ptd=PD + 0x1000)),
                                ("size", 1, dict(ctrl_bytes=6))):  # fmt: skip
            with self.subTest(name):
                self.setUp()
                m = self.host.mtx
                m.events = [EV_FE_END, "token", "token", 0x2]  # one token: the codec change
                self.send_early(1)
                self.host.send(mpeg2(fence, HOST_INT, **kw), wait=False)
                # CMD_FAILED without interrupt, then HW_PANIC.
                self.assertEqual(
                    self.run_fatal(),
                    [[12 | FAILED << 8, fence, 0x2], [12 | PANIC << 8, 9, 0x2]],
                )
                self.assertEqual(self.host.irqs(), [IRQ_MTX | 0x2])

    def test_e_ring_wait_reports_idle_only_after_the_pending_slice(self):
        c = self.host.c
        before = len(self.host.mtx.writes)
        self.send_early()
        self.host.settle()
        writes = self.host.mtx.writes[before:]
        done = writes.index((CLEAR, EV_SLICE_DONE))
        idle = [i for i, w in enumerate(writes) if w == (c["COMMS_FW_STATUS"], 1)]
        self.assertTrue(idle)
        self.assertGreater(idle[0], done)
        self.assertEqual((self.ld("prev_pending"), self.ld("ovl_early")), (0, 1))
        self.assertEqual(self.host.replies(), [])

    def test_e_a_failed_resolve_in_ring_wait_fails_the_pending_fence(self):
        # Outside on_render, CMD_FAILED with prev_fence, then HW_PANIC.
        for name, event, status, info in (
            ("error", 0x2, 0x2, 9),
            ("picture done first", EV_PICTURE_DONE, EV_PICTURE_DONE, 11),
            ("flush done first", EV_FLUSH_DONE, EV_FLUSH_DONE, 11),
            # prev_pending (bit 23), the early job's FE end, back-end start and
            # FE done (slice_state 0x23), prev_resolve (site 3), INTERRUPT_STATUS.
            ("timeout", None, 0, (1 << 23 | 0x23 << 16 | 3 << 12 | 0x0608) << 8 | 7),
        ):
            with self.subTest(name):
                self.setUp()
                m = self.host.mtx
                m.events = [EV_FE_END, "token", "token"] + ([event] if event else [])
                self.send_early(0x77)
                self.assertEqual(self.run_fatal(), [[12 | FAILED << 8, 0x77, status],
                                                    [12 | PANIC << 8, info, status]])  # fmt: skip
                self.assertNotIn((self.host.c["COMMS_FW_STATUS"], 1), m.writes[-20:])
                if event is None:
                    self.assertEqual(self.polls, EVENT_POLLS)

    def test_an_error_in_the_next_job_while_pending_is_fatal(self):
        m = self.host.mtx
        m.event_jobs = [[EV_FE_END, "token", "token", EV_SLICE_DONE], [EV_FE_END, 0x2]]
        self.send_early(1)
        self.host.send(mpeg2(1, NO_RESPONSE), wait=False)
        self.assertEqual(self.run_fatal(), [[12 | FAILED << 8, 1, 0x2], [12 | PANIC << 8, 9, 0x2]])

    # --- A whole picture --------------------------------------------------------

    def test_68_slice_picture_in_bursts_of_8_returns_early_59_times(self):
        # The kernel's bursts (poulsback_video.c): NO_RESPONSE cleared and
        # HOST_INT set on every 8th render and on the last; the next burst
        # only after that reply. Each burst's 7 silent renders return early.
        m, c = self.host.mtx, self.host.c
        m.entdec_script = list(range(1, 68)) + [LAST_MB]
        flags = [HOST_INT if n % 8 == 0 or n == 68 else NO_RESPONSE for n in range(1, 69)]
        flags[0] |= FIRST_SLICE
        counts = []
        for burst in range(0, 68, 8):
            for f in flags[burst : burst + 8]:
                self.host.send(mpeg2(0x44, f), wait=False)
            self.host.settle()
            counts.append(self.ld("ovl_early"))
        self.assertEqual(counts, [7, 14, 21, 28, 35, 42, 49, 56, 59])
        self.assertEqual([v for r, v in m.writes if r == c["COMMS_SCRATCH"]], list(range(1, 60)))
        self.assertEqual(self.host.replies(), [[12 | COMPLETED << 8, 0x44, VLD | HOST_INT]] * 9)
        self.assertEqual(self.ld("prev_pending"), 0)
        self.assertEqual(m.rendec_written.count(0x00015013), 1)  # one picture end, the last slice
        self.assertEqual(m.event_queue, [])


class EventBoundTests(unittest.TestCase):
    """The model's scaled image is the shipped one but for EVENT_POLLS."""

    def test_the_images_differ_only_in_the_event_bound_loads(self):
        shipped, model = check_fw.build(), model_build()
        self.assertEqual(shipped.constants["EVENT_POLLS"], SHIPPED_EVENT_POLLS)
        self.assertEqual(model.constants["EVENT_POLLS"], MODEL_EVENT_POLLS)
        self.assertEqual(shipped.data, model.data)
        a, b = mtx.decode(shipped.text), mtx.decode(model.text)
        self.assertEqual([x[0] for x in a], [x[0] for x in b])
        diff = [(x, y) for x, y in zip(a, b) if x[1] != y[1]]
        # Each load is LI's MOVT (top half 0x40 against 0x4): the slice engine's
        # waits, prev_resolve, and the VDEB flush-and-reset.
        self.assertEqual(len(diff), 6)
        for x, y in diff:
            self.assertEqual((x[2].mnemonic, y[2].mnemonic), ("MOVT", "MOVT"))
            self.assertEqual(
                (x[3]["i"], y[3]["i"]), (SHIPPED_EVENT_POLLS >> 16, MODEL_EVENT_POLLS >> 16)
            )


class DecodeTests(unittest.TestCase):
    """A RENDER runs its control stream and the slice engine
    from on_render (spec A4, A6, A8), on the host model's default stream."""

    def test_mpeg2_picture_in_three_renders_completes_once(self):
        host = Host()
        m = host.mtx
        mode = 4 << 24 | 1 << 20 | 2 << 16 | 1 << 13 | 1 << 12  # MPEG-2, ASYNC_MODE 1
        last = 0x12B  # the picture's last macroblock (RENDER +26)
        m.entdec_script = [0x40, 0xC0, last]  # where each slice's front end stops
        flags = (FIRST_SLICE | NO_RESPONSE, NO_RESPONSE, HOST_INT)
        for fence, f in enumerate(flags, 1):
            words = render(fence, VLD | f, mode=mode)
            words[6] = last << 16
            host.send(words)
        self.assertEqual(host.replies(), [[12 | COMPLETED << 8, 3, VLD | HOST_INT]])
        self.assertEqual(host.irqs(), [IRQ_MTX])
        # One picture-end chunk, from the last slice only; async: no restore token.
        written = m.rendec_written
        self.assertEqual(written.count(0x00015013), 1)
        self.assertNotIn(RESTORE_POINT, written)
        self.assertEqual(written.count(CODEC_CHANGE), 1)  # the first job only
        self.assertEqual(written.count(BE_START), 3)

    def test_damaged_slice_fails_then_panics_and_parks(self):
        host = Host()
        host.mtx.events = [EV_FE_END, 0x2]  # the shift-register error a device reports
        host.send(render(7), wait=False)
        host.mtx.run(lambda m: m.image.function_at(m.pc) == "fw_halt")
        # PANIC +4 (ours): the reason, CTRL_E_DECODE, with no register.
        self.assertEqual(host.replies(), [[12 | FAILED << 8, 7, 0x2], [12 | PANIC << 8, 9, 0x2]])
        # One interrupt, the PANIC's; the error bit stays for the host's reset.
        self.assertEqual(host.irqs(), [IRQ_MTX | 0x2])


if __name__ == "__main__":
    unittest.main()
