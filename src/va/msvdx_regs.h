// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_VA_MSVDX_REGS_H
#define POULSBACK_VA_MSVDX_REGS_H
#include <stdint.h>

/* MSVDX_VEC_* are offsets from MSVDX_VEC_BASE (except MSVDX_VEC_IQRAM_OFF, a RENDEC
 * destination itself) and MSVDX_CMDS_* from MSVDX_CMD_BASE. Front-end
 * registers (REGVALPAIR) carry the MTX bus base; RENDEC destinations omit it. */

#define MSVDX_MTX_REG_BASE UINT32_C(0x04800000)
#define MSVDX_VEC_IQRAM_OFF UINT32_C(0x0700)
#define MSVDX_VEC_BASE UINT32_C(0x0800)
#define MSVDX_CMD_BASE UINT32_C(0x1000)

#define MSVDX_FE_VEC_REG(off) (MSVDX_MTX_REG_BASE + MSVDX_VEC_BASE + (off))
#define MSVDX_BE_VEC_REG(off) (MSVDX_VEC_BASE + (off))
#define MSVDX_BE_CMD_REG(off) (MSVDX_CMD_BASE + (off))

#define MSVDX_VEC_ENTDEC_FE_CTRL UINT32_C(0x000c)
#define MSVDX_VEC_ENTDEC_BE_CTRL UINT32_C(0x0010)
#define MSVDX_VEC_VLC_ADDR0 UINT32_C(0x00ec)
#define MSVDX_VEC_VLC_WIDTH0 UINT32_C(0x012c)
#define MSVDX_VEC_VLC_OPCODE0 UINT32_C(0x013c)

#define MSVDX_CMDS_DISPLAY_PIC_SIZE UINT32_C(0x0000)
#define MSVDX_CMDS_CODED_PIC_SIZE UINT32_C(0x0004)
#define MSVDX_CMDS_OPERATING_MODE UINT32_C(0x0008)
#define MSVDX_CMDS_AUX_MSB_BASE UINT32_C(0x0014)     /* then INTRA_BUFFER_BASE */
#define MSVDX_CMDS_RANGE_MAP_Y_BASE UINT32_C(0x0028) /* then the chroma base */
#define MSVDX_CMDS_REF_PIC_BASES UINT32_C(0x0100)
#define MSVDX_CMDS_H264_WEIGHT_A UINT32_C(0x0200)
#define MSVDX_CMDS_H264_WEIGHT_B UINT32_C(0x0300)
#define MSVDX_CMDS_SLICE_PARAMS UINT32_C(0x0400)

/* Codec modes in OPERATING_MODE and ENTDEC. */
#define MSVDX_CODEC_MODE_H264 1u
#define MSVDX_CODEC_MODE_VC1 2u
#define MSVDX_CODEC_MODE_MPEG2 3u
#define MSVDX_CODEC_MODE_MPEG4 4u

/* reference offset 72, row offset 4 */
#define MSVDX_H264_MC_CACHE_CFG ((UINT32_C(72) << 12) | UINT32_C(4))
#define MSVDX_H264_PRELOAD_BYTES 0x198u
#define MSVDX_H264_REF_CACHE_BYTES (512u * 1024u)
#define MSVDX_MPEG4_FE_STATE_BYTES 0x440u

#define MSVDX_VEC_MPEG2_FE_PPS0 UINT32_C(0x060c)
#define MSVDX_VEC_MPEG2_FE_PPS1 UINT32_C(0x0610)
#define MSVDX_VEC_MPEG2_FE_SLICE UINT32_C(0x0614)
#define MSVDX_VEC_MPEG2_BE_SPS0 UINT32_C(0x0650)

#define MSVDX_VEC_MPEG4_FE_SPS0 UINT32_C(0x0600)
#define MSVDX_VEC_MPEG4_FE_VOP_SPS0 UINT32_C(0x0604)
#define MSVDX_VEC_MPEG4_FE_VOP_PPS0 UINT32_C(0x0608)
#define MSVDX_VEC_MPEG4_FE_PICSH_PPS0 UINT32_C(0x060c)
#define MSVDX_VEC_MPEG4_FE_SLICE0 UINT32_C(0x0610)
#define MSVDX_VEC_MPEG4_BE_SPS0 UINT32_C(0x0650)
#define MSVDX_VEC_MPEG4_BE_VOP_SPS0 UINT32_C(0x0658)
#define MSVDX_VEC_MPEG4_BE_GMC_X UINT32_C(0x0668)
#define MSVDX_VEC_MPEG4_BE_SLICE0 UINT32_C(0x0670)
#define MSVDX_VEC_MPEG4_BE_PARAM_BASE UINT32_C(0x06ec)
#define MSVDX_VEC_MPEG4_BE_COLPARAM_BASE UINT32_C(0x06f8)

#define MSVDX_VEC_VC1_FE_SPS0 UINT32_C(0x0400)
#define MSVDX_VEC_VC1_FE_PPS0 UINT32_C(0x0404)
#define MSVDX_VEC_VC1_FE_PPS1 UINT32_C(0x0408)
#define MSVDX_VEC_VC1_FE_PPS2 UINT32_C(0x040c)
#define MSVDX_VEC_VC1_FE_MVD_LITE0 UINT32_C(0x0410)
#define MSVDX_VEC_VC1_FE_MVD_LITE1 UINT32_C(0x0414)
#define MSVDX_VEC_VC1_FE_BITPLANE0 UINT32_C(0x0418)
#define MSVDX_VEC_VC1_BE_SPS0 UINT32_C(0x0450)
#define MSVDX_VEC_VC1_BE_PPS2 UINT32_C(0x0460) /* then PPS0, PPS1, MVD0..MVD5 */
#define MSVDX_VEC_VC1_BE_PARAM_BASE UINT32_C(0x04ec)
#define MSVDX_VEC_VC1_BE_COLPARAM_BASE UINT32_C(0x04f8)

#define MSVDX_CMDS_MC_CACHE_CFG UINT32_C(0x001c) /* then the VC-1 intensity parameters */
#define MSVDX_VC1_MC_CACHE_CFG ((UINT32_C(72) << 12) | UINT32_C(4))
#define MSVDX_VC1_PRELOAD_BYTES 12u
#define MSVDX_VC1_AUX_BYTES (UINT32_C(1) << 20)
#define MSVDX_VC1_MB_PARAM_BYTES 128u

#define MSVDX_VEC_H264_FE_SPS0 UINT32_C(0x0200)
#define MSVDX_VEC_H264_FE_PPS0 UINT32_C(0x0204)
#define MSVDX_VEC_H264_FE_CUR_PIC0 UINT32_C(0x0208)
#define MSVDX_VEC_H264_FE_SLICE0 UINT32_C(0x020c)
#define MSVDX_VEC_H264_FE_SLICE1 UINT32_C(0x0210)
#define MSVDX_VEC_H264_FE_SLICE2 UINT32_C(0x0218)
#define MSVDX_VEC_H264_BE_FOC0 UINT32_C(0x0250)
#define MSVDX_VEC_H264_BE_SPS0 UINT32_C(0x02d8)
#define MSVDX_VEC_H264_BE_COL_PIC0 UINT32_C(0x02f4)
#define MSVDX_VEC_H264_BE_COL_BASE UINT32_C(0x02f8)
#define MSVDX_VEC_H264_BE_LIST0 UINT32_C(0x033c)

static inline uint32_t pb_bf(uint32_t val, uint32_t mask, unsigned shift)
{
    return (val & mask) << shift;
}

static inline uint32_t msvdx_pack_pic_size(uint32_t width_px, uint32_t height_px)
{
    return (((height_px - 1u) & 0xfffu) << 12) | ((width_px - 1u) & 0xfffu);
}

static inline uint32_t msvdx_pack_operating_mode(uint8_t stride_mode, uint32_t profile,
                                                 uint32_t codec_mode, uint32_t async_mode,
                                                 uint32_t chroma_fmt)
{
    return (((uint32_t)stride_mode & 7u) << 24) | ((profile & 3u) << 20) |
           ((codec_mode & 7u) << 16) | ((async_mode & 3u) << 13) | ((chroma_fmt & 1u) << 12);
}

static inline uint32_t msvdx_pack_entdec_ctrl(uint32_t profile, uint32_t codec_mode)
{
    return ((profile & 3u) << 3) | (codec_mode & 7u);
}
#endif
