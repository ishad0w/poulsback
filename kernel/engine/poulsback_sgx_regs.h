/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SGX_REGS_H
#define POULSBACK_SGX_REGS_H

/* SGX535's register offsets and bits. SGX545 has the same offsets where the code that both cores run
 * uses them, with the differences of poulsback_gpu.h. Bits that differ besides: the units of
 * SOFT_RESET from the DPM on, BIF_CTRL's bypasses (8 there, bits 8 to 15), BIF_INT_STAT's fault bits
 * (16 there). It has no 2D register or event and no fault event. No Linux headers: files built
 * outside the kernel include it. */

#define REG_CLKGATECTL 0x0000U
#define REG_CLKGATECTLOVR 0x0008U /* SGX535 */
#define REG_SOFT_RESET 0x0080U
/* BIF bit 0, 2D 1, DPM 2, TA 3, USE 4, ISP 5, TSP 6. */
#define SOFT_RESET_ALL 0x7fU
#define SOFT_RESET_ISP_TSP 0x00000020U
#define REG_HOST_ENABLE2 0x0110U
#define REG_HOST_CLEAR2 0x0114U
#define REG_EVENT_STATUS2 0x0118U
#define REG_EVENT_STATUS 0x012cU
#define REG_HOST_ENABLE 0x0130U
#define REG_HOST_CLEAR 0x0134U
#define REG_TE_TPCCONTROL 0x0224U
#define TPC_FLUSH 0x40000000U
#define REG_ISP_RENDER 0x0404U
#define REG_ISP_IPFMISC 0x0414U
#define IPFMISC_PROCESSEMPTY 0x00000100U /* empty tiles shaded with the background */
#define REG_ISP_ZLSCTL 0x0480U		 /* bits: src/raster/sgx535/sgx535_zls.h */
/* The low 28 address bits; REG_ZLS_HIGH holds the top 4. */
#define REG_ZLS_DEPTH_LOAD 0x0484U
#define REG_ZLS_DEPTH_STORE 0x0488U
#define REG_ZLS_STENCIL_LOAD 0x048cU
#define REG_ZLS_STENCIL_STORE 0x0490U
#define REG_ISP_VISTEST_CTRL 0x0494U /* CLEAR0-7 in bits 0-7; VISIBLE0-7 follow it */
#define REG_DPM_CONTEXT_ID 0x0630U
#define REG_DPM_REQUESTING 0x0734U
#define REG_USE_CACHE 0x0a08U
#define REG_USE0_DM_SLOT 0x0aa4U
#define REG_USE1_DM_SLOT 0x0aa8U
#define REG_PDS_EXEC_BASE 0x0ab8U
#define REG_PDS 0x0abcU
#define REG_USE0_SERV_PIXEL 0x0b08U
#define REG_USE1_SERV_PIXEL 0x0b14U
#define REG_BIF_CTRL 0x0c00U
#define BIF_CTRL_PAUSE 0x2U
#define BIF_CTRL_INVALDC 0x8U
#define BIF_CTRL_CLEAR_FAULT 0x10U
#define BIF_CTRL_BYPASS 0x0001ff00U /* requesters that skip the MMU */
#define REG_BIF_INT_STAT 0x0c04U
#define BIF_INT_STAT_FAULT 0x3fffU
#define BIF_INT_STAT_PF_N_RW 0x4000U
#define REG_BIF_FAULT 0x0c08U
#define REG_BIF_BASE1 0x0c38U
#define REG_BIF_BANK0 0x0c78U
#define REG_BIF_BASE0 0x0c84U
#define REG_TWOD_REQ_BASE 0x0c88U
#define REG_BIF_MEM_ARB_CONFIG 0x0ca0U
#define REG_BIF_MEM_REQ_STAT 0x0ca8U
#define REG_3D_REQ_BASE 0x0cacU
#define REG_ZLS_HIGH 0x0cb0U
#define REG_TWOD_BLIT_STATUS 0x0e04U
#define REG_TWOD_SOCIF 0x0e18U
#define REG_TWOD_SLAVE_PORT 0x4000U

#define TWOD_BUSY 0x01000000U
#define TWOD_COUNT 0x00ffffffU
/* USE0/USE1_DM_SLOT with every data-master slot idle. */
#define USE_DM_SLOTS_IDLE 0xaaaaaaaaU

/* Bits of EVENT_STATUS, HOST_ENABLE, HOST_CLEAR and EVENT_PDS_ENABLE. */
#define EV_DPM_3D_MEM_FREE 0x00000001U
#define EV_OOM_MT 0x00000002U
#define EV_OOM_GBL 0x00000004U
#define EV_TPC_FLUSH 0x00000400U
#define EV_TA_TERMINATE 0x00001000U
#define EV_TA_FINISHED 0x00002000U
#define EV_SW_EVENT 0x00004000U
#define EV_PIXELBE_END 0x00040000U
#define EV_OOM_ZLS 0x02000000U
#define EV_TWOD_COMPLETE 0x08000000U
#define EV_TA_DPM_FAULT 0x10000000U
#define EV_DONE (EV_PIXELBE_END | EV_DPM_3D_MEM_FREE)
#define EV_FATAL (EV_TA_TERMINATE | EV_OOM_ZLS | EV_TA_DPM_FAULT)

#define ENGINE_HOST_ENABLE 0x1a04300fU
#define ENGINE_HOST_ENABLE2 0x10U
/* With the MK, which owns EV_DONE and EV_TWOD_COMPLETE in EVENT_PDS_ENABLE and reports completions
 * by EV_SW_EVENT. */
#define ENGINE_HOST_ENABLE_MK ((ENGINE_HOST_ENABLE & ~(EV_DONE | EV_TWOD_COMPLETE)) | EV_SW_EVENT)

#endif
