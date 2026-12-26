; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; DMA controller: channel start and completion (spec A5).
; Channel 0 carries the control-allocation fetch and the VLC tables' SLLDMA, channel 2
; the bitstream into the VEC shift register; channels 1 and 3 are never started.
; Both routines return through DMA_LINK, so ctrl_run (entered through LINK) can
; call them. The image runs at interrupt level for good after its one boot RTH
; (boot.s), so nothing interrupts a start: that is the spec's "interrupts
; masked" around the MSVDX_CONTROL write.

; A channel wait's bound in IRQ_STAT reads. Intel waits without a bound (only
; its MTX timer watchdog ends a stuck transfer); poulsback ends with DMA_E_TIMEOUT,
; and the channel's progress is then unknown: the fatal path (CMD_FAILED, then
; HW_PANIC naming WAIT_SITE_DMA, then park), which the host holds (HOLD).
; 0x40000 reads stay under 1 s for reads up to 4 us each, inside the host's 2 s
; job timeout (VIDEO_JOB_TIMEOUT); without other memory load the bound is about
; 50 ms (docs/hardware/video-firmware.md). The slice engine's event waits have
; their own bound (EVENT_POLLS, slice.s): a DMA transfer is short, a slice's decode is not.
.equ DMA_WAIT_POLLS, 0x40000
.equ DMA_OK, 0
.equ DMA_E_TIMEOUT, 7

; DMA_LINK and DCALL: macros.s.

; DMA_PROGRAM base: steps 3-6 of a start on the channel at base (DMAC0_BASE or
; DMAC2_BASE), byte VA in D0FrT, MMU group in D1Ar3. Uses D1Ar5.
.macro DMA_PROGRAM base
    MOV  D1Ar5, #DMAC_PER_HOLD_VALUE
    REGW \base + DMAC_PER_HOLD, D1Ar5
    REGW \base + DMAC_SETUP, D0FrT
    REGW \base + DMAC_PERIPH, D1Ar3
    LI   D1Ar5, DMAC_COUNT_LIST_IRQ
    REGW \base + DMAC_COUNT, D1Ar5
    LI   D1Ar5, DMAC_COUNT_LIST_START
    REGW \base + DMAC_COUNT, D1Ar5
.endm

.text
; dma_start: start channel D0Ar2 (0 or 2) on the descriptor list at byte VA
; D0FrT, MMU group D1Ar3; D1Re0 = 0 for a core-DMA (local RAM) transfer, 1
; otherwise. The caller has waited for the channel (dma_wait). Uses D1Ar5, D1Re0.
dma_start:
    ; 1. The channel is busy (RAM table).
    MOV  D1Ar5, #1
    CMP  D0Ar2, #0
    BNE  .Lbusy2
    GST  dma_busy0, D1Ar5
    B    .Lselect
.Lbusy2:
    GST  dma_busy2, D1Ar5
.Lselect:
    ; 2. MSVDX_CONTROL bit 12 alone, from its own read-back: set, then cleared
    ; (exact: no borrow), then (D1Re0 & 1) << 12 added (0 or the bit; no carry).
    MOV  D1Ar5, D1Re0
    AND  D1Ar5, D1Ar5, #1
    LSL  D1Ar5, D1Ar5, #12
    REGR D1Re0, MSVDX_CONTROL
    OR   D1Re0, D1Re0, #MSVDX_CONTROL_DMAC_CH0_SELECT
    SUB  D1Re0, D1Re0, #MSVDX_CONTROL_DMAC_CH0_SELECT
    ADD  D1Re0, D1Re0, D1Ar5
    REGW MSVDX_CONTROL, D1Re0
    ; 3-6. The channel block, then the list start.
    CMP  D0Ar2, #0
    BNE  .Lstart2
    DMA_PROGRAM DMAC0_BASE
    MOV  PC, DMA_LINK
.Lstart2:
    DMA_PROGRAM DMAC2_BASE
    MOV  PC, DMA_LINK

; dma_wait: wait until channel D0Ar2 (0 or 2) is idle. A busy channel is idle
; once IRQ_STAT shows TRANSFER_FIN or LIST_FIN; those two bits are then
; cleared (the value written back without them) and the channel marked idle.
; Returns D1Re0 = DMA_OK, or DMA_E_TIMEOUT after DMA_WAIT_POLLS reads (the
; ctrl_run codes CTRL_OK and CTRL_E_TIMEOUT).
; Uses D1Ar1, D1Ar5.
dma_wait:
    CMP  D0Ar2, #0
    BNE  .Lwait_busy2
    GLD  D1Re0, dma_busy0
    B    .Lwait_busy
.Lwait_busy2:
    GLD  D1Re0, dma_busy2
.Lwait_busy:
    CMP  D1Re0, #0
    BEQ  .Lwait_ok
    LI   D1Ar5, DMA_WAIT_POLLS
.Lwait_poll:
    CMP  D0Ar2, #0
    BNE  .Lwait_read2
    REGR D1Re0, DMAC0_IRQ_STAT
    B    .Lwait_read
.Lwait_read2:
    REGR D1Re0, DMAC2_IRQ_STAT
.Lwait_read:
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #DMAC_IRQ_FIN_SHIFT
    AND  D1Ar1, D1Ar1, #DMAC_IRQ_FIN_BITS
    CMP  D1Ar1, #0
    BNE  .Lwait_fin
    SUB  D1Ar5, D1Ar5, #1
    CMP  D1Ar5, #0
    BNE  .Lwait_poll
    ; The register waited on and the site, for HW_PANIC +4 (ctrl.s WAIT_FAIL).
    LI   D1Ar1, DMAC0_IRQ_STAT | (WAIT_SITE_DMA << WAIT_SITE_SHIFT)
    CMP  D0Ar2, #0
    BEQ  .Lwait_info
    LI   D1Ar1, DMAC2_IRQ_STAT | (WAIT_SITE_DMA << WAIT_SITE_SHIFT)
.Lwait_info:
    GST  ctrl_fail_info, D1Ar1
    ; The channel may still move data into MTX RAM or memory,
    ; so an expired wait is fatal even before the job's first token. The
    ; firmware parks after HW_PANIC and takes no further envelope.
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    MOV  D1Re0, #DMA_E_TIMEOUT
    MOV  PC, DMA_LINK
.Lwait_fin:
    ; The set FIN bits, back in place, come off the read value.
    LSL  D1Ar1, D1Ar1, #DMAC_IRQ_FIN_SHIFT
    SUB  D1Re0, D1Re0, D1Ar1
    MOV  D1Ar5, #0
    CMP  D0Ar2, #0
    BNE  .Lwait_ack2
    REGW DMAC0_IRQ_STAT, D1Re0
    GST  dma_busy0, D1Ar5
    B    .Lwait_ok
.Lwait_ack2:
    REGW DMAC2_IRQ_STAT, D1Re0
    GST  dma_busy2, D1Ar5
.Lwait_ok:
    MOV  D1Re0, #DMA_OK
    MOV  PC, DMA_LINK
