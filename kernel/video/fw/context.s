; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Context save and restore (spec A4): the save
; of a sync VLD job's state at slice done, the restore replays at its
; restore-point token, and the VDEB flush-and-reset. ctx_save and ctx_restore
; are continuations of the slice engine (reached by branch, back to slice_wait,
; a restore through slice_restored; a failure leaves through slice_fail,
; fatal); vdeb_flush_reset is a DCALL routine. ctrl_fatal is set from the
; job's first token on (ctrl.s), so a bounded command-window or RENDEC wait
; that times out here (ctrl_fail) is fatal too: a half-flushed back end or an
; unread token word cannot reach the next job.

; OPERATING_MODE as the flush-and-reset forces it (spec A4):
; CODEC_MODE (bits 18:16) = 1 whatever the job's codec, ASYNC_MODE (bits 14:13) = 2.
.equ FLUSH_MODE_CODEC, 1
.equ FLUSH_MODE_ASYNC, 2
.equ FLUSH_SLICE_PARAMS, 0x1008
.equ END_SLICE_PICTURE_FLUSH, 2
; ASYNC_MODE 3, the replays' load-state mode (spec A4: there and nowhere else).
.equ MODE_ASYNC_REPLAY, 3
.equ RENDER_FIRST_MB, 24        ; halfword: the slice's first macroblock (A4)
; The blocks (spec A4). VC-1: tag, HEADER parameter, the
; reached macroblock. The others: tag, pair count, the index bytes at +8, the
; values at +0x58; 0x198 bytes, the preload block of psb_video (pnw_H264.c;
; VC-1's three words: pnw_VC1.c).
.equ CTX_VC1_WORDS, 3
.equ CTX_LOG_WORDS, 0x66
.equ CTX_LOG_INDEX, 8
.equ CTX_LOG_VALUES, 0x58
.equ CTX_LOG_PAIRS, 80          ; the block's room; storing stops there
.assert CTX_LOG_INDEX + CTX_LOG_PAIRS == CTX_LOG_VALUES, "index bytes end at the values"
.assert CTX_LOG_VALUES + 4 * CTX_LOG_PAIRS == 4 * CTX_LOG_WORDS, "the log block is 0x198 bytes"
; Their core-DMA addresses (spec A5), inside our data.
.equ CTX_VC1_CDMAA, ctx_vc1_block - MSVDX_FW_DATA_BASE
.equ CTX_LOG_CDMAA, ctx_log_block - MSVDX_FW_DATA_BASE
.assert CTX_VC1_CDMAA >= DATA_ADDR - MSVDX_FW_DATA_BASE, "core-DMA target inside our data"
.assert ctx_log_block + 4 * CTX_LOG_WORDS <= DATA_LIMIT, "core-DMA target inside our data"
; MTX_CDMAC bit 17: MTX RAM -> memory (the save); clear: memory -> MTX RAM.
.equ CDMAC_TO_MEMORY, 0x20000
.equ CTX_MMU_GROUP, 1           ; DMAC PERIPH for a context save or restore (A5)
.equ CTX_FE_MMU_GROUP, 0        ; DMAC PERIPH for MPEG-4's FE save and restore (A4)
; The register log's source (spec A4): a ring of 8-byte entries
; {register offset, value} in VEC RAM between byte offsets 0x440 and 0x6c0,
; walked from VEC_VLR_COMMANDS_BUF_POINTER & 0xffc, at most 160 entries; an
; END_SLICE_PICTURE entry ends it, stores start at the N-th MACROBLOCK_NUMBER.
.equ VEC_VLR_COMMANDS_BUF_POINTER, 0x08d8
.equ VEC_RAM_ADDR, MTX_REG_WINDOW + MSVDX_FW_VLR_BASE
.equ LOG_RING_START, MSVDX_FW_VLR_RING_FLOOR - MSVDX_FW_VLR_BASE
.equ LOG_RING_END, 0x6c0
.equ LOG_WALK_MAX, 160
.equ LOG_REG_END, 0x404
.equ LOG_REG_MB, 0x408
.equ LOG_INDEX_MB, (LOG_REG_MB >> 1) & 0xff
; The log replay's command banks: window 0x400 + 2 x index byte, and 0x600 +
; 2 x index byte for the earlier slice's entries (spec A4, observed; meaning unknown).
.equ REPLAY_BANK0, CMDS_BASE + 0x0400
.equ REPLAY_BANK1, CMDS_BASE + 0x0600

; JOB_CODEC reg: the job's CODEC_MODE, compared with CODEC_VC1 (flags set).
.macro JOB_CODEC reg
    JOB_CODEC_IS \reg, CODEC_VC1
.endm
; BLOCK_TAG reg, tmp: a saved block's first word: this job's tag (JOB_TAG,
; CTRL_CONTEXT_VALID included) and its codec mode from BLOCK_CODEC_SHIFT up.
.equ BLOCK_CODEC_SHIFT, 12
.macro BLOCK_TAG reg, tmp
    JOB_TAG \reg
    GLD  \tmp, msg_buf + RENDER_MODE
    LSR  \tmp, \tmp, #MODE_CODEC_SHIFT
    AND  \tmp, \tmp, #MODE_CODEC_BITS
    LSL  \tmp, \tmp, #BLOCK_CODEC_SHIFT
    ADD  \reg, \reg, \tmp
.endm
; REPLAY_MODE reg: the job's mode with ASYNC_MODE 3, into OPERATING_MODE.
.macro REPLAY_MODE reg
    GLD  \reg, msg_buf + RENDER_MODE
    MOV  D1Ar3, \reg
    LSR  D1Ar3, D1Ar3, #MODE_ASYNC_SHIFT
    AND  D1Ar3, D1Ar3, #3
    LSL  D1Ar3, D1Ar3, #MODE_ASYNC_SHIFT
    SUB  \reg, \reg, D1Ar3
    ADD  \reg, \reg, #MODE_ASYNC_REPLAY << MODE_ASYNC_SHIFT
    CMDW CMDS_OPERATING_MODE, \reg
.endm
; REPLAY_STORE bank: the value D1Ar5 into command window bank + 2 x the index
; byte D1Ar1, once the window has room. The address is computed: bank plus at
; most 0x1fe, inside the command window (named in tools/check-msvdx-fw.py); an
; odd byte would make an unaligned store and fails the job. Uses D0.5, D1Ar1,
; D1Re0.
.macro REPLAY_STORE bank
    TST  D1Ar1, #1
    BNE  ctx_bad_block
    CMD_ROOM D0.5
    LSL  D1Ar1, D1Ar1, #1
    LI   D1Re0, MTX_REG_WINDOW + \bank
    ADD  D1Re0, D1Re0, D1Ar1
    SETD [D1Re0], D1Ar5
.endm
; NEXT_INDEX i, word: the index byte of log position i (a D0 register) into
; D1Ar1, unpacking the bytes word by word in the D1 register word (i counts up
; from 0). Uses D0Re0, D0FrT.
.macro NEXT_INDEX i, word
    TST  \i, #3
    BNE  .Lhave_word\@
    MOV  D0Re0, \i
    LI   D0FrT, ctx_log_block + CTX_LOG_INDEX
    ADD  D0Re0, D0Re0, D0FrT
    GETD \word, [D0Re0]
.Lhave_word\@:
    MOV  D1Ar1, \word
    AND  D1Ar1, D1Ar1, #0xff
    LSR  \word, \word, #8
.endm
; LOG_VALUE i: the value of log position i (a D0 register) into D1Ar5. Uses D0Re0, D0FrT.
.macro LOG_VALUE i
    MOV  D0Re0, \i
    LSL  D0Re0, D0Re0, #2
    LI   D0FrT, ctx_log_block + CTX_LOG_VALUES
    ADD  D0Re0, D0Re0, D0FrT
    GETD D1Ar5, [D0Re0]
.endm

.text
; vdeb_flush_reset: the VDEB flush and reset (spec A4, seven steps), for a
; restore into a new context. Uses D1Ar1, D1Ar3, D1Ar5, D1Re0.
vdeb_flush_reset:
    ; 1. The range-map registers cleared.
    MOV  D1Ar1, #0
    CMDW CMDS_VC1_LUMA_RANGE_BASE, D1Ar1
    CMDW CMDS_VC1_CHROMA_RANGE_BASE, D1Ar1
    CMDW CMDS_VC1_RANGE_FLAGS, D1Ar1
    ; 2. The job's mode with CODEC_MODE 1 and ASYNC_MODE 2: both fields taken
    ; off from the value's own bits (exact: no borrow), then the forced values
    ; added (no carry).
    GLD  D1Ar1, msg_buf + RENDER_MODE
    MOV  D1Ar3, D1Ar1
    LSR  D1Ar3, D1Ar3, #MODE_CODEC_SHIFT
    AND  D1Ar3, D1Ar3, #MODE_CODEC_BITS
    LSL  D1Ar3, D1Ar3, #MODE_CODEC_SHIFT
    SUB  D1Ar1, D1Ar1, D1Ar3
    MOV  D1Ar3, D1Ar1
    LSR  D1Ar3, D1Ar3, #MODE_ASYNC_SHIFT
    AND  D1Ar3, D1Ar3, #3
    LSL  D1Ar3, D1Ar3, #MODE_ASYNC_SHIFT
    SUB  D1Ar1, D1Ar1, D1Ar3
    MOVT D1Ar3, #(FLUSH_MODE_CODEC << MODE_CODEC_SHIFT) >> 16
    ADD  D1Ar1, D1Ar1, D1Ar3
    ADD  D1Ar1, D1Ar1, #FLUSH_MODE_ASYNC << MODE_ASYNC_SHIFT
    CMDW CMDS_OPERATING_MODE, D1Ar1
    ; 3. SLICE_PARAMS and window offset 0x600.
    MOV  D1Ar1, #FLUSH_SLICE_PARAMS
    CMDW CMDS_SLICE_PARAMS, D1Ar1
    CMDW CMDS_FLUSH_EXTRA, D1Ar1
    ; 4. MACROBLOCK_NUMBER 0, 1, 2.
    MOV  D1Ar1, #0
    CMDW CMDS_MACROBLOCK_NUMBER, D1Ar1
    MOV  D1Ar1, #1
    CMDW CMDS_MACROBLOCK_NUMBER, D1Ar1
    MOV  D1Ar1, #2
    CMDW CMDS_MACROBLOCK_NUMBER, D1Ar1
    ; 5. END_SLICE_PICTURE 0, then 2.
    MOV  D1Ar1, #0
    CMDW CMDS_END_SLICE_PICTURE, D1Ar1
    MOV  D1Ar1, #END_SLICE_PICTURE_FLUSH
    CMDW CMDS_END_SLICE_PICTURE, D1Ar1
    ; 6. Slice done and flush done both set (bounded), then both cleared.
    LI   D1Ar3, EVENT_POLLS
.Lfr_wait:
    REGR D1Re0, MSVDX_INTERRUPT_STATUS
    MOV  D1Ar1, D1Re0
    LSR  D1Ar1, D1Ar1, #EV_VDEB_SHIFT + 1
    AND  D1Ar1, D1Ar1, #3
    CMP  D1Ar1, #3
    BEQ  .Lfr_done
    SUB  D1Ar3, D1Ar3, #1
    CMP  D1Ar3, #0
    BNE  .Lfr_wait
    WAIT_FAIL MSVDX_INTERRUPT_STATUS, WAIT_SITE_VDEB_FLUSH
    B    slice_fail
.Lfr_done:
    LI   D1Ar1, EV_SLICE_DONE | EV_FLUSH_DONE
    REGW MSVDX_INTERRUPT_CLEAR, D1Ar1
    ; 7. The range-map registers from the job's HEADER_VC1 words: the Y word
    ; to the luma base and the flags, the UV word to the chroma base.
    GLD  D1Ar1, job_range_y
    CMDW CMDS_VC1_LUMA_RANGE_BASE, D1Ar1
    CMDW CMDS_VC1_RANGE_FLAGS, D1Ar1
    GLD  D1Ar1, job_range_uv
    CMDW CMDS_VC1_CHROMA_RANGE_BASE, D1Ar1
    MOV  PC, DMA_LINK

; ctx_save: slice done of a sync job that is not LAST_SLICE and whose front
; end has not reached the picture's last macroblock (slice.s step 7). The VDEB
; flush first, then the block, then its transfer to the save VA; the flush
; done (bit 19) then ends the job (slice.s step 8).
ctx_save:
    ; The next job (spec A4): a RENDER of this context already
    ; queued means no save; another context, a DEBLOCK or nothing queued saves.
    CALLR D1.7, ctx_next_same
    CMP  D1Ar1, #0
    BNE  slice_ok
    GLD  D1Ar1, job_header
    MOV  D1Re0, #CTRL_E_NO_HEADER
    CMP  D1Ar1, #0
    BEQ  slice_fail
    MOV  D1Ar1, #END_SLICE_PICTURE_FLUSH
    CMDW CMDS_END_SLICE_PICTURE, D1Ar1
    GLD  D1Ar1, slice_state
    OR   D1Ar1, D1Ar1, #ST_SAVED
    GST  slice_state, D1Ar1
    JOB_CODEC D1Ar1
    BNE  .Lsave_log
    ; VC-1: the tag, the HEADER parameter, the reached macroblock.
    BLOCK_TAG D1Ar1, D1Ar3
    GST  ctx_vc1_block, D1Ar1
    GLD  D1Ar1, job_param
    GST  ctx_vc1_block + 4, D1Ar1
    GLD  D1Ar1, slice_reached_mb
    GST  ctx_vc1_block + 8, D1Ar1
    LI   D0Ar4, CTX_VC1_CDMAA
    LI   D0.5, CDMAC_ENABLE | CDMAC_TO_MEMORY | CTX_VC1_WORDS
    B    .Lsave_dma
.Lsave_log:
    ; The start gate in D1Ar3: MACROBLOCK_NUMBER entries still to pass before
    ; storing starts; 2, 1 with MBAFF, one less when the front end ended on
    ; the job's first macroblock.
    MOV  D1Ar3, #2
    GLD  D1Ar1, msg_buf + RENDER_FLAGS
    TST  D1Ar1, #MSVDX_RENDER_FLAG_H264_MBAFF
    BEQ  .Lgate_mbaff
    MOV  D1Ar3, #1
.Lgate_mbaff:
    GLD  D1Ar1, msg_buf + RENDER_FIRST_MB
    FIELD D1Ar1, D1Ar1, 15, 0
    GLD  D1Ar5, slice_reached_mb
    CMP  D1Ar1, D1Ar5
    BNE  .Lgate_first
    SUB  D1Ar3, D1Ar3, #1
.Lgate_first:
    ; The walk: D0Ar6 the entry, D0Ar4 entries left, D0Ar2 pairs stored,
    ; D0.5 the next index word, D1.6 the index bytes being packed (the newest
    ; in bits 31:24), D1.7 how many.
    REGR D0Ar6, VEC_VLR_COMMANDS_BUF_POINTER
    AND  D0Ar6, D0Ar6, #0xffc
    LI   D0Re0, VEC_RAM_ADDR
    ADD  D0Ar6, D0Ar6, D0Re0
    LI   D0.6, VEC_RAM_ADDR + LOG_RING_END
    LI   D0.7, VEC_RAM_ADDR + LOG_RING_START
    MOV  D0Ar4, #LOG_WALK_MAX
    MOV  D0Ar2, #0
    LI   D0.5, ctx_log_block + CTX_LOG_INDEX
    MOV  D1.6, #0
    MOV  D1.7, #0
.Lwalk:
    ; An entry address outside [LOG_RING_START, LOG_RING_END) wraps to the
    ; ring start: the start pointer is 4-byte granular and may lie anywhere,
    ; so the walk need not meet the ring end exactly.
    CMP  D0Ar6, D0.6
    BHS  .Lwalk_wrap
    CMP  D0Ar6, D0.7
    BHS  .Lwalk_in
.Lwalk_wrap:
    MOV  D0Ar6, D0.7
.Lwalk_in:
    GETD D1Ar1, [D0Ar6]
    CMP  D1Ar1, #LOG_REG_END
    BEQ  .Lwalk_end
    CMP  D1Ar1, #LOG_REG_MB
    BNE  .Lwalk_gate
    CMP  D1Ar3, #0
    BEQ  .Lwalk_gate
    SUB  D1Ar3, D1Ar3, #1
.Lwalk_gate:
    CMP  D1Ar3, #0
    BNE  .Lwalk_next
    CMP  D0Ar2, #CTX_LOG_PAIRS
    BHS  .Lwalk_next
    GETD D1Ar5, [D0Ar6+#4]
    MOV  D0Re0, D0Ar2
    LSL  D0Re0, D0Re0, #2
    LI   D0FrT, ctx_log_block + CTX_LOG_VALUES
    ADD  D0Re0, D0Re0, D0FrT
    SETD [D0Re0], D1Ar5
    LSR  D1Ar1, D1Ar1, #1           ; index byte = offset >> 1, low 8 bits
    AND  D1Ar1, D1Ar1, #0xff
    LSL  D1Ar1, D1Ar1, #24
    LSR  D1.6, D1.6, #8
    ADD  D1.6, D1.6, D1Ar1
    ADD  D1.7, D1.7, #1
    ADD  D0Ar2, D0Ar2, #1
    CMP  D1.7, #4
    BNE  .Lwalk_next
    MOV  D0Re0, D0.5
    SETD [D0Re0], D1.6
    ADD  D0.5, D0.5, #4
    MOV  D1.7, #0
.Lwalk_next:
    ADD  D0Ar6, D0Ar6, #8
    SUB  D0Ar4, D0Ar4, #1
    CMP  D0Ar4, #0
    BNE  .Lwalk
.Lwalk_end:
    CMP  D1.7, #0                   ; a part-filled index word: bytes down into place
    BEQ  .Lwalk_count
.Lwalk_pad:
    LSR  D1.6, D1.6, #8
    ADD  D1.7, D1.7, #1
    CMP  D1.7, #4
    BNE  .Lwalk_pad
    MOV  D0Re0, D0.5
    SETD [D0Re0], D1.6
.Lwalk_count:
    GST  ctx_log_block + 4, D0Ar2
    BLOCK_TAG D1Ar1, D1Ar3
    GST  ctx_log_block, D1Ar1       ; the tag last
    LI   D0Ar4, CTX_LOG_CDMAA
    LI   D0.5, CDMAC_ENABLE | CDMAC_TO_MEMORY | CTX_LOG_WORDS
.Lsave_dma:
    GLD  D0FrT, job_save_va
    CALLR D1.6, ctx_dma
    B    slice_wait

; ctx_restore: a restore-point token came back for a job that needs a restore
; (slice.s; its first four words are read). The block is loaded when it is not
; this context's, then replayed; then the token's last word is popped and the
; front end started (slice.s .Lrestore_done).
ctx_restore:
    GLD  D1Ar1, job_header
    MOV  D1Re0, #CTRL_E_NO_HEADER
    CMP  D1Ar1, #0
    BEQ  slice_fail
    JOB_CODEC D1Ar1
    BNE  .Lrestore_log
    LI   D0Ar6, ctx_vc1_block
    LI   D0Ar4, CTX_VC1_CDMAA
    LI   D0.5, CDMAC_ENABLE | CTX_VC1_WORDS
    CALLR D1.7, ctx_block
    CALLR D1.7, ctx_new_context
    ; VC-1 replay (spec A4).
    REPLAY_MODE D1Ar1
    GLD  D1Ar1, ctx_vc1_block + 4
    CMDW CMDS_SLICE_PARAMS, D1Ar1
    GLD  D1Ar1, ctx_vc1_block + 8
    CMDW CMDS_MACROBLOCK_NUMBER, D1Ar1
    B    .Lreplay_end
.Lrestore_log:
    LI   D0Ar6, ctx_log_block
    LI   D0Ar4, CTX_LOG_CDMAA
    LI   D0.5, CDMAC_ENABLE | CTX_LOG_WORDS
    CALLR D1.7, ctx_block
    GLD  D0Ar4, ctx_log_block + 4   ; the pair count
    CMP  D0Ar4, #0
    BEQ  .Lrestore_pop              ; an empty log: only the pop
    CMP  D0Ar4, #CTX_LOG_PAIRS
    BHI  ctx_bad_block
    CALLR D1.7, ctx_new_context
    REPLAY_MODE D1Ar1
    ; The pairs in log order: D0Ar2 the position, D1.6 its index bytes, D1.7
    ; the MACROBLOCK_NUMBER entries seen.
    MOV  D0Ar2, #0
    MOV  D1.7, #0
.Lreplay_pair:
    CMP  D0Ar2, D0Ar4
    BHS  .Lreplay_end
    NEXT_INDEX D0Ar2, D1.6
    CMP  D1Ar1, #LOG_INDEX_MB
    BNE  .Lreplay_value
    ADD  D1.7, D1.7, #1
    CMP  D1.7, #2
    BNE  .Lreplay_value
    CMP  D0Ar2, #2
    BLO  .Lreplay_value
    ; The second MACROBLOCK_NUMBER entry at position i >= 2: entries 0..i-2
    ; again, to the second bank (spec A4, observed; meaning unknown), then on.
    GST  ctx_scratch, D1Ar1
    MOV  D0.6, #0
.Lbank_pair:
    MOV  D0Re0, D0.6
    ADD  D0Re0, D0Re0, #1
    CMP  D0Re0, D0Ar2
    BHS  .Lbank_end
    NEXT_INDEX D0.6, D1Ar3
    LOG_VALUE D0.6
    REPLAY_STORE REPLAY_BANK1
    ADD  D0.6, D0.6, #1
    B    .Lbank_pair
.Lbank_end:
    GLD  D1Ar1, ctx_scratch
.Lreplay_value:
    LOG_VALUE D0Ar2
    REPLAY_STORE REPLAY_BANK0
    ADD  D0Ar2, D0Ar2, #1
    B    .Lreplay_pair
.Lreplay_end:
    ; Both replays end alike: END_SLICE_PICTURE 0, the job's mode, its
    ; HEADER parameter.
    MOV  D1Ar1, #0
    CMDW CMDS_END_SLICE_PICTURE, D1Ar1
    GLD  D1Ar1, msg_buf + RENDER_MODE
    CMDW CMDS_OPERATING_MODE, D1Ar1
    GLD  D1Ar1, job_param
    CMDW CMDS_SLICE_PARAMS, D1Ar1
.Lrestore_pop:
    RENDEC_POP D1Ar1                ; the token's last word, discarded
    B    slice_restored

; ctx_bad_block: a loaded block that cannot be this context's state (a count
; over 80, an odd index byte).
ctx_bad_block:
    MOV  D1Re0, #CTRL_E_RESTORE
    B    slice_fail

; ctx_block (CALLR D1.7): the block at D0Ar6 is this context's. In the
; previous job's context, a block in MTX RAM with this job's BLOCK_TAG is that
; job's save; otherwise it is loaded from the restore VA (CDMAA D0Ar4, CDMAC
; D0.5). The host gives a context a new tag at every change of context and
; after a reload, so a loaded block's tag is an earlier one: the restore VA (the
; context's own state page) identifies it, and the rest of its first word must
; be a save of this job's codec (CTRL_CONTEXT_VALID and the codec; a page never
; saved holds 0, a slot the client reused for another codec holds that codec's
; block: either fails the job). Uses D1Ar1, D1Ar3, D1Ar5.
ctx_block:
    GLD  D1Ar1, ctrl_new_context
    CMP  D1Ar1, #0
    BNE  .Lblock_load
    GETD D1Ar1, [D0Ar6]
    BLOCK_TAG D1Ar3, D1Ar5
    CMP  D1Ar1, D1Ar3
    BEQ  .Lblock_ok
.Lblock_load:
    GLD  D0FrT, job_restore_va
    CALLR D1.6, ctx_dma
    GETD D1Ar1, [D0Ar6]
    LSR  D1Ar1, D1Ar1, #8
    BLOCK_TAG D1Ar3, D1Ar5
    LSR  D1Ar3, D1Ar3, #8
    CMP  D1Ar1, D1Ar3
    MOV  D1Re0, #CTRL_E_RESTORE
    BNE  slice_fail
.Lblock_ok:
    MOV  PC, D1.7

; ctx_new_context (CALLR D1.7): the VDEB flush-and-reset when this job's
; context is new (spec A4 replay step 1).
ctx_new_context:
    GLD  D1Ar1, ctrl_new_context
    CMP  D1Ar1, #0
    BEQ  .Lsame
    DCALL vdeb_flush_reset
.Lsame:
    MOV  PC, D1.7

; ctx_dma (CALLR D1.6): one block between MTX RAM and memory through channel 0
; (spec A4): channel 0 idle, CDMAA <- D0Ar4, CDMAC <- D0.5, then
; channel 0 on the list at byte VA D0FrT, MMU group 1, DMAC_CH0_SELECT clear,
; waited for. A timeout fails the job.
ctx_dma:
    MOV  D0Ar2, #0
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  slice_fail
    REGW MTX_CDMAA, D0Ar4
    REGW MTX_CDMAC, D0.5
    MOV  D1Ar3, #CTX_MMU_GROUP
    MOV  D1Re0, #0
    DCALL dma_start
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  slice_fail
    MOV  PC, D1.6

; ctx_next_same (CALLR D1.7): D1Ar1 = 1 when the first unread message of the
; to-MTX ring is a RENDER with this job's context tag, else 0 (empty, another
; context, a DEBLOCK or any other message). The message stays in the ring:
; this reads the ring, it never moves the read index. Uses D0Re0, D0Ar2,
; D0Ar4, D1Ar3, D1Ar5.
ctx_next_same:
    MOV  D1Ar1, #0
    GLD  D0Ar2, tomtx_rd
    REGR D0Ar4, COMMS_TO_MTX_WRT
    CMP  D0Ar2, D0Ar4
    BEQ  .Lnext_done                ; empty: idle
    MOV  D0Re0, D0Ar2
    LSL  D0Re0, D0Re0, #2
    LI   D0Ar2, MTX_REG_WINDOW + TO_MTX_RING
    ADD  D0Re0, D0Re0, D0Ar2
    GETD D1Ar3, [D0Re0]
    TST  D1Ar3, #ENV_ID_MASK
    BNE  .Lnext_word
    CMP  D0Ar4, #0                  ; padding: the next message starts at word 0
    BEQ  .Lnext_done
    MOV  D0Re0, D0Ar2
    GETD D1Ar3, [D0Re0]
.Lnext_word:
    AND  D1Ar3, D1Ar3, #ENV_ID_MASK
    CMP  D1Ar3, #MSVDX_RENDER_ID << ENV_ID_SHIFT
    BNE  .Lnext_done                ; a DEBLOCK or another message: save
    GETD D1Ar3, [D0Re0+#RENDER_CONTEXT]
    AND  D1Ar3, D1Ar3, #RENDER_CONTEXT_MASK
    OR   D1Ar3, D1Ar3, #CTRL_CONTEXT_VALID
    JOB_TAG D1Ar5
    CMP  D1Ar3, D1Ar5
    BNE  .Lnext_done
    MOV  D1Ar1, #1
.Lnext_done:
    MOV  PC, D1.7

; ctx_fe_save (CALLR D1.7): MPEG-4's front-end state to the save VA at its FE
; end of slice: channel 0 on the HEADER's save list (its descriptors target
; the MSVDX registers, peripheral 0x2000; no core DMA, so DMAC_CH0_SELECT set),
; MMU group 0, as intel (spec A4), waited for. Without a HEADER, or on
; a timeout, the job fails. All four directory bases hold the job's directory.
ctx_fe_save:
    GLD  D1Ar1, job_header
    MOV  D1Re0, #CTRL_E_NO_HEADER
    CMP  D1Ar1, #0
    BEQ  slice_fail
    GLD  D0FrT, job_save_va
    CALLR D1.6, ctx_fe_dma
    CMP  D1Re0, #DMA_OK
    BNE  slice_fail
    MOV  PC, D1.7

; ctx_fe_restore (CALLR D1.6, from HEADER in ctrl_run): the same from the
; restore VA; a timeout refuses the job (ctrl_fail, as the stream's DMA).
ctx_fe_restore:
    MOV  D1.7, D1.6
    GLD  D0FrT, job_restore_va
    CALLR D1.6, ctx_fe_dma
    CMP  D1Re0, #DMA_OK
    BNE  ctrl_fail
    MOV  PC, D1.7

; ctx_fe_dma (CALLR D1.6): channel 0 idle, then on the list at byte VA D0FrT,
; MMU group 0, DMAC_CH0_SELECT set, waited for; D1Re0 = DMA_OK or the timeout.
ctx_fe_dma:
    MOV  D0Ar2, #0
    DCALL dma_wait
    CMP  D1Re0, #DMA_OK
    BNE  .Lfe_dma_done
    MOV  D1Ar3, #CTX_FE_MMU_GROUP
    MOV  D1Re0, #1
    DCALL dma_start
    DCALL dma_wait
.Lfe_dma_done:
    MOV  PC, D1.6
