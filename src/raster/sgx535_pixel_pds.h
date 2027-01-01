// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PIXEL_PDS_H
#define SGX535_PIXEL_PDS_H

#include <stdbool.h>
#include <stdint.h>

#include "sgx_texture_words.h"

/* The pixel PDS program of a fragment program variant
 * (docs/hardware/3d.md#pixel-pds-and-isp-words): its data, one MOVS per output, then HALT.
 *
 * The outputs are the USE task (DOUTU: the code address, a wait for the iterators when one issues
 * to the USE, the temporaries, phase 2's entry for punch-through and depth feedback) and one
 * iteration (DOUTI) per word of ITERATION, in order, the last one that issues to the USE marked
 * USELASTISSUE (25); the variant puts ZABS last. Output k's four dwords are DS0 words 2k, 2k + 1
 * and DS1 words 2k, 2k + 1; the data alternates DS0 and DS1 by rows of 8 dwords. EMGD packs its
 * data tighter; the outputs are the same. */

#define SGX535_PIXEL_PDS_MAX_ITERATIONS 12u
/* A program's outputs: the task, each iteration and each texture read. A data
 * store bank keeps 48 constant dwords, two per output, and its temporaries from
 * dword 48 on, so a 25th output's data would sit in the temporaries. */
#define SGX535_PIXEL_PDS_MAX_OUTPUTS 24u
#define SGX535_PIXEL_PDS_MAX_PRIMARY 127u /* DMS info PIXELSIZE, bits 6:0 */
/* A pixel's temporaries: a 2x2 block must fit the USE's 384 global temporaries (USE_TMPREG 0xaac =
 * 0x44 as EMGD programs it, sgx535_engine121.c: 24 granules of 16; a fragment program gets a
 * quarter of them). On the GMA 500, 100 lost the GPU and 96 completed. */
#define SGX535_PIXEL_PDS_MAX_TEMPS 96u
#define SGX535_PIXEL_PDS_MAX_WORDS 160u

struct sgx535_fs_iteration;
/* The DOUTI word of an iteration, without the last issue's marks, which the program's builder adds.
 * COLOR: a colour-class iteration, the only one FLATSHADE acts on; a packed colour is never one. */
uint32_t sgx535_pixel_pds_douti(const struct sgx535_fs_iteration *iteration, bool color);

struct sgx535_pixel_pds_request {
    /* The code address's fields (sgx535_pds_use_link_project): bank, entry
     * high and low, the task's other bits 0 */
    uint32_t link;
    uint32_t temps;  /* temporaries the program uses */
    uint32_t phase2; /* 0, or the instruction where phase 2 starts (even) */
    uint32_t iteration_count;
    uint32_t iteration[SGX535_PIXEL_PDS_MAX_ITERATIONS]; /* sgx535_pixel_pds_douti() */
    /* bit k: iteration k is a non-dependent texture read, its DOUTI followed by a DOUTT of
     * TEXTURE[k] (its first three words, the fourth is 0): the last such DOUTI marked TEXLASTISSUE
     * (11), DOUTU0 waiting for the texture (20) */
    uint32_t texture_mask;
    struct sgx_texture_words texture[SGX535_PIXEL_PDS_MAX_ITERATIONS];
    uint32_t per_instance; /* 0/1: each pixel branches by itself (per-pixel flow) */
};

struct sgx535_pixel_pds {
    uint32_t words[SGX535_PIXEL_PDS_MAX_WORDS];
    uint32_t word_count; /* data, then code */
    uint32_t data_words; /* a multiple of 4: the program's data size in 16-byte units x 4 */
};

/* The outputs of ITERATION_COUNT iterations whose texture reads are the bits of TEXTURE_MASK (a bit
 * past the iterations is not counted). The builder refuses more than SGX535_PIXEL_PDS_MAX_OUTPUTS;
 * the gates that admit a fragment ahead of it use this count. */
static inline uint32_t sgx535_pixel_pds_outputs(uint32_t iteration_count, uint32_t texture_mask)
{
    if (iteration_count < 32u)
        texture_mask &= (UINT32_C(1) << iteration_count) - 1u;
    return 1u + iteration_count + (uint32_t)__builtin_popcount(texture_mask);
}

/* false: a temporary count above 96, phase 2 odd or past the entry's 2048 16-byte units,
 * more than 12 iterations, a texture bit past them, or more than 24 outputs. */
bool sgx535_pixel_pds_build(const struct sgx535_pixel_pds_request *request,
                            struct sgx535_pixel_pds *program);

/* The TA pds group's middle word (DMS info) for a pixel task of PRIMARY iterated dwords, TEMPS
 * temporaries and SECONDARY SA dwords, by the ordinary SECONDARY rule
 * (sgx535_secondary_upload_internal.h), which gives EMGD's word for its constant-colour draws;
 * without SA, PRIMARY counts as at least 4. false: primary past 127 (the word's 7-bit PIXELSIZE
 * field), temps past 96, secondary past 128. */
bool sgx535_pixel_pds_dms(uint32_t primary, uint32_t temps, uint32_t secondary, uint32_t *word);

#endif
