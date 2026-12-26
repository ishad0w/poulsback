// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * The register packing and the order of the commands follow AOSP psb_video's
 * src/mrst/psb_MPEG4.c, which carries:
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

/* ISO/IEC 14496-2 Table 7-1 default intra quantizer matrix (raster order). */
static const uint8_t mpeg4_default_intra_iq[64] = {
    8,  17, 18, 19, 21, 23, 25, 27, 17, 18, 19, 21, 23, 25, 27, 28, 20, 21, 22, 23, 24, 26,
    28, 30, 21, 22, 23, 24, 26, 28, 30, 32, 22, 23, 24, 26, 28, 30, 32, 35, 23, 24, 26, 28,
    30, 32, 35, 38, 25, 26, 28, 30, 32, 35, 38, 41, 27, 28, 30, 32, 35, 38, 41, 45,
};

/* ISO/IEC 14496-2 Table 7-2 default non-intra quantizer matrix (raster order). */
static const uint8_t mpeg4_default_non_intra_iq[64] = {
    16, 17, 18, 19, 20, 21, 22, 23, 17, 18, 19, 20, 21, 22, 23, 24, 18, 19, 20, 21, 22, 23,
    24, 25, 19, 20, 21, 22, 23, 24, 26, 27, 20, 21, 22, 23, 25, 26, 27, 28, 21, 22, 23, 24,
    26, 27, 28, 30, 22, 23, 24, 26, 27, 28, 30, 31, 23, 24, 25, 27, 28, 30, 31, 33,
};

void pb_va_mpeg4_init_defaults(struct pb_va_context *c)
{
    memcpy(c->iq_non_intra, mpeg4_default_non_intra_iq, sizeof(c->iq_non_intra));
    memcpy(c->iq_intra, mpeg4_default_intra_iq, sizeof(c->iq_intra));
}

struct mpeg4_pic_state {
    uint16_t mb_w;
    uint16_t mb_h;
    uint16_t last_mb;
    uint16_t tir_bits;
    uint8_t coding;
    uint8_t quant_prec;
    uint8_t rm_zeros;
    bool short_hdr;
    bool emit_gmc;
    bool scan_resync;
    bool resync_handled;
    bool refuse_packets; /* scan_resync and (B-VOP or not Simple profile) */
    uint32_t va_slices;
    uint32_t disp_coded_size;
    uint32_t op_mode;
    uint32_t entdec_ctrl;
    uint32_t slice_params;
    uint32_t fe_hdr[4]; /* FE_SPS0, FE_VOP_SPS0, FE_PICSH_PPS0, FE_VOP_PPS0 */
    uint32_t be_sps[2]; /* BE_SPS0, BE_SPS1 */
    uint32_t be_vop[4]; /* BE_VOP_SPS0, BE_VOP_SPS1, BE_VOP_PPS0, BE_PICSH_PPS0 */
    uint32_t gmc[2];    /* BE_GMC_X, BE_GMC_Y */
    uint32_t tr[2];     /* BE_VOP_TRB, BE_VOP_TRD */
    uint32_t ref_addrs[4];
    uint32_t col_va[2]; /* [0]=target colocated, [1]=ref colocated */
    uint32_t save_va;
    uint32_t restore_va;
};

_Static_assert(sizeof(struct mpeg4_pic_state) <= PB_VA_CODEC_STATE_BYTES, "mpeg4 state fits");

static VAStatus pick_ref_surface(struct pb_va_pic_job *job, VASurfaceID id, bool required,
                                 bool optional, struct pb_va_surface **out)
{
    struct pb_va_surface *s = (required || optional) ? pb_va_lookup_ref(job->drv, job->target, id,
                                                                        job->target->aligned_height)
                                                     : NULL;
    /* An optional one may be absent (the target stands in), but never of another layout. */
    if (!s && (required || (optional && pb_va_lookup_surface(job->drv, id))))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!s)
        s = job->target;
    if (!pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, s->bo.handle, false))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *out = s;
    return VA_STATUS_SUCCESS;
}

static VAStatus resolve_mpeg4_refs(struct pb_va_pic_job *job,
                                   const VAPictureParameterBufferMPEG4 *pic, uint32_t col_bytes,
                                   struct mpeg4_pic_state *st)
{
    uint32_t coding = pic->vop_fields.bits.vop_coding_type & 3u;
    struct pb_va_surface *fwd = NULL, *bwd = NULL, *col_ref;
    VAStatus va_st;

    va_st = pick_ref_surface(job, pic->forward_reference_picture, coding == 1u || coding == 2u,
                             coding == 3u, &fwd);
    if (va_st != VA_STATUS_SUCCESS)
        return va_st;
    va_st =
        pick_ref_surface(job, pic->backward_reference_picture, coding == 2u, coding == 3u, &bwd);
    if (va_st != VA_STATUS_SUCCESS)
        return va_st;

    /* Direct mode reads the backward anchor's co-located macroblocks (ISO/IEC 14496-2 7.7.2.2).
     * REF_PIC_BASES takes the reference decoded last in [0..1] and the older one in [2..3]. With
     * the forward one first, forward macroblocks of a B-VOP read the backward anchor on a Poulsbo
     * board. */
    col_ref = (coding == 2u) ? bwd : fwd;
    if (!pb_va_ensure_colocated(job->drv, job->target, col_bytes, job->bos, &job->bo_count, true) ||
        !pb_va_ensure_colocated(job->drv, col_ref, col_bytes, job->bos, &job->bo_count, false))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    pb_va_set_ref_pair(&st->ref_addrs[0], (coding == 2u) ? bwd : fwd);
    pb_va_set_ref_pair(&st->ref_addrs[2], (coding == 2u) ? fwd : bwd);
    st->col_va[0] = job->target->colocated_bo.gpu_va;
    st->col_va[1] = col_ref->colocated_bo.gpu_va;
    return VA_STATUS_SUCCESS;
}

static uint32_t ceil_log2_u32(uint32_t v)
{
    uint32_t n = 1u;
    if (v <= 1u)
        return 1u;
    v -= 1u;
    while (v >>= 1)
        ++n;
    return n;
}

static uint32_t pack_bits(const uint32_t *vals, const uint8_t *shifts, const uint16_t *masks,
                          size_t count)
{
    uint32_t acc = 0u;
    size_t i;
    for (i = 0; i < count; ++i)
        acc |= pb_bf(vals[i], masks[i], shifts[i]);
    return acc;
}

static void pack_mpeg4_regs(const struct pb_va_context *c, const struct pb_va_surface *target,
                            const VAPictureParameterBufferMPEG4 *pic, uint32_t mb_w, uint32_t mb_h,
                            struct mpeg4_pic_state *st)
{
    uint32_t hw_prof = (c->profile == VAProfileMPEG4AdvancedSimple) ? 2u : 0u;
    uint32_t coding = pic->vop_fields.bits.vop_coding_type & 3u;
    uint32_t short_hdr = pic->vol_fields.bits.short_video_header ? 1u : 0u;
    uint32_t interlaced = pic->vol_fields.bits.interlaced ? 1u : 0u;
    uint32_t gmc_en = (pic->vol_fields.bits.sprite_enable == 2u) ? 1u : 0u;
    uint32_t gmc_pts = pic->no_of_sprite_warping_points ? 1u : 0u; /* see mpeg4_gmc_supported */
    uint32_t rnd =
        (coding == 0u || coding == 2u) ? 0u : (pic->vop_fields.bits.vop_rounding_type & 1u);

    st->mb_w = (uint16_t)mb_w;
    st->mb_h = (uint16_t)mb_h;
    st->last_mb = (uint16_t)(((mb_h - 1u) << 8) | (mb_w - 1u));
    st->coding = (uint8_t)coding;
    st->quant_prec =
        (pic->quant_precision >= 3u && pic->quant_precision <= 9u) ? pic->quant_precision : 5u;
    st->tir_bits = (uint16_t)ceil_log2_u32(
        pic->vop_time_increment_resolution ? pic->vop_time_increment_resolution : 1u);
    {
        uint32_t fc_f = pic->vop_fcode_forward ? (pic->vop_fcode_forward & 7u) : 1u;
        uint32_t fc_b = pic->vop_fcode_backward ? (pic->vop_fcode_backward & 7u) : 1u;
        uint32_t fc_max = fc_f > fc_b ? fc_f : fc_b;
        if (coding == 0u)
            st->rm_zeros = 16u;
        else if (coding == 2u)
            st->rm_zeros = (uint8_t)((15u + fc_max) > 17u ? (15u + fc_max) : 17u);
        else
            st->rm_zeros = (uint8_t)(15u + fc_f);
    }
    st->short_hdr = short_hdr != 0u;
    st->scan_resync = !st->short_hdr && !pic->vol_fields.bits.resync_marker_disable &&
                      !pic->vol_fields.bits.data_partitioned;
    st->refuse_packets = st->scan_resync && (coding == 2u || c->profile != VAProfileMPEG4Simple);
    st->disp_coded_size = msvdx_pack_pic_size(mb_w * 16u, mb_h * 16u);
    st->op_mode =
        msvdx_pack_operating_mode(target->stride_mode, hw_prof, MSVDX_CODEC_MODE_MPEG4, 1u, 1u) |
        (interlaced << 11);
    st->entdec_ctrl = msvdx_pack_entdec_ctrl(hw_prof, MSVDX_CODEC_MODE_MPEG4);

    st->fe_hdr[0] = (short_hdr << 10) | ((hw_prof & 7u) << 8) | ((mb_w - 1u) & 0x7fu);
    {
        const uint32_t v[] = {mb_h - 1u,
                              st->quant_prec,
                              gmc_pts,
                              gmc_en,
                              pic->vol_fields.bits.reversible_vlc,
                              pic->vol_fields.bits.data_partitioned,
                              interlaced};
        static const uint8_t sh[] = {9, 5, 4, 3, 2, 1, 0};
        static const uint16_t mk[] = {0x7f, 0xf, 1, 1, 1, 1, 1};
        st->fe_hdr[1] = pack_bits(v, sh, mk, 7u);
    }
    st->fe_hdr[2] = (((uint32_t)pic->num_macroblocks_in_gob & 0x1ffu) << 6) |
                    (((uint32_t)pic->num_gobs_in_vop & 0x1fu) << 1) | (coding & 1u);
    {
        const uint32_t v[] = {pic->vop_fields.bits.backward_reference_vop_coding_type,
                              pic->vop_fcode_backward, pic->vop_fcode_forward,
                              pic->vop_fields.bits.intra_dc_vlc_thr, coding};
        static const uint8_t sh[] = {27, 24, 21, 18, 16};
        static const uint16_t mk[] = {3, 7, 7, 7, 3};
        st->fe_hdr[3] = pack_bits(v, sh, mk, 5u);
    }

    st->be_sps[0] = (short_hdr << 2) | (hw_prof & 7u);
    st->be_sps[1] = (((mb_w - 1u) & 0x7fu) << 7) | ((mb_h - 1u) & 0x7fu);
    if (!short_hdr) {
        const uint32_t s1v[] = {pic->vol_fields.bits.sprite_warping_accuracy, gmc_pts, gmc_en,
                                pic->vol_fields.bits.data_partitioned, interlaced};
        static const uint8_t s1s[] = {4, 3, 2, 1, 0};
        static const uint16_t s1m[] = {3, 1, 1, 1, 1};
        const uint32_t p0v[] = {pic->vop_fcode_backward,
                                pic->vop_fcode_forward,
                                pic->vop_fields.bits.alternate_vertical_scan_flag,
                                pic->vop_fields.bits.top_field_first,
                                rnd,
                                coding};
        static const uint8_t p0s[] = {8, 5, 4, 3, 2, 0};
        static const uint16_t p0m[] = {7, 7, 1, 1, 1, 3};
        st->be_vop[0] = ((pic->vol_fields.bits.quant_type & 1u) << 2) |
                        ((pic->vol_fields.bits.obmc_disable & 1u) << 1) |
                        (pic->vol_fields.bits.quarter_sample & 1u);
        st->be_vop[1] = pack_bits(s1v, s1s, s1m, 5u);
        st->be_vop[2] = pack_bits(p0v, p0s, p0m, 6u);
        if (gmc_en && coding == 3u) {
            st->emit_gmc = true;
            st->gmc[0] = (uint32_t)pic->sprite_trajectory_du[0] & 0x3fffu;
            st->gmc[1] = (uint32_t)pic->sprite_trajectory_dv[0] & 0x3fffu;
        }
    } else {
        st->be_vop[2] = (1u << 5) |
                        ((pic->vop_fields.bits.alternate_vertical_scan_flag & 1u) << 4) |
                        ((pic->vop_fields.bits.top_field_first & 1u) << 3) | coding;
        st->be_vop[3] = coding & 1u;
    }
    st->tr[0] = (uint32_t)pic->TRB & 0xffffu;
    st->tr[1] = (uint32_t)pic->TRD & 0xffffu;
    {
        const uint32_t spv[] = {rnd, pic->vol_fields.bits.sprite_warping_accuracy,
                                pic->vol_fields.bits.quarter_sample, 2u, coding};
        static const uint8_t sps[] = {22, 17, 16, 2, 0};
        static const uint16_t spm[] = {1, 0x1f, 1, 3, 3};
        st->slice_params = pack_bits(spv, sps, spm, 5u);
    }
}

/* MSVDX warps by one vector (BE_GMC_X/Y), so it decodes translational GMC only. A stream with more
 * warping points is refused from its first picture, I-VOPs included, so that a player with a
 * software fallback switches at once. */
static bool mpeg4_gmc_supported(const VAPictureParameterBufferMPEG4 *pic)
{
    return pic->vol_fields.bits.sprite_enable != 2u || pic->no_of_sprite_warping_points <= 1u;
}

static VAStatus mpeg4_prepare_pic(struct pb_va_pic_job *job, const void *pic_param,
                                  const void *iq_matrix, void *state_buf)
{
    const VAPictureParameterBufferMPEG4 *pic = pic_param;
    const VAIQMatrixBufferMPEG4 *iq = iq_matrix;
    struct mpeg4_pic_state *st = state_buf;
    uint32_t mb_w, mb_h, col_bytes;
    VAStatus va_st;

    memset(st, 0, sizeof(*st));
    if (!pic->vop_width || !pic->vop_height) {
        ++job->drv->counters.refused_dims;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    /* Both need front-end base registers that no job writes; the kernel refuses the enables. */
    if (pic->vol_fields.bits.data_partitioned || pic->vol_fields.bits.reversible_vlc) {
        ++job->drv->counters.refused_op;
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    if (!mpeg4_gmc_supported(pic)) {
        ++job->drv->counters.refused_mpeg4_gmc;
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    mb_w = ((uint32_t)pic->vop_width + 15u) / 16u;
    mb_h = ((uint32_t)pic->vop_height + 15u) / 16u;
    if (mb_w * 16u > job->target->aligned_width || mb_h * 16u > job->target->aligned_height ||
        mb_w > 128u || mb_h > 128u) {
        ++job->drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    {
        uint32_t pad_bytes = (mb_w + 13u) * (mb_h + 13u) * 192u;
        uint32_t lin_bytes = (mb_w * mb_h + 4u) * 200u;
        col_bytes = ((pad_bytes > lin_bytes ? pad_bytes : lin_bytes) + 4095u) & ~4095u;
    }
    va_st = resolve_mpeg4_refs(job, pic, col_bytes, st);
    if (va_st != VA_STATUS_SUCCESS)
        return va_st;

    /* The kernel points SAVE and RESTORE at its own state page, so the source stays 0. */
    if (!msvdx_cmd_lldma_build(&job->w, MSVDX_LLDMA_MPEG4_FE_SAVE, 0u, MSVDX_MPEG4_FE_STATE_BYTES,
                               0u, false, &st->save_va) ||
        !msvdx_cmd_lldma_build(&job->w, MSVDX_LLDMA_MPEG4_FE_RESTORE, 0u,
                               MSVDX_MPEG4_FE_STATE_BYTES, 0u, false, &st->restore_va))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    if (iq)
        pb_va_load_iq_pair(job->ctx, iq->load_non_intra_quant_mat, iq->non_intra_quant_mat,
                           iq->load_intra_quant_mat, iq->intra_quant_mat);
    pack_mpeg4_regs(job->ctx, job->target, pic, mb_w, mb_h, st);
    return VA_STATUS_SUCCESS;
}

struct mpeg4_rendec_span {
    uint32_t dest_reg;
    const uint32_t *words;
    uint32_t count;
};

static bool emit_rendec_spans(struct msvdx_cmd_writer *w, const struct mpeg4_rendec_span *spans,
                              size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i)
        if (spans[i].count &&
            !pb_va_emit_rendec_words(w, spans[i].dest_reg, spans[i].words, spans[i].count))
            return false;
    return true;
}

static bool emit_mpeg4_slice_tail(struct pb_va_pic_job *job, const struct mpeg4_pic_state *st,
                                  uint32_t mb_num, uint32_t quant_scale)
{
    uint32_t mb_x = mb_num % st->mb_w;
    uint32_t mb_y = mb_num / st->mb_w;
    uint32_t fe_slice0 = ((quant_scale & 0x1ffu) << 14) | ((mb_y & 0x7fu) << 7) | (mb_x & 0x7fu);
    uint32_t be_slice_tr[3] = {((mb_y & 0x7fu) << 7) | (mb_x & 0x7fu), st->tr[0], st->tr[1]};
    const struct mpeg4_rendec_span blk1[2] = {
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_PARAM_BASE), &st->col_va[0], 1u},
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_COLPARAM_BASE), &st->col_va[1], 1u},
    };
    const struct mpeg4_rendec_span blk2[6] = {
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_SPS0), st->be_sps, 2u},
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_VOP_SPS0), st->be_vop, st->short_hdr ? 4u : 3u},
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_GMC_X), st->gmc, st->emit_gmc ? 2u : 0u},
        {MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_SLICE0), be_slice_tr, 3u},
        {MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS), &st->slice_params, 1u},
        {MSVDX_BE_VEC_REG(MSVDX_VEC_ENTDEC_BE_CTRL), &st->entdec_ctrl, 1u},
    };

    if (!msvdx_cmd_rendec_begin(&job->w) || !emit_rendec_spans(&job->w, blk1, 2u) ||
        !pb_va_emit_display_prefix(&job->w, st->disp_coded_size, st->disp_coded_size, st->op_mode,
                                   job->target) ||
        !msvdx_cmd_rendec_chunk_end(&job->w) ||
        !pb_va_emit_rendec_words(&job->w, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES), st->ref_addrs,
                                 4u) ||
        !msvdx_cmd_rendec_end(&job->w))
        return false;

    {
        struct pb_va_reg_pair fe_regs[6] = {
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_SLICE0), fe_slice0},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_ENTDEC_FE_CTRL), st->entdec_ctrl},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_SPS0), st->fe_hdr[0]},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_VOP_SPS0), st->fe_hdr[1]},
        };
        uint32_t fe_n = 4u;
        if (st->short_hdr) {
            fe_regs[fe_n].reg = MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_PICSH_PPS0);
            fe_regs[fe_n++].val = st->fe_hdr[2];
        }
        fe_regs[fe_n].reg = MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_VOP_PPS0);
        fe_regs[fe_n++].val = st->fe_hdr[3];
        if (!pb_va_emit_reg_pairs(&job->w, fe_regs, fe_n))
            return false;
    }

    if (!msvdx_cmd_rendec_begin(&job->w) || !emit_rendec_spans(&job->w, blk2, 6u) ||
        !msvdx_cmd_rendec_end(&job->w) ||
        !pb_va_emit_iq_ram(&job->w, job->ctx->iq_non_intra, job->ctx->iq_intra))
        return false;

    return msvdx_cmd_end_slice(&job->w, job->ctx->hw_context_id, st->op_mode, 0u, st->last_mb, 0u);
}

static bool read_bs_bits(const uint8_t *bs, uint32_t total_bits, uint32_t *pos, uint32_t n,
                         uint32_t *out)
{
    uint32_t i, v = 0u;
    if (!n || n > 24u || *pos > total_bits || n > total_bits - *pos)
        return false;
    for (i = 0u; i < n; ++i) {
        uint32_t b = *pos + i;
        v = (v << 1) | (((uint32_t)bs[b >> 3] >> (7u - (b & 7u))) & 1u);
    }
    *pos += n;
    *out = v;
    return true;
}

static bool skip_resync_hec(const uint8_t *bs, uint32_t total_bits, uint32_t *bp,
                            const struct mpeg4_pic_state *st)
{
    uint32_t bit = 1u, v = 0u, vct = 0u, cnt = 0u;
    while (bit && cnt++ < 32u)
        if (!read_bs_bits(bs, total_bits, bp, 1u, &bit))
            return false;
    if (bit || !read_bs_bits(bs, total_bits, bp, 1u, &v) || !v ||
        !read_bs_bits(bs, total_bits, bp, st->tir_bits, &v) ||
        !read_bs_bits(bs, total_bits, bp, 1u, &v) || !v ||
        !read_bs_bits(bs, total_bits, bp, 2u, &vct) || vct != st->coding ||
        !read_bs_bits(bs, total_bits, bp, 3u, &v))
        return false;
    if (vct != 0u && !read_bs_bits(bs, total_bits, bp, 3u, &v))
        return false;
    if (vct == 2u && !read_bs_bits(bs, total_bits, bp, 3u, &v))
        return false;
    return true;
}

/* A byte-aligned video packet header (ISO/IEC 14496-2 6.2.5.2) at bs[byte_off]. */
static bool parse_video_packet_hdr(const uint8_t *bs, uint32_t bs_size, uint32_t byte_off,
                                   const struct mpeg4_pic_state *st, uint32_t mb_bits,
                                   uint32_t mb_total, uint32_t prev_mb, uint32_t *mb_out,
                                   uint32_t *qs_out, uint32_t *end_bit_out)
{
    uint32_t total_bits = bs_size * 8u, bp = byte_off * 8u + 16u, zeros = 16u;
    uint32_t bit = 0u, mb_num = 0u, qs = 0u, hec = 0u;
    while (zeros <= 22u && read_bs_bits(bs, total_bits, &bp, 1u, &bit) && !bit)
        ++zeros;
    if (!bit || zeros != st->rm_zeros)
        return false;
    if (!read_bs_bits(bs, total_bits, &bp, mb_bits, &mb_num) || mb_num <= prev_mb ||
        mb_num >= mb_total || !read_bs_bits(bs, total_bits, &bp, st->quant_prec, &qs) || !qs ||
        !read_bs_bits(bs, total_bits, &bp, 1u, &hec))
        return false;
    if (hec && !skip_resync_hec(bs, total_bits, &bp, st))
        return false;
    if (bp >= total_bits)
        return false;
    *mb_out = mb_num;
    *qs_out = qs;
    *end_bit_out = bp;
    return true;
}

static bool emit_mpeg4_packet(struct pb_va_pic_job *job, const struct mpeg4_pic_state *st,
                              uint32_t bs_va, uint32_t bs_len, uint32_t bit_off, uint32_t mb_num,
                              uint32_t qs)
{
    return bs_len > 0u &&
           pb_va_begin_slice_std(job, st->slice_params, st->save_va, st->restore_va, bs_va, bs_len,
                                 bit_off, 0u, true) &&
           emit_mpeg4_slice_tail(job, st, mb_num, qs);
}

/* Guard: a firmware the driver no longer loads panicked without CMD_FAILED on a B-VOP split into
 * video packets (measured on one GMA 500 machine), a wedge until reboot, while Simple-profile I/P
 * packets decode. Not measured with the built-in firmware. A VOP with video packets is refused
 * before its submission when it is a B-VOP or the context is not Simple, so a packetized Advanced
 * Simple stream fails at its first such VOP instead of losing only its B-VOPs. */
static int refuse_mpeg4_packets(struct pb_va_pic_job *job)
{
    ++job->drv->counters.refused_mpeg4_packets;
    job->refusal = VA_STATUS_ERROR_DECODING_ERROR;
    return -1;
}

/* One MSVDX slice per video packet of the VOP. 1: emitted; 0: no packets, the caller emits the VOP;
 * -1: refused or full. */
static int emit_mpeg4_resync_packets(struct pb_va_pic_job *job, const struct mpeg4_pic_state *st,
                                     const VASliceParameterBufferMPEG4 *sp, uint32_t bs_gpu_va,
                                     uint32_t bs_size)
{
    const uint8_t *bs;
    uint32_t mb_total = (uint32_t)st->mb_w * st->mb_h;
    uint32_t mb_bits = ceil_log2_u32(mb_total);
    uint32_t cur_byte = 0u, cur_bit = sp->macroblock_offset, cur_mb = sp->macroblock_number;
    uint32_t cur_qs = (uint32_t)sp->quant_scale, pos, emitted = 0u;

    if (!st->scan_resync || sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL || bs_size < 8u ||
        !job->slice_data)
        return 0;
    bs = job->slice_data;

    for (pos = 1u; pos + 3u < bs_size; ++pos) {
        uint32_t next_mb = 0u, next_qs = 0u, end_bit = 0u;
        if (bs[pos] != 0u || bs[pos + 1u] != 0u)
            continue;
        if (!parse_video_packet_hdr(bs, bs_size, pos, st, mb_bits, mb_total, cur_mb, &next_mb,
                                    &next_qs, &end_bit))
            continue;
        if (st->refuse_packets)
            return refuse_mpeg4_packets(job);
        if (pos <= cur_byte || !emit_mpeg4_packet(job, st, bs_gpu_va + cur_byte, pos - cur_byte,
                                                  cur_bit, cur_mb, cur_qs))
            return -1;
        cur_byte = (end_bit / 8u) & ~3u;
        cur_bit = end_bit - cur_byte * 8u;
        cur_mb = next_mb;
        cur_qs = next_qs;
        ++emitted;
        pos = (end_bit / 8u > pos + 2u) ? (end_bit / 8u) : (pos + 2u);
    }
    if (!emitted)
        return 0;
    if (bs_size <= cur_byte || !emit_mpeg4_packet(job, st, bs_gpu_va + cur_byte, bs_size - cur_byte,
                                                  cur_bit, cur_mb, cur_qs))
        return -1;
    return 1;
}

static bool mpeg4_end_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                            uint32_t slice_idx)
{
    struct mpeg4_pic_state *st = (struct mpeg4_pic_state *)state_buf;
    const VASliceParameterBufferMPEG4 *sp = (const VASliceParameterBufferMPEG4 *)param;
    (void)slice_idx;
    if (st->resync_handled) {
        st->resync_handled = false;
        return true;
    }
    return emit_mpeg4_slice_tail(job, st, sp->macroblock_number, (uint32_t)sp->quant_scale);
}

static bool mpeg4_begin_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                              uint32_t bs_gpu_va, uint32_t bs_size)
{
    struct mpeg4_pic_state *st = state_buf;
    const VASliceParameterBufferMPEG4 *sp = param;
    int split;
    /* One VA slice element per packet. A later submission of a split picture (first_slice > 0) is
     * past the first element. */
    if ((st->va_slices++ || job->first_slice) && st->refuse_packets) {
        (void)refuse_mpeg4_packets(job);
        return false;
    }
    if (sp->macroblock_number >= (uint32_t)st->mb_w * st->mb_h)
        return false; /* a slice outside the picture; the kernel would refuse its job */
    /* The packet scan reads one VA slice's bytes. A VOP sent in fragments is refused, or the front
     * end would read its packet headers as macroblocks. */
    if (st->scan_resync && sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
        return false;
    split = emit_mpeg4_resync_packets(job, st, sp, bs_gpu_va, bs_size);
    if (split < 0)
        return false;
    if (split > 0) {
        st->resync_handled = true;
        return true;
    }
    st->resync_handled = false;
    /* The VLC set is the context's, so the upload may be skipped after a job of the same
     * context. */
    return pb_va_begin_slice_std(job, st->slice_params, st->save_va, st->restore_va, bs_gpu_va,
                                 bs_size, sp->macroblock_offset, 0u, true);
}

const struct pb_va_codec_ops pb_va_mpeg4_ops = {
    sizeof(VAPictureParameterBufferMPEG4),
    sizeof(VAIQMatrixBufferMPEG4),
    sizeof(VASliceParameterBufferMPEG4),
    mpeg4_prepare_pic,
    mpeg4_begin_slice,
    mpeg4_end_slice,
};
