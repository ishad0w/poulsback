// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_pixel_pds.h"
#include "sgx535_fs.h"
#include "sgx535_pds_words.h"
#include "sgx535_secondary_upload_internal.h"

#include <string.h>

#define MOVS (UINT32_C(7) << 24) /* MOVS, condition always */
#define SELECT_0123 ((0u << 11) | (1u << 9) | (2u << 7) | (3u << 5))
#define OUT_DOUTI 2u
#define OUT_DOUTT 4u
#define OUT_DOUTU 5u
/* DOUTU0 waits for the iterators (19); DOUTU1 PUNCHTHROUGH 25:24 = PHASE1,
 * EXE1VALID 0, EXE1 11:1 (EMGD's tasks, c4 `blend` and `alpha`) */
#define DOUTU0_ITERATORS (UINT32_C(1) << 19)
#define DOUTU0_TEXTURE (UINT32_C(1) << 20)
#define TEXLASTISSUE (UINT32_C(1) << 11)
#define DOUTU1_PHASE1 (UINT32_C(1) << 24)
#define TEXISSUE_NONE 15u
#define TEXTURE_BY_W (UINT32_C(1) << 8)
#define USEISSUE_NONE 15u
#define USEPERSPECTIVE (UINT32_C(1) << 24)
#define FLAT_VERTEX_2 (UINT32_C(2) << 26)
#define GOURAUD (UINT32_C(3) << 26)
#define USELASTISSUE (UINT32_C(1) << 25)
#define DOUTU2 UINT32_C(0x20)

/* Output K in DS0 dwords 2K, 2K + 1 and DS1 dwords 2K, 2K + 1, and its MOVS to OUT. */
static void output(struct sgx535_pixel_pds *p, uint32_t k, uint32_t out, const uint32_t data[4])
{
    p->words[sgx535_pds_data(0, 2u * k)] = data[0];
    p->words[sgx535_pds_data(0, 2u * k + 1u)] = data[1];
    p->words[sgx535_pds_data(1, 2u * k)] = data[2];
    p->words[sgx535_pds_data(1, 2u * k + 1u)] = data[3];
    p->words[p->data_words + k] = MOVS | k << 18 | k << 13 | SELECT_0123 | out;
}
/* The DOUTI fields (docs/re/findings/interpolation-pack-contract.md): TEXISSUE 3:0, TEXPROJ 9:8,
 * USEISSUE 15:12, USECOLFLOAT 20, USEDIM 23:22, USEPERSPECTIVE 24, FLATSHADE 27:26 (Gouraud 3 or
 * vertex 2, docs/re/findings/vertex-fetch-and-output.md#state-and-output-convention). USEFORMAT
 * stays 0; with USECOLFLOAT clear it makes V0 or V1 one U8 dword (0x0dc0a00f). */
uint32_t sgx535_pixel_pds_douti(const struct sgx535_fs_iteration *it, bool color)
{
    static const uint8_t issue[SGX535_FS_FROM_TC] = {[SGX535_FS_FROM_PACKED_V0] = 10,
                                                     [SGX535_FS_FROM_PACKED_V1] = 11,
                                                     [SGX535_FS_FROM_POSITION] = 13,
                                                     [SGX535_FS_FROM_ZABS] = 14};
    const uint32_t source = it->source < SGX535_FS_FROM_TC
                                ? issue[it->source]
                                : it->source - (uint32_t)SGX535_FS_FROM_TC;
    if (it->texture)
        return source | TEXTURE_BY_W | USEISSUE_NONE << 12 | GOURAUD;
    return TEXISSUE_NONE | source << 12 | (uint32_t)color << 20 | (it->components - 1u) << 22 |
           USEPERSPECTIVE | (it->interp == SGX535_FS_FLAT ? FLAT_VERTEX_2 : GOURAUD);
}
bool sgx535_pixel_pds_build(const struct sgx535_pixel_pds_request *r, struct sgx535_pixel_pds *p)
{
    uint32_t outputs, last, entry, k = 0, waits = 0, last_use = UINT32_MAX,
                                   last_texture = UINT32_MAX;
    if (!r || !p || r->temps > SGX535_PIXEL_PDS_MAX_TEMPS || (r->phase2 & 1u) ||
        r->per_instance > 1u || r->iteration_count > SGX535_PIXEL_PDS_MAX_ITERATIONS ||
        r->texture_mask >> r->iteration_count)
        return false;
    entry = (r->link >> 8) & 0x7ffu;
    if (r->phase2 && entry + r->phase2 / 2u > 0x7ffu)
        return false;
    for (uint32_t i = 0; i < r->iteration_count; i++) {
        if ((r->iteration[i] >> 12 & 15u) != USEISSUE_NONE) {
            waits |= DOUTU0_ITERATORS;
            last_use = i;
        }
        if (r->texture_mask >> i & 1u) {
            if (r->texture[i].word[3])
                return false; /* DOUTT has three words */
            waits |= DOUTU0_TEXTURE;
            last_texture = i;
        }
    }
    outputs = 1u + r->iteration_count + (uint32_t)__builtin_popcount(r->texture_mask);
    if (outputs > SGX535_PIXEL_PDS_MAX_OUTPUTS)
        return false;
    last = sgx535_pds_data(1, 2u * outputs - 1u);
    memset(p, 0, sizeof(*p));
    p->data_words = (last + 4u) & ~3u;
    if (p->data_words + outputs + 1u > SGX535_PIXEL_PDS_MAX_WORDS)
        return false;
    output(p, k++, OUT_DOUTU,
           (const uint32_t[4]){
               r->link | waits,
               (r->temps & 31u) << 27 | r->per_instance << 26 |
                   (r->phase2 ? DOUTU1_PHASE1 | (entry + r->phase2 / 2u) << 1 | 1u : 0u),
               DOUTU2 | r->temps >> 5, 0});
    for (uint32_t i = 0; i < r->iteration_count; i++) {
        output(p, k++, OUT_DOUTI,
               (const uint32_t[4]){r->iteration[i] | (i == last_use ? USELASTISSUE : 0) |
                                       (i == last_texture ? TEXLASTISSUE : 0),
                                   0, 0, 0});
        /* a texture read's words follow its DOUTI (EMGD's c3 draws) */
        if (r->texture_mask >> i & 1u)
            output(p, k++, OUT_DOUTT, r->texture[i].word);
    }
    p->words[p->data_words + outputs] = SGX535_PDS_HALT;
    p->word_count = p->data_words + outputs + 1u;
    return true;
}
bool sgx535_pixel_pds_dms(uint32_t primary, uint32_t temps, uint32_t secondary, uint32_t *word)
{
    struct sgx535_ordinary_secondary_dms dms;
    /* PIXELSIZE is bits 6:0 of the DMS info word: 128 would read as 0 and lose the GPU (measured
     * on the GMA 500) */
    if (!word || primary > SGX535_PIXEL_PDS_MAX_PRIMARY || temps > SGX535_PIXEL_PDS_MAX_TEMPS ||
        secondary > 128u)
        return false;
    /* Without SAs too, the instances and the PDS task size follow EMGD 1.8's pixel
     * DMS formula (the ordinary secondary path's): both are bounded by the primary
     * attributes, 384 / (4 x the rounded PIXELSIZE) with no SA, so a task's 2x2 blocks
     * never ask more attribute space than the budget (1, not 5 to 24, at 64 primary).
     * The PIXELSIZE field stays at least 4: the iterated X', Y' land in pa0-3. */
    if (!sgx535_ordinary_secondary_dms(secondary      ? primary
                                       : primary > 4u ? primary
                                                      : 4u,
                                       temps ? temps : 1u, secondary, &dms))
        return false;
    *word = dms.word;
    return true;
}
