// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_cmd.h"
#include "msvdx_validate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

#define CMD_VA 0x60000000u
#define SHADOW_VA 0x4a280000u
#define BS_VA 0x61000000u
#define VLC_VA 0x61100000u
#define SURF_VA 0x62000000u
#define REF_VA 0x62100000u
#define STATE_VA 0x63000000u
#define CACHE_VA 0x64000000u
#define COL_CUR_VA 0x65000000u
#define COL_REF_VA 0x65100000u
#define KSTATE_VA 0x4a2a0000u
#define AUX_VA 0x66000000u
#define BP_VA 0x67000000u

#define CMD_SIZE 32768u
#define CMD_STREAM_BYTES 16384u
#define LLDMA_OFF 16384u
#define LLDMA_CAP 256u
#define MSG_OFF 24576u
#define MSG_CAP 64u

static uint32_t load32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

struct fixture {
    uint8_t cmd[CMD_SIZE];
    uint8_t shadow[CMD_SIZE];
    uint8_t msgs_out[MSG_CAP * MSVDX_RENDER_BYTES];
    struct msvdx_cmd_writer w;
    struct msvdx_validate_bo bos[11];
    uint32_t bo_count;
};

static void fixture_init(struct fixture *f)
{
    struct msvdx_cmd_layout lay = {f->cmd,    CMD_VA,  CMD_STREAM_BYTES, LLDMA_OFF,
                                   LLDMA_CAP, MSG_OFF, MSG_CAP};
    memset(f, 0, sizeof(*f));
    CHECK(msvdx_cmd_init(&f->w, &lay));
    f->bos[0] = (struct msvdx_validate_bo){CMD_VA, CMD_SIZE, false};
    f->bos[1] = (struct msvdx_validate_bo){BS_VA, 262144u, false};
    f->bos[2] = (struct msvdx_validate_bo){VLC_VA, 4096u, false};
    f->bos[3] = (struct msvdx_validate_bo){SURF_VA, 512u * 96u, true};
    f->bos[4] = (struct msvdx_validate_bo){REF_VA, 512u * 96u, false};
    f->bos[5] = (struct msvdx_validate_bo){STATE_VA, 4096u, true};
    f->bos[6] = (struct msvdx_validate_bo){CACHE_VA, 512u * 1024u, true};
    f->bos[7] = (struct msvdx_validate_bo){COL_CUR_VA, 65536u, true};
    f->bos[8] = (struct msvdx_validate_bo){COL_REF_VA, 65536u, false};
    f->bo_count = 9u;
}

static uint32_t g_state_va = KSTATE_VA;

/* Address-register defaults a producer writes once per job (see
 * pb_va_emit_addr_defaults); OMIT_* drop one part to show the refusal. */
enum {
    OMIT_AUX_INTRA = 1u << 0,
    OMIT_RMAP = 1u << 1,
    OMIT_REF_LAST = 1u << 2, /* 31 of the 32 reference words */
    ZERO_REF3 = 1u << 3,     /* reference slot 3 luma = 0 */
    IN_SKIP = 1u << 4,       /* the whole block inside a SAME_CONTEXT skip */
    BAD_THEN_GOOD = 1u << 5, /* reference slot 0 first outside every BO */
    CODED_REWRITE = 1u << 6, /* the coded size first written as 16x16 */
    CODED_IN_SKIP = 1u << 7, /* a coded-size write inside a skip body */
};
static unsigned g_defaults_flags;
static uint32_t g_mpeg4_fe_reg; /* optional extra FE write in the MPEG-4 job */
static uint32_t g_h264_pps0;    /* H.264 FE PPS0 value */
/* Entropy decoder controls (codec mode in bits 2:0, profile 4:3); 0: not written. */
static uint32_t g_mpeg2_fe_entdec = 0x0bu;
static uint32_t g_mpeg2_be_entdec = 0x0bu;
static bool g_mpeg2_fe_entdec_in_skip; /* the FE control only inside a skip body */
static unsigned g_mpeg2_sr;           /* 0: one SR_SETUP; 1: none; 2: only in a skip body; 3: two */
static uint32_t g_mpeg4_sps1 = 0x10u; /* MPEG-4 BE VOP SPS1 (0x0e5c); 0: not written */
static bool g_mpeg2_no_disp;          /* the 0x1000 chunk starts at CODED */
static uint32_t g_mpeg2_extra_dest;   /* an extra RENDEC chunk per slice: its register */
static uint32_t g_mpeg2_extra_words;  /* and its word count (0: none) */
static uint32_t g_mpeg2_vlc_tables = 1u; /* VLC tables per slice */
static bool g_mpeg2_standalone_bs;       /* a standalone bitstream LLDMA after SR_SETUP */

/* The geometry of the H.264, MPEG-2 and MPEG-4 pictures: four macroblock columns, g_rows rows. */
static uint32_t g_rows = 4u;
static uint32_t g_first_x, g_first_y; /* of the H.264 or MPEG-4 slice */
static bool g_h264_field, g_h264_mbaff;
static uint32_t g_mpeg2_structure = 3u, g_mpeg2_row;
#define NO_ROW 0xffffffffu
static uint32_t g_mpeg2_raw_row = NO_ROW; /* a start row the builder does not wrap */
static bool g_mpeg4_interlaced, g_mpeg4_short;
static uint32_t g_mpeg4_gobs = 4u << 6 | 4u << 1; /* four macroblocks each, four of them */
/* One geometry register, or a front-end and a back-end one, with some bits flipped; or one left out. */
static uint32_t g_bend_reg, g_bend_reg2, g_bend_bits, g_omit_reg;
static bool g_mpeg2_row_in_skip; /* the front end's start row a second time, inside a skip body */
static uint32_t g_omit_after;    /* the writes of g_omit_reg that still go out */

static uint32_t picture_size(void)
{
    return ((g_rows * 16u - 1u) << 12) | 63u;
}

static uint32_t bent(uint32_t reg, uint32_t value)
{
    return reg == g_bend_reg || reg == g_bend_reg2 ? value ^ g_bend_bits : value;
}

static void put_fe(struct msvdx_cmd_writer *w, uint32_t reg, uint32_t value)
{
    if (reg != g_omit_reg || (g_omit_after && g_omit_after--))
        CHECK(msvdx_cmd_reg_put(w, 0x04800000u + reg, bent(reg, value)));
}

static void put_be(struct msvdx_cmd_writer *w, uint32_t reg, const uint32_t *words, uint32_t count)
{
    uint32_t i;
    bool open = false;
    for (i = 0; i < count; ++i) {
        if (reg + i * 4u == g_omit_reg) {
            if (open)
                CHECK(msvdx_cmd_rendec_chunk_end(w));
            open = false;
            continue;
        }
        if (!open)
            CHECK(msvdx_cmd_rendec_chunk_begin(w, reg + i * 4u));
        open = true;
        CHECK(msvdx_cmd_rendec_put(w, bent(reg + i * 4u, words[i])));
    }
    if (open)
        CHECK(msvdx_cmd_rendec_chunk_end(w));
}

static void emit_mpeg2_geometry(struct msvdx_cmd_writer *w, uint32_t row)
{
    if (g_mpeg2_raw_row != NO_ROW)
        row = g_mpeg2_raw_row;
    const uint32_t be[6] = {3u, g_rows - 1u, 0u, 0u, 0x10u | g_mpeg2_structure, row << 5 | 1u};
    CHECK(msvdx_cmd_reg_begin(w, 0u));
    put_fe(w, 0x0e0cu, g_mpeg2_structure << 1);
    put_fe(w, 0x0e10u, 0x0001ffffu);
    put_fe(w, 0x0e14u, row << 21 | 1u << 16);
    CHECK(msvdx_cmd_reg_end(w));
    CHECK(msvdx_cmd_rendec_begin(w));
    put_be(w, 0x0e50u, be, 6u);
    CHECK(msvdx_cmd_rendec_end(w));
    if (g_mpeg2_row_in_skip) {
        CHECK(msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT));
        CHECK(msvdx_cmd_reg_begin(w, 0u));
        put_fe(w, 0x0e14u, row << 21 | 1u << 16);
        CHECK(msvdx_cmd_reg_end(w));
        CHECK(msvdx_cmd_skip_end(w));
    }
}

static void emit_addr_defaults(struct msvdx_cmd_writer *w)
{
    uint32_t i, words;
    if (g_defaults_flags & IN_SKIP)
        CHECK(msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT));
    CHECK(msvdx_cmd_rendec_begin(w));
    if (g_defaults_flags & CODED_REWRITE) {
        CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1004u));
        CHECK(msvdx_cmd_rendec_put(w, (15u << 12) | 15u));
        CHECK(msvdx_cmd_rendec_chunk_end(w));
    }
    if (g_defaults_flags & BAD_THEN_GOOD) {
        CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1100u));
        CHECK(msvdx_cmd_rendec_put(w, 0x7ff00000u));
        CHECK(msvdx_cmd_rendec_chunk_end(w));
    }
    if (!(g_defaults_flags & OMIT_AUX_INTRA)) {
        CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1014u));
        CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
        CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
        CHECK(msvdx_cmd_rendec_chunk_end(w));
    }
    if (!(g_defaults_flags & OMIT_RMAP)) {
        CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1028u));
        CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
        CHECK(msvdx_cmd_rendec_put(w, SURF_VA + 512u * 64u));
        CHECK(msvdx_cmd_rendec_chunk_end(w));
    }
    words = (g_defaults_flags & OMIT_REF_LAST) ? 31u : 32u;
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1100u));
    for (i = 0; i < words; ++i)
        CHECK(msvdx_cmd_rendec_put(w, ((g_defaults_flags & ZERO_REF3) && i == 6u) ? 0u
                                      : (i & 1u) ? REF_VA + 512u * 64u
                                                 : REF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_end(w));
    if (g_defaults_flags & IN_SKIP)
        CHECK(msvdx_cmd_skip_end(w));
    if (g_defaults_flags & CODED_IN_SKIP) {
        /* The size every builder writes (64x64), but where the firmware may skip it. */
        CHECK(msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT));
        CHECK(msvdx_cmd_rendec_begin(w));
        CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1004u));
        CHECK(msvdx_cmd_rendec_put(w, (63u << 12) | 63u));
        CHECK(msvdx_cmd_rendec_chunk_end(w));
        CHECK(msvdx_cmd_rendec_end(w));
        CHECK(msvdx_cmd_skip_end(w));
    }
}

static struct msvdx_validate_out g_out; /* the last run_val's output */

static enum msvdx_status run_val(struct fixture *f, enum msvdx_fw_chip chip, uint32_t stride_mask,
                                 uint32_t msg_count, uint32_t *shadow_used_out)
{
    struct msvdx_validate_in in = {
        chip,
        stride_mask,
        f->cmd,
        CMD_VA,
        CMD_SIZE,
        MSG_OFF,
        msg_count * MSVDX_RENDER_BYTES,
        msg_count,
        f->bos,
        f->bo_count,
        SHADOW_VA,
        sizeof(f->shadow),
        g_state_va,
    };
    struct msvdx_validate_out out = {f->shadow, 0u, f->msgs_out, 0u, false};
    enum msvdx_status st = msvdx_validate_submit(&in, &out);
    g_out = out;
    if (shadow_used_out)
        *shadow_used_out = out.shadow_used;
    return st;
}

static uint32_t build_mpeg2_valid(struct fixture *f, uint32_t slices)
{
    uint32_t i, k;
    /* 64x64, stride_mode=4 (512 B), codec=3 (MPEG-2), chroma=1. */
    const uint32_t op = (4u << 24) | (1u << 20) | (3u << 16) | (1u << 13) | (1u << 12);
    const uint32_t sz = picture_size();
    for (i = 0; i < slices; ++i) {
        CHECK(msvdx_cmd_begin_slice_raw(&f->w));
        if (i == 0u)
            emit_addr_defaults(&f->w);
        if (g_mpeg2_fe_entdec_in_skip) {
            CHECK(msvdx_cmd_skip_begin(&f->w, MSVDX_SKIP_SAME_CONTEXT));
            CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
            CHECK(msvdx_cmd_reg_put(&f->w, 0x0480080cu, g_mpeg2_fe_entdec));
            CHECK(msvdx_cmd_reg_end(&f->w));
            CHECK(msvdx_cmd_skip_end(&f->w));
        }
        CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
        CHECK(msvdx_cmd_reg_put(&f->w, 0x048008ecu, 0x00000010u));
        CHECK(msvdx_cmd_reg_end(&f->w));
        for (k = 0; k < g_mpeg2_vlc_tables; ++k)
            CHECK(
                msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_VLC_TABLE, VLC_VA, 746u, 0u, true, NULL));
        if (g_mpeg2_sr == 2u)
            CHECK(msvdx_cmd_skip_begin(&f->w, MSVDX_SKIP_SAME_CONTEXT));
        if (g_mpeg2_sr != 1u) {
            CHECK(msvdx_cmd_bitstream_begin(&f->w, BS_VA + i * 256u, 128u, 0u, 0u));
            CHECK(msvdx_cmd_bitstream_chain(&f->w, BS_VA + i * 256u + 128u, 64u));
            if (g_mpeg2_sr == 3u)
                CHECK(msvdx_cmd_bitstream_begin(&f->w, BS_VA + i * 256u, 128u, 0u, 0u));
            if (g_mpeg2_standalone_bs)
                CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_BITSTREAM, BS_VA + i * 256u + 192u,
                                            32u, 0u, true, NULL));
        }
        if (g_mpeg2_sr == 2u)
            CHECK(msvdx_cmd_skip_end(&f->w));
        CHECK(msvdx_cmd_rendec_begin(&f->w));
        CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, g_mpeg2_no_disp ? 0x1004u : 0x1000u));
        if (!g_mpeg2_no_disp)
            CHECK(msvdx_cmd_rendec_put(&f->w, sz));
        CHECK(msvdx_cmd_rendec_put(&f->w, sz));
        CHECK(msvdx_cmd_rendec_put(&f->w, op));
        CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA));
        CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA + 512u * 64u));
        CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
        if (g_mpeg2_be_entdec) {
            CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0810u));
            CHECK(msvdx_cmd_rendec_put(&f->w, g_mpeg2_be_entdec));
            CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
        }
        CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x1100u));
        CHECK(msvdx_cmd_rendec_put(&f->w, REF_VA));
        CHECK(msvdx_cmd_rendec_put(&f->w, REF_VA + 512u * 64u));
        CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
        CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x1400u));
        CHECK(msvdx_cmd_rendec_put(&f->w, 0x0du));
        CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
        if (g_mpeg2_extra_words) {
            CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, g_mpeg2_extra_dest));
            for (k = 0; k < g_mpeg2_extra_words; ++k)
                CHECK(msvdx_cmd_rendec_put(&f->w, 0xffffffffu - k));
            CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
        }
        CHECK(msvdx_cmd_rendec_end(&f->w));
        emit_mpeg2_geometry(&f->w,
                            (g_mpeg2_row + i) % (g_mpeg2_structure == 3u ? g_rows : g_rows / 2u));
        if (g_mpeg2_fe_entdec && !g_mpeg2_fe_entdec_in_skip) {
            CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
            CHECK(msvdx_cmd_reg_put(&f->w, 0x0480080cu, g_mpeg2_fe_entdec));
            CHECK(msvdx_cmd_reg_end(&f->w));
        }
        CHECK(msvdx_cmd_end_slice(&f->w, 1u, op, 0u, (uint16_t)((g_rows - 1u) << 8 | 3u), 0u));
    }
    return msvdx_cmd_finalize_picture(&f->w, true);
}

static uint32_t build_h264_valid(struct fixture *f)
{
    uint32_t save_va = 0u, rest_va = 0u;
    const uint32_t op = (4u << 24) | (2u << 20) | (1u << 16) | (1u << 12);
    const uint32_t sz = picture_size();
    const uint32_t rows = g_h264_field ? g_rows / 2u : g_rows;
    const uint32_t geometry[7] = {
        0x2003u,
        g_h264_pps0,
        (rows * 4u - 1u) << 16 | (rows - 1u) << 8 | (g_h264_mbaff ? 4u : 0u) |
            (g_h264_field ? 2u : 0u),
        0x00050000u,
        g_first_y << 24 | g_first_x << 16 | 26u << 10,
        COL_CUR_VA,
        0u,
    };
    const uint32_t first_mb = (g_first_y >> (g_h264_mbaff ? 1u : 0u)) * 4u + g_first_x;
    uint32_t i;
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_H264_PRELOAD_SAVE, STATE_VA, 0x198u, 0u, false,
                                &save_va));
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_H264_PRELOAD_RESTORE, STATE_VA, 0x198u, 0u,
                                false, &rest_va));
    CHECK(msvdx_cmd_begin_slice(&f->w, 0u, 0x0au, save_va, rest_va));
    {
        /* As the VA backend: the job writes AUX and intra in its 0x1000 chunk. */
        unsigned saved = g_defaults_flags;
        g_defaults_flags |= OMIT_AUX_INTRA;
        emit_addr_defaults(&f->w);
        g_defaults_flags = saved;
    }
    CHECK(msvdx_cmd_skip_begin(&f->w, MSVDX_SKIP_SAME_CONTEXT));
    CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
    CHECK(msvdx_cmd_reg_put(&f->w, 0x048008ecu, 0u));
    CHECK(msvdx_cmd_reg_end(&f->w));
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_VLC_TABLE, VLC_VA, 1032u, 0u, true, NULL));
    CHECK(msvdx_cmd_skip_end(&f->w));
    CHECK(msvdx_cmd_bitstream_begin(&f->w, BS_VA, 256u, 8u, MSVDX_SR_FLAG_RBDU_EXTRACT));
    CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
    CHECK(msvdx_cmd_reg_put(&f->w, 0x0480080cu, 0x11u));
    for (i = 0; i < 5u; ++i)
        put_fe(&f->w, 0x0a00u + i * 4u, geometry[i]);
    put_fe(&f->w, 0x0a18u, first_mb << 16);
    CHECK(msvdx_cmd_reg_end(&f->w));
    CHECK(msvdx_cmd_rendec_begin(&f->w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0810u));
    CHECK(msvdx_cmd_rendec_put(&f->w, 0x11u));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    put_be(&f->w, 0x0ad8u, geometry, 7u);
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0af4u));
    CHECK(msvdx_cmd_rendec_put(&f->w, 0u));
    CHECK(msvdx_cmd_rendec_put(&f->w, COL_REF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x1000u));
    CHECK(msvdx_cmd_rendec_put(&f->w, sz));
    CHECK(msvdx_cmd_rendec_put(&f->w, sz));
    CHECK(msvdx_cmd_rendec_put(&f->w, op));
    CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA));
    CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA + 512u * 64u));
    CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA));
    CHECK(msvdx_cmd_rendec_put(&f->w, CACHE_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    CHECK(msvdx_cmd_rendec_end(&f->w));
    CHECK(msvdx_cmd_end_slice(&f->w, 1u, op, (uint16_t)(g_first_y << 8 | g_first_x),
                              (uint16_t)((rows - 1u) << 8 | 3u),
                              g_h264_mbaff ? MSVDX_RENDER_FLAG_H264_MBAFF : 0u));
    return msvdx_cmd_finalize_picture(&f->w, true);
}

static uint32_t build_mpeg4_valid(struct fixture *f)
{
    uint32_t save_va = 0u, rest_va = 0u;
    const uint32_t op = (4u << 24) | (2u << 20) | (4u << 16) | (1u << 13) | (1u << 12) |
                        (g_mpeg4_interlaced ? 1u << 11 : 0u);
    const uint32_t sz = picture_size();
    const uint32_t be_sps[2] = {g_mpeg4_short ? 4u : 0u, 3u << 7 | (g_rows - 1u)};
    const uint32_t start = g_first_y << 7 | g_first_x;
    const uint32_t sps1 = g_mpeg4_sps1 | (g_mpeg4_interlaced ? 1u : 0u);
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_MPEG4_FE_SAVE, STATE_VA, 0x440u, 0u, false,
                                &save_va));
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_MPEG4_FE_RESTORE, STATE_VA, 0x440u, 0u, false,
                                &rest_va));
    CHECK(msvdx_cmd_begin_slice(&f->w, 0u, 0x08u, save_va, rest_va));
    emit_addr_defaults(&f->w);
    CHECK(msvdx_cmd_skip_begin(&f->w, MSVDX_SKIP_SAME_CONTEXT));
    CHECK(msvdx_cmd_lldma_build(&f->w, MSVDX_LLDMA_VLC_TABLE, VLC_VA, 1934u, 0u, true, NULL));
    CHECK(msvdx_cmd_skip_end(&f->w));
    CHECK(msvdx_cmd_bitstream_begin(&f->w, BS_VA, 128u, 0u, 0u));
    CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
    CHECK(msvdx_cmd_reg_put(&f->w, 0x0480080cu, 0x14u));
    put_fe(&f->w, 0x0e00u, (g_mpeg4_short ? 1u << 10 : 0u) | 3u);
    put_fe(&f->w, 0x0e04u, (g_rows - 1u) << 9 | 5u << 5 | (g_mpeg4_interlaced ? 1u : 0u));
    put_fe(&f->w, 0x0e08u, 0x00010000u);
    if (g_mpeg4_short)
        put_fe(&f->w, 0x0e0cu, g_mpeg4_gobs);
    put_fe(&f->w, 0x0e10u, 5u << 14 | start);
    CHECK(msvdx_cmd_reg_end(&f->w));
    if (g_mpeg4_fe_reg) {
        CHECK(msvdx_cmd_reg_begin(&f->w, 0u));
        CHECK(msvdx_cmd_reg_put(&f->w, g_mpeg4_fe_reg, 0u));
        CHECK(msvdx_cmd_reg_end(&f->w));
    }
    CHECK(msvdx_cmd_rendec_begin(&f->w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0810u));
    CHECK(msvdx_cmd_rendec_put(&f->w, 0x14u));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    put_be(&f->w, 0x0e50u, be_sps, 2u);
    if (g_mpeg4_sps1)
        put_be(&f->w, 0x0e5cu, &sps1, 1u);
    put_be(&f->w, 0x0e70u, &start, 1u);
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0eecu));
    CHECK(msvdx_cmd_rendec_put(&f->w, COL_CUR_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x0ef8u));
    CHECK(msvdx_cmd_rendec_put(&f->w, COL_REF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&f->w, 0x1000u));
    CHECK(msvdx_cmd_rendec_put(&f->w, sz));
    CHECK(msvdx_cmd_rendec_put(&f->w, sz));
    CHECK(msvdx_cmd_rendec_put(&f->w, op));
    CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA));
    CHECK(msvdx_cmd_rendec_put(&f->w, SURF_VA + 512u * 64u));
    CHECK(msvdx_cmd_rendec_chunk_end(&f->w));
    CHECK(msvdx_cmd_rendec_end(&f->w));
    CHECK(msvdx_cmd_end_slice(&f->w, 1u, op, 0u, (uint16_t)((g_rows - 1u) << 8 | 3u), 0u));
    return msvdx_cmd_finalize_picture(&f->w, true);
}

/* A one-slice VC-1 picture (64x64, 16 macroblocks) as a producer following
 * docs/re/findings/msvdx-command-registers.md would write it; VC1_* drop or bend
 * one part to show the refusal. */
enum {
    VC1_PLAIN_HEADER = 1u << 0, /* CMD_HEADER in place of CMD_HEADER_VC1 */
    VC1_NO_HEADER = 1u << 1,
    VC1_NO_PPS1 = 1u << 2,
    VC1_NO_BITPLANE = 1u << 3,        /* base 0 never written */
    VC1_BITPLANE_IN_SKIP = 1u << 4,   /* base 0 written only inside a skip body */
    VC1_BITPLANE_BAD_FIRST = 1u << 5, /* base 0 first outside every BO */
    VC1_BITPLANE_BASE1 = 1u << 6,     /* also writes base 1 (0x0c1c) */
    VC1_AUX_ON_SURFACE = 1u << 7,     /* AUX/MSB base on the 48 KiB surface */
    VC1_WRITE_INTRA = 1u << 8,        /* writes 0x1018 (INTRA_BUFFER_BASE) */
    VC1_HEADER_IN_SKIP = 1u << 9,     /* CMD_HEADER_VC1 wrapped inside COND_SKIP */
    VC1_NO_FE_GEOMETRY = 1u << 10,
    VC1_NO_BE_GEOMETRY = 1u << 11,
    VC1_FE_WIDTH_MISMATCH = 1u << 12,
    VC1_BE_HEIGHT_MISMATCH = 1u << 13,
    VC1_BE_FCM_MISMATCH = 1u << 14,
    VC1_BE_ROW_MISMATCH = 1u << 15,
    VC1_FE_PULLBACK_MISMATCH = 1u << 16,
    VC1_BE_PULLBACK_MISMATCH = 1u << 17,
    VC1_BAD_LAST_MB = 1u << 18,
};
static unsigned g_vc1_flags;
static uint32_t g_vc1_fcm, g_vc1_slice_row;
static uint32_t g_vc1_rmap_y = SURF_VA | 0x88u; /* both range-map flags set */
static uint32_t g_vc1_rmap_uv = SURF_VA + 512u * 64u;
static uint32_t g_vc1_pps1 = 0x04000000u; /* one plane present, packed layout */
static uint32_t g_vc1_bitplane = BP_VA;

static void vc1_put_bitplane(struct msvdx_cmd_writer *w, uint32_t value)
{
    CHECK(msvdx_cmd_reg_begin(w, 0u));
    CHECK(msvdx_cmd_reg_put(w, 0x04800c18u, value));
    CHECK(msvdx_cmd_reg_end(w));
}

static uint32_t build_vc1_valid(struct fixture *f)
{
    uint32_t save_va = 0u, rest_va = 0u, i;
    const bool field = g_vc1_fcm == 3u;
    const uint32_t rows = field ? 2u : 4u;
    /* Use 48 display lines for a field picture with a 64-line allocation. */
    const uint32_t display_h = field ? 48u : 64u;
    const uint32_t pull_x = 252u, pull_y = (display_h / 16u) * 64u - 4u;
    const uint16_t last_mb =
        (uint16_t)(((rows - 1u) << 8) | 3u | ((g_vc1_flags & VC1_BAD_LAST_MB) ? 0x0200u : 0u));
    /* Stride 512, Main or Advanced profile, VC-1, 4:2:0, PQUANT 5. */
    const uint32_t profile = g_vc1_fcm ? 2u : 1u;
    const uint32_t op =
        (4u << 24) | (profile << 20) | (2u << 16) | (1u << 12) | ((g_vc1_fcm >> 1) << 11) | 5u;
    const uint32_t sz = ((63u) << 12) | 63u;
    struct msvdx_cmd_writer *w = &f->w;

    f->bos[9] = (struct msvdx_validate_bo){AUX_VA, 1024u * 1024u, true};
    f->bos[10] = (struct msvdx_validate_bo){BP_VA, 4096u, false};
    f->bo_count = 11u;
    CHECK(
        msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VC1_PRELOAD_SAVE, STATE_VA, 12u, 0u, false, &save_va));
    CHECK(msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VC1_PRELOAD_RESTORE, STATE_VA, 12u, 0u, false,
                                &rest_va));
    if (g_vc1_flags & VC1_NO_HEADER)
        CHECK(msvdx_cmd_begin_slice_raw(w));
    else if (g_vc1_flags & VC1_HEADER_IN_SKIP) {
        const uint32_t hdr[6] = {
            MSVDX_CMD_HEADER_VC1, g_vc1_rmap_y, g_vc1_rmap_uv, 0x01u, save_va, rest_va};
        CHECK(msvdx_cmd_begin_slice_raw(w));
        CHECK(msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT));
        /* Emit raw CMD_HEADER_VC1 inside COND_SKIP body: must be refused. */
        for (i = 0; i < 6u; ++i)
            store32(f->cmd + (w->cmd_pos++) * 4u, hdr[i]);
        CHECK(msvdx_cmd_skip_end(w));
    } else if (g_vc1_flags & VC1_PLAIN_HEADER)
        CHECK(msvdx_cmd_begin_slice(w, 0u, 0x01u, save_va, rest_va));
    else
        CHECK(
            msvdx_cmd_begin_slice_vc1(w, 0u, g_vc1_rmap_y, g_vc1_rmap_uv, 0x01u, save_va, rest_va));
    CHECK(msvdx_cmd_rendec_begin(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1014u));
    CHECK(msvdx_cmd_rendec_put(w, (g_vc1_flags & VC1_AUX_ON_SURFACE) ? SURF_VA : AUX_VA));
    if (g_vc1_flags & VC1_WRITE_INTRA)
        CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1028u));
    CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
    CHECK(msvdx_cmd_rendec_put(w, SURF_VA + 512u * 64u));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1100u));
    for (i = 0; i < 32u; ++i)
        CHECK(msvdx_cmd_rendec_put(w, (i & 1u) ? REF_VA + 512u * 64u : REF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_end(w));
    CHECK(msvdx_cmd_skip_begin(w, MSVDX_SKIP_SAME_CONTEXT));
    CHECK(msvdx_cmd_lldma_build(w, MSVDX_LLDMA_VLC_TABLE, VLC_VA, 1934u, 0u, true, NULL));
    if (g_vc1_flags & VC1_BITPLANE_IN_SKIP)
        vc1_put_bitplane(w, g_vc1_bitplane);
    CHECK(msvdx_cmd_skip_end(w));
    CHECK(msvdx_cmd_bitstream_begin(w, BS_VA, 128u, 0u, 0u));
    CHECK(msvdx_cmd_reg_begin(w, 0u));
    CHECK(msvdx_cmd_reg_put(w, 0x0480080cu, (profile << 3) | 2u));
    CHECK(msvdx_cmd_reg_put(w, 0x04800c00u, 0x1u));
    if (!(g_vc1_flags & VC1_NO_FE_GEOMETRY)) {
        uint32_t width = (g_vc1_flags & VC1_FE_WIDTH_MISMATCH) ? 5u : 4u;
        CHECK(msvdx_cmd_reg_put(w, 0x04800c04u,
                                ((width - 1u) << 19) | ((rows - 1u) << 12) |
                                    (g_vc1_slice_row << 5) | g_vc1_fcm));
    }
    if (!(g_vc1_flags & VC1_NO_PPS1))
        CHECK(msvdx_cmd_reg_put(w, 0x04800c08u, g_vc1_pps1));
    CHECK(msvdx_cmd_reg_put(w, 0x04800c0cu, 0x5u));
    CHECK(msvdx_cmd_reg_put(w, 0x04800c10u,
                            (pull_x << 16) |
                                (pull_y + ((g_vc1_flags & VC1_FE_PULLBACK_MISMATCH) ? 64u : 0u))));
    CHECK(msvdx_cmd_reg_put(w, 0x04800c14u, 0u));
    if (g_vc1_flags & VC1_BITPLANE_BASE1)
        CHECK(msvdx_cmd_reg_put(w, 0x04800c1cu, BP_VA));
    CHECK(msvdx_cmd_reg_end(w));
    if (g_vc1_flags & VC1_BITPLANE_BAD_FIRST)
        vc1_put_bitplane(w, 0x7ff00000u);
    if (!(g_vc1_flags & (VC1_NO_BITPLANE | VC1_BITPLANE_IN_SKIP)))
        vc1_put_bitplane(w, g_vc1_bitplane);
    CHECK(msvdx_cmd_rendec_begin(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0810u));
    CHECK(msvdx_cmd_rendec_put(w, (profile << 3) | 2u));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0c50u));
    CHECK(msvdx_cmd_rendec_put(w, 0u));
    if (!(g_vc1_flags & VC1_NO_BE_GEOMETRY)) {
        CHECK(msvdx_cmd_rendec_put(w, (g_vc1_flags & VC1_BE_HEIGHT_MISMATCH) ? rows : rows - 1u));
        CHECK(msvdx_cmd_rendec_put(w, 3u));
    }
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0c64u));
    CHECK(msvdx_cmd_rendec_put(w, (g_vc1_flags & VC1_BE_FCM_MISMATCH) ? 6u : g_vc1_fcm << 1));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0c74u));
    CHECK(
        msvdx_cmd_rendec_put(w, (g_vc1_flags & VC1_BE_PULLBACK_MISMATCH) ? pull_x + 64u : pull_x));
    CHECK(msvdx_cmd_rendec_put(w, pull_y));
    CHECK(msvdx_cmd_rendec_put(w, (g_vc1_flags & VC1_BE_ROW_MISMATCH) ? 1u : g_vc1_slice_row));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0cecu));
    CHECK(msvdx_cmd_rendec_put(w, COL_CUR_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x0cf8u));
    CHECK(msvdx_cmd_rendec_put(w, COL_REF_VA));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_chunk_begin(w, 0x1000u));
    CHECK(msvdx_cmd_rendec_put(w, ((display_h - 1u) << 12) | 63u));
    CHECK(msvdx_cmd_rendec_put(w, sz));
    CHECK(msvdx_cmd_rendec_put(w, op));
    CHECK(msvdx_cmd_rendec_put(w, SURF_VA));
    CHECK(msvdx_cmd_rendec_put(w, SURF_VA + 512u * 64u));
    CHECK(msvdx_cmd_rendec_chunk_end(w));
    CHECK(msvdx_cmd_rendec_end(w));
    CHECK(msvdx_cmd_end_slice(w, 1u, op, 0u, last_mb, MSVDX_RENDER_FLAG_VC1_BITPLANE));
    return msvdx_cmd_finalize_picture(w, true);
}

static enum msvdx_status run_vc1(struct fixture *f)
{
    fixture_init(f);
    CHECK(build_vc1_valid(f) == 1u);
    return run_val(f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL);
}

static void test_vc1(void)
{
    static struct fixture f;
    static const unsigned refused[] = {
        VC1_PLAIN_HEADER,
        VC1_NO_HEADER,
        VC1_NO_PPS1,
        VC1_NO_BITPLANE,
        VC1_BITPLANE_IN_SKIP,
        VC1_BITPLANE_BAD_FIRST,
        VC1_BITPLANE_BASE1,
        VC1_AUX_ON_SURFACE,
        VC1_WRITE_INTRA,
        VC1_HEADER_IN_SKIP,
        VC1_NO_FE_GEOMETRY,
        VC1_NO_BE_GEOMETRY,
        VC1_FE_WIDTH_MISMATCH,
        VC1_BE_HEIGHT_MISMATCH,
        VC1_BE_FCM_MISMATCH,
        VC1_BE_ROW_MISMATCH,
        VC1_FE_PULLBACK_MISMATCH,
        VC1_BE_PULLBACK_MISMATCH,
    };
    /* Range-map header words: 0, below one granule, flag bits 11:8, an
     * unaligned chroma base, outside every BO, a read-only BO. */
    static const uint32_t bad_rmap[][2] = {
        {0u, SURF_VA + 512u * 64u},
        {0x88u, SURF_VA + 512u * 64u},
        {SURF_VA | 0x100u, SURF_VA + 512u * 64u},
        {SURF_VA, 0u},
        {SURF_VA, SURF_VA + 512u * 64u + 16u},
        {0x7ff00000u, SURF_VA + 512u * 64u},
        {SURF_VA, 0x7ff00000u},
        {REF_VA, REF_VA + 512u * 64u},
        {SURF_VA, SURF_VA + 512u * 80u}, /* 8 KiB left where the chroma needs 16 */
    };
    uint32_t i;

    CHECK(run_vc1(&f) == MSVDX_OK);
    CHECK(g_out.codec == 2u && !g_out.mbaff);
    fixture_init(&f);
    CHECK(build_vc1_valid(&f) == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, 1u, NULL) == MSVDX_OK);

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        g_vc1_flags = refused[i];
        CHECK(run_vc1(&f) != MSVDX_OK);
    }
    g_vc1_flags = 0u;

    g_vc1_fcm = 2u;
    CHECK(run_vc1(&f) == MSVDX_OK); /* interlaced frame */
    g_vc1_fcm = 3u;
    g_vc1_slice_row = 1u;
    CHECK(run_vc1(&f) == MSVDX_OK); /* second effective row in an interlaced field */
    g_vc1_slice_row = 2u;
    CHECK(run_vc1(&f) != MSVDX_OK); /* row outside the field, still inside the full frame */
    g_vc1_slice_row = 0u;
    g_vc1_flags = VC1_BAD_LAST_MB;
    CHECK(run_vc1(&f) != MSVDX_OK);
    g_vc1_flags = 0u;
    g_vc1_fcm = 0u;

    for (i = 0; i < sizeof(bad_rmap) / sizeof(bad_rmap[0]); ++i) {
        g_vc1_rmap_y = bad_rmap[i][0];
        g_vc1_rmap_uv = bad_rmap[i][1];
        CHECK(run_vc1(&f) != MSVDX_OK);
    }
    g_vc1_rmap_y = SURF_VA; /* no range-map flag is as good as both */
    g_vc1_rmap_uv = SURF_VA + 512u * 64u;
    CHECK(run_vc1(&f) == MSVDX_OK);
    g_vc1_rmap_y = SURF_VA | 0x88u;

    /* PPS1 bit 29 would select the three-plane layout (bases 1 and 2). */
    g_vc1_pps1 = 0x24000000u;
    CHECK(run_vc1(&f) != MSVDX_OK);
    g_vc1_pps1 = 0u; /* no plane present: the base is still required and bounded */
    CHECK(run_vc1(&f) == MSVDX_OK);
    g_vc1_pps1 = 0x04000000u;

    /* The bitplane base: 4 KiB aligned, inside a listed BO, a granule readable. */
    g_vc1_bitplane = BP_VA + 16u;
    CHECK(run_vc1(&f) != MSVDX_OK);
    g_vc1_bitplane = 0u;
    CHECK(run_vc1(&f) != MSVDX_OK);
    g_vc1_bitplane = 0x7ff00000u;
    CHECK(run_vc1(&f) != MSVDX_OK);
    g_vc1_bitplane = SURF_VA; /* a default on the target surface passes */
    CHECK(run_vc1(&f) == MSVDX_OK);
    g_vc1_bitplane = BP_VA;
    fixture_init(&f);
    CHECK(build_vc1_valid(&f) == 1u);
    f.bos[10].size = 2048u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) != MSVDX_OK);

    /* Parameter buffers hold 128 bytes per macroblock and one spare: 2176. */
    fixture_init(&f);
    CHECK(build_vc1_valid(&f) == 1u);
    f.bos[7].size = 2176u;
    f.bos[8].size = 2176u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    f.bos[7].size = 2175u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) != MSVDX_OK);
    f.bos[7].size = 2176u;
    f.bos[8].size = 2175u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) != MSVDX_OK);
    /* The AUX/MSB buffer one byte short of 1 MiB. */
    f.bos[8].size = 2176u;
    f.bos[9].size = 1024u * 1024u - 1u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) != MSVDX_OK);

    /* The bitplane render flag and the VC-1 header belong to VC-1 alone. */
    fixture_init(&f);
    CHECK(build_mpeg2_valid(&f, 1u) == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    store32(f.cmd + MSG_OFF + 28u, load32(f.cmd + MSG_OFF + 28u) | MSVDX_RENDER_FLAG_VC1_BITPLANE);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) != MSVDX_OK);
}

static void test_valid_and_rebasing(void)
{
    static struct fixture f;
    uint32_t cnt, used = 0u, i;

    /* Valid 3-slice MPEG-2 with chained bitstream LLDMA. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 3u);
    CHECK(cnt == 3u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) == MSVDX_OK);
    CHECK(used > 0u && used < CMD_SIZE);
    for (i = 0; i < cnt; ++i) {
        struct msvdx_message m;
        CHECK(msvdx_message_decode(f.msgs_out + i * MSVDX_RENDER_BYTES, MSVDX_RENDER_BYTES,
                                   MSVDX_HOST_TO_MTX, &m) == MSVDX_OK);
        CHECK(m.payload.render.lldma_address >= SHADOW_VA &&
              m.payload.render.lldma_address + 32u <= SHADOW_VA + used);
    }

    /* Valid H.264 with CMD_HEADER save/restore + CONDITIONAL_SKIP + MC cache. */
    fixture_init(&f);
    cnt = build_h264_valid(&f);
    CHECK(cnt == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) == MSVDX_OK);
    CHECK(used > 0u && used < 4096u);
    /* Co-located buffers hold (macroblocks + 100) x 128 bytes, as the producer allocates:
     * 16 macroblocks need 14848, a byte less is refused on either side. */
    f.bos[7].size = 14848u;
    f.bos[8].size = 14848u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) == MSVDX_OK);
    f.bos[7].size = 14847u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) != MSVDX_OK);
    f.bos[7].size = 14848u;
    f.bos[8].size = 14847u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) != MSVDX_OK);
    f.bos[8].size = 65536u;

    /* Valid MPEG-4 uses VEC RAM [0x2000, 0x2440) on every chip;
     * legacy 0x2700 / 0x2B90 offsets, boundary violations and invalid chips are rejected. */
    fixture_init(&f);
    cnt = build_mpeg4_valid(&f);
    CHECK(cnt == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) == MSVDX_OK);
    CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, &used) == MSVDX_OK);
    CHECK(run_val(&f, MSVDX_FW_CHIP_TUNNEL_CREEK, 0x0fu, cnt, &used) == MSVDX_OK);
    CHECK(run_val(&f, (enum msvdx_fw_chip)3, 0x0fu, cnt, &used) == MSVDX_ARGUMENT);
    /* Corrupt save descriptor destination from 0x2000 to legacy 0x2700 and 0x2B90. */
    store32(f.cmd + LLDMA_OFF + 8u, 0x2700u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) != MSVDX_OK);
    CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, &used) != MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 8u, 0x2b90u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) != MSVDX_OK);
    CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, &used) != MSVDX_OK);
}

/* SAVE and RESTORE: both descriptor addresses, each of the codec's exact size, rebased to the
 * kernel's state page. */
static void test_state_transfers(void)
{
    static struct fixture f;
    static const enum msvdx_fw_chip chips[2] = {MSVDX_FW_CHIP_POULSBO, MSVDX_FW_CHIP_LINCROFT};
    uint32_t (*const build[])(struct fixture *) = {build_h264_valid, build_mpeg4_valid,
                                                   build_vc1_valid};
    uint32_t k, i, d;

    for (k = 0; k < 6u; ++k) {
        const enum msvdx_fw_chip chip = chips[k & 1u];
        uint32_t cnt, used = 0u, found = 0u, hdr, units;

        fixture_init(&f);
        cnt = build[k / 2u](&f);
        CHECK(run_val(&f, chip, 0x0fu, cnt, &used) == MSVDX_OK);
        for (i = 0; i + 32u <= used; i += 16u)
            found += load32(f.shadow + i + 24u) == KSTATE_VA;
        CHECK(found == 2u);

        /* The header is the stream's first command; its last two words are the addresses. */
        hdr = (load32(f.cmd) & MSVDX_CMD_OP_MASK) == MSVDX_CMD_HEADER_VC1 ? 4u : 2u;
        for (i = 0; i < 2u; ++i) {
            uint32_t va = load32(f.cmd + (hdr + i) * 4u);
            store32(f.cmd + (hdr + i) * 4u, 0u);
            CHECK(run_val(&f, chip, 0x0fu, cnt, NULL) == MSVDX_RANGE);
            store32(f.cmd + (hdr + i) * 4u, va);
            /* One 4-byte unit less, one more, one alone. */
            units = load32(f.cmd + (va - CMD_VA) + 4u);
            for (d = 0; d < 3u; ++d) {
                static const uint32_t delta[3] = {0xffffffffu, 1u, 0u};
                store32(f.cmd + (va - CMD_VA) + 4u,
                        d == 2u ? (units & 0xffff0000u) | 1u : units + delta[d]);
                CHECK(run_val(&f, chip, 0x0fu, cnt, NULL) == MSVDX_RANGE);
            }
            store32(f.cmd + (va - CMD_VA) + 4u, units);
        }
        CHECK(run_val(&f, chip, 0x0fu, cnt, NULL) == MSVDX_OK);
    }

    /* The header only: without one an H.264 slice has no state to save. */
    fixture_init(&f);
    CHECK(build_h264_valid(&f) == 1u);
    for (i = 0; i < 4u; ++i)
        store32(f.cmd + i * 4u, MSVDX_CMD_NOP);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_RANGE);
}

static void test_register_and_opcode_attacks(void)
{
    static struct fixture f;
    static const uint32_t bad_fe_regs[] = {
        0x04800600u, /* MSVDX_CONTROL */
        0x04800610u, /* HOST_INTERRUPT_ENABLE */
        0x04800620u, /* MAN_CLK_ENABLE */
        0x04800680u, /* MMU_CONTROL0 */
        0x04800694u, /* MMU_DIR_LIST_BASE0 */
        0x04800868u, /* RENDEC_CONTROL0 */
        0x04800874u, /* RENDEC_BASE_ADDR0 */
        0x04800950u, /* RENDEC_CONTEXT0 */
        0x04800a14u, /* H264_FE_BASE_ADDR_SGM */
        0x04800e18u, /* MPEG4_FE_DATAPARTITION0 */
        0x04800a00u, /* H264 FE reg inside MPEG-2 slice */
        0x04800944u, /* past VLC INITIAL_OPCODE1 (0x940): no VEC register named there */
        0x04800948u,
    };
    size_t k;

    /* Every disallowed FE register write via CMD_REGVALPAIR_WRITE is rejected. */
    for (k = 0; k < sizeof(bad_fe_regs) / sizeof(bad_fe_regs[0]); ++k) {
        uint32_t cnt, off;
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        /* Overwrite the first reg offset inside the first REGVALPAIR (word 1). */
        off = 0u;
        while (off < f.w.cmd_pos * 4u && (load32(f.cmd + off) & 0xf0000000u) != 0x10000000u)
            off += 4u;
        CHECK(off + 8u < f.w.cmd_pos * 4u);
        store32(f.cmd + off + 4u, bad_fe_regs[k]);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }

    /* The last named VLC register, INITIAL_OPCODE1 (VEC 0x140), is admitted. */
    {
        uint32_t cnt, off = 0u;
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        while (off < f.w.cmd_pos * 4u && (load32(f.cmd + off) & 0xf0000000u) != 0x10000000u)
            off += 4u;
        store32(f.cmd + off + 4u, 0x04800940u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    }

    /* Every job is VLD: a slice that runs no SR_SETUP, or one only inside a skip body, is
     * refused (the firmware would fail it with CTRL_E_NO_SR, at a unit reset); so is a second. */
    for (g_mpeg2_sr = 1u; g_mpeg2_sr <= 3u; ++g_mpeg2_sr) {
        uint32_t cnt;
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }
    g_mpeg2_sr = 0u;

    /* SR_SETUP takes three operands, the third the bitstream list in LLDMA form (the
     * firmware's grammar, kernel/video/fw/ctrl.s): any other command there is refused. */
    {
        static const uint32_t not_a_list[] = {MSVDX_CMD_NOP, MSVDX_CMD_REGVALPAIR_WRITE,
                                              MSVDX_CMD_SLLDMA | (VLC_VA >> 4),
                                              MSVDX_CMD_COMPLETION};
        for (k = 0; k < sizeof(not_a_list) / sizeof(not_a_list[0]); ++k) {
            uint32_t cnt, list;
            fixture_init(&f);
            cnt = build_mpeg2_valid(&f, 1u);
            list = (f.w.sr_size_word + 1u) * 4u;
            CHECK((load32(f.cmd + list) & 0xf0000000u) == MSVDX_CMD_LLDMA);
            store32(f.cmd + list, not_a_list[k]);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_RANGE);
        }
    }

    /* RENDEC chunk targeting MMU register 0x0680 is rejected. */
    fixture_init(&f);
    {
        uint32_t cnt = build_mpeg2_valid(&f, 1u), off = 0u;
        while (off < f.w.cmd_pos * 4u && (load32(f.cmd + off) & 0xf0000000u) != 0x20000000u)
            off += 4u;
        /* Word +3 is first chunk header: replace dest_reg with 0x0680 (>>2 <<4). */
        store32(f.cmd + off + 12u,
                (load32(f.cmd + off + 12u) & 0xffff000fu) | ((0x0680u >> 2) << 4));
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }

    /* Parser-desync attack: CONDITIONAL_SKIP landing mid-REGVALPAIR is rejected. */
    fixture_init(&f);
    {
        uint32_t cnt = build_h264_valid(&f), off = 0u;
        while (off < f.w.cmd_pos * 4u && (load32(f.cmd + off) & 0xf0000000u) != 0x80000000u)
            off += 4u;
        /* Shrink skip body by 2 words so it lands mid-REGVALPAIR (not an instruction boundary). */
        store32(f.cmd + off, load32(f.cmd + off) - 2u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }

    /* CMD_NEXT_SEG (0xD0000000) and missing CMD_COMPLETION are rejected. */
    fixture_init(&f);
    {
        uint32_t cnt = build_mpeg2_valid(&f, 1u);
        store32(f.cmd + (f.w.cmd_pos - 1u) * 4u, 0xd0000000u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }
}

static void test_bo_host_int_and_lldma_attacks(void)
{
    static struct fixture f;
    uint32_t cnt;

    /* Intermediate HOST_INT / missing NO_RESPONSE on msg 0 of 2 is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 2u);
    store32(f.cmd + MSG_OFF + 28u,
            (load32(f.cmd + MSG_OFF + 28u) & ~MSVDX_RENDER_FLAG_NO_RESPONSE) |
                MSVDX_RENDER_FLAG_HOST_INT);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* A render flag outside the known set is rejected; without it the job passes. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    store32(f.cmd + MSG_OFF + 28u, load32(f.cmd + MSG_OFF + 28u) | 0x00000004u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Read-only surface BO used as recon target is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    f.bos[3].write = false;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Undersized recon surface BO is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    f.bos[3].size = 512u * 64u; /* missing UV plane */
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Omitted reference BO is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    f.bos[4].size = 0u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* SAVE/RESTORE never use the listed state BO: without a kernel state page
     * the job is refused, whatever BO the descriptors name. */
    fixture_init(&f);
    cnt = build_h264_valid(&f);
    f.bos[5].write = false;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    g_state_va = 0u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    g_state_va = KSTATE_VA;

    /* Read-only H.264 ref cache BO or undersized cache is rejected. */
    fixture_init(&f);
    cnt = build_h264_valid(&f);
    f.bos[6].size = 256u * 1024u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* LLDMA self-cycle on bitstream descriptor is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    /* Descriptor 1 is first bitstream desc: clear fin bit and point next to itself. */
    store32(f.cmd + LLDMA_OFF + 32u + 4u, load32(f.cmd + LLDMA_OFF + 32u + 4u) & ~0x80000000u);
    store32(f.cmd + LLDMA_OFF + 32u + 28u, (CMD_VA + LLDMA_OFF + 32u) >> 4);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* LLDMA pointing into RENDEC VA (0x4A000000) is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    store32(f.cmd + LLDMA_OFF + 32u + 24u, 0x4a000000u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* LLDMA writing arbitrary peripheral 0x0600 is rejected. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    store32(f.cmd + LLDMA_OFF + 8u, 0x0600u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Disallowed stride mode (1280 on Poulsbo, 1920 on both) or USE_EXT_ROW_STRIDE is rejected,
     * while ROW_STRIDE mode 2 (1280) is accepted when bit 4 is set and the surface holds 1280 B/row. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    store32(f.cmd + MSG_OFF + 20u, load32(f.cmd + MSG_OFF + 20u) | 0x10000000u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    {
        uint32_t op_base, op_1280, op_1920, off;
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        op_base = load32(f.cmd + MSG_OFF + 20u);
        op_1280 = (op_base & ~(7u << 24)) | (2u << 24);
        op_1920 = (op_base & ~(7u << 24)) | (3u << 24);
        /* Patch both the render message and RENDEC OPERATING_MODE word (0x1008). */
        for (off = 0u; off < f.w.cmd_pos * 4u; off += 4u)
            if (load32(f.cmd + off) == op_base)
                store32(f.cmd + off, op_1280);
        store32(f.cmd + MSG_OFF + 20u, op_1280);
        /* 64 rows * 1280 B = 81920 B Y + 40960 B UV: bump surface BOs to fit 1280 stride. */
        f.bos[3].size = 256u * 1024u;
        f.bos[4].size = 256u * 1024u;
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
        CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, NULL) == MSVDX_OK);
        for (off = 0u; off < f.w.cmd_pos * 4u; off += 4u)
            if (load32(f.cmd + off) == op_1280)
                store32(f.cmd + off, op_1920);
        store32(f.cmd + MSG_OFF + 20u, op_1920);
        CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, NULL) != MSVDX_OK);
    }

    /* Multi-slice batch: slice 1 inherits picture-level RENDEC state from slice 0. */
    fixture_init(&f);
    {
        const uint32_t op = (4u << 24) | (1u << 20) | (3u << 16) | (1u << 13) | (1u << 12);
        const uint32_t sz = (63u << 12) | 63u;
        CHECK(msvdx_cmd_begin_slice_raw(&f.w));
        emit_addr_defaults(&f.w);
        CHECK(msvdx_cmd_lldma_build(&f.w, MSVDX_LLDMA_VLC_TABLE, VLC_VA, 746u, 0u, true, NULL));
        CHECK(msvdx_cmd_bitstream_begin(&f.w, BS_VA, 128u, 0u, 0u));
        CHECK(msvdx_cmd_reg_begin(&f.w, 0u));
        CHECK(msvdx_cmd_reg_put(&f.w, 0x0480080cu, 0x0bu));
        CHECK(msvdx_cmd_reg_end(&f.w));
        CHECK(msvdx_cmd_rendec_begin(&f.w));
        CHECK(msvdx_cmd_rendec_chunk_begin(&f.w, 0x0810u));
        CHECK(msvdx_cmd_rendec_put(&f.w, 0x0bu));
        CHECK(msvdx_cmd_rendec_chunk_end(&f.w));
        CHECK(msvdx_cmd_rendec_chunk_begin(&f.w, 0x1000u));
        CHECK(msvdx_cmd_rendec_put(&f.w, sz));
        CHECK(msvdx_cmd_rendec_put(&f.w, sz));
        CHECK(msvdx_cmd_rendec_put(&f.w, op));
        CHECK(msvdx_cmd_rendec_put(&f.w, SURF_VA));
        CHECK(msvdx_cmd_rendec_put(&f.w, SURF_VA + 512u * 64u));
        CHECK(msvdx_cmd_rendec_chunk_end(&f.w));
        CHECK(msvdx_cmd_rendec_end(&f.w));
        emit_mpeg2_geometry(&f.w, 0u);
        CHECK(msvdx_cmd_end_slice(&f.w, 1u, op, 0u, 0x0303u, 0u));
        /* Slice 1 omits display/recon RENDEC prefix and only writes its geometry. */
        CHECK(msvdx_cmd_begin_slice_raw(&f.w));
        CHECK(msvdx_cmd_bitstream_begin(&f.w, BS_VA + 256u, 128u, 0u, 0u));
        emit_mpeg2_geometry(&f.w, 1u);
        CHECK(msvdx_cmd_end_slice(&f.w, 1u, op, 0u, 0x0303u, 0u));
        cnt = msvdx_cmd_finalize_picture(&f.w, true);
        CHECK(cnt == 2u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
        /* Switching codec mid-picture (MPEG-2 -> MPEG-4 on slice 1) is rejected. */
        store32(f.cmd + MSG_OFF + MSVDX_RENDER_BYTES + 20u, (op & ~(7u << 16)) | (4u << 16));
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    }

    /* VEC VLC RAM bounds: the producer's 1024 16-bit entries across 0x3000..0x3ffc (4-byte
     * stride); nothing past it, where no source names a VLC entry. */
    fixture_init(&f);
    f.bos[2].size = 8192u;
    cnt = build_mpeg2_valid(&f, 1u);
    /* Descriptor 0 is VLC_TABLE: 1024 units at 0x3000 fits exactly; 1025 overflows. */
    store32(f.cmd + LLDMA_OFF + 4u, (load32(f.cmd + LLDMA_OFF + 4u) & 0xffff0000u) | 1024u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 4u, (load32(f.cmd + LLDMA_OFF + 4u) & 0xffff0000u) | 1025u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    /* Unaligned dest 0x3002 is rejected; last slot 0x3ffc with 1 unit fits, 2 overflow, and
     * 0x4000 or 0x4ffc is refused. */
    store32(f.cmd + LLDMA_OFF + 4u, (load32(f.cmd + LLDMA_OFF + 4u) & 0xffff0000u) | 1u);
    store32(f.cmd + LLDMA_OFF + 8u, 0x3002u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 8u, 0x3ffcu);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 4u, (load32(f.cmd + LLDMA_OFF + 4u) & 0xffff0000u) | 2u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 4u, (load32(f.cmd + LLDMA_OFF + 4u) & 0xffff0000u) | 1u);
    store32(f.cmd + LLDMA_OFF + 8u, 0x4000u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 8u, 0x4ffcu);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
}

/* A slice's VLC tables: one link each, together no more than the VLC RAM's 1024 entries. */
static void test_vlc_totals(void)
{
    static struct fixture f;
    static const struct {
        uint32_t tables, entries;
        bool ok;
    } cases[] = {
        {1u, 1024u, true}, {2u, 512u, true}, {2u, 513u, false}, {9u, 113u, true}, {9u, 114u, false},
    };
    const uint32_t op = (4u << 24) | (1u << 20) | (3u << 16) | (1u << 13) | (1u << 12);
    uint32_t k, i, off;

    for (k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        fixture_init(&f);
        f.bos[2].size = 8192u;
        g_mpeg2_vlc_tables = cases[k].tables;
        CHECK(build_mpeg2_valid(&f, 1u) == 1u);
        for (i = 0; i < cases[k].tables; ++i) {
            off = LLDMA_OFF + i * MSVDX_LLDMA_DESC_BYTES + 4u;
            store32(f.cmd + off, (load32(f.cmd + off) & 0xffff0000u) | cases[k].entries);
        }
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK) == cases[k].ok);
    }

    /* Two short links: the first loses its end bit and points at the second. */
    fixture_init(&f);
    g_mpeg2_vlc_tables = 2u;
    CHECK(build_mpeg2_valid(&f, 1u) == 1u);
    g_mpeg2_vlc_tables = 1u;
    for (i = 0; i < 2u; ++i) {
        off = LLDMA_OFF + i * MSVDX_LLDMA_DESC_BYTES + 4u;
        store32(f.cmd + off, (load32(f.cmd + off) & 0xffff0000u) | 64u);
    }
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    store32(f.cmd + LLDMA_OFF + 4u, load32(f.cmd + LLDMA_OFF + 4u) & ~0x80000000u);
    store32(f.cmd + LLDMA_OFF + 28u, (CMD_VA + LLDMA_OFF + MSVDX_LLDMA_DESC_BYTES) >> 4);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_RANGE);

    /* ASYNC_MODE is the codec's own: 1 for MPEG-2. */
    for (k = 0; k < 4u; ++k) {
        const uint32_t with = (op & ~(3u << 13)) | (k << 13);
        fixture_init(&f);
        CHECK(build_mpeg2_valid(&f, 1u) == 1u);
        for (off = 0u; off < f.w.cmd_pos * 4u; off += 4u)
            if (load32(f.cmd + off) == op)
                store32(f.cmd + off, with);
        store32(f.cmd + MSG_OFF + 20u, with);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK) == (k == 1u));
    }
}

/* The SR_SETUP word of slice N: its index in the command stream (offset, count and LLDMA follow). */
static uint32_t sr_setup_word(const struct fixture *f, unsigned n)
{
    uint32_t i;
    for (i = 0; i + 3u < CMD_STREAM_BYTES / 4u; ++i) {
        uint32_t w = load32(f->cmd + i * 4u);
        if ((w & MSVDX_CMD_OP_MASK) == MSVDX_CMD_SR_SETUP &&
            (load32(f->cmd + (i + 3u) * 4u) & MSVDX_CMD_OP_MASK) == MSVDX_CMD_LLDMA && !n--)
            return i;
    }
    CHECK(!"SR_SETUP not found");
    return 0u;
}

/* SR_SETUP's byte count is the bitstream chain's exact total (below 2^24, above
 * the bit offset's byte), and no standalone bitstream LLDMA feeds the shift register. Each slice's
 * chain is 128 + 64 bytes in two links, so its count is 192. */
static void test_sr_setup_counts(void)
{
    struct fixture f;
    uint32_t cnt, sr;
    static const struct {
        uint32_t offset, count;
        bool ok;
    } cases[] = {
        {0u, 192u, true},                  /* two links, the builder's count */
        {0xffffffffu, 0x00100000u, false}, /* a count that is not the chain's */
        {8u * 192u - 1u, 192u, true},      /* the last bit of the last byte */
        {8u * 192u, 192u, false},          /* one bit past it (the firmware's CTRL_E_FIELD) */
        {0u, 191u, false},                 /* short of the chain (overrun: a HOLD candidate) */
        {0u, 193u, false},                 /* past the chain (underrun) */
        {0u, 0x01000000u + 192u, false},   /* the firmware reads 24 bits (192) */
    };
    uint32_t units, d;
    unsigned k;

    for (k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        sr = sr_setup_word(&f, 0u);
        CHECK(load32(f.cmd + (sr + 2u) * 4u) == 192u);
        store32(f.cmd + (sr + 1u) * 4u, cases[k].offset);
        store32(f.cmd + (sr + 2u) * 4u, cases[k].count);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == cases[k].ok);
    }

    /* The bits skipped before the slice data are bounded: 2^17, in a chain that holds more. */
    for (k = 0; k < 2u; ++k) {
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        sr = sr_setup_word(&f, 0u);
        /* The chain's first link grows to 128 KiB (the two links are 128 + 64 bytes). */
        d = (load32(f.cmd + (sr + 3u) * 4u) & 0x0fffffffu) << 4;
        units = load32(f.cmd + (d - CMD_VA) + 4u);
        store32(f.cmd + (d - CMD_VA) + 4u, (units & 0xffff0000u) | 0x8000u);
        store32(f.cmd + (sr + 2u) * 4u, 0x8000u + 64u);
        store32(f.cmd + (sr + 1u) * 4u, (1u << 17) - 1u + k);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == (k == 0u));
    }

    /* A standalone bitstream LLDMA after SR_SETUP. */
    fixture_init(&f);
    g_mpeg2_standalone_bs = true;
    cnt = build_mpeg2_valid(&f, 1u);
    g_mpeg2_standalone_bs = false;
    CHECK(cnt == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* The repack cache keeps the chain's bytes: slice 1 points at slice 0's chain (192 bytes)
     * with a count of 191; the cached repack must still be held to 192. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 2u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 2u);
    sr = sr_setup_word(&f, 1u);
    store32(f.cmd + (sr + 3u) * 4u, load32(f.cmd + (sr_setup_word(&f, 0u) + 3u) * 4u));
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    store32(f.cmd + (sr + 2u) * 4u, 191u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
}

/* Stale address registers, macroblock bounds, VC-1
 * refusal and the kernel-owned SAVE/RESTORE state page. */
static void test_stale_state_and_bounds(void)
{
    static struct fixture f;
    static const unsigned omit[] = {OMIT_AUX_INTRA, OMIT_RMAP, OMIT_REF_LAST, ZERO_REF3};
    uint32_t cnt, used = 0u, off, k, found = 0u;

    for (k = 0; k < sizeof(omit) / sizeof(omit[0]); ++k) {
        g_defaults_flags = omit[k];
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
        /* The H.264 job writes AUX and intra itself in its 0x1000 chunk. */
        fixture_init(&f);
        cnt = build_h264_valid(&f);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) ==
              (omit[k] == OMIT_AUX_INTRA));
    }
    g_defaults_flags = 0u;

    /* An H.264 job that leaves the co-located base (0x0af8) unwritten is refused. */
    fixture_init(&f);
    cnt = build_h264_valid(&f);
    for (off = 0u; off < f.w.cmd_pos * 4u; off += 4u) {
        uint32_t wd = load32(f.cmd + off);
        if ((wd & 0x0fu) == 3u && (((wd >> 4) & 0x0fffu) << 2) == 0x0af4u) {
            /* Retarget the COL_PIC0 chunk to the FOC registers (data only). */
            store32(f.cmd + off, (wd & ~0xfff0u) | ((0x0a50u >> 2) << 4));
            break;
        }
    }
    CHECK(off < f.w.cmd_pos * 4u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Macroblock numbers beyond the 4x4-MB coded picture are refused. */
    {
        static const uint16_t bad_mb[] = {0x0304u, 0x0403u, 0x00ffu, 0xff00u};
        for (k = 0; k < sizeof(bad_mb) / sizeof(bad_mb[0]); ++k) {
            struct msvdx_message m;
            fixture_init(&f);
            cnt = build_mpeg2_valid(&f, 1u);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
            CHECK(msvdx_message_decode(f.cmd + MSG_OFF, MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX,
                                       &m) == MSVDX_OK);
            if (k & 1u)
                m.payload.render.last_mb = bad_mb[k];
            else
                m.payload.render.first_mb = bad_mb[k];
            CHECK(msvdx_message_encode(&m, MSVDX_HOST_TO_MTX, f.cmd + MSG_OFF,
                                       MSVDX_RENDER_BYTES) == MSVDX_OK);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
        }
    }

    /* Codec 2 (VC-1) is refused until its producer lands, on both chips. */
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    store32(f.cmd + MSG_OFF + 20u, (load32(f.cmd + MSG_OFF + 20u) & ~(7u << 16)) | (2u << 16));
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, NULL) != MSVDX_OK);

    /* MPEG-4 FE address registers (parser VLR 0x0e14, data partition bases)
     * are refused; its VOP PPS0 and quantiser matrices are data. */
    {
        static const uint32_t regs[] = {0x04800e08u, 0x04800700u, 0x04800e14u, 0x04800e20u};
        for (k = 0; k < sizeof(regs) / sizeof(regs[0]); ++k) {
            g_mpeg4_fe_reg = regs[k];
            fixture_init(&f);
            cnt = build_mpeg4_valid(&f);
            CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == (k < 2u));
        }
        g_mpeg4_fe_reg = 0u;
    }

    /* SAVE/RESTORE descriptors are rebased to the kernel state page. */
    fixture_init(&f);
    cnt = build_h264_valid(&f);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, &used) == MSVDX_OK);
    for (off = 0u; off + 32u <= used; off += 16u)
        if (load32(f.shadow + off + 8u) == 0x0350u &&
            (load32(f.shadow + off + 12u) & 0x0fu) == 1u) {
            CHECK(load32(f.shadow + off + 24u) == KSTATE_VA);
            ++found;
        }
    CHECK(found == 2u);

    /* Address writes the firmware may skip count as none,
     * and every value a register takes is bounded, not only the last. */
    {
        static const unsigned holes[] = {IN_SKIP, BAD_THEN_GOOD};
        for (k = 0; k < 2u; ++k) {
            g_defaults_flags = holes[k];
            fixture_init(&f);
            cnt = build_mpeg2_valid(&f, 1u);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
            fixture_init(&f);
            cnt = build_h264_valid(&f);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
        }
        g_defaults_flags = 0u;
        fixture_init(&f);
        cnt = build_mpeg2_valid(&f, 1u);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    }

    /* The bound-setting registers keep one value per
     * picture, and no RENDEC write may sit inside a skip body. */
    {
        static const unsigned shapes[] = {CODED_REWRITE, CODED_IN_SKIP};
        for (k = 0; k < 2u; ++k) {
            g_defaults_flags = shapes[k];
            fixture_init(&f);
            cnt = build_mpeg2_valid(&f, 1u);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
            fixture_init(&f);
            cnt = build_h264_valid(&f);
            CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
        }
        g_defaults_flags = 0u;
    }

    /* Features whose FE base registers no job writes stay
     * off: H.264 slice groups (PPS0 6:4), MPEG-4 data partitioning (VOP_SPS0
     * bit 1) and reversible VLC (bit 2). */
    {
        static const uint32_t pps[] = {0x00u, 0x10u, 0x70u, 0x0fu};
        static const uint32_t vop[] = {0x10u, 0x02u, 0x04u, 0x08u};
        for (k = 0; k < 4u; ++k) {
            g_h264_pps0 = pps[k];
            fixture_init(&f);
            cnt = build_h264_valid(&f);
            CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) ==
                  ((pps[k] & 0x70u) == 0u));
            g_bend_reg = 0x0e04u;
            g_bend_bits = vop[k];
            fixture_init(&f);
            cnt = build_mpeg4_valid(&f);
            CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) ==
                  ((vop[k] & 0x06u) == 0u));
        }
        g_h264_pps0 = 0u;
        g_bend_reg = 0u;
    }
}

/* The validator names the picture's codec and whether a slice asked for
 * H.264 MBAFF; the kernel reloads the firmware before a non-H.264 picture
 * that follows an MBAFF one (measured on the Dell). */
static void test_codec_switch_reload(void)
{
    static struct fixture f;
    uint32_t cnt, i;

    fixture_init(&f);
    cnt = build_h264_valid(&f);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    CHECK(g_out.codec == MSVDX_VALIDATE_CODEC_H264 && !g_out.mbaff);

    fixture_init(&f);
    g_h264_mbaff = true;
    cnt = build_h264_valid(&f);
    g_h264_mbaff = false;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    CHECK(g_out.codec == MSVDX_VALIDATE_CODEC_H264 && g_out.mbaff);

    fixture_init(&f);
    cnt = build_mpeg4_valid(&f);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    CHECK(g_out.codec == 4u && !g_out.mbaff);

    /* The MBAFF flag on any other codec is refused. */
    fixture_init(&f);
    cnt = build_mpeg4_valid(&f);
    store32(f.cmd + MSG_OFF + 28u, load32(f.cmd + MSG_OFF + 28u) | MSVDX_RENDER_FLAG_H264_MBAFF);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);
    fixture_init(&f);
    cnt = build_mpeg2_valid(&f, 1u);
    store32(f.cmd + MSG_OFF + 28u, load32(f.cmd + MSG_OFF + 28u) | MSVDX_RENDER_FLAG_H264_MBAFF);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* Reload only for a non-H.264 picture right after an MBAFF picture. */
    for (i = 1u; i <= 4u; ++i) {
        CHECK(!msvdx_validate_switch_needs_reload(false, 0u, i));
        CHECK(msvdx_validate_switch_needs_reload(true, 0u, i) == (i != MSVDX_VALIDATE_CODEC_H264));
        /* and a VC-1 picture right after an MPEG-4 picture */
        CHECK(msvdx_validate_switch_needs_reload(false, MSVDX_VALIDATE_CODEC_MPEG4, i) ==
              (i == MSVDX_VALIDATE_CODEC_VC1));
        CHECK(!msvdx_validate_switch_needs_reload(false, i, MSVDX_VALIDATE_CODEC_H264));
    }
}

/* DISP is required, the entropy decoder controls select the picture's
 * own codec only, and the MPEG-4 BE data partitioning bit stays off like
 * the FE one. */
static void test_disp_entdec_and_be_dp(void)
{
    static struct fixture f;
    uint32_t cnt, i;
    static const struct {
        uint32_t fe, be;
        bool ok;
    } entdec[] = {
        {0x0bu, 0x0bu, true},  /* MPEG-2 FE and BE, profile bit 3 */
        {0x03u, 0x03u, true},  /* mode 3, no profile bits */
        {0x03u, 0u, false},    /* no BE write: the last job's BE mode would apply */
        {0u, 0x0bu, false},    /* no FE write */
        {0x0au, 0x0bu, false}, /* FE mode 2 (VC-1) in an MPEG-2 job */
        {0x0cu, 0x0bu, false}, /* FE mode 4 (MPEG-4) */
        {0x0bu, 0x09u, false}, /* BE mode 1 (H.264) */
        {0x0bu, 0x0cu, false}, /* BE mode 4 (MPEG-4) */
        {0x2bu, 0x0bu, false}, /* FE extended mode (bit 5) */
        {0x0bu, 0x10bu, false} /* BE reserved bit 8 */
    };

    fixture_init(&f);
    g_mpeg2_no_disp = true;
    cnt = build_mpeg2_valid(&f, 1u);
    g_mpeg2_no_disp = false;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    for (i = 0; i < sizeof(entdec) / sizeof(entdec[0]); ++i) {
        fixture_init(&f);
        g_mpeg2_fe_entdec = entdec[i].fe;
        g_mpeg2_be_entdec = entdec[i].be;
        cnt = build_mpeg2_valid(&f, 1u);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == entdec[i].ok);
    }
    g_mpeg2_fe_entdec = 0x0bu;
    g_mpeg2_be_entdec = 0x0bu;

    /* The FE control written only inside a skip body does not count. */
    fixture_init(&f);
    g_mpeg2_fe_entdec_in_skip = true;
    cnt = build_mpeg2_valid(&f, 1u);
    g_mpeg2_fe_entdec_in_skip = false;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    /* An MPEG-4 job writes its VOP SPS1 (0x0e5c) itself, so a data
     * partitioning bit an MPEG-2 job left there never applies. */
    fixture_init(&f);
    g_mpeg4_sps1 = 0u;
    cnt = build_mpeg4_valid(&f);
    g_mpeg4_sps1 = 0x10u;
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) != MSVDX_OK);

    for (i = 0; i < 2u; ++i) {
        fixture_init(&f);
        g_mpeg4_sps1 = i ? 0x12u : 0x10u; /* data partitioned / sprite */
        cnt = build_mpeg4_valid(&f);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == (i == 0u));
    }
    g_mpeg4_sps1 = 0x10u;
}

/* RENDEC words of plain data rows are taken a run at a time: a chunk that fits
 * the row passes, one that runs past its end (into no row, or a row of another
 * codec) is refused. */
static void test_rendec_plain_runs(void)
{
    static struct fixture f;
    static const struct {
        uint32_t dest, words;
        bool ok;
    } cases[] = {
        {0x0700u, 64u, true}, /* IQ RAM, the whole row */
        {0x0700u, 32u, true}, /* the MPEG-2 IQ upload */
        {0x07f8u, 2u, true},  /* the row's last two words */
        {0x07f8u, 3u, false}, /* past 0x07fc: 0x0800 is no RENDEC row */
        {0x0e58u, 2u, true},  /* MPEG-2 PPS0 and PPS1 */
        {0x0e58u, 3u, false}, /* into the geometry row at 0x0e60, another value than the slice's */
        {0x0e68u, 1u, false}, /* an MPEG-4 row, not MPEG-2 */
        {0x0a50u, 1u, false}, /* an H.264 row in an MPEG-2 job */
        {0x1020u, 2u, true},  /* CMDS data words still go one by one */
    };
    size_t k;
    for (k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        uint32_t cnt;
        fixture_init(&f);
        g_mpeg2_extra_dest = cases[k].dest;
        g_mpeg2_extra_words = cases[k].words;
        cnt = build_mpeg2_valid(&f, 3u);
        CHECK((run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK) == cases[k].ok);
    }
    g_mpeg2_extra_words = 0u;
}

/* The largest submit: a command BO of MSVDX_VALIDATE_MAX_CMD_BYTES with 1024
 * one-slice renders (the kernel's POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE) whose
 * repacked shadow fills most of the 512 KiB shadow (36 IQ words per slice); a BO
 * a page larger is refused, and so is a shadow cap below what the picture needs. */
#define BIG_CMD_BYTES MSVDX_VALIDATE_MAX_CMD_BYTES
#define BIG_MSGS 1024u
#define BIG_MSG_OFF (BIG_CMD_BYTES - BIG_MSGS * MSVDX_RENDER_BYTES)
#define BIG_LLDMA_CAP (4u * BIG_MSGS)
#define BIG_LLDMA_OFF (BIG_MSG_OFF - BIG_LLDMA_CAP * MSVDX_LLDMA_DESC_BYTES)
static void test_largest_submit(void)
{
    static struct fixture f;
    static uint8_t cmd[BIG_CMD_BYTES + 4096u], shadow[MSVDX_VALIDATE_MAX_CMD_BYTES];
    static uint8_t msgs_out[BIG_MSGS * MSVDX_RENDER_BYTES];
    const struct msvdx_cmd_layout lay = {cmd,           CMD_VA,      BIG_LLDMA_OFF, BIG_LLDMA_OFF,
                                         BIG_LLDMA_CAP, BIG_MSG_OFF, BIG_MSGS};
    struct msvdx_validate_in in;
    struct msvdx_validate_out out = {shadow, 0u, msgs_out, 0u, false};
    struct msvdx_message m;
    uint32_t cnt, used;

    fixture_init(&f);
    CHECK(msvdx_cmd_init(&f.w, &lay));
    f.bos[0].size = sizeof(cmd);
    g_mpeg2_extra_dest = 0x0700u;
    g_mpeg2_extra_words = 36u;
    cnt = build_mpeg2_valid(&f, BIG_MSGS);
    g_mpeg2_extra_words = 0u;
    CHECK(cnt == BIG_MSGS);
    in = (struct msvdx_validate_in){MSVDX_FW_CHIP_POULSBO,
                                    0x0fu,
                                    cmd,
                                    CMD_VA,
                                    BIG_CMD_BYTES,
                                    BIG_MSG_OFF,
                                    BIG_MSGS * MSVDX_RENDER_BYTES,
                                    BIG_MSGS,
                                    f.bos,
                                    f.bo_count,
                                    SHADOW_VA,
                                    sizeof(shadow),
                                    g_state_va};
    CHECK(msvdx_validate_submit(&in, &out) == MSVDX_OK);
    used = out.shadow_used;
    CHECK(used > 448u * 1024u && used <= sizeof(shadow));
    CHECK(msvdx_message_decode(msgs_out + (BIG_MSGS - 1u) * MSVDX_RENDER_BYTES, MSVDX_RENDER_BYTES,
                               MSVDX_HOST_TO_MTX, &m) == MSVDX_OK);
    CHECK(m.payload.render.lldma_address > SHADOW_VA + 448u * 1024u &&
          m.payload.render.lldma_address + 32u <= SHADOW_VA + used);
    in.shadow_cap = used - 16u;
    out.shadow_used = 0u;
    CHECK(msvdx_validate_submit(&in, &out) != MSVDX_OK);
    in.shadow_cap = sizeof(shadow);
    in.cmd_size = BIG_CMD_BYTES + 4096u;
    out.shadow_used = 0u;
    CHECK(msvdx_validate_submit(&in, &out) == MSVDX_RANGE);
}

/* Rewrite the first render's macroblock range (picture order: row << 8 | column). */
static void set_mb_range(struct fixture *f, uint16_t first, uint16_t last)
{
    struct msvdx_message m;
    CHECK(msvdx_message_decode(f->cmd + MSG_OFF, MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &m) ==
          MSVDX_OK);
    m.payload.render.first_mb = first;
    m.payload.render.last_mb = last;
    CHECK(msvdx_message_encode(&m, MSVDX_HOST_TO_MTX, f->cmd + MSG_OFF, MSVDX_RENDER_BYTES) ==
          MSVDX_OK);
}

/* A VC-1 range whose first macroblock comes after its last in picture order is
 * refused (MSVDX_RANGE, -EINVAL in the kernel); every forward range still passes. */
static void test_mb_order(void)
{
    static struct fixture f;
    static const uint16_t ok[][2] = {
        {0x0000u, 0x0303u}, /* the whole 4x4-MB picture */
        {0x0102u, 0x0102u}, /* a single macroblock */
        {0x0003u, 0x0100u}, /* end of row 0 to the start of row 1 */
        {0x0103u, 0x0300u}, /* across rows, later column first */
    };
    static const uint16_t reversed[][2] = {
        {0x0303u, 0x0000u}, /* last before first */
        {0x0102u, 0x0101u}, /* same row, one column back */
        {0x0100u, 0x0003u}, /* row 1 start before row 0 end */
        {0x0200u, 0x0103u}, /* later column, earlier row */
    };
    uint32_t cnt, k;

    for (k = 0; k < sizeof(ok) / sizeof(ok[0]); ++k) {
        fixture_init(&f);
        cnt = build_vc1_valid(&f);
        set_mb_range(&f, ok[k][0], ok[k][1]);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_OK);
    }
    for (k = 0; k < sizeof(reversed) / sizeof(reversed[0]); ++k) {
        fixture_init(&f);
        cnt = build_vc1_valid(&f);
        set_mb_range(&f, reversed[k][0], reversed[k][1]);
        CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, cnt, NULL) == MSVDX_RANGE);
        CHECK(run_val(&f, MSVDX_FW_CHIP_LINCROFT, 0x1fu, cnt, NULL) == MSVDX_RANGE);
    }

    /* VC-1 field pictures: two field rows of the 4-row frame. */
    g_vc1_fcm = 3u;
    g_vc1_slice_row = 1u;
    fixture_init(&f);
    CHECK(build_vc1_valid(&f) == 1u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    set_mb_range(&f, 0x0100u, 0x0103u); /* the second field row */
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    set_mb_range(&f, 0x0002u, 0x0101u); /* across the two field rows */
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK);
    set_mb_range(&f, 0x0103u, 0x0100u); /* reversed in the field */
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_RANGE);
    g_vc1_slice_row = 0u;
    g_vc1_fcm = 0u;
}

/* Every register that names the picture's size, its structure or the slice's start agrees with the
 * others, the render message and the coded size. Each refusal is one flipped bit, or one register
 * left out, in a job that passes without it. */
static void test_slice_geometry(void)
{
    static struct fixture f;
    enum { H264, MPEG2, MPEG4 };
    static const struct {
        uint32_t codec, reg, bits;
    } bends[] = {
        {H264, 0x0a00u, 1u},        {H264, 0x0ad8u, 1u},       /* width */
        {H264, 0x0a04u, 1u << 2},   {H264, 0x0adcu, 1u << 2},  /* entropy coding mode */
        {H264, 0x0a08u, 1u << 8},   {H264, 0x0ae0u, 1u << 16}, /* rows, macroblocks */
        {H264, 0x0a0cu, 1u},        {H264, 0x0ae4u, 1u},       /* slice word 0 */
        {H264, 0x0a10u, 1u << 16},  {H264, 0x0ae8u, 1u << 24}, /* start column, row */
        {H264, 0x0a18u, 1u << 16},                             /* start macroblock */
        {MPEG2, 0x0e0cu, 1u << 1},  {MPEG2, 0x0e60u, 1u},      /* structure */
        {MPEG2, 0x0e14u, 1u << 21}, {MPEG2, 0x0e64u, 1u << 5}, /* start row */
        {MPEG2, 0x0e50u, 1u},       {MPEG2, 0x0e54u, 1u},      /* width, height */
        {MPEG4, 0x0e00u, 1u},       {MPEG4, 0x0e54u, 1u << 7}, /* width */
        {MPEG4, 0x0e04u, 1u << 9},  {MPEG4, 0x0e54u, 1u},      /* height */
        {MPEG4, 0x0e04u, 1u},       {MPEG4, 0x0e5cu, 1u},      /* interlaced */
        {MPEG4, 0x0e00u, 1u << 10}, {MPEG4, 0x0e50u, 1u << 2}, /* short header */
        {MPEG4, 0x0e10u, 1u},       {MPEG4, 0x0e70u, 1u << 7}, /* start column, row */
    };
    static const struct {
        uint32_t fe, be, bits;
    } both[] = {{0x0a00u, 0x0ad8u, 1u}, {0x0a08u, 0x0ae0u, 1u << 8}, {0x0a08u, 0x0ae0u, 1u << 16}};
    static const struct {
        uint32_t codec, reg;
    } omits[] = {
        {H264, 0x0a00u},  {H264, 0x0a04u},  {H264, 0x0a08u},  {H264, 0x0a0cu},  {H264, 0x0a10u},
        {H264, 0x0a18u},  {MPEG2, 0x0e0cu}, {MPEG2, 0x0e10u}, {MPEG2, 0x0e14u}, {MPEG4, 0x0e00u},
        {MPEG4, 0x0e04u}, {MPEG4, 0x0e08u}, {MPEG4, 0x0e10u}, {H264, 0x0ad8u},  {H264, 0x0ae0u},
        {H264, 0x0ae8u},  {MPEG2, 0x0e50u}, {MPEG2, 0x0e54u}, {MPEG2, 0x0e58u}, {MPEG2, 0x0e5cu},
        {MPEG2, 0x0e60u}, {MPEG2, 0x0e64u}, {MPEG4, 0x0e50u}, {MPEG4, 0x0e54u}, {MPEG4, 0x0e70u},
    };
    static const struct {
        uint32_t codec, rows, x, y;
        bool field, mbaff; /* MPEG-2 field, MPEG-4 interlaced; mbaff: MPEG-4 short header */
        bool ok;
    } shapes[] = {
        {H264, 4u, 0u, 0u, false, false, true},
        {H264, 3u, 3u, 2u, false, false, true},
        {H264, 4u, 4u, 0u, false, false, false}, /* a column too far */
        {H264, 4u, 0u, 4u, false, false, false}, /* a row too far */
        {H264, 4u, 3u, 1u, true, false, true},   /* the last macroblock of a field */
        {H264, 4u, 0u, 2u, true, false, false},  /* past the field, inside the frame */
        {H264, 3u, 0u, 0u, true, false, false},  /* a field of an odd frame */
        {H264, 4u, 2u, 2u, false, true, true},   /* the second row of macroblock pairs */
        {H264, 4u, 2u, 1u, false, true, false},  /* the middle of a pair */
        {H264, 3u, 0u, 0u, false, true, false},
        {H264, 4u, 0u, 0u, true, true, false}, /* a field picture has no MBAFF */
        {MPEG2, 4u, 0u, 3u, false, false, true},
        {MPEG2, 3u, 0u, 2u, false, false, true},
        {MPEG2, 4u, 0u, 1u, true, false, true},
        {MPEG2, 3u, 0u, 0u, true, false, false},
        {MPEG4, 4u, 3u, 3u, false, false, true},
        {MPEG4, 3u, 1u, 1u, true, false, true},
        {MPEG4, 4u, 4u, 0u, false, false, false},
        {MPEG4, 4u, 0u, 4u, false, false, false},
        {MPEG4, 4u, 0u, 0u, false, true, true},
        {MPEG4, 3u, 0u, 0u, false, true, false}, /* its macroblock groups cover four rows */
    };
    static const uint16_t bad_mb[][2] = {
        {0u, 0x0302u}, {0u, 0x0203u}, {0u, 0x0403u}, {1u, 0x0303u}};
    uint32_t k, c;

#define BUILD(c)                                                                                   \
    ((c) == H264    ? build_h264_valid(&f)                                                         \
     : (c) == MPEG2 ? build_mpeg2_valid(&f, 1u)                                                    \
                    : build_mpeg4_valid(&f))
#define PASSES() (run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 1u, NULL) == MSVDX_OK)
    for (k = 0; k < sizeof(bends) / sizeof(bends[0]); ++k) {
        g_bend_reg = bends[k].reg;
        g_bend_bits = bends[k].bits;
        fixture_init(&f);
        CHECK(BUILD(bends[k].codec) == 1u);
        CHECK(!PASSES());
    }
    g_bend_reg = 0u;
    /* H.264's two ends agree here, but not with the coded size: width, rows, macroblocks. */
    for (k = 0; k < sizeof(both) / sizeof(both[0]); ++k) {
        g_bend_reg = both[k].fe;
        g_bend_reg2 = both[k].be;
        g_bend_bits = both[k].bits;
        fixture_init(&f);
        CHECK(BUILD(H264) == 1u);
        CHECK(!PASSES());
    }
    g_bend_reg = g_bend_reg2 = 0u;
    /* A skip body may hold no geometry, not even the value the slice wrote before it. */
    g_mpeg2_row_in_skip = true;
    fixture_init(&f);
    CHECK(BUILD(MPEG2) == 1u);
    CHECK(!PASSES());
    g_mpeg2_row_in_skip = false;
    for (k = 0; k < sizeof(omits) / sizeof(omits[0]); ++k) {
        g_omit_reg = omits[k].reg;
        fixture_init(&f);
        CHECK(BUILD(omits[k].codec) == 1u);
        CHECK(!PASSES());
    }
    /* Every slice writes them, not only the job's first. */
    g_omit_reg = 0x0e0cu;
    g_omit_after = 1u;
    fixture_init(&f);
    CHECK(build_mpeg2_valid(&f, 2u) == 2u);
    CHECK(run_val(&f, MSVDX_FW_CHIP_POULSBO, 0x0fu, 2u, NULL) != MSVDX_OK);
    g_omit_reg = 0u;
    for (k = 0; k < sizeof(shapes) / sizeof(shapes[0]); ++k) {
        g_rows = shapes[k].rows;
        g_first_x = shapes[k].x;
        g_first_y = g_mpeg2_row = shapes[k].y;
        g_h264_field = g_mpeg4_interlaced = shapes[k].field;
        g_h264_mbaff = g_mpeg4_short = shapes[k].mbaff;
        g_mpeg2_structure = shapes[k].field ? 2u : 3u;
        fixture_init(&f);
        CHECK(BUILD(shapes[k].codec) == 1u);
        CHECK(PASSES() == shapes[k].ok);
    }
    /* A short-header slice that leaves its macroblock groups to an earlier job. */
    g_rows = 4u;
    g_omit_reg = 0x0e0cu;
    g_first_x = g_first_y = g_mpeg2_row = 0u;
    fixture_init(&f);
    CHECK(BUILD(MPEG4) == 1u && !PASSES());
    g_omit_reg = 0u;
    g_h264_field = g_mpeg4_interlaced = g_h264_mbaff = g_mpeg4_short = false;
    g_mpeg2_structure = 3u;

    /* The message's macroblocks: the slice's first and the picture's last. */
    for (c = H264; c <= MPEG4; ++c)
        for (k = 0; k < sizeof(bad_mb) / sizeof(bad_mb[0]); ++k) {
            fixture_init(&f);
            CHECK(BUILD(c) == 1u && PASSES());
            set_mb_range(&f, bad_mb[k][0], bad_mb[k][1]);
            CHECK(!PASSES());
        }
    /* An MPEG-2 field's message may name the field's last macroblock, a frame's may not. */
    g_mpeg2_structure = 1u;
    fixture_init(&f);
    CHECK(BUILD(MPEG2) == 1u && PASSES());
    set_mb_range(&f, 0u, 0x0103u);
    CHECK(PASSES());
    set_mb_range(&f, 0u, 0x0203u);
    CHECK(!PASSES());
    g_mpeg2_structure = 3u;
    fixture_init(&f);
    CHECK(BUILD(MPEG2) == 1u);
    set_mb_range(&f, 0u, 0x0103u);
    CHECK(!PASSES());
    /* A start row just past an MPEG-2 frame and field, the same at both ends; no structure. */
    for (k = 0; k < 3u; ++k) {
        static const struct {
            uint32_t structure, row;
        } bad[] = {{3u, 4u}, {1u, 2u}, {0u, 0u}};
        fixture_init(&f);
        g_mpeg2_structure = bad[k].structure;
        g_mpeg2_raw_row = bad[k].row;
        CHECK(BUILD(MPEG2) == 1u);
        CHECK(!PASSES());
    }
    g_mpeg2_raw_row = NO_ROW;
    g_mpeg2_structure = 3u;
    /* The message's MBAFF flag without the register's. */
    fixture_init(&f);
    CHECK(BUILD(H264) == 1u);
    store32(f.cmd + MSG_OFF + 28u, load32(f.cmd + MSG_OFF + 28u) | MSVDX_RENDER_FLAG_H264_MBAFF);
    CHECK(!PASSES());

#undef BUILD
#undef PASSES
}

int main(void)
{
    test_vc1();
    test_mb_order();
    test_slice_geometry();
    test_rendec_plain_runs();
    test_disp_entdec_and_be_dp();
    test_codec_switch_reload();
    test_valid_and_rebasing();
    test_stale_state_and_bounds();
    test_register_and_opcode_attacks();
    test_bo_host_int_and_lldma_attacks();
    test_largest_submit();
    test_sr_setup_counts();
    test_state_transfers();
    test_vlc_totals();
    if (failures) {
        fprintf(stderr, "FAIL: msvdx_validate (%d/%d failed)\n", failures, checks);
        return 1;
    }
    printf("PASS: msvdx_validate (%d checks)\n", checks);
    return 0;
}
