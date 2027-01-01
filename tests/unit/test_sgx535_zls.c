// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The ZLS load/store bits (sgx535_zls.h): the named words, the bits render k of a chain of n
 * adds for each plane set (within one scene and across jobs) and the format fields. The
 * expected words are the ones the partial renders (test_sgx535_spm.c) and a fresh depth buffer
 * (test_poulsback_frame_golden.c) emit. CPU construction only. */
#include "sgx535_zls.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define D SGX535_SPM_DEPTH
#define S SGX535_SPM_STENCIL
#define DS (SGX535_SPM_DEPTH | SGX535_SPM_STENCIL)

static void words(void)
{
    CHECK(SGX535_ZLS_DEPTH_STORE == 0x00400050u && SGX535_ZLS_STENCIL_STORE == 0x80u &&
          SGX535_ZLS_FORCE_STORE == 0x40u);
    CHECK(SGX535_ZLS_DEPTH_LOAD == 0x00200004u && SGX535_ZLS_FORCE_LOAD == 0x20u);
    CHECK(SGX535_ZLS_STENCIL_LOAD == 0x02u && SGX535_ZLS_ZLOADEN == 0x04u);
    CHECK(SGX535_ZLS_FORMATS == 0x000f0000u);
    /* The depth template's words for previous content and for preserve. */
    CHECK(SGX535_ZLS_LOAD == 0x00200026u);
    CHECK(SGX535_ZLS_STORE == 0x004000d0u);
    CHECK(SGX535_ZLS_F32Z == 0 && SGX535_ZLS_I24ZI8S == 1 && SGX535_ZLS_I16Z == 2);
}

struct row {
    uint32_t planes, k, n, across, bits;
};

static void table(void)
{
    static const struct row rows[] = {
        /* The TA's partial renders (one scene): the first stores and enables the loads. */
        {D, 0, 2, 0, 0x00400054},
        {D, 0, 5, 0, 0x00400054},
        {S, 0, 2, 0, 0x00000082},
        {DS, 0, 2, 0, 0x004000d6},
        /* The later ones store and load (LOADMASK from the second on). */
        {D, 1, 3, 0, 0x00600054},
        {D, 3, 5, 0, 0x00600054},
        {S, 1, 3, 0, 0x00000082},
        {S, 3, 5, 0, 0x00000082},
        {DS, 1, 3, 0, 0x006000d6},
        {DS, 3, 5, 0, 0x006000d6},
        /* The final raster loads what they stored and adds no store. */
        {D, 1, 2, 0, 0x00200004},
        {D, 4, 5, 0, 0x00200004},
        {S, 1, 2, 0, 0x00000002},
        {DS, 1, 2, 0, 0x00200006},
        {DS, 4, 5, 0, 0x00200006},
        /* Separate jobs: the first stores, the last loads with FORCEZLOAD, the ones between
         * do both; they compose the depth template's SGX535_ZLS_STORE and SGX535_ZLS_LOAD. */
        {D, 0, 2, 1, 0x00400050},
        {S, 0, 2, 1, 0x00000080},
        {DS, 0, 2, 1, 0x004000d0},
        {DS, 0, 4, 1, 0x004000d0},
        {D, 1, 2, 1, 0x00200024},
        {S, 1, 2, 1, 0x00000002},
        {DS, 1, 2, 1, 0x00200026},
        {DS, 3, 4, 1, 0x00200026},
        {D, 1, 3, 1, 0x00600074},
        {DS, 1, 3, 1, 0x006000f6},
        {DS, 2, 4, 1, 0x006000f6},
        /* No plane, one render, or k beyond the chain: nothing. */
        {0, 0, 2, 0, 0},
        {0, 1, 3, 1, 0},
        {DS, 0, 1, 0, 0},
        {DS, 0, 1, 1, 0},
        {DS, 0, 0, 0, 0},
        {DS, 2, 2, 0, 0},
        {DS, 5, 2, 1, 0},
        {DS, 0xffffffffu, 0xffffffffu, 1, 0},
        {4, 0, 2, 0, 0},
    };
    size_t i;
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        CHECK(sgx535_zls_render_bits(rows[i].planes, rows[i].k, rows[i].n, rows[i].across) ==
              rows[i].bits);
    /* The jobs of a split chain compose the template's words. */
    CHECK(sgx535_zls_render_bits(DS, 0, 2, 1) == SGX535_ZLS_STORE);
    CHECK(sgx535_zls_render_bits(DS, 1, 2, 1) == SGX535_ZLS_LOAD);
    CHECK(sgx535_zls_render_bits(DS, 1, 3, 1) == (SGX535_ZLS_STORE | SGX535_ZLS_LOAD));
}

static int has(uint32_t bits, uint32_t mask)
{
    return (bits & mask) == mask;
}

/* Every chain of up to six renders and plane set: a plane that is not asked for adds nothing;
 * every render but the last stores, in both modes alike; the load of the first render within
 * a scene has the enable without LOADMASK and separate jobs have none; later loads have
 * LOADMASK, and across jobs the depth load adds FORCEZLOAD, which a scene never has. */
static void properties(void)
{
    const uint32_t depth_bits =
        SGX535_ZLS_DEPTH_STORE | SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD;
    const uint32_t stencil_bits = SGX535_ZLS_STENCIL_STORE | SGX535_ZLS_STENCIL_LOAD;
    uint32_t planes, n, k;
    for (planes = 0; planes < 4; planes++)
        for (n = 2; n <= 6; n++)
            for (k = 0; k < n; k++) {
                const uint32_t scene = sgx535_zls_render_bits(planes, k, n, 0);
                const uint32_t jobs = sgx535_zls_render_bits(planes, k, n, 1);
                const int stores = k < n - 1u;
                CHECK((planes & D) || !((scene | jobs) & depth_bits));
                CHECK((planes & S) || !((scene | jobs) & stencil_bits));
                CHECK(!(planes & D) || has(scene, SGX535_ZLS_DEPTH_STORE) == stores);
                CHECK(!(planes & D) || has(jobs, SGX535_ZLS_DEPTH_STORE) == stores);
                CHECK(!(planes & S) || has(scene, SGX535_ZLS_STENCIL_STORE) == stores);
                CHECK(!(planes & S) || has(jobs, SGX535_ZLS_STENCIL_STORE) == stores);
                CHECK(!(scene & SGX535_ZLS_FORCE_LOAD));
                if (!(planes & D))
                    continue;
                if (k) {
                    CHECK(has(scene, SGX535_ZLS_DEPTH_LOAD));
                    CHECK(has(jobs, SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD));
                } else {
                    CHECK(has(scene, SGX535_ZLS_ZLOADEN) && !(scene & SGX535_ZLS_LOADMASK));
                    CHECK(!(jobs & (SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD)));
                }
            }
    for (n = 2; n <= 6; n++)
        for (k = 0; k < n; k++) {
            CHECK(has(sgx535_zls_render_bits(S, k, n, 0), SGX535_ZLS_STENCIL_LOAD));
            CHECK(has(sgx535_zls_render_bits(S, k, n, 1), SGX535_ZLS_STENCIL_LOAD) == (k > 0));
        }
}

static void formats(void)
{
    CHECK(sgx535_zls_formats(SGX535_ZLS_I24ZI8S, SGX535_ZLS_I24ZI8S) == 0x00050000u);
    CHECK(sgx535_zls_formats(SGX535_ZLS_I16Z, SGX535_ZLS_I16Z) == 0x000a0000u);
    CHECK(sgx535_zls_formats(SGX535_ZLS_F32Z, SGX535_ZLS_F32Z) == 0);
    /* A mixed job loads one format and stores the other. */
    CHECK(sgx535_zls_formats(SGX535_ZLS_I24ZI8S, SGX535_ZLS_F32Z) == 0x00010000u);
    CHECK(sgx535_zls_formats(SGX535_ZLS_F32Z, SGX535_ZLS_I24ZI8S) == 0x00040000u);
    CHECK(sgx535_zls_formats(SGX535_ZLS_I16Z, SGX535_ZLS_I24ZI8S) == 0x00060000u);
    /* A code is two bits: a larger one does not reach the other field. */
    CHECK(sgx535_zls_formats(4, 8) == 0);
    CHECK(sgx535_zls_formats(0xffffffffu, 0) == 0x00030000u);
    CHECK((sgx535_zls_formats(3, 3) & ~SGX535_ZLS_FORMATS) == 0);
}

static void reload_format(void)
{
    unsigned load, store;
    /* Every pair of codes: the load field takes the store field, nothing else moves. */
    for (load = 0; load < 4; load++)
        for (store = 0; store < 4; store++) {
            const uint32_t other = 0xfff0ffcfu & ~SGX535_ZLS_FORMATS;
            const uint32_t word = other | sgx535_zls_formats(load, store);
            CHECK(sgx535_zls_reload_format(word) == (other | sgx535_zls_formats(store, store)));
        }
    CHECK(sgx535_zls_reload_format(0x004513d0u) == 0x004513d0u); /* equal formats: unchanged */
    /* The chain's first job (load I24ZI8S, store F32Z) reloads F32Z; its last (the reverse) I24ZI8S. */
    CHECK(sgx535_zls_reload_format(0x00410fd0u) == 0x00400fd0u);
    CHECK(sgx535_zls_reload_format(0x00640ff6u) == 0x00650ff6u);
}

int main(void)
{
    words();
    table();
    properties();
    formats();
    reload_format();
    printf("sgx535 zls bits: %lu checks\n", checks);
    return 0;
}
