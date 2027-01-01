// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx545_pixel_pds.h"
#include "sgx535_fs.h"
#include "sgx535_pds_words.h"

#include <string.h>

#define PORT_ITERATE 2u
#define PORT_SAMPLE 4u
#define PORT_TASK 5u
#define TASK_WORDS 3u
#define ITERATE_WORDS 2u
#define SAMPLE_WORDS 4u
/* a texture's fourth word, 26:23: the attribute dwords that the read fills */
#define SAMPLE_ONE_DWORD (UINT32_C(1) << 23)
/* the iterate word */
#define TEXTURE_BY_W (UINT32_C(1) << 9)
#define SOURCE(n) ((uint32_t)(n) << 11)
#define SOURCE_POSITION 0u
#define SOURCE_COLOUR 32u
#define SOURCE_DEPTH 34u
#define SOURCE_NONE 36u
#define PERSPECTIVE (UINT32_C(1) << 24)
#define SMOOTH (UINT32_C(3) << 25)
#define FLAT_VERTEX_2 (UINT32_C(2) << 25)
#define LAST_VALUE (UINT32_C(1) << 29)
#define LAST_TEXTURE (UINT32_C(1) << 30)
/* its second word */
#define VALUE_POINT_PLACE (UINT32_C(1) << 4)

/* movs PORT: the four words from AT on. Their order in the two banks' pairs (12:5) follows from
 * where AT lies in a row; an odd AT serves only entries of two or three words. */
static uint32_t output(uint32_t at, uint32_t port)
{
    static const uint16_t order[4] = {0x0360, 0x0de0, 0x1620, 0x18a0};
    return UINT32_C(0x07000000) | (at + 2u) / 4u << 18 | at / 4u << 13 | order[at % 4u] | port;
}
uint32_t sgx545_pixel_pds_iterate(const struct sgx535_fs_iteration *it, bool color)
{
    static const uint8_t source[SGX535_FS_FROM_TC] = {[SGX535_FS_FROM_PACKED_V0] = SOURCE_COLOUR,
                                                      [SGX535_FS_FROM_PACKED_V1] =
                                                          SOURCE_COLOUR + 1u,
                                                      [SGX535_FS_FROM_POSITION] = SOURCE_POSITION,
                                                      [SGX535_FS_FROM_ZABS] = SOURCE_DEPTH};
    const uint32_t set = it->source - (uint32_t)SGX535_FS_FROM_TC + 1u;
    (void)color;
    if (it->texture)
        return set | TEXTURE_BY_W | SOURCE(SOURCE_NONE) | SMOOTH;
    return SOURCE(it->source < SGX535_FS_FROM_TC ? source[it->source] : set) |
           (it->components - 1u) << 22 | PERSPECTIVE |
           (it->interp == SGX535_FS_FLAT ? FLAT_VERTEX_2 : SMOOTH);
}
bool sgx545_pixel_pds_inputs(const uint32_t *iteration, uint32_t count, uint32_t selection,
                             uint32_t sizes, uint32_t control)
{
    /* the dwords of a size's code; the colours have the first of the sizes, the coordinates follow */
    static const uint8_t dwords[8] = {0, 1, 2, 3, 0, 4, 0, 0};
    const uint32_t colours = (selection >> 11 & 1u) + (selection >> 10 & 1u);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t it = iteration[i], source = it >> 11 & 63u;
        const uint32_t set = it & TEXTURE_BY_W ? it & 31u : source;
        uint32_t entry = set - 1u + colours;
        if (source == SOURCE_POSITION || source == SOURCE_DEPTH)
            continue;
        const bool colour = source - SOURCE_COLOUR < colours;
        if (colour)
            entry = source - SOURCE_COLOUR;
        else if (!set || set > 10u - colours)
            return false;
        const bool flat = (it & SMOOTH) != SMOOTH;
        const uint32_t taken = source == SOURCE_NONE ? 2u : (it >> 22 & 3u) + 1u;
        if (dwords[sizes >> 3u * entry & 7u] < taken || (flat && !colour) ||
            flat == (control >> (10u + 2u * entry) & 1u))
            return false;
    }
    return true;
}
bool sgx545_pixel_pds_flat(const uint32_t *iteration, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        if ((iteration[i] >> 11 & 63u) - SOURCE_COLOUR < 2u && (iteration[i] & SMOOTH) != SMOOTH)
            return true;
    return false;
}
_Static_assert(((TASK_WORDS +
                 SGX535_PIXEL_PDS_MAX_ITERATIONS * (ITERATE_WORDS + 1u + SAMPLE_WORDS) + 3u) &
                ~3u) + 1u +
                       SGX535_PIXEL_PDS_MAX_OUTPUTS + 1u <=
                   SGX535_PIXEL_PDS_MAX_WORDS,
               "the longest program");
bool sgx545_pixel_pds_build(const struct sgx535_pixel_pds_request *r, struct sgx535_pixel_pds *p)
{
    uint32_t code[1u + SGX535_PIXEL_PDS_MAX_OUTPUTS + 1u], count = 0, at = TASK_WORDS;
    if (!r || !p || r->temps > SGX535_PIXEL_PDS_MAX_TEMPS || r->per_instance > 1u ||
        r->iteration_count > SGX535_PIXEL_PDS_MAX_ITERATIONS ||
        r->texture_mask >> r->iteration_count ||
        sgx535_pixel_pds_outputs(r->iteration_count, r->texture_mask) >
            SGX535_PIXEL_PDS_MAX_OUTPUTS)
        return false;
    memset(p, 0, sizeof(*p));
    const uint32_t values = ((UINT32_C(1) << r->iteration_count) - 1u) & ~r->texture_mask;
    p->words[0] = r->link | sgx545_pds_task_temps(r->temps);
    p->words[1] = SGX545_PDS_TASK_PIXEL | (r->per_instance ? SGX545_PDS_TASK_SERIAL : 0u) |
                  (values ? SGX545_PDS_TASK_ITERATED : 0u) |
                  (r->texture_mask ? SGX545_PDS_TASK_TEXTURED : 0u);
    code[count++] = output(0, PORT_TASK);
    for (uint32_t i = 0; i < r->iteration_count; i++) {
        const bool place = r->iteration[i] & SGX545_PIXEL_PDS_POINT_PLACE;
        if (place && r->texture_mask >> i & 1u)
            return false;
        p->words[at] = (r->iteration[i] & ~SGX545_PIXEL_PDS_POINT_PLACE) |
                       (values >> i == 1u ? LAST_VALUE : 0u) |
                       (r->texture_mask >> i == 1u ? LAST_TEXTURE : 0u);
        p->words[at + 1u] = place ? VALUE_POINT_PLACE : 0u;
        code[count++] = output(at, PORT_ITERATE);
        at += ITERATE_WORDS;
        if (r->texture_mask >> i & 1u) {
            at += at & 1u; /* an entry of four words starts in the first bank */
            memcpy(p->words + at, r->texture[i].word, 4u * SAMPLE_WORDS);
            p->words[at + 3u] |= SAMPLE_ONE_DWORD;
            code[count++] = output(at, PORT_SAMPLE);
            at += SAMPLE_WORDS;
        }
    }
    code[count++] = SGX535_PDS_HALT;
    p->data_words = (at + 3u) & ~3u;
    p->word_count = p->data_words + count;
    memcpy(p->words + p->data_words, code, 4u * count);
    return true;
}
/* The attribute store has twelve parts of 64 words beside a pixel task, less those of the
 * constants. A task holds up to four instances (17:16) of four pixels each, in half of the parts,
 * and up to 32 blocks of pixels (29:25, 32 as 0), which fill what the whole store takes. */
bool sgx545_pixel_pds_state(uint32_t primary, uint32_t temps, uint32_t secondary, uint32_t *word)
{
    const uint32_t block = 4u * ((primary + 3u) & ~3u), parts = 12u - (secondary + 63u) / 64u;
    const uint32_t room = 64u * ((parts + 1u) / 2u);
    uint32_t instances = 4, blocks = 32;
    if (!word || primary > SGX535_PIXEL_PDS_MAX_PRIMARY || temps > SGX535_PIXEL_PDS_MAX_TEMPS ||
        secondary > 128u)
        return false;
    if (temps) {
        /* half of 768 temporaries */
        instances = 384u / ((4u * temps + 63u) & ~63u);
        instances = instances > 4u ? 4u : instances ? instances : 1u;
    }
    if (block) {
        if (block * instances > room)
            instances = room / block;
        if (!instances)
            return false;
        const uint32_t each = (block * instances + 63u) / 64u;
        const uint32_t tasks = (parts - each + 1u) / each, rest = (parts - each + 1u) % each;
        blocks = tasks * instances + 64u * rest / block;
        if (block * blocks > 16u * parts)
            blocks = 16u * parts > block ? 16u * parts / block : 1u;
        blocks = blocks > 32u ? 32u : blocks;
    }
    if (blocks > 8u * instances)
        blocks = 8u * instances;
    *word =
        (blocks & 31u) << 25 | (secondary + 3u) / 4u << 18 | (instances - 1u) << 16 | block / 16u;
    return true;
}
