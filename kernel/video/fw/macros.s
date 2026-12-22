; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Short names for the sequences every layer repeats.

; Wait sites (HW_PANIC +4, ctrl.s ctrl_fail): a bounded wait that expires names
; its site in bits 15:12 of the info word, beside the waited register's offset
; in bits 11:0. 0: no site (a refusal). The SPACE_WAIT,
; POLL_BIT and TOKEN_FLUSH macros share one site each; the register they wait
; on tells their uses apart.
.equ WAIT_SITE_EVENT, 1         ; slice.s .Lev_poll: the slice engine's event wait
.equ WAIT_SITE_CODEC, 2         ; slice.s .Lcodec_poll: the codec-change token
.equ WAIT_SITE_RESOLVE, 3       ; slice.s prev_resolve: a pending slice's slice done
.equ WAIT_SITE_VDEB_FLUSH, 4    ; context.s vdeb_flush_reset: slice and flush done
.equ WAIT_SITE_FE_READY, 5      ; slice.s .Lfe_end: RENDEC ready to flush
.equ WAIT_SITE_FE_FLUSH, 6      ; slice.s .Lfe_end: RENDEC flush done
.equ WAIT_SITE_TOKEN_READY, 7   ; ctrl.s TOKEN_FLUSH: RENDEC ready to flush
.equ WAIT_SITE_TOKEN_FLUSH, 8   ; ctrl.s TOKEN_FLUSH: RENDEC flush done
.equ WAIT_SITE_POLL_BIT, 9      ; ctrl.s POLL_BIT: the shift register's response
.equ WAIT_SITE_SPACE, 10        ; ctrl.s SPACE_WAIT: command window or RENDEC port room
.equ WAIT_SITE_DMA, 11          ; dma.s dma_wait: a DMA channel's completion
.equ WAIT_SITE_SHIFT, 12

; LI reg, value: load any 32-bit constant (top half, then add the low half).
.macro LI reg, value
    MOVT \reg, #HI(\value)
    ADD  \reg, \reg, #LO(\value)
.endm

; REGR dst, reg / REGW reg, src: read or write MSVDX register `reg`, a constant
; offset. These are the only register accesses with a constant address; the
; build check resolves each one against the forbidden blocks (safety rule S1).
.macro REGR dst, reg
    GETD \dst, [REGS+#((\reg) - REG_BIAS)]
.endm
.macro REGW reg, src
    SETD [REGS+#((\reg) - REG_BIAS)], \src
.endm

; GLD dst, sym / GST sym, src: data RAM word at label (or label + offset) sym.
.macro GLD dst, sym
    GETD \dst, [GLOBALS+#((\sym) - DATA_ADDR)]
.endm
.macro GST sym, src
    SETD [GLOBALS+#((\sym) - DATA_ADDR)], \src
.endm

; CALL fn / RET: one-level calls through LINK.
.macro CALL fn
    CALLR LINK, \fn
.endm
.macro RET
    MOV PC, LINK
.endm

; DCALL fn: call a leaf routine that returns through DMA_LINK: the DMA
; routines (dma.s), the soft-reset pulses and prev_resolve (slice.s). Here, not
; in dma.s, because the dispatcher calls prev_resolve too.
.reg DMA_LINK, D1.5             ; return address of the DCALL routines
.macro DCALL fn
    CALLR DMA_LINK, \fn
.endm

; HOST_IRQ: raise the MTX -> host interrupt: one store of MSVDX_IRQ_MTX alone
; into MSVDX_INTERRUPT_STATUS, which sets that bit and leaves the others
; (spec A9; never a read-modify-write). The host clears it through
; MSVDX_INTERRUPT_CLEAR. reply_send is its only user, after the write index;
; tools/check-msvdx-fw.py allows this register for that one site and value.
.equ HOST_IRQ_READY, 1
.macro HOST_IRQ
    MOV  D1Re0, #MSVDX_IRQ_MTX
    REGW MSVDX_INTERRUPT_STATUS, D1Re0
.endm

; KICK_READY: ring_wait sleeps on the host's kick (spec A9; boot.s,
; ring.s). With HOST_IRQ_READY it makes the image device-ready (the manifest's
; device_ready).
.equ KICK_READY, 1
