; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Slice engine: the per-slice events of a VLD job after COMPLETION (spec A6,
; A8), which started its front end or left that to the restore-point token's
; end (.Lrestore_done). Intel takes these as interrupts; poulsback polls (A6):
; it reads MSVDX_INTERRUPT_STATUS until one of the awaited bits is set, writes
; that bit to MSVDX_INTERRUPT_CLEAR, then does the step. Any order of the events
; works: each poll takes the lowest awaited bit that is set. Every wait is
; bounded. Any failure here is fatal, as Intel's watchdog/fault path (A6
; "Error set"): CMD_FAILED for the job, then HW_PANIC with the same status, then
; the image parks, so the host resets the unit (S4).
;
; slice_events is a continuation of ctrl_run (reached by branch from its
; COMPLETION, not called): it returns from ctrl_run with D1Re0 = CTRL_OK once the
; job may reply, or leaves through ctrl_fail.
;
; Slice overlap (spec A6): the back end need not
; be idle when a job starts. An MPEG-2 async job with no reply due returns
; after its FE end and back-end start, before its VDEB slice done (.Lovl_try);
; that slice is then pending (prev_pending) and only prev_resolve takes its
; slice done, at the points the spec lists: ctrl_run entry (a), this job's
; back-end start (b) and FE end (c), every reply (d, dispatch.s) and ring_wait
; before HW_IDLE (e). A slice done in this job's loop while one is pending,
; before this job's back-end start, is the pending slice's (spec A6 (b2)).

; One event wait's bound in status reads, its own (not DMA_WAIT_POLLS): a 1080p
; slice under memory contention (a compositor's 3D load on the Q550) decodes
; for tens of ms while it makes progress, past 0x40000 reads (about 40-65 ms).
; Intel waits for these events without a bound; the FE/BE watchdogs (seeded by
; the host) catch a stalled decoder as CTRL_E_DECODE. 0x400000 reads of the
; 24-instruction .Lev_poll loop take about 1.2 s without other memory load
; (docs/hardware/video-firmware.md), under the host's 2 s job timeout
; (VIDEO_JOB_TIMEOUT). The bound covers
; every INTERRUPT_STATUS and RENDEC_STATUS wait of the slice engine,
; prev_resolve and the VDEB flush-and-reset (context.s).
.equ EVENT_POLLS, 0x400000

; slice_state bits: what this job has seen so far.
.equ ST_FE_END, 0x1
.equ ST_BE_START, 0x2
.equ ST_SLICE_DONE, 0x4
.equ ST_PICTURE_END, 0x8        ; the FE reached the render's last macroblock
.equ ST_SAVED, 0x10             ; the VDEB flush for a context save was issued (A4)
.equ ST_FE_DONE, 0x20           ; the whole FE end-of-slice sequence finished (A6)
; codec_token: this job's codec-change token.
.equ CODEC_TOKEN_NONE, 0
.equ CODEC_TOKEN_PUSHED, 1      ; in the RENDEC, not back yet

; RENDEC_POP dst: one word from the RENDEC read port once one waits (RENDEC_SPACE
; bit 4, bounded). dst is not D1Ar5 or D1Re0, which the wait uses.
.macro RENDEC_POP dst
    SPACE_WAIT D1Ar5, MSVDX_RENDEC_SPACE, MSVDX_RENDEC_SPACE_READ
    REGR \dst, MSVDX_RENDEC_READ_DATA
.endm

; EV_ERRORS reg, fail: branch to fail if reg (a status value, kept) holds an
; error bit. Uses D1Ar1.
.macro EV_ERRORS reg, fail
    MOV  D1Ar1, \reg
    AND  D1Ar1, D1Ar1, #EV_ERROR_LO
    CMP  D1Ar1, #0
    BNE  \fail
    MOV  D1Ar1, \reg
    LSR  D1Ar1, D1Ar1, #16
    AND  D1Ar1, D1Ar1, #EV_ERROR_HI
    CMP  D1Ar1, #0
    BNE  \fail
.endm

; EV_MASKED reg: the masked status of an error pass (spec A6) from
; reg (kept) into ctrl_error_status, for the CMD_FAILED and HW_PANIC replies.
; Uses D1Ar1, D1Ar3.
.macro EV_MASKED reg
    MOV  D1Ar1, \reg
    AND  D1Ar1, D1Ar1, #EV_ERROR_LO
    MOV  D1Ar3, \reg
    LSR  D1Ar3, D1Ar3, #16
    AND  D1Ar3, D1Ar3, #EV_ERROR_HI
    LSL  D1Ar3, D1Ar3, #16
    ADD  D1Ar1, D1Ar1, D1Ar3
    GST  ctrl_error_status, D1Ar1
.endm

; CONTROL_PULSE bit: pulse MSVDX_CONTROL bit `bit` from the register's own
; read-back: written with the bit set, read back, written with it clear; no
; other bit changes (spec A6, rule S1). One routine per bit.
; Uses D1Ar1, D1Ar5, D1Re0.
.macro CONTROL_PULSE bit
    REGR D1Re0, MSVDX_CONTROL
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #\bit
    AND  D1Ar1, D1Ar1, #1
    LSL  D1Ar1, D1Ar1, #\bit
    SUB  D1Re0, D1Re0, D1Ar1
    MOVT D1Ar5, #(1 << \bit) >> 16
    ADD  D1Ar1, D1Re0, D1Ar5
    REGW MSVDX_CONTROL, D1Ar1
    REGR D1Ar5, MSVDX_CONTROL
    REGW MSVDX_CONTROL, D1Re0
.endm

.text
slice_events:
    MOV  D1Ar1, #0
    ; The FE watchdog, armed right after the interpreter (spec A6):
    ; only when the host seeded its compare value.
    REGW FE_MSVDX_WDTIMER, D1Ar1
    REGR D1Ar3, MSVDX_FE_WDT_CM0
    CMP  D1Ar3, #0
    BEQ  .Lfe_wdt
    LI   D1Ar1, FE_WDT_CONTROL_ARMED
.Lfe_wdt:
    REGW FE_MSVDX_WDT_CONTROL, D1Ar1
.Lev_wait:
    LI   D0FrT, EVENT_POLLS
.Lev_poll:
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    EV_ERRORS D1Re0, .Lev_error
    ; A returned token first: the back-end start is taken
    ; before the front end's end of slice when both are up.
    TST  D1Re0, #EV_MTXBLOCK
    BNE  .Lmtxblock
    TST  D1Re0, #EV_FE_END
    BNE  .Lfe_end
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #EV_VDEB_SHIFT
    AND  D1Ar1, D1Ar1, #7
    TST  D1Ar1, #EV_SLICE_DONE >> EV_VDEB_SHIFT
    BNE  .Lslice_done
    CMP  D1Ar1, #0
    BNE  .Lpicture_done         ; bit 17 or 19
    SUB  D0FrT, D0FrT, #1
    CMP  D0FrT, #0
    BNE  .Lev_poll
    WAIT_FAIL MSVDX_INTERRUPT_STATUS, WAIT_SITE_EVENT
    B    .Lev_fail
.Lev_error:
    ; An error bit: the reply's status is the masked status of this pass.
    EV_MASKED D1Re0
    MOV  D1Re0, #CTRL_E_DECODE
.Lev_fail:
    ; Fatal: the dispatcher sends CMD_FAILED, then HW_PANIC, then parks.
    MOV  D1Ar1, #1
    GST  ctrl_fatal, D1Ar1
    B    ctrl_fail

; Step 5: front-end end of slice.
.Lfe_end:
    MOV  D1Ar1, #EV_FE_END
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    MOV  D1Ar1, #0
    REGW FE_MSVDX_WDT_CONTROL, D1Ar1
    ; Overlap resolve point (c): a slice still pending finishes first (in
    ; practice (b) has taken it).
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  .Lev_fail
    ; The reached macroblock (bits 31:16) against the render's last one.
    GLD  D1Ar5, slice_state
    OR   D1Ar5, D1Ar5, #ST_FE_END
    REGR D1Ar1, VEC_ENTDEC_INFORMATION
    LSR  D1Ar1, D1Ar1, #16
    GST  slice_reached_mb, D1Ar1    ; the VC-1 save's word 2 (A4)
    GLD  D1Ar3, msg_buf + RENDER_LAST_MB - 2
    LSR  D1Ar3, D1Ar3, #16
    CMP  D1Ar1, D1Ar3
    BNE  .Lnot_last
    OR   D1Ar5, D1Ar5, #ST_PICTURE_END
    GST  slice_state, D1Ar5
    ; The picture end: five raw RENDEC words (spec A6).
    LI   D1Ar1, PICTURE_END_W0
    RENDEC_PUT D1Ar1
    MOV  D1Ar1, #0
    RENDEC_PUT D1Ar1
    LI   D1Ar1, PICTURE_END_W2
    RENDEC_PUT D1Ar1
    MOV  D1Ar1, #PICTURE_END_W3
    RENDEC_PUT D1Ar1
    MOV  D1Ar1, #RENDEC_TOKEN_TAIL
    RENDEC_PUT D1Ar1
    B    .Lflush
.Lnot_last:
    GST  slice_state, D1Ar5
.Lflush:
    ; RENDEC flush: wait until the RENDEC may flush, flush, then wait until
    ; it is done or stopped by an error.
    LI   D1Ar3, EVENT_POLLS
.Lflush_ready:
    REGR D1Re0, MSVDX_RENDEC_STATUS
    LSR  D1Re0, D1Re0, #RENDEC_STATUS_BUSY_SHIFT
    AND  D1Re0, D1Re0, #1
    CMP  D1Re0, #0
    BEQ  .Lflush_go
    SUB  D1Ar3, D1Ar3, #1
    CMP  D1Ar3, #0
    BNE  .Lflush_ready
    WAIT_FAIL MSVDX_RENDEC_STATUS, WAIT_SITE_FE_READY
    B    .Lev_fail
.Lflush_go:
    MOV  D1Re0, #RENDEC_FLUSH
    REGW MSVDX_RENDEC_CONTROL0, D1Re0
    LI   D1Ar3, EVENT_POLLS
.Lflush_wait:
    REGR D1Re0, MSVDX_RENDEC_STATUS
    MOV  D1Ar1, D1Re0
    AND  D1Ar1, D1Ar1, #RENDEC_STATUS_FLUSHING
    CMP  D1Ar1, #0
    BEQ  .Lflushed
    TST  D1Re0, #RENDEC_STATUS_ERROR
    BNE  .Lev_wait              ; unfinished: the event wait sees the error
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    EV_ERRORS D1Re0, .Lev_wait
    SUB  D1Ar3, D1Ar3, #1
    CMP  D1Ar3, #0
    BNE  .Lflush_wait
    WAIT_FAIL MSVDX_RENDEC_STATUS, WAIT_SITE_FE_FLUSH
    B    .Lev_fail
.Lflushed:
    ; Only after a finished flush: master select 1, co-processor command 4,
    ; its response, then the response flag once more.
    GLD  D1Ar1, ctrl_sr_control
    REGW VEC_SHIFTREG_CONTROL, D1Ar1
    MOV  D1Ar1, #SR_CMD_FLUSH
    SR_COMMAND D1Ar1
    POLL_BIT D1Ar5, VEC_SHIFTREG_COPRO_RESP_MSWRD, SR_RESP_VALID_SHIFT
    GLD  D1Ar5, slice_state
    OR   D1Ar5, D1Ar5, #ST_FE_DONE
    GST  slice_state, D1Ar5
    ; MPEG-4: the front-end state to the save VA at every FE end, after the
    ; whole end-of-slice sequence above, as intel (spec A4; context.s).
    JOB_CODEC_IS D1Ar1, CODEC_MPEG4
    BNE  .Lovl_try
    CALLR D1.7, ctx_fe_save
    B    .Lev_wait

; A RENDEC token came back: four words, then the handler by type. Words 0 and
; 2 are the template, word 3 our record reference (this job's fence); anything
; else fails the job (intel traps).
.Lmtxblock:
    MOV  D1Ar1, #EV_MTXBLOCK
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    RENDEC_POP D1Ar1
    LI   D1Ar3, RENDEC_TOKEN_HEAD
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    GST  slice_token, D1Ar1
    RENDEC_POP D1Ar1
    LI   D1Ar3, RENDEC_TOKEN_MID
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    GLD  D1Ar3, msg_buf + RENDER_FENCE
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    GLD  D1Ar1, slice_token
    LI   D1Ar3, TOKEN_BE_START
    CMP  D1Ar1, D1Ar3
    BEQ  .Lbe_start
    LI   D1Ar3, TOKEN_RESTORE_POINT
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    ; A restore point: the replay when this job needs a restore (context.s
    ; pops the last word), else the tail is checked only.
    GLD  D1Ar1, job_restore
    CMP  D1Ar1, #0
    BNE  ctx_restore
.Ltoken_tail:
    RENDEC_POP D1Ar1
    CMP  D1Ar1, #RENDEC_TOKEN_TAIL
    BNE  .Ltoken_bad
; The restore point's end (ctx_restore's too): COMPLETION left this job's front
; end off until here (ctrl.s HW_COMPLETION step 6).
.Lrestore_done:
    FE_ENABLE
    B    .Lev_wait
.Ltoken_bad:
    LSR  D1Ar1, D1Ar1, #8       ; the word read (D1Ar1) for HW_PANIC +4
    GST  ctrl_fail_info, D1Ar1
    MOV  D1Re0, #CTRL_E_TOKEN
    B    .Lev_fail

; The codec-change token (spec A6). Its handler
; (the bit-20 back-end reset and VEC_CONTROL <- 0x100, a plain store that
; clears the FE enable) completes before the new codec's first front-end
; enable: codec_token_wait (CALLR D1.6, COMPLETION) takes the token once it is
; back (bit 6), waiting for it (bounded) when it is not yet. The flush after
; every token push (ctrl.s RENDEC_TOKEN) brings it back without later words;
; it waits only for the back end to consume the earlier ones. The back end is
; idle then: this job's back-end-start token comes after the codec-change
; token, the previous job replied after its slice or picture done, and a slice
; left pending by an MPEG-2 early return was resolved at ctrl_run entry (spec A6
; "Slice overlap" (a): a codec change is never a continuation). In the slice
; engine a codec-change token is never this job's (CTRL_E_TOKEN).
.Lcodec_wait:
    GLD  D1Ar1, codec_token
    CMP  D1Ar1, #CODEC_TOKEN_PUSHED
    BNE  .Lcodec_ret
    LI   D0FrT, EVENT_POLLS
.Lcodec_poll:
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    EV_ERRORS D1Re0, .Lev_error
    TST  D1Re0, #EV_MTXBLOCK
    BNE  .Lcodec_take
    SUB  D0FrT, D0FrT, #1
    CMP  D0FrT, #0
    BNE  .Lcodec_poll
    WAIT_FAIL MSVDX_INTERRUPT_STATUS, WAIT_SITE_CODEC
    B    .Lev_fail
.Lcodec_take:
    MOV  D1Ar1, #EV_MTXBLOCK
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    RENDEC_POP D1Ar1
    LI   D1Ar3, RENDEC_TOKEN_HEAD
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    LI   D1Ar3, TOKEN_CODEC_CHANGE
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    LI   D1Ar3, RENDEC_TOKEN_MID
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    GLD  D1Ar3, msg_buf + RENDER_FENCE
    CMP  D1Ar1, D1Ar3
    BNE  .Ltoken_bad
    RENDEC_POP D1Ar1
    CMP  D1Ar1, #RENDEC_TOKEN_TAIL
    BNE  .Ltoken_bad
    DCALL codec_reset
    MOV  D1Ar1, #CODEC_TOKEN_NONE
    GST  codec_token, D1Ar1
.Lcodec_ret:
    MOV  PC, D1.6

; Step 6: back-end start (the back-end-start token came back). The host binds
; the MMU before the job; poulsback writes no MMU register (S1). Overlap resolve
; point (b) (spec A6): words 0-3 are
; popped and checked; the fifth word and the set-up wait until a pending slice
; is resolved, as Intel's back-end lock, so the back end starts idle.
.Lbe_start:
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  .Lev_fail
    GLD  D1Ar1, ctrl_new_context
    CMP  D1Ar1, #0
    BEQ  .Lsame_context
    DCALL vdeb_reset
.Lsame_context:
    MOV  D1Ar1, #0
    REGW VDMC_ENAB_INTERRUPT, D1Ar1
    REGW BE_MSVDX_WDTIMER, D1Ar1
    ; Armed only when the host seeded a compare value.
    REGR D1Ar3, MSVDX_BE_WDT_CM0
    CMP  D1Ar3, #0
    BEQ  .Lbe_wdt
    LI   D1Ar1, BE_WDT_CONTROL_ARMED
.Lbe_wdt:
    REGW BE_MSVDX_WDT_CONTROL, D1Ar1
    MOV  D1Ar1, #0
    REGW VDMC_RESIDUAL_DIRECT_INSERT_CONTROL, D1Ar1   ; every job here is VLD
    RENDEC_POP D1Ar1            ; the token's last word, unchecked (as intel)
    GLD  D1Ar5, slice_state
    OR   D1Ar5, D1Ar5, #ST_BE_START
    GST  slice_state, D1Ar5
    ; Restore needed, second rule (spec A4): a sync job that is not its
    ; picture's first slice, after a saved job.
    SYNC_LATER D1Ar1, .Lovl_try
    GLD  D1Ar1, ctx_prev_saved
    CMP  D1Ar1, #0
    BEQ  .Lev_wait
    MOV  D1Ar1, #1
    GST  job_restore, D1Ar1
    B    .Lev_wait

; Slice overlap, early return (spec A6): after
; this job's whole FE end-of-slice sequence (ST_FE_DONE) and its back-end start
; (whichever came last branches here), an MPEG-2 async job with
; NO_RESPONSE (no reply due), no picture end and no slice pending returns
; without its VDEB slice done. Its slice is then pending: tag and fence kept,
; its BE watchdog left armed, ctx_prev_saved 0 (.Lslice_ok is not reached).
; Anything else waits here as before.
.Lovl_try:
    GLD  D1Ar5, slice_state
    AND  D1Ar5, D1Ar5, #ST_FE_DONE | ST_BE_START | ST_PICTURE_END
    CMP  D1Ar5, #ST_FE_DONE | ST_BE_START
    BNE  .Lev_wait
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    TST  D1Ar1, #MSVDX_RENDER_FLAG_NO_RESPONSE
    BEQ  .Lev_wait
    OVL_SCOPE D1Ar1, .Lev_wait
    GLD  D1Ar1, prev_pending
    CMP  D1Ar1, #0
    BNE  .Lev_wait
    MOV  D1Ar1, #1
    GST  prev_pending, D1Ar1
    JOB_TAG D1Ar1
    GST  prev_tag, D1Ar1
    GLD  D1Ar1, msg_buf + RENDER_FENCE
    GST  prev_fence, D1Ar1
    MOV  D1Ar1, #0
    GST  ctx_prev_saved, D1Ar1
    ; The early-return count, also in COMMS_SCRATCH for the host.
    GLD  D1Ar1, ovl_early
    ADD  D1Ar1, D1Ar1, #1
    GST  ovl_early, D1Ar1
    REGW COMMS_SCRATCH, D1Ar1
    MOV  D1Re0, #CTRL_OK
    RET

; A slice done while a slice is pending and before this job's back-end start
; (spec A6 (b2)): the pending slice's; prev_resolve takes it.
.Lprev_done:
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  .Lev_fail
    B    .Lev_wait

; Step 7: VDEB slice done. With the picture ended the reply waits for picture
; done (A8 case c). Otherwise a sync job that is not LAST_SLICE saves its
; context and waits for the flush done (case a, context.s) unless a RENDER of
; the same context is already queued (ctx_next_same, spec A4).
; Any other job replies now (b).
.Lslice_done:
    GLD  D1Ar1, prev_pending
    CMP  D1Ar1, #0
    BEQ  .Lown_done
    ; (b2): the pending slice's done only before this job's back end started;
    ; ST_BE_START is set after (b) resolved it, so both set cannot happen.
    GLD  D1Ar1, slice_state
    TST  D1Ar1, #ST_BE_START
    BEQ  .Lprev_done
    B    .Lout_of_order
.Lown_done:
    LI   D1Ar1, EV_SLICE_DONE
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    MOV  D1Ar1, #0
    REGW BE_MSVDX_WDT_CONTROL, D1Ar1
    GLD  D1Ar5, slice_state
    MOV  D1Ar1, D1Ar5
    AND  D1Ar1, D1Ar1, #ST_FE_END | ST_BE_START
    CMP  D1Ar1, #ST_FE_END | ST_BE_START
    BNE  .Lout_of_order
    OR   D1Ar5, D1Ar5, #ST_SLICE_DONE
    GST  slice_state, D1Ar5
    TST  D1Ar5, #ST_PICTURE_END
    BNE  .Lev_wait
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    TST  D1Ar1, #MSVDX_RENDER_FLAG_LAST_SLICE
    BNE  .Lslice_ok
    GLD  D1Ar1, msg_buf + RENDER_MODE
    LSR  D1Ar1, D1Ar1, #MODE_ASYNC_SHIFT
    AND  D1Ar1, D1Ar1, #3
    CMP  D1Ar1, #0
    BEQ  ctx_save
    B    .Lslice_ok

; Step 8: VDEB picture done (bit 17) or flush done (bit 19): only after this
; job's slice done with its picture ended or its context saved.
.Lpicture_done:
    AND  D1Ar1, D1Ar1, #(EV_PICTURE_DONE | EV_FLUSH_DONE) >> EV_VDEB_SHIFT
    LSL  D1Ar1, D1Ar1, #EV_VDEB_SHIFT
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    GLD  D1Ar5, slice_state
    TST  D1Ar5, #ST_SLICE_DONE
    BEQ  .Lout_of_order
    TST  D1Ar5, #ST_PICTURE_END | ST_SAVED
    BEQ  .Lout_of_order
.Lslice_ok:
    ; The next job's "previous job saved" (spec A4: a save issued, or the
    ; front end reached the picture's last macroblock).
    GLD  D1Ar5, slice_state
    AND  D1Ar5, D1Ar5, #ST_PICTURE_END | ST_SAVED
    MOV  D1Ar1, #0
    CMP  D1Ar5, #0
    BEQ  .Lnot_saved
    MOV  D1Ar1, #1
.Lnot_saved:
    GST  ctx_prev_saved, D1Ar1
    MOV  D1Re0, #CTRL_OK
    RET
.Lout_of_order:
    MOV  D1Re0, #CTRL_E_ORDER
    B    .Lev_fail

; context.s continues the slice engine: back to the event wait, or the fatal
; failure with the reason in D1Re0 (local labels take the scope of
; slice_events, hence the mangled names).
.equ slice_wait, slice_events__L_ev_wait
.equ slice_fail, slice_events__L_ev_fail
.equ slice_ok, slice_events__L_slice_ok
.equ slice_restored, slice_events__L_restore_done
.equ codec_token_wait, slice_events__L_codec_wait

; prev_resolve (DCALL): the pending slice's VDEB slice done (spec
; A6), the one handler of every resolve point. Returns at once with
; nothing pending. Else polls INTERRUPT_STATUS (bounded): an error bit is
; CTRL_E_DECODE (masked status in ctrl_error_status), bit 17 or 19 before bit 18
; CTRL_E_ORDER, expiry CTRL_E_TIMEOUT; on bit 18 it clears it, disarms the BE
; watchdog and clears prev_pending. MTXBLOCK and FE end stay latched for the
; current job. D1Re0 = CTRL_OK or the
; reason; the caller fails fatally. Uses D1Ar1, D1Ar3, D1Ar5, D1Re0.
prev_resolve:
    MOV  D1Re0, #CTRL_OK
    GLD  D1Ar1, prev_pending
    CMP  D1Ar1, #0
    BEQ  .Lpr_ret
    LI   D1Ar5, EVENT_POLLS
.Lpr_poll:
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    EV_ERRORS D1Re0, .Lpr_error
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #EV_VDEB_SHIFT
    AND  D1Ar1, D1Ar1, #7
    TST  D1Ar1, #EV_SLICE_DONE >> EV_VDEB_SHIFT
    BNE  .Lpr_done
    CMP  D1Ar1, #0
    BNE  .Lpr_order             ; bit 17 or 19
    SUB  D1Ar5, D1Ar5, #1
    CMP  D1Ar5, #0
    BNE  .Lpr_poll
    WAIT_FAIL MSVDX_INTERRUPT_STATUS, WAIT_SITE_RESOLVE
    B    .Lpr_ret
.Lpr_error:
    EV_MASKED D1Re0
    MOV  D1Re0, #CTRL_E_DECODE
    B    .Lpr_failed
.Lpr_order:
    MOV  D1Re0, #CTRL_E_ORDER
.Lpr_failed:
    ; No register info: HW_PANIC +4 is this reason alone, even after a
    ; refusal's ctrl_fail (a timeout's WAIT_FAIL sets it).
    MOV  D1Ar1, #0
    GST  ctrl_fail_info, D1Ar1
    B    .Lpr_ret
.Lpr_done:
    LI   D1Ar1, EV_SLICE_DONE
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    MOV  D1Ar1, #0
    REGW BE_MSVDX_WDT_CONTROL, D1Ar1
    GST  prev_pending, D1Ar1
    MOV  D1Re0, #CTRL_OK
.Lpr_ret:
    MOV  PC, DMA_LINK

; The soft-reset pulses, one routine per bit; each returns through DMA_LINK
; and uses D1Ar1, D1Ar5, D1Re0.
; vdeb_reset: bit 21 (VDMC/VDEB), at a back-end start in a new context (A6).
vdeb_reset:
    CONTROL_PULSE MSVDX_CONTROL_VDMC_VDEB_SOFT_RESET_SHIFT
    MOV  PC, DMA_LINK
; fe_reset: bit 16 (front end), for a VC-1 job in a new context (A6).
fe_reset:
    CONTROL_PULSE MSVDX_CONTROL_FE_SOFT_RESET_SHIFT
    MOV  PC, DMA_LINK
; codec_reset: bit 20 (back end), then VEC_CONTROL <- 0x100, when the
; codec-change token is taken at COMPLETION (A6).
codec_reset:
    CONTROL_PULSE MSVDX_CONTROL_BE_SOFT_RESET_SHIFT
    MOV  D1Ar1, #VEC_CONTROL_AFTER_CODEC_CHANGE
    REGW VEC_CONTROL, D1Ar1
    MOV  PC, DMA_LINK
