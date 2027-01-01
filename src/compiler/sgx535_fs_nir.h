// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* st/mesa's fragment NIR to the fragment backend's IR, on a private clone
 * (docs/internals/compiler/fragment.md#nir-lowering). */
#ifndef POULSBACK_SGX535_FS_NIR_H
#define POULSBACK_SGX535_FS_NIR_H
#include "sgx535_fs.h"

struct nir_shader;

/* A one-component varying a TC slot iterates in a dword (component 2 or 3; 0: none) that the slot's
 * own varying does not read, for a program that needs more than SGX535_FS_MAX_VARYINGS slots. */
struct sgx535_fs_guest {
    uint16_t location;
    uint8_t component;
};

struct sgx535_fs_nir {
    struct sgx535_fs_instruction ir[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t count;
    struct sgx535_fs_key key;
    /* the gl_varying_slot each TC slot iterates, in location order */
    uint16_t varying_location[SGX535_FS_MAX_VARYINGS];
    /* the first component each TC slot iterates: 2 for the z, w slot of a split pair (fs_nir.c
     * split_pairs), else 0 */
    uint8_t varying_component[SGX535_FS_MAX_VARYINGS];
    struct sgx535_fs_guest guest[SGX535_FS_MAX_VARYINGS];
    uint32_t sampler_mask;
    /* Words of the read-only arrays SGX535_FS_FETCH reads; the draw puts them, padded, into the
     * frame's stream. */
    uint32_t memory_words;
    uint32_t memory[SGX535_FS_MAX_MEMORY_WORDS];
    /* The constant buffer's dwords a FETCH may read, highest + 1 (0: none). The draw's copy holds
     * them after the memory words, and the bound buffer must reach them. */
    uint32_t cb_words;
    /* Those of them that the program reads as integers and as Booleans, which the copy holds as
     * floats (sgx535_fs_nir_integers). */
    uint32_t cb_int[SGX535_FS_UNIFORM_DWORDS / 32u], cb_bool[SGX535_FS_UNIFORM_DWORDS / 32u];
    bool cb_integers;
    /* Its per-pixel loops were unrolled to their static bound: no loop cap stops the code, so a
     * draw charges all of it per pixel. */
    bool unrolled;
    /* A table is in memory only as the counter of a loop indexes it (fs_nir.c move_arrays). */
    bool counted_tables;
    /* A pixel may leave a loop of its own on what the rounds compute: usually long before the
     * bound. */
    bool leaves_early;
    /* Its loops are shorter unrolled, once the draw's values give their bounds: these uniforms, not
     * its floats, name its variants (sgx535_fs_nir_fold_candidates). */
    bool folds_counts;
    /* a draw whose loop cap is below these rounds is reported truncated */
    struct sgx535_loop_trips trips;
    /* the refusal's NIR op or intrinsic, or a short reason */
    char reason[64];
};

/* A load_uniform's base, offset and range are dwords, as the screen's packed_uniforms has st lay
 * them out. The program is for CORE (enum sgx_use_core), which its key names. */
enum sgx535_fs_status sgx535_fs_from_nir(uint8_t core, const struct nir_shader *,
                                         struct sgx535_fs_nir *);
/* The same with RESERVED constant words left free for a draw's textures and epilogue, as far as
 * uniforms can be read from the draw's copy instead and literals made where they are read. */
enum sgx535_fs_status sgx535_fs_from_nir_reserved(uint8_t core, const struct nir_shader *,
                                                  uint32_t reserved, struct sgx535_fs_nir *);
/* The same without the form that keeps an if round its per-pixel loops: that one links no second
 * phase, which an alpha test or the stencil workaround of a draw needs. RESERVED as above. */
enum sgx535_fs_status sgx535_fs_from_nir_unguarded(uint8_t core, const struct nir_shader *,
                                                   uint32_t reserved, struct sgx535_fs_nir *);
/* Writes into COPY, the draw's copy of the constant buffer CB0, the values of the dwords that the
 * program reads there as integers and Booleans: those that constants of their kinds have. */
void sgx535_fs_nir_integers(const struct sgx535_fs_nir *, const void *cb0, void *copy);
/* sgx535_fs_fold_candidates of a program that sgx535_fs_from_nir or its caller refuses, or that has
 * folds_counts: the int and bool dwords whose values may give a variant that is not refused, or is
 * shorter. Read from the program's IR, made in spite of its per-pixel flow and fetches, up to the
 * first construct without a form. */
uint32_t sgx535_fs_nir_fold_candidates(const struct nir_shader *,
                                       struct sgx535_fs_fold[SGX535_FS_FOLDS]);
/* Replaces the reads, at constant offsets, of the dwords FOLD names by what VALUE keys: a
 * bool (kind 2) true or false by VALUE being nonzero, an int (1) VALUE's bits, a float (0) +0.0 or
 * 1.0 when VALUE is SGX535_FS_FOLD_ZERO or SGX535_FS_FOLD_ONE and no change when it is 0. Exact
 * only for a draw whose constant buffer holds those keys. */
void sgx535_fs_nir_fold(struct nir_shader *, const struct sgx535_fs_fold *, const uint32_t *value,
                        uint32_t count);
#endif
