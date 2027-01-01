// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A CPU model of USSE words for host tests: its own decoder follows
 * docs/re/findings/usse-instruction-contracts.md independently of src/compiler's
 * encoder, prints each instruction as text and runs programs on one 2×2
 * quad. A model, not the hardware: transcendentals are the host's, FMAD's rounding
 * is the USSE's, any other F32 is a C float, no pipeline timing. */
#ifndef POULSBACK_SGX535_USE_SIM_H
#define POULSBACK_SGX535_USE_SIM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One texel lookup: sampler, plane and coordinates in, the dword the
 * texture unit returns out (B8G8R8A8 for most formats). */
typedef uint32_t (*sgx535_sim_sample)(void *data, unsigned sampler, unsigned plane,
                                      const float coord[3], unsigned dim);

struct sgx535_sim_pixel {
    uint32_t r[128], o[128], pa[128]; /* bit patterns */
    bool p[4];
    uint32_t g16;   /* bit 0: back face */
    bool discarded; /* atst8's verdict */
    float depth;    /* depthf's input */
};
struct sgx535_sim {
    struct sgx535_sim_pixel pixel[4]; /* (0,0) (1,0) (0,1) (1,1), y down */
    uint32_t sa[128];
    /* What ldad reads: dwords from GPU address memory_base. */
    const uint32_t *memory;
    uint32_t memory_base, memory_words;
    /* What ldld and stld address: LOCAL_WORDS dwords from GPU address local_base. A pixel's
     * address is its base register + the offset register's high half x its INSTANCE + the
     * low half; PIPE is the quad's USE pipe, g17's value. */
    uint32_t *local;
    uint32_t local_base, local_words;
    /* What stad (ST, AMODE absolute, one dword) writes: STORE_WORDS dwords from GPU address
     * store_base, one address for every pixel (the loop programs' truncation witness). */
    uint32_t *store;
    uint32_t store_base, store_words;
    uint32_t instance[4], pipe;
    /* The quad's invalid (helper) instances: an instruction with .skipinv (w1 bit 23, every
     * family but the flow controls) does not run there; one without it does. Zero: all valid. */
    bool invalid[4];
    bool skip; /* the running instruction carries .skipinv (internal) */
    sgx535_sim_sample sample;
    void *sample_data;
    /* The smp being sampled, for the callback: its pixel (0-3), mode (0 none, 1 bias, 2
     * replace, 3 gradients) and, for a mode other than 0, the LOD register as F32. */
    unsigned smp_pixel, smp_lodm;
    float smp_lod;
    float
        smp_grad[4]; /* mode 3: the four registers from the LOD one (dU/dx, dU/dy, dV/dx, dV/dy) */
    /* atst8's alpha compare reads STATE1 31:24 and 15:13 from its src2. */
    unsigned steps, max_steps;
    unsigned store_state; /* local stores: 0 none pending, 1 pending, 2 idf issued */
    /* Local loads in flight: their registers hold a NaN marker until the wdf that waits. */
    unsigned loads;
    struct {
        uint8_t reg;
        bool active[4];
        uint32_t value[4];
    } load[4];
    /* Samples in flight (smp): READS of them, their result words in LANDING (a gamma read
     * has two), each holding SAMPLE_MARKER until the wdf. */
    unsigned reads, samples;
    struct {
        uint8_t reg;
        bool pa;
        bool active[4];
        uint32_t value[4];
    } landing[14];
    bool late[128]; /* the temporaries that the samples in flight read until the wdf (545) */
    /* Fetches in flight (ldad.fetch4): their registers hold FETCH_MARKER until the wdf. */
    unsigned fetches;
    struct {
        uint8_t reg;
        bool pa, active[4];
        uint32_t value[4][4]; /* by pixel */
    } fetch[8];
    /* What the phase's PHASE says of the next one (545): its place, its temporaries and what it
     * waits for (7: none follows). */
    struct {
        uint32_t at, temps;
        uint8_t wait;
    } next;
    bool buffered, sent; /* the outputs went to the vertex buffer; and then to the MTE (545) */
    char error[96];
};

/* The core whose words the model reads: 535, unless a test sets 545. The two differ in the float
 * classes, a sample's DRC and unused source, a store's cache bit and the width of a branch. */
extern unsigned sgx535_sim_core;
/* The text of one instruction; false for words the model does not know. */
bool sgx535_sim_text(uint32_t w0, uint32_t w1, char *text, size_t size);
/* Runs to the instruction with END; false and sim->error on a word the model
 * does not know, a branch whose predicate differs between pixels, or
 * max_steps. Registers are 32-bit; F32 values are bit patterns in floats.
 * Also an error, each a contract of the local accesses: a load without bpcache or
 * predicated, an offset that is not a register, an address outside the local area, a
 * load while a store is not fenced (idf, then wdf), a fifth load in flight (unverified: the
 * compiler's group) and a program ending with a store not fenced or a load not waited
 * for. A load's register holds LOCAL_LOAD_MARKER until the wdf, and an ldad's four FETCH_MARKER,
 * with the same error at the end. Of the samples: an eighth
 * read in flight on the DRC, and a branch or the program's end with a read in flight; a
 * sample's result words hold SAMPLE_MARKER until the wdf. DRC numbers are not modelled: every
 * read counts toward the eight whatever its DRC, local loads are counted apart, and a wdf of
 * any DRC lands all reads (the emitters use DRC 0 only). */
#define SGX535_SIM_LOCAL_LOAD_MARKER UINT32_C(0x7fc0dead)
#define SGX535_SIM_FETCH_MARKER UINT32_C(0x7fc0fe7c)
#define SGX535_SIM_SAMPLE_MARKER UINT32_C(0x7fc0beef)
bool sgx535_sim_run(struct sgx535_sim *, const uint32_t *words, uint32_t instruction_count);
/* The whole program: on 545 the chain of phases from instruction 0, each opened by a PHASE. No
 * temporary or predicate goes from one to the next, and none has more than its PHASE says; the
 * first one has TEMPS. No phase behind the first has a branch, none reads past pa95, and the second
 * waits for the vertices' culling or the visibility test. *PHASES (or NULL) counts them. The first PHASE alone may name a place in the
 * program, and no BA does: whoever places the program changes that one word. */
bool sgx535_sim_run_phases(struct sgx535_sim *, const uint32_t *words, uint32_t instruction_count,
                           uint32_t temps, unsigned *phases);
/* An SA word as F32. */
float sgx535_sim_f32(uint32_t bits);
uint32_t sgx535_sim_bits(float value);
/* FMAD: the product rounded before the sum, each by the USSE's rule (sgx535_f32.h) where the
 * operands are zeros or normal numbers; an infinity's or a NaN's result is the host's. A denormal
 * is a zero. */
float sgx535_sim_multiply_add(float a, float b, float c);
#endif
