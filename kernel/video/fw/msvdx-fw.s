; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Poulsback MSVDX (MTX) firmware: the build entry point. One file per layer,
; included in dependency order. Contracts and flows: docs/hardware/video-firmware.md;
; syntax and the instruction subset: docs/hardware/video-firmware-isa.md.

.include "abi.s"        ; host contract: address spaces, comms words, rings, envelopes
.include "macros.s"     ; register access, constants, calls, host interrupt
.include "boot.s"       ; reset entry and the boot handshake (spec A1)
.include "dispatch.s"   ; main loop and message handlers (A2, A3, A8)
.include "dma.s"        ; DMA controller: channel start and completion (A5)
.include "ctrl.s"       ; control-stream interpreter, register-write guard S2 (A4)
.include "slice.s"      ; slice engine: per-slice events and the reply case (A6, A8)
.include "context.s"    ; context save and restore, VDEB flush-and-reset (A4)
.include "ring.s"       ; to-MTX ring: wait and take (A2)
.include "reply.s"      ; to-host ring: replies and the panic path (A2, A7, A8)
.include "data.s"       ; data RAM: firmware-owned state and buffers
