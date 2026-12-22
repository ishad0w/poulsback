/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SGX_REGS_H
#define POULSBACK_SGX_REGS_H

/* SGX535 rev 121 register offsets and event bits. No Linux headers: files built outside the kernel
 * include it. */

#define REG_CORE_ID 0x0010U
#define REG_CORE_REVISION 0x0014U
#define REG_SOFT_RESET 0x0080U
#define SOFT_RESET_ISP_TSP 0x00000020U
#define REG_HOST_ENABLE2 0x0110U
#define REG_HOST_CLEAR2 0x0114U
#define REG_EVENT_STATUS2 0x0118U
#define REG_EVENT_STATUS 0x012cU
#define REG_HOST_ENABLE 0x0130U
#define REG_HOST_CLEAR 0x0134U
#define REG_TE_TPCCONTROL 0x0224U
#define TPC_FLUSH 0x40000000U
#define REG_ISP_IPFMISC 0x0414U
#define IPFMISC_PROCESSEMPTY 0x00000100U /* empty tiles shaded with the background */
#define REG_ISP_ZLSCTL 0x0480U		 /* bits: src/raster/sgx535_zls.h */
/* The low 28 address bits; REG_ZLS_HIGH holds the top 4. */
#define REG_ZLS_DEPTH_LOAD 0x0484U
#define REG_ZLS_DEPTH_STORE 0x0488U
#define REG_ZLS_STENCIL_LOAD 0x048cU
#define REG_ZLS_STENCIL_STORE 0x0490U
#define REG_ISP_VISTEST_CTRL 0x0494U /* CLEAR0-7 in bits 0-7; VISIBLE0-7 follow it */
#define REG_DPM_CONTEXT_ID 0x0630U
#define REG_USE_CACHE 0x0a08U
#define REG_PDS 0x0abcU
#define REG_BIF_BASE1 0x0c38U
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
