// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * The DMA profile table follows AOSP psb_video's src/psb_cmdbuf.c, which
 * carries:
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

#include "msvdx_cmd.h"
#include <string.h>

struct lldma_profile {
    uint32_t dest_reg;
    uint8_t pw;    /* 0=32-bit, 1=16-bit, 2=8-bit */
    uint8_t pi;    /* peripheral increment code */
    uint8_t incr;  /* 0=fixed peripheral reg, 1=increment */
    uint8_t sync;  /* 0=CMD_LLDMA, 1=CMD_SLLDMA */
    uint8_t mmu;   /* MMU group (EXT_SA bits 3:0) */
    uint8_t dir;   /* 0=host->MSVDX, 1=MSVDX->host */
    uint8_t burst; /* burst code (1, 2, or 4) */
};

/* The DMA profile of each descriptor kind, the same on Poulsbo and Lincroft. The MPEG-4 state
 * address and the VC-1 preload's MMU group differ from psb_video's. */
static const struct lldma_profile lldma_profiles[MSVDX_LLDMA_KIND_COUNT] = {
    [MSVDX_LLDMA_VLC_TABLE] = {0x00003000u, 1, 0, 1, 1, 0, 0, 2},
    [MSVDX_LLDMA_BITSTREAM] = {0x00000820u, 2, 2, 0, 0, 0, 0, 4},
    [MSVDX_LLDMA_RENDER_VLD] = {0x00000350u, 0, 2, 0, 1, 0, 0, 1},
    [MSVDX_LLDMA_MPEG4_FE_SAVE] = {0x00002000u, 0, 0, 1, 1, 0, 1, 2},
    [MSVDX_LLDMA_MPEG4_FE_RESTORE] = {0x00002000u, 0, 0, 1, 1, 0, 0, 2},
    [MSVDX_LLDMA_H264_PRELOAD_SAVE] = {0x00000350u, 0, 2, 0, 1, 1, 1, 1},
    [MSVDX_LLDMA_H264_PRELOAD_RESTORE] = {0x00000350u, 0, 2, 0, 1, 1, 0, 1},
    [MSVDX_LLDMA_VC1_PRELOAD_SAVE] = {0x00000350u, 0, 2, 0, 1, 1, 1, 1},
    [MSVDX_LLDMA_VC1_PRELOAD_RESTORE] = {0x00000350u, 0, 2, 0, 1, 1, 0, 1},
};

static void store_word(uint8_t *dst, uint32_t value)
{
    unsigned i;
    for (i = 0; i < 4u; ++i)
        dst[i] = (uint8_t)(value >> (8u * i));
}

static uint32_t load_word(const uint8_t *src)
{
    uint32_t v = 0;
    unsigned i;
    for (i = 0; i < 4u; ++i)
        v |= (uint32_t)src[i] << (8u * i);
    return v;
}

static bool spans_disjoint(uint64_t a0, uint64_t alen, uint64_t b0, uint64_t blen)
{
    return (a0 + alen <= b0) || (b0 + blen <= a0);
}

static bool fail_writer(struct msvdx_cmd_writer *w)
{
    if (w)
        w->failed = true;
    return false;
}

static bool emit_word(struct msvdx_cmd_writer *w, uint32_t word)
{
    if (w->failed)
        return false;
    if (w->cmd_pos >= w->cmd_words_cap) {
        w->full = true;
        return fail_writer(w);
    }
    store_word(w->layout.base + (size_t)w->cmd_pos * 4u, word);
    ++w->cmd_pos;
    return true;
}

static uint8_t *desc_ptr(struct msvdx_cmd_writer *w, uint32_t index)
{
    return w->layout.base + (size_t)w->layout.lldma_offset + (size_t)index * MSVDX_LLDMA_DESC_BYTES;
}

static uint32_t desc_gpu_va(const struct msvdx_cmd_writer *w, uint32_t index)
{
    return w->layout.gpu_va + w->layout.lldma_offset + index * MSVDX_LLDMA_DESC_BYTES;
}

bool msvdx_cmd_init(struct msvdx_cmd_writer *w, const struct msvdx_cmd_layout *layout)
{
    uint64_t lldma_bytes, msg_bytes, max_end;
    if (!w || !layout || !layout->base)
        return false;
    if ((layout->gpu_va & 15u) || !layout->cmd_bytes || (layout->cmd_bytes & 3u) ||
        (layout->lldma_offset & 15u) || !layout->lldma_count || (layout->msg_offset & 3u) ||
        !layout->msg_cap)
        return false;
    lldma_bytes = (uint64_t)layout->lldma_count * MSVDX_LLDMA_DESC_BYTES;
    msg_bytes = (uint64_t)layout->msg_cap * MSVDX_RENDER_BYTES;
    max_end = layout->cmd_bytes;
    if ((uint64_t)layout->lldma_offset + lldma_bytes > max_end)
        max_end = (uint64_t)layout->lldma_offset + lldma_bytes;
    if ((uint64_t)layout->msg_offset + msg_bytes > max_end)
        max_end = (uint64_t)layout->msg_offset + msg_bytes;
    if (max_end > UINT32_MAX - (uint64_t)layout->gpu_va)
        return false;
    if (!spans_disjoint(0, layout->cmd_bytes, layout->lldma_offset, lldma_bytes) ||
        !spans_disjoint(0, layout->cmd_bytes, layout->msg_offset, msg_bytes) ||
        !spans_disjoint(layout->lldma_offset, lldma_bytes, layout->msg_offset, msg_bytes))
        return false;
    memset(w, 0, sizeof(*w));
    w->layout = *layout;
    w->cmd_words_cap = layout->cmd_bytes / 4u;
    return true;
}

static bool begin_slice_words(struct msvdx_cmd_writer *w, uint32_t opcode, uint32_t context_id,
                              const uint32_t *extra, uint32_t extra_count)
{
    uint32_t i;
    if (!w || w->failed || w->in_slice || context_id > 0x0fffffffu)
        return fail_writer(w);
    w->slice_start_word = w->cmd_pos;
    w->in_slice = true;
    w->has_last_bitstream = false;
    if (opcode && !emit_word(w, opcode | context_id))
        return false;
    for (i = 0; i < extra_count; ++i)
        if (!emit_word(w, extra[i]))
            return false;
    return true;
}

bool msvdx_cmd_begin_slice_raw(struct msvdx_cmd_writer *w)
{
    return begin_slice_words(w, 0u, 0u, NULL, 0u);
}

bool msvdx_cmd_begin_slice(struct msvdx_cmd_writer *w, uint32_t context_id, uint32_t param_word,
                           uint32_t save_lldma_va, uint32_t restore_lldma_va)
{
    uint32_t extra[3] = {param_word, save_lldma_va, restore_lldma_va};
    return begin_slice_words(w, MSVDX_CMD_HEADER, context_id, extra, 3u);
}

bool msvdx_cmd_begin_slice_vc1(struct msvdx_cmd_writer *w, uint32_t context_id,
                               uint32_t range_map_y_va, uint32_t range_map_uv_va,
                               uint32_t slice_params, uint32_t save_lldma_va,
                               uint32_t restore_lldma_va)
{
    uint32_t extra[5] = {range_map_y_va, range_map_uv_va, slice_params, save_lldma_va,
                         restore_lldma_va};
    return begin_slice_words(w, MSVDX_CMD_HEADER_VC1, context_id, extra, 5u);
}

bool msvdx_cmd_reg_begin(struct msvdx_cmd_writer *w, uint32_t flags)
{
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec || (flags & ~0x00f00000u))
        return fail_writer(w);
    w->reg_header_word = w->cmd_pos;
    w->reg_flags = flags;
    w->in_reg = true;
    return emit_word(w, 0u);
}

bool msvdx_cmd_reg_put(struct msvdx_cmd_writer *w, uint32_t reg_offset, uint32_t value)
{
    if (!w || w->failed || !w->in_reg || (reg_offset & 3u))
        return fail_writer(w);
    return emit_word(w, reg_offset) && emit_word(w, value);
}

bool msvdx_cmd_reg_end(struct msvdx_cmd_writer *w)
{
    uint32_t pairs;
    if (!w || w->failed || !w->in_reg)
        return fail_writer(w);
    pairs = (w->cmd_pos - w->reg_header_word - 1u) / 2u;
    if (pairs > 0x000fffffu)
        return fail_writer(w);
    store_word(w->layout.base + (size_t)w->reg_header_word * 4u,
               MSVDX_CMD_REGVALPAIR_WRITE | w->reg_flags | pairs);
    w->in_reg = false;
    return true;
}

bool msvdx_cmd_rendec_begin(struct msvdx_cmd_writer *w)
{
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec)
        return fail_writer(w);
    w->rendec_header_word = w->cmd_pos;
    w->in_rendec = true;
    w->in_chunk = false;
    return emit_word(w, 0u) && emit_word(w, MSVDX_RENDEC_SL_HDR) &&
           emit_word(w, MSVDX_RENDEC_SL_NULL);
}

bool msvdx_cmd_rendec_chunk_begin(struct msvdx_cmd_writer *w, uint32_t dest_reg)
{
    uint32_t reg_field = dest_reg >> 2;
    if (!w || w->failed || !w->in_rendec || w->in_chunk || (dest_reg & 3u) || reg_field > 0x0fffu)
        return fail_writer(w);
    w->chunk_header_word = w->cmd_pos;
    w->in_chunk = true;
    return emit_word(w, (reg_field << 4) | MSVDX_RENDEC_CHUNK_TYPE);
}

bool msvdx_cmd_rendec_put(struct msvdx_cmd_writer *w, uint32_t value)
{
    if (!w || w->failed || !w->in_chunk)
        return fail_writer(w);
    return emit_word(w, value);
}

bool msvdx_cmd_rendec_put_bytes(struct msvdx_cmd_writer *w, const uint8_t *bytes, uint32_t count)
{
    uint32_t i;
    if (!w || w->failed || !w->in_chunk || !bytes || (count & 3u))
        return fail_writer(w);
    for (i = 0; i < count; i += 4u) {
        uint32_t v = (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1u] << 8) |
                     ((uint32_t)bytes[i + 2u] << 16) | ((uint32_t)bytes[i + 3u] << 24);
        if (!emit_word(w, v))
            return false;
    }
    return true;
}

bool msvdx_cmd_rendec_chunk_end(struct msvdx_cmd_writer *w)
{
    uint32_t payload_words, sym_m1, hdr;
    uint8_t *p;
    if (!w || w->failed || !w->in_chunk)
        return fail_writer(w);
    payload_words = w->cmd_pos - w->chunk_header_word - 1u;
    if (!payload_words || payload_words > 0x7fffu)
        return fail_writer(w);
    sym_m1 = 2u * payload_words - 1u;
    p = w->layout.base + (size_t)w->chunk_header_word * 4u;
    hdr = load_word(p) | (sym_m1 << 16);
    store_word(p, hdr);
    w->in_chunk = false;
    return true;
}

bool msvdx_cmd_rendec_end(struct msvdx_cmd_writer *w)
{
    uint32_t body_words;
    if (!w || w->failed || !w->in_rendec || w->in_chunk)
        return fail_writer(w);
    if (!emit_word(w, MSVDX_RENDEC_SLICE_SEP))
        return false;
    body_words = w->cmd_pos - w->rendec_header_word - 1u;
    if (body_words > 0x000fffffu)
        return fail_writer(w);
    store_word(w->layout.base + (size_t)w->rendec_header_word * 4u,
               MSVDX_CMD_RENDEC_WRITE | body_words);
    w->in_rendec = false;
    return true;
}

bool msvdx_cmd_skip_begin(struct msvdx_cmd_writer *w, uint32_t skip_cond)
{
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec || w->in_skip ||
        skip_cond > 0x0fu)
        return fail_writer(w);
    w->skip_header_word = w->cmd_pos;
    w->skip_cond = skip_cond;
    w->in_skip = true;
    return emit_word(w, 0u);
}

bool msvdx_cmd_skip_end(struct msvdx_cmd_writer *w)
{
    uint32_t body_words;
    if (!w || w->failed || !w->in_skip || w->in_reg || w->in_rendec)
        return fail_writer(w);
    body_words = w->cmd_pos - w->skip_header_word - 1u;
    if (body_words > 0x000fffffu)
        return fail_writer(w);
    store_word(w->layout.base + (size_t)w->skip_header_word * 4u,
               MSVDX_CMD_CONDITIONAL_SKIP | (w->skip_cond << 20) | body_words);
    w->in_skip = false;
    return true;
}

static bool build_lldma_chain(struct msvdx_cmd_writer *w, enum msvdx_lldma_kind kind,
                              uint32_t src_gpu_va, uint32_t size_bytes, uint32_t dest_byte_offset,
                              uint32_t *out_first_idx, uint32_t *out_last_idx)
{
    const struct lldma_profile *prof;
    uint32_t pw_bytes, total_units, links, idx, rem, cur_src, cur_dest;
    if (!w || w->failed || (unsigned)kind >= MSVDX_LLDMA_KIND_COUNT || !size_bytes)
        return fail_writer(w);
    prof = &lldma_profiles[kind];
    pw_bytes = 4u >> prof->pw;
    if ((size_bytes % pw_bytes) != 0u || size_bytes > UINT32_MAX - src_gpu_va)
        return fail_writer(w);
    total_units = size_bytes / pw_bytes;
    links = (total_units + MSVDX_LLDMA_MAX_UNITS - 1u) / MSVDX_LLDMA_MAX_UNITS;
    if (links > w->layout.lldma_count - w->lldma_used) {
        w->full = true;
        return fail_writer(w);
    }
    *out_first_idx = w->lldma_used;
    cur_src = src_gpu_va;
    cur_dest = prof->dest_reg + dest_byte_offset;
    rem = total_units;
    for (idx = 0; idx < links; ++idx) {
        uint32_t desc_i = w->lldma_used++;
        uint32_t chunk_units = rem > MSVDX_LLDMA_MAX_UNITS ? MSVDX_LLDMA_MAX_UNITS : rem;
        uint32_t chunk_bytes = chunk_units * pw_bytes;
        uint32_t fin = (idx + 1u == links) ? 1u : 0u;
        uint32_t next_ptr = fin ? 0u : ((desc_gpu_va(w, desc_i + 1u) >> 4) & 0x0fffffffu);
        uint32_t dw[8];
        uint8_t *dst = desc_ptr(w, desc_i);
        unsigned k;
        dw[0] = ((uint32_t)prof->dir << 30) | ((uint32_t)prof->pw << 28);
        dw[1] =
            (fin << 31) | ((uint32_t)prof->pi << 17) | ((uint32_t)prof->incr << 16) | chunk_units;
        dw[2] = cur_dest;
        dw[3] = ((uint32_t)prof->burst << 26) | ((uint32_t)prof->mmu & 0x0fu);
        dw[4] = 0u;
        dw[5] = 0u;
        dw[6] = cur_src;
        dw[7] = next_ptr;
        for (k = 0; k < 8u; ++k)
            store_word(dst + (size_t)k * 4u, dw[k]);
        rem -= chunk_units;
        cur_src += chunk_bytes;
        if (prof->incr)
            cur_dest += chunk_bytes;
    }
    *out_last_idx = w->lldma_used - 1u;
    return true;
}

bool msvdx_cmd_lldma_build(struct msvdx_cmd_writer *w, enum msvdx_lldma_kind kind,
                           uint32_t src_gpu_va, uint32_t size_bytes, uint32_t dest_byte_offset,
                           bool emit_cmd, uint32_t *out_desc_va)
{
    uint32_t first_idx, last_idx, first_va, opcode;
    if (!build_lldma_chain(w, kind, src_gpu_va, size_bytes, dest_byte_offset, &first_idx,
                           &last_idx))
        return false;
    first_va = desc_gpu_va(w, first_idx);
    if (out_desc_va)
        *out_desc_va = first_va;
    if (emit_cmd) {
        if (!w->in_slice || w->in_reg || w->in_rendec)
            return fail_writer(w);
        opcode = lldma_profiles[kind].sync ? MSVDX_CMD_SLLDMA : MSVDX_CMD_LLDMA;
        if (!emit_word(w, opcode | ((first_va >> 4) & 0x0fffffffu)))
            return false;
    }
    return true;
}

bool msvdx_cmd_emit_slldma_va(struct msvdx_cmd_writer *w, uint32_t desc_va)
{
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec || !desc_va || (desc_va & 15u))
        return fail_writer(w);
    return emit_word(w, MSVDX_CMD_SLLDMA | ((desc_va >> 4) & 0x0fffffffu));
}

bool msvdx_cmd_bitstream_begin(struct msvdx_cmd_writer *w, uint32_t src_gpu_va, uint32_t size_bytes,
                               uint32_t bit_offset, uint32_t sr_flags)
{
    uint32_t first_idx, last_idx, first_va;
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec || (sr_flags & ~0x0fffffffu))
        return fail_writer(w);
    if (!emit_word(w, MSVDX_CMD_SR_SETUP | sr_flags) || !emit_word(w, bit_offset))
        return false;
    w->sr_size_word = w->cmd_pos;
    if (!emit_word(w, size_bytes))
        return false;
    if (!build_lldma_chain(w, MSVDX_LLDMA_BITSTREAM, src_gpu_va, size_bytes, 0u, &first_idx,
                           &last_idx))
        return false;
    first_va = desc_gpu_va(w, first_idx);
    if (!emit_word(w, MSVDX_CMD_LLDMA | ((first_va >> 4) & 0x0fffffffu)))
        return false;
    w->last_bitstream_desc = last_idx;
    w->has_last_bitstream = true;
    return true;
}

bool msvdx_cmd_bitstream_chain(struct msvdx_cmd_writer *w, uint32_t src_gpu_va, uint32_t size_bytes)
{
    uint32_t first_idx, last_idx, first_va, total_bytes;
    uint8_t *prev, *sr_p;
    if (!w || w->failed || !w->in_slice || !w->has_last_bitstream || !size_bytes)
        return fail_writer(w);
    sr_p = w->layout.base + (size_t)w->sr_size_word * 4u;
    total_bytes = load_word(sr_p);
    if (size_bytes > UINT32_MAX - total_bytes)
        return fail_writer(w);
    if (!build_lldma_chain(w, MSVDX_LLDMA_BITSTREAM, src_gpu_va, size_bytes, 0u, &first_idx,
                           &last_idx))
        return false;
    first_va = desc_gpu_va(w, first_idx);
    prev = desc_ptr(w, w->last_bitstream_desc);
    store_word(prev + 4u, load_word(prev + 4u) & ~UINT32_C(0x80000000));
    store_word(prev + 28u, (first_va >> 4) & 0x0fffffffu);
    store_word(sr_p, total_bytes + size_bytes);
    w->last_bitstream_desc = last_idx;
    return true;
}

bool msvdx_cmd_end_slice(struct msvdx_cmd_writer *w, uint32_t context_id, uint32_t operating_mode,
                         uint16_t first_mb, uint16_t last_mb, uint32_t extra_flags)
{
    struct msvdx_message msg;
    uint32_t slice_bytes, render_lldma_va;
    uint8_t *msg_dst;
    if (!w || w->failed || !w->in_slice || w->in_reg || w->in_rendec || w->in_skip)
        return fail_writer(w);
    if (w->msg_used >= w->layout.msg_cap) {
        w->full = true;
        return fail_writer(w);
    }
    if (!emit_word(w, MSVDX_CMD_COMPLETION))
        return false;
    slice_bytes = (w->cmd_pos - w->slice_start_word) * 4u;
    if (!slice_bytes || slice_bytes > MSVDX_CMD_SEG_MAX_BYTES)
        return fail_writer(w);
    if (!msvdx_cmd_lldma_build(w, MSVDX_LLDMA_RENDER_VLD,
                               w->layout.gpu_va + w->slice_start_word * 4u, slice_bytes, 0u, false,
                               &render_lldma_va))
        return false;
    memset(&msg, 0, sizeof(msg));
    msg.message_id = MSVDX_RENDER_ID;
    msg.payload.render.buffer_size = (uint16_t)slice_bytes;
    msg.payload.render.lldma_address = render_lldma_va;
    msg.payload.render.context = context_id;
    msg.payload.render.operating_mode = operating_mode;
    msg.payload.render.first_mb = first_mb;
    msg.payload.render.last_mb = last_mb;
    msg.payload.render.flags = extra_flags | MSVDX_RENDER_FLAG_VLD;
    msg_dst =
        w->layout.base + (size_t)w->layout.msg_offset + (size_t)w->msg_used * MSVDX_RENDER_BYTES;
    if (msvdx_message_encode(&msg, MSVDX_HOST_TO_MTX, msg_dst, MSVDX_RENDER_BYTES) != MSVDX_OK)
        return fail_writer(w);
    ++w->msg_used;
    w->in_slice = false;
    w->has_last_bitstream = false;
    return true;
}

uint32_t msvdx_cmd_finalize_picture(struct msvdx_cmd_writer *w, bool picture_start)
{
    uint32_t i;
    if (!w || w->failed || w->in_slice || !w->msg_used)
        return 0u;
    for (i = 0; i < w->msg_used; ++i) {
        uint8_t *slot =
            w->layout.base + (size_t)w->layout.msg_offset + (size_t)i * MSVDX_RENDER_BYTES;
        struct msvdx_message msg;
        if (msvdx_message_decode(slot, MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &msg) != MSVDX_OK)
            return 0u;
        if (i == 0u && picture_start)
            msg.payload.render.flags |= MSVDX_RENDER_FLAG_FIRST_SLICE;
        if (i + 1u == w->msg_used)
            msg.payload.render.flags |= MSVDX_RENDER_FLAG_HOST_INT;
        else
            msg.payload.render.flags |= MSVDX_RENDER_FLAG_NO_RESPONSE;
        if (msvdx_message_encode(&msg, MSVDX_HOST_TO_MTX, slot, MSVDX_RENDER_BYTES) != MSVDX_OK)
            return 0u;
    }
    return w->msg_used;
}
