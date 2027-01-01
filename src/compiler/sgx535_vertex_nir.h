// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* NIR vertex shaders as SGX535 vertex programs (docs/internals/compiler/vertex.md).
 *
 * - sgx535_nir_vertex_ir lowers a clone of the state tracker's NIR. Input I component C is PA
 *   4I + C, CB0 dwords and literals are SA registers, and integers are F32 values (exact below
 *   2^24). What it cannot lower is refused and named in REFUSAL.
 * - sgx535_vertex_nir_link_forms makes the program for one draw: missing attribute components, the
 *   unpacks, and the outputs in order: POSITION, the texture coordinates the fragment stage
 *   iterates, the clip dwords. */
#ifndef SGX535_VERTEX_NIR_H
#define SGX535_VERTEX_NIR_H
#include "sgx535_vertex.h"
#include "sgx535_loop_budget.h"
#include <stdbool.h>

/* What the state tracker compiles vertex shaders with before sgx535_nir_vertex_ir takes them. */
extern const struct nir_shader_compiler_options sgx535_vertex_frontend_options;

#define SGX535_VERTEX_INPUTS 32u
enum sgx535_vertex_constant_kind {
    SGX535_VERTEX_RESERVED, /* sa0: byte VA of the CB0 copy for memory reads, else zero */
    SGX535_VERTEX_WORD,     /* a CB0 dword */
    SGX535_VERTEX_LITERAL,  /* F32 bits */
    SGX535_VERTEX_INTEGER,  /* a CB0 dword holding an integer: its value as F32 */
    /* The draw's copy of CB0 is raw, padded to a power of two in dwords, with one word before it
     * for FETCH and three after the last masked index. The slot holds the power of two minus
     * one. */
    SGX535_VERTEX_CB0_MASK,
    /* value: the IR instructions inside the program's loops, a floor for the linked count
     * (sgx535_vertex_code). The draw's loop cap as F32 (sgx535_loop_draw). */
    SGX535_VERTEX_LOOP_CAP,
    /* The address of the draw's scratch area for LOCAL_AREA; value: the stride in bytes. One at
     * most. sgx535_use_local_area_bytes gives the area's size. */
    SGX535_VERTEX_LOCAL,
    /* A state word of a sampler's texture: value = sampler << 2 | word (0-2). A sampler's three are
     * consecutive SA registers, the first the target of its SAMPLEs. */
    SGX535_VERTEX_TEXTURE,
    /* The draw's bias of a texture coordinate (sgx535_vertex_nir_bias), F32: value = slot << 2 |
     * component, SLOT the coordinate's index in the link's TC list. */
    SGX535_VERTEX_TC_BIAS,
    /* The draw's scale of one, F32, the value as for the bias (components 0 and 1 alone). */
    SGX535_VERTEX_TC_SCALE,
    /* A word an expanded read names (sgx535_vertex_nir_texture): value = the fragment stage's
     * constant kind << 16 | its value (enum sgx535_fs_constant_kind), which the draw fills as that
     * stage does. */
    SGX535_VERTEX_STATE,
    /* The draw's narrower viewport (sgx535_vertex_nir_narrow), F32: x's scale, x's w, y's two. */
    SGX535_VERTEX_NARROW,
};
struct sgx535_vertex_constant {
    uint32_t kind, value;
};
/* An output other than POSITION. LOCATION is a gl_varying_slot; WRITTEN and INVARIANT are component
 * masks, INVARIANT those whose value is the same on every vertex of a draw; CLAMP marks a vertex
 * colour, clamped to [0, 1] unless the link's coordinate is UNCLAMPED. */
#define SGX535_VERTEX_NIR_OUTPUTS 16u
#define SGX535_VERTEX_MAX_MEMORY_WORDS 1024u
struct sgx535_vertex_nir_output {
    uint16_t location;
    uint8_t written, clamp;
    struct sgx535_vertex_source source[4];
    uint8_t invariant;
};
struct sgx535_vertex_nir_program {
    uint8_t core; /* enum sgx_use_core, set for a refused program too */
    uint32_t count;
    struct sgx535_vertex_source position[4];
    bool has_position;
    uint32_t output_count;
    struct sgx535_vertex_nir_output output[SGX535_VERTEX_NIR_OUTPUTS];
    uint32_t input_count;                            /* highest input read + 1 */
    uint32_t input_components[SGX535_VERTEX_INPUTS]; /* masks of components read */
    struct sgx535_vertex_constant constant[SGX535_VERTEX_CONSTANTS];
    uint32_t constant_count, zero, one; /* zero, one: SA of 0.0 and 1.0 */
    uint32_t snorm8, snorm16;           /* SA of 1/127 and 1/32767 */
    /* Read-only arrays a non-constant index reads, as F32, or in the last program as the integers
     * they are, and behind them that program's literals that SA has no room for; the draw's copy
     * holds them before CB0. */
    uint32_t memory_words;
    uint32_t memory[SGX535_VERTEX_MAX_MEMORY_WORDS];
    /* The program reads CB0 dwords below this one from the copy at known indices, so the draw's
     * constant buffer needs that many. */
    uint32_t cb0_words;
    /* The inputs (bit I: input I) the vertex colours are computed from, and those of every other
     * output, POSITION included; a branch condition's count for both. */
    uint32_t colour_inputs, other_inputs;
    /* the rounds its loops need, when known (docs/internals/compiler/index.md#known-bounds) */
    struct sgx535_loop_trips trips;
    const char *refusal;
    /* What sgx535_nir_vertex_ir_shorter can improve, set for a refused program too: every indexed
     * uniform became selects as a branch condition reads one; selects took no loop's stride. */
    bool all_selects, unused_strides;
    /* sgx535_nir_vertex_ir_shorter made the constant tables if-else trees because they do not link
     * fetched: with a later STEP it may keep the fetches. Without this flag STEP changes
     * nothing. */
    bool tables_unlinked;
    struct sgx535_vertex_instruction instruction[SGX535_VERTEX_MAX_INSTRUCTIONS]; /* COUNT set */
};
/* What P takes to copy or keep: it ends with its last instruction. */
static inline size_t sgx535_vertex_nir_bytes(const struct sgx535_vertex_nir_program *p)
{
    return offsetof(struct sgx535_vertex_nir_program, instruction) +
           p->count * sizeof(p->instruction[0]);
}
/* The steps of a link, in their order; a later one is only for a draw that no program of the shader
 * links by an earlier one (docs/internals/compiler/vertex.md#linking-and-scheduling). */
enum sgx535_vertex_step {
    SGX535_VERTEX_STEP_ORDINARY,  /* both forms, also reordered, within SGX535_VERTEX_USUAL_TEMPS */
    SGX535_VERTEX_STEP_OWN_ORDER, /* the form that reads registers in place, as it stands */
    SGX535_VERTEX_STEP_ALL_TEMPS, /* that form, also reordered, within SGX535_VERTEX_TEMPS */
    SGX535_VERTEX_STEP_LONG,      /* the same past the usual instructions, to the end of a page */
    SGX535_VERTEX_STEP_UNPACK,    /* the same, a packed element unpacked anew for each reader */
    SGX535_VERTEX_STEPS
};
struct nir_shader;
/* The program of a shader for CORE. */
enum sgx535_vertex_status sgx535_nir_vertex_ir(uint8_t core, const struct nir_shader *,
                                               struct sgx535_vertex_nir_program *out);
/* The arrays a non-constant index reaches that lie in the instance's scratch area. */
enum sgx535_vertex_scratch {
    SGX535_VERTEX_SCRATCH_NONE,
    SGX535_VERTEX_SCRATCH_F32, /* those of floats, and matrices */
    SGX535_VERTEX_SCRATCH_ALL  /* also those of integers and Booleans, and those in a struct */
};
/* The program with those arrays in the scratch area; UNSUPPORTED when there is no array of the kind
 * that SCRATCH adds or the area is past SGX535_VERTEX_LOCAL_MAX_STRIDE. */
enum sgx535_vertex_status sgx535_nir_vertex_ir_scratch(uint8_t core, const struct nir_shader *,
                                                       enum sgx535_vertex_scratch scratch,
                                                       struct sgx535_vertex_nir_program *out);
/* The program with selects only where FIRST, which sgx535_nir_vertex_ir made of the same shader,
 * needs them, and with its loops' strides; SCRATCH: its F32 arrays in the scratch area. Constant
 * tables stay fetched when the link's steps up to STEP take them so. UNSUPPORTED also when nothing
 * in FIRST can improve. It can be the longer one, and only FIRST is known to link where it does. */
enum sgx535_vertex_status
sgx535_nir_vertex_ir_shorter(const struct nir_shader *,
                             const struct sgx535_vertex_nir_program *first, bool scratch,
                             enum sgx535_vertex_step step, struct sgx535_vertex_nir_program *out);
/* The program of a shader that the others refuse: it may have SGX535_VERTEX_MAX_INSTRUCTIONS, not
 * the usual ones. */
enum sgx535_vertex_status sgx535_nir_vertex_ir_last(uint8_t core, const struct nir_shader *,
                                                    enum sgx535_vertex_scratch scratch,
                                                    struct sgx535_vertex_nir_program *out);
/* COMPONENTS[i], input I's element: its component count (1..4), F32 dwords from PA 4I unless
 * PACKED. Packed integers are bytes in one dword (BGRA: blue first) or, with SHORT, halves, two to
 * a dword; unsigned they become c / (2^b - 1), SIGNED max(c / (2^(b-1) - 1), -1), and RAW converts
 * the integer itself. Combinations the others leave free: FIXED (signed 16.16) and WORD32 (32-bit
 * integers, SIGNED or not, normalized with WORD32_NORMALIZED), one dword per component, and HALF
 * (half floats, two to a dword). */
#define SGX535_VERTEX_SHORT 0x08u
#define SGX535_VERTEX_PACKED 0x10u
#define SGX535_VERTEX_BGRA 0x20u
#define SGX535_VERTEX_SIGNED 0x40u
#define SGX535_VERTEX_RAW 0x80u
#define SGX535_VERTEX_FIXED (SGX535_VERTEX_PACKED | SGX535_VERTEX_SHORT | SGX535_VERTEX_BGRA)
#define SGX535_VERTEX_HALF (SGX535_VERTEX_FIXED | SGX535_VERTEX_SIGNED)
#define SGX535_VERTEX_WORD32 (SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA | SGX535_VERTEX_RAW)
#define SGX535_VERTEX_WORD32_NORMALIZED SGX535_VERTEX_SHORT
/* A texture coordinate after POSITION: the first COMPONENTS (1-4) of the output at LOCATION. What
 * the program does not write is GL's default (0, 0, 0, 1). Flags or'd into LOCATION:
 * - UNWRITTEN links the output as one the program does not write.
 * - FROM_Z takes the output's z and w as the first two components (at most two, no guest): the
 *   second slot of a split pair (sgx535_fs_nir varying_component).
 * - TWIN takes the output at TWIN | T, T the index in the link's list, when the program has one
 *   (sgx535_vertex_nir_bias), else LOCATION's: a second coordinate of the same output with another
 *   bias or scale. Without FROM_Z or a guest.
 * - LARGER adds 1.0 to a point size, the default's too.
 * At POINT_SIZE (one component) the default is 1.0; the dword is the diameter in pixels, not
 * clamped. */
#define SGX535_VERTEX_POINT_SIZE 12u /* VARYING_SLOT_PSIZ */
#define SGX535_VERTEX_UNWRITTEN 0x8000u
#define SGX535_VERTEX_FROM_Z 0x4000u
#define SGX535_VERTEX_TWIN 0x2000u
#define SGX535_VERTEX_LARGER 0x1000u
#define SGX535_VERTEX_CLIP_DIST0 17u /* VARYING_SLOT_CLIP_DIST0; CLIP_DIST1 follows */
#define SGX535_VERTEX_TCS 10u
#define SGX535_VERTEX_LINK_TCS (SGX535_VERTEX_TCS + 1u) /* and a draw of points' size, the last */
struct sgx535_vertex_tc {
    uint16_t location;
    uint8_t components;
    uint8_t unclamped; /* a colour output as written (GL's clamp_vertex_color off) */
    /* A one-component output written in dword GUEST_COMPONENT (2 or 3; 0: none) in place of
     * LOCATION's (sgx535_fs_guest). */
    uint16_t guest;
    uint8_t guest_component;
};
/* CHANNEL takes GL's component CONDITION of the texel in source 0 and exists only before the link,
 * which replaces it by what the sampler's form reads. SAMPLE_COMPARE (s, t, the depth reference,
 * LOD) is a 2D shadow read, which only an expanded read makes; the link refuses it. */
#define SGX535_VERTEX_SAMPLERS 16u
enum {
    SGX535_VERTEX_CHANNEL = SGX535_VERTEX_SAMPLE_CUBE + 1,
    SGX535_VERTEX_SAMPLE_COMPARE = SGX535_VERTEX_SAMPLE_CUBE + 3,
};
/* What the texture unit returns in the texel dword (enum sgx535_fs_result's numbers). Only an
 * expanded read takes those after the first three. */
enum sgx535_vertex_texel {
    SGX535_VERTEX_TEXEL_U8X4,  /* R, G, B, A in bytes 2, 1, 0, 3 */
    SGX535_VERTEX_TEXEL_U8,    /* R in byte 0 */
    SGX535_VERTEX_TEXEL_U88,   /* R, G in bytes 0, 1 */
    SGX535_VERTEX_TEXEL_U16,   /* the low half, normalized: depth16 */
    SGX535_VERTEX_TEXEL_F32,   /* one F32: normalized depth, stored as F32 */
    SGX535_VERTEX_TEXEL_F16X4, /* two F1616 planes, R G then B A, low half first */
    SGX535_VERTEX_TEXEL_F32X4, /* four F32 planes */
    SGX535_VERTEX_TEXEL_D24S8, /* the depth in bytes 0-2 */
};
/* A coordinate's wrap in an expanded read (enum sgx535_fs_wrap): HW is the texture unit's own; USE
 * makes the others before a read through words that clamp to the edge. */
enum sgx535_vertex_wrap {
    SGX535_VERTEX_WRAP_HW,
    SGX535_VERTEX_WRAP_REPEAT,
    SGX535_VERTEX_WRAP_MIRRORED,
    SGX535_VERTEX_WRAP_BORDER,
    SGX535_VERTEX_WRAP_CLAMP, /* GL_CLAMP: the edge under nearest, half border under linear */
};
enum sgx535_vertex_target {
    SGX535_VERTEX_TARGET_2D,
    SGX535_VERTEX_TARGET_CUBE,
    SGX535_VERTEX_TARGET_3D,
};
/* A sampler's form in a draw's link. SWIZZLE: enum sgx535_fs_swizzle per GL component; a channel
 * the texel lacks reads 0.0, alpha 1.0. LOD_CUTOFF: min NEAREST_MIPMAP_* with mag LINEAR, where GL
 * magnifies up to LOD 0.5 and the unit up to 0: the link reads such an LOD as -1.0. */
struct sgx535_vertex_sampler {
    uint8_t texel;
    uint8_t swizzle[4];
    uint8_t lod_cutoff;
    /* An expanded read (docs/internals/compiler/vertex.md#expanded-reads); all zero for the unit's
     * read alone, which needs a texel of the first three classes.
     * - WRAP is per axis; LINEAR is a bilinear filter in USE.
     * - LOD: USE makes GL's lambda, as the words carry no bias or minimum.
     * - BIAS: the computed coordinate's linear map on s and t (APRON constants).
     * - DECODE: sRGB decoded in USE; TEXEL is then the storage's class.
     * - COMPARE: GL's depth compare function + 1; 0 none.
     * - LEVELS (N >= 1): USE chooses the filter and, for N > 1, the level. MIP is 0 none, 1
     *   NEAREST_MIPMAP_*, 2 LINEAR_MIPMAP_*; MIN_LINEAR and MAG_LINEAR replace LINEAR.
     * - VOLUME: a padded volume's coordinates mapped into each level's stored texels.
     * - SELECT: the fragment stage's lod_select.
     * - CUBE: enum sgx535_fs_padded, REMAP to POT_BASE; the last starts at level CUBE_FIRST. */
    uint8_t expand;
    uint8_t target;
    uint8_t wrap[3];
    uint8_t linear;
    uint8_t lod;
    uint8_t bias;
    uint8_t decode;
    uint8_t compare;
    uint8_t levels, mip, min_linear, mag_linear, volume, select;
    uint8_t cube, cube_levels, cube_first;
};
/* Whether the inputs, four PA each, fit beside P's constants on its core. */
static inline bool sgx535_vertex_nir_attributes_fit(const struct sgx535_vertex_nir_program *p)
{
    return 4u * p->input_count <= sgx_use_target[p->core].attributes[p->constant_count > 64u];
}
/* CLIP_PLANES (bit p: plane p) are the enabled GL user clip planes. Plane p's distance is component
 * p % 4 of the output CLIP_DIST0 + p / 4; one the program does not write is INVALID. More than
 * SGX535_VERTEX_OUTPUTS dwords in all is UNSUPPORTED, and so are more attributes than fit and more
 * planes than the core has sizes for (sgx_use_target.distances_sized). SAMPLERS: the forms by unit;
 * without them a program that reads a texture is UNSUPPORTED. The forms are the driver's own, so
 * only POULSBACK_SELFCHECK finds one out of range. A failed link leaves OUT intact. */
enum sgx535_vertex_status sgx535_vertex_nir_link_step(
    const struct sgx535_vertex_nir_program *, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
    enum sgx535_vertex_step step, struct sgx535_vertex_code *out);
/* All steps, for a program that has no other. */
static inline enum sgx535_vertex_status sgx535_vertex_nir_link_forms(
    const struct sgx535_vertex_nir_program *p, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
    struct sgx535_vertex_code *out)
{
    enum sgx535_vertex_status status = SGX535_VERTEX_RANGE;
    for (unsigned step = 0; status == SGX535_VERTEX_RANGE && step < SGX535_VERTEX_STEPS; step++)
        status = sgx535_vertex_nir_link_step(p, components, tc, tc_count, clip_planes, samplers,
                                             (enum sgx535_vertex_step)step, out);
    return status;
}
/* P's texture reads whose sampler form has EXPAND rewritten into OUT, which links with the same
 * forms. OUT has no TEXTURE constants of such a sampler. UNSUPPORTED when the program passes
 * SGX535_VERTEX_MAX_INSTRUCTIONS or SGX535_VERTEX_CONSTANTS; OUT is then undefined. */
enum sgx535_vertex_status
sgx535_vertex_nir_texture(const struct sgx535_vertex_nir_program *p,
                          const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
                          struct sgx535_vertex_nir_program *out);
/* The same for a program that has no room for the constants of its reads: as many CB0 dwords as
 * that takes, a vec4 at a time, are read from the draw's copy. UNSUPPORTED for one that has the
 * room or meets another limit, which this does not help. */
enum sgx535_vertex_status
sgx535_vertex_nir_texture_spill(const struct sgx535_vertex_nir_program *p,
                                const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
                                struct sgx535_vertex_nir_program *out);
/* Without sampler forms. */
static inline enum sgx535_vertex_status
sgx535_vertex_nir_link_clip(const struct sgx535_vertex_nir_program *p,
                            const uint8_t components[SGX535_VERTEX_INPUTS],
                            const struct sgx535_vertex_tc *tc, uint32_t tc_count,
                            uint8_t clip_planes, struct sgx535_vertex_code *out)
{
    return sgx535_vertex_nir_link_forms(p, components, tc, tc_count, clip_planes, NULL, out);
}
/* Without user clip planes either. */
static inline enum sgx535_vertex_status sgx535_vertex_nir_link(
    const struct sgx535_vertex_nir_program *p, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, struct sgx535_vertex_code *out)
{
    return sgx535_vertex_nir_link_clip(p, components, tc, tc_count, 0, out);
}
/* The input whose components 0 and 1 a program without branches, registers or scratch passes
 * unchanged as output LOCATION's s and t, or -1. */
int sgx535_vertex_nir_tc_input(const struct sgx535_vertex_nir_program *, uint16_t location);
/* The input whose four components such a program passes unchanged as output LOCATION's, or -1. */
int sgx535_vertex_nir_vec4_input(const struct sgx535_vertex_nir_program *, uint16_t location);
/* The input whose components 0 and 1 such a program passes unchanged as POSITION's x and y, its z
 * and w F32 literals (their bits in ZW), or -1. */
int sgx535_vertex_nir_position_input(const struct sgx535_vertex_nir_program *, uint32_t zw[2]);
/* The same for a z that is that input's component 2 or a literal and a w that is its component 3
 * (*W_INPUT) or a literal (its bits in *W), as Mesa's pass-through programs have. The other outputs
 * must be affine in the inputs, so that inputs interpolated to a point between the vertices give
 * there what the rasteriser interpolates. */
int sgx535_vertex_nir_position_passed(const struct sgx535_vertex_nir_program *, bool *w_input,
                                      uint32_t *w);
/* The input that such a program transforms into POSITION, or -1: component R is the sum over C of
 * MATRIX[R][C] times the input's component C, plus MATRIX[R][4]. Each factor is a CB0 dword
 * (SGX535_VERTEX_WORD) or an F32 literal, 0 for a term the program does not have. */
int sgx535_vertex_nir_position_matrix(const struct sgx535_vertex_nir_program *,
                                      struct sgx535_vertex_constant matrix[4][5]);
/* The inputs (bit I: input I) that clamped outputs copy. Such a program is exact at a corner
 * between the vertices only where each is the same at every vertex or within [0, 1]
 * (poulsback_vertex_rect_read). */
uint32_t sgx535_vertex_nir_clamped_inputs(const struct sgx535_vertex_nir_program *);
/* Adds the draw's bias to COMPONENTS (a mask) of the output that texture coordinate SLOT reads,
 * with SCALE after scaling its s and t. A LOCATION with SGX535_VERTEX_TWIN gets a copy of
 * ORIGINAL's output at TWIN | SLOT. False (P unchanged) for a program with branches, registers or
 * scratch, without the output or without room. */
bool sgx535_vertex_nir_bias(struct sgx535_vertex_nir_program *p,
                            const struct sgx535_vertex_nir_program *original, uint16_t location,
                            uint32_t slot, uint32_t components, bool scale);
/* Places POSITION for another viewport: x becomes x times one draw constant plus w times another,
 * and y as well. The four are SGX535_VERTEX_NARROW, or with ATTRIBUTE the components of one input
 * more, the same at every vertex. False (P unchanged) without room. */
bool sgx535_vertex_nir_narrow(struct sgx535_vertex_nir_program *p, bool attribute);
/* Adds an output at LOCATION, which P does not write, that passes the first three components of one
 * more input, the last. False when P has no room. */
bool sgx535_vertex_nir_pass(struct sgx535_vertex_nir_program *p, uint16_t location);
/* Bit k (0..7): the w of output TEX0 + k is known to be 1.0, unwritten or copied from the literal
 * or from an attribute without a fourth component. */
uint8_t sgx535_vertex_nir_tex_w_one_mask(const struct sgx535_vertex_nir_program *,
                                         const uint8_t components[SGX535_VERTEX_INPUTS],
                                         uint16_t tex0_location);
#endif
