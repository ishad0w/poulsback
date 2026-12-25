// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * The register packing and the order of the commands follow AOSP psb_video's
 * src/mrst/psb_MPEG2.c, which carries:
 *
 * Copyright (c) 2011 Intel Corporation. All Rights Reserved.
 * Copyright (c) Imagination Technologies Limited, UK
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include "msvdx_regs.h"
#include "poulsback_va.h"
#include <string.h>

/* ISO/IEC 13818-2 Figure 7-2 inverse zigzag scan: raster index -> zigzag index. */
static const uint8_t mpeg2_zigzag_rank[64] = {
    0,  1,  5,  6,  14, 15, 27, 28, 2,  4,  7,  13, 16, 26, 29, 42, 3,  8,  12, 17, 25, 30,
    41, 43, 9,  11, 18, 24, 31, 40, 44, 53, 10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38,
    46, 51, 55, 60, 21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63,
};

/* ISO/IEC 13818-2 section 6.3.7 default intra quantizer matrix (raster order). */
static const uint8_t mpeg2_default_intra_iq[64] = {
    8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34,
    34, 38, 22, 22, 26, 27, 29, 34, 37, 40, 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32,
    35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

void pb_va_mpeg2_init_defaults(struct pb_va_context *c)
{
    memset(c->iq_non_intra, 16, sizeof(c->iq_non_intra));
    memcpy(c->iq_intra, mpeg2_default_intra_iq, sizeof(c->iq_intra));
}

static void zigzag_to_raster(uint8_t dst[64], const uint8_t src[64])
{
    unsigned i;
    for (i = 0; i < 64u; ++i)
        dst[i] = src[mpeg2_zigzag_rank[i]];
}

void pb_va_load_iq_pair(struct pb_va_context *c, int load_non_intra, const uint8_t non_intra[64],
                        int load_intra, const uint8_t intra[64])
{
    if (load_non_intra)
        zigzag_to_raster(c->iq_non_intra, non_intra);
    if (load_intra)
        zigzag_to_raster(c->iq_intra, intra);
}

struct mpeg2_pic_state {
    uint32_t coding_type;
    uint32_t first_field;
    uint32_t disp_coded_size;
    uint32_t op_mode;
    uint32_t fe_pps[2];
    uint32_t be_hdr[5]; /* BE_SPS0, BE_SPS1, BE_PPS0, BE_PPS1, BE_PPS2 */
    uint32_t slice_params;
    uint16_t last_mb;
    uint32_t ref_addrs[4];
    uint32_t prev_vpos;
};

_Static_assert(sizeof(struct mpeg2_pic_state) <= PB_VA_CODEC_STATE_BYTES, "mpeg2 state fits");

static bool emit_rendec_block_words(struct msvdx_cmd_writer *w, uint32_t dest_reg,
                                    const uint32_t *words, uint32_t count)
{
    return msvdx_cmd_rendec_begin(w) && pb_va_emit_rendec_words(w, dest_reg, words, count) &&
           msvdx_cmd_rendec_end(w);
}

static bool emit_mpeg2_slice_tail(struct pb_va_context *c, struct pb_va_surface *target,
                                  struct msvdx_cmd_writer *w, const struct mpeg2_pic_state *st,
                                  const VASliceParameterBufferMPEG2 *sp, uint32_t *prev_vpos)
{
    uint32_t first_in_row = (*prev_vpos != (uint32_t)sp->slice_vertical_position) ? 1u : 0u;
    uint32_t vpos = (uint32_t)sp->slice_vertical_position & 0x7fu;
    uint32_t qscale = (uint32_t)sp->quantiser_scale_code & 0x1fu;
    uint32_t fe_slice = (first_in_row << 28) | (vpos << 21) | (qscale << 16);
    uint32_t be_slice = (first_in_row << 13) | (vpos << 5) | qscale;
    uint32_t entdec = msvdx_pack_entdec_ctrl(1u, MSVDX_CODEC_MODE_MPEG2);
    struct pb_va_reg_pair entdec_fe = {MSVDX_FE_VEC_REG(MSVDX_VEC_ENTDEC_FE_CTRL), entdec};

    if (!st->first_field) {
        be_slice |= UINT32_C(1) << 14;
        if (st->coding_type == 2u && target->mpeg2_first_field_type == 1u)
            be_slice |= UINT32_C(1) << 15;
    } else {
        target->mpeg2_first_field_type = (uint8_t)st->coding_type;
    }
    *prev_vpos = (uint32_t)sp->slice_vertical_position;

    {
        const struct pb_va_reg_pair fe_regs[3] = {
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG2_FE_PPS0), st->fe_pps[0]},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG2_FE_PPS1), st->fe_pps[1]},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG2_FE_SLICE), fe_slice},
        };
        const uint32_t be_hdr[6] = {
            st->be_hdr[0], st->be_hdr[1], st->be_hdr[2], st->be_hdr[3], st->be_hdr[4], be_slice,
        };
        if (!msvdx_cmd_rendec_begin(w) ||
            !pb_va_emit_display_prefix(w, st->disp_coded_size, st->disp_coded_size, st->op_mode,
                                       target) ||
            !msvdx_cmd_rendec_chunk_end(w) || !msvdx_cmd_rendec_end(w))
            return false;
        if (!emit_rendec_block_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES), st->ref_addrs,
                                     4u))
            return false;
        if (!pb_va_emit_reg_pairs(w, fe_regs, 3u) ||
            !emit_rendec_block_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG2_BE_SPS0), be_hdr, 6u))
            return false;
    }
    if (!emit_rendec_block_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS), &st->slice_params,
                                 1u))
        return false;
    if (!pb_va_emit_iq_ram(w, c->iq_non_intra, c->iq_intra))
        return false;
    if (!pb_va_emit_reg_pairs(w, &entdec_fe, 1u) ||
        !emit_rendec_block_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_ENTDEC_BE_CTRL), &entdec, 1u))
        return false;
    return msvdx_cmd_end_slice(w, c->hw_context_id, st->op_mode, 0u, st->last_mb, 0u);
}

static bool lookup_mpeg2_ref(struct pb_va_driver *drv, const struct pb_va_surface *target,
                             VASurfaceID id, struct pb_va_submit_bo *bos, uint32_t *bo_count,
                             struct pb_va_surface **out)
{
    struct pb_va_surface *s = pb_va_lookup_ref(drv, target, id, target->aligned_height);
    if (!s || !pb_va_bo_list_add(bos, bo_count, PB_VA_SUBMIT_MAX_BOS, s->bo.handle, false)) {
        ++drv->counters.refused_op;
        return false;
    }
    *out = s;
    return true;
}

/* ISO/IEC 13818-2 6.3.3: an interlaced sequence has 2*ceil(h/32) macroblock rows, a progressive one
 * ceil(h/16). VA does not carry progressive_sequence, so a picture counts as interlaced when it is
 * a field picture or not a progressive frame, or when a slice starts in the row only that count
 * has. */
static uint32_t mpeg2_mb_rows(const VAPictureParameterBufferMPEG2 *pic, uint32_t max_vpos)
{
    uint32_t rows16 = ((uint32_t)pic->vertical_size + 15u) / 16u;
    uint32_t rows32 = (((uint32_t)pic->vertical_size + 31u) / 32u) * 2u;
    if (!pic->picture_coding_extension.bits.progressive_frame ||
        pic->picture_coding_extension.bits.picture_structure != 3u || max_vpos >= rows16)
        return rows32;
    return rows16;
}

static VAStatus setup_mpeg2_pic(struct pb_va_driver *drv, struct pb_va_surface *target,
                                const VAPictureParameterBufferMPEG2 *pic, uint32_t max_vpos,
                                struct pb_va_submit_bo *bos, uint32_t *bo_count,
                                struct mpeg2_pic_state *st)
{
    uint32_t mb_w, mb_h, coded_w, coded_h, f_code, ext_dc, ext_ps, ext_tff, ext_fpfd, ext_cmv,
        ext_qst, ext_ivlc, ext_alt;
    struct pb_va_surface *fwd = NULL, *bwd = NULL;

    memset(st, 0, sizeof(*st));
    if (pic->picture_coding_type < 1 || pic->picture_coding_type > 4) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (!pic->horizontal_size || !pic->vertical_size) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    mb_w = ((uint32_t)pic->horizontal_size + 15u) / 16u;
    mb_h = mpeg2_mb_rows(pic, max_vpos);
    coded_w = mb_w * 16u;
    coded_h = mb_h * 16u;
    if (coded_w > target->aligned_width || coded_h > target->aligned_height || mb_w > 128u ||
        mb_h > 128u) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    /* A slice below the last row would stop the firmware (CMD_FAILED, panic). A field picture has
     * half the frame's rows. */
    if (max_vpos >=
        (pic->picture_coding_extension.bits.picture_structure == 3u ? mb_h : mb_h / 2u)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    st->coding_type = (uint32_t)pic->picture_coding_type;
    st->first_field = pic->picture_coding_extension.bits.is_first_field ? 1u : 0u;

    /* A stream's first frame: its P field reads only its I field. A client may name no
     * earlier frame as surface 0, which is never a surface. */
    if (st->coding_type == 2u && !st->first_field &&
        pic->picture_coding_extension.bits.picture_structure != 3u &&
        (pic->forward_reference_picture == VA_INVALID_SURFACE ||
         pic->forward_reference_picture == 0u))
        fwd = target;
    else if ((st->coding_type == 2u || st->coding_type == 3u) &&
             !lookup_mpeg2_ref(drv, target, pic->forward_reference_picture, bos, bo_count, &fwd))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (st->coding_type == 3u &&
        !lookup_mpeg2_ref(drv, target, pic->backward_reference_picture, bos, bo_count, &bwd))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    /* Slots a picture type does not read point at the target (never 0). */
    pb_va_set_ref_pair(&st->ref_addrs[0], target);
    pb_va_set_ref_pair(&st->ref_addrs[2], target);
    if (st->coding_type == 2u) {
        if (st->first_field) {
            pb_va_set_ref_pair(&st->ref_addrs[0], fwd);
        } else {
            pb_va_set_ref_pair(&st->ref_addrs[0], target);
            pb_va_set_ref_pair(&st->ref_addrs[2], fwd);
        }
    } else if (st->coding_type == 3u) {
        pb_va_set_ref_pair(&st->ref_addrs[0], bwd);
        pb_va_set_ref_pair(&st->ref_addrs[2], fwd);
    }

    ext_dc = pic->picture_coding_extension.bits.intra_dc_precision & 3u;
    ext_ps = pic->picture_coding_extension.bits.picture_structure & 3u;
    ext_tff = pic->picture_coding_extension.bits.top_field_first ? 1u : 0u;
    ext_fpfd = pic->picture_coding_extension.bits.frame_pred_frame_dct ? 1u : 0u;
    ext_cmv = pic->picture_coding_extension.bits.concealment_motion_vectors ? 1u : 0u;
    ext_qst = pic->picture_coding_extension.bits.q_scale_type ? 1u : 0u;
    ext_ivlc = pic->picture_coding_extension.bits.intra_vlc_format ? 1u : 0u;
    ext_alt = pic->picture_coding_extension.bits.alternate_scan ? 1u : 0u;
    f_code = (uint32_t)pic->f_code & 0xffffu;

    st->disp_coded_size = msvdx_pack_pic_size(coded_w, coded_h);
    st->op_mode =
        msvdx_pack_operating_mode(target->stride_mode, 1u, MSVDX_CODEC_MODE_MPEG2, 1u, 1u);
    st->fe_pps[0] = (ext_alt << 9) | (ext_qst << 8) | (ext_dc << 6) | (ext_tff << 5) |
                    (ext_cmv << 4) | (ext_fpfd << 3) | (ext_ps << 1) | ext_ivlc;
    st->fe_pps[1] = (st->coding_type << 16) | f_code;
    st->be_hdr[0] = mb_w - 1u;
    st->be_hdr[1] = mb_h - 1u;
    st->be_hdr[2] = (ext_fpfd << 9) | (ext_qst << 8) | (ext_dc << 6) | (ext_alt << 3);
    st->be_hdr[3] = f_code;
    st->be_hdr[4] = (st->coding_type << 4) | (ext_tff << 3) | (ext_cmv << 2) | ext_ps;
    st->slice_params = ((((ext_ps ? ext_ps : 3u) - 1u) & 3u) << 2) |
                       (st->coding_type == 4u ? 0u : ((st->coding_type - 1u) & 3u));
    st->last_mb = (uint16_t)(((mb_h - 1u) << 8) | (mb_w - 1u));
    return VA_STATUS_SUCCESS;
}

/* max_vpos: the greatest row a slice of the picture starts in. prev_vpos: the row of the slice
 * before the job's first; UINT32_MAX when the job starts the picture. */
struct mpeg2_slice_scan {
    uint32_t first;
    uint32_t slices;
    uint32_t max_vpos;
    uint32_t prev_vpos;
};

static void mpeg2_scan_slice(void *arg, const void *param)
{
    struct mpeg2_slice_scan *scan = (struct mpeg2_slice_scan *)arg;
    const VASliceParameterBufferMPEG2 *sp = (const VASliceParameterBufferMPEG2 *)param;
    if ((uint32_t)sp->slice_vertical_position > scan->max_vpos)
        scan->max_vpos = (uint32_t)sp->slice_vertical_position;
    if (sp->slice_data_flag == VA_SLICE_DATA_FLAG_ALL ||
        sp->slice_data_flag == VA_SLICE_DATA_FLAG_END) {
        if (scan->slices < scan->first)
            scan->prev_vpos = (uint32_t)sp->slice_vertical_position;
        ++scan->slices;
    }
}

static VAStatus mpeg2_prepare_pic(struct pb_va_pic_job *job, const void *pic_param,
                                  const void *iq_matrix, void *state_buf)
{
    const VAPictureParameterBufferMPEG2 *pic = (const VAPictureParameterBufferMPEG2 *)pic_param;
    const VAIQMatrixBufferMPEG2 *iq = (const VAIQMatrixBufferMPEG2 *)iq_matrix;
    struct mpeg2_pic_state *st = (struct mpeg2_pic_state *)state_buf;
    struct mpeg2_slice_scan scan = {job->first_slice, 0u, 0u, UINT32_MAX};
    VAStatus va_st;
    if (!pb_va_visit_slice_params(job, sizeof(VASliceParameterBufferMPEG2), mpeg2_scan_slice,
                                  &scan)) {
        ++job->drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (iq)
        pb_va_load_iq_pair(job->ctx, iq->load_non_intra_quantiser_matrix,
                           iq->non_intra_quantiser_matrix, iq->load_intra_quantiser_matrix,
                           iq->intra_quantiser_matrix);
    va_st =
        setup_mpeg2_pic(job->drv, job->target, pic, scan.max_vpos, job->bos, &job->bo_count, st);
    if (va_st != VA_STATUS_SUCCESS)
        return va_st;
    st->prev_vpos = scan.prev_vpos;
    return VA_STATUS_SUCCESS;
}

static bool mpeg2_begin_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                              uint32_t bs_gpu_va, uint32_t bs_size)
{
    const VASliceParameterBufferMPEG2 *sp = (const VASliceParameterBufferMPEG2 *)param;
    (void)state_buf;
    /* The macroblocks must start inside the slice's data. */
    if (sp->macroblock_offset / 8u >= bs_size || !msvdx_cmd_begin_slice_raw(&job->w))
        return false;
    return pb_va_emit_addr_defaults(job) && pb_va_emit_vlc_upload(&job->w, job->ctx, true) &&
           msvdx_cmd_bitstream_begin(&job->w, bs_gpu_va, bs_size, sp->macroblock_offset, 0u);
}

static bool mpeg2_end_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                            uint32_t slice_idx)
{
    struct mpeg2_pic_state *st = (struct mpeg2_pic_state *)state_buf;
    (void)slice_idx;
    return emit_mpeg2_slice_tail(job->ctx, job->target, &job->w, st,
                                 (const VASliceParameterBufferMPEG2 *)param, &st->prev_vpos);
}

const struct pb_va_codec_ops pb_va_mpeg2_ops = {
    sizeof(VAPictureParameterBufferMPEG2),
    sizeof(VAIQMatrixBufferMPEG2),
    sizeof(VASliceParameterBufferMPEG2),
    mpeg2_prepare_pic,
    mpeg2_begin_slice,
    mpeg2_end_slice,
};
