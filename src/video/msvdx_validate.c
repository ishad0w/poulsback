// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_validate.h"
#include "msvdx_cmd.h"
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#define VAL_MTX_REG_BASE 0x04800000u
#define VAL_DESC_CACHE_CAP 16u
#define VAL_H264_REF_CACHE_MIN (512u * 1024u)
/* VC-1 (AOSP psb_video mrst/psb_VC1.c, vc1_defs.h; unconfirmed on Poulsbo): the
 * AUX/MSB buffer its producer allocates, the bytes per macroblock of the
 * parameter buffers, and the granule of the bitplane and range-map bases
 * (their registers hold bits 31:12). */
#define VAL_VC1_AUX_MIN (1024u * 1024u)
#define VAL_VC1_MB_PARAM_BYTES 128u
#define VAL_VC1_BASE_ALIGN 4096u

#define VAL_RENDER_ALLOWED_FLAGS                                                                   \
    (MSVDX_RENDER_FLAG_FIRST_SLICE | MSVDX_RENDER_FLAG_H264_MBAFF | MSVDX_RENDER_FLAG_LAST_SLICE | \
     MSVDX_RENDER_FLAG_DEBLOCK_ENABLE | MSVDX_RENDER_FLAG_VLD | MSVDX_RENDER_FLAG_NO_RESPONSE |    \
     MSVDX_RENDER_FLAG_HOST_INT | MSVDX_RENDER_FLAG_VC1_BITPLANE)
#define VAL_OPMODE_ALLOWED_MASK 0x07377f1fu

enum val_lldma_mask {
    VAL_LLDMA_VLC = 1u << 0,
    VAL_LLDMA_BITSTREAM = 1u << 1,
    VAL_LLDMA_SAVE = 1u << 2,
    VAL_LLDMA_RESTORE = 1u << 3,
};

struct val_desc_cache {
    uint32_t orig_va;
    uint32_t kind_mask;
    uint32_t codec;
    uint32_t new_va;
    uint32_t bytes; /* of the whole chain */
};

struct val_ctx {
    const struct msvdx_validate_in *in;
    struct msvdx_validate_out *out;
    uint32_t used;
    struct val_desc_cache cache[VAL_DESC_CACHE_CAP];
    uint32_t cache_len;
};

/* CMDS registers 0x1000..0x1034, by index. */
enum {
    VAL_CMDS_DISP,
    VAL_CMDS_CODED,
    VAL_CMDS_OP,
    VAL_CMDS_RECON_Y,
    VAL_CMDS_RECON_UV,
    VAL_CMDS_AUX,
    VAL_CMDS_INTRA,
    VAL_CMDS_MC_CACHE,
    VAL_CMDS_INTENSITY,
    VAL_CMDS_WEIGHT_DENOM,
    VAL_CMDS_RMAP_Y,
    VAL_CMDS_RMAP_UV,
    VAL_CMDS_RMAP_FLAGS,
    VAL_CMDS_INTENSITY2,
    VAL_CMDS_COUNT
};
#define VAL_CMDS_LAST_REG (0x1000u + 4u * (VAL_CMDS_COUNT - 1u))
#define VAL_CMDS_BIT(i) ((uint32_t)1u << (i))
/* Rows in val_regs[] (checked at the table). */
#define VAL_REG_ROWS 52u
/* room[] slots: 0..31 reference bases, then CMDS by index, then BE bases. */
#define VAL_ROOM_CMDS 32u
#define VAL_ROOM_COL_CUR (VAL_ROOM_CMDS + VAL_CMDS_COUNT)
#define VAL_ROOM_COL_REF (VAL_ROOM_COL_CUR + 1u)
#define VAL_ROOM_BITPLANE (VAL_ROOM_COL_REF + 1u)
#define VAL_ROOM_COUNT (VAL_ROOM_BITPLANE + 1u)
#define VAL_HAS(st, i) (((st)->cmds_written >> (i)) & 1u)

enum val_vc1_geometry {
    VAL_VC1_FE_PPS0,
    VAL_VC1_FE_MVD_LITE0,
    VAL_VC1_BE_SPS1,
    VAL_VC1_BE_SPS2,
    VAL_VC1_BE_PPS0,
    VAL_VC1_BE_MVD2,
    VAL_VC1_BE_MVD3,
    VAL_VC1_BE_MVD4,
    VAL_VC1_GEOMETRY_COUNT
};

/* What the job's slices have written so far. Hypothesis: MSVDX keeps register values across jobs
 * (HW-MSVDX-H001). So every register of a required row must be written by this job, outside a skip
 * body, before the slice that may use it. */
struct val_slice_vas {
    bool has_col_cur;
    bool has_col_ref;
    uint32_t cmds_written; /* bit i: CMDS 0x1000 + 4 * i written */
    uint32_t cmds[VAL_CMDS_COUNT];
    /* req_seen[r] bit i: register lo + 4 * i of required row r written. */
    uint32_t req_seen[VAL_REG_ROWS];
    uint32_t vc1_seen;
    uint32_t vc1_geometry[VAL_VC1_GEOMETRY_COUNT];
    /* room[k]: the fewest bytes left in its BO, over every value the picture wrote to address
     * register k; 0 if one was outside or lacked the access. */
    uint32_t room[VAL_ROOM_COUNT];
    uint64_t written;   /* bit k: room[k] holds a value */
    uint32_t col_codec; /* 1=H264, 2=VC1, 4=MPEG4 */
    /* The codec's rows of val_regs[] per space, and the last row each space matched. */
    uint8_t ix_codec; /* 0: not built (no picture codec is 0) */
    uint8_t ix_last[2];
    uint64_t ix_rows[2]; /* bit i: row i is of this space and codec */
    uint64_t ix_req[2];  /* the required ones among them */
    uint64_t ix_cross;   /* bit i: row i meets a required row of the other space */
};

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static bool bo_contains(const struct msvdx_validate_in *in, uint32_t va, uint32_t bytes,
                        bool need_write)
{
    uint32_t i;
    if (!bytes)
        return false;
    for (i = 0; i < in->bo_count; ++i) {
        const struct msvdx_validate_bo *b = &in->bos[i];
        if (va < b->gpu_va || bytes > b->size || (va - b->gpu_va) > b->size - bytes)
            continue;
        if (need_write && !b->write)
            return false;
        return true;
    }
    return false;
}

/* Bytes from VA to the end of its BO; 0 without one, or without the write access needed. */
static uint32_t bo_room(const struct msvdx_validate_in *in, uint32_t va, bool need_write)
{
    uint32_t i;
    for (i = 0; i < in->bo_count; ++i) {
        const struct msvdx_validate_bo *b = &in->bos[i];
        if (va < b->gpu_va || va - b->gpu_va >= b->size)
            continue;
        return (need_write && !b->write) ? 0u : b->size - (va - b->gpu_va);
    }
    return 0u;
}

/* Where the hardware takes a value up is not established, so the room is the least over every value
 * the picture wrote, not that of the last one. */
static void note_room(const struct msvdx_validate_in *in, struct val_slice_vas *st, uint32_t k,
                      uint32_t val, bool need_write)
{
    uint32_t r = bo_room(in, val, need_write);
    if (((st->written >> k) & 1u) && st->room[k] < r)
        r = st->room[k];
    st->room[k] = r;
    st->written |= (uint64_t)1u << k;
}

static bool cmd_va_to_off(const struct msvdx_validate_in *in, uint32_t va, uint32_t bytes,
                          uint32_t align_mask, uint32_t *off_out)
{
    uint32_t off;
    if ((va & align_mask) || !bytes || va < in->cmd_va)
        return false;
    off = va - in->cmd_va;
    if (bytes > in->cmd_size || off > in->cmd_size - bytes)
        return false;
    *off_out = off;
    return true;
}

static bool shadow_alloc(struct val_ctx *ctx, uint32_t bytes, uint32_t align, uint32_t *off_out,
                         uint32_t *va_out)
{
    uint32_t aligned;
    if (!bytes || align == 0u || (align & (align - 1u)) != 0u)
        return false;
    if (ctx->used > ctx->in->shadow_cap)
        return false;
    aligned = (ctx->used + (align - 1u)) & ~(align - 1u);
    if (aligned < ctx->used || bytes > ctx->in->shadow_cap || aligned > ctx->in->shadow_cap - bytes)
        return false;
    if (aligned > ctx->used)
        memset(ctx->out->shadow_buf + ctx->used, 0, aligned - ctx->used);
    *off_out = aligned;
    *va_out = ctx->in->shadow_va + aligned;
    ctx->used = aligned + bytes;
    return true;
}

static uint32_t decode_stride(uint32_t op_mode, uint32_t stride_mask)
{
    uint32_t mode = (op_mode >> 24) & 7u;
    switch (mode) {
    case 4u:
        return (stride_mask & (1u << 0)) ? 512u : 0u;
    case 5u:
        return (stride_mask & (1u << 1)) ? 1024u : 0u;
    case 6u:
        return (stride_mask & (1u << 2)) ? 2048u : 0u;
    case 7u:
        return (stride_mask & (1u << 3)) ? 4096u : 0u;
    case 2u:
        return (stride_mask & (1u << 4)) ? 1280u : 0u;
    default:
        return 0u;
    }
}

static bool opmode_valid(uint32_t op_mode, uint32_t stride_mask, uint32_t *stride_out,
                         uint32_t *codec_out)
{
    uint32_t stride, codec;
    if (op_mode & ~VAL_OPMODE_ALLOWED_MASK)
        return false;
    stride = decode_stride(op_mode, stride_mask);
    codec = (op_mode >> 16) & 7u;
    /* 1 = H.264, 2 = VC-1, 3 = MPEG-2, 4 = MPEG-4. */
    if (!stride || codec < 1u || codec > 4u)
        return false;
    if (stride_out)
        *stride_out = stride;
    if (codec_out)
        *codec_out = codec;
    return true;
}

/* VEC RAM byte offset of the MPEG-4 front-end state area, the same on both chips. */
static uint32_t mpeg4_fe_state_base(void)
{
    return MSVDX_FW_MPEG4_FE_BASE;
}

static bool check_lldma_desc(const struct msvdx_validate_in *in, uint32_t codec,
                             const uint32_t dw[8], uint32_t kind_mask)
{
    uint32_t dir = (dw[0] >> 30) & 1u;
    uint32_t pw = (dw[0] >> 28) & 3u;
    uint32_t pi = (dw[1] >> 17) & 3u;
    uint32_t incr = (dw[1] >> 16) & 1u;
    uint32_t units = dw[1] & 0xffffu;
    uint32_t dest = dw[2];
    uint32_t burst = (dw[3] >> 26) & 7u;
    uint32_t mmu = dw[3] & 0x0fu;
    uint32_t src = dw[6];
    uint32_t pw_bytes, bytes, mpeg4_base;
    bool ok = false;

    if ((dw[0] & 0x8fffffffu) || (dw[1] & 0x7ff80000u) || (dw[3] & 0xe3fffff0u) || dw[4] || dw[5] ||
        !units || pw > 2u)
        return false;
    pw_bytes = 4u >> pw;
    bytes = units * pw_bytes;
    mpeg4_base = mpeg4_fe_state_base();

    /* VLC RAM: 16-bit entries at a 4-byte register stride (msvdx_cmd.h). */
    if ((kind_mask & VAL_LLDMA_VLC) && dir == 0u && pw == 1u && pi == 0u && incr == 1u &&
        burst == 2u && mmu == 0u && dest >= MSVDX_VLC_RAM_BASE &&
        dest < MSVDX_VLC_RAM_BASE + MSVDX_VLC_RAM_MAX_WORDS * 4u && (dest & 3u) == 0u &&
        units <= (MSVDX_VLC_RAM_BASE + MSVDX_VLC_RAM_MAX_WORDS * 4u - dest) / 4u &&
        (src & 1u) == 0u) {
        ok = true;
    } else if ((kind_mask & VAL_LLDMA_BITSTREAM) && dir == 0u && pw == 2u && pi == 2u &&
               incr == 0u && burst == 4u && mmu == 0u && dest == 0x0820u) {
        ok = true;
    } else if ((kind_mask & (VAL_LLDMA_SAVE | VAL_LLDMA_RESTORE)) && pw == 0u && (src & 3u) == 0u) {
        bool want_save = (kind_mask & VAL_LLDMA_SAVE) != 0u;
        bool want_rest = (kind_mask & VAL_LLDMA_RESTORE) != 0u;
        if ((dir == 1u && want_save) || (dir == 0u && want_rest)) {
            if (codec == 4u && pi == 0u && incr == 1u && burst == 2u && mmu == 0u &&
                dest >= mpeg4_base && (dest & 3u) == 0u && dest - mpeg4_base <= 0x440u &&
                bytes <= 0x440u - (dest - mpeg4_base))
                ok = true;
            else if ((codec == 1u || codec == 2u) && pi == 2u && incr == 0u && burst == 1u &&
                     mmu == 1u && dest == 0x0350u && bytes <= 0x200u)
                ok = true;
        }
    }
    if (!ok)
        return false;
    /* repack_lldma_chain points SAVE and RESTORE at the kernel's state page, so only their size
     * matters. */
    if (kind_mask & (VAL_LLDMA_SAVE | VAL_LLDMA_RESTORE))
        return bytes <= MSVDX_VALIDATE_STATE_BYTES;
    return bo_contains(in, src, bytes, dir == 1u);
}

static bool read_lldma_desc(const struct msvdx_validate_in *in, uint32_t va, uint32_t dw[8])
{
    uint32_t off = 0u;
    unsigned k;
    if (!cmd_va_to_off(in, va, MSVDX_LLDMA_DESC_BYTES, 15u, &off))
        return false;
    for (k = 0; k < 8u; ++k)
        dw[k] = rd32(in->cmd_data + off + k * 4u);
    return true;
}

static bool emit_lldma_desc(struct val_ctx *ctx, const uint32_t dw[8], uint32_t *off_out,
                            uint32_t *va_out)
{
    uint32_t sh_off = 0u, sh_va = 0u;
    uint8_t *dst;
    unsigned k;
    if (!shadow_alloc(ctx, MSVDX_LLDMA_DESC_BYTES, 16u, &sh_off, &sh_va))
        return false;
    dst = ctx->out->shadow_buf + sh_off;
    for (k = 0; k < 8u; ++k)
        wr32(dst + k * 4u, dw[k]);
    if (off_out)
        *off_out = sh_off;
    if (va_out)
        *va_out = sh_va;
    return true;
}

/* BYTES_OUT (may be NULL): the chain's total bytes. */
static bool repack_lldma_chain(struct val_ctx *ctx, uint32_t codec, uint32_t orig_va,
                               uint32_t kind_mask, uint32_t *new_va_out, uint32_t *bytes_out)
{
    uint32_t cur_va = orig_va;
    uint32_t count = 0u, first_va = 0u, prev_off = 0u, total = 0u, i;

    for (i = 0; i < ctx->cache_len; ++i) {
        if (ctx->cache[i].orig_va == orig_va && ctx->cache[i].kind_mask == kind_mask &&
            ctx->cache[i].codec == codec) {
            *new_va_out = ctx->cache[i].new_va;
            if (bytes_out)
                *bytes_out = ctx->cache[i].bytes;
            return true;
        }
    }

    for (;;) {
        uint32_t dw[8], sh_off = 0u, sh_va = 0u, fin, next_field;

        /* The bound also ends a descriptor cycle. */
        if (count >= MSVDX_VALIDATE_MAX_LLDMA_CHAIN || !read_lldma_desc(ctx->in, cur_va, dw))
            return false;
        if (!check_lldma_desc(ctx->in, codec, dw, kind_mask))
            return false;
        fin = (dw[1] >> 31) & 1u;
        next_field = dw[7];
        /* No overflow: at most MSVDX_VALIDATE_MAX_LLDMA_CHAIN links of 0xffff 4-byte units. */
        total += (dw[1] & 0xffffu) * (4u >> ((dw[0] >> 28) & 3u));
        if ((fin && next_field != 0u) || (!fin && (next_field == 0u || (next_field & 0xf0000000u))))
            return false;
        if (kind_mask & (VAL_LLDMA_SAVE | VAL_LLDMA_RESTORE)) {
            /* One link, sourced from or saved to the job's kernel state page:
             * a RESTORE feeds the MTX core DMA port (CDMAT, 0x0350: EMGD 1.18
             * msvdx.h) or the MPEG-4 front-end state in VEC RAM, which keeps
             * its VEC RAM offset in the page (check_lldma_desc bounds both). */
            uint32_t page_off = 0u;
            if (!fin || !ctx->in->state_va)
                return false;
            if (codec == 4u)
                page_off = dw[2] - mpeg4_fe_state_base();
            dw[6] = ctx->in->state_va + page_off;
        }
        dw[7] = 0u;
        if (!emit_lldma_desc(ctx, dw, &sh_off, &sh_va))
            return false;
        if (count == 0u)
            first_va = sh_va;
        else
            wr32(ctx->out->shadow_buf + prev_off + 28u, (sh_va >> 4) & 0x0fffffffu);
        prev_off = sh_off;
        ++count;
        if (fin)
            break;
        cur_va = next_field << 4;
    }

    *new_va_out = first_va;
    if (bytes_out)
        *bytes_out = total;
    if (ctx->cache_len < VAL_DESC_CACHE_CAP) {
        ctx->cache[ctx->cache_len].orig_va = orig_va;
        ctx->cache[ctx->cache_len].kind_mask = kind_mask;
        ctx->cache[ctx->cache_len].codec = codec;
        ctx->cache[ctx->cache_len].new_va = first_va;
        ctx->cache[ctx->cache_len].bytes = total;
        ++ctx->cache_len;
    }
    return true;
}

/* Every register the validator accepts, one row per range, with the codecs that may write it.
 * Offsets are from the MTX bus base; VEC registers start at 0x0800. Classes:
 * - data: any value;
 * - mode: PIN bits must be 0 (features whose base registers no job writes stay off);
 * - entdec: PIN bits must be 0, and bits 2:0 the picture's codec;
 * - bound: sets the extents; one value per picture;
 * - vc1-geometry: slice or field geometry, checked per slice;
 * - address, col-cur, col-ref: a GPU address, bounded per value (note_room);
 * - bitplane: the same for the VC-1 packed bitplane base, 4 KiB aligned.
 * FE address registers left out on purpose: H.264 0x0a14 (slice-group map), MPEG-4 0x0e14..0x0e20
 * (data partition and VLR), VC-1 0x0c1c and 0x0c20 (bitplanes 1 and 2).
 * docs/re/findings/msvdx-validator-registers.md lists the same rows with their sources;
 * tests/unit/test_msvdx_register_table.py checks that the two agree. */
enum val_space { VAL_FE, VAL_RENDEC };
#define VAL_NO_ROW 0xffu
enum val_class {
    VAL_DATA,
    VAL_MODE,
    VAL_ENTDEC,
    VAL_GEOMETRY_VC1,
    VAL_BOUND,
    VAL_ADDR,
    VAL_ADDR_COL_CUR,
    VAL_ADDR_COL_REF,
    VAL_ADDR_BITPLANE
};
#define VAL_ANY 0x1eu
#define VAL_H264 (1u << 1)
#define VAL_VC1 (1u << 2)
#define VAL_MPEG2 (1u << 3)
#define VAL_MPEG4 (1u << 4)
#define VAL_REQ 1u /* the picture writes every register of the row outside skip bodies */
static const struct val_reg {
    uint8_t space, codecs, cls;
    uint16_t lo, hi;
    uint32_t pin;
    uint8_t req;
} val_regs[] = {
    /* REG-TABLE-BEGIN */
    {VAL_FE, VAL_ANY, VAL_DATA, 0x0700, 0x07fc, 0, 0},
    {VAL_FE, VAL_ANY, VAL_ENTDEC, 0x080c, 0x0810, 0xffffffe0, VAL_REQ},
    {VAL_FE, VAL_ANY, VAL_DATA, 0x08ec, 0x0940, 0, 0},
    {VAL_FE, VAL_H264, VAL_MODE, 0x0a00, 0x0a00, 0, 0},
    {VAL_FE, VAL_H264, VAL_MODE, 0x0a04, 0x0a04, 0x00000070, 0},
    {VAL_FE, VAL_H264, VAL_DATA, 0x0a08, 0x0a10, 0, 0},
    {VAL_FE, VAL_H264, VAL_DATA, 0x0a18, 0x0a18, 0, 0},
    {VAL_FE, VAL_VC1, VAL_DATA, 0x0c00, 0x0c00, 0, 0},
    {VAL_FE, VAL_VC1, VAL_GEOMETRY_VC1, 0x0c04, 0x0c04, 0, VAL_REQ},
    {VAL_FE, VAL_VC1, VAL_MODE, 0x0c08, 0x0c08, 0x20000000, VAL_REQ},
    {VAL_FE, VAL_VC1, VAL_DATA, 0x0c0c, 0x0c0c, 0, 0},
    {VAL_FE, VAL_VC1, VAL_GEOMETRY_VC1, 0x0c10, 0x0c10, 0, VAL_REQ},
    {VAL_FE, VAL_VC1, VAL_DATA, 0x0c14, 0x0c14, 0, 0},
    {VAL_FE, VAL_VC1, VAL_ADDR_BITPLANE, 0x0c18, 0x0c18, 0, VAL_REQ},
    {VAL_FE, VAL_MPEG2, VAL_DATA, 0x0e0c, 0x0e14, 0, 0},
    {VAL_FE, VAL_MPEG4, VAL_DATA, 0x0e00, 0x0e00, 0, 0},
    {VAL_FE, VAL_MPEG4, VAL_MODE, 0x0e04, 0x0e04, 0x00000006, 0},
    {VAL_FE, VAL_MPEG4, VAL_DATA, 0x0e08, 0x0e10, 0, 0},
    {VAL_RENDEC, VAL_ANY, VAL_DATA, 0x0700, 0x07fc, 0, 0},
    {VAL_RENDEC, VAL_ANY, VAL_ENTDEC, 0x0810, 0x0810, 0xffffffe0, VAL_REQ},
    {VAL_RENDEC, VAL_H264, VAL_DATA, 0x0a50, 0x0ae8, 0, 0},
    {VAL_RENDEC, VAL_H264, VAL_ADDR_COL_CUR, 0x0aec, 0x0aec, 0, VAL_REQ},
    {VAL_RENDEC, VAL_H264, VAL_DATA, 0x0af0, 0x0af4, 0, 0},
    {VAL_RENDEC, VAL_H264, VAL_ADDR_COL_REF, 0x0af8, 0x0af8, 0, VAL_REQ},
    {VAL_RENDEC, VAL_H264, VAL_DATA, 0x0afc, 0x0b58, 0, 0},
    {VAL_RENDEC, VAL_VC1, VAL_DATA, 0x0c50, 0x0c50, 0, 0},
    {VAL_RENDEC, VAL_VC1, VAL_GEOMETRY_VC1, 0x0c54, 0x0c58, 0, VAL_REQ},
    {VAL_RENDEC, VAL_VC1, VAL_DATA, 0x0c5c, 0x0c60, 0, 0},
    {VAL_RENDEC, VAL_VC1, VAL_GEOMETRY_VC1, 0x0c64, 0x0c64, 0, VAL_REQ},
    {VAL_RENDEC, VAL_VC1, VAL_DATA, 0x0c68, 0x0c70, 0, 0},
    {VAL_RENDEC, VAL_VC1, VAL_GEOMETRY_VC1, 0x0c74, 0x0c7c, 0, VAL_REQ},
    {VAL_RENDEC, VAL_VC1, VAL_DATA, 0x0c80, 0x0c80, 0, 0},
    {VAL_RENDEC, VAL_VC1, VAL_ADDR_COL_CUR, 0x0cec, 0x0cec, 0, VAL_REQ},
    {VAL_RENDEC, VAL_VC1, VAL_ADDR_COL_REF, 0x0cf8, 0x0cf8, 0, VAL_REQ},
    {VAL_RENDEC, VAL_MPEG2, VAL_DATA, 0x0e50, 0x0e64, 0, 0},
    {VAL_RENDEC, VAL_MPEG4, VAL_DATA, 0x0e50, 0x0e58, 0, 0},
    {VAL_RENDEC, VAL_MPEG4, VAL_MODE, 0x0e5c, 0x0e5c, 0x00000002, VAL_REQ},
    {VAL_RENDEC, VAL_MPEG4, VAL_DATA, 0x0e60, 0x0e7c, 0, 0},
    {VAL_RENDEC, VAL_MPEG4, VAL_ADDR_COL_CUR, 0x0eec, 0x0eec, 0, VAL_REQ},
    {VAL_RENDEC, VAL_MPEG4, VAL_ADDR_COL_REF, 0x0ef8, 0x0ef8, 0, VAL_REQ},
    {VAL_RENDEC, VAL_ANY, VAL_BOUND, 0x1000, 0x1008, 0, VAL_REQ},
    {VAL_RENDEC, VAL_ANY, VAL_ADDR, 0x100c, 0x1014, 0, VAL_REQ},
    {VAL_RENDEC, VAL_H264, VAL_ADDR, 0x1018, 0x1018, 0, VAL_REQ},
    {VAL_RENDEC, VAL_MPEG2, VAL_ADDR, 0x1018, 0x1018, 0, VAL_REQ},
    {VAL_RENDEC, VAL_MPEG4, VAL_ADDR, 0x1018, 0x1018, 0, VAL_REQ},
    {VAL_RENDEC, VAL_ANY, VAL_DATA, 0x101c, 0x1024, 0, 0},
    {VAL_RENDEC, VAL_ANY, VAL_ADDR, 0x1028, 0x102c, 0, VAL_REQ},
    {VAL_RENDEC, VAL_ANY, VAL_DATA, 0x1030, 0x1034, 0, 0},
    {VAL_RENDEC, VAL_ANY, VAL_ADDR, 0x1100, 0x117c, 0, VAL_REQ},
    {VAL_RENDEC, VAL_H264, VAL_DATA, 0x1200, 0x13fc, 0, 0},
    {VAL_RENDEC, VAL_ANY, VAL_DATA, 0x1400, 0x1400, 0, 0},
    /* REG-TABLE-END */
};
_Static_assert(sizeof(val_regs) / sizeof(val_regs[0]) <= VAL_REG_ROWS, "VAL_REG_ROWS");
_Static_assert(VAL_REG_ROWS <= 64u && VAL_REG_ROWS < VAL_NO_ROW, "the ix_ masks hold every row");
_Static_assert(VAL_FE == 0 && VAL_RENDEC == 1, "space ^ 1 is the other space");

/* Two halves: on i386, __builtin_ctzll may become a libgcc call the kernel does not export. */
static uint32_t val_low_row(uint64_t m)
{
    uint32_t lo = (uint32_t)m;
    return lo ? (uint32_t)__builtin_ctz(lo) : 32u + (uint32_t)__builtin_ctz((uint32_t)(m >> 32));
}

static bool val_reg_holds(const struct val_reg *r, uint32_t reg)
{
    return reg >= r->lo && reg <= r->hi;
}

static void val_index_build(struct val_slice_vas *st, uint32_t codec)
{
    uint32_t i;
    uint64_t m, q;
    st->ix_codec = (uint8_t)codec;
    st->ix_last[VAL_FE] = st->ix_last[VAL_RENDEC] = VAL_NO_ROW;
    st->ix_rows[VAL_FE] = st->ix_rows[VAL_RENDEC] = 0u;
    st->ix_req[VAL_FE] = st->ix_req[VAL_RENDEC] = 0u;
    st->ix_cross = 0u;
    for (i = 0; i < sizeof(val_regs) / sizeof(val_regs[0]); ++i) {
        const struct val_reg *r = &val_regs[i];
        if (!((r->codecs >> codec) & 1u))
            continue;
        st->ix_rows[r->space] |= (uint64_t)1u << i;
        if (r->req)
            st->ix_req[r->space] |= (uint64_t)1u << i;
    }
    for (m = st->ix_rows[VAL_FE] | st->ix_rows[VAL_RENDEC]; m; m &= m - 1u) {
        const struct val_reg *a = &val_regs[val_low_row(m)];
        for (q = st->ix_req[a->space ^ 1u]; q; q &= q - 1u) {
            const struct val_reg *b = &val_regs[val_low_row(q)];
            if (a->lo <= b->hi && b->lo <= a->hi)
                st->ix_cross |= (uint64_t)1u << val_low_row(m);
        }
    }
}

/* Rows of one space and codec never overlap (test_msvdx_register_table), so the last row matched is
 * tried first. */
static uint32_t val_reg_find(struct val_slice_vas *st, uint32_t space, uint32_t codec, uint32_t reg)
{
    uint32_t last;
    uint64_t m;
    if (reg & 3u)
        return VAL_NO_ROW;
    if (st->ix_codec != codec)
        val_index_build(st, codec);
    last = st->ix_last[space];
    if (last != VAL_NO_ROW && val_reg_holds(&val_regs[last], reg))
        return last;
    for (m = st->ix_rows[space]; m; m &= m - 1u) {
        uint32_t i = val_low_row(m);
        if (val_reg_holds(&val_regs[i], reg)) {
            st->ix_last[space] = (uint8_t)i;
            return i;
        }
    }
    return VAL_NO_ROW;
}

static void note_row(struct val_slice_vas *st, uint32_t i, uint32_t reg)
{
    st->req_seen[i] |= (uint32_t)1u << ((reg - val_regs[i].lo) / 4u);
}

/* REGVALPAIR and RENDEC reach the same registers, so a write also counts for the other space's
 * required rows. */
static void note_required(struct val_slice_vas *st, uint32_t space, uint32_t found, uint32_t reg)
{
    uint64_t m;
    if (val_regs[found].req)
        note_row(st, found, reg);
    if (!((st->ix_cross >> found) & 1u))
        return;
    for (m = st->ix_req[space ^ 1u]; m; m &= m - 1u) {
        uint32_t i = val_low_row(m);
        if (val_reg_holds(&val_regs[i], reg))
            note_row(st, i, reg);
    }
}

static bool required_written(const struct val_slice_vas *st, uint32_t codec)
{
    uint64_t m;
    /* No lookup built the index, so nothing of this codec was written. */
    if (st->ix_codec != codec)
        return false;
    for (m = st->ix_req[VAL_FE] | st->ix_req[VAL_RENDEC]; m; m &= m - 1u) {
        uint32_t i = val_low_row(m);
        const struct val_reg *r = &val_regs[i];
        uint32_t n = (uint32_t)(r->hi - r->lo) / 4u + 1u;
        uint32_t all = n >= 32u ? 0xffffffffu : ((uint32_t)1u << n) - 1u;
        if (st->req_seen[i] != all)
            return false;
    }
    return true;
}

static bool note_vc1_geometry(struct val_slice_vas *st, uint32_t reg, uint32_t val)
{
    uint32_t index, bit;
    switch (reg) {
    case 0x0c04u:
        index = VAL_VC1_FE_PPS0;
        break;
    case 0x0c10u:
        index = VAL_VC1_FE_MVD_LITE0;
        break;
    case 0x0c54u:
        index = VAL_VC1_BE_SPS1;
        break;
    case 0x0c58u:
        index = VAL_VC1_BE_SPS2;
        break;
    case 0x0c64u:
        index = VAL_VC1_BE_PPS0;
        break;
    case 0x0c74u:
        index = VAL_VC1_BE_MVD2;
        break;
    case 0x0c78u:
        index = VAL_VC1_BE_MVD3;
        break;
    case 0x0c7cu:
        index = VAL_VC1_BE_MVD4;
        break;
    default:
        return false;
    }
    bit = (uint32_t)1u << index;
    if ((st->vc1_seen & bit) && st->vc1_geometry[index] != val)
        return false;
    st->vc1_geometry[index] = val;
    st->vc1_seen |= bit;
    return true;
}

static bool validate_fe_reg(const struct msvdx_validate_in *in, struct val_slice_vas *st,
                            uint32_t codec, uint32_t addr, uint32_t val, bool counts)
{
    const struct val_reg *r;
    uint32_t i;
    if (addr < VAL_MTX_REG_BASE || addr - VAL_MTX_REG_BASE > 0xffffu)
        return false;
    i = val_reg_find(st, VAL_FE, codec, addr - VAL_MTX_REG_BASE);
    if (i == VAL_NO_ROW)
        return false;
    r = &val_regs[i];
    if (r->cls == VAL_ADDR_BITPLANE) {
        /* Inside a skip body too: the firmware may run it. */
        if (val & (VAL_VC1_BASE_ALIGN - 1u))
            return false;
        note_room(in, st, VAL_ROOM_BITPLANE, val, false);
    } else if (r->cls == VAL_GEOMETRY_VC1) {
        if (!counts || !note_vc1_geometry(st, addr - VAL_MTX_REG_BASE, val))
            return false;
    } else if (r->cls > VAL_ENTDEC || (val & r->pin) ||
               (r->cls == VAL_ENTDEC && (val & 7u) != codec)) {
        return false;
    }
    if (counts)
        note_required(st, VAL_FE, i, addr - VAL_MTX_REG_BASE);
    return true;
}

static bool validate_rendec_reg(const struct msvdx_validate_in *in, struct val_slice_vas *st,
                                uint32_t codec, uint32_t reg, uint32_t val)
{
    uint32_t i = val_reg_find(st, VAL_RENDEC, codec, reg);
    const struct val_reg *r;
    if (i == VAL_NO_ROW)
        return false;
    r = &val_regs[i];
    if ((val & r->pin) || (r->cls == VAL_ENTDEC && (val & 7u) != codec))
        return false;
    /* RENDEC blocks never sit in a skip body (validate_cmd_stream). */
    note_required(st, VAL_RENDEC, i, reg);
    if (r->cls == VAL_GEOMETRY_VC1)
        return note_vc1_geometry(st, reg, val);
    if (r->cls == VAL_ADDR_COL_CUR || r->cls == VAL_ADDR_COL_REF) {
        bool cur = r->cls == VAL_ADDR_COL_CUR;
        note_room(in, st, cur ? VAL_ROOM_COL_CUR : VAL_ROOM_COL_REF, val, cur);
        if (cur)
            st->has_col_cur = true;
        else
            st->has_col_ref = true;
        st->col_codec = codec;
        return true;
    }
    if (reg >= 0x1100u && reg <= 0x117cu) {
        uint32_t idx = (reg - 0x1100u) / 4u;
        note_room(in, st, idx, val, false);
        return true;
    }
    if (reg >= 0x1000u && reg <= VAL_CMDS_LAST_REG) {
        uint32_t idx = (reg - 0x1000u) / 4u;
        /* One value per picture, so the extents hold for every slice. */
        if (r->cls == VAL_BOUND && VAL_HAS(st, idx) && st->cmds[idx] != val)
            return false;
        if (r->cls == VAL_ADDR)
            note_room(in, st, VAL_ROOM_CMDS + idx, val, true);
        st->cmds[idx] = val;
        st->cmds_written |= VAL_CMDS_BIT(idx);
    }
    return true;
}

/* How many registers from REG on, in its row, take any value and leave nothing to record. The IQ
 * matrix upload of every MPEG-2 slice is one such run. */
static uint32_t val_plain_span(struct val_slice_vas *st, uint32_t codec, uint32_t reg)
{
    uint32_t i = val_reg_find(st, VAL_RENDEC, codec, reg);
    const struct val_reg *r;
    if (i == VAL_NO_ROW)
        return 0u;
    r = &val_regs[i];
    if (r->cls != VAL_DATA || r->pin || r->req || ((st->ix_cross >> i) & 1u) || r->hi >= 0x1000u)
        return 0u;
    return (uint32_t)(r->hi - reg) / 4u + 1u;
}

static bool validate_rendec_block(const struct msvdx_validate_in *in, struct val_slice_vas *st,
                                  uint32_t codec, const uint8_t *buf, uint32_t body_words)
{
    uint32_t pos = 0u;
    if (body_words < 3u)
        return false;
    if (rd32(buf) != MSVDX_RENDEC_SL_HDR || rd32(buf + 4u) != MSVDX_RENDEC_SL_NULL)
        return false;
    pos = 2u;
    while (pos < body_words) {
        uint32_t w = rd32(buf + pos * 4u);
        if (w == MSVDX_RENDEC_SLICE_SEP)
            return (pos + 1u == body_words);
        if ((w & 0x0fu) != MSVDX_RENDEC_CHUNK_TYPE)
            return false;
        {
            uint32_t dest_reg = ((w >> 4) & 0x0fffu) << 2;
            uint32_t sym_m1 = (w >> 16) & 0xffffu;
            uint32_t payload_words, i;
            if ((sym_m1 & 1u) == 0u)
                return false;
            payload_words = (sym_m1 + 1u) / 2u;
            if (!payload_words || payload_words > body_words - (pos + 1u))
                return false;
            ++pos;
            for (i = 0; i < payload_words;) {
                uint32_t reg = dest_reg + i * 4u;
                uint32_t span = val_plain_span(st, codec, reg);
                if (span) {
                    i += span < payload_words - i ? span : payload_words - i;
                    continue;
                }
                if (!validate_rendec_reg(in, st, codec, reg, rd32(buf + (pos + i) * 4u)))
                    return false;
                ++i;
            }
            pos += payload_words;
        }
    }
    return false;
}

/* A macroblock number packs the row in bits 15:8 and the column in bits 7:0. */
static bool mb_in_picture(uint32_t mb, uint32_t mb_w, uint32_t mb_h)
{
    return (mb & 0xffu) < mb_w && (mb >> 8) < mb_h;
}

/* The macroblock rows of this frame or field; 0 when the geometry registers disagree with each
 * other, the operating mode or the picture size. */
static uint32_t vc1_slice_rows(const struct val_slice_vas *st, uint32_t op, uint32_t mb_w,
                               uint32_t mb_h, uint32_t display_h)
{
    const uint32_t *g = st->vc1_geometry;
    uint32_t fe_pps0 = g[VAL_VC1_FE_PPS0], fcm = fe_pps0 & 3u;
    uint32_t profile = (op >> 20) & 3u;
    uint32_t frame_rows = (display_h + 15u) / 16u;
    uint32_t pull_x = mb_w * 64u - 4u, pull_y = frame_rows * 64u - 4u;
    uint32_t rows = fcm == 3u ? mb_h / 2u : mb_h;
    uint32_t row = (fe_pps0 >> 5) & 0x7fu;

    if (st->vc1_seen != ((uint32_t)1u << VAL_VC1_GEOMETRY_COUNT) - 1u ||
        fcm != ((g[VAL_VC1_BE_PPS0] >> 1) & 3u) || fcm == 1u || (fcm >> 1) != ((op >> 11) & 1u) ||
        (fcm != 0u && profile != 2u) ||
        (fcm == 3u ? (mb_h & 1u) || rows != (frame_rows + 1u) / 2u : mb_h != frame_rows))
        return 0u;
    if (((fe_pps0 >> 19) & 0x7fu) + 1u != mb_w || (g[VAL_VC1_BE_SPS2] & 0x7fu) + 1u != mb_w ||
        ((fe_pps0 >> 12) & 0x7fu) + 1u != rows || (g[VAL_VC1_BE_SPS1] & 0x7fu) + 1u != rows ||
        row != (g[VAL_VC1_BE_MVD4] & 0x7fu) || row >= rows)
        return 0u;
    if (((g[VAL_VC1_FE_MVD_LITE0] >> 16) & 0x3fffu) != pull_x ||
        (g[VAL_VC1_FE_MVD_LITE0] & 0x3fffu) != pull_y || (g[VAL_VC1_BE_MVD2] & 0x3fffu) != pull_x ||
        (g[VAL_VC1_BE_MVD3] & 0x3fffu) != pull_y)
        return 0u;
    return rows;
}

static bool validate_slice_vas(const struct msvdx_validate_in *in, const struct val_slice_vas *st,
                               const struct msvdx_message *msg)
{
    uint32_t msg_op = msg->payload.render.operating_mode;
    uint32_t stride = 0u, codec = 0u, coded_w, coded_h, display_h, y_bytes, uv_bytes, mb_w, mb_h,
             mb_rows, i;
    if (st->cmds[VAL_CMDS_OP] != msg_op ||
        !opmode_valid(st->cmds[VAL_CMDS_OP], in->stride_mask, &stride, &codec))
        return false;
    if (!required_written(st, codec))
        return false;
    coded_w = (st->cmds[VAL_CMDS_CODED] & 0x0fffu) + 1u;
    coded_h = ((st->cmds[VAL_CMDS_CODED] >> 12) & 0x0fffu) + 1u;
    if ((st->cmds[VAL_CMDS_CODED] & 0xff000000u) || coded_w < 16u || coded_w > 1920u ||
        coded_h < 16u || coded_h > 1088u || (coded_w & 15u) || (coded_h & 15u) || coded_w > stride)
        return false;
    {
        uint32_t dw = (st->cmds[VAL_CMDS_DISP] & 0x0fffu) + 1u;
        display_h = ((st->cmds[VAL_CMDS_DISP] >> 12) & 0x0fffu) + 1u;
        if ((st->cmds[VAL_CMDS_DISP] & 0xff000000u) || dw > stride || display_h > coded_h ||
            (codec == 2u && (dw + 15u) / 16u != coded_w / 16u))
            return false;
    }
    y_bytes = stride * coded_h;
    uv_bytes = stride * (coded_h / 2u);
    /* No address register may hold 0 (a fetch at VA 0 faults): a producer points an unused one at a
     * surface it lists. */
    if (st->room[VAL_ROOM_CMDS + VAL_CMDS_RECON_Y] < y_bytes ||
        st->room[VAL_ROOM_CMDS + VAL_CMDS_RECON_UV] < uv_bytes ||
        st->room[VAL_ROOM_CMDS + VAL_CMDS_RMAP_Y] < y_bytes ||
        st->room[VAL_ROOM_CMDS + VAL_CMDS_RMAP_UV] < uv_bytes ||
        st->room[VAL_ROOM_CMDS + VAL_CMDS_AUX] < (codec == 2u ? VAL_VC1_AUX_MIN : 4096u) ||
        (codec != 2u &&
         st->room[VAL_ROOM_CMDS + VAL_CMDS_INTRA] < (codec == 1u ? VAL_H264_REF_CACHE_MIN : 4096u)))
        return false;
    for (i = 0; i < 32u; ++i)
        if (st->room[i] < ((i & 1u) ? uv_bytes : y_bytes))
            return false;
    mb_w = coded_w / 16u;
    mb_h = coded_h / 16u;
    mb_rows = codec == 2u ? vc1_slice_rows(st, msg_op, mb_w, mb_h, display_h) : mb_h;
    if (!mb_in_picture(msg->payload.render.first_mb, mb_w, mb_rows) ||
        !mb_in_picture(msg->payload.render.last_mb, mb_w, mb_rows) ||
        msg->payload.render.first_mb > msg->payload.render.last_mb)
        return false;
    /* The packed bitplane holds 4 bits per macroblock. Where the fetch stops is not established, so
     * a byte per macroblock, in whole 4 KiB granules, must be readable. */
    if (codec == 2u && st->room[VAL_ROOM_BITPLANE] <
                           ((mb_w * mb_h + VAL_VC1_BASE_ALIGN - 1u) & ~(VAL_VC1_BASE_ALIGN - 1u)))
        return false;
    if (st->has_col_cur || st->has_col_ref) {
        uint32_t col_min = (st->col_codec == 1u)   ? ((mb_w * mb_h + 100u) * 128u)
                           : (st->col_codec == 2u) ? ((mb_w * mb_h + 1u) * VAL_VC1_MB_PARAM_BYTES)
                                                   : ((mb_w * mb_h + 4u) * 200u);
        if (st->has_col_cur && st->room[VAL_ROOM_COL_CUR] < col_min)
            return false;
        if (st->has_col_ref && st->room[VAL_ROOM_COL_REF] < col_min)
            return false;
    }
    return true;
}

static bool repack_hdr_lldma(struct val_ctx *ctx, uint32_t codec, uint8_t *stream, uint32_t idx,
                             uint32_t kind_mask)
{
    uint32_t orig_va = rd32(stream + idx * 4u);
    uint32_t new_va = 0u;
    if (!orig_va)
        return true;
    if (!repack_lldma_chain(ctx, codec, orig_va, kind_mask, &new_va, NULL))
        return false;
    wr32(stream + idx * 4u, new_va);
    return true;
}

/* P: an LLDMA (bitstream) or SLLDMA (VLC) command word. BYTES_OUT may be NULL. */
static bool repack_list_word(struct val_ctx *ctx, uint32_t codec, uint8_t *p, uint32_t *bytes_out)
{
    const uint32_t w = rd32(p), op = w & MSVDX_CMD_OP_MASK;
    const uint32_t orig_va = (w & 0x0fffffffu) << 4;
    uint32_t new_va = 0u;
    if (!orig_va ||
        !repack_lldma_chain(ctx, codec, orig_va,
                            op == MSVDX_CMD_SLLDMA ? VAL_LLDMA_VLC : VAL_LLDMA_BITSTREAM, &new_va,
                            bytes_out))
        return false;
    wr32(p, op | ((new_va >> 4) & 0x0fffffffu));
    return true;
}

static bool validate_cmd_stream(struct val_ctx *ctx, uint32_t codec, uint8_t *stream,
                                uint32_t word_count, struct val_slice_vas *st)
{
    uint32_t pos = 0u, skip_end = 0u;
    bool completed = false, vc1_header = false, sr_setup = false;
    while (pos < word_count) {
        uint32_t w = rd32(stream + pos * 4u);
        uint32_t op = w & MSVDX_CMD_OP_MASK;
        ++pos;
        if (op == MSVDX_CMD_NOP) {
            /* No operands. */
        } else if (op == MSVDX_CMD_COMPLETION) {
            completed = (pos == word_count) && (skip_end == 0u);
            break;
        } else if (op == MSVDX_CMD_HEADER || op == MSVDX_CMD_HEADER_VC1) {
            uint32_t extra = (op == MSVDX_CMD_HEADER_VC1) ? 5u : 3u;
            /* Never in a skip body, which the firmware could skip. */
            if (skip_end || (op == MSVDX_CMD_HEADER_VC1) != (codec == 2u) ||
                extra > word_count - pos)
                return false;
            if (op == MSVDX_CMD_HEADER_VC1) {
                /* The range-map bases the firmware takes from the header: 4 KiB aligned, never 0.
                 * The first carries the range-map flags in bits 7:0. */
                uint32_t ry = rd32(stream + pos * 4u);
                uint32_t ruv = rd32(stream + (pos + 1u) * 4u);
                if (ry < VAL_VC1_BASE_ALIGN || (ry & 0x0f00u) || !ruv ||
                    (ruv & (VAL_VC1_BASE_ALIGN - 1u)))
                    return false;
                note_room(ctx->in, st, VAL_ROOM_CMDS + VAL_CMDS_RMAP_Y,
                          ry & ~(VAL_VC1_BASE_ALIGN - 1u), true);
                note_room(ctx->in, st, VAL_ROOM_CMDS + VAL_CMDS_RMAP_UV, ruv, true);
                vc1_header = true;
            }
            if (!repack_hdr_lldma(ctx, codec, stream, pos + extra - 2u, VAL_LLDMA_SAVE) ||
                !repack_hdr_lldma(ctx, codec, stream, pos + extra - 1u, VAL_LLDMA_RESTORE))
                return false;
            pos += extra;
        } else if (op == MSVDX_CMD_REGVALPAIR_WRITE) {
            uint32_t flags = w & 0x0ff00000u;
            uint32_t pairs = w & 0x000fffffu;
            uint32_t i;
            if (flags || pairs > (word_count - pos) / 2u)
                return false;
            for (i = 0; i < pairs; ++i)
                if (!validate_fe_reg(ctx->in, st, codec, rd32(stream + (pos + i * 2u) * 4u),
                                     rd32(stream + (pos + i * 2u + 1u) * 4u), !skip_end))
                    return false;
            pos += pairs * 2u;
        } else if (op == MSVDX_CMD_RENDEC_WRITE) {
            uint32_t body = w & 0x000fffffu;
            if ((w & 0x0ff00000u) || body > word_count - pos)
                return false;
            /* In a skip body none of its registers could count as this job's. */
            if (skip_end || !validate_rendec_block(ctx->in, st, codec, stream + pos * 4u, body))
                return false;
            pos += body;
        } else if (op == MSVDX_CMD_CONDITIONAL_SKIP) {
            uint32_t cond = (w >> 20) & 0x0fu;
            uint32_t body = w & 0x000fffffu;
            if (skip_end || (w & 0x0f000000u) || cond != 1u || !body || body >= word_count - pos)
                return false;
            skip_end = pos + body;
            continue;
        } else if (op == MSVDX_CMD_SR_SETUP) {
            /* Never in a skip body: the firmware fails a VLD slice whose stream ran no SR_SETUP. */
            /* The firmware takes the count's low 24 bits and knows nothing of the chain. A count
             * past the chain stalls the shift register; one short of it leaves channel 2
             * undelivered, and the next SR_SETUP's DMA wait expires (a HOLD). So the count must be
             * the chain's total. */
            uint32_t offset, count, chain = 0u;
            if (skip_end || (w & 0x0fffffffu & ~MSVDX_SR_SETUP_FLAGS) ||
                word_count - pos < MSVDX_SR_SETUP_OPERANDS)
                return false;
            offset = rd32(stream + pos * 4u);
            count = rd32(stream + (pos + 1u) * 4u);
            if (!count || count >= (1u << 24) || offset >= 8u * count ||
                (rd32(stream + (pos + 2u) * 4u) & MSVDX_CMD_OP_MASK) != MSVDX_CMD_LLDMA ||
                !repack_list_word(ctx, codec, stream + (pos + 2u) * 4u, &chain) || chain != count)
                return false;
            pos += MSVDX_SR_SETUP_OPERANDS;
            sr_setup = true;
        } else if (op == MSVDX_CMD_SLLDMA) {
            /* A VLC table. A bitstream LLDMA outside SR_SETUP is refused: it would feed the shift
             * register past SR_SETUP's count. */
            if (!repack_list_word(ctx, codec, stream + (pos - 1u) * 4u, NULL))
                return false;
        } else {
            return false;
        }
        if (skip_end) {
            if (pos > skip_end)
                return false;
            if (pos == skip_end)
                skip_end = 0u;
        }
    }
    return completed && sr_setup && (codec != 2u || vc1_header);
}

static bool validate_render_slice(struct val_ctx *ctx, const struct msvdx_message *in_msg,
                                  struct val_slice_vas *pic_st, struct msvdx_message *out_msg)
{
    uint32_t dw[8], slice_off = 0u, stream_sh_off = 0u, stream_sh_va = 0u, rdesc_sh_va = 0u;
    uint32_t codec = 0u;
    uint32_t slice_bytes = in_msg->payload.render.buffer_size;
    uint8_t *stream_dst;

    if (!opmode_valid(in_msg->payload.render.operating_mode, ctx->in->stride_mask, NULL, &codec))
        return false;
    if (!slice_bytes || (slice_bytes & 3u) || slice_bytes > MSVDX_CMD_SEG_MAX_BYTES)
        return false;
    if (!read_lldma_desc(ctx->in, in_msg->payload.render.lldma_address, dw))
        return false;
    /* The RENDER_VLD descriptor of msvdx_cmd.c: one link of the whole slice to the core DMA
     * port. */
    if (dw[0] != 0u || dw[1] != (0x80040000u | (slice_bytes / 4u)) || dw[2] != 0x0350u ||
        dw[3] != 0x04000000u || dw[4] != 0u || dw[5] != 0u || dw[7] != 0u)
        return false;
    if (!cmd_va_to_off(ctx->in, dw[6], slice_bytes, 3u, &slice_off))
        return false;
    if (!shadow_alloc(ctx, slice_bytes, 16u, &stream_sh_off, &stream_sh_va))
        return false;
    stream_dst = ctx->out->shadow_buf + stream_sh_off;
    memcpy(stream_dst, ctx->in->cmd_data + slice_off, slice_bytes);

    pic_st->vc1_seen = 0u;
    if (!validate_cmd_stream(ctx, codec, stream_dst, slice_bytes / 4u, pic_st))
        return false;
    if (!validate_slice_vas(ctx->in, pic_st, in_msg))
        return false;

    dw[6] = stream_sh_va;
    dw[7] = 0u;
    if (!emit_lldma_desc(ctx, dw, NULL, &rdesc_sh_va))
        return false;

    *out_msg = *in_msg;
    out_msg->payload.render.lldma_address = rdesc_sh_va;
    return true;
}

enum msvdx_status msvdx_validate_submit(const struct msvdx_validate_in *in,
                                        struct msvdx_validate_out *out)
{
    struct val_ctx ctx;
    struct val_slice_vas pic_st;
    uint32_t i, pic_codec = 0u;
    bool mbaff = false;

    if (!in || !out || !in->cmd_data || !out->shadow_buf || !out->msgs_out || !in->bos ||
        !in->bo_count || !in->msg_count || !in->msg_bytes ||
        (in->chip != MSVDX_FW_CHIP_POULSBO && in->chip != MSVDX_FW_CHIP_LINCROFT))
        return MSVDX_ARGUMENT;
    if (in->cmd_size == 0u || in->cmd_size > MSVDX_VALIDATE_MAX_CMD_BYTES || in->shadow_cap == 0u ||
        in->shadow_cap > MSVDX_VALIDATE_MAX_CMD_BYTES || (in->shadow_va & 15u) ||
        in->shadow_cap > 0xffffffffu - in->shadow_va || in->cmd_size > 0xffffffffu - in->cmd_va)
        return MSVDX_RANGE;
    if ((in->msg_offset & 3u) || in->msg_bytes > in->cmd_size ||
        in->msg_offset > in->cmd_size - in->msg_bytes)
        return MSVDX_RANGE;
    if (in->msg_bytes % MSVDX_RENDER_BYTES || in->msg_bytes / MSVDX_RENDER_BYTES != in->msg_count)
        return MSVDX_LENGTH;

    memset(&ctx, 0, sizeof(ctx));
    memset(&pic_st, 0, sizeof(pic_st));
    ctx.in = in;
    ctx.out = out;

    for (i = 0; i < in->msg_count; ++i) {
        const uint8_t *src_msg = in->cmd_data + in->msg_offset + (size_t)i * MSVDX_RENDER_BYTES;
        uint8_t *dst_msg = out->msgs_out + (size_t)i * MSVDX_RENDER_BYTES;
        struct msvdx_message m, repacked;
        uint32_t flags, codec = 0u;
        if (msvdx_message_decode(src_msg, MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &m) != MSVDX_OK ||
            m.message_id != MSVDX_RENDER_ID)
            return MSVDX_RANGE;
        flags = m.payload.render.flags;
        if ((flags & ~VAL_RENDER_ALLOWED_FLAGS) || !(flags & MSVDX_RENDER_FLAG_VLD))
            return MSVDX_RANGE;
        if (i + 1u < in->msg_count) {
            if ((flags & MSVDX_RENDER_FLAG_HOST_INT) || !(flags & MSVDX_RENDER_FLAG_NO_RESPONSE))
                return MSVDX_RANGE;
        } else {
            if (!(flags & MSVDX_RENDER_FLAG_HOST_INT) || (flags & MSVDX_RENDER_FLAG_NO_RESPONSE))
                return MSVDX_RANGE;
        }
        if (!opmode_valid(m.payload.render.operating_mode, in->stride_mask, NULL, &codec))
            return MSVDX_RANGE;
        if (i == 0u)
            pic_codec = codec;
        else if (codec != pic_codec)
            return MSVDX_RANGE;
        if ((flags & MSVDX_RENDER_FLAG_VC1_BITPLANE) && codec != 2u)
            return MSVDX_RANGE;
        if (flags & MSVDX_RENDER_FLAG_H264_MBAFF) {
            if (codec != MSVDX_VALIDATE_CODEC_H264)
                return MSVDX_RANGE;
            mbaff = true;
        }
        if (!validate_render_slice(&ctx, &m, &pic_st, &repacked))
            return MSVDX_RANGE;
        if (msvdx_message_encode(&repacked, MSVDX_HOST_TO_MTX, dst_msg, MSVDX_RENDER_BYTES) !=
            MSVDX_OK)
            return MSVDX_RANGE;
    }
    out->shadow_used = ctx.used;
    out->codec = pic_codec;
    out->mbaff = mbaff;
    return MSVDX_OK;
}
