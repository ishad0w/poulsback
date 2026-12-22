; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; The to-host ring (spec A2, A8) and the panic path (A7). The firmware owns the
; write index; its source of truth is tohost_wr in data RAM.

.text
; reply_send: publish the first D0Ar4 words of reply_buf.
; in: D0Ar4 = reply words (1..REPLY_WORDS), D0FrT = 1 to interrupt the host after.
; It waits while the ring lacks room (never overwriting words the host has not
; read: a wait on the host, not on hardware), writes the words with per-word
; wrap (the host's reader wraps per word, so no padding is needed), then moves
; the write index once.
; Safety rule S1(c): the ring store below is one of the image's register
; stores with a computed address. That address derives only from tohost_wr, which this
; routine alone writes and keeps below TO_HOST_WORDS, so it stays in the ring.
reply_send:
    GLD  D0Ar2, tohost_wr
.Lroom:
    REGR D0Re0, COMMS_TO_HOST_RD
    CMP  D0Re0, D0Ar2           ; free = rd - wr - 1, modulo the ring size
    BHI  .Lahead
    ADD  D0Re0, D0Re0, #TO_HOST_WORDS
.Lahead:
    SUB  D0Re0, D0Re0, D0Ar2
    SUB  D0Re0, D0Re0, #1
    CMP  D0Re0, D0Ar4
    BLO  .Lroom
    LI   D1Ar5, reply_buf
    LI   D0.5, MTX_REG_WINDOW + TO_HOST_RING
.Lword:
    MOV  D0Ar6, D0Ar2
    LSL  D0Ar6, D0Ar6, #2
    ADD  D0Ar6, D0Ar6, D0.5
    GETD D1Re0, [D1Ar5]
    SETD [D0Ar6], D1Re0
    ADD  D1Ar5, D1Ar5, #4
    ADD  D0Ar2, D0Ar2, #1
    CMP  D0Ar2, #TO_HOST_WORDS
    BNE  .Lnext
    MOV  D0Ar2, #0
.Lnext:
    SUB  D0Ar4, D0Ar4, #1
    CMP  D0Ar4, #0
    BNE  .Lword
    GST  tohost_wr, D0Ar2
    REGW COMMS_TO_HOST_WRT, D0Ar2
    ; The message counter counts replies written (spec A2); the host
    ; reads it only for its job-timeout line (cnt=).
    REGR D0Ar6, COMMS_MSG_COUNTER
    ADD  D0Ar6, D0Ar6, #1
    REGW COMMS_MSG_COUNTER, D0Ar6
    CMP  D0FrT, #0
    BEQ  .Ldone
    HOST_IRQ
.Ldone:
    RET

; fw_panic: the to-MTX ring holds what no host could have written. Report
; HW_PANIC once, then stop taking messages until the host reloads the firmware.
fw_panic:
    REGR D0Re0, MSVDX_INTERRUPT_STATUS  ; status: as CMD_FAILED (A8)
    GST  reply_buf + REPLY_STATUS, D0Re0
    MOV  D0Re0, #0
    GST  ctrl_fail_info, D0Re0
; fw_fatal: HW_PANIC with the status word reply_buf holds (the CMD_FAILED just
; sent: spec A6, the same status), then park.
fw_fatal:
    LI   D0Re0, PANIC_HEAD
    GST  reply_buf, D0Re0
    GLD  D0Re0, ctrl_fail_info  ; poulsback: why the job failed (ctrl_fail), else 0
    GST  reply_buf + REPLY_FENCE, D0Re0
    MOV  D0Ar4, #REPLY_WORDS
    MOV  D0FrT, #1
    CALL reply_send
; fw_halt: terminal; the host's reset path restarts the MTX.
fw_halt:
    B    fw_halt
