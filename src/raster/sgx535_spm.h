// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_SPM_H
#define SGX535_SPM_H

#include "sgx535_engine121.h"

/* Register programs for a TA out of memory (docs/re/findings/partial-render.md). The executor must
 * run each program with no raster running and keep the 0x630 and ZLS shadows the inputs name. An
 * error leaves the program untouched. c is the TA's DPM context, !c the other one. */

/* Steps beside engine121's actions, run by the engine as code: */
enum sgx535_spm_step {
    SGX535_SPM_SET_BITS = 16, /* offset |= value (a read-modify-write) */
    SGX535_SPM_CLEAR_BITS,    /* offset &= ~value */
    /* Allocation pause: 0xa74 |= 1, then 0x700 read until two reads agree. */
    SGX535_SPM_PAUSE,
    /* The TA's free list is loaded anew from what its live registers say: head, tail and the page
     * before the tail; the step ends with the load's event, acknowledged. */
    SGX535_SPM_RELOAD
};

#define SGX535_SPM_ACTIONS 64u
/* 0x48c and 0x490: the stencil plane lies at a base of its own. */
#define SGX535_SPM_STENCIL_BASE_ENABLE UINT32_C(0x80000000)
/* 0x630 as the handoff writes it before the store and after the load: ALLOC and LS on c,
 * DALLOC on !c. */
#define SGX535_SPM_HANDOFF_DPM_ID(id, c) (((id) & ~UINT32_C(3)) | ((c) ^ 1u) << 1 | (c))

struct sgx535_spm_program {
    struct sgx535_engine121_action actions[SGX535_SPM_ACTIONS];
    uint32_t count;
};

/* T, one TE step: one more page for the TE with the vertex data master left
 * paused. zls is 0x624 now; the step writes zls + 1, never past ceiling. The
 * caller writes the DPM's RESTART (0x69c = 1) after it. */
enum sgx535_engine121_status sgx535_spm_te_step_build(uint32_t zls, uint32_t ceiling,
                                                      struct sgx535_spm_program *out);

/* The global list's limit alone (0x628) = word, with the allocations paused. go_on: the vertex data
 * master works again after it; the caller writes RESTART. */
enum sgx535_engine121_status sgx535_spm_global_build(uint32_t word, int go_on,
                                                     struct sgx535_spm_program *out);

/* A, the MTE was denied: invalidate the OTPM, ABORTALL, pause the vertex data
 * master. TA_TERMINATE follows by IRQ. */
enum sgx535_engine121_status sgx535_spm_abort_build(struct sgx535_spm_program *out);

/* B, the TA's DPM state into !c. dpm_id is the 0x630 shadow (ALLOC and LS on c);
 * state_table is the scene's 16-byte aligned state-table slot. partial: open with
 * PARTIAL_RENDER, not for route E's whole-scene render after TE steps; below
 * zero: the handoff's head only (sgx535_spm_handoff_head_build). */
enum sgx535_engine121_status sgx535_spm_handoff_build(uint32_t dpm_id, uint32_t context,
                                                      uint32_t state_table, int partial,
                                                      struct sgx535_spm_program *out);

/* The handoff's head alone (PARTIAL_RENDER, the 0x630 handoff value, the state table, stores
 * through the TA requester), for the both-denied handoff: the page move replaces the DPM state
 * store, clear and load. */
enum sgx535_engine121_status sgx535_spm_handoff_head_build(uint32_t dpm_id, uint32_t context,
                                                           uint32_t state_table,
                                                           struct sgx535_spm_program *out);

/* One DPM state operation on the LS context: 0x694 = op, its 0x12c bit acked. */
#define SGX535_SPM_STATE_STORE 1u
#define SGX535_SPM_STATE_CLEAR 2u
#define SGX535_SPM_STATE_LOAD 4u
enum sgx535_engine121_status sgx535_spm_state_build(uint32_t op, struct sgx535_spm_program *out);

/* Both requesters denied: the stored DPM state table has SGX535_SPM_RGNS regions (16 macrotiles,
 * then the global list) of two words: count << 16 | head, then the tail in the low half. The page
 * table has one word per page: prev << 16 | next; SGX535_SPM_NO_PAGE ends a list. */
#define SGX535_SPM_RGNS 17u
#define SGX535_SPM_NO_PAGE UINT32_C(0xffff)

/* The region whose list is non-empty and ends in page; SGX535_SPM_NO_PAGE when
 * none does. table holds 2 * SGX535_SPM_RGNS words. */
uint32_t sgx535_spm_mte_rgn(const uint32_t *table, uint32_t page);

/* 1 when rgn's list reaches page from its head within its count, each page below pages and each
 * prev link naming the page before. read returns the page table's word of a page. EMGD has no such
 * check. */
int sgx535_spm_mte_reachable(const uint32_t rgn[2], uint32_t page, uint32_t pages,
                             uint32_t (*read)(void *ctx, uint32_t page), void *ctx);

/* The page out of rgn's list: the words of its neighbours and the region change
 * as EMGD's page move changes them; the page's own word becomes
 * 0xffffffff. prev_word and next_word are read only when that neighbour exists. */
struct sgx535_spm_mte_unlink {
    uint32_t word;                 /* the page's page-table word */
    uint32_t prev_word, next_word; /* its neighbours' words, updated */
    uint32_t rgn[2];               /* the region's words, updated */
};
void sgx535_spm_mte_unlink(struct sgx535_spm_mte_unlink *u);

/* The idle-abort route's page search: the flush base (0x230) = base, the operation (0x24c) = flush,
 * the flushed event (0x12c bit 19) waited and acked. base: 16-byte aligned, SGX535_SPM_RGNS words. */
enum sgx535_engine121_status sgx535_spm_csm_flush_build(uint32_t base,
                                                        struct sgx535_spm_program *out);
/* The region of the first valid CSM entry (bit 26) and its page ((w & 0x03FFFC00) >> 10,
 * 16-bit page numbers); SGX535_SPM_NO_PAGE when none is valid. */
uint32_t sgx535_spm_csm_find(const uint32_t *csm, uint32_t *page);

/* The reissue: the MTE's page out of the TA free list and onto the end of its region. head, tail
 * (0x700) and previous (0x710: the tail's prev) are the free list's; prev_word and next_word are
 * the page's free-list neighbours' words, read only when they exist; tail_word is the region's tail
 * page's word when its count is non-zero. */
struct sgx535_spm_reissue {
    uint32_t page, word;
    uint32_t prev_word, next_word;
    uint32_t head, tail, previous;
    uint32_t rgn[2], tail_word;
};
void sgx535_spm_reissue(struct sgx535_spm_reissue *r);

enum sgx535_spm_render_kind {
    SGX535_SPM_RENDER_PARTIAL = 1, /* C: a partial render from !c */
    SGX535_SPM_RENDER_WHOLE,       /* route E's render: the scene from !c after TE steps */
    SGX535_SPM_RENDER_FINAL        /* F: the job's own raster after partial renders */
};

#define SGX535_SPM_DEPTH 1u
#define SGX535_SPM_STENCIL 2u

struct sgx535_spm_render {
    uint32_t kind;
    /* SUBMIT's raster writes for the job, WRITEs only, ZLOADFORMAT not 3. */
    const struct sgx535_engine121_action *client;
    uint32_t client_count;
    const struct sgx535_engine121_scene_binding *scene;
    uint32_t planes; /* SGX535_SPM_DEPTH | SGX535_SPM_STENCIL, at least one */
    uint32_t done;   /* partial renders before this one (FINAL: at least 1) */
    /* BGOBJTAG of the renders after the first; 0 keeps the job's own. */
    uint32_t continuation;
    /* The draw-mask scratch's ZLS base values (low 28 address bits; ON 0: none): with one,
     * the renders between the job's first load and its own store go through it as F32Z, its
     * stencil plane apart, so STOREMASK and LOADMASK carry the ISP draw mask in the sign bit
     * of the stored depth (the job's packed D24S8 and D16 formats have no bit for it). */
    struct {
        uint32_t on, depth, stencil;
    } mask;
};

/* C, route E's render or F: the job's raster writes, its plane bits, PROCESSEMPTY and the
 * continuation background, then engine121's raster tail. With a mask scratch every
 * partial render stores to it and every render after the first loads from it; the
 * job's first render keeps its own load side and its last (route E's or F) its own store
 * side. C and route E's render keep 0x658 and 0x65c as B left them; F writes the tail whole.
 * The engine's ISP reset precedes F alone, as any raster with no TA beside it; C and route E's
 * render follow the handoff without one. */
enum sgx535_engine121_status sgx535_spm_render_build(const struct sgx535_spm_render *render,
                                                     struct sgx535_spm_program *out);

enum sgx535_spm_end_kind {
    SGX535_SPM_END_PARTIAL = 1, /* D after a partial render; the caller writes RESTART later */
    SGX535_SPM_END_RESTART,     /* the same, ending in RESTART */
    SGX535_SPM_END_WHOLE        /* route E's state-free end after the whole-scene render */
};

/* D or route E's end. PARTIAL, RESTART: with steps (TE steps since the last render) the ZLS goes
 * back to zls_base and the job's TE_PSG comes back first. The engine checks
 * progress before this program. */
enum sgx535_engine121_status sgx535_spm_end_build(uint32_t kind, uint32_t steps, uint32_t zls_base,
                                                  uint32_t te_psg, struct sgx535_spm_program *out);

/* Route E's start, the TA finished after steps TE steps: ZLS back to zls_base and every data
 * master on; the handoff without PARTIAL_RENDER and the whole-scene render follow. */
enum sgx535_engine121_status sgx535_spm_ta_end_build(uint32_t steps, uint32_t zls_base,
                                                     struct sgx535_spm_program *out);

#endif
