; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; The to-MTX ring (spec A2): the host writes envelope words, then its write
; index, then kicks the MTX. The firmware owns the read index; its source of
; truth is tomtx_rd in data RAM, COMMS_TO_MTX_RD is the copy the host reads.

.text
; ring_wait: report whether the to-MTX ring holds a message.
; out: D1Re0 = 1 when it does; 0 after sleeping until the next host kick.
; The ring indices are the truth and kicks are hints: the index is read before
; every sleep, a kick that arrived during a job is still counted (the next sleep
; returns at once), and a surplus kick costs one empty pass. While the ring is
; empty the FW status says idle. The sleep is a wait on the host, which kicks
; after every write index it publishes.
; Overlap resolve point (e) (spec A6): an empty ring
; with a slice pending is not idle (the host gates clocks on HW_IDLE), so the
; pending slice finishes first; a failed resolve is fatal (ovl_fatal).
ring_wait:
    GLD  D0Re0, tomtx_rd
    REGR D0Ar2, COMMS_TO_MTX_WRT
    CMP  D0Re0, D0Ar2
    BNE  .Lready
    DCALL prev_resolve
    CMP  D1Re0, #CTRL_OK
    BNE  ovl_fatal
    MOV  D0Ar4, #MSVDX_FW_STATUS_HW_IDLE
    REGW COMMS_FW_STATUS, D0Ar4
    MOV  D0Ar6, TXSTATI         ; sleep until a kick; takes one from the count
    MOV  D1Re0, #0
    RET
.Lready:
    MOV  D1Re0, #1
    RET

; COPY_ENV_WORD n: msg_buf word n = ring word at D0Re0 + 4 n.
.macro COPY_ENV_WORD n
    GETD D1Ar1, [D0Re0+#4 * (\n)]
    GST  msg_buf + 4 * (\n), D1Ar1
.endm

; ring_take: consume the envelope at the read index into msg_buf.
; out: D1Re0 = its message ID << ENV_ID_SHIFT, or 0 for a padding envelope
; (the read index wraps to 0). An envelope the host's ring planner cannot have
; written (size outside 4..32 bytes, not whole words, or past the ring end)
; means the ring state is unknown: fw_panic.
ring_take:
    GLD  D0Ar2, tomtx_rd
    MOV  D0Re0, D0Ar2           ; D0Re0 = MTX address of ring word rd
    LSL  D0Re0, D0Re0, #2
    LI   D0Ar6, MTX_REG_WINDOW + TO_MTX_RING
    ADD  D0Re0, D0Re0, D0Ar6
    GETD D0Ar4, [D0Re0]         ; word 0
    TST  D0Ar4, #ENV_ID_MASK
    BEQ  .Lpadding
    MOV  D0FrT, D0Ar4           ; D0FrT = size in bytes
    AND  D0FrT, D0FrT, #ENV_SIZE_MASK
    CMP  D0FrT, #ENV_MIN_BYTES
    BLO  fw_panic
    CMP  D0FrT, #MSVDX_MAX_ENVELOPE_BYTES
    BHI  fw_panic
    TST  D0FrT, #3
    BNE  fw_panic
    LSR  D0FrT, D0FrT, #2       ; D0FrT = the read index after this envelope
    ADD  D0FrT, D0FrT, D0Ar2
    CMP  D0FrT, #TO_MTX_WORDS
    BHI  fw_panic
    ; Work is taken: not idle any more, before the read index moves.
    MOV  D1Ar5, #0
    REGW COMMS_FW_STATUS, D1Ar5
    ; Copy a whole envelope's worth; words past this envelope are never used
    ; (handlers check the size) and stay inside the ring or the comms words.
    COPY_ENV_WORD 0
    COPY_ENV_WORD 1
    COPY_ENV_WORD 2
    COPY_ENV_WORD 3
    COPY_ENV_WORD 4
    COPY_ENV_WORD 5
    COPY_ENV_WORD 6
    COPY_ENV_WORD 7
.assert ENV_MAX_WORDS == 8, "COPY_ENV_WORD list must cover the largest envelope"
    CMP  D0FrT, #TO_MTX_WORDS
    BNE  .Lpublish
    MOV  D0FrT, #0
.Lpublish:
    GST  tomtx_rd, D0FrT
    REGW COMMS_TO_MTX_RD, D0FrT
    GLD  D1Re0, msg_buf
    AND  D1Re0, D1Re0, #ENV_ID_MASK
    RET
.Lpadding:
    ; Padding fills the ring up to its end: the next envelope starts at word 0.
    MOV  D0Ar2, #0
    GST  tomtx_rd, D0Ar2
    REGW COMMS_TO_MTX_RD, D0Ar2
    MOV  D1Re0, #0
    RET
