// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_ZLS_H
#define SGX535_ZLS_H

/* The one owner of the ZLS bits in ISP_ZLSCTL (0x480), for the raster library and the kernel's
 * partial renders. uint32_t and UINT32_C come through sgx535_spm.h, which the kernel module
 * compiles too. */
#include "sgx535_spm.h"

/* ISP_ZLSCTL bits: SLOADEN 1, ZLOADEN 2, FORCEZLOAD 5, LOADMASK 21 to load;
 * ZSTOREEN 4, FORCEZSTORE 6, SSTOREEN 7, STOREMASK 22 to store. */
#define SGX535_ZLS_LOADMASK UINT32_C(0x00200000)
#define SGX535_ZLS_ZLOADEN UINT32_C(0x00000004)
#define SGX535_ZLS_SLOADEN UINT32_C(0x00000002)
#define SGX535_ZLS_FORCE_STORE UINT32_C(0x00000040)
#define SGX535_ZLS_DEPTH_STORE (UINT32_C(0x00400010) | SGX535_ZLS_FORCE_STORE)
#define SGX535_ZLS_STENCIL_STORE UINT32_C(0x00000080)
/* Depth loaded within a scene (LOADMASK, ZLOADEN). FORCEZLOAD: the vendor sets it on every
 * load of depth an earlier render wrote; that the load of a later job, a new scene, needs it
 * and LOADMASK's per-tile mask alone would not take effect there is a hypothesis, unchecked
 * on a device. */
#define SGX535_ZLS_DEPTH_LOAD (SGX535_ZLS_LOADMASK | SGX535_ZLS_ZLOADEN)
#define SGX535_ZLS_FORCE_LOAD UINT32_C(0x00000020)
#define SGX535_ZLS_STENCIL_LOAD SGX535_ZLS_SLOADEN
#define SGX535_ZLS_FORMATS UINT32_C(0x000f0000)
/* ZLSEXTENT, the plane's width in 16-pixel units less one. */
#define SGX535_ZLS_EXTENT_MASK UINT32_C(0x0000ff00)
/* LOADTILED 0 and STORETILED 3: the planes are loaded and stored in 32x32-pixel tiles
 * (sgx535_zls_tiles.h) instead of rows. */
#define SGX535_ZLS_TILED UINT32_C(0x00000009)

/* The words of a job that keeps both planes' previous content (LOAD) or its own result (STORE). */
#define SGX535_ZLS_LOAD (SGX535_ZLS_DEPTH_LOAD | SGX535_ZLS_FORCE_LOAD | SGX535_ZLS_STENCIL_LOAD)
#define SGX535_ZLS_STORE (SGX535_ZLS_DEPTH_STORE | SGX535_ZLS_STENCIL_STORE)

/* 32-bit float depth (stencil apart), packed 24-bit depth with 8-bit stencil, 16-bit depth. The
 * DPM's own format 3 is not built here. */
enum sgx535_zls_format_code { SGX535_ZLS_F32Z = 0, SGX535_ZLS_I24ZI8S = 1, SGX535_ZLS_I16Z = 2 };

/* ZLOADFORMAT 17:16 and ZSTOREFORMAT 19:18. */
static inline uint32_t sgx535_zls_formats(uint32_t load, uint32_t store)
{
    return (load & 3u) << 16 | (store & 3u) << 18;
}

/* The word for reloading what an earlier render of the scene stored: ZLOADFORMAT takes
 * ZSTOREFORMAT's value. */
static inline uint32_t sgx535_zls_reload_format(uint32_t zlsctl)
{
    return (zlsctl & ~UINT32_C(0x00030000)) | (zlsctl >> 2 & UINT32_C(0x00030000));
}

/* The bits render k (0-based) of a chain of n renders adds for planes (SGX535_SPM_DEPTH |
 * SGX535_SPM_STENCIL): every render but the last stores, every render but the first loads, and the
 * last one's store bits are the job's own. across: the renders are separate jobs, whose depth load
 * adds FORCEZLOAD; 0: the TA's partial renders within one scene, whose first render sets the load
 * enables too. */
static inline uint32_t sgx535_zls_render_bits(uint32_t planes, uint32_t k, uint32_t n,
                                              uint32_t across)
{
    uint32_t bits = 0;
    if (n < 2u || k >= n)
        return 0;
    if (k < n - 1u) {
        if (planes & SGX535_SPM_DEPTH)
            bits |= SGX535_ZLS_DEPTH_STORE;
        if (planes & SGX535_SPM_STENCIL)
            bits |= SGX535_ZLS_STENCIL_STORE;
    }
    if (k) {
        if (planes & SGX535_SPM_DEPTH)
            bits |= SGX535_ZLS_DEPTH_LOAD | (across ? SGX535_ZLS_FORCE_LOAD : 0u);
        if (planes & SGX535_SPM_STENCIL)
            bits |= SGX535_ZLS_STENCIL_LOAD;
    } else if (!across) {
        if (planes & SGX535_SPM_DEPTH)
            bits |= SGX535_ZLS_ZLOADEN;
        if (planes & SGX535_SPM_STENCIL)
            bits |= SGX535_ZLS_SLOADEN;
    }
    return bits;
}

#endif
