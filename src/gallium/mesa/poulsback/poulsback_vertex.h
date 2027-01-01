// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A vertex shader CSO: its NIR read once into a program, linked per vertex-element layout and
 * texture coordinates (docs/internals/mesa/draw-state.md#gpu-vertex-shading). */
#ifndef POULSBACK_VERTEX_H
#define POULSBACK_VERTEX_H
#include "poulsback_engine.h"
#include "poulsback_frame.h"
#include "sgx535_vertex_nir.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS. Eight reads of RGBA8, LINEAR, CLAMP_TO_BORDER, made in USE,
 * fit a program's 128 SA constants; twelve do not. Heavier forms can still be refused at the
 * link. */
#define POULSBACK_VERTEX_TEXTURE_UNITS 8u
_Static_assert(POULSBACK_VERTEX_TEXTURE_UNITS <= SGX535_VERTEX_SAMPLERS,
               "the published vertex units are units of the program");

/* The aliased point size range the screen advertises and a vertex program's gl_PointSize is
 * clamped to (create_vs). */
#define POULSBACK_POINT_SIZE_MIN 1.0f
#define POULSBACK_POINT_SIZE_MAX 16.0f

struct nir_shader;
struct poulsback_vertex_shader;
struct poulsback_ws_render;
struct poulsback_context;
struct poulsback_fragment_texture;
/* NULL when the backend refuses the shader (*REFUSAL names the construct) or
 * memory runs out (*REFUSAL "memory"). The NIR is only read. */
struct poulsback_vertex_shader *poulsback_vertex_shader_create(enum sgx_use_core core,
                                                               const struct nir_shader *,
                                                               const char **refusal);
void poulsback_vertex_shader_destroy(struct poulsback_vertex_shader *);
/* No layout of more than OUTPUTS dwords a vertex links from here on (SGX535_VERTEX_OUTPUTS without
 * this). */
void poulsback_vertex_shader_limit_outputs(struct poulsback_vertex_shader *, uint32_t outputs);
/* Why no draw of VS can link, or NULL. A program that samples is not tried: its words depend on the
 * draw's sampler forms. */
const char *poulsback_vertex_shader_trial(struct poulsback_vertex_shader *vs);
/* Inputs read: the highest one plus one. */
uint32_t poulsback_vertex_shader_inputs(const struct poulsback_vertex_shader *);
/* The inputs a flat draw takes from the provoking vertex at every corner (GL 2.1 2.14.8): the
 * colour inputs that feed no other output
 * (docs/internals/mesa/draw-state.md#constants-flat-shading-and-ownership). */
uint32_t poulsback_vertex_shader_flat_inputs(const struct poulsback_vertex_shader *);
/* The colour inputs that feed another output too. */
uint32_t poulsback_vertex_shader_shared_inputs(const struct poulsback_vertex_shader *);
/* VS, made of NIR, with the shared inputs a second time after its own, in their order: the colours
 * read these, so its flat inputs are every colour input. NULL: refused, or no memory. */
struct poulsback_vertex_shader *
poulsback_vertex_shader_create_split(const struct nir_shader *nir,
                                     const struct poulsback_vertex_shader *vs);
/* VS for a viewport narrower than the draw's, at WORDS (sgx535_vertex_nir_narrow); VS keeps it. One
 * without room for four constants more reads WORDS as an input after VS's. NULL: no room for
 * either, or no memory. */
struct poulsback_vertex_shader *poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *vs,
                                                                 const float words[4]);
/* VS with one more input, a vec3 after its own, passed to POULSBACK_LINE_PATTERN; VS keeps it. NULL:
 * no room, or no memory. */
struct poulsback_vertex_shader *poulsback_vertex_shader_lined(struct poulsback_vertex_shader *vs);
/* Bit k (k in 0..7) is set when VARYING_SLOT_TEX0 + k's .w output under
 * COMPONENTS is provably +1.0f. */
uint8_t poulsback_vertex_shader_tex_w_one_mask(const struct poulsback_vertex_shader *,
                                               const uint8_t components[SGX535_VERTEX_INPUTS]);
/* The most USE instructions inside loops of a linked variant (the loop cap's K), at
 * least the IR's count; 0 without a loop. */
uint32_t poulsback_vertex_shader_loop_instructions(const struct poulsback_vertex_shader *);
void poulsback_program_name(char *name, size_t size, const char *stage,
                            const struct nir_shader *nir);
/* The loops of a draw of VERTICES with the program returned last, which has some, beside a fragment
 * program with loops, where a known bound gets the rounds of an unknown one, or not. LEAST is the
 * most vertices of a primitive that no slice cuts; 0: a triangle's few. */
struct sgx535_loop_draw poulsback_vertex_shader_loops(const struct poulsback_vertex_shader *,
                                                      const void *cb0, uint32_t bytes,
                                                      uint64_t vertices, uint64_t least,
                                                      bool pixel_loops);
const char *poulsback_vertex_shader_name(const struct poulsback_vertex_shader *);
/* F32 words added to coordinate T's s, t, p and q, 0: none
 * (docs/internals/mesa/resources.md#linear-coordinate-bias); p and q for a pair packed there. */
struct poulsback_vertex_bias {
    uint32_t word[SGX535_VERTEX_TCS][4];
    /* factors of s and t before the bias, where bit T of SCALED is set
     * (docs/internals/mesa/resources.md#coordinates-of-their-own) */
    uint32_t scale[SGX535_VERTEX_TCS][2];
    uint32_t scaled;
};
/* The words that PROGRAM, the program returned last, was asked for with. */
void poulsback_vertex_shader_keep(const struct poulsback_vertex_shader *,
                                  struct poulsback_vertex_bias *bias);
/* Makes PROGRAM of identity ID the one returned last, with BIAS. False: it has been replaced. */
bool poulsback_vertex_shader_again(struct poulsback_vertex_shader *,
                                   const struct poulsback_frame_gpu_program *program, uint64_t id,
                                   const struct poulsback_vertex_bias *bias);
/* The program for elements of COMPONENTS, texture coordinates TC and user clip planes CLIP_PLANES
 * (a mask); NULL: it does not link. FORMS NULL: a shader that reads no texture. BIAS NULL: none; a
 * variant depends on which coordinates carry one, not on the words. The constants, scratch, memory
 * and loop functions below answer for the program returned last. */
const struct poulsback_frame_gpu_program *poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *bias);
/* The input a straight-line program passes unchanged as LOCATION's s and t, or -1. */
int poulsback_vertex_shader_tc_input(const struct poulsback_vertex_shader *, uint16_t location);
/* The outputs that are the same on every vertex of a draw, by location below 64; 0 for NULL. */
uint64_t poulsback_vertex_shader_invariant(const struct poulsback_vertex_shader *);
/* The outputs, by location below 64, that are one of INPUTS (bit I: input I) unchanged; 0 for
 * NULL. */
uint64_t poulsback_vertex_shader_passed(const struct poulsback_vertex_shader *, uint32_t inputs);
/* The input passed unchanged as POSITION's x and y, with constant z and w into ZW, or -1. */
int poulsback_vertex_shader_position_input(const struct poulsback_vertex_shader *, float zw[2]);
/* The input that the program transforms into the position (sgx535_vertex_nir_position_matrix), its
 * matrix with the values of CB0 into M; or -1. */
int poulsback_vertex_shader_position_matrix(const struct poulsback_vertex_shader *, const void *cb0,
                                            uint32_t bytes, float m[4][5]);
/* The input passed through as the position, or -1: its constant w into *W (0: the input's own
 * fourth component), the inputs the colours copy into *CLAMPED and those they are computed from
 * into *COLOUR. */
int poulsback_vertex_shader_position_passed(const struct poulsback_vertex_shader *, float *w,
                                            uint32_t *clamped, uint32_t *colour);
/* The units the shader samples, and FORMS for them from the textures captured by unit. */
uint32_t poulsback_vertex_shader_samplers(const struct poulsback_vertex_shader *);
void poulsback_vertex_forms(uint32_t samplers, const struct poulsback_fragment_texture *t,
                            struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS]);
/* Whether a unit's reads are made in USE: a program that then does not link is past the program's
 * limits. */
bool poulsback_vertex_forms_expand(
    const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS]);
/* Fills the program's sampler words in OUT from the captured textures. False: a word the capture
 * did not fill. */
bool poulsback_vertex_shader_textures(const struct poulsback_vertex_shader *,
                                      const struct poulsback_fragment_texture *t, uint32_t *out);
/* False, *LOCAL unchanged: a stride the encoder refuses, a second area, or the reserved sa0. */
bool poulsback_local_area_add(struct poulsback_local_area *local, uint8_t core, uint32_t slot,
                              uint32_t stride);
/* The captured textures' BOs, once each, into OUT, which the frame holds for the job; their
 * count. */
uint32_t poulsback_vertex_texture_bos(uint32_t samplers, const struct poulsback_fragment_texture *t,
                                      uint32_t out[POULSBACK_FRAME_VERTEX_TEXTURES]);
/* The program's scratch area, SLOT 0 without one; false as for poulsback_local_area_add. */
bool poulsback_vertex_shader_local_area(const struct poulsback_vertex_shader *,
                                        struct poulsback_local_area *local);
/* One area a stage and stride, shared by the frame's draws; OUT[LOCAL->SLOT] takes its address.
 * -ENOSPC: the frame has no free area; -EOVERFLOW: past the SA word's reach. OUT is untouched
 * then. */
int poulsback_local_area_take(struct poulsback_ws_render *, enum poulsback_local_stage,
                              const struct poulsback_local_area *local, uint32_t *out);
/* The constant block for a draw whose loops end at LOOP_CAP rounds into OUT: its length, or 0 when
 * CB0 lacks a dword the program reads. MASK_SLOT: the memory index mask's SA slot, 0 without
 * memory. */
uint32_t poulsback_vertex_shader_constants(const struct poulsback_vertex_shader *, const void *cb0,
                                           uint32_t bytes, uint32_t loop_cap, uint32_t *out,
                                           uint32_t *mask_slot);
/* LEAD, then CB0, zero padded in the frame's stream and live through its fence; fills OUT[0] and
 * OUT[MASK_SLOT], and *COPY (may be NULL) with the place of CB0's copy, to write only. */
int poulsback_vertex_stream_memory(struct poulsback_ws_render *, const void *lead,
                                   uint32_t lead_bytes, const void *cb0, uint32_t bytes,
                                   uint32_t mask_slot, uint32_t *out, void **copy);
int poulsback_vertex_shader_program_memory(struct poulsback_ws_render *,
                                           const struct poulsback_vertex_shader *, const void *cb0,
                                           uint32_t bytes, uint32_t mask_slot, uint32_t *out);
uint32_t poulsback_vertex_shader_memory_bytes(const struct poulsback_vertex_shader *,
                                              uint32_t bytes);
/* The element format's SGX535_VERTEX_* layout flags and component count, or 0. */
uint8_t poulsback_vertex_element(unsigned format);
#endif
