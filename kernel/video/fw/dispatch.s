; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Main loop and message handlers. Handlers are reached by branch from the main
; loop and branch back to it, so calls nest one level (into ring and reply).

.text
; main_loop: take host envelopes one at a time, in ring order.
main_loop:
    CALL ring_wait              ; D1Re0 = 1: a message waits
    CMP  D1Re0, #0
    BEQ  main_loop
    CALL ring_take              ; D1Re0 = message ID << ENV_ID_SHIFT, 0 for padding
    CMP  D1Re0, #0
    BEQ  main_loop
    CMP  D1Re0, #MSVDX_RENDER_ID << ENV_ID_SHIFT
    BEQ  on_render
    B    on_unsupported

; on_render: a RENDER envelope is in msg_buf. Its page directory must be the one
; the host bound (A3); then its control stream runs (A4) and its slice through
; the hardware (A6). The CMD_FAILED variant (fault-injection test image) replies CMD_FAILED instead and
; touches no decode hardware (no DMA, VEC, RENDEC or MMU).
on_render:
    GLD  D1Re0, msg_buf
    AND  D1Re0, D1Re0, #ENV_SIZE_MASK
    CMP  D1Re0, #MSVDX_RENDER_BYTES
    BNE  on_unsupported         ; not a RENDER layout the host can send
    ; The host binds the directory and invalidates before it feeds the job, so
    ; the firmware only checks it (it never writes an MMU register, rule S1).
    GLD  D0Ar2, msg_buf + RENDER_PTD
    LSR  D0Ar2, D0Ar2, #1       ; drop the invalidate request, bit 0
    LSL  D0Ar2, D0Ar2, #1
    REGR D0Re0, MSVDX_MMU_DIR_LIST_BASE0
    CMP  D0Ar2, D0Re0
    BNE  .Lfailed
.if RENDER_STUB_REPLY == MSVDX_FAILED_ID
    ; The CMD_FAILED variant (fault-injection test image) touches no decode hardware.
    B    .Lfailed
.else
    CALL ctrl_run               ; D1Re0 = 0, or why the stream (or slice) failed
    CMP  D1Re0, #0
    BNE  .Lfailed
    MOV  D1Ar1, #0
    GST  ctrl_fatal, D1Ar1      ; set from the job's first token; it ended well
    ; NO_RESPONSE marks every render of a picture but the last: no reply.
    GLD  D1Ar3, msg_buf + RENDER_FLAGS
    TST  D1Ar3, #MSVDX_RENDER_FLAG_NO_RESPONSE
    BNE  main_loop
    ; Overlap resolve point (d) (spec A6): no
    ; reply while a slice is pending; a failed resolve turns it into the
    ; fatal path.
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  .Lresolve_failed
    GLD  D1Ar3, msg_buf + RENDER_FLAGS
    GLD  D1Ar5, msg_buf + RENDER_FENCE
    LI   D0Re0, COMPLETED_HEAD
    MOV  D0FrT, #0
    TST  D1Ar3, #MSVDX_RENDER_FLAG_HOST_INT
    BEQ  .Lreply
    MOV  D0FrT, #1
    B    .Lreply
.endif
.Lfailed:
    ; Resolve point (d) for a CMD_FAILED off the fatal path (a stream
    ; refusal or a page-directory mismatch before the first token): a pending
    ; slice finishes first. Only the fatal path does not wait.
    GLD  D1Ar1, ctrl_fatal
    CMP  D1Ar1, #0
    BNE  .Lfailed_fence
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BEQ  .Lfailed_fence
.Lresolve_failed:
    ; Fatal from here: ctrl_fail keeps the reason for HW_PANIC +4.
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    CALL ctrl_fail
.Lfailed_fence:
    GLD  D1Ar5, msg_buf + RENDER_FENCE
.Lfailed_reply:
    ; A failure is always reported and interrupts the host (A8); its
    ; status word is a snapshot of the interrupt status (read only): the one
    ; a slice-engine error saved (masked), else the current one. D1Ar5 = the fence.
    LI   D0Re0, FAILED_HEAD
    MOV  D0FrT, #1
    REGR D1Ar3, MSVDX_INTERRUPT_STATUS
    GLD  D1Ar1, ctrl_error_status
    CMP  D1Ar1, #0
    BEQ  .Lsnapshot
    MOV  D1Ar3, D1Ar1
    MOV  D1Ar1, #0
    GST  ctrl_error_status, D1Ar1
.Lsnapshot:
    ; On the fatal path the CMD_FAILED does not interrupt; the HW_PANIC after it
    ; does (spec A8: Intel's fatal path).
    GLD  D1Ar1, ctrl_fatal
    CMP  D1Ar1, #0
    BEQ  .Lreply
    MOV  D0FrT, #0
.Lreply:
    ; D1Ar3 = the status word: the render's flags word for COMPLETED (A8).
    GST  reply_buf, D0Re0
    GST  reply_buf + REPLY_FENCE, D1Ar5
    GST  reply_buf + REPLY_STATUS, D1Ar3
    MOV  D0Ar4, #REPLY_WORDS
    CALL reply_send
    ; A slice-engine failure is fatal (spec A6): HW_PANIC follows.
    GLD  D1Ar1, ctrl_fatal
    CMP  D1Ar1, #0
    BNE  fw_fatal
    B    main_loop
; ovl_fatal (by branch): prev_resolve failed outside on_render (D1Re0 the
; reason): CMD_FAILED with the pending slice's fence, then HW_PANIC, then park
; (spec A6 (d), (e)).
.Lovl_fatal:
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    CALL ctrl_fail
    GLD  D1Ar5, prev_fence
    B    .Lfailed_reply
.equ ovl_fatal, on_render__L_ovl_fatal

; on_unsupported: any other message: reply UNSUPPORTED with the rejected ID in
; the header halfword, without the host interrupt, and carry on (A2: poulsback only;
; the host classifies it, and our driver sends only RENDER). Resolve point (d)
; first: a failed resolve is the fatal path.
on_unsupported:
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  ovl_fatal
    GLD  D1Re0, msg_buf
    AND  D1Re0, D1Re0, #ENV_ID_MASK
    LSL  D1Re0, D1Re0, #ENV_HEADER_SHIFT - ENV_ID_SHIFT
    LI   D1Ar1, UNSUPPORTED_HEAD
    ADD  D1Re0, D1Re0, D1Ar1
    GST  reply_buf, D1Re0
    MOV  D0Ar4, #UNSUPPORTED_WORDS
    MOV  D0FrT, #0
    CALL reply_send
    B    main_loop
