; SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
; SPDX-License-Identifier: MIT
;
; The firmware's contract with the host driver. Register offsets, message IDs,
; flags and window limits are imported from the driver's own headers, so the
; firmware and the driver share one table of names.

.cdefs "../poulsback_msvdx_regs.h"          ; MSVDX_* registers, MSVDX_COMMS_*(base)
.cdefs "../../../src/video/msvdx_proto.h"   ; message IDs and sizes, render flags
.cdefs "../../../src/video/msvdx_firmware.h" ; code/data bases, signature, ring limits
.cdefs "../../../src/video/msvdx_cmd.h"     ; control-stream opcodes, segment limit

; --- MTX address spaces -------------------------------------------------------
; MSVDX register R appears to the MTX at MTX_REG_WINDOW + R.
.equ MTX_REG_WINDOW, 0x04800000
; REGS points REG_BIAS bytes into that window, so the signed word offsets of a
; memory instruction (-0x2000..+0x1ffc) reach every register 0x0000..0x3ffc.
.equ REG_BIAS, 0x2000
; Our data image and stack stay inside the data RAM window the host already
; loads on both chips (until per-chip bank sizes are recorded).
.equ DATA_ADDR, MSVDX_FW_DATA_BASE + 0x2c00
.equ DATA_LIMIT, MSVDX_FW_DATA_BASE + 0x3c28
.data_base DATA_ADDR

; --- Comms words (host MMIO offsets) --------------------------------------------
; COMMS_BASE is the signature word; the driver's MSVDX_COMMS_*() place the rest.
.equ COMMS_BASE, 0x2fe0
.equ COMMS_FW_STATUS, MSVDX_COMMS_FW_STATUS(COMMS_BASE)      ; poulsback: bit 0 idle
.equ COMMS_MSG_COUNTER, MSVDX_COMMS_MSG_COUNTER(COMMS_BASE)  ; poulsback: replies written
.equ COMMS_SCRATCH, MSVDX_COMMS_SCRATCH(COMMS_BASE)          ; poulsback: ovl_early's copy (A6 overlap)
.equ COMMS_SIGNATURE, MSVDX_COMMS_SIGNATURE(COMMS_BASE)      ; poulsback: written last at boot
.equ COMMS_TO_HOST_SIZE, MSVDX_COMMS_TO_HOST_SIZE(COMMS_BASE) ; poulsback: to-host ring words
.equ COMMS_TO_HOST_RD, MSVDX_COMMS_TO_HOST_RD(COMMS_BASE)    ; host's
.equ COMMS_TO_HOST_WRT, MSVDX_COMMS_TO_HOST_WRT(COMMS_BASE)  ; poulsback
.equ COMMS_TO_MTX_SIZE, MSVDX_COMMS_TO_MTX_SIZE(COMMS_BASE)  ; poulsback: to-MTX ring words
.equ COMMS_TO_MTX_RD, MSVDX_COMMS_TO_MTX_RD(COMMS_BASE)      ; poulsback
.equ COMMS_TO_MTX_WRT, MSVDX_COMMS_TO_MTX_WRT(COMMS_BASE)    ; host's

; --- Rings ------------------------------------------------------------------------
; The sizes the host qualified with. Both rings sit directly below the FW status
; word: the to-MTX ring first, the to-host ring below it (msvdx_fw_resolve_rings).
.equ TO_MTX_WORDS, 194
.equ TO_HOST_WORDS, 97
.equ TO_MTX_RING, COMMS_FW_STATUS - 4 * TO_MTX_WORDS
.equ TO_HOST_RING, TO_MTX_RING - 4 * TO_HOST_WORDS
.assert TO_HOST_RING >= MSVDX_FW_VLR_RING_FLOOR, "rings overlap the VLR area"
.assert TO_MTX_WORDS >= MSVDX_FW_RING_MIN_WORDS && TO_MTX_WORDS <= MSVDX_FW_RING_MAX_WORDS, "to-MTX ring size"
.assert TO_HOST_WORDS >= MSVDX_FW_RING_MIN_WORDS && TO_HOST_WORDS <= MSVDX_FW_RING_MAX_WORDS, "to-host ring size"

; --- Envelopes (docs/internals/video/protocol.md) ---------------------------------------------
; Word 0: byte 0 = envelope bytes, byte 1 = message ID, bytes 2-3 = header halfword.
.equ ENV_SIZE_MASK, 0x00ff
.equ ENV_ID_MASK, 0xff00
.equ ENV_ID_SHIFT, 8
.equ ENV_HEADER_SHIFT, 16
.equ ENV_MIN_BYTES, 4
.equ ENV_MAX_WORDS, MSVDX_MAX_ENVELOPE_BYTES / 4
; RENDER: the header halfword holds the control-stream bytes (low 12 bits); the
; page directory at byte 4 (bit 0 = invalidate request), the context tag at byte
; 12 (low 8 bits), the fence at byte 16, the operating mode at byte 20, the flags
; word at byte 28.
.equ RENDER_CTRL_BYTES_BITS, 12
.equ RENDER_PTD, 4
.equ RENDER_LLDMA, 8           ; byte VA of the control-allocation descriptor
.equ RENDER_CONTEXT, 12
.equ RENDER_CONTEXT_MASK, 0xff
.equ RENDER_FENCE, 16
.equ RENDER_MODE, 20
.equ RENDER_FLAGS, 28
.equ RENDER_LAST_MB, 26        ; halfword: the slice's last macroblock (A4)
; COMPLETED, CMD_FAILED and HW_PANIC replies: 12 bytes, the fence at byte 4 and
; a status word at byte 8 (COMPLETED flags, or an interrupt status snapshot).
.equ REPLY_WORDS, 3
.equ REPLY_FENCE, 4
.equ REPLY_STATUS, 8
.equ COMPLETED_HEAD, 4 * REPLY_WORDS | MSVDX_COMPLETED_ID << ENV_ID_SHIFT
.equ FAILED_HEAD, 4 * REPLY_WORDS | MSVDX_FAILED_ID << ENV_ID_SHIFT
.equ PANIC_HEAD, 4 * REPLY_WORDS | MSVDX_PANIC_ID << ENV_ID_SHIFT
; UNSUPPORTED: one word; its header halfword carries the rejected message ID.
.equ UNSUPPORTED_WORDS, 1
.equ UNSUPPORTED_HEAD, 4 * UNSUPPORTED_WORDS | MSVDX_UNSUPPORTED_ID << ENV_ID_SHIFT

; --- Build switch -------------------------------------------------------------------
; RENDER_STUB_REPLY (given by the build) selects the variant: MSVDX_COMPLETED_ID
; is the shipped image, which decodes; MSVDX_FAILED_ID builds a fault-injection test
; image that touches no decode hardware and fails every RENDER, so it never
; signals a fence for an undecoded picture.
.assert RENDER_STUB_REPLY == MSVDX_COMPLETED_ID || RENDER_STUB_REPLY == MSVDX_FAILED_ID, "RENDER_STUB_REPLY"

; --- Host kick (spec A9) ------------------------------------------------------
; The host's write of 1 to MSVDX_MTX_KICKI adds one to the MTX's interrupt-level
; kick count. The kick is trigger bit 1: enabled in TXMASKI, it makes a read of
; TXSTATI wait until the count is non-zero and take one from it.
.equ TRIGGER_KICK, 0x2
; TXSTATUS (CT.2) bit 16: the thread runs at interrupt level (ISTAT).
.equ TXSTATUS_ISTAT_SHIFT, 16

; --- Decoder command registers (spec A4) ------------------------------------------
; The command window at 0x1000 holds the decoder's command registers (psb_video
; names them in msvdx_cmds_io2.h). A write goes in only while
; MSVDX_COMMAND_SPACE (SYS) reads non-zero (ctrl.s CMDW).
.equ MSVDX_COMMAND_SPACE, 0x0628
; The RENDEC write port (VEC block) takes a word only while MSVDX_RENDEC_SPACE
; (SYS) bit 0 is set (spec A6; offsets: psb_video msvdx_core_regs_io2.h
; RENDEC_SPACE core +0x2C, msvdx_vec_reg_io2.h VEC_RENDEC_WRITE_DATA VEC +0x94).
.equ MSVDX_RENDEC_SPACE, 0x062C
.equ MSVDX_RENDEC_SPACE_WRITE, 0x1
.equ MSVDX_RENDEC_WRITE_DATA, 0x0894
; DMA (spec A5; dma.s). Channel registers (32 B per channel from 0x0500; psb_video msvdx_dmac_regs_io2.h
; layout, spec A5). Only channels 0 and 2 are named: S1 allows no other.
.equ DMAC_SETUP, 0x00           ; list descriptor byte VA
.equ DMAC_COUNT, 0x04
.equ DMAC_PERIPH, 0x08          ; MMU group of the transfer
.equ DMAC_IRQ_STAT, 0x0c
.equ DMAC_PER_HOLD, 0x18
.equ DMAC0_BASE, MSVDX_DMAC_COUNT_CH0 - DMAC_COUNT
.equ DMAC2_BASE, DMAC0_BASE + 2 * MSVDX_DMAC_CHANNEL_SPAN
.equ DMAC0_SETUP, DMAC0_BASE + DMAC_SETUP
.equ DMAC0_COUNT, MSVDX_DMAC_COUNT_CH0
.equ DMAC0_PERIPH, DMAC0_BASE + DMAC_PERIPH
.equ DMAC0_IRQ_STAT, MSVDX_DMAC_IRQ_STAT_CH0
.equ DMAC0_PER_HOLD, DMAC0_BASE + DMAC_PER_HOLD
.equ DMAC2_SETUP, DMAC2_BASE + DMAC_SETUP
.equ DMAC2_COUNT, DMAC2_BASE + DMAC_COUNT
.equ DMAC2_PERIPH, DMAC2_BASE + DMAC_PERIPH
.equ DMAC2_IRQ_STAT, DMAC2_BASE + DMAC_IRQ_STAT
.equ DMAC2_PER_HOLD, DMAC2_BASE + DMAC_PER_HOLD
.assert DMAC0_IRQ_STAT == DMAC0_BASE + DMAC_IRQ_STAT, "the host header's channel 0 layout"
.equ DMAC_PER_HOLD_VALUE, 7
.equ DMAC_COUNT_LIST_IRQ, 0x80400000    ; list interrupt, list-finish control
.equ DMAC_COUNT_LIST_START, DMAC_COUNT_LIST_IRQ + MSVDX_DMAC_COUNT_LIST_EN ; the list starts
; IRQ_STAT: TRANSFER_FIN (bit 17) or LIST_FIN (bit 21) ends a transfer.
.equ DMAC_IRQ_FIN_SHIFT, 17
.equ DMAC_IRQ_FIN_BITS, 0x11            ; bits 17 and 21, shifted down by 17
; MSVDX_CONTROL bit 12 (DMAC_CH0_SELECT): clear routes channel 0 to the MTX
; core DMA, set to the stream. The only MSVDX_CONTROL bit the image changes (S1).
.equ MSVDX_CONTROL_DMAC_CH0_SELECT, 0x1000
; MTX core DMA (memory -> local RAM through the channel-0 port): address, then
; control = enable | length in words (spec A5; psb's CDMAA/CDMAC pairing).
.equ MTX_CDMAC, 0x0340
.equ MTX_CDMAA, 0x0344
.equ CDMAC_ENABLE, 0x10000
; VEC shift register (spec A6;
; names from psb_video msvdx_vec_reg_io2.h).
.equ VEC_SHIFTREG_CONTROL, MSVDX_VEC_SHIFTREG_CONTROL
.equ VEC_SHIFTREG_BYTE_COUNT, 0x081c
.equ VEC_SHIFTREG_COPRO_RESP_MSWRD, 0x085c
.equ VEC_SHIFTREG_COPRO_RESP_LSWRD, 0x0860
.equ VEC_SHIFTREG_COPRO_CMD_MSWRD, 0x0864
.equ SR_CONTROL_PULSE, 0x1               ; bit 0, pulsed at set-up
.equ SR_CONTROL_READ_MODE, 0x4           ; SR_READ_MODE, always set
.equ SR_CONTROL_RBDU_SHIFT, 3            ; SR_RBDU_EXTRACT from SR_SETUP flag bit 0
.equ SR_MASTER_SELECT_SHIFT, 8           ; SR_MASTER_SELECT, bits 9:8
.equ SR_MASTER_SELECT_MASK, 0x300
.equ SR_RESP_VALID_SHIFT, 31             ; COPRO_RESP_MSWRD bit 31
.equ SR_BYTE_COUNT_BITS, 24
.equ MSVDX_IRQ_VEC_ERROR_DETECTED_SR, 0x2
; VEC control and the MPEG-4 VLR bases set at interpreter start (spec A6).
.equ VEC_CONTROL, 0x0800
.equ VEC_CONTROL_ENTDEC_ENABLE_FE, 0x1
.equ VEC_CONTROL_BITPLANE_FETCH_SHIFT, 16
.equ VEC_MPEG4_FE_PARSER_VLR_BASE_ADDR, 0x0e14
.equ VEC_MPEG4_FE_DATAPARTITION_VLR_BASE_ADDR, 0x0e20
.equ VEC_MPEG4_BE_DATAPARTITION0_BASE_ADDR, 0x0ee4
; Shift-register co-processor commands at COMPLETION (spec A6): read-peek 16
; bits, and the final skip ((bits & 0xf) << 3) | 1.
.equ SR_CMD_PEEK16, 0x81
; RENDEC tokens (spec A6): five words, the type and our record reference
; (the render's fence) in the middle.
.equ RENDEC_TOKEN_HEAD, 0x0001001b
.equ RENDEC_TOKEN_MID, 0x00010003
.equ RENDEC_TOKEN_TAIL, 7
.equ TOKEN_CODEC_CHANGE, 0x10000000
.equ TOKEN_BE_START, 0x20000000
.equ TOKEN_RESTORE_POINT, 0x40000000
; OPERATING_MODE fields (psb_video msvdx_cmds_io2.h): CODEC_MODE bits 18:16
; (psb_video and our VA driver: 1 H.264, 2 VC-1, 3 MPEG-2, 4 MPEG-4),
; ASYNC_MODE bits 14:13.
.equ MODE_CODEC_SHIFT, 16
.equ MODE_CODEC_BITS, 0x7
.equ MODE_ASYNC_SHIFT, 13
.equ CODEC_MPEG2, 3
.equ CODEC_MPEG4, 4
.equ MSVDX_RENDER_FLAG_VC1_BITPLANE_SHIFT, 15
; Per-slice events (spec A6): bits of
; MSVDX_INTERRUPT_STATUS, each cleared by writing it to MSVDX_INTERRUPT_CLEAR.
.equ EV_FE_END, 0x1                 ; bit 0: front-end end of slice
.equ EV_MTXBLOCK, 0x40              ; bit 6: a RENDEC token came back
.equ EV_VDEB_SHIFT, 17              ; bits 17 picture done, 18 slice done, 19 flush done
.equ EV_PICTURE_DONE, 0x20000
.equ EV_SLICE_DONE, 0x40000
.equ EV_FLUSH_DONE, 0x80000
; Error bits, split in halves for the i16 forms: Intel's RENDEC flush wait
; ends on INTERRUPT_STATUS & 0x2f811f0e (spec A6); poulsback fails the job on them
; anywhere in the event wait.
.equ EV_ERROR_LO, 0x1f0e
.equ EV_ERROR_HI, 0x2f81
; Decode watchdogs (spec A6 back-end start; psb_video msvdx_core_regs_io2.h).
.equ FE_MSVDX_WDT_CONTROL, 0x0664
.equ FE_MSVDX_WDTIMER, 0x0668
.equ BE_MSVDX_WDT_CONTROL, 0x0670
.equ BE_MSVDX_WDTIMER, 0x0674
.equ BE_WDT_CONTROL_ARMED, 0x000101d7
.equ FE_WDT_CONTROL_ARMED, 0x00010117
; Picture end (spec A6, fourth decode): five raw RENDEC words, not a token.
.equ PICTURE_END_W0, 0x0001000b
.equ PICTURE_END_W2, 0x00015013
.equ PICTURE_END_W3, 1
; VC-1 new-context reset at interpreter start (spec A6 register map).
.equ VEC_RENDEC_WRITE_ADDR0, 0x087c
.equ VEC_RENDEC_WRITE_ADDR1, 0x0880
.equ RENDEC_DEC_DISABLE_SHIFT, 27   ; RENDEC_CONTROL1 bit 27
.equ RENDEC_ENC_INITIALISE, 0x20    ; RENDEC_CONTROL0
.equ CODEC_VC1, 2                   ; CODEC_MODE value (psb_video psb_VC1.c: MODE_VC1 2)
.equ VEC_CONTROL_AFTER_CODEC_CHANGE, 0x100
; VDMC and VEC registers of the per-slice path (spec A6 register map).
.equ VDMC_ENAB_INTERRUPT, 0x0414
.equ VDMC_RESIDUAL_DIRECT_INSERT_CONTROL, 0x0434
; The VEC local-RAM layout registers and Intel's boot values (spec A1).
.equ VEC_CIRC_BUFF_BASE_ADDR, 0x08dc
.equ VEC_SGM_BITPLANE_BASE_ADDR, 0x08e0
.equ VEC_VLR_COMMANDS_STORE, 0x08e4
.equ VEC_VLR_COMMANDS_NUM, 0x08e8
.equ VLR_CIRC_BUFF_BASE, 0x740
.equ VLR_SGM_BITPLANE_BASE, 0x6c0
.equ VLR_COMMANDS_STORE_BASE, 0x440
.equ VLR_COMMANDS_ENTRIES, 0x50
.equ VEC_ENTDEC_INFORMATION, 0x08ac
.equ RENDEC_STATUS_BUSY_SHIFT, 10    ; flush may start once bit 10 is clear
.equ RENDEC_STATUS_FLUSHING, 0xc00   ; flush done once bits 11:10 read 0
.equ RENDEC_STATUS_ERROR, 0x200      ; bit 9 ends the flush wait unfinished
.equ RENDEC_FLUSH, 2
.equ MSVDX_RENDEC_SPACE_READ, 0x10   ; RENDEC_SPACE bit 4: a word to read
.equ SR_CMD_FLUSH, 4                 ; co-processor command at FE end of slice
; MSVDX_CONTROL bit 21, VDMC/VDEB soft reset (psb_video msvdx_core_regs_io2.h).
.equ MSVDX_CONTROL_VDMC_VDEB_SOFT_RESET_SHIFT, 21
; Bit 16 front-end soft reset (VC-1 new context), bit 20 back-end soft reset
; (codec change) (psb_video msvdx_core_regs_io2.h).
.equ MSVDX_CONTROL_FE_SOFT_RESET_SHIFT, 16
.equ MSVDX_CONTROL_BE_SOFT_RESET_SHIFT, 20
.equ CMDS_BASE, 0x1000
.equ CMDS_OPERATING_MODE, CMDS_BASE + 0x0008
.equ CMDS_VC1_LUMA_RANGE_BASE, CMDS_BASE + 0x0028
.equ CMDS_VC1_CHROMA_RANGE_BASE, CMDS_BASE + 0x002c
.equ CMDS_VC1_RANGE_FLAGS, CMDS_BASE + 0x0030
.equ CMDS_SLICE_PARAMS, CMDS_BASE + 0x0400
.equ CMDS_END_SLICE_PICTURE, CMDS_BASE + 0x0404
.equ CMDS_MACROBLOCK_NUMBER, CMDS_BASE + 0x0408
.equ CMDS_FLUSH_EXTRA, CMDS_BASE + 0x0600   ; VDEB flush-and-reset step 3 (spec A4: inferred)

; --- Register roles -------------------------------------------------------------------
; Each base is written once, at reset, from a constant; the build check holds it.
.reg REGS, A1LbP        ; MTX_REG_WINDOW + REG_BIAS
.reg GLOBALS, A1GbP     ; DATA_ADDR
.reg SP, A0StP          ; stack_base (reserved: calls nest one level in this image)
.reg LINK, D1RtP        ; return address, written by CALLR
