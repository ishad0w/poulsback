; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Control-stream interpreter (spec A4). A render's control stream is a list of
; commands, each a word with the opcode in bits 31:28 and its operand words
; after it (src/video/msvdx_cmd.h builds them; the host validator,
; src/video/msvdx_validate.c, owns the full grammar). The firmware checks what
; keeps it safe on its own: every command and its operands stay inside the
; stream, every opcode is one the host validator accepts, the stream ends with its
; COMPLETION, and every register write lands in a decode window (rule S2).

; --- Layout -----------------------------------------------------------------------
.equ CTRL_BUF_BYTES, MSVDX_CMD_SEG_MAX_BYTES
.equ CTRL_OP_SHIFT, 28
.equ OP_NOP, MSVDX_CMD_NOP >> CTRL_OP_SHIFT
.equ OP_REGVALPAIR, MSVDX_CMD_REGVALPAIR_WRITE >> CTRL_OP_SHIFT
.equ OP_RENDEC, MSVDX_CMD_RENDEC_WRITE >> CTRL_OP_SHIFT
.equ OP_COMPLETION, MSVDX_CMD_COMPLETION >> CTRL_OP_SHIFT
.equ OP_HEADER, MSVDX_CMD_HEADER >> CTRL_OP_SHIFT
.equ OP_SKIP, MSVDX_CMD_CONDITIONAL_SKIP >> CTRL_OP_SHIFT
.equ OP_HEADER_VC1, MSVDX_CMD_HEADER_VC1 >> CTRL_OP_SHIFT
.equ OP_LLDMA, MSVDX_CMD_LLDMA >> CTRL_OP_SHIFT
.equ OP_SR_SETUP, MSVDX_CMD_SR_SETUP >> CTRL_OP_SHIFT
.equ OP_SLLDMA, MSVDX_CMD_SLLDMA >> CTRL_OP_SHIFT
; Operand words after the command word.
.equ HEADER_WORDS, 3            ; parameter, save and restore descriptor addresses
.equ HEADER_VC1_WORDS, 5        ; range-map luma and chroma bases, then the HEADER words
; SR_SETUP: MSVDX_SR_SETUP_OPERANDS and MSVDX_SR_SETUP_FLAGS (msvdx_proto.h), the validator's grammar.
.assert MSVDX_SR_SETUP_FLAGS == 0x5, ".Lsr_setup allows bits 0 and 2 only"
; ctrl_prev_context holds the tag plus this bit, so 0 means "no previous job".
.equ CTRL_CONTEXT_VALID, 0x100

; JOB_TAG reg: this job's context tag as every compare takes it (RENDER +12,
; low 8 bits, plus CTRL_CONTEXT_VALID; spec A4: never HEADER's context id).
.macro JOB_TAG reg
    GLD  \reg, msg_buf + RENDER_CONTEXT
    AND  \reg, \reg, #RENDER_CONTEXT_MASK
    OR   \reg, \reg, #CTRL_CONTEXT_VALID
.endm
; JOB_CODEC_IS reg, codec: compare the job's CODEC_MODE with codec (flags set).
.macro JOB_CODEC_IS reg, codec
    GLD  \reg, msg_buf + RENDER_MODE
    LSR  \reg, \reg, #MODE_CODEC_SHIFT
    AND  \reg, \reg, #MODE_CODEC_BITS
    CMP  \reg, #\codec
.endm
; SYNC_LATER reg, skip: branch to skip unless the job is sync (ASYNC_MODE 0)
; and not its picture's first slice (spec A4).
.macro SYNC_LATER reg, skip
    GLD  \reg, msg_buf + RENDER_FLAGS
    TST  \reg, #MSVDX_RENDER_FLAG_FIRST_SLICE
    BNE  \skip
    GLD  \reg, msg_buf + RENDER_MODE
    LSR  \reg, \reg, #MODE_ASYNC_SHIFT
    AND  \reg, \reg, #3
    CMP  \reg, #0
    BNE  \skip
.endm
; OVL_SCOPE reg, skip: branch to skip unless the job is MPEG-2 with ASYNC_MODE
; not 0, the slice overlap's scope (spec A6; VLD is the
; caller's check).
.macro OVL_SCOPE reg, skip
    JOB_CODEC_IS \reg, CODEC_MPEG2
    BNE  \skip
    GLD  \reg, msg_buf + RENDER_MODE
    LSR  \reg, \reg, #MODE_ASYNC_SHIFT
    AND  \reg, \reg, #3
    CMP  \reg, #0
    BEQ  \skip
.endm

; Rule S2: the decode windows a host register write may reach. Everything below,
; between and above them (the MTX, DMAC, SYS and MMU blocks) is refused.
.equ S2_VDMC_LO, 0x0400         ; VDMC/VDEB 0x0400..0x04ff
.equ S2_VDMC_END, 0x0500
.equ S2_VEC_LO, 0x0700          ; VEC IQ RAM 0x0700..0x07ff, VEC 0x0800..0x0fff,
.equ S2_VEC_END, 0x2000         ; command windows 0x1000..0x1fff

; The core-DMA address of ctrl_buf: its byte offset in the MTX's one local RAM,
; which the code window and the data window reach at the same offset (spec A5
; "CDMAA encoding", observed). The transfer must land in our data, past the text:
; the build check keeps the text below the data image's offset.
.equ CTRL_BUF_CDMAA, ctrl_buf - MSVDX_FW_DATA_BASE
.assert (CTRL_BUF_CDMAA & 3) == 0, "CDMAA is word-aligned"
.assert CTRL_BUF_CDMAA >= DATA_ADDR - MSVDX_FW_DATA_BASE, "core-DMA target inside our data"
.assert ctrl_buf + CTRL_BUF_BYTES <= DATA_LIMIT, "core-DMA target inside our data"
.equ MSVDX_RENDER_FLAG_VLD_SHIFT, 11
.assert (1 << MSVDX_RENDER_FLAG_VLD_SHIFT) == MSVDX_RENDER_FLAG_VLD, "VLD flag bit"

; ctrl_run results (D1Re0).
.equ CTRL_OK, 0
.equ CTRL_E_SIZE, 1             ; stream size not whole words, empty or over the buffer
.equ CTRL_E_BOUNDS, 2           ; a command's operands run past the stream end
.equ CTRL_E_OPCODE, 3           ; an opcode the host validator refuses
.equ CTRL_E_FIELD, 4            ; a reserved field set, or an unknown skip condition
.equ CTRL_E_RANGE, 5            ; rule S2: a register write outside the decode windows
.equ CTRL_E_END, 6              ; no COMPLETION, or words after it
.equ CTRL_E_TIMEOUT, 7          ; a bounded hardware wait (command window, RENDEC, DMA) expired
.equ CTRL_E_NO_SR, 8            ; a VLD job reached COMPLETION without SR_SETUP (spec A6)
.equ CTRL_E_DECODE, 9           ; an error bit in INTERRUPT_STATUS during the slice (A8)
.equ CTRL_E_TOKEN, 10           ; a RENDEC token that is not this job's (A6)
.equ CTRL_E_ORDER, 11           ; a VDEB event before the steps it needs (intel traps)
.equ CTRL_E_NO_HEADER, 12       ; a save or restore in a job without a HEADER (A4)
.equ CTRL_E_RESTORE, 13         ; a restore block that is not this context's, or damaged (A4)
.assert DMA_E_TIMEOUT == CTRL_E_TIMEOUT && DMA_OK == CTRL_OK, "dma.s result codes"

; The command-window wait's bound in empty reads (CMDW); an estimate.
.equ CMD_SPACE_POLLS, 0xffff


; --- Hardware steps of the commands --------------------------------------------------
; Each gets the command word in D0Ar2 and its operands at D0Ar6, and keeps
; D0Ar6, D0Ar4.
.macro HW_RENDEC                ; the words at D0Ar6 up to D0Re0 into the RENDEC
    ; Each word in order, once RENDEC_SPACE shows room for it (spec A6).
    ; Advances D0Ar6 to D0Re0 (the handler's next word); uses D0Ar2, D1Ar1.
.Lrendec_word\@:
    CMP  D0Ar6, D0Re0
    BHS  .Lrendec_done\@
    SPACE_WAIT D0Ar2, MSVDX_RENDEC_SPACE, MSVDX_RENDEC_SPACE_WRITE
    GETD D1Ar1, [D0Ar6]
    REGW MSVDX_RENDEC_WRITE_DATA, D1Ar1
    ADD  D0Ar6, D0Ar6, #4
    B    .Lrendec_word\@
.Lrendec_done\@:
.endm
.macro HW_SR_SETUP              ; VEC shift register: flags in D0Ar2, bit offset, bytes, list word
    ; Spec A6, SR_SETUP steps 1-9; the image stays at interrupt
    ; level, so steps 2-9 run with interrupts masked.
    ; Poulsback: the bit offset stays inside the slice's bytes (offset / 8 < bytes),
    ; which also bounds COMPLETION's bit skip; checked before any write.
    GETD D1Ar1, [D0Ar6]
    GETD D1Ar5, [D0Ar6+#4]
    LSL  D1Ar5, D1Ar5, #32 - SR_BYTE_COUNT_BITS
    LSR  D1Ar5, D1Ar5, #32 - SR_BYTE_COUNT_BITS
    MOV  D1Ar3, D1Ar1
    LSR  D1Ar3, D1Ar3, #3
    MOV  D1Re0, #CTRL_E_FIELD
    CMP  D1Ar3, D1Ar5
    BHS  ctrl_fail
    GST  ctrl_sr_offset, D1Ar1  ; the bit offset, for COMPLETION's bit skip
    MOV  D1Ar1, #1
    GST  ctrl_sr_seen, D1Ar1
    ; v = SR_MASTER_SELECT 1 | SR_READ_MODE | RBDU << 3
    FIELD D0FrT, D0Ar2, 0, 0
    LSL  D0FrT, D0FrT, #SR_CONTROL_RBDU_SHIFT
    ADD  D0FrT, D0FrT, #(1 << SR_MASTER_SELECT_SHIFT) | SR_CONTROL_READ_MODE
    GST  ctrl_sr_control, D0FrT
    ; 1. channel 2 is idle
    MOV  D0Ar2, #2
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    ; 2. pulse bit 0: v | 1, then v
    GLD  D0FrT, ctrl_sr_control
    OR   D0FrT, D0FrT, #SR_CONTROL_PULSE
    REGW VEC_SHIFTREG_CONTROL, D0FrT
    SUB  D0FrT, D0FrT, #SR_CONTROL_PULSE
    REGW VEC_SHIFTREG_CONTROL, D0FrT
    ; 3. the byte count (low 24 bits)
    GETD D1Ar1, [D0Ar6+#4]
    LSL  D1Ar1, D1Ar1, #32 - SR_BYTE_COUNT_BITS
    LSR  D1Ar1, D1Ar1, #32 - SR_BYTE_COUNT_BITS
    REGW VEC_SHIFTREG_BYTE_COUNT, D1Ar1
    ; 4. channel 2 on the bitstream list (LLDMA form: VA >> 4), MMU group 0,
    ; DMAC_CH0_SELECT set (spec A5)
    GETD D0FrT, [D0Ar6+#8]
    LSL  D0FrT, D0FrT, #4
    MOV  D1Ar3, #0
    MOV  D1Re0, #1
    DCALL dma_start
    ; 5. the co-processor response is valid
    POLL_BIT D1Ar5, VEC_SHIFTREG_COPRO_RESP_MSWRD, SR_RESP_VALID_SHIFT
    ; 6. SR_MASTER_SELECT 3
    GLD  D0FrT, ctrl_sr_control
    OR   D0FrT, D0FrT, #SR_MASTER_SELECT_MASK
    REGW VEC_SHIFTREG_CONTROL, D0FrT
    ; 7. one co-processor 0 write of (0, 8) and its read-back (video-firmware-isa.md
    ; 8; the meaning is inferred: a shift-register command over the MTX
    ; port). The read lands in D0Ar6/D1Ar3: the stream pointer is kept aside.
    GST  ctrl_sr_saved, D0Ar6
    MOV  D0FrT, #0
    MOV  D1Ar5, #8
    CPWL D0FrT, D1Ar5
    CPRL D0Ar6, D1Ar3
    GLD  D0Ar6, ctrl_sr_saved
    ; 8. SR_MASTER_SELECT 1 (v itself)
    GLD  D0FrT, ctrl_sr_control
    REGW VEC_SHIFTREG_CONTROL, D0FrT
    ; 9. clear VEC_ERROR_DETECTED_SR
    MOV  D1Ar1, #MSVDX_IRQ_VEC_ERROR_DETECTED_SR
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
.endm
.macro HW_LLDMA sync            ; the stream descriptor list on channel 0 (A5)
    ; Bits 27:0 are the list's byte VA >> 4: the shift drops the opcode. Wait
    ; for the channel, then start it with DMAC_CH0_SELECT set and the job's MMU
    ; group. SLLDMA (sync = 1) leaves a wait for COMPLETION (spec A6).
    MOV  D0FrT, D0Ar2
    LSL  D0FrT, D0FrT, #4
    MOV  D0Ar2, #0
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    GLD  D1Ar3, ctrl_mmu_group
    MOV  D1Re0, #1
    DCALL dma_start
.if \sync
    MOV  D1Ar5, #1
    GST  ctrl_sync_pending, D1Ar5
.endif
.endm
; FE_ENABLE: VEC_CONTROL from its value now: bit 16 (BITPLANE_FETCH_ENABLE)
; from the VC1_BITPLANE flag, bit 0 (ENTDEC_ENABLE_FE) set, the rest as read.
; HW_COMPLETION step 6, or the restore point's end (slice.s). Uses D1Ar1,
; D1Ar3, D1Ar5.
.macro FE_ENABLE
    REGR D1Ar1, VEC_CONTROL
    MOV  D1Ar5, D1Ar1
    LSR  D1Ar5, D1Ar5, #VEC_CONTROL_BITPLANE_FETCH_SHIFT
    AND  D1Ar5, D1Ar5, #1
    LSL  D1Ar5, D1Ar5, #VEC_CONTROL_BITPLANE_FETCH_SHIFT
    SUB  D1Ar1, D1Ar1, D1Ar5
    GLD  D1Ar3, msg_buf + RENDER_FLAGS
    LSR  D1Ar3, D1Ar3, #MSVDX_RENDER_FLAG_VC1_BITPLANE_SHIFT
    AND  D1Ar3, D1Ar3, #1
    LSL  D1Ar3, D1Ar3, #VEC_CONTROL_BITPLANE_FETCH_SHIFT
    ADD  D1Ar1, D1Ar1, D1Ar3
    OR   D1Ar1, D1Ar1, #VEC_CONTROL_ENTDEC_ENABLE_FE
    REGW VEC_CONTROL, D1Ar1
.endm
.macro HW_COMPLETION            ; start the front end on the slice (spec A6)
    ; 1. A pending SLLDMA finishes first.
    GLD  D1Ar5, ctrl_sync_pending
    CMP  D1Ar5, #0
    BEQ  .Lno_sync\@
    MOV  D0Ar2, #0
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    MOV  D1Ar5, #0
    GST  ctrl_sync_pending, D1Ar5
.Lno_sync\@:
    ; The rest is for a VLD job only, which must have had its SR_SETUP.
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    LSR  D1Ar1, D1Ar1, #MSVDX_RENDER_FLAG_VLD_SHIFT
    AND  D1Ar1, D1Ar1, #1
    CMP  D1Ar1, #0
    BEQ  .Lvld_done\@
    GLD  D1Ar1, ctrl_sr_seen
    MOV  D1Re0, #CTRL_E_NO_SR
    CMP  D1Ar1, #0
    BEQ  ctrl_fail
    ; 2. The restore-point token, for a sync job that is not its picture's
    ; first slice (spec A4). Such a job's front end
    ; starts at the token's end, not in step 6.
    SYNC_LATER D1Ar1, .Lno_restore_point\@
    RENDEC_TOKEN TOKEN_RESTORE_POINT
.Lno_restore_point\@:
    ; 3. Skip the slice's leading bits: (offset >> 4) 16-bit peeks, then one
    ; command for the remaining (offset & 0xf) bits.
    GLD  D0FrT, ctrl_sr_offset
    LSR  D0FrT, D0FrT, #4
.Lpeek\@:
    CMP  D0FrT, #0
    BEQ  .Lpeek_done\@
    MOV  D1Ar1, #SR_CMD_PEEK16
    SR_COMMAND D1Ar1
    SUB  D0FrT, D0FrT, #1
    B    .Lpeek\@
.Lpeek_done\@:
    GLD  D0FrT, ctrl_sr_offset
    AND  D0FrT, D0FrT, #0xf
    LSL  D0FrT, D0FrT, #3
    OR   D0FrT, D0FrT, #1
    SR_COMMAND D0FrT
    ; 4. SR_MASTER_SELECT 2 (the set-up value holds 1 there).
    GLD  D0FrT, ctrl_sr_control
    ADD  D0FrT, D0FrT, #1 << SR_MASTER_SELECT_SHIFT
    REGW VEC_SHIFTREG_CONTROL, D0FrT
    ; The codec-change token's handler completes before the front end is
    ; enabled (spec A6): taken when back, else
    ; waited for here (bounded; a timeout is fatal).
    CALLR D1.6, codec_token_wait
    ; 6. The front end on, unless step 2 pushed the restore-point token: then
    ; any restore completes first, as in Intel's firmware (the back end
    ; reaches the token without front-end data; slice.s .Lrestore_done).
    SYNC_LATER D1Ar1, .Lfe_now\@
    B    .Lvld_done\@
.Lfe_now\@:
    FE_ENABLE
.Lvld_done\@:
.endm

; SPACE_WAIT count, reg, mask: wait until space register reg reads non-zero
; (under mask, when mask is not 0). After CMD_SPACE_POLLS empty reads the job
; fails with CTRL_E_TIMEOUT. Uses the count register and D1Re0.
; WAIT_FAIL reg, site: a bounded wait on register reg expired: site << 12 | reg
; goes to ctrl_fail_info (ctrl_fail adds the slice state and the reason) and
; D1Re0 = CTRL_E_TIMEOUT. Every waited register is below 0x1000.
.macro WAIT_FAIL reg, site
.assert (\reg) < (1 << WAIT_SITE_SHIFT), "WAIT_FAIL register fits bits 11:0"
    LI   D1Re0, (\reg) | ((\site) << WAIT_SITE_SHIFT)
    GST  ctrl_fail_info, D1Re0
    MOV  D1Re0, #CTRL_E_TIMEOUT
.endm

.macro SPACE_WAIT count, reg, mask
    MOV  \count, #CMD_SPACE_POLLS
.Lroom_poll\@:
    REGR D1Re0, \reg
.if \mask
    AND  D1Re0, D1Re0, #\mask
.endif
    CMP  D1Re0, #0
    BNE  .Lroom_ok\@
    SUB  \count, \count, #1
    CMP  \count, #0
    BNE  .Lroom_poll\@
    WAIT_FAIL \reg, WAIT_SITE_SPACE
    B    ctrl_fail
.Lroom_ok\@:
.endm
; POLL_BIT count, reg, bit: wait until bit of register reg is set, at most
; DMA_WAIT_POLLS reads (spec A6: bounded like the DMA wait);
; then the job fails with CTRL_E_TIMEOUT. Uses the count register and D1Re0.
.macro POLL_BIT count, reg, bit
    LI   \count, DMA_WAIT_POLLS
.Lbit_poll\@:
    REGR D1Re0, \reg
    LSR  D1Re0, D1Re0, #\bit
    AND  D1Re0, D1Re0, #1
    CMP  D1Re0, #0
    BNE  .Lbit_ok\@
    SUB  \count, \count, #1
    CMP  \count, #0
    BNE  .Lbit_poll\@
    WAIT_FAIL \reg, WAIT_SITE_POLL_BIT
    B    ctrl_fail
.Lbit_ok\@:
.endm
; RENDEC_DISABLE dst: RENDEC_CONTROL1 as read, with RENDEC_DEC_DISABLE (bit 27)
; clear. Uses D1Ar5.
.macro RENDEC_DISABLE dst
    REGR \dst, MSVDX_RENDEC_CONTROL1
    MOV  D1Ar5, \dst
    LSR  D1Ar5, D1Ar5, #RENDEC_DEC_DISABLE_SHIFT
    AND  D1Ar5, D1Ar5, #1
    LSL  D1Ar5, D1Ar5, #RENDEC_DEC_DISABLE_SHIFT
    SUB  \dst, \dst, D1Ar5
.endm
; RENDEC_PUT src: one word into the RENDEC write port once it has room.
; Uses D1Ar5 and D1Re0.
.macro RENDEC_PUT src
    SPACE_WAIT D1Ar5, MSVDX_RENDEC_SPACE, MSVDX_RENDEC_SPACE_WRITE
    REGW MSVDX_RENDEC_WRITE_DATA, \src
.endm
; TOKEN_FLUSH: the RENDEC flush that ends every token push, as Intel's (spec
; A6), with the FE-end procedure: wait for status bit 10
; clear, RENDEC_CONTROL0 <- 2, wait for bits 11:10 clear. Status bit 9 or an
; INTERRUPT_STATUS error bit ends it early (the job's event wait sees the
; error); MTXBLOCK (bit 6) is not an error bit, so a token already back does
; not stop it. Each wait is bounded; a timeout fails the job (CTRL_E_TIMEOUT,
; fatal from the first token on). Uses D1Ar1, D1Ar5, D1Re0.
.macro TOKEN_FLUSH
    LI   D1Ar5, DMA_WAIT_POLLS
.Ltf_ready\@:
    REGR D1Re0, MSVDX_RENDEC_STATUS
    LSR  D1Re0, D1Re0, #RENDEC_STATUS_BUSY_SHIFT
    AND  D1Re0, D1Re0, #1
    CMP  D1Re0, #0
    BEQ  .Ltf_go\@
    SUB  D1Ar5, D1Ar5, #1
    CMP  D1Ar5, #0
    BNE  .Ltf_ready\@
    WAIT_FAIL MSVDX_RENDEC_STATUS, WAIT_SITE_TOKEN_READY
    B    ctrl_fail
.Ltf_go\@:
    MOV  D1Re0, #RENDEC_FLUSH
    REGW MSVDX_RENDEC_CONTROL0, D1Re0
    LI   D1Ar5, DMA_WAIT_POLLS
.Ltf_wait\@:
    REGR D1Re0, MSVDX_RENDEC_STATUS
    MOV  D1Ar1, D1Re0
    AND  D1Ar1, D1Ar1, #RENDEC_STATUS_FLUSHING
    CMP  D1Ar1, #0
    BEQ  .Ltf_done\@
    TST  D1Re0, #RENDEC_STATUS_ERROR
    BNE  .Ltf_done\@
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    MOV  D1Ar1, D1Re0
    AND  D1Ar1, D1Ar1, #EV_ERROR_LO
    CMP  D1Ar1, #0
    BNE  .Ltf_done\@
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #16
    AND  D1Ar1, D1Ar1, #EV_ERROR_HI
    CMP  D1Ar1, #0
    BNE  .Ltf_done\@
    SUB  D1Ar5, D1Ar5, #1
    CMP  D1Ar5, #0
    BNE  .Ltf_wait\@
    WAIT_FAIL MSVDX_RENDEC_STATUS, WAIT_SITE_TOKEN_FLUSH
    B    ctrl_fail
.Ltf_done\@:
.endm
; RENDEC_TOKEN type: a five-word token through the RENDEC (spec A6);
; the record reference is the render's fence. Then TOKEN_FLUSH, so the
; token comes back without waiting for later words. Intel waits for its front
; end to be idle first; poulsback pushes tokens only between jobs or before
; COMPLETION's front-end enable, so it is. Uses D1Ar1, D1Ar5, D1Re0.
.macro RENDEC_TOKEN type
    LI   D1Ar1, RENDEC_TOKEN_HEAD
    RENDEC_PUT D1Ar1
    LI   D1Ar1, \type
    RENDEC_PUT D1Ar1
    LI   D1Ar1, RENDEC_TOKEN_MID
    RENDEC_PUT D1Ar1
    GLD  D1Ar1, msg_buf + RENDER_FENCE
    RENDEC_PUT D1Ar1
    MOV  D1Ar1, #RENDEC_TOKEN_TAIL
    RENDEC_PUT D1Ar1
    TOKEN_FLUSH
.endm
; SR_COMMAND src: one shift-register co-processor command, then its response
; (bounded) and both response words read and discarded (spec A6). Uses D1Ar5, D1Re0.
.macro SR_COMMAND src
    REGW VEC_SHIFTREG_COPRO_CMD_MSWRD, \src
    POLL_BIT D1Ar5, VEC_SHIFTREG_COPRO_RESP_MSWRD, SR_RESP_VALID_SHIFT
    REGR D1Re0, VEC_SHIFTREG_COPRO_RESP_MSWRD
    REGR D1Re0, VEC_SHIFTREG_COPRO_RESP_LSWRD
.endm
; CMD_ROOM count: the command window has room (MSVDX_COMMAND_SPACE non-zero).
.macro CMD_ROOM count
    SPACE_WAIT \count, MSVDX_COMMAND_SPACE, 0
.endm
; CMDW reg, src: store src into command register reg once the window has room;
; on a timeout nothing is written. Uses D1Ar5 and D1Re0; src is neither.
.macro CMDW reg, src
    CMD_ROOM D1Ar5
    REGW \reg, \src
.endm

; FIELD dst, src, hi, lo: dst = bits hi..lo of src.
.macro FIELD dst, src, hi, lo
    MOV  \dst, \src
    LSL  \dst, \dst, #31 - (\hi)
    LSR  \dst, \dst, #31 - (\hi) + (\lo)
.endm
; NEED_WORDS n: D0Re0 = D0Ar6 + 4n, the end of n operand words; fail with
; CTRL_E_BOUNDS when that passes the stream end.
.macro NEED_WORDS words
    MOV  D0Re0, D0Ar6
    ADD  D0Re0, D0Re0, #4 * (\words)
    MOV  D1Re0, #CTRL_E_BOUNDS
    CMP  D0Re0, D0Ar4
    BHI  ctrl_fail
.endm

.text
; ctrl_run: run the control stream in ctrl_buf for the RENDER in msg_buf.
; Returns D1Re0 = CTRL_OK or a CTRL_E_* reason; on a refusal the commands
; before the refused one have run, the refused one has done nothing.
; Registers: D0Ar6 next word, D0Ar4 stream end, D0Ar2 command word.
ctrl_run:
    MOV  D1Ar1, #0
    GST  ctrl_fatal, D1Ar1      ; until this job's first token is pushed
    GST  ctrl_fail_info, D1Ar1
    GST  codec_token, D1Ar1
    ; This job's events only. The back end is idle after the resolve below,
    ; except for a same-picture MPEG-2 continuation, whose pending slice lives
    ; in prev_* and is resolved at its back-end start or FE end (spec A6
    ; "Slice overlap" (b), (c)).
    GST  slice_state, D1Ar1
    ; Overlap resolve point (a) (spec A6): only an
    ; MPEG-2 VLD async render of the pending slice's picture (its tag and
    ; fence) goes on with a slice pending; any other job resolves it first, so
    ; a codec change, the VC-1 reset, a restore or a new context meets an idle
    ; back end. A failed resolve is fatal.
    GLD  D1Ar1, prev_pending
    CMP  D1Ar1, #0
    BEQ  .Lbe_idle
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    TST  D1Ar1, #MSVDX_RENDER_FLAG_VLD
    BEQ  .Lresolve
    OVL_SCOPE D1Ar1, .Lresolve
    JOB_TAG D1Ar1
    GLD  D1Ar3, prev_tag
    CMP  D1Ar1, D1Ar3
    BNE  .Lresolve
    GLD  D1Ar1, msg_buf + RENDER_FENCE
    GLD  D1Ar3, prev_fence
    CMP  D1Ar1, D1Ar3
    BEQ  .Lbe_idle
.Lresolve:
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BEQ  .Lbe_idle
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    B    ctrl_fail
.Lbe_idle:
    GLD  D0Re0, msg_buf
    LSR  D0Re0, D0Re0, #ENV_HEADER_SHIFT
    FIELD D0Re0, D0Re0, RENDER_CTRL_BYTES_BITS - 1, 0
    MOV  D1Re0, #CTRL_E_SIZE
    TST  D0Re0, #3
    BNE  ctrl_fail
    CMP  D0Re0, #0
    BEQ  ctrl_fail
    CMP  D0Re0, #CTRL_BUF_BYTES
    BHI  ctrl_fail
    ; Fetch the control allocation into ctrl_buf (spec A5): the MTX core DMA
    ; takes D0Re0 bytes into local RAM, then channel 0 runs the render's
    ; descriptor list (MMU group 0 for a VLD job, else 1) and is waited for.
    MOV  D0Ar2, #0
    DCALL dma_wait              ; idle first (a previous job's stream LLDMA)
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    LI   D1Ar1, CTRL_BUF_CDMAA
    REGW MTX_CDMAA, D1Ar1
    MOV  D0Ar2, D0Re0
    LSR  D0Ar2, D0Ar2, #2
    LI   D0FrT, CDMAC_ENABLE
    ADD  D0Ar2, D0Ar2, D0FrT
    REGW MTX_CDMAC, D0Ar2
    GLD  D1Ar3, msg_buf + RENDER_FLAGS
    MOV  D1Ar5, D1Ar3
    LSR  D1Ar5, D1Ar5, #MSVDX_RENDER_FLAG_VLD_SHIFT
    AND  D1Ar5, D1Ar5, #1
    MOV  D1Ar3, #1
    SUB  D1Ar3, D1Ar3, D1Ar5    ; MMU group: 0 with VLD, 1 without
    GST  ctrl_mmu_group, D1Ar3  ; the stream LLDMA uses it too
    MOV  D1Ar5, #0
    GST  ctrl_sync_pending, D1Ar5
    GLD  D0FrT, msg_buf + RENDER_LLDMA
    MOV  D0Ar2, #0
    MOV  D1Re0, #0              ; core DMA
    DCALL dma_start
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    LI   D0Ar6, ctrl_buf
    ADD  D0Ar4, D0Ar6, D0Re0
    ; Interpreter start (spec A6): no SR_SETUP seen yet; a codec-change
    ; token when the codec differs from the previous job's (OPERATING_MODE
    ; CODEC_MODE: inferred as "the codec"), then always a back-end-start token.
    MOV  D1Ar1, #0
    GST  ctrl_sr_seen, D1Ar1
    GST  job_header, D1Ar1      ; no HEADER words yet: none from an earlier job count
    GST  job_restore, D1Ar1
    GST  job_range_y, D1Ar1     ; nor an earlier VC-1 job's range map (a restore's flush writes them)
    GST  job_range_uv, D1Ar1
    ; Restore needed at intake (spec A4): a sync VLD job, not its picture's
    ; first slice, in a new context.
    GLD  D1Ar3, msg_buf + RENDER_FLAGS
    TST  D1Ar3, #MSVDX_RENDER_FLAG_VLD
    BEQ  .Lno_restore
    SYNC_LATER D1Ar3, .Lno_restore
    JOB_TAG D1Ar3
    GLD  D1Ar5, ctrl_prev_context
    CMP  D1Ar3, D1Ar5
    BEQ  .Lno_restore
    MOV  D1Ar1, #1
    GST  job_restore, D1Ar1
.Lno_restore:
    ; MPEG-4: a restore in every new context, sync or not (its front-end
    ; state, loaded at HEADER; spec A4).
    JOB_CODEC_IS D1Ar3, CODEC_MPEG4
    BNE  .Lno_fe_restore
    JOB_TAG D1Ar3
    GLD  D1Ar5, ctrl_prev_context
    CMP  D1Ar3, D1Ar5
    BEQ  .Lno_fe_restore
    MOV  D1Ar1, #1
    GST  job_restore, D1Ar1
.Lno_fe_restore:
    ; VC-1 in a new context (spec A6, register map): front-end soft
    ; reset, then the RENDEC encoder re-initialised with its write addresses
    ; kept, under RENDEC_DEC_DISABLE (RENDEC_CONTROL1 bit 27).
    GLD  D1Ar3, msg_buf + RENDER_MODE
    LSR  D1Ar3, D1Ar3, #MODE_CODEC_SHIFT
    AND  D1Ar3, D1Ar3, #MODE_CODEC_BITS
    CMP  D1Ar3, #CODEC_VC1
    BNE  .Lno_vc1_reset
    GLD  D1Ar1, msg_buf + RENDER_CONTEXT
    AND  D1Ar1, D1Ar1, #RENDER_CONTEXT_MASK
    OR   D1Ar1, D1Ar1, #CTRL_CONTEXT_VALID
    GLD  D1Ar3, ctrl_prev_context
    CMP  D1Ar1, D1Ar3
    BEQ  .Lno_vc1_reset
    DCALL fe_reset
    RENDEC_DISABLE D1Ar1
    MOVT D1Ar5, #(1 << RENDEC_DEC_DISABLE_SHIFT) >> 16
    ADD  D1Ar1, D1Ar1, D1Ar5
    REGW MSVDX_RENDEC_CONTROL1, D1Ar1
    REGR D1Ar3, VEC_RENDEC_WRITE_ADDR0
    REGR D1Ar5, VEC_RENDEC_WRITE_ADDR1
    MOV  D1Ar1, #RENDEC_ENC_INITIALISE
    REGW MSVDX_RENDEC_CONTROL0, D1Ar1
    REGW VEC_RENDEC_WRITE_ADDR0, D1Ar3
    REGW VEC_RENDEC_WRITE_ADDR1, D1Ar5
    RENDEC_DISABLE D1Ar1
    REGW MSVDX_RENDEC_CONTROL1, D1Ar1
.Lno_vc1_reset:
    ; From the first token on, every failure of this job is fatal:
    ; a token left in the RENDEC loop or a half-run back end must not meet
    ; the next job; the host resets the unit after HW_PANIC (S4).
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    GLD  D1Ar3, msg_buf + RENDER_MODE
    LSR  D1Ar3, D1Ar3, #MODE_CODEC_SHIFT
    AND  D1Ar3, D1Ar3, #MODE_CODEC_BITS
    OR   D1Ar3, D1Ar3, #CTRL_CONTEXT_VALID
    GLD  D1Ar5, ctrl_prev_codec
    CMP  D1Ar3, D1Ar5
    BEQ  .Lsame_codec
    GST  ctrl_prev_codec, D1Ar3
    RENDEC_TOKEN TOKEN_CODEC_CHANGE
    MOV  D1Ar1, #CODEC_TOKEN_PUSHED
    GST  codec_token, D1Ar1
.Lsame_codec:
    RENDEC_TOKEN TOKEN_BE_START
    ; MPEG-4: three fixed VEC RAM base writes (spec A6):
    ; the FE parser's area above the log ring 0x440..0x6bf (seen on device: a
    ; parser base of 0 broke co-located skips in B-VOPs and 720p P-VOPs).
    GLD  D1Ar3, ctrl_prev_codec
    CMP  D1Ar3, #CTRL_CONTEXT_VALID | CODEC_MPEG4
    BNE  .Lnot_mpeg4
    MOV  D1Ar1, #0
    REGW VEC_MPEG4_FE_DATAPARTITION_VLR_BASE_ADDR, D1Ar1
    MOV  D1Ar1, #0x6c0
    REGW VEC_MPEG4_FE_PARSER_VLR_BASE_ADDR, D1Ar1
    MOV  D1Ar1, #0x440
    REGW VEC_MPEG4_BE_DATAPARTITION0_BASE_ADDR, D1Ar1
.Lnot_mpeg4:
    ; No job setup in the command window: on a normal VLD render the operating
    ; mode, END_SLICE_PICTURE and MACROBLOCK_NUMBER come from the host's RENDEC
    ; data; poulsback writes them only in the restore replays (spec A4).
    ; RENDER +20 and +24/+26 feed the firmware's own logic only.

; ctrl_next: decode the command at D0Ar6.
ctrl_next:
    MOV  D1Re0, #CTRL_E_END
    CMP  D0Ar6, D0Ar4
    BHS  ctrl_fail              ; the stream ended without its COMPLETION
    GETD D0Ar2, [D0Ar6]
    ADD  D0Ar6, D0Ar6, #4
    MOV  D0Re0, D0Ar2
    LSR  D0Re0, D0Re0, #CTRL_OP_SHIFT
    CMP  D0Re0, #OP_NOP
    BEQ  ctrl_next              ; NOP: one word, its low 28 bits ignored
    CMP  D0Re0, #OP_REGVALPAIR
    BEQ  ctrl_regvalpair
    CMP  D0Re0, #OP_RENDEC
    BEQ  .Lrendec
    CMP  D0Re0, #OP_SKIP
    BEQ  .Lskip
    CMP  D0Re0, #OP_HEADER
    BEQ  .Lheader
    CMP  D0Re0, #OP_HEADER_VC1
    BEQ  .Lheader_vc1
    CMP  D0Re0, #OP_SR_SETUP
    BEQ  .Lsr_setup
    CMP  D0Re0, #OP_LLDMA
    BEQ  .Llldma
    CMP  D0Re0, #OP_SLLDMA
    BEQ  .Lslldma
    CMP  D0Re0, #OP_COMPLETION
    BEQ  .Lcompletion
    MOV  D1Re0, #CTRL_E_OPCODE  ; NEXT_SEG and the unassigned opcodes
    B    ctrl_fail

; HEADER: the slice parameters, then the context's save and restore descriptor
; addresses, kept with the job; no command register is written (spec A4:
; the back end gets SLICE_PARAMS from the host's RENDEC data;
; the words serve the save, the restore replays and the VDEB flush-and-reset).
; The command word's low 28 bits (the context id) are not used.
.Lheader:
    NEED_WORDS HEADER_WORDS
.Lheader_words:
    GETD D1Ar1, [D0Ar6]
    GST  job_param, D1Ar1
    GETD D1Ar1, [D0Ar6+#4]
    GST  job_save_va, D1Ar1
    GETD D1Ar1, [D0Ar6+#8]
    GST  job_restore_va, D1Ar1
    MOV  D1Ar1, #1
    GST  job_header, D1Ar1
    ; MPEG-4 in a new context: its front-end state from the restore VA,
    ; before the next stream word (spec A4).
    JOB_CODEC_IS D1Ar1, CODEC_MPEG4
    BNE  .Lheader_done
    GLD  D1Ar1, job_restore
    CMP  D1Ar1, #0
    BEQ  .Lheader_done
    CALLR D1.6, ctx_fe_restore
.Lheader_done:
    MOV  D0Ar6, D0Re0
    B    ctrl_next
; HEADER_VC1: the range-map luma base (its flags in bits 7:0) and chroma base,
; kept with the job, then the HEADER words.
.Lheader_vc1:
    NEED_WORDS HEADER_VC1_WORDS
    GETD D1Ar1, [D0Ar6]
    GST  job_range_y, D1Ar1
    GETD D1Ar1, [D0Ar6+#4]
    GST  job_range_uv, D1Ar1
    ADD  D0Ar6, D0Ar6, #8
    B    .Lheader_words
.Lsr_setup:
    ; SR_SETUP (spec A4): four words. The flags are the
    ; host's allowed set; the fourth word is the bitstream's list in LLDMA
    ; form (opcode 0xa), which the host emits there and intel reads as
    ; SR_SETUP's own operand: anything else there is refused.
    NEED_WORDS MSVDX_SR_SETUP_OPERANDS
    FIELD D0FrT, D0Ar2, 27, 0
    MOV  D1Re0, #CTRL_E_FIELD
    LSR  D0FrT, D0FrT, #3       ; bits 27:3 must be clear (only 0 and 2 allowed)
    CMP  D0FrT, #0
    BNE  ctrl_fail
    TST  D0Ar2, #0x2
    BNE  ctrl_fail
    GETD D0FrT, [D0Ar6+#8]
    LSR  D0FrT, D0FrT, #CTRL_OP_SHIFT
    CMP  D0FrT, #OP_LLDMA
    BNE  ctrl_fail
    HW_SR_SETUP
    MOV  D0Ar6, D0Re0
    B    ctrl_next
.Llldma:
    HW_LLDMA 0
    B    ctrl_next
.Lslldma:
    HW_LLDMA 1
    B    ctrl_next

; RENDEC_WRITE: bits 27:20 reserved, bits 19:0 = words that follow.
.Lrendec:
    FIELD D0Re0, D0Ar2, 27, 20
    MOV  D1Re0, #CTRL_E_FIELD
    CMP  D0Re0, #0
    BNE  ctrl_fail
    FIELD D0FrT, D0Ar2, 19, 0
    MOV  D0Re0, D0FrT
    LSL  D0Re0, D0Re0, #2
    ADD  D0Re0, D0Re0, D0Ar6
    MOV  D1Re0, #CTRL_E_BOUNDS
    CMP  D0Re0, D0Ar4
    BHI  ctrl_fail
    HW_RENDEC
    MOV  D0Ar6, D0Re0
    B    ctrl_next

; CONDITIONAL_SKIP: bits 27:24 reserved, bits 23:20 the condition, bits 19:0
; the body words. The one condition the host sends: skip the body when this
; job's context is the previous completed job's (its state is still loaded).
; The body never reaches the stream end: the COMPLETION follows it.
.Lskip:
    FIELD D0Re0, D0Ar2, 27, 24
    MOV  D1Re0, #CTRL_E_FIELD
    CMP  D0Re0, #0
    BNE  ctrl_fail
    FIELD D0Re0, D0Ar2, 23, 20
    CMP  D0Re0, #MSVDX_SKIP_SAME_CONTEXT
    BNE  ctrl_fail
    FIELD D0FrT, D0Ar2, 19, 0
    CMP  D0FrT, #0
    BEQ  ctrl_fail
    MOV  D0Re0, D0FrT
    LSL  D0Re0, D0Re0, #2
    ADD  D0Re0, D0Re0, D0Ar6
    MOV  D1Re0, #CTRL_E_BOUNDS
    CMP  D0Re0, D0Ar4
    BHS  ctrl_fail
    GLD  D1Ar1, msg_buf + RENDER_CONTEXT
    AND  D1Ar1, D1Ar1, #RENDER_CONTEXT_MASK
    OR   D1Ar1, D1Ar1, #CTRL_CONTEXT_VALID
    GLD  D1Ar3, ctrl_prev_context
    CMP  D1Ar1, D1Ar3
    BNE  ctrl_next              ; another context: run the body
    MOV  D0Ar6, D0Re0
    B    ctrl_next

; COMPLETION: the slice's last command, and the stream's last word.
.Lcompletion:
    MOV  D1Re0, #CTRL_E_END
    CMP  D0Ar6, D0Ar4
    BNE  ctrl_fail
    ; An MPEG-4 job in a new context needs a restore: without a HEADER it
    ; had no VAs for it (spec A4).
    JOB_CODEC_IS D1Ar1, CODEC_MPEG4
    BNE  .Lhas_header
    GLD  D1Ar1, job_restore
    GLD  D1Ar3, job_header
    SUB  D1Ar1, D1Ar1, D1Ar3
    MOV  D1Re0, #CTRL_E_NO_HEADER
    CMP  D1Ar1, #1
    BEQ  ctrl_fail
.Lhas_header:
    HW_COMPLETION
    ; A new context: this job's tag differs from the previous job's (A4).
    GLD  D1Ar1, msg_buf + RENDER_CONTEXT
    AND  D1Ar1, D1Ar1, #RENDER_CONTEXT_MASK
    OR   D1Ar1, D1Ar1, #CTRL_CONTEXT_VALID
    GLD  D1Ar3, ctrl_prev_context
    MOV  D1Ar5, #0
    CMP  D1Ar1, D1Ar3
    BEQ  .Lknown_context
    MOV  D1Ar5, #1
.Lknown_context:
    GST  ctrl_new_context, D1Ar5
    GST  ctrl_prev_context, D1Ar1
    ; A VLD job's slice runs in hardware now: its events decide the reply.
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    LSR  D1Ar1, D1Ar1, #MSVDX_RENDER_FLAG_VLD_SHIFT
    AND  D1Ar1, D1Ar1, #1
    CMP  D1Ar1, #0
    BNE  slice_events
    MOV  D1Ar1, #0
    GST  ctx_prev_saved, D1Ar1
    MOV  D1Re0, #CTRL_OK
    RET

; ctrl_regvalpair: REGVALPAIR_WRITE: bits 27:20 reserved, bits 19:0 = pairs of
; (register address, value) that follow. The address is the MTX bus address
; (MTX_REG_WINDOW + offset), as the host's validator checks it and intel stores
; to it (seen on device: a bare offset reading broke every job, CTRL_E_RANGE).
; Rule S2: every address is checked before
; the first write, so a refused command writes nothing. A pair into the command
; window waits for room first; a timeout there leaves the earlier pairs written. The store below is a
; computed register store (tools/check-msvdx-fw.py names
; it); its address is MTX_REG_WINDOW plus an offset inside a decode window.
ctrl_regvalpair:
    FIELD D0Re0, D0Ar2, 27, 20
    MOV  D1Re0, #CTRL_E_FIELD
    CMP  D0Re0, #0
    BNE  ctrl_fail
    FIELD D0FrT, D0Ar2, 19, 0
    MOV  D0Re0, D0FrT
    LSL  D0Re0, D0Re0, #3
    ADD  D0Re0, D0Re0, D0Ar6
    MOV  D1Re0, #CTRL_E_BOUNDS
    CMP  D0Re0, D0Ar4
    BHI  ctrl_fail
    MOV  D0.5, D0Re0            ; end of the pairs
    MOV  D0Re0, D0Ar6
    MOV  D1Re0, #CTRL_E_RANGE
    LI   D1Ar3, MTX_REG_WINDOW
.Lcheck:
    CMP  D0Re0, D0.5
    BHS  .Lwrite
    GETD D1Ar1, [D0Re0]
    ADD  D0Re0, D0Re0, #8
    SUB  D1Ar1, D1Ar1, D1Ar3    ; the offset; below the window wraps high (refused)
    TST  D1Ar1, #3
    BNE  ctrl_fail
    CMP  D1Ar1, #S2_VDMC_LO
    BLO  ctrl_fail
    CMP  D1Ar1, #S2_VDMC_END
    BLO  .Lcheck
    CMP  D1Ar1, #S2_VEC_LO
    BLO  ctrl_fail
    CMP  D1Ar1, #S2_VEC_END
    BLO  .Lcheck
    B    ctrl_fail
.Lwrite:
    LI   D1.5, MTX_REG_WINDOW + CMDS_BASE
.Lpair:
    CMP  D0Ar6, D0.5
    BHS  ctrl_next
    GETD D1Ar5, [D0Ar6]
    GETD D1Ar3, [D0Ar6+#4]
    ADD  D0Ar6, D0Ar6, #8
    CMP  D1Ar5, D1.5            ; S2 kept it below the window's 0x2000: at or above
    BLO  .Lstore                ; 0x1000 is the command window, which takes a write
    CMD_ROOM D1Ar1              ; only while it has room
.Lstore:
    SETD [D1Ar5], D1Ar3         ; S2: the address was checked above
    B    .Lpair

; ctrl_fail: D1Re0 holds the reason. The context state of a refused job is
; unknown, so the next job never skips its context setup.
ctrl_fail:
    ; HW_PANIC +4 (poulsback only; intel sends 0): info << 8 | reason, info a
    ; bad token word >> 8, else 0, or for an expired wait (CTRL_E_TIMEOUT, as
    ; DMA_E_TIMEOUT) prev_pending << 23 | slice_state << 16 | site << 12 | reg
    ; (WAIT_FAIL). Uses D1Ar1, D1Ar3.
    GLD  D1Ar1, ctrl_fail_info
    CMP  D1Re0, #CTRL_E_TIMEOUT
    BNE  .Lfail_word
    GLD  D1Ar3, slice_state
    AND  D1Ar3, D1Ar3, #0x3f
    LSL  D1Ar3, D1Ar3, #16
    ADD  D1Ar1, D1Ar1, D1Ar3
    GLD  D1Ar3, prev_pending
    AND  D1Ar3, D1Ar3, #1
    LSL  D1Ar3, D1Ar3, #23
    ADD  D1Ar1, D1Ar1, D1Ar3
.Lfail_word:
    LSL  D1Ar1, D1Ar1, #8
    ADD  D1Ar1, D1Ar1, D1Re0
    GST  ctrl_fail_info, D1Ar1
    MOV  D1Ar1, #0
    GST  ctrl_prev_context, D1Ar1
    GST  ctx_prev_saved, D1Ar1      ; and its save is not to be trusted
    GST  ctrl_prev_codec, D1Ar1     ; the next job announces its codec again
    RET
