// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * The register packing, the intensity-compensation state and the order of the
 * commands follow AOSP psb_video's src/mrst/psb_VC1.c, which carries:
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
#include "msvdx_validate.h"
#include "msvdx_vlc_vc1.h"
#include "poulsback_va.h"
#include <string.h>

/* VC-1 pictures (SMPTE ST 421:2013) as MSVDX jobs. */

#define VC1_PAGE_BYTES 4096u

/* CODEC_PROFILE and ENTDEC_PROFILE. */
#define VC1_HW_PROF_SIMPLE 0u
#define VC1_HW_PROF_MAIN 1u
#define VC1_HW_PROF_ADVANCED 2u

#define VC1_HW_PTYPE_I 0u
#define VC1_HW_PTYPE_P 1u
#define VC1_HW_PTYPE_B 2u
#define VC1_HW_PTYPE_BI 3u

/* As the FCM code in the bitstream (ST 421 Table 41). */
#define VC1_HW_FCM_PROG 0u
#define VC1_HW_FCM_FRMI 2u
#define VC1_HW_FCM_FLDI 3u

/* 1 and 2 are the other way round than in VAMvMode. */
#define VC1_HW_MV_1MV 0u
#define VC1_HW_MV_1MV_HP_BILIN 1u
#define VC1_HW_MV_1MV_HP 2u
#define VC1_HW_MV_MIXED 3u
#define VC1_HW_MV_IC 4u

/* ST 421 Table 40, BFRACTION: numerator, denominator. */
static const uint8_t vc1_b_fractions[21][2] = {
    {1, 2}, {1, 3}, {2, 3}, {1, 4}, {3, 4}, {1, 5}, {2, 5}, {3, 5}, {4, 5}, {1, 6}, {5, 6},
    {1, 7}, {2, 7}, {3, 7}, {4, 7}, {5, 7}, {6, 7}, {1, 8}, {3, 8}, {5, 8}, {7, 8},
};

/* ST 421 Table 66: floor(256 / den + 0.5). */
static const uint16_t vc1_b_inv[8] = {256u, 128u, 85u, 64u, 51u, 43u, 37u, 32u};

/* ST 421 Table 105, FPTYPE: the types of the first and the second field. */
static const uint8_t vc1_fptype_first[8] = {0u, 0u, 1u, 1u, 2u, 2u, 3u, 3u};
static const uint8_t vc1_fptype_second[8] = {0u, 1u, 0u, 1u, 2u, 3u, 2u, 3u};

/* ST 421 Table 49: extended DMV range, horizontal and vertical. */
static const uint8_t vc1_dmv_ext_x[4] = {0u, 1u, 0u, 1u};
static const uint8_t vc1_dmv_ext_y[4] = {0u, 0u, 1u, 1u};

struct vc1_pic_state {
    struct msvdx_vc1_vlc_plan vlc_plan;
    uint32_t vlc_desc_va[MSVDX_VC1_VLC_SLOTS];
    uint32_t save_va, restore_va;
    uint32_t disp_size, coded_size, op_mode, entdec_ctrl;
    uint16_t last_mb, pic_mb_h;
    uint32_t slice_params, rmap_flags, rmap_y, rmap_uv;
    uint32_t ic_cur, ic_prev_back;
    uint8_t hw_fcm, hw_ptype, sr_flags;
    uint32_t bp_va, col_cur_va, col_ref_va;
    uint32_t ref_addrs[6]; /* [0..1]=target, [2..3]=fwd, [4..5]=bwd */
    uint32_t fe_base[6];   /* FE_SPS0, FE_PPS0(row=0), FE_PPS1, FE_PPS2, MVD_LITE0..1 */
    uint32_t be_sps[3];    /* BE_SPS0..2 */
    uint32_t be_pic[9];    /* BE_PPS2, BE_PPS0, BE_PPS1, BE_MVD0..5(row=0) */
    uint8_t tff, is_first_field, rangered;
    uint8_t ic_field, ic_scale1, ic_shift1, ic_scale2, ic_shift2;
    bool frame_ic; /* a frame P picture with intensity compensation */
    bool has_bitplane, descs_built;
};

_Static_assert(sizeof(struct vc1_pic_state) <= PB_VA_CODEC_STATE_BYTES, "vc1 state fits");

static uint32_t va_to_hw_profile(VAProfile profile)
{
    if (profile == VAProfileVC1Simple)
        return VC1_HW_PROF_SIMPLE;
    if (profile == VAProfileVC1Main)
        return VC1_HW_PROF_MAIN;
    return VC1_HW_PROF_ADVANCED;
}

static uint32_t va_to_hw_mvmode(uint32_t va_mv)
{
    if (va_mv == VAMvMode1MvHalfPel || va_mv == VAMvMode1MvHalfPelBilinear)
        return 3u - va_mv;
    return va_mv;
}

static bool decode_va_fcm(uint32_t hw_prof, uint32_t va_fcm, uint32_t *out)
{
    if (hw_prof != VC1_HW_PROF_ADVANCED) {
        *out = VC1_HW_FCM_PROG;
        return va_fcm == 0u;
    }
    if (va_fcm == 0u) {
        *out = VC1_HW_FCM_PROG;
        return true;
    }
    if (va_fcm == 1u) {
        *out = VC1_HW_FCM_FRMI;
        return true;
    }
    if (va_fcm == 2u) {
        *out = VC1_HW_FCM_FLDI;
        return true;
    }
    return false;
}

static bool va_seq_profile_matches(uint32_t hw_prof, uint32_t seq_prof)
{
    return seq_prof == (hw_prof == VC1_HW_PROF_ADVANCED ? 3u : hw_prof);
}

static VAStatus vc1_refuse(struct pb_va_driver *drv, VAStatus st)
{
    ++drv->counters.refused_op;
    return st;
}

static bool vc1_reduced_resolution(uint32_t hw_prof, const VAPictureParameterBufferVC1 *pic)
{
    return hw_prof != VC1_HW_PROF_ADVANCED && pic->sequence_fields.bits.multires &&
           pic->picture_resolution_index != 0u;
}

bool pb_va_vc1_is_skipped(VAProfile profile, const VAPictureParameterBufferVC1 *pic)
{
    uint32_t hw_prof = va_to_hw_profile(profile);
    uint32_t hw_fcm = 0u;
    if (!pic || !va_seq_profile_matches(hw_prof, pic->sequence_fields.bits.profile) ||
        vc1_reduced_resolution(hw_prof, pic) ||
        !decode_va_fcm(hw_prof, pic->picture_fields.bits.frame_coding_mode, &hw_fcm))
        return false;
    return hw_fcm != VC1_HW_FCM_FLDI && pic->picture_fields.bits.picture_type == 4u;
}

static uint32_t decode_va_condover(uint32_t hw_prof, uint32_t hw_ptype, uint32_t pquant,
                                   const VAPictureParameterBufferVC1 *p)
{
    bool intra = (hw_ptype == VC1_HW_PTYPE_I || hw_ptype == VC1_HW_PTYPE_BI);
    if (!p->sequence_fields.bits.overlap || hw_ptype == VC1_HW_PTYPE_B)
        return 0u;
    if (pquant >= 9u)
        return 2u; /* ALL */
    if (hw_prof != VC1_HW_PROF_ADVANCED || !intra)
        return 0u;
    /* VA has 0 NONE, 1 ALL, 2 SELECT; some callers pass the hardware's 0, 2, 3, which only 3 tells
     * apart. SELECT needs an OVERFLAGS bitplane, packed or raw (ST 421 7.1.1.29-30). */
    switch (p->conditional_overlap_flag & 3u) {
    case 0u:
        return 0u;
    case 1u:
        return 2u;
    case 2u:
        return (p->bitplane_present.flags.bp_overflags || p->raw_coding.flags.overflags) ? 3u : 2u;
    default:
        return 3u;
    }
}

static uint32_t compute_bitplane_mask(uint32_t hw_ptype, const VAPictureParameterBufferVC1 *p)
{
    uint32_t m = 0u;
    if (hw_ptype == VC1_HW_PTYPE_I || hw_ptype == VC1_HW_PTYPE_BI) {
        if (p->bitplane_present.flags.bp_overflags > p->raw_coding.flags.overflags)
            m |= 4u;
        if (p->bitplane_present.flags.bp_ac_pred > p->raw_coding.flags.ac_pred)
            m |= 2u;
        if (p->bitplane_present.flags.bp_field_tx > p->raw_coding.flags.field_tx)
            m |= 1u;
        return m;
    }
    if (hw_ptype == VC1_HW_PTYPE_P || hw_ptype == VC1_HW_PTYPE_B) {
        if (p->bitplane_present.flags.bp_skip_mb > p->raw_coding.flags.skip_mb)
            m |= 2u;
        if (hw_ptype == VC1_HW_PTYPE_P) {
            if (p->bitplane_present.flags.bp_mv_type_mb > p->raw_coding.flags.mv_type_mb)
                m |= 4u;
            return m;
        }
        if (p->bitplane_present.flags.bp_forward_mb > p->raw_coding.flags.forward_mb)
            m |= 4u;
        if (p->bitplane_present.flags.bp_direct_mb > p->raw_coding.flags.direct_mb)
            m |= 1u;
    }
    return m;
}

static uint32_t compute_scan_index(uint32_t hw_prof, uint32_t hw_fcm, uint32_t hw_ptype)
{
    if (hw_fcm == VC1_HW_FCM_FRMI)
        return 3u;
    if (hw_ptype == VC1_HW_PTYPE_I || hw_ptype == VC1_HW_PTYPE_BI)
        return 4u;
    if (hw_prof != VC1_HW_PROF_ADVANCED)
        return 0u;
    return hw_fcm == VC1_HW_FCM_PROG ? 1u : 2u;
}

static uint32_t compute_colocated_bytes(uint32_t frame_mbs)
{
    uint32_t single_min = (frame_mbs + 1u) * MSVDX_VC1_MB_PARAM_BYTES;
    uint32_t single_pg = (single_min + VC1_PAGE_BYTES - 1u) & ~(VC1_PAGE_BYTES - 1u);
    /* Each field has its own page-aligned half, so field 2 never overwrites field 1's
     * parameters. */
    return 2u * single_pg;
}

static void copy_ic_if(const struct pb_va_vc1_ic_slot *slot, bool second, uint8_t want,
                       uint8_t *out_ic, uint8_t *out_scale, uint8_t *out_shift)
{
    uint8_t tag = second ? slot->ic2 : slot->ic1;
    if (tag == want) {
        *out_ic = want;
        *out_scale = second ? slot->scale2 : slot->scale1;
        *out_shift = second ? slot->shift2 : slot->shift1;
    }
}

/* The intensity compensation of field FIELD (1 top, 2 bottom) of the forward reference; false if
 * neither stage of its slot carries it. commit_picture picks the stages: in a top-field-first
 * anchor the first P field's compensation of the top field is in stage 2 and of the bottom field in
 * stage 1, in a bottom-field-first one the other way round. Not measured: which stage applies when
 * both carry the field. */
static bool anchor_field_ic(const struct pb_va_vc1_ic_slot *slot, uint8_t field, uint8_t *scale,
                            uint8_t *shift)
{
    const bool stage2_first = field == 1u;
    if ((stage2_first ? slot->ic2 : slot->ic1) == field) {
        *scale = stage2_first ? slot->scale2 : slot->scale1;
        *shift = stage2_first ? slot->shift2 : slot->shift1;
        return true;
    }
    if ((stage2_first ? slot->ic1 : slot->ic2) == field) {
        *scale = stage2_first ? slot->scale1 : slot->scale2;
        *shift = stage2_first ? slot->shift1 : slot->shift2;
        return true;
    }
    return false;
}

static void compute_ic_prev_back(const struct pb_va_context *c, uint32_t hw_fcm, uint32_t hw_ptype,
                                 uint32_t tff, uint32_t is_first_field, bool rotate_on_first,
                                 uint8_t *prev_ic, uint8_t *prev_scale, uint8_t *prev_shift,
                                 uint8_t *back_ic, uint8_t *back_scale, uint8_t *back_shift)
{
    /* Reads c->vc1_ic only: the commit after a successful submission is its one writer. */
    const struct pb_va_vc1_ic_slot *ref = rotate_on_first ? c->vc1_ic[1] : c->vc1_ic[0];

    *prev_ic = *prev_scale = *prev_shift = 0u;
    *back_ic = *back_scale = *back_shift = 0u;
    if (hw_fcm != VC1_HW_FCM_FLDI)
        return;

    if (hw_ptype == VC1_HW_PTYPE_P) {
        bool use_ref1 = (tff != 0u) ? (is_first_field == 0u) : (is_first_field != 0u);
        uint8_t want = use_ref1 ? 2u : 1u;
        copy_ic_if(&ref[use_ref1 ? 1 : 0], false, want, prev_ic, prev_scale, prev_shift);
    } else if (hw_ptype == VC1_HW_PTYPE_B) {
        copy_ic_if(&ref[0], false, 1u, prev_ic, prev_scale, prev_shift);
        if (tff)
            copy_ic_if(&ref[0], true, 1u, back_ic, back_scale, back_shift);
        else
            copy_ic_if(&ref[1], false, 2u, back_ic, back_scale, back_shift);
    }
}

static VAStatus resolve_vc1_surface(struct pb_va_pic_job *job, VASurfaceID id, uint32_t coded_h,
                                    bool write, struct pb_va_surface **out)
{
    struct pb_va_surface *s = pb_va_lookup_ref(job->drv, job->target, id, coded_h);
    if (!s)
        return vc1_refuse(job->drv, VA_STATUS_ERROR_INVALID_SURFACE);
    if (!pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, s->bo.handle, write))
        return vc1_refuse(job->drv, VA_STATUS_ERROR_ALLOCATION_FAILED);
    *out = s;
    return VA_STATUS_SUCCESS;
}

static VAStatus vc1_prepare_pic(struct pb_va_pic_job *job, const void *pic_param,
                                const void *iq_matrix, void *state_buf)
{
    const VAPictureParameterBufferVC1 *p = (const VAPictureParameterBufferVC1 *)pic_param;
    struct vc1_pic_state *st = (struct vc1_pic_state *)state_buf;
    struct pb_va_driver *drv = job->drv;
    struct pb_va_context *c = job->ctx;
    struct pb_va_surface *target = job->target;
    struct pb_va_surface *rmap_surf = target, *fwd = NULL, *bwd = NULL;
    uint32_t hw_prof, hw_fcm = 0u, hw_ptype, va_ptype;
    uint32_t disp_w, disp_h, mb_w, frame_mb_h, pic_mb_h, coded_w, coded_h, pic_mbs, frame_mbs;
    uint32_t tff, is_first_field, slice_field_type, bottom_field;
    uint32_t raw_mv, raw_mv2, eff_mv, half_pel, mv_range, ext_x, ext_y;
    uint32_t pquant, uniform, half_qp, quantizer, dquant, dq_frame, dq_prof, dq_edge, dquant_in;
    uint32_t vopdquant, pqindex_gt8, condover, scan_idx, bfrac, scale_factor = 0u;
    uint32_t frpd = 0u, brpd = 0u, refdist, numref, reffield;
    uint32_t bp_mask, mode_config = 0u, pull_x, pull_y;
    uint32_t field2_off, col_bytes, bp_need, pic_packed, disp_frame_packed, frame_packed;
    uint32_t fcm_ref0, fcm_ref1, fcm_ref2, tff_fwd, tff_bwd;
    uint8_t cur_s1 = 0u, cur_sh1 = 0u, cur_s2 = 0u, cur_sh2 = 0u, ic_field = 0u;
    uint8_t prev_ic = 0u, prev_s = 0u, prev_sh = 0u, back_ic = 0u, back_s = 0u, back_sh = 0u;
    uint8_t cb[MSVDX_VC1_VLC_SLOTS];
    bool intra, inter, is_ref, rotate_ic, ic_on, frame_ic = false;
    struct pb_va_bo *bp_bo;

    (void)iq_matrix;
    memset(st, 0, sizeof(*st));
    if (!c->vc1_vlc || !c->vc1_aux_bo.handle || !c->vlc_bo.handle)
        return vc1_refuse(drv, VA_STATUS_ERROR_OPERATION_FAILED);

    hw_prof = va_to_hw_profile(c->profile);
    if (!va_seq_profile_matches(hw_prof, p->sequence_fields.bits.profile))
        return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
    if (!decode_va_fcm(hw_prof, p->picture_fields.bits.frame_coding_mode, &hw_fcm))
        return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
    /* ST 421 7.1.1.10 and 8.1.1.3: a nonzero RESPIC changes the macroblock geometry, while VA still
     * carries the full coded size. */
    if (vc1_reduced_resolution(hw_prof, p)) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }

    if (hw_fcm == VC1_HW_FCM_FLDI) {
        tff = p->picture_fields.bits.top_field_first & 1u;
        is_first_field = p->picture_fields.bits.is_first_field & 1u;
        va_ptype = p->picture_fields.bits.picture_type & 7u;
        hw_ptype = is_first_field ? vc1_fptype_first[va_ptype] : vc1_fptype_second[va_ptype];
    } else {
        tff = 1u;
        is_first_field = 1u;
        va_ptype = p->picture_fields.bits.picture_type & 7u;
        if (va_ptype > VC1_HW_PTYPE_BI)
            return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
        hw_ptype = va_ptype;
    }

    intra = (hw_ptype == VC1_HW_PTYPE_I || hw_ptype == VC1_HW_PTYPE_BI);
    inter = (hw_ptype == VC1_HW_PTYPE_P || hw_ptype == VC1_HW_PTYPE_B);
    is_ref = (hw_ptype == VC1_HW_PTYPE_I || hw_ptype == VC1_HW_PTYPE_P);

    disp_w = p->coded_width;
    disp_h = p->coded_height;
    if (disp_w < PB_VA_MIN_WIDTH || disp_w > PB_VA_MAX_WIDTH || disp_h < PB_VA_MIN_HEIGHT ||
        disp_h > PB_VA_MAX_HEIGHT) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    mb_w = (disp_w + 15u) / 16u;
    frame_mb_h = (disp_h + 15u) / 16u;
    if (hw_prof == VC1_HW_PROF_ADVANCED && hw_fcm == VC1_HW_FCM_FLDI) {
        pic_mb_h = (disp_h + 31u) / 32u;
        coded_h = pic_mb_h * 32u;
    } else {
        pic_mb_h = frame_mb_h;
        coded_h = pic_mb_h * 16u;
    }
    coded_w = mb_w * 16u;
    if (coded_w > target->stride || coded_h > target->aligned_height ||
        target->stride * coded_h > target->chroma_offset ||
        target->bo.size < target->chroma_offset + target->stride * (coded_h / 2u)) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    pic_mbs = mb_w * pic_mb_h;
    frame_mbs = mb_w * (coded_h / 16u);

    pquant = p->pic_quantizer_fields.bits.pic_quantizer_scale;
    if (!pquant || p->rounding_control > 1u || p->fast_uvmc_flag > 1u)
        return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);

    /* With range mapping, the picture before the mapping goes to inloop_decoded_picture. */
    if (p->inloop_decoded_picture != VA_INVALID_SURFACE) {
        VAStatus rst =
            resolve_vc1_surface(job, p->inloop_decoded_picture, coded_h, true, &rmap_surf);
        if (rst != VA_STATUS_SUCCESS)
            return rst;
    }
    if (inter) {
        bool fldi_second_p =
            (hw_ptype == VC1_HW_PTYPE_P && hw_fcm == VC1_HW_FCM_FLDI && !is_first_field);
        if (p->forward_reference_picture != VA_INVALID_SURFACE &&
            !(fldi_second_p && p->forward_reference_picture == 0u)) {
            VAStatus fst =
                resolve_vc1_surface(job, p->forward_reference_picture, coded_h, false, &fwd);
            if (fst != VA_STATUS_SUCCESS)
                return fst;
        } else if (fldi_second_p) {
            /* The second field may predict from the first one, in the target. Older libavcodec
             * passes 0 when there is no earlier frame. */
            fwd = target;
        } else {
            return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_SURFACE);
        }
    }
    if (hw_ptype == VC1_HW_PTYPE_B) {
        VAStatus bst =
            resolve_vc1_surface(job, p->backward_reference_picture, coded_h, false, &bwd);
        if (bst != VA_STATUS_SUCCESS)
            return bst;
    }

    if (!pb_va_bo_list_add(job->bos, &job->bo_count, PB_VA_SUBMIT_MAX_BOS, c->vc1_aux_bo.handle,
                           true))
        return vc1_refuse(drv, VA_STATUS_ERROR_ALLOCATION_FAILED);

    col_bytes = compute_colocated_bytes(frame_mbs);
    field2_off =
        (hw_fcm == VC1_HW_FCM_FLDI && !is_first_field)
            ? ((pic_mbs * MSVDX_VC1_MB_PARAM_BYTES + VC1_PAGE_BYTES - 1u) & ~(VC1_PAGE_BYTES - 1u))
            : 0u;
    {
        struct pb_va_surface *col_cur = (hw_ptype == VC1_HW_PTYPE_B) ? fwd : target;
        struct pb_va_surface *col_ref = (hw_ptype == VC1_HW_PTYPE_B)   ? bwd
                                        : (hw_ptype == VC1_HW_PTYPE_P) ? fwd
                                                                       : target;
        uint32_t ref_off = (hw_ptype == VC1_HW_PTYPE_P && fwd == target) ? 0u : field2_off;
        if (!pb_va_ensure_colocated(drv, col_cur, col_bytes, job->bos, &job->bo_count, true))
            return vc1_refuse(drv, VA_STATUS_ERROR_ALLOCATION_FAILED);
        if (col_ref != col_cur &&
            !pb_va_ensure_colocated(drv, col_ref, col_bytes, job->bos, &job->bo_count, false))
            return vc1_refuse(drv, VA_STATUS_ERROR_ALLOCATION_FAILED);
        st->col_cur_va = col_cur->colocated_bo.gpu_va + field2_off;
        st->col_ref_va = col_ref->colocated_bo.gpu_va + ref_off;
    }

    /* A picture without a packed bitplane gets a zeroed one, as the kernel refuses a job whose
     * bitplane base (0x0c18) is 0. */
    bp_mask = compute_bitplane_mask(hw_ptype, p);
    bp_need = (frame_mbs + VC1_PAGE_BYTES - 1u) & ~(VC1_PAGE_BYTES - 1u);
    pic_packed = (pic_mbs + 1u) / 2u;
    disp_frame_packed = (mb_w * frame_mb_h + 1u) / 2u;
    frame_packed = (frame_mbs + 1u) / 2u;
    bp_bo = &c->vc1_bp_ring[job->ring_slot];
    if (!pb_va_ensure_bo(drv, bp_bo, bp_need, job->bos, &job->bo_count, false) || !bp_bo->cpu)
        return vc1_refuse(drv, VA_STATUS_ERROR_ALLOCATION_FAILED);
    if (bp_mask && (!job->vc1_bp_data ||
                    (job->vc1_bp_bytes != pic_packed && job->vc1_bp_bytes != disp_frame_packed &&
                     job->vc1_bp_bytes != frame_packed)))
        return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
    if (job->first_slice) {
        /* A later submission of a split picture: the first one wrote the bitplane, which MSVDX may
         * be reading. */
    } else if (bp_mask) {
        memcpy(bp_bo->cpu, job->vc1_bp_data, pic_packed);
        if (pic_mbs & 1u)
            ((uint8_t *)bp_bo->cpu)[pic_packed - 1u] &= 0xf0u;
        if (bp_need > pic_packed)
            memset((uint8_t *)bp_bo->cpu + pic_packed, 0, bp_need - pic_packed);
    } else {
        memset(bp_bo->cpu, 0, bp_need);
    }
    st->bp_va = bp_bo->gpu_va;
    st->has_bitplane = bp_mask != 0u;

    quantizer = p->pic_quantizer_fields.bits.quantizer;
    uniform = p->pic_quantizer_fields.bits.pic_quantizer_type;
    half_qp = p->pic_quantizer_fields.bits.half_qp;
    pqindex_gt8 = (quantizer == 0u) ? !uniform : (pquant > 8u);

    condover = decode_va_condover(hw_prof, hw_ptype, pquant, p);

    if (inter) {
        if (hw_fcm == VC1_HW_FCM_FRMI) {
            eff_mv = (hw_ptype == VC1_HW_PTYPE_P && p->mv_fields.bits.four_mv_switch)
                         ? VC1_HW_MV_MIXED
                         : VC1_HW_MV_1MV;
            raw_mv = eff_mv;
            raw_mv2 = 0u;
        } else {
            if (p->mv_fields.bits.mv_mode > VAMvModeIntensityCompensation ||
                p->mv_fields.bits.mv_mode2 > VAMvModeMixedMv)
                return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
            raw_mv = va_to_hw_mvmode(p->mv_fields.bits.mv_mode);
            raw_mv2 = va_to_hw_mvmode(p->mv_fields.bits.mv_mode2);
            eff_mv = (raw_mv == VC1_HW_MV_IC) ? raw_mv2 : raw_mv;
        }
        half_pel = (eff_mv == VC1_HW_MV_1MV || eff_mv == VC1_HW_MV_MIXED) ? 0u : 1u;
        mv_range = p->mv_fields.bits.extended_mv_flag ? p->mv_fields.bits.extended_mv_range : 0u;
    } else {
        raw_mv = raw_mv2 = eff_mv = half_pel = mv_range = 0u;
    }

    if (p->mv_fields.bits.extended_dmv_flag) {
        uint32_t dr = p->mv_fields.bits.extended_dmv_range & 3u;
        ext_x = vc1_dmv_ext_x[dr];
        ext_y = vc1_dmv_ext_y[dr];
    } else {
        ext_x = ext_y = 0u;
    }

    refdist = p->reference_fields.bits.reference_distance_flag
                  ? p->reference_fields.bits.reference_distance
                  : 0u;
    numref = p->reference_fields.bits.num_reference_pictures;
    reffield = p->reference_fields.bits.reference_field_pic_indicator;

    bfrac = (hw_ptype == VC1_HW_PTYPE_B) ? p->b_picture_fraction : 0u;
    if (hw_ptype == VC1_HW_PTYPE_B) {
        if (bfrac >= 21u)
            return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
        {
            uint32_t num = vc1_b_fractions[bfrac][0];
            uint32_t den = vc1_b_fractions[bfrac][1];
            scale_factor = num * vc1_b_inv[den - 1u];
            if (hw_fcm == VC1_HW_FCM_FLDI) {
                frpd = (scale_factor * refdist) >> 8;
                brpd = (refdist > frpd + 1u) ? (refdist - frpd - 1u) : 0u;
            }
        }
    }

    /* FFmpeg sets intensity_compensation only for interlaced frame pictures (the INTCOMP bit) and
     * signals the others by MVMODE, which the VA definition also allows: either turns it on. */
    rotate_ic = is_ref && is_first_field && (hw_fcm == VC1_HW_FCM_FLDI);
    ic_on =
        p->picture_fields.bits.intensity_compensation ||
        (hw_fcm != VC1_HW_FCM_FRMI && p->mv_fields.bits.mv_mode == VAMvModeIntensityCompensation);
    if (hw_ptype == VC1_HW_PTYPE_P && ic_on) {
        if (hw_fcm == VC1_HW_FCM_FLDI) {
            uint8_t s1 = (uint8_t)(p->luma_scale & 0x3fu);
            uint8_t sh1 = (uint8_t)(p->luma_shift & 0x3fu);
            uint8_t s2 = (uint8_t)(p->luma_scale2 & 0x3fu);
            uint8_t sh2 = (uint8_t)(p->luma_shift2 & 0x3fu);
            uint8_t icf = p->intensity_compensation_field;
            /* Table 109: 0 both, 1 top, 2 bottom. Both: the second pair as given ((0, 0) is legal,
             * ST 421 10.3.8). Bottom only: the bitstream's one pair is the bottom field's. FFmpeg
             * passes it as the second pair with the first at its default (32, 0); a client that
             * follows the syntax names passes it as the first with the second zero. The one
             * ambiguous case, a coded (32, 0) from such a client, is read as FFmpeg's. */
            if (icf > 2u)
                return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
            if (icf == 1u) {
                ic_field = 1u;
                cur_s1 = s1;
                cur_sh1 = sh1;
            } else if (icf == 2u) {
                const bool second = s2 || sh2 || (s1 == 32u && !sh1);
                ic_field = 2u;
                cur_s2 = second ? s2 : s1;
                cur_sh2 = second ? sh2 : sh1;
            } else {
                ic_field = 3u;
                cur_s1 = s1;
                cur_sh1 = sh1;
                cur_s2 = s2;
                cur_sh2 = sh2;
            }
            mode_config |= ic_field;
        } else {
            mode_config |= 3u;
            cur_s1 = (uint8_t)(p->luma_scale & 0x3fu);
            cur_sh1 = (uint8_t)(p->luma_shift & 0x3fu);
            frame_ic = true;
        }
    } else if (hw_ptype == VC1_HW_PTYPE_B && hw_fcm != VC1_HW_FCM_FLDI && c->vc1_frame_ic.on) {
        /* The forward reference of a frame B picture is the picture its backward anchor P
         * compensated, so the same mapping applies (VC1SLICE01 holds the forward prediction's
         * parameters). */
        mode_config |= 3u;
        cur_s1 = c->vc1_frame_ic.scale;
        cur_sh1 = c->vc1_frame_ic.shift;
    }
    compute_ic_prev_back(c, hw_fcm, hw_ptype, tff, is_first_field, rotate_ic, &prev_ic, &prev_s,
                         &prev_sh, &back_ic, &back_s, &back_sh);
    /* The first field of a B field pair predicts from both fields of the forward anchor, so both
     * take the anchor's compensation through MODE_CONFIG[1:0] and VC1SLICE01, with PREV_INT_COMP
     * off: with it on, the same field is compensated twice. The second field also predicts from its
     * own frame's first field, which must stay uncompensated, so it keeps the one PREV_INT_COMP
     * field (compute_ic_prev_back). Not measured: the second field of a top-field-first stream. */
    if (hw_ptype == VC1_HW_PTYPE_B && hw_fcm == VC1_HW_FCM_FLDI && is_first_field) {
        const struct pb_va_vc1_ic_slot *anchor = c->vc1_ic[0];
        uint32_t fields = 0u;
        if (anchor_field_ic(&anchor[0], 1u, &cur_s1, &cur_sh1))
            fields |= 1u;
        if (anchor_field_ic(&anchor[1], 2u, &cur_s2, &cur_sh2))
            fields |= 2u;
        if (fields) {
            mode_config |= fields;
            prev_ic = prev_s = prev_sh = 0u;
        }
    }

    /* Main profile: range reduction differs between the picture and its reference. */
    if (hw_prof == VC1_HW_PROF_MAIN) {
        uint8_t cur_rr = p->range_reduction_frame ? 1u : 0u;
        uint8_t fwd_rr = fwd ? fwd->vc1_rangered : 0u;
        uint8_t bwd_rr = bwd ? bwd->vc1_rangered : 0u;
        if (hw_ptype == VC1_HW_PTYPE_P) {
            if (cur_rr && !fwd_rr)
                mode_config |= (1u << 2);
            else if (!cur_rr && fwd_rr)
                mode_config |= (2u << 2);
        } else if (hw_ptype == VC1_HW_PTYPE_B) {
            if (bwd_rr && !fwd_rr)
                mode_config |= (1u << 2);
            else if (!bwd_rr && fwd_rr)
                mode_config |= (2u << 2);
        }
    }

    if (hw_fcm == VC1_HW_FCM_FLDI) {
        if ((tff && is_first_field) || (!tff && !is_first_field)) {
            slice_field_type = 0u;
            bottom_field = 0u;
        } else {
            slice_field_type = 1u;
            bottom_field = 1u;
        }
    } else {
        slice_field_type = 2u;
        bottom_field = 1u;
    }

    {
        struct msvdx_vc1_vlc_pic vlc = {
            .ptype = (uint8_t)hw_ptype,
            .fcm = (uint8_t)hw_fcm,
            .pquant = (uint8_t)pquant,
            .pqindex_gt8 = pqindex_gt8 != 0u,
            .dctab = p->transform_fields.bits.intra_transform_dc_table != 0u,
            .mixed_mv = inter && eff_mv == VC1_HW_MV_MIXED,
            .four_mv_switch = p->mv_fields.bits.four_mv_switch != 0u,
            .two_ref = (hw_fcm == VC1_HW_FCM_FLDI) &&
                       (hw_ptype == VC1_HW_PTYPE_B || (hw_ptype == VC1_HW_PTYPE_P && numref != 0u)),
            .cbptab = inter ? p->cbp_table : 0u,
            .mvtab = inter ? (uint8_t)p->mv_fields.bits.mv_table : 0u,
            .mbmodetab = (inter && hw_fcm != VC1_HW_FCM_PROG) ? p->mb_mode_table : 0u,
            .mvbp4tab = (inter && hw_fcm != VC1_HW_FCM_PROG)
                            ? (uint8_t)p->mv_fields.bits.four_mv_block_pattern_table
                            : 0u,
            .mvbp2tab = (inter && hw_fcm == VC1_HW_FCM_FRMI)
                            ? (uint8_t)p->mv_fields.bits.two_mv_block_pattern_table
                            : 0u,
            .acfrm = (uint8_t)p->transform_fields.bits.transform_ac_codingset_idx1,
            .acfrm2 = intra ? (uint8_t)p->transform_fields.bits.transform_ac_codingset_idx2 : 0u,
        };
        if (!msvdx_vlc_vc1_select(&vlc, cb) || !msvdx_vlc_vc1_plan(c->vc1_vlc, cb, &st->vlc_plan))
            return vc1_refuse(drv, VA_STATUS_ERROR_INVALID_PARAMETER);
    }

    pull_x = mb_w * 64u - 4u;
    pull_y = frame_mb_h * 64u - 4u;
    scan_idx = compute_scan_index(hw_prof, hw_fcm, hw_ptype);

    dquant = p->pic_quantizer_fields.bits.dquant;
    dq_frame = p->pic_quantizer_fields.bits.dq_frame;
    dq_prof = p->pic_quantizer_fields.bits.dq_profile;
    dq_edge = (dq_prof == 1u) ? p->pic_quantizer_fields.bits.dq_db_edge
                              : p->pic_quantizer_fields.bits.dq_sb_edge;
    dquant_in = (dquant == 2u || ((dquant == 1u || dquant == 3u) && dq_frame)) ? 1u : 0u;
    vopdquant = ((hw_prof == VC1_HW_PROF_ADVANCED && dquant != 0u) ||
                 (hw_prof != VC1_HW_PROF_ADVANCED && inter && dquant != 0u))
                    ? 1u
                    : 0u;

    fcm_ref0 = (hw_fcm == VC1_HW_FCM_FLDI && !is_first_field) ? VC1_HW_FCM_FLDI : 0u;
    fcm_ref1 = fwd ? fwd->vc1_fcm : 0u;
    fcm_ref2 = bwd ? bwd->vc1_fcm : (fwd ? fwd->vc1_fcm : 0u);
    tff_fwd = fwd ? fwd->vc1_tff : 0u;
    tff_bwd = bwd ? bwd->vc1_tff : (fwd ? fwd->vc1_tff : 0u);

    st->hw_fcm = (uint8_t)hw_fcm;
    st->hw_ptype = (uint8_t)hw_ptype;
    st->sr_flags = (hw_prof == VC1_HW_PROF_ADVANCED) ? MSVDX_SR_FLAG_RBDU_EXTRACT : 0u;
    st->tff = (uint8_t)tff;
    st->is_first_field = (uint8_t)is_first_field;
    st->rangered = p->range_reduction_frame ? 1u : 0u;
    st->ic_field = ic_field;
    st->ic_scale1 = cur_s1;
    st->ic_shift1 = cur_sh1;
    st->ic_scale2 = cur_s2;
    st->ic_shift2 = cur_sh2;
    st->frame_ic = frame_ic;
    st->pic_mb_h = (uint16_t)pic_mb_h;
    st->last_mb = (uint16_t)(((pic_mb_h - 1u) << 8) | (mb_w - 1u));

    st->disp_size = msvdx_pack_pic_size(disp_w, disp_h);
    st->coded_size = msvdx_pack_pic_size(coded_w, coded_h);
    st->op_mode =
        msvdx_pack_operating_mode(target->stride_mode, hw_prof, MSVDX_CODEC_MODE_VC1, 0u, 1u) |
        (((hw_fcm & 2u) >> 1) << 11) | ((uint32_t)p->sequence_fields.bits.overlap << 10) |
        (condover << 8) | (pquant & 0x1fu);
    st->entdec_ctrl = msvdx_pack_entdec_ctrl(hw_prof, MSVDX_CODEC_MODE_VC1);

    st->rmap_y = rmap_surf->bo.gpu_va;
    st->rmap_uv = rmap_surf->bo.gpu_va + rmap_surf->chroma_offset;
    st->rmap_flags = ((uint32_t)p->range_mapping_fields.bits.chroma_flag << 7) |
                     ((uint32_t)p->range_mapping_fields.bits.chroma << 4) |
                     ((uint32_t)p->range_mapping_fields.bits.luma_flag << 3) |
                     ((uint32_t)p->range_mapping_fields.bits.luma << 0);

    st->ic_cur = ((uint32_t)cur_sh2 << 18) | ((uint32_t)cur_s2 << 12) | ((uint32_t)cur_sh1 << 6) |
                 (uint32_t)cur_s1;
    st->ic_prev_back = ((uint32_t)prev_sh << 18) | ((uint32_t)prev_s << 12) |
                       ((uint32_t)back_sh << 6) | (uint32_t)back_s;

    st->slice_params =
        ((uint32_t)prev_ic << 26) | ((uint32_t)back_ic << 24) |
        ((uint32_t)p->rounding_control << 22) | ((mode_config & 0x1fu) << 17) |
        ((uint32_t)((eff_mv == VC1_HW_MV_1MV_HP_BILIN && hw_fcm != VC1_HW_FCM_FRMI) ? 0u : 1u)
         << 16) |
        ((uint32_t)p->fast_uvmc_flag << 15) |
        ((uint32_t)p->entrypoint_fields.bits.loopfilter << 14) | (slice_field_type << 2) |
        (hw_ptype == VC1_HW_PTYPE_BI ? 0u : (hw_ptype & 3u));

    st->fe_base[0] = ((uint32_t)p->sequence_fields.bits.syncmarker << 2) |
                     ((uint32_t)p->transform_fields.bits.variable_sized_transform_flag << 1) |
                     ((uint32_t)p->sequence_fields.bits.interlace << 0);
    st->fe_base[1] = (((mb_w - 1u) & 0x7fu) << 19) | (((pic_mb_h - 1u) & 0x7fu) << 12) |
                     ((hw_ptype & 7u) << 2) | (hw_fcm & 3u);
    st->fe_base[2] =
        (bp_mask << 26) | ((p->raw_coding.value & 0x7fu) << 19) | ((raw_mv & 7u) << 16) |
        ((raw_mv2 & 3u) << 13) |
        ((inter ? (uint32_t)p->transform_fields.bits.mb_level_transform_type_flag : 0u) << 12) |
        ((inter ? (uint32_t)p->transform_fields.bits.frame_level_transform_type : 0u) << 10) |
        ((bfrac & 0x1fu) << 5) | (condover << 2) | (ext_x << 1) | ext_y;
    st->fe_base[3] =
        ((dq_edge & 3u) << 24) | ((dquant & 3u) << 22) | (vopdquant << 21) |
        ((pquant & 0x1fu) << 16) | (half_qp << 15) | (dq_frame << 14) | (dquant_in << 13) |
        (((uint32_t)p->pic_quantizer_fields.bits.alt_pic_quantizer & 0x1fu) << 8) |
        ((dq_prof & 3u) << 6) | ((uint32_t)p->pic_quantizer_fields.bits.dq_binary_level << 5) |
        (pqindex_gt8 << 4) |
        (((uint32_t)p->transform_fields.bits.transform_ac_codingset_idx1 & 3u) << 2) |
        (intra ? ((uint32_t)p->transform_fields.bits.transform_ac_codingset_idx2 & 3u) : 0u);
    st->fe_base[4] = ((uint32_t)(hw_ptype == VC1_HW_PTYPE_P && hw_fcm != VC1_HW_FCM_FRMI) << 30) |
                     ((pull_x & 0x3fffu) << 16) | (pull_y & 0x3fffu);
    {
        uint32_t mvd_tail = ((refdist & 0x1fu) << 7) | ((numref & 1u) << 6) |
                            ((reffield & 1u) << 5) | ((mv_range & 3u) << 3) | (half_pel << 2) |
                            (bottom_field << 1) | (uint32_t)(hw_prof == VC1_HW_PROF_ADVANCED);
        st->fe_base[5] = (tff << 30) | (mvd_tail << 15);

        st->be_sps[0] = ((uint32_t)p->mv_fields.bits.extended_dmv_flag << 3) |
                        ((uint32_t)p->mv_fields.bits.extended_mv_flag << 2) |
                        ((uint32_t)p->fast_uvmc_flag << 1) |
                        ((uint32_t)p->sequence_fields.bits.interlace << 0);
        st->be_sps[1] = (pic_mb_h - 1u) & 0x7fu;
        st->be_sps[2] = (mb_w - 1u) & 0x7fu;

        st->be_pic[0] = ((fcm_ref2 & 3u) << 4) | ((fcm_ref1 & 3u) << 2) | (fcm_ref0 & 3u);
        st->be_pic[1] = ((uint32_t)(hw_ptype != VC1_HW_PTYPE_B && condover != 0u) << 14) |
                        (uniform << 13) | ((tff_bwd & 1u) << 12) | ((tff_fwd & 1u) << 11) |
                        (tff << 10) | ((uint32_t)(!is_first_field) << 9) | (half_qp << 8) |
                        ((bfrac & 0x1fu) << 3) | ((hw_fcm & 3u) << 1) | (p->rounding_control & 1u);
        st->be_pic[2] = (ext_y << 16) | (ext_x << 15) | ((2u | uniform) << 13) |
                        ((pquant & 0x1fu) << 8) | ((raw_mv & 7u) << 5) | ((raw_mv2 & 3u) << 3) |
                        (hw_ptype & 7u);
        st->be_pic[3] = ((brpd & 0x1fu) << 8) | (frpd & 0x1fu);
        st->be_pic[4] = scale_factor;
        st->be_pic[5] = pull_x & 0x3fffu;
        st->be_pic[6] = pull_y & 0x3fffu;
        st->be_pic[7] = 0u; /* BE_MVD4: FIRST_MB_IN_SLICE_Y stamped per slice */
        st->be_pic[8] = ((scan_idx & 7u) << 12) | mvd_tail;
    }

    pb_va_set_ref_pair(&st->ref_addrs[0], target);
    pb_va_set_ref_pair(&st->ref_addrs[2], fwd ? fwd : target);
    pb_va_set_ref_pair(&st->ref_addrs[4], bwd ? bwd : target);
    return VA_STATUS_SUCCESS;
}

static bool vc1_begin_slice(struct pb_va_pic_job *job, void *state_buf, const void *slice_param,
                            uint32_t bs_gpu_va, uint32_t bs_size)
{
    const VASliceParameterBufferVC1 *sp = (const VASliceParameterBufferVC1 *)slice_param;
    struct vc1_pic_state *st = (struct vc1_pic_state *)state_buf;
    struct msvdx_cmd_writer *w = &job->w;
    uint32_t i;

    if (sp->slice_vertical_position >= st->pic_mb_h || sp->macroblock_offset / 8u >= bs_size)
        return false;

    /* The submission's first slice loads the picture's VLC tables; a later slice reloads them only
     * after another context's job. */
    const bool later = st->descs_built;
    /* All slices share the descriptors, which the validator then checks once. */
    if (!st->descs_built) {
        if (!msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VC1_PRELOAD_SAVE, 0u, MSVDX_VC1_PRELOAD_BYTES, 0u,
                                   false, &st->save_va) ||
            !msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VC1_PRELOAD_RESTORE, 0u, MSVDX_VC1_PRELOAD_BYTES,
                                   0u, false, &st->restore_va))
            return false;
        for (i = 0u; i < st->vlc_plan.copy_count; ++i) {
            const struct msvdx_vc1_vlc_copy *c = &st->vlc_plan.copy[i];
            if (!msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VLC_TABLE,
                                       job->ctx->vlc_bo.gpu_va + c->src * 2u, c->words * 2u,
                                       c->ram * 4u, false, &st->vlc_desc_va[i]))
                return false;
        }
        st->descs_built = true;
    }

    if (!msvdx_cmd_begin_slice_vc1(w, 0u, st->rmap_y | st->rmap_flags, st->rmap_uv,
                                   st->slice_params, st->save_va, st->restore_va))
        return false;
    if (later && !msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT))
        return false;
    for (i = 0u; i < st->vlc_plan.copy_count; ++i)
        if (!msvdx_cmd_emit_slldma_va(w, st->vlc_desc_va[i]))
            return false;
    return pb_va_emit_vlc_regs(w, &st->vlc_plan.regs) && (!later || msvdx_cmd_skip_end(w)) &&
           msvdx_cmd_bitstream_begin(w, bs_gpu_va, bs_size, sp->macroblock_offset, st->sr_flags);
}

static bool vc1_end_slice(struct pb_va_pic_job *job, void *state_buf, const void *slice_param,
                          uint32_t slice_idx)
{
    const VASliceParameterBufferVC1 *sp = (const VASliceParameterBufferVC1 *)slice_param;
    const struct vc1_pic_state *st = (const struct vc1_pic_state *)state_buf;
    struct msvdx_cmd_writer *w = &job->w;
    uint32_t vpos;
    if (sp->slice_vertical_position >= st->pic_mb_h)
        return false;
    vpos = sp->slice_vertical_position & 0x7fu;
    const struct pb_va_reg_pair fe_seq[2] = {
        {MSVDX_FE_VEC_REG(MSVDX_VEC_ENTDEC_FE_CTRL), st->entdec_ctrl},
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_SPS0), st->fe_base[0]},
    };
    const struct pb_va_reg_pair fe_pic[5] = {
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_PPS0), st->fe_base[1] | (vpos << 5)},
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_PPS1), st->fe_base[2]},
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_PPS2), st->fe_base[3]},
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_MVD_LITE0), st->fe_base[4]},
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_MVD_LITE1), st->fe_base[5]},
    };
    const struct pb_va_reg_pair fe_bp[1] = {
        {MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_BITPLANE0), st->bp_va},
    };
    const uint32_t cmds_head[6] = {
        st->disp_size,
        st->coded_size,
        st->op_mode,
        job->target->bo.gpu_va,
        job->target->bo.gpu_va + job->target->chroma_offset,
        job->ctx->vc1_aux_bo.gpu_va,
    };
    const uint32_t cmds_cache[2] = {MSVDX_VC1_MC_CACHE_CFG, st->ic_cur};
    const uint32_t cmds_rmap[4] = {st->rmap_y, st->rmap_uv, st->rmap_flags, st->ic_prev_back};
    uint32_t be_pic[9];
    uint32_t i;

    (void)slice_idx;
    memcpy(be_pic, st->be_pic, sizeof(be_pic));
    be_pic[7] = vpos;

    /* The CMDS registers come before the BE ones, without 0x1018 and 0x1024. */
    if (!pb_va_emit_reg_pairs(w, fe_seq, 2u))
        return false;
    if (!msvdx_cmd_rendec_begin(w) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_ENTDEC_BE_CTRL), &st->entdec_ctrl,
                                 1u) ||
        !msvdx_cmd_rendec_end(w))
        return false;
    if (!pb_va_emit_reg_pairs(w, fe_pic, 5u) || !pb_va_emit_reg_pairs(w, fe_bp, 1u))
        return false;

    if (!msvdx_cmd_rendec_begin(w) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_DISPLAY_PIC_SIZE), cmds_head, 6u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_MC_CACHE_CFG), cmds_cache, 2u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_RANGE_MAP_Y_BASE), cmds_rmap, 4u))
        return false;
    if (!msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES)))
        return false;
    for (i = 0u; i < 6u; ++i)
        if (!msvdx_cmd_rendec_put(w, st->ref_addrs[i]))
            return false;
    for (; i < 32u; i += 2u)
        if (!msvdx_cmd_rendec_put(w, st->ref_addrs[0]) ||
            !msvdx_cmd_rendec_put(w, st->ref_addrs[1]))
            return false;
    if (!msvdx_cmd_rendec_chunk_end(w))
        return false;
    if (!pb_va_emit_rendec_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS), &st->slice_params,
                                 1u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_VC1_BE_SPS0), st->be_sps, 3u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_VC1_BE_PPS2), be_pic, 9u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_VC1_BE_PARAM_BASE), &st->col_cur_va,
                                 1u) ||
        !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_VC1_BE_COLPARAM_BASE),
                                 &st->col_ref_va, 1u) ||
        !msvdx_cmd_rendec_end(w))
        return false;

    return msvdx_cmd_end_slice(w, job->ctx->hw_context_id, st->op_mode, 0u, st->last_mb,
                               st->has_bitplane ? MSVDX_RENDER_FLAG_VC1_BITPLANE : 0u);
}

static void store_ic_slot(struct pb_va_vc1_ic_slot *slot, bool second, uint8_t tag, uint8_t scale,
                          uint8_t shift)
{
    if (second) {
        slot->scale2 = scale;
        slot->shift2 = shift;
        slot->ic2 = tag;
    } else {
        slot->scale1 = scale;
        slot->shift1 = shift;
        slot->ic1 = tag;
    }
}

void pb_va_vc1_commit_picture(struct pb_va_context *c, struct pb_va_surface *target,
                              const void *state_buf)
{
    const struct vc1_pic_state *st = (const struct vc1_pic_state *)state_buf;
    bool is_ref = (st->hw_ptype == VC1_HW_PTYPE_I || st->hw_ptype == VC1_HW_PTYPE_P);
    if (!is_ref)
        return;

    target->vc1_fcm = st->hw_fcm;
    target->vc1_rangered = st->rangered;
    target->vc1_tff = st->tff;
    /* The B pictures after a new anchor take its intensity compensation. */
    c->vc1_frame_ic.on = st->frame_ic ? 1u : 0u;
    c->vc1_frame_ic.scale = st->frame_ic ? st->ic_scale1 : 0u;
    c->vc1_frame_ic.shift = st->frame_ic ? st->ic_shift1 : 0u;

    if (st->hw_fcm == VC1_HW_FCM_FLDI) {
        if (st->is_first_field) {
            c->vc1_ic[0][0] = c->vc1_ic[1][0];
            c->vc1_ic[0][1] = c->vc1_ic[1][1];
            memset(&c->vc1_ic[1][0], 0, sizeof(c->vc1_ic[1]));
        }
        if (st->hw_ptype == VC1_HW_PTYPE_P && st->ic_field) {
            if (st->ic_field & 1u) {
                bool cur_frame = (st->tff != 0u && !st->is_first_field);
                bool second = (st->tff != 0u) ? (st->is_first_field != 0u) : !st->is_first_field;
                store_ic_slot(&c->vc1_ic[cur_frame ? 1 : 0][0], second, 1u, st->ic_scale1,
                              st->ic_shift1);
            }
            if (st->ic_field & 2u) {
                bool cur_frame = (st->tff == 0u && !st->is_first_field);
                bool second = (st->tff != 0u) ? !st->is_first_field : (st->is_first_field != 0u);
                store_ic_slot(&c->vc1_ic[cur_frame ? 1 : 0][1], second, 2u, st->ic_scale2,
                              st->ic_shift2);
            }
        }
    }
}

const struct pb_va_codec_ops pb_va_vc1_ops = {
    .pic_param_size = sizeof(VAPictureParameterBufferVC1),
    .iq_matrix_size = 0u,
    .slice_param_size = sizeof(VASliceParameterBufferVC1),
    .prepare_picture = vc1_prepare_pic,
    .begin_slice = vc1_begin_slice,
    .end_slice = vc1_end_slice,
};
