// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_cmd.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        assert(x);                                                                                 \
        ++checks;                                                                                  \
    } while (0)

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_init_validation(void)
{
    uint8_t buf[8192];
    struct msvdx_cmd_writer w;
    struct msvdx_cmd_layout bad, good = {
                                     .base = buf,
                                     .gpu_va = UINT32_C(0x60010000),
                                     .cmd_bytes = 4096u,
                                     .lldma_offset = 4096u,
                                     .lldma_count = 64u,
                                     .msg_offset = 6144u,
                                     .msg_cap = 64u,
                                 };

    CHECK(msvdx_cmd_init(&w, &good));
    CHECK(!msvdx_cmd_init(NULL, &good));
    CHECK(!msvdx_cmd_init(&w, NULL));

    bad = good;
    bad.gpu_va |= 4u; /* must be 16-byte aligned */
    CHECK(!msvdx_cmd_init(&w, &bad));

    bad = good;
    bad.lldma_offset = 4092u; /* overlaps cmd_bytes & unaligned */
    CHECK(!msvdx_cmd_init(&w, &bad));

    bad = good;
    bad.msg_offset = 4096u + 32u; /* overlaps lldma region */
    CHECK(!msvdx_cmd_init(&w, &bad));

    bad = good;
    bad.gpu_va = UINT32_C(0xfffff000); /* overflows 32-bit GPU VA space */
    CHECK(!msvdx_cmd_init(&w, &bad));
}

static void test_de2_opcodes_and_lldma_chaining(void)
{
    uint8_t buf[8192];
    struct msvdx_cmd_writer w;
    struct msvdx_cmd_layout lay = {
        .base = buf,
        .gpu_va = UINT32_C(0x60020000),
        .cmd_bytes = 4096u,
        .lldma_offset = 4096u,
        .lldma_count = 64u,
        .msg_offset = 6144u,
        .msg_cap = 64u,
    };
    uint32_t vlc_desc_va = 0, cmd_word_idx;
    const uint8_t *d0, *d1, *d2;

    memset(buf, 0xcc, sizeof(buf));
    CHECK(msvdx_cmd_init(&w, &lay));
    CHECK(msvdx_cmd_begin_slice(&w, 0x0au, 0x11223344u, 0x60021000u, 0x60021020u));
    CHECK(rd32(buf + 0) == (MSVDX_CMD_HEADER | 0x0au));
    CHECK(rd32(buf + 4) == 0x11223344u);
    CHECK(rd32(buf + 8) == 0x60021000u);
    CHECK(rd32(buf + 12) == 0x60021020u);

    /* Conditional skip wrapping reg pairs + VLC table synchronous LLDMA. */
    cmd_word_idx = w.cmd_pos;
    CHECK(msvdx_cmd_skip_begin(&w, MSVDX_SKIP_SAME_CONTEXT));
    CHECK(msvdx_cmd_reg_begin(&w, 0u));
    CHECK(msvdx_cmd_reg_put(&w, 0x08ecu, 0x00006000u));
    CHECK(msvdx_cmd_reg_put(&w, 0x08f0u, 0x0003f017u));
    CHECK(msvdx_cmd_reg_end(&w));
    /* VLC table uses 16-bit PW: 764 bytes = 382 units, sync CMD_SLLDMA. */
    CHECK(msvdx_cmd_lldma_build(&w, MSVDX_LLDMA_VLC_TABLE, 0x60100000u, 764u, 0u, true,
                                &vlc_desc_va));
    CHECK(msvdx_cmd_skip_end(&w));
    CHECK(vlc_desc_va == 0x60021000u);
    /* Body of skip = 1 reg hdr + 4 pair words + 1 SLLDMA word = 6 words. */
    CHECK(rd32(buf + cmd_word_idx * 4u) == (MSVDX_CMD_CONDITIONAL_SKIP | (1u << 20) | 6u));
    CHECK(rd32(buf + (cmd_word_idx + 1u) * 4u) == (MSVDX_CMD_REGVALPAIR_WRITE | 2u));
    CHECK(rd32(buf + (cmd_word_idx + 2u) * 4u) == 0x08ecu);
    CHECK(rd32(buf + (cmd_word_idx + 3u) * 4u) == 0x00006000u);
    CHECK(rd32(buf + (cmd_word_idx + 6u) * 4u) == (MSVDX_CMD_SLLDMA | (vlc_desc_va >> 4)));

    /* Verify VLC 8-DWORD descriptor fields (PW=1 16-bit, INCR=1, PI=0, BURST=2, FIN=1). */
    d0 = buf + lay.lldma_offset;
    CHECK(rd32(d0 + 0) == (1u << 28));
    CHECK(rd32(d0 + 4) == (UINT32_C(0x80000000) | (1u << 16) | 382u));
    CHECK(rd32(d0 + 8) == 0x00003000u);
    CHECK(rd32(d0 + 12) == (2u << 26));
    CHECK(rd32(d0 + 24) == 0x60100000u);
    CHECK(rd32(d0 + 28) == 0u);

    /* RENDEC block (CMD_RENDEC_WRITE 0x20000000, SL_HDR, SL_NULL, chunk enc=3, sep 0x7). */
    cmd_word_idx = w.cmd_pos;
    CHECK(msvdx_cmd_rendec_begin(&w));
    CHECK(msvdx_cmd_rendec_chunk_begin(&w, 0x0400u));
    CHECK(msvdx_cmd_rendec_put(&w, 0x003f003fu));
    CHECK(msvdx_cmd_rendec_put(&w, 0x00400040u));
    CHECK(msvdx_cmd_rendec_chunk_end(&w));
    CHECK(msvdx_cmd_rendec_end(&w));
    /* Body: SL_HDR + SL_NULL + chunk_hdr + 2 vals + SLICE_SEP = 6 dwords. */
    CHECK(rd32(buf + cmd_word_idx * 4u) == (MSVDX_CMD_RENDEC_WRITE | 6u));
    CHECK(rd32(buf + (cmd_word_idx + 1u) * 4u) == MSVDX_RENDEC_SL_HDR);
    CHECK(rd32(buf + (cmd_word_idx + 2u) * 4u) == MSVDX_RENDEC_SL_NULL);
    CHECK(rd32(buf + (cmd_word_idx + 3u) * 4u) == ((3u << 16) | ((0x400u >> 2) << 4) | 3u));
    CHECK(rd32(buf + (cmd_word_idx + 4u) * 4u) == 0x003f003fu);
    CHECK(rd32(buf + (cmd_word_idx + 5u) * 4u) == 0x00400040u);
    CHECK(rd32(buf + (cmd_word_idx + 6u) * 4u) == MSVDX_RENDEC_SLICE_SEP);

    /* Bitstream > 65535 bytes auto-chains 2 descriptors + extra chained segment = 3 links. */
    cmd_word_idx = w.cmd_pos;
    CHECK(msvdx_cmd_bitstream_begin(&w, 0x60200000u, 70000u, 37u, MSVDX_SR_FLAG_RBDU_EXTRACT));
    CHECK(msvdx_cmd_bitstream_chain(&w, 0x60300000u, 1234u));
    CHECK(rd32(buf + cmd_word_idx * 4u) == (MSVDX_CMD_SR_SETUP | MSVDX_SR_FLAG_RBDU_EXTRACT));
    CHECK(rd32(buf + (cmd_word_idx + 1u) * 4u) == 37u);
    CHECK(rd32(buf + (cmd_word_idx + 2u) * 4u) == 71234u);
    CHECK(rd32(buf + (cmd_word_idx + 3u) * 4u) == (MSVDX_CMD_LLDMA | ((0x60021000u + 32u) >> 4)));
    d0 = buf + lay.lldma_offset + 32u;
    d1 = buf + lay.lldma_offset + 64u;
    d2 = buf + lay.lldma_offset + 96u;
    /* Link 0: 0xFFFF bytes, FIN=0, LISTPTR -> d1 >> 4. */
    CHECK((rd32(d0 + 4) & 0x8000ffffu) == 0x0000ffffu);
    CHECK(rd32(d0 + 24) == 0x60200000u);
    CHECK(rd32(d0 + 28) == ((0x60021000u + 64u) >> 4));
    /* Link 1: 70000 - 65535 = 4465 bytes, FIN cleared by chain, LISTPTR -> d2 >> 4. */
    CHECK((rd32(d1 + 4) & 0x8000ffffu) == 4465u);
    CHECK(rd32(d1 + 24) == 0x60200000u + 65535u);
    CHECK(rd32(d1 + 28) == ((0x60021000u + 96u) >> 4));
    /* Link 2: 1234 bytes, FIN=1, LISTPTR=0. */
    CHECK((rd32(d2 + 4) & 0x8000ffffu) == (UINT32_C(0x80000000) | 1234u));
    CHECK(rd32(d2 + 24) == 0x60300000u);
    CHECK(rd32(d2 + 28) == 0u);

    CHECK(msvdx_cmd_end_slice(&w, 0x0au, 0x00010313u, 0u, 0x0303u, 0u));
    CHECK(msvdx_cmd_begin_slice_vc1(&w, 0x0bu, 0x60400000u, 0x60410000u, 0x00000001u, 0x60021040u,
                                    0x60021060u));
    CHECK(msvdx_cmd_end_slice(&w, 0x0bu, 0x00010312u, 0u, 0x0303u, MSVDX_RENDER_FLAG_VC1_BITPLANE));
    CHECK(msvdx_cmd_finalize_picture(&w, true) == 2u);
}

static void test_four_slice_batch_flags(void)
{
    uint8_t buf[8192];
    struct msvdx_cmd_writer w;
    struct msvdx_cmd_layout lay = {
        .base = buf,
        .gpu_va = UINT32_C(0x60040000),
        .cmd_bytes = 4096u,
        .lldma_offset = 4096u,
        .lldma_count = 64u,
        .msg_offset = 6144u,
        .msg_cap = 16u,
    };
    static const uint32_t expected_flags[4] = {0x2801u, 0x2800u, 0x2800u, 0x4800u};
    uint32_t i, count;

    CHECK(msvdx_cmd_init(&w, &lay));
    for (i = 0; i < 4u; ++i) {
        CHECK(msvdx_cmd_begin_slice(&w, 1u, 0u, 0u, 0u));
        CHECK(msvdx_cmd_bitstream_begin(&w, 0x61000000u + i * 256u, 32u, 0u, 0u));
        CHECK(msvdx_cmd_end_slice(&w, 1u, 0x00401013u, (uint16_t)(i << 8), 0x0303u, 0u));
    }
    count = msvdx_cmd_finalize_picture(&w, true);
    CHECK(count == 4u);
    /* The batch: four whole render envelopes with the exact EMGD flags. */
    for (i = 0; i < 4u; ++i) {
        struct msvdx_message msg;
        CHECK(msvdx_message_decode(buf + lay.msg_offset + i * MSVDX_RENDER_BYTES,
                                   MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
        CHECK(msg.message_id == MSVDX_RENDER_ID);
        CHECK(msg.payload.render.flags == expected_flags[i]);
        CHECK(msg.payload.render.buffer_size == 36u); /* 4 hdr + 4 bs + 1 comp = 9 dwords = 36 B */
    }

    /* Raw slice (Poulsbo MPEG-2 without CMD_HEADER) + rendec_put_bytes. */
    {
        static const uint8_t bytes8[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
        CHECK(msvdx_cmd_init(&w, &lay));
        CHECK(msvdx_cmd_begin_slice_raw(&w));
        CHECK(msvdx_cmd_rendec_begin(&w));
        CHECK(msvdx_cmd_rendec_chunk_begin(&w, 0x0700u));
        CHECK(msvdx_cmd_rendec_put_bytes(&w, bytes8, 8u));
        CHECK(msvdx_cmd_rendec_chunk_end(&w));
        CHECK(msvdx_cmd_rendec_end(&w));
        CHECK(msvdx_cmd_end_slice(&w, 2u, 0x04132000u, 0u, 0u, 0u));
        CHECK(msvdx_cmd_finalize_picture(&w, true) == 1u);
        CHECK(rd32(buf + 0u * 4u) == (MSVDX_CMD_RENDEC_WRITE | 6u));
        CHECK(rd32(buf + 4u * 4u) == UINT32_C(0x44332211));
        CHECK(rd32(buf + 5u * 4u) == UINT32_C(0x88776655));
        CHECK(rd32(buf + 7u * 4u) == MSVDX_CMD_COMPLETION);
    }
}

int main(void)
{
    test_init_validation();
    test_de2_opcodes_and_lldma_chaining();
    test_four_slice_batch_flags();
    printf("PASS msvdx_cmd: %u checks (DE2 opcodes, RENDEC, LLDMA chaining, batch flags)\n",
           checks);
    return 0;
}
