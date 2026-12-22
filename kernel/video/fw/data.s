; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Data RAM, loaded by the host at DATA_ADDR (zero-filled image).

.data
; Firmware-owned ring indices (sources of truth; the comms words are copies).
tomtx_rd:   .word 0
tohost_wr:  .word 0
; The envelope being handled, and the reply being built.
msg_buf:    .space MSVDX_MAX_ENVELOPE_BYTES
reply_buf:  .space 4 * REPLY_WORDS
; The control stream of the render being run (ctrl.s), and the context tag of
; the last job whose stream completed, plus CTRL_CONTEXT_VALID (0: none).
ctrl_prev_context: .word 0
; DMA channels 0 and 2 busy (1) or idle (0) (dma.s).
dma_busy0:  .word 0
dma_busy2:  .word 0
; The job's MMU group for its stream DMA, and an SLLDMA COMPLETION must wait for.
ctrl_mmu_group: .word 0
ctrl_sync_pending: .word 0
; SR_SETUP state: seen in this job, the bit offset, the shift-register control
; value, and the stream pointer kept across the co-processor read.
ctrl_prev_codec: .word 0     ; CODEC_MODE + CTRL_CONTEXT_VALID of the last job (0: none)
ctrl_sr_seen:    .word 0
ctrl_sr_offset:  .word 0
ctrl_sr_control: .word 0
ctrl_sr_saved:   .word 0
; This job's tag differs from the previous job's (1) or not (0).
ctrl_new_context: .word 0
; Slice engine (slice.s): the events seen, the token type being handled, and
; the status snapshot of a decode error for the CMD_FAILED reply (0: none).
slice_state:       .word 0
slice_token:       .word 0
codec_token:       .word 0   ; CODEC_TOKEN_* (slice.s): this job's codec-change token
ctrl_error_status: .word 0
; A slice-engine failure: the reply is followed by HW_PANIC and the image parks.
ctrl_fatal:        .word 0
; Why the job failed, for HW_PANIC +4: set on a refusal path only (ctrl_fail).
ctrl_fail_info:    .word 0
; The job's HEADER words (spec A4 job record), for the save, the restore
; replays and the VDEB flush-and-reset; job_header 1 once this job had a HEADER.
job_header:     .word 0
job_param:      .word 0
job_save_va:    .word 0
job_restore_va: .word 0
job_range_y:    .word 0
job_range_uv:   .word 0
; Context save and restore (context.s, spec A4): this job needs a restore (1);
; the previous job was saved (its VDEB flush for a save issued, or its front
; end reached the picture's last macroblock); the macroblock the entropy
; decoder reached at the last front-end end of slice (kept across jobs).
job_restore:     .word 0
ctx_prev_saved:  .word 0
slice_reached_mb: .word 0
ctx_scratch:     .word 0
; Slice overlap (spec A6): an MPEG-2 slice whose
; job returned before its VDEB slice done is pending (1); its job's context tag
; and RENDER fence (ring_take overwrites msg_buf). The counter of early
; returns (copied to COMMS_SCRATCH).
prev_pending: .word 0
prev_tag:     .word 0
prev_fence:   .word 0
ovl_early:    .word 0
; The saved blocks in MTX RAM, as they go to and come from the save and
; restore VAs: VC-1 three words; the others the 0x198-byte register log.
ctx_vc1_block:  .space 4 * CTX_VC1_WORDS
ctx_log_block:  .space 4 * CTX_LOG_WORDS
ctrl_buf:   .space CTRL_BUF_BYTES
; Stack, reserved for later layers (calls nest one level in this image).
.align 8
stack_base: .space 256
data_end:
.assert data_end <= DATA_LIMIT, "data image and stack must fit the data window"
