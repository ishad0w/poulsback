/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* Poulsbo (GMA500), Lincroft and Tunnel Creek (GMA600) MSVDX register map. */
#ifndef POULSBACK_MSVDX_REGS_H
#define POULSBACK_MSVDX_REGS_H

/* MTX core control, status, fault and RAM access registers. */
#define MSVDX_MTX_ENABLE 0x0000U
#define MSVDX_MTX_ENABLE_BIT 0x00000001U
#define MSVDX_MTX_ENABLE_TOFF 0x00000002U     /* write: stop the thread */
#define MSVDX_MTX_ENABLE_TSTOPPED 0x00000004U /* read: the thread has stopped */
#define MSVDX_MTX_STATUS 0x0008U
#define MSVDX_MTX_KICKI 0x0088U
#define MSVDX_MTX_FAULT0 0x0090U
#define MSVDX_MTX_RW_DATA 0x00F8U
#define MSVDX_MTX_RW_REQUEST 0x00FCU
#define MSVDX_MTX_RW_DREADY 0x80000000U
#define MSVDX_MTX_RW_RNW 0x00010000U
#define MSVDX_MTX_REG_PC 0x0005U
#define MSVDX_MTX_RAM_DATA 0x0104U
#define MSVDX_MTX_RAM_CTRL 0x0108U
#define MSVDX_MTX_RAM_CTRL_ID_SHIFT 20U
#define MSVDX_MTX_RAM_CTRL_ADDR_MASK 0x000FFFFCU
#define MSVDX_MTX_RAM_CTRL_AUTOINC 0x00000002U
#define MSVDX_MTX_RAM_CTRL_READ 0x00000001U
#define MSVDX_MTX_RAM_STAT 0x010CU
#define MSVDX_MTX_RAM_STAT_READY 0x00000001U
#define MSVDX_MTX_SOFT_RESET 0x0200U
#define MSVDX_MTX_SOFT_RESET_BIT 0x00000001U

/* MSVDX core control, IRQ, clocks, identity and MMU registers. */
#define MSVDX_CONTROL 0x0600U
#define MSVDX_CONTROL_SOFT_RESET 0x00000100U
#define MSVDX_CONTROL_SW_RESET_ALL 0x11110100U
#define MSVDX_CONTROL_RESET_UNITS (~MSVDX_CONTROL_SOFT_RESET)
#define MSVDX_INTERRUPT_STATUS 0x0608U
#define MSVDX_INTERRUPT_CLEAR 0x060CU
#define MSVDX_HOST_INTERRUPT_ENABLE 0x0610U
#define MSVDX_IRQ_MMU_FAULT 0x00000F00U
#define MSVDX_IRQ_MTX 0x00004000U
#define MSVDX_IRQ_ENABLE_MASK (MSVDX_IRQ_MTX | MSVDX_IRQ_MMU_FAULT)
/* INTERRUPT_STATUS bit 12 FE_WDT_CM0 and bit 29 BE_WDT_CM0: a watchdog compare
 * match (msvdx_core_regs_io2.h CR_FE_WDT_CM0 / CR_BE_WDT_CM0 masks). */
#define MSVDX_IRQ_FE_WDT_CM0 0x00001000U
#define MSVDX_IRQ_BE_WDT_CM0 0x20000000U
#define MSVDX_IRQ_WDT_CM0 (MSVDX_IRQ_FE_WDT_CM0 | MSVDX_IRQ_BE_WDT_CM0)
/* INTERRUPT_STATUS bit 26 MTX_COMMAND_TIMEOUT (msvdx_core_regs_io2.h
 * CR_MTX_COMMAND_TIMEOUT_IRQ mask); what raises it:
 * docs/hardware/video-firmware.md, slice engine. */
#define MSVDX_IRQ_MTX_COMMAND_TIMEOUT 0x04000000U
/* The bits seen, one at a time, where a VC-1 picture failed that decodes at another time
 * (docs/internals/video/va-driver.md). A damaged picture sets them too, also several at once. */
#define MSVDX_IRQ_VC1_PASSING (0x00000006U | MSVDX_IRQ_FE_WDT_CM0)

#define MSVDX_MAN_CLK_ENABLE 0x0620U
#define MSVDX_CLK_ALL 0x0000007FU
#define MSVDX_CLK_MINIMAL 0x00000041U

#define MSVDX_CORE_ID 0x0630U
#define MSVDX_CORE_REV 0x0640U

/* Front-end and back-end hardware watchdog compare registers (host-seeded),
 * and the timers and BE control the firmware arms (psb_video
 * msvdx_core_regs_io2.h, offsets from the core base 0x600; kernel/video/fw/abi.s). */
#define MSVDX_FE_WDTIMER 0x0668U
#define MSVDX_BE_WDT_CONTROL 0x0670U
#define MSVDX_BE_WDTIMER 0x0674U
#define MSVDX_FE_WDT_CM0 0x066CU
#define MSVDX_FE_WDT_CM0_INIT 0x00000334U
#define MSVDX_BE_WDT_CM0 0x0678U
#define MSVDX_BE_WDT_CM0_INIT 0x0000BB80U

#define MSVDX_MMU_CONTROL0 0x0680U
#define MSVDX_MMU_CTRL0_PAUSE 0x00000002U
#define MSVDX_MMU_CTRL0_FLUSH 0x00000004U
#define MSVDX_MMU_CTRL0_INVALDC 0x00000008U
#define MSVDX_MMU_CTRL0_FLUSH_INVALDC (MSVDX_MMU_CTRL0_FLUSH | MSVDX_MMU_CTRL0_INVALDC)
/* One bit for each requester whose addresses then pass the directory: DMAC, VEC, VDMC, VDEB. */
#define MSVDX_MMU_CTRL0_BYPASS 0x0F000000U
/* The page address in a directory base; the low bits carry no address. */
#define MSVDX_MMU_DIR_ADDR_MASK 0xFFFFF000U
#define MSVDX_MMU_BANK_INDEX 0x0688U
#define MSVDX_MMU_STATUS 0x068CU
#define MSVDX_MMU_DIR_LIST_BASE0 0x0694U
#define MSVDX_MMU_DIR_LIST_BASE1 0x0698U
#define MSVDX_MMU_DIR_LIST_BASE2 0x069CU
#define MSVDX_MMU_DIR_LIST_BASE3 0x06A0U
#define MSVDX_MMU_MEM_REQ 0x06D0U
#define MSVDX_MMU_MEM_REQ_READS 0x000000FFU

/* DMA controller: four channels of 32 bytes from 0x0500
 * (docs/hardware/video-firmware.md, spec A5);
 * channel n's registers sit n * MSVDX_DMAC_CHANNEL_SPAN past channel 0's. */
#define MSVDX_DMAC_CHANNELS 4U
#define MSVDX_DMAC_CHANNEL_SPAN 0x20U
#define MSVDX_DMAC_COUNT_CH0 0x0504U
#define MSVDX_DMAC_IRQ_STAT_CH0 0x050CU
#define MSVDX_DMAC_COUNT_EN 0x00010000U
#define MSVDX_DMAC_COUNT_LIST_EN 0x00040000U
#define MSVDX_DMAC_COUNT_SRST 0x00080000U

/* The bus ID of a region's first RAM bank, in MTX_RAM_CTRL. */
#define MSVDX_MTX_RAM_CODE_BANK0 0x10U
#define MSVDX_MTX_RAM_DATA_BANK0 0x18U
#define MSVDX_MTX_RAM_BANK 0x06F0U
#define MSVDX_MTX_RAM_BANK_SIZE_SHIFT 16U
#define MSVDX_MTX_RAM_BANK_SIZE_MASK 0x0FU
#define MSVDX_MTX_RAM_BANK_COUNT_SHIFT 8U
#define MSVDX_MTX_RAM_BANK_COUNT_MASK 0x0FU
#define MSVDX_MTX_RAM_BANK_LAST_SHIFT 24U

/* Lincroft and Tunnel Creek: GVD/VDC VED auto-clock-gating disable mask (BAR0 + 0x2064, bits 0..8,
 * 16). */
#define MSVDX_VDC_CLOCKGATING_DISABLE 0x000101FFU
/* Cedarview's: bit 16 reads back 0 there. */
#define MSVDX_VDC_CLOCKGATING_DISABLE_CDV 0x000001FFU

/* Cedarview: the bits of the fuse word in PCI configuration space. */
#define MSVDX_FUSE_NO_DECODER 0x00000001U
#define MSVDX_FUSE_NO_HD 0x00000002U

/* VEC shift-register control (host/MTX master ownership). */
#define MSVDX_VEC_SHIFTREG_CONTROL 0x0818U

/* RENDEC front-end/back-end scratch ring registers. */
#define MSVDX_RENDEC_CONTROL0 0x0868U
#define MSVDX_RENDEC_CONTROL1 0x086CU
#define MSVDX_RENDEC_CONTROL1_INIT 0x01050000U
#define MSVDX_RENDEC_CONTROL1_DEC_DISABLE 0x08000000U
#define MSVDX_RENDEC_BUFFER_SIZE 0x0870U
#define MSVDX_RENDEC_BASE_ADDR0 0x0874U
#define MSVDX_RENDEC_BASE_ADDR1 0x0878U
#define MSVDX_RENDEC_READ_DATA 0x0898U
#define MSVDX_RENDEC_STATUS 0x089CU
#define MSVDX_RENDEC_CONTEXT0 0x0950U
#define MSVDX_RENDEC_CONTEXT_COUNT 6U
#define MSVDX_RENDEC_CONTEXT_INIT 0x00101010U

#define MSVDX_RENDEC_A_PAGES 512U /* 2 MiB */
#define MSVDX_RENDEC_B_PAGES 128U /* 512 KiB */
#define MSVDX_RENDEC_TOTAL_PAGES (MSVDX_RENDEC_A_PAGES + MSVDX_RENDEC_B_PAGES)
#define MSVDX_SHADOW_CMD_PAGES 128U /* 512 KiB of kernel-private command pages */
#define MSVDX_SHADOW_CMD_BYTES (MSVDX_SHADOW_CMD_PAGES * 4096U)
/* PTE of the per-job codec state page, right after the shadow command pages. */
#define MSVDX_STATE_PT_INDEX (MSVDX_RENDEC_TOTAL_PAGES + MSVDX_SHADOW_CMD_PAGES)

/* The comms words in the VEC local RAM, where the host and the firmware meet. */
#define MSVDX_COMMS_BASE 0x2FE0U
#define MSVDX_COMMS_FW_STATUS (MSVDX_COMMS_BASE - 0x10U)
#define MSVDX_COMMS_SCRATCH (MSVDX_COMMS_BASE - 0x08U)
#define MSVDX_COMMS_MSG_COUNTER (MSVDX_COMMS_BASE - 0x04U)
#define MSVDX_COMMS_SIGNATURE (MSVDX_COMMS_BASE + 0x00U)
#define MSVDX_COMMS_TO_HOST_RD (MSVDX_COMMS_BASE + 0x08U)
#define MSVDX_COMMS_TO_HOST_WRT (MSVDX_COMMS_BASE + 0x0CU)
#define MSVDX_COMMS_TO_MTX_RD (MSVDX_COMMS_BASE + 0x14U)
#define MSVDX_COMMS_TO_MTX_WRT (MSVDX_COMMS_BASE + 0x1CU)

/* The message rings, directly below MSVDX_COMMS_FW_STATUS: the to-MTX ring first, the to-host ring
 * below it. */
#define MSVDX_TO_MTX_WORDS 194U
#define MSVDX_TO_HOST_WORDS 97U
#define MSVDX_TO_MTX_RING (MSVDX_COMMS_FW_STATUS - 4U * MSVDX_TO_MTX_WORDS)
#define MSVDX_TO_HOST_RING (MSVDX_TO_MTX_RING - 4U * MSVDX_TO_HOST_WORDS)

#define MSVDX_FW_STATUS_HW_IDLE 0x00000001U

#endif
