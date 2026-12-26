// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the GPU reads of test_frame.c's frames, recorded from this driver's own output (see there;
 * no capture of a GPU). A frame is its two register tables, the TA stream's trailer and, for each
 * draw, what the stream holds from its state: a CPU draw's whole entry, a GPU draw's first state
 * record. A register that names a buffer leads to a span: the span's words with every address field
 * zero, and a link for each such field to the span it must lead to; the TA stream's span is its
 * header. Spans have no address of their own, so the writer may place them anywhere; the
 * same span in several frames, and equal runs of words and links, are recorded once. A word that is
 * changed on purpose is changed here by hand, in its span. */
#ifndef TEST_FRAME_REFERENCE_H
#define TEST_FRAME_REFERENCE_H
#include <stdint.h>

/* An address field: its bits, the address's shift right and then left, or, with BANK, a USE code
 * link of the data master whose first bank is BANK. */
struct ref_field {
    uint32_t mask;
    uint8_t right, left, bank;
};
/* The field FIELD of the word AT bytes into a span leads to SPAN, or to the colour target. */
struct ref_link {
    uint16_t at;
    uint8_t field;
    uint16_t span;
};
#define REF_TARGET 0xffffu
/* BYTES from ref_words[WORD], LINKS links from ref_links[LINK], in the 256 MiB range TOP. */
struct ref_span {
    uint16_t word, bytes, link;
    uint8_t links, top;
};
/* A register's value beside the address the kernel adds: none, the depth buffer's or SPAN's. */
struct ref_reg {
    uint16_t offset;
    uint32_t value;
    uint16_t span;
};
#define REF_PLAIN 0xfffeu
#define REF_DEPTH 0xfffdu
/* Where a frame's TA and raster registers start in ref_regs, and the spans of its stream. */
struct ref_frame {
    uint16_t ta, raster, trailer, draw[3];
};

static const struct ref_field ref_fields[] = {
    {0x0fffffffu, 4, 0, 0}, {0xffffffffu, 0, 0, 0}, {0x00ffffffu, 4, 0, 0},
    {0x0007ffffu, 0, 0, 4}, {0x0007ffffu, 0, 0, 3}, {0xfffffffcu, 2, 2, 0},
};
static const uint32_t ref_words[] = {
    0xaf000000u, 0x0000ff00u, 0xfca7f181u, 0,           0,           0,           0,
    0,           0,           0,           0,           0x00000020u, 0,           0,
    0,           0x07000345u, 0xaf000000u, 0x000054c5u, 0x01e00100u, 0x0e000000u, 0,
    0x00030000u, 0x0c000000u, 0,           0,           0x04001000u, 0x00010000u, 0,
    0xa0000000u, 0x28a1a001u, 0xa0200580u, 0xfb274000u, 0,           0x8140000au, 0x00200000u,
    0,           0,           0,           0,           0,           0,           0,
    0,           0,           0x07030223u, 0x07042345u, 0xaf000000u, 0x00010000u, 0x00030002u,
    0x00010002u, 0,           0,           0x3f800000u, 0x3f800000u, 0x42800000u, 0,
    0x3f800000u, 0x3f800000u, 0,           0x42800000u, 0x3f800000u, 0x3f800000u, 0x42800000u,
    0x42800000u, 0x3f800000u, 0x3f800000u, 0xa0000000u, 0x28a13001u, 0xa0200000u, 0xfb275000u,
    0,           0x80600003u, 0,           0,           0x00200000u, 0,           0,
    0,           0x00000010u, 0,           0,           0,           0x67800070u, 0x2f030343u,
    0x030803e5u, 0xaf000000u, 0x40000000u, 0x0c02a203u, 0x81c00006u, 0,           0,
    0x003fffffu, 0,           0x02000103u, 0x00102030u, 0xfca7f181u, 0,           0x00030000u,
    0x0c000000u, 0,           0,           0,           0,           0,           0,
    2,           0,           0x40004000u, 0x3f800000u, 0x44004000u, 0x3f800000u, 0x40004400u,
    0x3f800000u, 0,           0xf8348000u, 0x001f8000u, 0,           0,           0x0003f03fu,
    0xa4208182u, 0xfb200004u, 0xa1200082u, 0xfb240004u, 0,           0,           0,
    0x80000003u, 0x00200000u, 0,           0,           0,           8,           0,
    2,           0x10000000u, 0x0007f800u, 0x07f80000u, 0x08000000u, 0,           0xcf820030u,
    0x87600000u, 0x90000005u, 0x070003e5u, 0xaf000000u, 0xcf820830u, 0x87600000u, 0x90000014u,
    0x07042363u, 0x170086e0u, 0xf7800b31u, 0xcf621031u, 0xc762c070u, 0xf7800b32u, 0xcf641432u,
    0xc764c070u, 0xf7811933u, 0xcf661833u, 0xc766c070u, 0x070b0345u, 0xaf000000u, 0xa0000000u,
    0x28a10000u, 0xa0200080u, 0x28a10000u, 0xa0400100u, 0x28a10000u, 0xa0600180u, 0x28a10000u,
    0x00800000u, 0xfca00000u, 0x00a00000u, 0xfca0f1c0u, 0x00c00004u, 0x18a00200u, 0x00000305u,
    0x18a00000u, 0x00c00084u, 0x18a00200u, 0x00200305u, 0x18a00000u, 0x00c00104u, 0x18a00200u,
    0x00400305u, 0x18a00000u, 0x00c00184u, 0x18a00200u, 0x00600305u, 0x18a00000u, 0x20040000u,
    0x40a10c11u, 0x20040080u, 0x40a10c09u, 0x20040100u, 0x40a10c05u, 0x20040180u, 0x40a50c21u,
    0x00080000u, 0x38000000u, 0,           0,           0,           0,           0,
    0,           0x00000020u, 0x0fd0000fu, 0,           0,           0x07000345u, 0x070418a2u,
    0xaf000000u, 0x0000dd41u, 0x00400000u, 0,           0x30030004u, 0x0c000000u, 0x42000000u,
    0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u,
    0x000e8000u, 7,           0,           0xa0000000u, 0x28a1f001u, 0xa0200800u, 0xfb274000u,
    0,           0x81e0000fu, 0x00200000u, 0,           0,           0,           0,
    0,           0,           0,           0,           0,           0x07030223u, 0x07042345u,
    0xaf000000u, 0x40000000u, 0x0c02a204u, 0x00002000u, 0x00040004u, 0xa0000000u, 0x28a11001u,
    0xa0200100u, 0xfb274000u, 0,           0x80200001u, 0x00200000u, 0,           0,
    0,           0,           0,           0,           0,           0,           0,
    0x07030223u, 0x07042345u, 0xaf000000u, 0x60000000u, 0x0c02a201u, 0xc0000000u, 0,
    0x3f800000u, 0,           0x3f000000u, 0x3f800000u, 0,           0xf8040140u, 0,
    0x80000004u, 0,           0,           0,           0,           0,           0,
    0,           0,           0,           0,           0,           0,           0,
    0,           0x07030223u, 0x07042345u, 0xaf000000u, 0xf0040101u, 0x40801c19u, 0xf0040184u,
    0x40841c25u, 0,           0x38000000u, 0,           0,           0,           0,
    0,           0,           0x00000020u, 0,           0,           0,           0x07000345u,
    0xaf000000u, 0x00005d41u, 0x00400000u, 0x10000000u, 0x00078000u, 0x0c000000u, 0x42000000u,
    0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x04001000u, 0x33d6bf95u,
    0x00088000u, 0,           0,           0x00010000u, 2,           0xbfc00000u, 0xbf000000u,
    0x3f000000u, 0x3f800000u, 0x3f400000u, 0xbf400000u, 0xbfe00000u, 0x3f800000u, 0xbf000000u,
    0x3f800000u, 0x3e800000u, 0x3f800000u, 0x40000000u, 0x0c02a204u, 0x81400003u, 0,
    0xf0000000u, 0xf0000000u, 0x03800203u, 0x00080000u, 0x38000000u, 0,           0,
    0,           0,           0,           0,           0x00000020u, 0x0fd0000fu, 0,
    0,           0x07000345u, 0x070418a2u, 0xaf000000u, 0x0000dd41u, 0x00400000u, 0,
    0x30030004u, 0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u,
    0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088001u, 7,           0,           0x000054c5u,
    0x07f00100u, 0x02000000u, 0,           0,           0,           0,           0,
    0x04001000u, 0x00010000u, 0,           0x0000dd41u, 0x01d00000u, 0,           0x30030004u,
    0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u,
    0x08001000u, 0x33d6bf95u, 0x000e8000u, 7,           0,           0x00005d41u, 0x01d00000u,
    0x10000000u, 0x00078000u, 0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u,
    0x3f000000u, 0x3f000000u, 0x04001000u, 0x33d6bf95u, 0x00088000u, 0,           0,
    0x0000dd41u, 0x01d00000u, 0,           0x30030004u, 0x0c000000u, 0x42000000u, 0x42000000u,
    0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088001u,
    7,           0,           0x0000dd41u, 0x00400000u, 0,           0x30030004u, 0x0c000000u,
    0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x08001000u,
    0x33d6bf95u, 0x00088000u, 7,           0,           0x00005d41u, 0x00400000u, 0x10000000u,
    0x00078000u, 0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u,
    0x3f000000u, 0x04001000u, 0x33d6bf95u, 0x00088002u, 0,           0,           0x0000dd41u,
    0x00400000u, 0,           0x30030004u, 0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u,
    0xc2000000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x000e8002u, 7,
    0,           0x00005d41u, 0x00400000u, 0x10000000u, 0x00078000u, 0x0c000000u, 0x42000000u,
    0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x04001000u, 0x33d6bf95u,
    0x00088001u, 0,           0,           0x0000dd41u, 0x00400000u, 0,           0x30030004u,
    0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u,
    0x08001000u, 0x33d6bf95u, 0x000e8001u, 7,           0,           0x0000dd41u, 0x00400000u,
    0,           0x30030004u, 0x0c000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0xc2000000u,
    0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088002u, 7,           0,
    0x0000dd41u, 0x01d00000u, 0,           0x30030004u, 0x0c000000u, 0x42000000u, 0x42000000u,
    0x42000000u, 0xc2000000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088000u,
    7,           0,           0,           0,           0x3f800000u, 0x3f800000u, 0x3f800000u,
    0,           0x3f800000u, 0x3f800000u, 0,           0x3f800000u, 0x3f800000u, 0x3f800000u,
    0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u,
    0,           0,           0,           0,           0,           0,           2,
    0,           0x40004000u, 0x3f800000u, 0x40104000u, 0x3f800000u, 0x40004010u, 0x3f800000u,
    0x000f8000u, 0,           0,           0,           0x00005d41u, 0x00400000u, 0x10000000u,
    0x00078000u, 0x0c000000u, 0x3f000000u, 0x3f000000u, 0x3f000000u, 0xbf000000u, 0x3f000000u,
    0x3f000000u, 0x04001000u, 0x33d6bf95u, 0x00088000u, 0,           0,           0x00002000u,
    0x00010001u, 0,           0,           0x3f800000u, 0x3f800000u, 0x427c0000u, 0,
    0x3f800000u, 0x3f800000u, 0,           0x41880000u, 0x3f800000u, 0x3f800000u, 0x427c0000u,
    0x41880000u, 0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,
    0,           0,           0,           0,           0,           2,           0,
    0x40004000u, 0x3f800000u, 0x43f04000u, 0x3f800000u, 0x40004110u, 0x3f800000u, 0x001f8000u,
    0,           0,           0x0001003eu, 0x0000dd41u, 0x00400000u, 0,           0x30030004u,
    0x0c000000u, 0x41fc0000u, 0x41fc0000u, 0x41080000u, 0xc1080000u, 0x3f000000u, 0x3f000000u,
    0x08001000u, 0x33d6bf95u, 0x00088000u, 7,           0,           0x00002000u, 0x00040002u,
    0,           0,           0x3f800000u, 0x3f800000u, 0x42c20000u, 0,           0x3f800000u,
    0x3f800000u, 0,           0x41f80000u, 0x3f800000u, 0x3f800000u, 0x42c20000u, 0x41f80000u,
    0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,           0,
    0,           0,           0,           0,           2,           0,           0x40004000u,
    0x3f800000u, 0x46104000u, 0x3f800000u, 0x400041f0u, 0x3f800000u, 0x003f8000u, 0,
    0,           0x0001e060u, 0x0000dd41u, 0x00400000u, 0,           0x30030004u, 0x0c000000u,
    0x42420000u, 0x42420000u, 0x41780000u, 0xc1780000u, 0x3f000000u, 0x3f000000u, 0x08001000u,
    0x33d6bf95u, 0x000e8000u, 7,           0,           0x00002000u, 0x00070002u, 0x0000dd41u,
    0x01d00000u, 0,           0x30030004u, 0x0c000000u, 0x42420000u, 0x42420000u, 0x41780000u,
    0xc1780000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x000e8000u, 7,
    0,           0,           0,           0x3f800000u, 0x3f800000u, 0x43960000u, 0,
    0x3f800000u, 0x3f800000u, 0,           0x43960000u, 0x3f800000u, 0x3f800000u, 0x43960000u,
    0x43960000u, 0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,
    0,           0,           0,           0,           0,           2,           0,
    0x40004000u, 0x3f800000u, 0x52c04000u, 0x3f800000u, 0x400052c0u, 0x3f800000u, 0x009f8000u,
    0,           0,           0x0012b12bu, 0x00005d41u, 0x00400000u, 0x10000000u, 0x00078000u,
    0x0c000000u, 0x43160000u, 0x43160000u, 0x43160000u, 0xc3160000u, 0x3f000000u, 0x3f000000u,
    0x04001000u, 0x33d6bf95u, 0x00088000u, 0,           0,           0x00002000u, 0x00130013u,
    0,           0,           0x3f800000u, 0x3f800000u, 0x44a00000u, 0,           0x3f800000u,
    0x3f800000u, 0,           0x44480000u, 0x3f800000u, 0x3f800000u, 0x44a00000u, 0x44480000u,
    0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,           0,
    0,           0,           0,           0,           2,           0,           0x40004000u,
    0x3f800000u, 0x90004000u, 0x3f800000u, 0x40007200u, 0x3f800000u, 0x027f8000u, 0,
    0,           0x0031f4ffu, 0x00005d41u, 0x01d00000u, 0x10000000u, 0x00078000u, 0x0c000000u,
    0x44200000u, 0x44200000u, 0x43c80000u, 0xc3c80000u, 0x3f000000u, 0x3f000000u, 0x04001000u,
    0x33d6bf95u, 0x00088000u, 0,           0,           0x00002000u, 0x00500032u, 0x0000dd41u,
    0x00400000u, 0,           0x30030004u, 0x0c000000u, 0x44200000u, 0x44200000u, 0x43c80000u,
    0xc3c80000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088000u, 7,
    0,           0,           0,           0x3f800000u, 0x3f800000u, 0x44ffe000u, 0,
    0x3f800000u, 0x3f800000u, 0,           0x44ffe000u, 0x3f800000u, 0x3f800000u, 0x44ffe000u,
    0x44ffe000u, 0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,
    0,           0,           0,           0,           0,           2,           0,
    0x40004000u, 0x3f800000u, 0xbff04000u, 0x3f800000u, 0x4000bff0u, 0x3f800000u, 0x03ff8000u,
    0,           0,           0x007fe7feu, 0x0000dd41u, 0x00400000u, 0,           0x30030004u,
    0x0c000000u, 0x447fe000u, 0x447fe000u, 0x447fe000u, 0xc47fe000u, 0x3f000000u, 0x3f000000u,
    0x08001000u, 0x33d6bf95u, 0x00088000u, 7,           0,           0x00002000u, 0x00800080u,
    0,           0,           0x3f800000u, 0x3f800000u, 0x45000000u, 0,           0x3f800000u,
    0x3f800000u, 0,           0x45000000u, 0x3f800000u, 0x3f800000u, 0x45000000u, 0x45000000u,
    0x3f800000u, 0x3f800000u, 0,           0x00030000u, 0x0c000000u, 0,           0,
    0,           0,           0,           0,           2,           0,           0x40004000u,
    0x3f800000u, 0xc0004000u, 0x3f800000u, 0x4000c000u, 0x3f800000u, 0x03ff8000u, 0,
    0,           0x007ff7ffu, 0x00005d41u, 0x00400000u, 0x10000000u, 0x00078000u, 0x0c000000u,
    0x44800000u, 0x44800000u, 0x44800000u, 0xc4800000u, 0x3f000000u, 0x3f000000u, 0x04001000u,
    0x33d6bf95u, 0x00088000u, 0,           0,           0,           0,           0x3f800000u,
    0x3f800000u, 0x45000000u, 0,           0x3f800000u, 0x3f800000u, 0,           0x41800000u,
    0x3f800000u, 0x3f800000u, 0x45000000u, 0x41800000u, 0x3f800000u, 0x3f800000u, 0,
    0x00030000u, 0x0c000000u, 0,           0,           0,           0,           0,
    0,           2,           0,           0x40004000u, 0x3f800000u, 0xc0004000u, 0x3f800000u,
    0x40004100u, 0x3f800000u, 0x03ff8000u, 0,           0,           0x0000f7ffu, 0x0000dd41u,
    0x00400000u, 0,           0x30030004u, 0x0c000000u, 0x44800000u, 0x44800000u, 0x41000000u,
    0xc1000000u, 0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x00088000u, 7,
    0,           0x00002000u, 0x00800001u, 0,           0,           0x3f800000u, 0x3f800000u,
    0x41800000u, 0,           0x3f800000u, 0x3f800000u, 0,           0x45000000u, 0x3f800000u,
    0x3f800000u, 0x41800000u, 0x45000000u, 0x3f800000u, 0x3f800000u, 0,           0x00030000u,
    0x0c000000u, 0,           0,           0,           0,           0,           0,
    2,           0,           0x40004000u, 0x3f800000u, 0x41004000u, 0x3f800000u, 0x4000c000u,
    0x3f800000u, 0x000f8000u, 0,           0,           0x007ff00fu, 0x0000dd41u, 0x00400000u,
    0,           0x30030004u, 0x0c000000u, 0x41000000u, 0x41000000u, 0x44800000u, 0xc4800000u,
    0x3f000000u, 0x3f000000u, 0x08001000u, 0x33d6bf95u, 0x000e8000u, 7,           0,
    0x00002000u, 0x00010080u,
};
static const struct ref_link ref_links[] = {
    {0, 3, 1},    {12, 2, 0},         {20, 2, 2},   {0, 1, 3},   {8, 4, 4},    {0, 1, 7},
    {16, 4, 8},   {0, 0, 5},          {12, 1, 6},   {24, 0, 9},  {0, 3, 12},   {0, 2, 11},
    {8, 2, 13},   {4, 5, REF_TARGET}, {0, 3, 15},   {8, 1, 16},  {16, 3, 17},  {0, 3, 19},
    {8, 2, 0},    {16, 2, 20},        {0, 1, 21},   {8, 4, 22},  {0, 0, 23},   {0, 1, 25},
    {8, 4, 26},   {0, 0, 27},         {0, 1, 29},   {8, 3, 30},  {0, 3, 32},   {8, 2, 31},
    {16, 2, 33},  {0, 1, 34},         {8, 4, 22},   {0, 1, 37},  {16, 4, 8},   {0, 0, 35},
    {12, 1, 36},  {20, 0, 38},        {8, 2, 0},    {16, 2, 40}, {0, 1, 41},   {8, 4, 22},
    {0, 0, 42},   {0, 1, 44},         {8, 4, 4},    {0, 0, 45},  {12, 1, 6},   {24, 0, 9},
    {0, 1, 47},   {8, 4, 22},         {0, 0, 48},   {0, 1, 50},  {8, 4, 22},   {0, 0, 51},
    {12, 1, 36},  {20, 0, 38},        {0, 1, 53},   {8, 4, 22},  {0, 0, 54},   {0, 1, 56},
    {8, 4, 22},   {0, 0, 57},         {0, 1, 59},   {8, 4, 22},  {0, 0, 60},   {12, 1, 36},
    {20, 0, 38},  {0, 1, 62},         {8, 4, 22},   {0, 0, 63},  {0, 1, 65},   {8, 4, 22},
    {0, 0, 66},   {12, 1, 36},        {20, 0, 38},  {0, 1, 68},  {8, 4, 22},   {0, 0, 69},
    {0, 1, 71},   {8, 4, 22},         {0, 0, 72},   {0, 1, 74},  {8, 4, 22},   {0, 0, 75},
    {0, 1, 77},   {16, 4, 8},         {0, 0, 5},    {12, 1, 6},  {24, 0, 78},  {0, 3, 15},
    {8, 1, 81},   {16, 3, 17},        {0, 1, 83},   {8, 4, 22},  {0, 0, 84},   {12, 1, 36},
    {20, 0, 38},  {0, 1, 86},         {8, 4, 26},   {0, 0, 87},  {0, 1, 89},   {16, 4, 8},
    {0, 0, 5},    {12, 1, 6},         {24, 0, 90},  {0, 3, 15},  {8, 1, 93},   {16, 3, 17},
    {0, 1, 95},   {8, 4, 22},         {0, 0, 96},   {0, 1, 98},  {8, 4, 26},   {0, 0, 99},
    {0, 1, 101},  {16, 4, 8},         {0, 0, 5},    {12, 1, 6},  {24, 0, 102}, {0, 3, 15},
    {8, 1, 105},  {16, 3, 17},        {0, 1, 107},  {8, 4, 22},  {0, 0, 108},  {0, 1, 110},
    {8, 4, 26},   {0, 0, 111},        {0, 0, 45},   {12, 1, 6},  {24, 0, 102}, {0, 1, 114},
    {8, 4, 22},   {0, 0, 115},        {0, 1, 117},  {16, 4, 8},  {0, 0, 5},    {12, 1, 6},
    {24, 0, 118}, {0, 3, 15},         {8, 1, 121},  {16, 3, 17}, {0, 1, 123},  {8, 4, 22},
    {0, 0, 124},  {12, 1, 36},        {20, 0, 38},  {0, 1, 126}, {8, 4, 26},   {0, 0, 127},
    {0, 1, 129},  {16, 4, 8},         {0, 0, 45},   {12, 1, 6},  {24, 0, 130}, {0, 3, 15},
    {8, 1, 133},  {16, 3, 17},        {0, 1, 135},  {8, 4, 22},  {0, 0, 136},  {12, 1, 36},
    {20, 0, 38},  {0, 1, 138},        {8, 4, 26},   {0, 0, 139}, {0, 0, 5},    {12, 1, 6},
    {24, 0, 130}, {0, 1, 142},        {8, 4, 22},   {0, 0, 143}, {0, 1, 145},  {16, 4, 8},
    {0, 0, 5},    {12, 1, 6},         {24, 0, 146}, {0, 3, 15},  {8, 1, 149},  {16, 3, 17},
    {0, 1, 151},  {8, 4, 22},         {0, 0, 152},  {0, 1, 154}, {8, 4, 26},   {0, 0, 155},
    {0, 1, 157},  {16, 4, 8},         {0, 0, 5},    {12, 1, 6},  {24, 0, 158}, {0, 3, 15},
    {8, 1, 161},  {16, 3, 17},        {0, 1, 163},  {8, 4, 22},  {0, 0, 164},  {12, 1, 36},
    {20, 0, 38},  {0, 1, 166},        {16, 4, 8},   {0, 0, 5},   {12, 1, 6},   {24, 0, 167},
    {0, 3, 15},   {8, 1, 170},        {16, 3, 17},  {0, 1, 172}, {8, 4, 22},   {0, 0, 173},
    {0, 1, 175},  {8, 4, 26},         {0, 0, 176},  {0, 1, 178}, {16, 4, 8},   {0, 0, 5},
    {12, 1, 6},   {24, 0, 179},       {0, 3, 15},   {8, 1, 182}, {16, 3, 17},  {0, 1, 184},
    {8, 4, 22},   {0, 0, 185},        {0, 1, 187},  {8, 4, 26},  {0, 0, 188},
};
static const struct ref_span ref_spans[] = {
    {0, 4, 0, 0, 2},       /* 0: secondary PDS */
    {1, 8, 0, 0, 4},       /* 1: fragment program */
    {3, 56, 0, 1, 2},      /* 2: fragment PDS */
    {17, 44, 1, 2, 2},     /* 3: MTE state */
    {28, 16, 0, 0, 4},     /* 4: state program */
    {32, 60, 3, 2, 2},     /* 5: state PDS */
    {47, 12, 0, 0, 6},     /* 6: indices */
    {50, 64, 0, 0, 6},     /* 7: vertices */
    {66, 16, 0, 0, 4},     /* 8: vertex program */
    {70, 64, 5, 2, 2},     /* 9: vertex PDS */
    {86, 32, 7, 3, 2},     /* 10: TA stream */
    {0, 4, 0, 0, 2},       /* 11: background secondary PDS */
    {94, 8, 0, 0, 4},      /* 12: background program */
    {3, 56, 10, 1, 2},     /* 13: background PDS */
    {96, 68, 11, 2, 3},    /* 14: background object */
    {113, 8, 0, 0, 4},     /* 15: event program */
    {115, 16, 13, 1, 2},   /* 16: PBE state */
    {119, 16, 0, 0, 4},    /* 17: event program */
    {123, 148, 14, 3, 2},  /* 18: event PDS */
    {160, 144, 0, 0, 4},   /* 19: fragment program */
    {196, 60, 17, 1, 2},   /* 20: fragment PDS */
    {211, 64, 18, 2, 2},   /* 21: MTE state */
    {227, 16, 0, 0, 4},    /* 22: state program */
    {231, 60, 20, 2, 2},   /* 23: state PDS */
    {246, 8, 22, 1, 2},    /* 24: TA stream */
    {248, 8, 0, 0, 2},     /* 25: terminate state */
    {250, 16, 0, 0, 4},    /* 26: state program */
    {254, 60, 23, 2, 2},   /* 27: terminate PDS */
    {269, 12, 25, 1, 2},   /* 28: TA stream */
    {272, 20, 0, 0, 2},    /* 29: secondary PDS */
    {277, 8, 0, 0, 4},     /* 30: event program */
    {279, 76, 26, 2, 2},   /* 31: secondary PDS */
    {298, 16, 0, 0, 4},    /* 32: fragment program */
    {302, 56, 28, 1, 2},   /* 33: fragment PDS */
    {316, 64, 29, 2, 2},   /* 34: MTE state */
    {231, 60, 31, 2, 2},   /* 35: state PDS */
    {332, 6, 0, 0, 6},     /* 36: indices */
    {334, 48, 0, 0, 6},    /* 37: vertices */
    {70, 64, 33, 2, 2},    /* 38: vertex PDS */
    {346, 28, 35, 3, 2},   /* 39: TA stream */
    {353, 60, 17, 1, 2},   /* 40: fragment PDS */
    {368, 64, 38, 2, 2},   /* 41: MTE state */
    {231, 60, 40, 2, 2},   /* 42: state PDS */
    {246, 8, 42, 1, 2},    /* 43: TA stream */
    {384, 44, 0, 0, 2},    /* 44: MTE state */
    {32, 60, 43, 2, 2},    /* 45: state PDS */
    {86, 32, 45, 3, 2},    /* 46: TA stream */
    {395, 64, 18, 2, 2},   /* 47: MTE state */
    {231, 60, 48, 2, 2},   /* 48: state PDS */
    {246, 8, 50, 1, 2},    /* 49: TA stream */
    {411, 64, 29, 2, 2},   /* 50: MTE state */
    {231, 60, 51, 2, 2},   /* 51: state PDS */
    {346, 28, 53, 3, 2},   /* 52: TA stream */
    {427, 64, 38, 2, 2},   /* 53: MTE state */
    {231, 60, 56, 2, 2},   /* 54: state PDS */
    {246, 8, 58, 1, 2},    /* 55: TA stream */
    {443, 64, 38, 2, 2},   /* 56: MTE state */
    {231, 60, 59, 2, 2},   /* 57: state PDS */
    {246, 8, 61, 1, 2},    /* 58: TA stream */
    {459, 64, 29, 2, 2},   /* 59: MTE state */
    {231, 60, 62, 2, 2},   /* 60: state PDS */
    {346, 28, 64, 3, 2},   /* 61: TA stream */
    {475, 64, 18, 2, 2},   /* 62: MTE state */
    {231, 60, 67, 2, 2},   /* 63: state PDS */
    {246, 8, 69, 1, 2},    /* 64: TA stream */
    {491, 64, 29, 2, 2},   /* 65: MTE state */
    {231, 60, 70, 2, 2},   /* 66: state PDS */
    {346, 28, 72, 3, 2},   /* 67: TA stream */
    {507, 64, 18, 2, 2},   /* 68: MTE state */
    {231, 60, 75, 2, 2},   /* 69: state PDS */
    {246, 8, 77, 1, 2},    /* 70: TA stream */
    {523, 64, 38, 2, 2},   /* 71: MTE state */
    {231, 60, 78, 2, 2},   /* 72: state PDS */
    {246, 8, 80, 1, 2},    /* 73: TA stream */
    {539, 64, 38, 2, 2},   /* 74: MTE state */
    {231, 60, 81, 2, 2},   /* 75: state PDS */
    {246, 8, 83, 1, 2},    /* 76: TA stream */
    {555, 64, 0, 0, 6},    /* 77: vertices */
    {70, 64, 84, 2, 2},    /* 78: vertex PDS */
    {86, 32, 86, 3, 2},    /* 79: TA stream */
    {571, 68, 11, 2, 3},   /* 80: background object */
    {588, 16, 13, 1, 2},   /* 81: PBE state */
    {123, 148, 89, 3, 2},  /* 82: event PDS */
    {592, 64, 29, 2, 2},   /* 83: MTE state */
    {231, 60, 92, 2, 2},   /* 84: state PDS */
    {346, 28, 94, 3, 2},   /* 85: TA stream */
    {608, 8, 0, 0, 2},     /* 86: terminate state */
    {254, 60, 97, 2, 2},   /* 87: terminate PDS */
    {269, 12, 99, 1, 2},   /* 88: TA stream */
    {610, 64, 0, 0, 6},    /* 89: vertices */
    {70, 64, 100, 2, 2},   /* 90: vertex PDS */
    {86, 32, 102, 3, 2},   /* 91: TA stream */
    {626, 68, 11, 2, 3},   /* 92: background object */
    {643, 16, 13, 1, 2},   /* 93: PBE state */
    {123, 148, 105, 3, 2}, /* 94: event PDS */
    {647, 64, 38, 2, 2},   /* 95: MTE state */
    {231, 60, 108, 2, 2},  /* 96: state PDS */
    {246, 8, 110, 1, 2},   /* 97: TA stream */
    {663, 8, 0, 0, 2},     /* 98: terminate state */
    {254, 60, 111, 2, 2},  /* 99: terminate PDS */
    {269, 12, 113, 1, 2},  /* 100: TA stream */
    {665, 64, 0, 0, 6},    /* 101: vertices */
    {70, 64, 114, 2, 2},   /* 102: vertex PDS */
    {86, 32, 116, 3, 2},   /* 103: TA stream */
    {681, 68, 11, 2, 3},   /* 104: background object */
    {698, 16, 13, 1, 2},   /* 105: PBE state */
    {123, 148, 119, 3, 2}, /* 106: event PDS */
    {702, 64, 18, 2, 2},   /* 107: MTE state */
    {231, 60, 122, 2, 2},  /* 108: state PDS */
    {246, 8, 124, 1, 2},   /* 109: TA stream */
    {718, 8, 0, 0, 2},     /* 110: terminate state */
    {254, 60, 125, 2, 2},  /* 111: terminate PDS */
    {269, 12, 127, 1, 2},  /* 112: TA stream */
    {86, 32, 128, 3, 2},   /* 113: TA stream */
    {720, 64, 18, 2, 2},   /* 114: MTE state */
    {231, 60, 131, 2, 2},  /* 115: state PDS */
    {246, 8, 133, 1, 2},   /* 116: TA stream */
    {736, 64, 0, 0, 6},    /* 117: vertices */
    {70, 64, 134, 2, 2},   /* 118: vertex PDS */
    {86, 32, 136, 3, 2},   /* 119: TA stream */
    {752, 68, 11, 2, 3},   /* 120: background object */
    {769, 16, 13, 1, 2},   /* 121: PBE state */
    {123, 148, 139, 3, 2}, /* 122: event PDS */
    {773, 64, 29, 2, 2},   /* 123: MTE state */
    {231, 60, 142, 2, 2},  /* 124: state PDS */
    {346, 28, 144, 3, 2},  /* 125: TA stream */
    {789, 8, 0, 0, 2},     /* 126: terminate state */
    {254, 60, 147, 2, 2},  /* 127: terminate PDS */
    {269, 12, 149, 1, 2},  /* 128: TA stream */
    {791, 64, 0, 0, 6},    /* 129: vertices */
    {70, 64, 150, 2, 2},   /* 130: vertex PDS */
    {86, 32, 152, 3, 2},   /* 131: TA stream */
    {807, 68, 11, 2, 3},   /* 132: background object */
    {824, 16, 13, 1, 2},   /* 133: PBE state */
    {123, 148, 155, 3, 2}, /* 134: event PDS */
    {828, 64, 29, 2, 2},   /* 135: MTE state */
    {231, 60, 158, 2, 2},  /* 136: state PDS */
    {346, 28, 160, 3, 2},  /* 137: TA stream */
    {844, 8, 0, 0, 2},     /* 138: terminate state */
    {254, 60, 163, 2, 2},  /* 139: terminate PDS */
    {269, 12, 165, 1, 2},  /* 140: TA stream */
    {86, 32, 166, 3, 2},   /* 141: TA stream */
    {846, 64, 38, 2, 2},   /* 142: MTE state */
    {231, 60, 169, 2, 2},  /* 143: state PDS */
    {246, 8, 171, 1, 2},   /* 144: TA stream */
    {862, 64, 0, 0, 6},    /* 145: vertices */
    {70, 64, 172, 2, 2},   /* 146: vertex PDS */
    {86, 32, 174, 3, 2},   /* 147: TA stream */
    {878, 68, 11, 2, 3},   /* 148: background object */
    {895, 16, 13, 1, 2},   /* 149: PBE state */
    {123, 148, 177, 3, 2}, /* 150: event PDS */
    {899, 64, 38, 2, 2},   /* 151: MTE state */
    {231, 60, 180, 2, 2},  /* 152: state PDS */
    {246, 8, 182, 1, 2},   /* 153: TA stream */
    {915, 8, 0, 0, 2},     /* 154: terminate state */
    {254, 60, 183, 2, 2},  /* 155: terminate PDS */
    {269, 12, 185, 1, 2},  /* 156: TA stream */
    {917, 64, 0, 0, 6},    /* 157: vertices */
    {70, 64, 186, 2, 2},   /* 158: vertex PDS */
    {86, 32, 188, 3, 2},   /* 159: TA stream */
    {933, 68, 11, 2, 3},   /* 160: background object */
    {950, 16, 13, 1, 2},   /* 161: PBE state */
    {123, 148, 191, 3, 2}, /* 162: event PDS */
    {954, 64, 29, 2, 2},   /* 163: MTE state */
    {231, 60, 194, 2, 2},  /* 164: state PDS */
    {346, 28, 196, 3, 2},  /* 165: TA stream */
    {970, 64, 0, 0, 6},    /* 166: vertices */
    {70, 64, 199, 2, 2},   /* 167: vertex PDS */
    {86, 32, 201, 3, 2},   /* 168: TA stream */
    {986, 68, 11, 2, 3},   /* 169: background object */
    {1003, 16, 13, 1, 2},  /* 170: PBE state */
    {123, 148, 204, 3, 2}, /* 171: event PDS */
    {1007, 64, 38, 2, 2},  /* 172: MTE state */
    {231, 60, 207, 2, 2},  /* 173: state PDS */
    {246, 8, 209, 1, 2},   /* 174: TA stream */
    {1023, 8, 0, 0, 2},    /* 175: terminate state */
    {254, 60, 210, 2, 2},  /* 176: terminate PDS */
    {269, 12, 212, 1, 2},  /* 177: TA stream */
    {1025, 64, 0, 0, 6},   /* 178: vertices */
    {70, 64, 213, 2, 2},   /* 179: vertex PDS */
    {86, 32, 215, 3, 2},   /* 180: TA stream */
    {1041, 68, 11, 2, 3},  /* 181: background object */
    {1058, 16, 13, 1, 2},  /* 182: PBE state */
    {123, 148, 218, 3, 2}, /* 183: event PDS */
    {1062, 64, 18, 2, 2},  /* 184: MTE state */
    {231, 60, 221, 2, 2},  /* 185: state PDS */
    {246, 8, 223, 1, 2},   /* 186: TA stream */
    {1078, 8, 0, 0, 2},    /* 187: terminate state */
    {254, 60, 224, 2, 2},  /* 188: terminate PDS */
    {269, 12, 226, 1, 2},  /* 189: TA stream */
};
static const struct ref_reg ref_regs[] = {
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 10},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4503d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 14},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 18},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 46},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 79},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4501d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 80},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 82},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 91},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4503d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 92},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 94},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 103},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4507d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 104},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 106},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 113},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 119},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4513d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 120},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 122},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 131},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x454fd0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 132},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 134},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 141},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 147},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x457fd0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 148},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 150},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 159},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x457fd0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 160},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 162},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 168},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x457fd0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 169},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 171},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
    {0x204, 0x0u, REF_PLAIN},
    {0x218, 0x400000u, REF_PLAIN},
    {0x23c, 0xa2u, REF_PLAIN},
    {0x240, 0x358637bdu, REF_PLAIN},
    {0x244, 0x358637bdu, REF_PLAIN},
    {0x250, 0x88u, REF_PLAIN},
    {0x238, 0x0u, 180},
    {0x400, 0xffff80u, REF_PLAIN},
    {0x404, 0x0u, REF_PLAIN},
    {0x40c, 0x0u, REF_PLAIN},
    {0x410, 0x0u, REF_PLAIN},
    {0x414, 0xf0000u, REF_PLAIN},
    {0x418, 0x1u, REF_PLAIN},
    {0x41c, 0x1e3ce508u, REF_PLAIN},
    {0x420, 0x1e3ce508u, REF_PLAIN},
    {0x424, 0xf1u, REF_PLAIN},
    {0x42c, 0x0u, REF_PLAIN},
    {0x480, 0x4501d0u, REF_PLAIN},
    {0xcb0, 0x0u, REF_DEPTH},
    {0x484, 0x0u, REF_DEPTH},
    {0x488, 0x0u, REF_DEPTH},
    {0x48c, 0x0u, REF_DEPTH},
    {0x490, 0x0u, REF_DEPTH},
    {0x494, 0xffu, REF_PLAIN},
    {0x4c4, 0x2000000u, 181},
    {0x4bc, 0x300u, REF_PLAIN},
    {0x4b8, 0x3f800000u, REF_PLAIN},
    {0x4c8, 0x88u, REF_PLAIN},
    {0x4dc, 0x0u, REF_PLAIN},
    {0x800, 0x1u, REF_PLAIN},
    {0xa5c, 0x0u, 183},
    {0xa60, 0x4u, REF_PLAIN},
    {0xa64, 0x4fffu, REF_PLAIN},
};
#define REF_TA_REGS 7u
#define REF_RASTER_REGS 26u
static const struct ref_frame ref_frames[] = {
    {0, 7, 28, {24, 39, 43}},     {33, 7, 28, {49, 52, 55}},    {0, 7, 28, {39, 24, 58}},
    {0, 7, 28, {58, 61, 0}},      {0, 7, 28, {39, 0, 0}},       {0, 7, 28, {64, 0, 0}},
    {0, 7, 28, {67, 0, 0}},       {0, 7, 28, {70, 0, 0}},       {0, 7, 28, {73, 0, 0}},
    {33, 7, 28, {76, 0, 0}},      {40, 47, 88, {85, 0, 0}},     {73, 80, 100, {97, 0, 0}},
    {106, 113, 112, {109, 0, 0}}, {139, 113, 112, {116, 0, 0}}, {146, 153, 128, {125, 0, 0}},
    {179, 186, 140, {137, 0, 0}}, {212, 186, 140, {144, 0, 0}}, {219, 226, 156, {153, 0, 0}},
    {252, 259, 156, {165, 0, 0}}, {285, 292, 177, {174, 0, 0}}, {318, 325, 189, {186, 0, 0}},
};
#endif
