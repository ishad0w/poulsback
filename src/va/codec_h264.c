// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * The register packing, the B-slice and reference data and the order of the
 * commands follow AOSP psb_video's src/mrst/psb_H264.c, which carries:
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

#define _POSIX_C_SOURCE 200809L /* clock_gettime */
#include "msvdx_regs.h"
#include "poulsback_va.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

/* VA-API slice_type % 5 (0=P, 1=B, 2=I, 3=SP, 4=SI) -> MSVDX hardware code. */
static const uint8_t h264_slice_type_map[5] = {1u, 2u, 0u, 1u, 0u};

static uint32_t h264_sign_trunc17(int32_t poc)
{
    uint32_t u = (uint32_t)poc;
    return ((u >> 15) & UINT32_C(0x10000)) | (u & UINT32_C(0xffff));
}

static bool h264_ensure_colocated(struct pb_va_driver *drv, struct pb_va_surface *s,
                                  struct pb_va_submit_bo *bos, uint32_t *bo_count, bool write)
{
    uint32_t size_mb = (s->aligned_width / 16u) * (s->aligned_height / 16u);
    uint32_t bytes = ((size_mb + 100u) * 128u + 4095u) & ~4095u;
    return pb_va_ensure_colocated(drv, s, bytes, bos, bo_count, write);
}

struct h264_pic_state {
    uint32_t hw_profile;
    uint32_t width_mb;
    uint32_t height_mb;
    uint32_t field_type;
    uint32_t mbaff;
    uint32_t field_pic;
    uint32_t reg_sps0;
    uint32_t reg_pps0;
    uint32_t reg_pic0;
    uint32_t disp_coded_size;
    uint32_t op_mode;
    uint32_t long_term_flags;
    uint16_t last_mb;
    uint32_t dpb_count;
    /* By DPB slot (pb_va_context.h264_slot_ids); dpb_rf is the slot's ReferenceFrames entry. */
    VASurfaceID dpb_ids[16];
    struct pb_va_surface *dpb_surfaces[16];
    uint8_t dpb_rf[16];
    const VAPictureParameterBufferH264 *pic;
    const VAIQMatrixBufferH264 *iq;
    uint32_t preload_save_va;
    uint32_t preload_restore_va;
    uint32_t pending_slice_params;
};

_Static_assert(sizeof(struct h264_pic_state) <= PB_VA_CODEC_STATE_BYTES, "h264 state fits");

static uint8_t h264_pic_to_index(const struct h264_pic_state *st, const VAPictureH264 *p,
                                 uint8_t *slot_out)
{
    uint32_t i;
    if (slot_out)
        *slot_out = 0xffu;
    if (p->picture_id == VA_INVALID_SURFACE || (p->flags & VA_PICTURE_H264_INVALID))
        return 0xffu;
    for (i = 0; i < st->dpb_count; ++i) {
        if (st->dpb_ids[i] == p->picture_id) {
            uint8_t res = (uint8_t)i;
            if (slot_out)
                *slot_out = res;
            if (p->flags & VA_PICTURE_H264_BOTTOM_FIELD)
                res |= 0x80u;
            return res;
        }
    }
    return 0xffu;
}

/* The problem repeats on every picture: one stderr line per context at most every 10 s. */
static void h264_ref_log(struct pb_va_context *c, VASurfaceID refused_id, const char *why)
{
    struct timespec t;
    uint64_t now;
    clock_gettime(CLOCK_MONOTONIC, &t);
    now = (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
    if (c->ref_log_ns && now - c->ref_log_ns < UINT64_C(10000000000))
        return;
    c->ref_log_ns = now;
    if (why)
        fprintf(stderr,
                "poulsback: va: context %u refused an H.264 picture: reference surface %#x %s "
                "(%u refused, %u list entries without a picture)\n",
                c->hw_context_id, refused_id, why, c->unknown_refs, c->missing_refs);
    else
        fprintf(stderr,
                "poulsback: va: context %u decodes an H.264 picture whose reference list entry "
                "names no picture (%u refused, %u list entries without a picture)\n",
                c->hw_context_id, c->unknown_refs, c->missing_refs);
}

/* Refused, as MSVDX would predict from an unset DPB entry. */
static VAStatus h264_refuse_ref(struct pb_va_driver *drv, struct pb_va_context *c,
                                const struct pb_va_surface *target, VASurfaceID id)
{
    ++c->unknown_refs;
    ++drv->counters.refused_op;
    h264_ref_log(c, id,
                 !pb_va_lookup_surface(drv, id) ? "is not a live surface"
                 : !pb_va_lookup_ref(drv, target, id, target->aligned_height)
                     ? "is not of the target's stride and height"
                     : "is not in the picture's DPB");
    return VA_STATUS_ERROR_INVALID_SURFACE;
}

static bool emit_ref_list_words(struct msvdx_cmd_writer *w, const struct h264_pic_state *st,
                                const VAPictureH264 *list, uint32_t active_m1)
{
    uint32_t i, count = active_m1 < 32u ? active_m1 + 1u : 32u;
    for (i = 0; i < count; i += 4u) {
        uint32_t word = 0, k;
        for (k = 0; k < 4u; ++k) {
            uint8_t idx = (i + k < count) ? h264_pic_to_index(st, &list[i + k], NULL) : 0xffu;
            word |= (uint32_t)idx << (k * 8u);
        }
        if (!msvdx_cmd_rendec_put(w, word))
            return false;
    }
    return true;
}

static bool emit_weight_half(struct msvdx_cmd_writer *w, uint32_t limit, uint32_t mask,
                             unsigned shift, const int16_t luma[32], const int16_t chroma[32][2])
{
    uint32_t i;
    for (i = 0; i < 32u; ++i) {
        uint32_t word = 0;
        if (i < limit)
            word = pb_bf((uint32_t)chroma[i][1], mask, shift * 2u) |
                   pb_bf((uint32_t)chroma[i][0], mask, shift) | pb_bf((uint32_t)luma[i], mask, 0u);
        if (!msvdx_cmd_rendec_put(w, word))
            return false;
    }
    return true;
}

static bool emit_weight_chunk(struct msvdx_cmd_writer *w, uint32_t dest_reg, uint32_t active_m1,
                              const int16_t luma_w[32], const int16_t chroma_w[32][2],
                              const int16_t luma_o[32], const int16_t chroma_o[32][2])
{
    uint32_t limit = active_m1 < 32u ? active_m1 + 1u : 32u;
    return msvdx_cmd_rendec_chunk_begin(w, dest_reg) &&
           emit_weight_half(w, limit, 0x1ffu, 9u, luma_w, chroma_w) &&
           emit_weight_half(w, limit, 0xffu, 8u, luma_o, chroma_o) && msvdx_cmd_rendec_chunk_end(w);
}

static bool emit_sca_chunk(struct msvdx_cmd_writer *w, const VAIQMatrixBufferH264 *iq)
{
    uint8_t flat64[64];
    const uint8_t *s8_inter, *s8_intra;
    const uint8_t *s4[6];
    static const uint8_t order4[6] = {0u, 3u, 4u, 1u, 5u, 2u};
    unsigned i;
    if (!iq) {
        memset(flat64, 16, sizeof(flat64));
        s8_inter = flat64;
        s8_intra = flat64;
        for (i = 0; i < 6u; ++i)
            s4[i] = flat64;
    } else {
        s8_inter = iq->ScalingList8x8[1];
        s8_intra = iq->ScalingList8x8[0];
        for (i = 0; i < 6u; ++i)
            s4[i] = iq->ScalingList4x4[order4[i]];
    }
    if (!msvdx_cmd_rendec_chunk_begin(w, MSVDX_VEC_IQRAM_OFF) ||
        !msvdx_cmd_rendec_put_bytes(w, s8_inter, 64u) ||
        !msvdx_cmd_rendec_put_bytes(w, s8_intra, 64u))
        return false;
    for (i = 0; i < 6u; ++i)
        if (!msvdx_cmd_rendec_put_bytes(w, s4[i], 16u))
            return false;
    return msvdx_cmd_rendec_chunk_end(w);
}

static bool emit_b_slice_chunks(struct pb_va_driver *drv, const struct pb_va_surface *target,
                                struct msvdx_cmd_writer *w, const struct h264_pic_state *st,
                                const VASliceParameterBufferH264 *sp, struct pb_va_submit_bo *bos,
                                uint32_t *bo_count)
{
    uint32_t i, col_pic0 = 0, col_va = target->colocated_bo.gpu_va, l0_cnt;
    uint8_t inv[32];
    struct pb_va_surface *col = (sp->RefPicList1[0].picture_id != VA_INVALID_SURFACE &&
                                 !(sp->RefPicList1[0].flags & VA_PICTURE_H264_INVALID))
                                    ? pb_va_lookup_surface(drv, sp->RefPicList1[0].picture_id)
                                    : NULL;

    if (!msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_FOC0)) ||
        !msvdx_cmd_rendec_put(w, h264_sign_trunc17(st->pic->CurrPic.TopFieldOrderCnt)) ||
        !msvdx_cmd_rendec_put(w, h264_sign_trunc17(st->pic->CurrPic.BottomFieldOrderCnt)))
        return false;
    for (i = 0; i < st->dpb_count; ++i) {
        const VAPictureH264 *rf =
            st->dpb_rf[i] < 16u ? &st->pic->ReferenceFrames[st->dpb_rf[i]] : NULL;
        if (!msvdx_cmd_rendec_put(w, rf ? h264_sign_trunc17(rf->TopFieldOrderCnt) : 0u) ||
            !msvdx_cmd_rendec_put(w, rf ? h264_sign_trunc17(rf->BottomFieldOrderCnt) : 0u))
            return false;
    }
    if (!msvdx_cmd_rendec_chunk_end(w))
        return false;

    if (col) {
        uint32_t bot_flag;
        if (st->field_pic) {
            bot_flag = (sp->RefPicList1[0].flags & VA_PICTURE_H264_BOTTOM_FIELD) ? 1u : 0u;
        } else {
            int32_t cur = st->pic->CurrPic.TopFieldOrderCnt < st->pic->CurrPic.BottomFieldOrderCnt
                              ? st->pic->CurrPic.TopFieldOrderCnt
                              : st->pic->CurrPic.BottomFieldOrderCnt;
            int64_t dt = (int64_t)sp->RefPicList1[0].TopFieldOrderCnt - cur;
            int64_t db = (int64_t)sp->RefPicList1[0].BottomFieldOrderCnt - cur;
            dt = dt < 0 ? -dt : dt;
            db = db < 0 ? -db : db;
            bot_flag = (dt < db) ? 0u : 1u;
        }
        col_pic0 = (col->h264_col_pic_params & ~1u) | bot_flag;
        if (!h264_ensure_colocated(drv, col, bos, bo_count, false))
            return false;
        col_va = col->colocated_bo.gpu_va;
    }

    memset(inv, 0xff, sizeof(inv));
    l0_cnt = sp->num_ref_idx_l0_active_minus1 < 32u
                 ? (uint32_t)sp->num_ref_idx_l0_active_minus1 + 1u
                 : 32u;
    for (i = l0_cnt; i > 0u; --i) {
        uint8_t dpb_idx = 0xffu;
        (void)h264_pic_to_index(st, &sp->RefPicList0[i - 1u], &dpb_idx);
        if (dpb_idx < 16u) {
            if (sp->RefPicList0[i - 1u].flags & VA_PICTURE_H264_BOTTOM_FIELD)
                dpb_idx |= 0x10u;
            inv[dpb_idx] = (uint8_t)(i - 1u);
        }
    }

    return msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_COL_PIC0)) &&
           msvdx_cmd_rendec_put(w, col_pic0) && msvdx_cmd_rendec_put(w, col_va) &&
           msvdx_cmd_rendec_put_bytes(w, inv, 32u) &&
           emit_ref_list_words(w, st, sp->RefPicList1, sp->num_ref_idx_l1_active_minus1) &&
           msvdx_cmd_rendec_chunk_end(w);
}

static void mark_ref_list(const struct h264_pic_state *st, const VAPictureH264 list[32],
                          uint32_t active_m1, bool used[16])
{
    uint32_t i, cnt = active_m1 < 32u ? active_m1 + 1u : 32u;
    for (i = 0; i < cnt; ++i) {
        uint8_t slot = 0xffu;
        (void)h264_pic_to_index(st, &list[i], &slot);
        if (slot < 16u)
            used[slot] = true;
    }
}

static bool emit_dpb_chunk(const struct pb_va_surface *target, struct msvdx_cmd_writer *w,
                           const struct h264_pic_state *st, const VASliceParameterBufferH264 *sp,
                           struct pb_va_submit_bo *bos, uint32_t *bo_count)
{
    bool used[16];
    uint32_t i;
    if (!st->dpb_count)
        return true;
    memset(used, 0, sizeof(used));
    mark_ref_list(st, sp->RefPicList0, sp->num_ref_idx_l0_active_minus1, used);
    mark_ref_list(st, sp->RefPicList1, sp->num_ref_idx_l1_active_minus1, used);
    if (!msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES)))
        return false;
    for (i = 0; i < st->dpb_count; ++i) {
        struct pb_va_surface *ref = st->dpb_surfaces[i];
        if (ref && used[i]) {
            if (!pb_va_bo_list_add(bos, bo_count, PB_VA_SUBMIT_MAX_BOS, ref->bo.handle, false) ||
                !msvdx_cmd_rendec_put(w, ref->bo.gpu_va) ||
                !msvdx_cmd_rendec_put(w, ref->bo.gpu_va + ref->chroma_offset))
                return false;
        } else if (!msvdx_cmd_rendec_put(w, target->bo.gpu_va) ||
                   !msvdx_cmd_rendec_put(w, target->bo.gpu_va + target->chroma_offset)) {
            return false;
        }
    }
    return msvdx_cmd_rendec_chunk_end(w);
}

static uint32_t h264_pack_slice_common(const struct h264_pic_state *st,
                                       const VASliceParameterBufferH264 *sp)
{
    uint32_t hw_stype = h264_slice_type_map[sp->slice_type % 5u];
    return pb_bf(sp->disable_deblocking_filter_idc, 3u, 12u) |
           pb_bf((uint32_t)sp->slice_alpha_c0_offset_div2, 0xfu, 8u) |
           pb_bf((uint32_t)sp->slice_beta_offset_div2, 0xfu, 4u) | pb_bf(st->field_type, 3u, 2u) |
           (hw_stype & 3u);
}

static bool emit_h264_slice_tail(struct pb_va_driver *drv, struct pb_va_context *c,
                                 struct pb_va_surface *target, struct msvdx_cmd_writer *w,
                                 const struct h264_pic_state *st,
                                 const VASliceParameterBufferH264 *sp, uint32_t slice_idx,
                                 uint32_t slice_params_word, struct pb_va_submit_bo *bos,
                                 uint32_t *bo_count)
{
    uint32_t stype = sp->slice_type % 5u;
    uint32_t mb_x = sp->first_mb_in_slice % st->width_mb;
    uint32_t mb_y = sp->first_mb_in_slice / st->width_mb;
    uint32_t qpy, slice0, slice1, slice2, entdec, denom, extra_flags;

    if (!st->field_pic && st->mbaff)
        mb_y *= 2u;
    qpy = (uint32_t)(26 + (int)st->pic->pic_init_qp_minus26 + (int)sp->slice_qp_delta);
    slice0 = ((uint32_t)(sp->direct_spatial_mv_pred_flag ? 1u : 0u) << 31) |
             (h264_pack_slice_common(st, sp) << 16) | (((uint32_t)sp->cabac_init_idc & 3u) << 14) |
             (slice_idx & 0x3fffu);
    slice1 = ((mb_y & 0x7fu) << 24) | ((mb_x & 0x7fu) << 16) | ((qpy & 0x3fu) << 10) |
             (((uint32_t)sp->num_ref_idx_l1_active_minus1 & 0x1fu) << 5) |
             ((uint32_t)sp->num_ref_idx_l0_active_minus1 & 0x1fu);
    slice2 = (sp->first_mb_in_slice & 0x3fffu) << 16;
    entdec = msvdx_pack_entdec_ctrl(st->hw_profile, MSVDX_CODEC_MODE_H264);

    {
        const struct pb_va_reg_pair fe_regs[7] = {
            {MSVDX_FE_VEC_REG(MSVDX_VEC_ENTDEC_FE_CTRL), entdec},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SPS0), st->reg_sps0},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_PPS0), st->reg_pps0},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_CUR_PIC0), st->reg_pic0},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SLICE0), slice0},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SLICE1), slice1},
            {MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SLICE2), slice2},
        };
        const uint32_t be_hdr[7] = {
            st->reg_sps0,
            st->reg_pps0,
            st->reg_pic0,
            slice0,
            slice1,
            target->colocated_bo.gpu_va,
            st->long_term_flags,
        };
        if (!pb_va_emit_reg_pairs(w, fe_regs, 7u) || !msvdx_cmd_rendec_begin(w))
            return false;
        if (!pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_ENTDEC_BE_CTRL), &entdec, 1u) ||
            !pb_va_emit_rendec_words(w, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_SPS0), be_hdr, 7u))
            return false;
    }
    /* For every profile: the engine keeps the last lists it was sent, whichever clip they belong to.
     * Baseline and Main have none of their own, which means flat ones. */
    if (!emit_sca_chunk(w, st->hw_profile == 2u ? st->iq : NULL))
        return false;
    if (stype == 1u && !emit_b_slice_chunks(drv, target, w, st, sp, bos, bo_count))
        return false;
    if (stype == 0u || stype == 1u || stype == 3u) {
        if (!msvdx_cmd_rendec_chunk_begin(w, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0)) ||
            !emit_ref_list_words(w, st, sp->RefPicList0, sp->num_ref_idx_l0_active_minus1) ||
            !msvdx_cmd_rendec_chunk_end(w))
            return false;
    }
    if (!emit_dpb_chunk(target, w, st, sp, bos, bo_count))
        return false;
    if ((st->pic->pic_fields.bits.weighted_pred_flag && (stype == 0u || stype == 3u)) ||
        (st->pic->pic_fields.bits.weighted_bipred_idc && stype == 1u)) {
        if (!emit_weight_chunk(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_H264_WEIGHT_A),
                               sp->num_ref_idx_l0_active_minus1, sp->luma_weight_l0,
                               sp->chroma_weight_l0, sp->luma_offset_l0, sp->chroma_offset_l0))
            return false;
        if (stype == 1u &&
            !emit_weight_chunk(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_H264_WEIGHT_B),
                               sp->num_ref_idx_l1_active_minus1, sp->luma_weight_l1,
                               sp->chroma_weight_l1, sp->luma_offset_l1, sp->chroma_offset_l1))
            return false;
    }

    denom = pb_bf(sp->chroma_log2_weight_denom, 7u, 4u) | (sp->luma_log2_weight_denom & 7u);
    if (!pb_va_emit_display_prefix(w, st->disp_coded_size, st->disp_coded_size, st->op_mode,
                                   target) ||
        !msvdx_cmd_rendec_put(w, target->bo.gpu_va) ||
        !msvdx_cmd_rendec_put(w, c->h264_ref_cache_bo.gpu_va) ||
        !msvdx_cmd_rendec_put(w, MSVDX_H264_MC_CACHE_CFG) || !msvdx_cmd_rendec_put(w, 0u) ||
        !msvdx_cmd_rendec_put(w, denom) || !msvdx_cmd_rendec_chunk_end(w))
        return false;
    if (!pb_va_emit_rendec_words(w, MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS), &slice_params_word,
                                 1u) ||
        !msvdx_cmd_rendec_end(w))
        return false;

    extra_flags = st->mbaff ? MSVDX_RENDER_FLAG_H264_MBAFF : 0u;
    return msvdx_cmd_end_slice(w, c->hw_context_id, st->op_mode,
                               (uint16_t)(((mb_y & 0xffu) << 8) | (mb_x & 0xffu)), st->last_mb,
                               extra_flags);
}

static uint32_t compute_h264_slice_params(const struct h264_pic_state *st,
                                          const VASliceParameterBufferH264 *sp)
{
    uint32_t mode = (st->pic->pic_fields.bits.weighted_pred_flag ? 1u : 0u) |
                    (((uint32_t)st->pic->pic_fields.bits.weighted_bipred_idc & 3u) << 1);
    return ((uint32_t)(st->pic->pic_fields.bits.constrained_intra_pred_flag ? 1u : 0u) << 23) |
           ((mode & 0x1fu) << 17) | h264_pack_slice_common(st, sp);
}

static bool h264_has_fmo(const VAPictureParameterBufferH264 *pic)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    return pic->num_slice_groups_minus1 > 0u;
#pragma GCC diagnostic pop
}

static uint32_t h264_find_slot(const VASurfaceID ids[16], uint32_t used, VASurfaceID id)
{
    uint32_t s;
    for (s = 0; s < 16u; ++s)
        if (((used >> s) & 1u) && ids[s] == id)
            break;
    return s;
}

/* MSVDX names a reference by its DPB slot, also in the co-located store that later temporal direct
 * pictures read. So a surface keeps its slot while it stays in ReferenceFrames, whatever its
 * position there, and a new reference takes the lowest free slot. The context takes the new map
 * once every reference is live; a later refusal of the picture keeps it. */
static VAStatus h264_assign_slots(struct pb_va_driver *drv, struct pb_va_context *c,
                                  const struct pb_va_surface *target,
                                  const VAPictureParameterBufferH264 *pic,
                                  struct h264_pic_state *st)
{
    uint32_t used = 0, i, s;

    for (s = 0; s < 16u; ++s) {
        st->dpb_ids[s] = VA_INVALID_SURFACE;
        st->dpb_rf[s] = 0xffu;
    }
    for (i = 0; i < 16u; ++i) { /* references that keep their slot */
        VASurfaceID id = pic->ReferenceFrames[i].picture_id;
        if (id == VA_INVALID_SURFACE || (pic->ReferenceFrames[i].flags & VA_PICTURE_H264_INVALID))
            continue;
        if (!pb_va_lookup_ref(drv, target, id, target->aligned_height))
            return h264_refuse_ref(drv, c, target, id);
        s = h264_find_slot(c->h264_slot_ids, c->h264_slot_used, id);
        if (s < 16u) {
            st->dpb_ids[s] = id;
            used |= 1u << s;
        }
    }
    for (i = 0; i < 16u; ++i) { /* new references; a repeated entry keeps the first one */
        VASurfaceID id = pic->ReferenceFrames[i].picture_id;
        if (id == VA_INVALID_SURFACE || (pic->ReferenceFrames[i].flags & VA_PICTURE_H264_INVALID))
            continue;
        s = h264_find_slot(st->dpb_ids, used, id);
        if (s == 16u) {
            for (s = 0; (used >> s) & 1u; ++s)
                ;
            st->dpb_ids[s] = id;
            used |= 1u << s;
        }
        if (st->dpb_rf[s] != 0xffu)
            continue;
        st->dpb_rf[s] = (uint8_t)i;
        st->dpb_surfaces[s] = pb_va_lookup_surface(drv, id);
        if (s + 1u > st->dpb_count)
            st->dpb_count = s + 1u;
        if (pic->ReferenceFrames[i].flags & VA_PICTURE_H264_LONG_TERM_REFERENCE)
            st->long_term_flags |= UINT32_C(1) << s;
    }
    c->h264_slot_used = (uint16_t)used;
    memcpy(c->h264_slot_ids, st->dpb_ids, sizeof(c->h264_slot_ids));
    return VA_STATUS_SUCCESS;
}

static VAStatus setup_h264_pic(struct pb_va_driver *drv, struct pb_va_context *c,
                               struct pb_va_surface *target,
                               const VAPictureParameterBufferH264 *pic,
                               const VAIQMatrixBufferH264 *iq, struct msvdx_cmd_writer *w,
                               struct pb_va_submit_bo *bos, uint32_t *bo_count,
                               struct h264_pic_state *st)
{
    uint32_t profile_idc, pic_h_mbs, pic_size_mbs, is_ref, bot_field;

    memset(st, 0, sizeof(*st));
    st->pic = pic;
    st->iq = iq;
    if (h264_has_fmo(pic)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    st->hw_profile =
        c->profile == VAProfileH264High ? 2u : (c->profile == VAProfileH264Main ? 1u : 0u);
    profile_idc = st->hw_profile == 2u ? 3u : st->hw_profile;

    st->width_mb = (uint32_t)pic->picture_width_in_mbs_minus1 + 1u;
    st->height_mb = (uint32_t)pic->picture_height_in_mbs_minus1 + 1u;
    st->field_pic = pic->pic_fields.bits.field_pic_flag ? 1u : 0u;
    if (st->width_mb * 16u > target->aligned_width ||
        st->height_mb * 16u > target->aligned_height || st->width_mb > 128u ||
        st->height_mb > 128u || (st->field_pic && st->height_mb < 2u)) {
        ++drv->counters.refused_dims;
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    if (!h264_ensure_colocated(drv, target, bos, bo_count, true) ||
        !pb_va_bo_list_add(bos, bo_count, PB_VA_SUBMIT_MAX_BOS, c->h264_ref_cache_bo.handle,
                           true)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    /* The kernel points SAVE and RESTORE at its own state page, so the source stays 0. */
    if (!msvdx_cmd_lldma_build(w, MSVDX_LLDMA_H264_PRELOAD_SAVE, 0u, MSVDX_H264_PRELOAD_BYTES, 0u,
                               false, &st->preload_save_va) ||
        !msvdx_cmd_lldma_build(w, MSVDX_LLDMA_H264_PRELOAD_RESTORE, 0u, MSVDX_H264_PRELOAD_BYTES,
                               0u, false, &st->preload_restore_va)) {
        ++drv->counters.refused_op;
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    st->mbaff = (!st->field_pic && pic->seq_fields.bits.mb_adaptive_frame_field_flag) ? 1u : 0u;
    bot_field = (pic->CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD) ? 1u : 0u;
    st->field_type = st->field_pic ? (bot_field ? 1u : 0u) : (st->mbaff ? 3u : 2u);
    target->h264_col_pic_params = (st->field_pic << 4) | (st->mbaff << 2);

    {
        VAStatus vs = h264_assign_slots(drv, c, target, pic, st);
        if (vs != VA_STATUS_SUCCESS)
            return vs;
    }
    if (pic->num_ref_frames > st->dpb_count)
        st->dpb_count = pic->num_ref_frames <= 16u ? (uint32_t)pic->num_ref_frames : 16u;

    {
        uint32_t sps0 = (st->width_mb - 1u) & 0x7fu;
        uint32_t pps0 = pic->pic_fields.bits.transform_8x8_mode_flag ? 1u : 0u;
        if (st->hw_profile != 2u || !iq)
            sps0 |= UINT32_C(1) << 18;
        sps0 |= profile_idc << 12;
        if (pic->seq_fields.bits.MinLumaBiPredSize8x8)
            sps0 |= UINT32_C(1) << 11;
        if (pic->seq_fields.bits.direct_8x8_inference_flag)
            sps0 |= UINT32_C(1) << 10;
        sps0 |= (uint32_t)(pic->seq_fields.bits.chroma_format_idc & 1u) << 9;
        if (pic->seq_fields.bits.frame_mbs_only_flag)
            sps0 |= UINT32_C(1) << 8;
        st->reg_sps0 = sps0;

        if (pic->pic_fields.bits.constrained_intra_pred_flag)
            pps0 |= UINT32_C(1) << 1;
        if (pic->pic_fields.bits.entropy_coding_mode_flag)
            pps0 |= UINT32_C(1) << 2;
        pps0 |= ((uint32_t)pic->pic_fields.bits.weighted_bipred_idc & 3u) << 8;
        pps0 |= ((uint32_t)pic->chroma_qp_index_offset & 0x1fu) << 16;
        pps0 |= ((uint32_t)pic->second_chroma_qp_index_offset & 0x1fu) << 24;
        st->reg_pps0 = pps0;
    }

    pic_h_mbs = st->height_mb >> st->field_pic;
    pic_size_mbs = st->width_mb * pic_h_mbs;
    is_ref = (pic->CurrPic.flags &
              (VA_PICTURE_H264_SHORT_TERM_REFERENCE | VA_PICTURE_H264_LONG_TERM_REFERENCE))
                 ? 1u
                 : 0u;
    st->reg_pic0 = (((pic_size_mbs - 1u) & 0x1fffu) << 16) | (((pic_h_mbs - 1u) & 0x7fu) << 8) |
                   (is_ref << 3) | (st->mbaff << 2) | (st->field_pic << 1) | bot_field;
    st->disp_coded_size = msvdx_pack_pic_size(st->width_mb * 16u, st->height_mb * 16u);
    st->op_mode =
        msvdx_pack_operating_mode(target->stride_mode, st->hw_profile, MSVDX_CODEC_MODE_H264, 0u,
                                  pic->seq_fields.bits.chroma_format_idc & 1u);
    st->last_mb = (uint16_t)(((pic_h_mbs - 1u) << 8) | (st->width_mb - 1u));
    return VA_STATUS_SUCCESS;
}

static VAStatus h264_prepare_pic(struct pb_va_pic_job *job, const void *pic_param,
                                 const void *iq_matrix, void *state_buf)
{
    job->col_ref_reg = MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_COL_BASE);
    /* The validator bounds every value an address register takes, so the default must already name
     * the reference cache. */
    job->intra_va = job->ctx->h264_ref_cache_bo.gpu_va;
    return setup_h264_pic(job->drv, job->ctx, job->target,
                          (const VAPictureParameterBufferH264 *)pic_param,
                          (const VAIQMatrixBufferH264 *)iq_matrix, &job->w, job->bos,
                          &job->bo_count, (struct h264_pic_state *)state_buf);
}

/* Each active entry must name a DPB picture; a second field that reads its frame's first one has the
 * frame in ReferenceFrames. One that names no picture is FFmpeg's missing reference: counted, and
 * decoded with the entry unset. */
static bool h264_check_ref_list(struct pb_va_pic_job *job, const struct h264_pic_state *st,
                                const VAPictureH264 *list, uint32_t active_m1)
{
    for (uint32_t i = 0; i <= active_m1 && i < 32u; ++i) {
        const VAPictureH264 *p = &list[i];
        if (p->picture_id == VA_INVALID_SURFACE || (p->flags & VA_PICTURE_H264_INVALID)) {
            ++job->ctx->missing_refs;
            h264_ref_log(job->ctx, p->picture_id, NULL);
        } else if (h264_pic_to_index(st, p, NULL) == 0xffu) {
            job->refusal = h264_refuse_ref(job->drv, job->ctx, job->target, p->picture_id);
            return false;
        }
    }
    return true;
}

static bool h264_begin_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                             uint32_t bs_gpu_va, uint32_t bs_size)
{
    struct h264_pic_state *st = (struct h264_pic_state *)state_buf;
    const VASliceParameterBufferH264 *sp = (const VASliceParameterBufferH264 *)param;
    const uint32_t stype = sp->slice_type % 5u;
    if ((stype == 0u || stype == 1u || stype == 3u) &&
        !h264_check_ref_list(job, st, sp->RefPicList0, sp->num_ref_idx_l0_active_minus1))
        return false;
    if (stype == 1u &&
        !h264_check_ref_list(job, st, sp->RefPicList1, sp->num_ref_idx_l1_active_minus1))
        return false;
    st->pending_slice_params = compute_h264_slice_params(st, sp);
    return pb_va_begin_slice_std(job, st->pending_slice_params, st->preload_save_va,
                                 st->preload_restore_va, bs_gpu_va, bs_size,
                                 sp->slice_data_bit_offset, MSVDX_SR_FLAG_RBDU_EXTRACT, true);
}

static bool h264_end_slice(struct pb_va_pic_job *job, void *state_buf, const void *param,
                           uint32_t slice_idx)
{
    const struct h264_pic_state *st = (const struct h264_pic_state *)state_buf;
    return emit_h264_slice_tail(job->drv, job->ctx, job->target, &job->w, st,
                                (const VASliceParameterBufferH264 *)param, slice_idx,
                                st->pending_slice_params, job->bos, &job->bo_count);
}

const struct pb_va_codec_ops pb_va_h264_ops = {
    sizeof(VAPictureParameterBufferH264),
    sizeof(VAIQMatrixBufferH264),
    sizeof(VASliceParameterBufferH264),
    h264_prepare_pic,
    h264_begin_slice,
    h264_end_slice,
};
