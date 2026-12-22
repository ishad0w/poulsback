; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; Reset entry and boot handshake (spec A1). Before starting the MTX the host has
; programmed the MMU, RENDEC and the comms words it owns; boot writes only the
; comms words the firmware owns and finishes with the signature.

.text
; reset: the host starts the MTX here (MSVDX_FW_CODE_BASE).
reset:
    LI   GLOBALS, DATA_ADDR
    LI   REGS, MTX_REG_WINDOW + REG_BIAS
    LI   SP, stack_base
    ; Ring indices the firmware owns start at zero, in data RAM and in the comms copy.
    MOV  D0Re0, #0
    GST  tomtx_rd, D0Re0
    GST  tohost_wr, D0Re0
    REGW COMMS_TO_MTX_RD, D0Re0
    REGW COMMS_TO_HOST_WRT, D0Re0
    ; The VEC local-RAM layout, once per boot, in Intel's order
    ; (spec A1): the VLR command store 0x440..0x6bf (80 entries of
    ; 8 B, the ring context.s walks), the bitplane area from 0x6c0 and the
    ; circular buffer from 0x740; then VEC_CONTROL and the VDMC residual
    ; control. Without them the store, bitplane and buffer run on reset values.
    ; The CMD_FAILED variant (fault-injection test image) touches no decode hardware.
.if RENDER_STUB_REPLY != MSVDX_FAILED_ID
    MOV  D0Re0, #0
    REGW VDMC_RESIDUAL_DIRECT_INSERT_CONTROL, D0Re0
    MOV  D0Re0, #VLR_CIRC_BUFF_BASE
    REGW VEC_CIRC_BUFF_BASE_ADDR, D0Re0
    MOV  D0Re0, #VLR_SGM_BITPLANE_BASE
    REGW VEC_SGM_BITPLANE_BASE_ADDR, D0Re0
    MOV  D0Re0, #VLR_COMMANDS_STORE_BASE
    REGW VEC_VLR_COMMANDS_STORE, D0Re0
    MOV  D0Re0, #VLR_COMMANDS_ENTRIES
    REGW VEC_VLR_COMMANDS_NUM, D0Re0
    MOV  D0Re0, #VEC_CONTROL_AFTER_CODEC_CHANGE
    REGW VEC_CONTROL, D0Re0
.endif
    ; Every interrupt status bit cleared, as Intel's init does (spec A6
    ; "Events"): event bits still latched from the previous decode (a
    ; reload) must not reach the slice engine as this job's.
    LI   D0Re0, 0xffffffff
    REGW MSVDX_INTERRUPT_CLEAR, D0Re0
    ; Nothing is queued and no job runs.
    MOV  D0Re0, #MSVDX_FW_STATUS_HW_IDLE
    REGW COMMS_FW_STATUS, D0Re0
    ; Ring geometry in words; the host reads it only once the signature is there.
    MOV  D0Re0, #TO_HOST_WORDS
    REGW COMMS_TO_HOST_SIZE, D0Re0
    MOV  D0Re0, #TO_MTX_WORDS
    REGW COMMS_TO_MTX_SIZE, D0Re0
    ; Run at interrupt level from here on, where the kick count can be waited
    ; for (TXSTATI and TXMASKI are interrupt-level registers). RTH only toggles
    ; the level flag; the MTX leaves our host's reset at background level
    ; (spec A1; the ISTAT check below confirms it at each load), so one RTH lands at
    ; interrupt level. RTH waits for outstanding reads: it follows stores here.
    ; Another reset state stops before the signature, so the host's boot wait
    ; fails loudly instead of the kick wait running at background level.
    RTH
    MOV  D0Re0, TXSTATUS
    LSR  D0Re0, D0Re0, #TXSTATUS_ISTAT_SHIFT
    TST  D0Re0, #1
    BEQ  fw_halt
    MOV  D0Re0, TXMASKI
    OR   D0Re0, D0Re0, #TRIGGER_KICK
    MOV  TXMASKI, D0Re0
    ; The signature goes last: it tells the host every word above is valid.
    LI   D0Re0, MSVDX_FW_SIGNATURE
    REGW COMMS_SIGNATURE, D0Re0
    B    main_loop
.assert reset == MSVDX_FW_CODE_BASE, "reset must be the first text instruction"
