// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_vertex.h"
#include "poulsback_context_private.h"
#include "poulsback_image.h"
#include "poulsback_metrics.h"
#include "poulsback_nir.h"
#include "poulsback_refuse.h"
#include "sgx535_vertex_pds.h"
#include "util/format/u_format.h"
#include "util/u_atomic.h"
#include "util/u_prim.h"
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VARIANTS 8u /* the fragment stage's variants read different coordinates */
/* eight layouts, and room for the two with biases that a draw can ask for before its plain one takes
 * their place */
#define REFUSED 10u
struct layout {
    bool used;
    uint8_t components[SGX535_VERTEX_INPUTS];
    uint32_t tc_count;
    uint8_t clip_planes; /* sgx535_vertex_nir_link_clip's mask */
    struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS];
    /* zero for the units the program does not read */
    struct sgx535_vertex_sampler sampler[SGX535_VERTEX_SAMPLERS];
    /* bit 4 t + c: coordinate T's component C carries a bias; bit T: it carries a scale */
    uint64_t biased;
    uint32_t scaled;
};
struct facts {
    uint32_t samplers; /* not those of expanded reads: a shader's units are its ir_facts' */
    uint32_t loop_cap;
    struct poulsback_local_area local;
    bool local_fits;
};
struct variant {
    struct layout layout;
    struct poulsback_frame_gpu_program program;
    struct sgx535_vertex_code *code; /* owned, no longer than its words */
    bool scratch, shorter;           /* linked from that program of the shader, not from IR */
    /* the program with the layout's biases or its forms' USE reads added; owned, or NULL */
    struct sgx535_vertex_nir_program *biased;
    struct facts biased_facts;
};
struct poulsback_vertex_shader {
    /* The program with arrays in the scratch area, or NULL: for a layout that the two below do not
     * link, or that this one links to a faster program (faster). */
    struct sgx535_vertex_nir_program *scratch;
    /* IR's shorter form, or the program with all arrays in the scratch area where SCRATCH has the
     * F32 ones alone there, or NULL; linked first. What it does not link IR does, as if there were
     * none; a draw's questions about the shader before the link are answered from IR. */
    struct sgx535_vertex_nir_program *shorter;
    struct facts ir_facts, scratch_facts, shorter_facts;
    struct variant variant[VARIANTS];
    unsigned next;
    unsigned last;
    /* the program last returned is from scratch or shorter: the draw's IR is that one */
    bool use_scratch, use_shorter;
    bool edge_flags;
    uint32_t flat_inputs; /* poulsback_vertex_shader_flat_inputs' */
    uint32_t shared_inputs;
    uint8_t outputs;    /* the most dwords of a vertex (poulsback_vertex_shader_limit_outputs) */
    uint64_t invariant; /* poulsback_vertex_shader_invariant's */
    int position_input; /* sgx535_vertex_nir_position_matrix's result and matrix, IR's */
    struct sgx535_vertex_constant position_matrix[4][5];
    /* the input each of IR's outputs passes whole (sgx535_vertex_nir_vec4_input), or -1 */
    int8_t passed[SGX535_VERTEX_NIR_OUTPUTS];
    char name[64];
    /* the biased or expanded IR of the program last returned, or NULL; its facts are stale while it
     * is NULL */
    const struct sgx535_vertex_nir_program *biased;
    const struct facts *biased_facts;
    /* the words of the biased program last returned; no other program has constants that read them */
    struct poulsback_vertex_bias bias;
    /* poulsback_vertex_shader_narrowed's, once asked for, and its words */
    struct poulsback_vertex_shader *narrowed;
    /* poulsback_vertex_shader_lined's, once asked for */
    struct poulsback_vertex_shader *lined;
    bool narrow_tried, line_tried;
    float narrow[4];
    /* the last REFUSED layouts that did not link, or NULL before the first: not linked again. A draw
     * asks for its biased ones first, and a mesh's draws may take turns with several. */
    struct layout *refused;
    unsigned next_refused;
    /* last: the shader is allocated to its last instruction */
    struct sgx535_vertex_nir_program ir;
};
/* P, or its smaller copy, without the room its instructions leave. */
static struct sgx535_vertex_nir_program *trimmed(struct sgx535_vertex_nir_program *p)
{
    struct sgx535_vertex_nir_program *small = realloc(p, sgx535_vertex_nir_bytes(p));
    return small ? small : p;
}

static struct poulsback_vertex_shader *trimmed_shader(struct poulsback_vertex_shader *vs)
{
    struct poulsback_vertex_shader *small = realloc(
        vs, offsetof(struct poulsback_vertex_shader, ir) + sgx535_vertex_nir_bytes(&vs->ir));
    return small ? small : vs;
}

/* The draw's constants, scratch area and memory words are numbered per program. */
static const struct sgx535_vertex_nir_program *program_ir(const struct poulsback_vertex_shader *vs)
{
    return vs->biased        ? vs->biased
           : vs->use_scratch ? vs->scratch
           : vs->use_shorter ? vs->shorter
                             : &vs->ir;
}
static const struct facts *program_facts(const struct poulsback_vertex_shader *vs)
{
    return vs->biased        ? vs->biased_facts
           : vs->use_scratch ? &vs->scratch_facts
           : vs->use_shorter ? &vs->shorter_facts
                             : &vs->ir_facts;
}

/* Unique per process: the frame writer places programs by identity. */
static uint64_t next_id(void)
{
    static uint64_t id;
    return __atomic_add_fetch(&id, 1, __ATOMIC_RELAXED);
}

static uint32_t samplers_of(const struct sgx535_vertex_nir_program *p)
{
    uint32_t units = 0;
    for (uint32_t k = 0; k < p->constant_count; k++)
        if (p->constant[k].kind == SGX535_VERTEX_TEXTURE)
            units |= 1u << (p->constant[k].value >> 2);
    return units;
}
static struct facts facts_of(const struct sgx535_vertex_nir_program *p)
{
    struct facts f = {.samplers = samplers_of(p), .local_fits = true};
    for (uint32_t k = 0; k < p->constant_count; k++) {
        if (p->constant[k].kind == SGX535_VERTEX_LOOP_CAP)
            f.loop_cap = p->constant[k].value;
        if (p->constant[k].kind == SGX535_VERTEX_LOCAL && f.local_fits &&
            !poulsback_local_area_add(&f.local, p->core, k, p->constant[k].value))
            f.local_fits = false;
    }
    return f;
}

/* Whether every draw of one uniform buffer has the same constant block. */
static bool uniform_constants(const struct sgx535_vertex_nir_program *p)
{
    for (uint32_t k = 0; k < p->constant_count; k++) {
        const uint32_t kind = p->constant[k].kind;
        if (kind != SGX535_VERTEX_RESERVED && kind != SGX535_VERTEX_WORD &&
            kind != SGX535_VERTEX_LITERAL && kind != SGX535_VERTEX_INTEGER)
            return false;
    }
    return true;
}
/* Whether P reads IR's inputs and units: the draw captured IR's, so another unit would reach the TA
 * unheld. */
static bool same_reads(const struct sgx535_vertex_nir_program *p,
                       const struct sgx535_vertex_nir_program *ir)
{
    return p->input_count == ir->input_count &&
           !memcmp(p->input_components, ir->input_components, sizeof(ir->input_components)) &&
           samplers_of(p) == samplers_of(ir);
}
static bool in_scratch(const struct sgx535_vertex_nir_program *p)
{
    for (uint32_t k = 0; k < p->constant_count; k++)
        if (p->constant[k].kind == SGX535_VERTEX_LOCAL)
            return true;
    return false;
}
/* The program of NIR with ARRAYS in scratch for the draws of its program IR
 * (docs/internals/compiler/vertex.md#vertex-programs), or NULL. */
static struct sgx535_vertex_nir_program *scratch_program(const struct nir_shader *nir,
                                                         enum sgx535_vertex_scratch arrays,
                                                         const struct sgx535_vertex_nir_program *ir)
{
    struct sgx535_vertex_nir_program *scratch = malloc(sizeof(*scratch));
    if (scratch &&
        sgx535_nir_vertex_ir_scratch(ir->core, nir, arrays, scratch) == SGX535_VERTEX_OK &&
        same_reads(scratch, ir))
        return trimmed(scratch);
    free(scratch);
    return NULL;
}
/* Every texture read by the unit alone, from RGBA8. */
static const struct sgx535_vertex_sampler no_forms[SGX535_VERTEX_SAMPLERS];

/* Whether P, the only program of NIR, links with the varyings of its draws. Mesa's link leaves a
 * shader followed by a fragment shader only the components that one reads, which its draws ask
 * for; of another shader (separable, or before fixed-function fragments) nothing is known. The
 * back colours are read in two-sided draws alone. Every form is the shortest a draw may have: no
 * colour clamped, any element width, and texture reads by the unit alone (a draw whose sampler
 * takes more code may still not link). LAST: the last of the link's steps that counts. */
static bool links_varyings(const struct nir_shader *nir, const struct sgx535_vertex_nir_program *p,
                           enum sgx535_vertex_step last)
{
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    struct sgx535_vertex_code *code;
    uint32_t n = 0;
    bool range = true;
    if (nir->info.next_stage != MESA_SHADER_FRAGMENT)
        return true;
    for (uint32_t i = 0; i < p->output_count && n < SGX535_VERTEX_TCS; i++) {
        const struct sgx535_vertex_nir_output *o = &p->output[i];
        const bool varying =
            o->location == VARYING_SLOT_COL0 || o->location == VARYING_SLOT_COL1 ||
            o->location == VARYING_SLOT_FOGC ||
            (o->location >= VARYING_SLOT_TEX0 && o->location <= VARYING_SLOT_TEX7) ||
            o->location >= VARYING_SLOT_VAR0;
        if (varying && (o->written & 0xfu))
            tc[n++] =
                (struct sgx535_vertex_tc){.location = o->location,
                                          .components = (uint8_t)util_last_bit(o->written & 0xfu),
                                          .unclamped = 1};
    }
    code = malloc(sizeof(*code));
    for (uint8_t width = 4; code && range && width >= 1u; width--) {
        memset(components, width, sizeof(components));
        for (unsigned step = 0; range && step <= last; step++)
            range = sgx535_vertex_nir_link_step(p, components, tc, n, 0, no_forms,
                                                (enum sgx535_vertex_step)step,
                                                code) == SGX535_VERTEX_RANGE;
    }
    range = range && code;
    free(code);
    return !range;
}
/* Whether P is shorter than IR for the same draws, with a loop cap no lower. */
static bool shorter(const struct sgx535_vertex_nir_program *p,
                    const struct sgx535_vertex_nir_program *ir)
{
    return p->count < ir->count && facts_of(p).loop_cap <= facts_of(ir).loop_cap;
}
/* A shorter program than IR for the same draws, its loops' cap no lower, or when IR is REFUSED any
 * that links; NULL without one. */
static struct sgx535_vertex_nir_program *shorter_program(const struct nir_shader *nir,
                                                         const struct sgx535_vertex_nir_program *ir,
                                                         bool refused)
{
    struct sgx535_vertex_nir_program *made[2] = {NULL, NULL}, *kept = NULL;
    enum sgx535_vertex_status status[2];
    if (!ir->all_selects && !ir->unused_strides)
        return NULL;
    /* without scratch, then with it; for a refused IR both again with each later step of the link
     * up to STEP_LONG, which STEP_UNPACK repeats here. That needs another compile only for tables
     * that did not link fetched. */
    for (unsigned n = 0; !kept && n < (refused          ? 2u * SGX535_VERTEX_STEP_UNPACK
                                       : in_scratch(ir) ? 2u
                                                        : 1u);
         n++) {
        const unsigned scratch = n & 1u;
        const enum sgx535_vertex_step step = (enum sgx535_vertex_step)(n / 2u);
        struct sgx535_vertex_nir_program *p = made[scratch];
        if (!step)
            p = made[scratch] = malloc(sizeof(*p));
        if (!p)
            continue;
        if (!step || p->tables_unlinked)
            status[scratch] = sgx535_nir_vertex_ir_shorter(nir, ir, scratch, step, p);
        if (status[scratch] == SGX535_VERTEX_OK &&
            (refused ? links_varyings(nir, p, step) : shorter(p, ir) && same_reads(p, ir)))
            kept = p;
    }
    for (unsigned n = 0; n < 2u; n++)
        if (made[n] != kept)
            free(made[n]);
    return kept ? trimmed(kept) : NULL;
}
static const char no_link[] = "its instructions or temporaries do not fit one link";

/* The last program of NIR that a compile makes, into P, which holds the refused first one: with all
 * its arrays in the scratch area, the F32 ones, or none. False: none links, and *REFUSAL says why:
 * its size when one of them compiles. */
static bool last_program(const struct nir_shader *nir, struct sgx535_vertex_nir_program *p,
                         const char **refusal)
{
    bool compiled = false;
    for (unsigned scratch = SGX535_VERTEX_SCRATCH_ALL + 1u; scratch-- > 0;)
        if (sgx535_nir_vertex_ir_last(p->core, nir, (enum sgx535_vertex_scratch)scratch, p) ==
            SGX535_VERTEX_OK) {
            if (links_varyings(nir, p, SGX535_VERTEX_STEP_LONG))
                return true;
            compiled = true;
        }
    *refusal = compiled || !p->refusal ? no_link : p->refusal;
    return false;
}

void poulsback_program_name(char *name, size_t size, const char *stage,
                            const struct nir_shader *nir)
{
    const uint8_t *h = nir->info.source_blake3;
    snprintf(name, size, "%s program %.16s (source %02x%02x%02x%02x)", stage,
             nir->info.name ? nir->info.name : "", h[0], h[1], h[2], h[3]);
}

struct poulsback_vertex_shader *poulsback_vertex_shader_create(enum sgx_use_core core,
                                                               const struct nir_shader *nir,
                                                               const char **refusal)
{
    struct poulsback_vertex_shader *vs = calloc(1, sizeof(*vs));
    *refusal = NULL;
    if (!vs) {
        *refusal = "memory";
        return NULL;
    }
    const bool refused = sgx535_nir_vertex_ir(core, nir, &vs->ir) != SGX535_VERTEX_OK;
    vs->shorter = shorter_program(nir, &vs->ir, refused);
    if (refused && !vs->shorter && !last_program(nir, &vs->ir, refusal)) {
        free(vs);
        return NULL;
    }
    if (!refused)
        vs->scratch =
            in_scratch(&vs->ir) ? NULL : scratch_program(nir, SGX535_VERTEX_SCRATCH_F32, &vs->ir);
    else if (vs->shorter) { /* its scratch program was refused too */
        memcpy(&vs->ir, vs->shorter, sgx535_vertex_nir_bytes(vs->shorter));
        free(vs->shorter);
        vs->shorter = NULL;
    }
    /* All its arrays in scratch, beside the F32 ones' program only where it has fewer IR
     * instructions than IR: it may not link what that one does. */
    if (!vs->shorter || !vs->scratch) {
        struct sgx535_vertex_nir_program *all =
            scratch_program(nir, SGX535_VERTEX_SCRATCH_ALL, &vs->ir);
        if (!vs->scratch)
            vs->scratch = all;
        else if (all && !vs->shorter && shorter(all, &vs->ir))
            vs->shorter = all;
        else
            free(all);
    }
    vs->ir_facts = facts_of(&vs->ir);
    if (vs->shorter)
        vs->shorter_facts = facts_of(vs->shorter);
    if (vs->scratch)
        vs->scratch_facts = facts_of(vs->scratch);
    vs->outputs = SGX535_VERTEX_OUTPUTS;
    vs->edge_flags = !!(nir->info.inputs_read & VERT_BIT_EDGEFLAG);
    vs->position_input = sgx535_vertex_nir_position_matrix(&vs->ir, vs->position_matrix);
    for (uint32_t i = 0; i < vs->ir.output_count; i++) {
        const struct sgx535_vertex_nir_output *o = &vs->ir.output[i];
        if (o->location < 64u && o->written && !(o->written & ~o->invariant))
            vs->invariant |= UINT64_C(1) << o->location;
        vs->passed[i] = (int8_t)sgx535_vertex_nir_vec4_input(&vs->ir, o->location);
    }
    poulsback_program_name(vs->name, sizeof(vs->name), "vertex", nir);
    vs->shared_inputs =
        vs->ir.colour_inputs & vs->ir.other_inputs & u_bit_consecutive(0, vs->ir.input_count);
    vs->flat_inputs = vs->ir.colour_inputs & ~vs->ir.other_inputs;
    return trimmed_shader(vs);
}
struct poulsback_vertex_shader *
poulsback_vertex_shader_create_split(const struct nir_shader *nir,
                                     const struct poulsback_vertex_shader *vs)
{
    const uint32_t shared = poulsback_vertex_shader_shared_inputs(vs), first = vs->ir.input_count;
    const uint32_t copies = (uint32_t)util_bitcount(shared);
    if (first + copies > SGX535_VERTEX_INPUTS)
        return NULL;
    nir_shader *s = poulsback_nir_split_colours(nir, shared, first);
    const char *refusal;
    struct poulsback_vertex_shader *split =
        s ? poulsback_vertex_shader_create(vs->ir.core, s, &refusal) : NULL;
    ralloc_free(s);
    if (split) {
        /* set, not found: a branch in either body counts for every output of the IR */
        split->flat_inputs = (vs->ir.colour_inputs & ~shared) | u_bit_consecutive(first, copies);
        split->shared_inputs = 0;
        split->outputs = vs->outputs;
        split->position_input = -1; /* no bounds: what it draws is known to need it */
    }
    return split;
}

/* P for a narrower viewport, or passing one more input to PASS; false without room. */
static bool change_ir(struct sgx535_vertex_nir_program *p, uint16_t pass, bool attribute)
{
    return pass ? sgx535_vertex_nir_pass(p, pass) : sgx535_vertex_nir_narrow(p, attribute);
}
/* A changed copy of the program P; NULL without P or room. */
static struct sgx535_vertex_nir_program *changed_ir(const struct sgx535_vertex_nir_program *p,
                                                    uint16_t pass, bool attribute)
{
    struct sgx535_vertex_nir_program *changed = p ? malloc(sizeof(*p)) : NULL;
    if (changed) {
        memcpy(changed, p, sgx535_vertex_nir_bytes(p));
        if (change_ir(changed, pass, attribute))
            return trimmed(changed);
    }
    free(changed);
    return NULL;
}
static struct poulsback_vertex_shader *changed_shader(const struct poulsback_vertex_shader *vs,
                                                      uint16_t pass)
{
    const bool attribute = vs->ir.constant_count + 4u > SGX535_VERTEX_CONSTANTS;
    struct poulsback_vertex_shader *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    memcpy(&n->ir, &vs->ir, sgx535_vertex_nir_bytes(&vs->ir));
    n->ir_facts = vs->ir_facts;
    n->scratch = changed_ir(vs->scratch, pass, attribute);
    n->scratch_facts = vs->scratch_facts;
    n->shorter = changed_ir(vs->shorter, pass, attribute);
    n->shorter_facts = vs->shorter_facts;
    memcpy(n->passed, vs->passed, sizeof(n->passed));
    memcpy(n->name, vs->name, sizeof(n->name));
    n->edge_flags = vs->edge_flags;
    n->outputs = vs->outputs;
    n->flat_inputs = vs->flat_inputs;
    n->invariant = vs->invariant;
    n->position_input = -1; /* no bounds: a narrowed one's matrix is not VS's */
    if (!change_ir(&n->ir, pass, attribute)) {
        poulsback_vertex_shader_destroy(n);
        return NULL;
    }
    return trimmed_shader(n);
}
struct poulsback_vertex_shader *poulsback_vertex_shader_narrowed(struct poulsback_vertex_shader *vs,
                                                                 const float words[4])
{
    if (!vs->narrow_tried) {
        vs->narrow_tried = true;
        vs->narrowed = changed_shader(vs, 0);
    }
    if (vs->narrowed)
        memcpy(vs->narrowed->narrow, words, sizeof(vs->narrowed->narrow));
    return vs->narrowed;
}
struct poulsback_vertex_shader *poulsback_vertex_shader_lined(struct poulsback_vertex_shader *vs)
{
    if (!vs->line_tried) {
        vs->line_tried = true;
        vs->lined = changed_shader(vs, POULSBACK_LINE_PATTERN);
        if (vs->lined) /* PASSED has one for each output */
            vs->lined->passed[vs->lined->ir.output_count - 1u] = -1;
    }
    return vs->lined;
}

void poulsback_vertex_shader_limit_outputs(struct poulsback_vertex_shader *vs, uint32_t outputs)
{
    assert(outputs <= SGX535_VERTEX_OUTPUTS);
    vs->outputs = (uint8_t)outputs;
}

bool poulsback_vertex_shader_edge_flags(const struct poulsback_vertex_shader *vs)
{
    return vs->edge_flags;
}

/* Only a direct scalar input is available to the CPU index writer. */
int poulsback_vertex_shader_edge_input(const struct poulsback_vertex_shader *vs)
{
    if (!vs || !vs->edge_flags)
        return -1;
    for (uint32_t i = 0; i < vs->ir.output_count; ++i) {
        const struct sgx535_vertex_nir_output *o = &vs->ir.output[i];
        const struct sgx535_vertex_source src = o->source[0];
        if (o->location == VARYING_SLOT_EDGE && (o->written & 1u) &&
            src.kind == SGX535_VERTEX_ATTRIBUTE && !src.negate && !src.absolute &&
            !(src.index & 3u))
            return (int)(src.index / 4u);
    }
    return -1;
}

void poulsback_vertex_shader_destroy(struct poulsback_vertex_shader *vs)
{
    if (vs) {
        poulsback_vertex_shader_destroy(vs->narrowed);
        poulsback_vertex_shader_destroy(vs->lined);
        free(vs->scratch);
        free(vs->shorter);
        for (unsigned i = 0; i < VARIANTS; i++) {
            free(vs->variant[i].biased);
            free(vs->variant[i].code);
        }
        free(vs->refused);
    }
    free(vs);
}

int poulsback_vertex_shader_tc_input(const struct poulsback_vertex_shader *vs, uint16_t location)
{
    return sgx535_vertex_nir_tc_input(&vs->ir, location);
}
/* The IR's masks: the shader's other programs compute the same values from the same NIR. */
uint64_t poulsback_vertex_shader_invariant(const struct poulsback_vertex_shader *vs)
{
    return vs ? vs->invariant : 0;
}
uint64_t poulsback_vertex_shader_passed(const struct poulsback_vertex_shader *vs, uint32_t inputs)
{
    uint64_t mask = 0;
    for (uint32_t i = 0; vs && inputs && i < vs->ir.output_count; ++i)
        if (vs->ir.output[i].location < 64u && vs->passed[i] >= 0 && (inputs >> vs->passed[i] & 1u))
            mask |= UINT64_C(1) << vs->ir.output[i].location;
    return mask;
}
int poulsback_vertex_shader_position_input(const struct poulsback_vertex_shader *vs, float zw[2])
{
    uint32_t bits[2];
    const int input = sgx535_vertex_nir_position_input(&vs->ir, bits);
    memcpy(zw, bits, sizeof(bits));
    return input;
}

int poulsback_vertex_shader_position_matrix(const struct poulsback_vertex_shader *vs,
                                            const void *cb0, uint32_t bytes, float m[4][5])
{
    const struct sgx535_vertex_constant *from = vs->position_matrix[0];
    for (float *to = m[0]; vs->position_input >= 0 && to < m[4]; to++, from++) {
        if (from->kind != SGX535_VERTEX_WORD)
            memcpy(to, &from->value, 4);
        else if (from->value < bytes / 4u)
            memcpy(to, (const uint8_t *)cb0 + 4u * from->value, 4);
        else
            return -1;
    }
    return vs->position_input;
}

int poulsback_vertex_shader_position_passed(const struct poulsback_vertex_shader *vs, float *w,
                                            uint32_t *clamped, uint32_t *colour)
{
    bool w_input = false;
    uint32_t bits = 0;
    const int input = sgx535_vertex_nir_position_passed(&vs->ir, &w_input, &bits);
    *clamped = sgx535_vertex_nir_clamped_inputs(&vs->ir);
    *colour = vs->ir.colour_inputs;
    memcpy(w, &bits, sizeof(bits));
    if (w_input)
        *w = 0.0f;
    else if (!(*w > 0.0f))
        return -1; /* a literal w of 0 or less: nothing a rectangle draws (0 means the input's) */
    return input;
}

/* BIAS's components: bit 4 T + C for component C of coordinate T. */
static uint64_t bias_mask(const struct poulsback_vertex_bias *bias)
{
    uint64_t mask = 0;
    uint32_t any = 0;
    for (uint32_t t = 0; t < SGX535_VERTEX_TCS; t++)
        any |= bias->word[t][0] | bias->word[t][1] | bias->word[t][2] | bias->word[t][3];
    if (!any)
        return 0;
    for (uint32_t t = 0; t < SGX535_VERTEX_TCS; t++)
        for (uint32_t c = 0; c < 4u; c++)
            mask |= (uint64_t)(bias->word[t][c] != 0) << (4u * t + c);
    return mask;
}

/* A copy of IR with the draw's bias on the components of MASK and its scale on the coordinates of
 * SCALED, each on an output of its own; or NULL. */
static struct sgx535_vertex_nir_program *biased_ir(const struct sgx535_vertex_nir_program *ir,
                                                   const struct sgx535_vertex_tc *tc,
                                                   uint32_t tc_count, uint64_t mask,
                                                   uint32_t scaled)
{
    struct sgx535_vertex_nir_program *p = malloc(sizeof(*p));
    if (!p)
        return NULL;
    memcpy(p, ir, sgx535_vertex_nir_bytes(ir));
    for (uint32_t t = 0; t < tc_count; t++) {
        const uint32_t words = (uint32_t)(mask >> 4u * t & 15u);
        if ((words || (scaled >> t & 1u) || (tc[t].location & SGX535_VERTEX_TWIN)) &&
            !sgx535_vertex_nir_bias(p, ir, tc[t].location & ~SGX535_VERTEX_FROM_Z, t, words,
                                    scaled >> t & 1u)) {
            free(p);
            return NULL;
        }
    }
    return p;
}

bool poulsback_vertex_forms_expand(const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS])
{
    for (uint32_t u = 0; forms && u < SGX535_VERTEX_SAMPLERS; u++)
        if (forms[u].expand)
            return true;
    return false;
}

/* A copy of P with the reads that FORMS expand made in USE, with SPILL also uniforms read from the
 * draw's copy to make room for their constants; NULL: no memory, or past the program's limits. */
static struct sgx535_vertex_nir_program *
expanded_ir(const struct sgx535_vertex_nir_program *p,
            const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS], bool spill)
{
    struct sgx535_vertex_nir_program *x = malloc(sizeof(*x));
    if (x && (spill ? sgx535_vertex_nir_texture_spill(p, forms, x)
                    : sgx535_vertex_nir_texture(p, forms, x)) == SGX535_VERTEX_OK)
        return x;
    free(x);
    return NULL;
}

uint32_t poulsback_vertex_shader_inputs(const struct poulsback_vertex_shader *vs)
{
    return vs->ir.input_count;
}
uint32_t poulsback_vertex_shader_flat_inputs(const struct poulsback_vertex_shader *vs)
{
    return vs->flat_inputs;
}
uint32_t poulsback_vertex_shader_shared_inputs(const struct poulsback_vertex_shader *vs)
{
    return vs->shared_inputs;
}
uint8_t poulsback_vertex_shader_tex_w_one_mask(const struct poulsback_vertex_shader *vs,
                                               const uint8_t components[SGX535_VERTEX_INPUTS])
{
    _Static_assert(VARYING_SLOT_TEX7 == VARYING_SLOT_TEX0 + 7,
                   "VARYING_SLOT_TEX0..TEX7 must be contiguous");
    return vs ? sgx535_vertex_nir_tex_w_one_mask(&vs->ir, components, VARYING_SLOT_TEX0) : 0;
}

static bool same_layout(const struct layout *l, const uint8_t components[SGX535_VERTEX_INPUTS],
                        const struct sgx535_vertex_tc *tc, uint32_t n, uint8_t clip_planes,
                        const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
                        uint64_t biased, uint32_t scaled)
{
    if (!l->used || l->tc_count != n || l->clip_planes != clip_planes || l->biased != biased ||
        l->scaled != scaled || memcmp(l->components, components, SGX535_VERTEX_INPUTS) ||
        memcmp(l->sampler, forms, sizeof(l->sampler)))
        return false;
    for (uint32_t t = 0; t < n; t++)
        if (l->tc[t].location != tc[t].location || l->tc[t].components != tc[t].components ||
            l->tc[t].unclamped != tc[t].unclamped || l->tc[t].guest != tc[t].guest ||
            l->tc[t].guest_component != tc[t].guest_component)
            return false;
    return true;
}

uint32_t poulsback_vertex_shader_samplers(const struct poulsback_vertex_shader *vs)
{
    return vs->ir_facts.samplers;
}

_Static_assert(SGX535_VERTEX_SAMPLERS == SGX535_FS_MAX_SAMPLERS,
               "a vertex unit is captured into the fragment capture's per-unit arrays");
/* the texel classes are the fragment results, and the wraps the fragment stage's: each pair of
 * enums is sequential, so its first and last members settle it */
_Static_assert((int)SGX535_VERTEX_TEXEL_U8X4 == (int)SGX535_FS_RESULT_U8X4 &&
                   (int)SGX535_VERTEX_TEXEL_D24S8 == (int)SGX535_FS_RESULT_D24S8 &&
                   (int)SGX535_VERTEX_WRAP_HW == (int)SGX535_FS_WRAP_HW &&
                   (int)SGX535_VERTEX_WRAP_CLAMP == (int)SGX535_FS_WRAP_CLAMP,
               "a vertex form takes the fragment capture's texel class and wraps as they are");
void poulsback_vertex_forms(uint32_t samplers, const struct poulsback_fragment_texture *t,
                            struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS])
{
    memset(forms, 0, SGX535_VERTEX_SAMPLERS * sizeof(*forms));
    for (uint32_t u = 0; u < SGX535_VERTEX_SAMPLERS; u++)
        if (samplers >> u & 1u) {
            const struct sgx535_fs_sampler *f = &t[u].form;
            struct sgx535_vertex_sampler *v = &forms[u];
            /* an sRGB view: its storage's class, decoded in USE (never the unit's gamma read) */
            v->decode = f->result == SGX535_FS_RESULT_U16X4;
            v->texel = v->decode ? f->storage : f->result;
            memcpy(v->swizzle, f->swizzle, sizeof(v->swizzle));
            v->lod_cutoff = t[u].lod_cutoff;
            v->target = t[u].vertex_target;
            memcpy(v->wrap, f->wrap, sizeof(v->wrap));
            v->linear = v->decode ? f->decode_linear : f->linear;
            v->bias = f->apron == SGX535_FS_APRON_BIAS;
            v->lod = t[u].lod_use;
            v->compare = f->compare;
            if (f->padded_volume == SGX535_FS_VOLUME_MIP) {
                v->levels = f->volume_levels;
                v->mip = f->volume_filter & SGX535_FS_VOLUME_FILTER_MIP_LINEAR ? 2u : 1u;
                v->min_linear = !!(f->volume_filter & SGX535_FS_VOLUME_FILTER_MIN_LINEAR);
                v->mag_linear = !!(f->volume_filter & SGX535_FS_VOLUME_FILTER_MAG_LINEAR);
            } else if (f->padded_volume) {
                v->levels = 1;
                v->min_linear = f->padded_volume == SGX535_FS_VOLUME_ALIKE
                                    ? f->linear
                                    : f->padded_volume == SGX535_FS_VOLUME_MIN_LINEAR;
                v->mag_linear = f->padded_volume == SGX535_FS_VOLUME_ALIKE
                                    ? f->linear
                                    : f->padded_volume == SGX535_FS_VOLUME_MAG_LINEAR;
            } else if (t[u].vertex_levels) {
                v->levels = f->stride_levels;
                v->mip = t[u].vertex_mip;
                v->min_linear = t[u].vertex_min_linear;
                v->mag_linear = t[u].vertex_mag_linear;
            } else if (f->depth_levels) {
                v->levels = f->depth_levels;
                v->mip = f->depth_mip;
                v->min_linear = f->depth_min_linear;
                v->mag_linear = f->depth_mag_linear;
            } else if (f->stride_levels) {
                v->levels = f->stride_levels;
                v->mip = f->stride_mip_linear ? 2u : 1u;
                v->min_linear = v->mag_linear = f->stride_spatial_linear;
            }
            if (v->levels) /* (its filters are MIN_LINEAR and MAG_LINEAR) */
                v->linear = 0;
            v->volume = f->padded_volume != SGX535_FS_VOLUME_NONE;
            v->select = f->lod_select;
            /* a POT cube's map starts at its base level */
            v->cube = f->padded_cube;
            v->cube_levels = f->padded_levels;
            v->cube_first = f->padded_first;
            if (f->padded_cube == SGX535_FS_PADDED_CHAIN)
                v->mip = 1;
            else if (f->padded_cube == SGX535_FS_PADDED_POT_BASE)
                v->mip = f->padded_levels > f->padded_first + 1u;
            v->expand = v->texel > SGX535_VERTEX_TEXEL_U88 || v->wrap[0] || v->wrap[1] ||
                        v->wrap[2] || v->linear || v->bias || v->lod || v->decode || v->compare ||
                        v->levels || v->select || v->cube;
        }
}

/* Words of a coordinate packed into an output's z and w (SGX535_VERTEX_FROM_Z) move to that
 * output's components. */
static const struct poulsback_vertex_bias *output_bias(const struct poulsback_vertex_bias *bias,
                                                       const struct sgx535_vertex_tc *tc,
                                                       uint32_t tc_count,
                                                       struct poulsback_vertex_bias *out)
{
    const struct poulsback_vertex_bias *given = bias;
    for (uint32_t t = 0; t < tc_count; t++)
        if (tc[t].location & SGX535_VERTEX_FROM_Z) {
            if (bias == given) {
                *out = *given;
                bias = out;
            }
            for (uint32_t c = 0; c < 4u; c++)
                out->word[t][c] = c < 2u ? 0u : given->word[t][c - 2u];
        }
    return bias;
}

static enum sgx535_vertex_status
layout_link(const struct sgx535_vertex_nir_program *p,
            const uint8_t components[SGX535_VERTEX_INPUTS], const struct sgx535_vertex_tc *tc,
            uint32_t tc_count, uint8_t clip_planes,
            const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
            enum sgx535_vertex_step step, struct sgx535_vertex_code *out)
{
    poulsback_metrics_compiled(POULSBACK_METRICS_VS_LINK);
    return sgx535_vertex_nir_link_step(p, components, tc, tc_count, clip_planes, forms, step, out);
}
/* Links P for L into OUT, with L's biases and the USE reads of FORMS in a copy of it, *DERIVED
 * (NULL without either). STEP as in sgx535_vertex_nir_link_step, SPILL as in expanded_ir. RANGE
 * comes from the link alone: a copy that cannot be made is UNSUPPORTED. */
static enum sgx535_vertex_status
link_program(const struct sgx535_vertex_nir_program *p, const struct layout *l,
             const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS], bool spill,
             enum sgx535_vertex_step step, struct sgx535_vertex_nir_program **derived,
             struct sgx535_vertex_code *out)
{
    struct sgx535_vertex_nir_program *biased = NULL;
    if (l->biased || l->scaled) {
        biased = biased_ir(p, l->tc, l->tc_count, l->biased, l->scaled);
        if (!biased)
            return SGX535_VERTEX_UNSUPPORTED;
    }
    *derived = biased;
    if (poulsback_vertex_forms_expand(forms)) {
        *derived = expanded_ir(biased ? biased : p, forms, spill);
        free(biased);
        if (!*derived)
            return SGX535_VERTEX_UNSUPPORTED;
    }
    const enum sgx535_vertex_status status =
        layout_link(*derived ? *derived : p, l->components, l->tc, l->tc_count, l->clip_planes,
                    forms, step, out);
    if (status != SGX535_VERTEX_OK) {
        free(*derived);
        *derived = NULL;
    }
    return status;
}
/* What CODE takes, in ordinary instructions. A loop left in it runs four rounds or more: shorter
 * ones are unrolled. */
static uint32_t duration(const struct sgx535_vertex_code *code)
{
    return code->weight + 3u * code->loop_weight;
}
/* P, linked for layout L over CODE, the first step's link of another program: true where it takes
 * less time and a round of its loops no more. IR counts do not tell: an access to scratch memory is
 * several instructions, which wait. */
static bool faster(const struct sgx535_vertex_nir_program *p, const struct layout *l,
                   const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS], bool spill,
                   struct sgx535_vertex_nir_program **derived, struct sgx535_vertex_code *code)
{
    struct sgx535_vertex_nir_program *other = NULL;
    struct sgx535_vertex_code *made = malloc(sizeof(*made));
    if (!made)
        return false;
    const bool taken = link_program(p, l, forms, spill, SGX535_VERTEX_STEP_ORDINARY, &other,
                                    made) == SGX535_VERTEX_OK &&
                       duration(made) < duration(code) && made->loop_weight <= code->loop_weight;
    if (taken) {
        memcpy(code, made, sgx535_vertex_code_bytes(made));
        free(*derived);
        *derived = other;
    } else
        free(other);
    free(made);
    return taken;
}
const char *poulsback_vertex_shader_trial(struct poulsback_vertex_shader *vs)
{
    uint8_t components[SGX535_VERTEX_INPUTS];
    struct sgx535_vertex_code *code;
    const char *reason = NULL;
    if (vs->ir_facts.samplers)
        return NULL;
    code = malloc(sizeof(*code));
    if (!code)
        return NULL;
    /* A narrower element reads constants the link folds, so it can link where vec4 does not: every
     * width is tried, and each later step of the link after them. Only RANGE under all of them is a
     * verdict. No width is packed, for which STEP_UNPACK would repeat the step before it. */
    reason = no_link;
    for (unsigned n = 0; reason && n < 4u * SGX535_VERTEX_STEP_UNPACK; n++) {
        const enum sgx535_vertex_step step = (enum sgx535_vertex_step)(n / 4u);
        memset(components, 4 - (int)(n & 3u), sizeof(components));
        if (layout_link(&vs->ir, components, NULL, 0, 0, NULL, step, code) != SGX535_VERTEX_RANGE ||
            (vs->shorter && layout_link(vs->shorter, components, NULL, 0, 0, NULL, step, code) !=
                                SGX535_VERTEX_RANGE) ||
            (vs->scratch && layout_link(vs->scratch, components, NULL, 0, 0, NULL, step, code) !=
                                SGX535_VERTEX_RANGE))
            reason = NULL;
    }
    free(code);
    return reason;
}
/* The components of the SCALED coordinates: one is two MADs whatever its words, so all of them are
 * one layout. */
static uint64_t scaled_mask(const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint32_t scaled)
{
    uint64_t mask = 0;
    for (uint32_t t = 0; t < tc_count; t++)
        if (scaled >> t & 1u && !(tc[t].location & (SGX535_VERTEX_TWIN | SGX535_VERTEX_FROM_Z)))
            mask |= UINT64_C(3) << 4u * t;
    return mask;
}
/* Whether L is known not to link: by its own entry, or by that of the same layout without L's biases,
 * which only add to a program. PLAIN: the BIASED of that one. */
static bool refused_layout(const struct poulsback_vertex_shader *vs, const struct layout *l,
                           uint64_t plain)
{
    for (unsigned i = 0; vs->refused && i < REFUSED; i++) {
        const uint64_t biased = vs->refused[i].biased;
        if ((biased == l->biased || biased == plain) &&
            same_layout(&vs->refused[i], l->components, l->tc, l->tc_count, l->clip_planes,
                        l->sampler, biased, l->scaled))
            return true;
    }
    return false;
}
/* Notes that L does not link. One without biases (PLAIN as above) takes the place of all those of the
 * same layout with some, which the draw asked for before it: a layout keeps one entry. */
static void refuse_layout(struct poulsback_vertex_shader *vs, const struct layout *l,
                          uint64_t plain)
{
    struct layout *entry = NULL;
    if (!vs->refused)
        vs->refused = calloc(REFUSED, sizeof(*vs->refused));
    if (!vs->refused)
        return;
    for (unsigned i = 0; i < REFUSED; i++) {
        struct layout *old = &vs->refused[i];
        if ((l->biased == plain || l->biased == old->biased) &&
            same_layout(old, l->components, l->tc, l->tc_count, l->clip_planes, l->sampler,
                        old->biased, l->scaled))
            old->used = false;
        if (!entry && !old->used)
            entry = &vs->refused[i];
    }
    if (!entry) {
        entry = &vs->refused[vs->next_refused];
        vs->next_refused = (vs->next_refused + 1u) % REFUSED;
    }
    *entry = *l;
}
const struct poulsback_frame_gpu_program *poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *vs, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t tc_count, uint8_t clip_planes,
    const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *bias)
{
    struct variant *v;
    const struct sgx535_vertex_sampler *key = forms ? forms : no_forms;
    struct layout layout = {.used = true, .tc_count = tc_count, .clip_planes = clip_planes};
    /* A layout the ones before do not link takes the next. The link's later steps come after all of
     * them: they would take the trees' program before the scratch one
     * (docs/internals/compiler/vertex.md#scratch-arrays). */
    const struct sgx535_vertex_nir_program *const programs[] = {vs->shorter, &vs->ir, vs->scratch};
    struct sgx535_vertex_nir_program *biased = NULL;
    struct poulsback_vertex_bias aligned;
    unsigned from = 0;
    if (tc_count > SGX535_VERTEX_LINK_TCS)
        return NULL;
    /* the layout keys on which coordinates carry a bias; the words are the draw's constants */
    uint64_t mask = 0;
    uint32_t scaled = 0;
    if (bias) {
        bias = output_bias(bias, tc, tc_count, &aligned);
        mask = bias_mask(bias);
        scaled = bias->scaled;
        mask |= scaled_mask(tc, tc_count, scaled);
    }
    for (unsigned n = 0, i = vs->last; n < VARIANTS; n++, i = (i + 1u) % VARIANTS)
        if (same_layout(&vs->variant[i].layout, components, tc, tc_count, clip_planes, key, mask,
                        scaled)) {
            vs->use_scratch = vs->variant[i].scratch;
            vs->use_shorter = vs->variant[i].shorter;
            vs->biased = vs->variant[i].biased;
            vs->biased_facts = &vs->variant[i].biased_facts;
            if (mask || scaled)
                vs->bias = *bias;
            vs->last = i;
            return &vs->variant[i].program;
        }
    memcpy(layout.components, components, SGX535_VERTEX_INPUTS);
    memcpy(layout.sampler, key, sizeof(layout.sampler));
    layout.biased = mask;
    layout.scaled = scaled;
    uint32_t outputs = 4u + (uint32_t)util_bitcount(clip_planes);
    bool other = mask || scaled; /* the draw has a plainer layout to take */
    for (uint32_t t = 0; t < tc_count; t++) {
        layout.tc[t] = tc[t];
        outputs += tc[t].components;
        other |= (tc[t].location & SGX535_VERTEX_TWIN) != 0;
    }
    const uint64_t plain = scaled_mask(tc, tc_count, scaled);
    if (refused_layout(vs, &layout, plain))
        return NULL;
    /* A failed link leaves the slot's variant as it was. */
    v = &vs->variant[vs->next];
    struct sgx535_vertex_code *code = malloc(sizeof(*code));
    if (!code)
        return NULL;
    enum sgx535_vertex_status status[ARRAY_SIZE(programs)];
    bool linked = false, packed = false;
    for (unsigned i = 0; i < SGX535_VERTEX_INPUTS; i++)
        packed |= components[i] & SGX535_VERTEX_PACKED;
    /* STEP_UNPACK not where the draw's plain layout may link by an earlier one, nor without a packed
     * element, for which it repeats STEP_LONG. All of it again with uniforms read from the draw's
     * copy, for the plain layout alone: a draw asks for the others first, and what draws without
     * that keeps its program. */
    const unsigned turn = (other || !packed ? SGX535_VERTEX_STEP_UNPACK : SGX535_VERTEX_STEPS) *
                          ARRAY_SIZE(programs),
                   ends = !other && poulsback_vertex_forms_expand(forms) ? 2u * turn : turn;
    for (unsigned n = 0; !linked && outputs <= vs->outputs && n < ends; n++) {
        const bool spill = n >= turn;
        const enum sgx535_vertex_step step =
            (enum sgx535_vertex_step)(n % turn / ARRAY_SIZE(programs));
        from = n % ARRAY_SIZE(programs);
        if (!programs[from] || (step && status[from] != SGX535_VERTEX_RANGE))
            continue;
        status[from] = link_program(programs[from], &layout, forms, spill, step, &biased, code);
        linked = status[from] == SGX535_VERTEX_OK;
        /* two programs of which one has arrays in scratch: the faster one draws */
        for (unsigned k = from + 1u; linked && !step && k < ARRAY_SIZE(programs); k++)
            if (programs[k] && (in_scratch(programs[from]) || in_scratch(programs[k])) &&
                faster(programs[k], &layout, forms, spill, &biased, code))
                from = k;
    }
    if (!linked) {
        free(code);
        refuse_layout(vs, &layout, plain);
        return NULL;
    }
    free(v->code);
    v->code = realloc(code, sgx535_vertex_code_bytes(code));
    if (!v->code)
        v->code = code;
    free(v->biased);
    if (biased) {
        biased = trimmed(biased);
        v->biased_facts = facts_of(biased);
    }
    v->biased = biased;
    vs->biased = biased;
    vs->biased_facts = &v->biased_facts;
    vs->last = vs->next;
    if (mask || scaled)
        vs->bias = *bias;
    v->shorter = vs->use_shorter = programs[from] == vs->shorter;
    v->scratch = vs->use_scratch = programs[from] == vs->scratch;
    /* A replaced variant's program stays placed under its old identity; the
     * new one gets its own. */
    v->program = (struct poulsback_frame_gpu_program){next_id(),
                                                      v->code->words,
                                                      v->code->instruction_count,
                                                      v->code->temps,
                                                      v->code->per_instance,
                                                      vs->ir_facts.samplers,
                                                      uniform_constants(program_ir(vs)),
                                                      v->code->core};
    v->layout = layout;
    vs->next = (vs->next + 1u) % VARIANTS;
    if (poulsback_trace_on()) {
        fprintf(stderr,
                "poulsback trace: vs: program %llu: %u instructions, %u temporaries, "
                "%u constants, %u texture coordinates:",
                (unsigned long long)v->program.id, v->code->instruction_count, v->code->temps,
                program_ir(vs)->constant_count, tc_count);
        for (uint32_t i = 0; i < v->code->instruction_count; i++)
            fprintf(stderr, " %08x:%08x", v->code->words[2u * i], v->code->words[2u * i + 1u]);
        fprintf(stderr, "\n");
    }
    return &v->program;
}

void poulsback_vertex_shader_keep(const struct poulsback_vertex_shader *vs,
                                  struct poulsback_vertex_bias *bias)
{
    const struct layout *l = &vs->variant[vs->last].layout;
    if (l->biased || l->scaled)
        *bias = vs->bias;
}
bool poulsback_vertex_shader_again(struct poulsback_vertex_shader *vs,
                                   const struct poulsback_frame_gpu_program *program, uint64_t id,
                                   const struct poulsback_vertex_bias *bias)
{
    for (unsigned i = 0; i < VARIANTS; i++) {
        struct variant *v = &vs->variant[i];
        if (&v->program != program || !v->layout.used || v->program.id != id)
            continue;
        vs->use_scratch = v->scratch;
        vs->use_shorter = v->shorter;
        vs->biased = v->biased;
        vs->biased_facts = &v->biased_facts;
        if (v->layout.biased || v->layout.scaled)
            vs->bias = *bias;
        vs->last = i;
        return true;
    }
    return false;
}

struct sgx535_loop_draw poulsback_vertex_shader_loops(const struct poulsback_vertex_shader *vs,
                                                      const void *cb0, uint32_t bytes,
                                                      uint64_t vertices, uint64_t least,
                                                      bool pixel_loops)
{
    const uint32_t instructions = poulsback_vertex_shader_loop_instructions(vs);
    return sgx535_loop_draw(&program_ir(vs)->trips, cb0, bytes / 4u, vertices, least,
                            SGX535_LOOP_N_OCC, sgx535_loop_vertex_price(instructions),
                            sgx535_loop_cap(vertices, instructions),
                            pixel_loops ? 0 : sgx535_loop_room(0), pixel_loops);
}

const char *poulsback_vertex_shader_name(const struct poulsback_vertex_shader *vs)
{
    return vs->name;
}

uint32_t poulsback_vertex_shader_loop_instructions(const struct poulsback_vertex_shader *vs)
{
    uint32_t cost = program_facts(vs)->loop_cap;
    if (!cost)
        return 0;
    for (unsigned v = 0; v < VARIANTS; v++)
        if (vs->variant[v].layout.used && vs->variant[v].scratch == vs->use_scratch &&
            vs->variant[v].shorter == vs->use_shorter &&
            vs->variant[v].code->loop_instructions > cost)
            cost = vs->variant[v].code->loop_instructions;
    return cost;
}

bool poulsback_local_area_add(struct poulsback_local_area *local, uint8_t core, uint32_t slot,
                              uint32_t stride)
{
    const uint32_t bytes = sgx535_use_local_area_bytes(core, stride);
    /* sa0 is the memory base's, and the encoder takes one area and the strides it can */
    if (local->slot || !slot || !bytes)
        return false;
    *local = (struct poulsback_local_area){slot, stride, bytes};
    return true;
}

bool poulsback_vertex_shader_local_area(const struct poulsback_vertex_shader *vs,
                                        struct poulsback_local_area *local)
{
    const struct facts *f = program_facts(vs);
    *local = f->local;
    return f->local_fits;
}

int poulsback_local_area_take(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                              const struct poulsback_local_area *local, uint32_t *out)
{
    uint64_t area;
    int e = poulsback_ws_render_local(render, stage, local->stride, local->bytes, &area);
    if (e)
        return e;
    if (area > UINT32_MAX - (local->bytes - 1u))
        return POULSBACK_REFUSED(-EOVERFLOW);
    out[local->slot] = (uint32_t)area;
    return 0;
}

uint32_t poulsback_vertex_shader_constants(const struct poulsback_vertex_shader *vs,
                                           const void *cb0, uint32_t bytes, uint32_t loop_cap,
                                           uint32_t *out, uint32_t *mask_slot)
{
    const struct sgx535_vertex_nir_program *p = program_ir(vs);
    *mask_slot = 0;
    /* the dwords it reads from the copy must lie in the bound buffer, as the SA ones */
    if (p->cb0_words > bytes / 4u)
        return 0;
    for (uint32_t k = 0; k < p->constant_count; k++) {
        const struct sgx535_vertex_constant *c = &p->constant[k];
        if (c->kind == SGX535_VERTEX_WORD || c->kind == SGX535_VERTEX_INTEGER) {
            if (c->value >= bytes / 4u)
                return 0;
            memcpy(&out[k], (const uint8_t *)cb0 + 4u * c->value, 4);
            if (c->kind == SGX535_VERTEX_INTEGER) {
                /* The program computes integers as F32 values. */
                float f = (float)(int32_t)out[k];
                memcpy(&out[k], &f, 4);
            }
        } else if (c->kind == SGX535_VERTEX_CB0_MASK) {
            if (!bytes && !p->memory_words)
                return 0;
            *mask_slot = k;
            out[k] = 0;
        } else if (c->kind == SGX535_VERTEX_LOOP_CAP) {
            const float cap = (float)loop_cap;
            memcpy(&out[k], &cap, 4);
        } else if (c->kind == SGX535_VERTEX_TC_BIAS) {
            out[k] = vs->bias.word[c->value >> 2][c->value & 3u];
        } else if (c->kind == SGX535_VERTEX_TC_SCALE) {
            out[k] = vs->bias.scale[c->value >> 2][c->value & 1u];
        } else if (c->kind == SGX535_VERTEX_NARROW) {
            memcpy(&out[k], &vs->narrow[c->value], 4);
        } else
            out[k] = c->kind == SGX535_VERTEX_LITERAL ? c->value : 0;
    }
    return p->constant_count;
}

bool poulsback_vertex_shader_textures(const struct poulsback_vertex_shader *vs,
                                      const struct poulsback_fragment_texture *t, uint32_t *out)
{
    const struct sgx535_vertex_nir_program *p = program_ir(vs);
    const uint32_t units = vs->ir_facts.samplers;
    for (uint32_t k = 0; k < p->constant_count; k++)
        if (p->constant[k].kind == SGX535_VERTEX_TEXTURE) {
            out[k] = t[p->constant[k].value >> 2].words.word[p->constant[k].value & 3u];
        } else if (p->constant[k].kind == SGX535_VERTEX_STATE &&
                   !poulsback_fragment_texture_constant(t, units, p->constant[k].value >> 16,
                                                        p->constant[k].value & 0xffffu, &out[k]))
            return false;
    return true;
}

_Static_assert(SGX535_VERTEX_SAMPLERS <= POULSBACK_FRAME_VERTEX_TEXTURES,
               "a draw's list takes the BO of every vertex unit");
uint32_t poulsback_vertex_texture_bos(uint32_t samplers, const struct poulsback_fragment_texture *t,
                                      uint32_t out[POULSBACK_FRAME_VERTEX_TEXTURES])
{
    uint32_t count = 0;
    for (uint32_t u = 0; u < SGX535_VERTEX_SAMPLERS; u++) {
        uint32_t k = 0;
        if (!(samplers >> u & 1u))
            continue;
        while (k < count && out[k] != t[u].handle)
            k++;
        if (k == count)
            out[count++] = t[u].handle;
    }
    return count;
}

int poulsback_vertex_stream_memory(struct poulsback_ws_render *render, const void *lead,
                                   uint32_t lead_bytes, const void *cb0, uint32_t bytes,
                                   uint32_t mask_slot, uint32_t *out, void **copy)
{
    uint32_t words = 1, handle;
    uint64_t va;
    void *map;
    /* FETCH starts one dword past the computed address. Leave that leading
     * word in the same allocation, plus three after the last masked index. */
    while (words < (lead_bytes + bytes) / 4u)
        words <<= 1;
    uint32_t size = (words + 4u) * 4u;
    int e = poulsback_ws_render_stream(render, size, 16, &map, &va, &handle);
    if (e)
        return e;
    if (va > UINT32_MAX - (size - 1u))
        return POULSBACK_REFUSED(-EOVERFLOW);
    uint8_t *payload = (uint8_t *)map + 4u;
    memset(map, 0, 4u);
    if (lead_bytes)
        memcpy(payload, lead, lead_bytes);
    if (bytes)
        memcpy(payload + lead_bytes, cb0, bytes);
    memset(payload + lead_bytes + bytes, 0, size - 4u - lead_bytes - bytes);
    out[0] = (uint32_t)va;
    out[mask_slot] = words - 1u;
    if (copy)
        *copy = payload + lead_bytes;
    return 0;
}

uint32_t poulsback_vertex_shader_memory_bytes(const struct poulsback_vertex_shader *vs,
                                              uint32_t bytes)
{
    return 4u * program_ir(vs)->memory_words + bytes;
}

int poulsback_vertex_shader_program_memory(struct poulsback_ws_render *render,
                                           const struct poulsback_vertex_shader *vs,
                                           const void *cb0, uint32_t bytes, uint32_t mask_slot,
                                           uint32_t *out)
{
    const struct sgx535_vertex_nir_program *ir = program_ir(vs);
    return poulsback_vertex_stream_memory(render, ir->memory, 4u * ir->memory_words, cb0, bytes,
                                          mask_slot, out, NULL);
}

/* Mesa also describes PIPE_FORMAT_NONE as an unsigned byte. Admit only the
 * scaled formats with an actual R/RG/RGB/RGBA vertex element. */
static bool unsigned_scaled_element(unsigned format)
{
    switch (format) {
    case PIPE_FORMAT_R8_USCALED:
    case PIPE_FORMAT_R8G8_USCALED:
    case PIPE_FORMAT_R8G8B8_USCALED:
    case PIPE_FORMAT_R8G8B8A8_USCALED:
    case PIPE_FORMAT_R16_USCALED:
    case PIPE_FORMAT_R16G16_USCALED:
    case PIPE_FORMAT_R16G16B16_USCALED:
    case PIPE_FORMAT_R16G16B16A16_USCALED:
        return true;
    default:
        return false;
    }
}

uint8_t poulsback_vertex_element(unsigned format)
{
    const struct util_format_description *d = util_format_description((enum pipe_format)format);
    unsigned n = d ? d->nr_channels : 0, bits = d ? d->channel[0].size : 0;
    if (format == PIPE_FORMAT_B8G8R8A8_UNORM)
        return 4u | SGX535_VERTEX_PACKED | SGX535_VERTEX_BGRA;
    switch (format) {
    case PIPE_FORMAT_R32_FIXED:
    case PIPE_FORMAT_R32G32_FIXED:
    case PIPE_FORMAT_R32G32B32_FIXED:
    case PIPE_FORMAT_R32G32B32A32_FIXED:
        return (uint8_t)(n | SGX535_VERTEX_FIXED);
    case PIPE_FORMAT_R16_FLOAT:
    case PIPE_FORMAT_R16G16_FLOAT:
    case PIPE_FORMAT_R16G16B16_FLOAT:
    case PIPE_FORMAT_R16G16B16A16_FLOAT:
        return (uint8_t)(n | SGX535_VERTEX_HALF);
    case PIPE_FORMAT_R32_USCALED:
    case PIPE_FORMAT_R32G32_USCALED:
    case PIPE_FORMAT_R32G32B32_USCALED:
    case PIPE_FORMAT_R32G32B32A32_USCALED:
        return (uint8_t)(n | SGX535_VERTEX_WORD32);
    case PIPE_FORMAT_R32_SSCALED:
    case PIPE_FORMAT_R32G32_SSCALED:
    case PIPE_FORMAT_R32G32B32_SSCALED:
    case PIPE_FORMAT_R32G32B32A32_SSCALED:
        return (uint8_t)(n | SGX535_VERTEX_WORD32 | SGX535_VERTEX_SIGNED);
    case PIPE_FORMAT_R32_UNORM:
    case PIPE_FORMAT_R32G32_UNORM:
    case PIPE_FORMAT_R32G32B32_UNORM:
    case PIPE_FORMAT_R32G32B32A32_UNORM:
        return (uint8_t)(n | SGX535_VERTEX_WORD32 | SGX535_VERTEX_WORD32_NORMALIZED);
    case PIPE_FORMAT_R32_SNORM:
    case PIPE_FORMAT_R32G32_SNORM:
    case PIPE_FORMAT_R32G32B32_SNORM:
    case PIPE_FORMAT_R32G32B32A32_SNORM:
        return (uint8_t)(n | SGX535_VERTEX_WORD32 | SGX535_VERTEX_WORD32_NORMALIZED |
                         SGX535_VERTEX_SIGNED);
    default:
        break;
    }
    if (!d || d->layout != UTIL_FORMAT_LAYOUT_PLAIN || !n || n > 4u ||
        (bits != 8 && bits != 16 && bits != 32) || d->channel[0].pure_integer ||
        (bits == 32) != (d->channel[0].type == UTIL_FORMAT_TYPE_FLOAT) ||
        (bits != 32 && !d->channel[0].normalized && d->channel[0].type != UTIL_FORMAT_TYPE_SIGNED &&
         !unsigned_scaled_element(format)))
        return 0;
    /* Only the R, RG, RGB and RGBA forms st sends as vertex attributes (st_pipe_vertex_format):
     * no L, I, sRGB or depth format, not even one laid out alike (Z24S8 as RGBA8). */
    if (d->colorspace != UTIL_FORMAT_COLORSPACE_RGB ||
        format == PIPE_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8)
        return 0;
    for (unsigned i = n; i < 4u; i++)
        if (d->swizzle[i] != (i == 3u ? PIPE_SWIZZLE_1 : PIPE_SWIZZLE_0))
            return 0;
    for (unsigned i = 0; i < n; i++)
        if (d->swizzle[i] != PIPE_SWIZZLE_X + i || d->channel[i].type != d->channel[0].type ||
            d->channel[i].normalized != d->channel[0].normalized ||
            d->channel[i].pure_integer != d->channel[0].pure_integer ||
            d->channel[i].size != d->channel[0].size)
            return 0;
    if (bits == 32)
        return (uint8_t)n;
    return (uint8_t)(n | SGX535_VERTEX_PACKED | (bits == 16 ? SGX535_VERTEX_SHORT : 0u) |
                     (d->channel[0].type == UTIL_FORMAT_TYPE_SIGNED ? SGX535_VERTEX_SIGNED : 0u) |
                     (d->channel[0].normalized ? 0u : SGX535_VERTEX_RAW));
}

/* Whether the first row's address and the whole extent fit the address field. BASE is index zero's
 * address; the indices move it on to the first row read. */
static bool element_dma_address(uint64_t va, uint64_t offset, uint64_t bytes, uint64_t skip,
                                uint64_t *base)
{
    if (va > UINT32_MAX || offset > UINT32_MAX - va || bytes - 1u > UINT32_MAX - va - offset ||
        skip > va + offset)
        return false;
    *base = va + offset - skip;
    return true;
}
/* inline: every element of a draw passes here up to twice, and on i386 a call copies the four 64-bit
 * arguments through the stack */
static inline int element_dma_base(uint64_t va, uint64_t offset, uint64_t bytes, uint64_t skip,
                                   uint64_t *base)
{
    return element_dma_address(va, offset, bytes, skip, base) ? 0 : POULSBACK_REFUSED(-EOVERFLOW);
}

static bool stage_strides_fit(const struct poulsback_element_source *source, uint32_t count,
                              uint32_t row)
{
    uint32_t seen[SGX535_VERTEX_PDS_STRIDES], used = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t stride = source[i].stride, k;
        if (!stride)
            continue;
        if (source[i].staged)
            stride = row;
        for (k = 0; k < used && seen[k] != stride; k++) {
        }
        if (k < used)
            continue;
        if (used == SGX535_VERTEX_PDS_STRIDES)
            return false;
        seen[used++] = stride;
    }
    return true;
}

bool poulsback_vertex_rows_in_place(const struct poulsback_context *c)
{
    const struct state *ve = c->bound[ELEMENTS];
    struct poulsback_element_source source[POULSBACK_FRAME_GPU_ELEMENTS];
    const uint32_t count = ve->u.ve.count;
    if (!count || count > POULSBACK_FRAME_GPU_ELEMENTS)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        const struct pipe_vertex_element *a = &ve->u.ve.element[i];
        const struct pipe_vertex_buffer *b = &c->vb[a->vertex_buffer_index];
        if (b->is_user_buffer || a->src_stride > 0xffffu ||
            ((b->buffer_offset + a->src_offset) | a->src_stride | ve->u.ve.bytes[i]) & 3u)
            return false;
        source[i].stride = a->src_stride, source[i].staged = false;
    }
    return stage_strides_fit(source, count, 0);
}
/* The bytes R's bindings fetch for COUNT elements, [span[0], span[1]): the hull over all of them,
 * the last row's DMA padding included. */
static void fetch_span(const struct poulsback_element_source *source, uint32_t count,
                       const struct pipe_vertex_buffer *vb, const struct pipe_resource *r,
                       uint64_t span[2])
{
    span[0] = UINT64_MAX, span[1] = 0;
    for (uint32_t i = 0; i < count; i++)
        if (!vb[source[i].buffer].is_user_buffer && vb[source[i].buffer].buffer.resource == r) {
            span[0] = MIN2(span[0], source[i].first);
            span[1] = MAX2(span[1], source[i].end + source[i].dma_bytes - source[i].bytes);
        }
}
/* Adjacent PA slots are four words apart, so one transfer may cover their padding when the BO holds
 * its bytes. */
static bool direct_spans(struct poulsback_vertex_plan *p)
{
    uint32_t descriptors = 0, strides[SGX535_VERTEX_PDS_STRIDES], stride_count = 0;
    for (uint32_t i = 0; i < p->count;) {
        const struct poulsback_element_source *first = &p->source[i];
        const struct poulsback_element_buffer *b = &p->buffer[first->buffer];
        if (first->staged || b->user || !b->storage.handle ||
            descriptors == POULSBACK_FRAME_GPU_ELEMENTS)
            return false;
        if (first->stride) {
            uint32_t k = 0;
            while (k < stride_count && strides[k] != first->stride)
                ++k;
            if (k == stride_count) {
                if (stride_count == SGX535_VERTEX_PDS_STRIDES)
                    return false;
                strides[stride_count++] = first->stride;
            }
        }
        uint32_t end = i + 1;
        while (end < p->count && end - i < 4u) {
            const struct poulsback_element_source *next = &p->source[end];
            if (next->staged || p->buffer[next->buffer].resource != b->resource ||
                next->stride != first->stride || next->first != first->first + 16u * (end - i))
                break;
            ++end;
        }
        const struct poulsback_element_source *last = &p->source[end - 1u];
        const uint64_t bytes = last->end - first->first + last->dma_bytes - last->bytes;
        if (first->first > b->storage.bytes || bytes > b->storage.bytes - first->first)
            return false;
        struct poulsback_frame_gpu_element *element = &p->element[descriptors];
        *element = (struct poulsback_frame_gpu_element){
            b->storage.handle, 0, 4u * (end - i - 1u) + last->dma_bytes / 4u, first->stride};
        if (!element_dma_address(b->storage.gpu_va, first->first, bytes,
                                 (uint64_t)p->low * first->stride, &element->address))
            return false;
        p->descriptor_source[descriptors++] = (uint8_t)i;
        i = end;
    }
    p->element_count = descriptors;
    return true;
}

/* Up to four slots of the shader's PA 4I layout fit one PRIMARY DMA span, so all inputs share one
 * stride. Written before anything of the draw is appended: a failure is a capacity miss, and no job
 * keeps the buffers' storage yet, so each is locked for its copy. The plan owns the reference until
 * poulsback_vertex_elements_release. */
static int coalesced_upload(struct poulsback_context *c, struct poulsback_vertex_plan *p)
{
    const struct poulsback_element_source *source = p->source;
    const struct poulsback_element_buffer *buffer = p->buffer;
    const uint32_t count = p->count, row = count * 16u;
    const uint32_t rows = (uint32_t)(p->upload_bytes / row);
    struct poulsback_flat_entry *f = p->flat;
    void *map = NULL;
    /* rows kept from the shape's earlier draw (poulsback_flat_cache) */
    if (f && f->rows && f->row_bytes == p->upload_bytes) {
        pipe_resource_reference(&p->upload, f->rows);
        p->upload_offset = 0;
        return 0;
    }
    /* the shape's second draw: its rows are kept with the entry. Rows larger than the uploader's
     * buffer are the draw's alone: the uploader would keep a buffer of their size. */
    struct pipe_screen *screen = c->base.screen;
    const bool keep = f && !f->rows && f->hits && c->flat &&
                      c->flat->row_bytes + p->upload_bytes <= POULSBACK_FLAT_ROW_BYTES;
    if ((keep || p->upload_bytes > POULSBACK_ROW_UPLOADER_BYTES) && screen &&
        screen->resource_create) {
        const struct pipe_resource t = {.target = PIPE_BUFFER,
                                        .format = PIPE_FORMAT_R8_UNORM,
                                        .width0 = (uint32_t)p->upload_bytes,
                                        .height0 = 1,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_VERTEX_BUFFER,
                                        .usage = PIPE_USAGE_DEFAULT};
        struct pipe_resource *own = screen->resource_create(screen, &t);
        size_t bytes = 0;
        if (own && !poulsback_resource_buffer_initial(&c->base, own, &map, &bytes) &&
            bytes >= p->upload_bytes) {
            if (keep) {
                pipe_resource_reference(&f->rows, own);
                f->row_bytes = p->upload_bytes;
                c->flat->row_bytes += p->upload_bytes;
            }
            p->upload = own;
            p->upload_offset = 0;
        } else {
            pipe_resource_reference(&own, NULL);
            if (p->upload_bytes > POULSBACK_ROW_UPLOADER_BYTES)
                return -ENOMEM;
            map = NULL;
        }
    }
    const bool streamed = !map;
    if (streamed)
        u_upload_alloc_ref(c->row_uploader, 0, (uint32_t)p->upload_bytes, 16, &p->upload_offset,
                           &p->upload, &map);
    if (!map)
        return -ENOMEM;
    memset(map, 0, (size_t)p->upload_bytes);
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_element_source *s = &source[i];
        const struct poulsback_element_buffer *b = &buffer[s->buffer];
        const void *cpu =
            b->resource ? poulsback_resource_buffer_lock(b->resource) : b->storage.cpu;
        const uint8_t *src = (const uint8_t *)cpu + (size_t)s->first;
        const bool provoking = p->provoking >> i & 1u;
        for (uint32_t k = 0; k < rows; k++) {
            const uint32_t at = provoking ? k - k % p->per + p->per - 1u : k;
            const uint32_t source_row = p->gather ? p->gather[at] - p->gather_base : at;
            memcpy((uint8_t *)map + (size_t)k * row + 16u * i, src + (size_t)source_row * s->stride,
                   s->bytes);
        }
        if (b->resource)
            poulsback_resource_buffer_unlock(b->resource);
    }
    if (streamed)
        u_upload_unmap(c->row_uploader);
    return 0;
}
static int coalesced_elements(const struct poulsback_vertex_plan *p, uint64_t sequence,
                              struct poulsback_frame_gpu_draw *g)
{
    struct poulsback_frame_gpu_element element[POULSBACK_FRAME_GPU_ELEMENTS];
    struct poulsback_resource_gpu storage;
    const uint32_t count = p->count, spans = p->element_count;
    const uint32_t stride = p->element[0].stride, rows = stride ? p->vertices : 1u;
    int e = poulsback_resource_buffer_gpu(p->upload, sequence, &storage);
    for (uint32_t i = 0; !e && i < spans; i++) {
        uint32_t words = p->element[i].dwords;
        uint64_t column = 64u * i, span = (uint64_t)(rows - 1u) * stride + 4u * words;
        element[i] = (struct poulsback_frame_gpu_element){storage.handle, 0, words, stride};
        e = element_dma_base(storage.gpu_va, p->upload_offset + column, span,
                             (uint64_t)p->low * stride, &element[i].address);
    }
    if (e)
        return e;
    memcpy(g->element, element, spans * sizeof(*element));
    g->element_count = spans;
    POULSBACK_TRACE("vs: coalesced raw vertex elements, %u inputs and %u row bytes\n", count,
                    count * 16u);
    return 0;
}

/* The vertex PDS and the frame take at least one element: a shader that reads no input fetches this
 * one, unread. */
static const uint8_t no_input_row[16];
static const struct pipe_vertex_element no_input_element = {
    .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
};
static const struct pipe_vertex_buffer no_input_buffer = {.is_user_buffer = true,
                                                          .buffer.user = no_input_row};

void poulsback_vertex_elements_release(struct poulsback_vertex_plan *p)
{
    pipe_resource_reference(&p->upload, NULL);
}

/* The buffers written in parts whose bytes the draw copies: each is a user pointer to the context's
 * copy, as no job keeps the storage that another context may replace. */
static ATTRIBUTE_NOINLINE int copied_buffers(struct poulsback_context *c,
                                             const struct poulsback_element_source *source,
                                             uint32_t count, const struct pipe_vertex_buffer *vb,
                                             uint32_t vb_count,
                                             struct poulsback_element_buffer *buffer)
{
    for (uint32_t k = 0; k < vb_count; k++) {
        struct pipe_resource *r = vb[k].is_user_buffer ? NULL : vb[k].buffer.resource;
        uint64_t fetch[2];
        if (!r || !(p_atomic_read(&r->flags) & POULSBACK_RESOURCE_PARTS))
            continue;
        fetch_span(source, count, vb, r, fetch);
        if (fetch[0] >= fetch[1]) /* no element reads it */
            continue;
        const int e =
            poulsback_resource_buffer_copied(r, fetch, c->copied[k], &buffer[k].storage.bytes);
        if (e < 0)
            return e;
        if (e) {
            buffer[k].storage.cpu = (const void *)((uintptr_t)c->copied[k] - (uintptr_t)fetch[0]);
            buffer[k].user = true;
            buffer[k].from = UINT64_MAX;
        }
    }
    return 0;
}
int poulsback_vertex_elements_prepare(struct poulsback_context *c, int32_t bias, uint32_t low,
                                      uint32_t high, uint32_t first_vertex, const uint32_t *gather,
                                      uint32_t gather_span, uint32_t provoking, uint32_t per,
                                      struct poulsback_flat_entry *flat,
                                      struct poulsback_vertex_plan *p)
{
    const struct state *ve = c->bound[ELEMENTS];
    const bool dummy = !ve->u.ve.count;
    const struct pipe_vertex_element *list = dummy ? &no_input_element : ve->u.ve.element;
    const struct pipe_vertex_buffer *vertex_buffer = dummy ? &no_input_buffer : c->vb;
    p->row = 0;
    p->fixed = 0;
    p->stream_bytes = 0;
    p->upload_bytes = 0;
    p->upload = NULL;
    p->element_count = 0;
    struct poulsback_element_source *source = p->source;
    struct poulsback_element_buffer *buffer = p->buffer;
    struct poulsback_frame_gpu_element *element = p->element;
    const uint32_t count = dummy ? 1u : ve->u.ve.count, vb_count = dummy ? 1u : c->vb_count,
                   vertices = high - low + 1u;
    uint32_t row = 0, fixed = 0;
    int e;

    if (count > SGX535_VERTEX_INPUTS || high < low)
        return POULSBACK_REFUSED(-EINVAL);
    for (uint32_t k = 0; k < vb_count; k++)
        buffer[k] = (struct poulsback_element_buffer){0};
    const uint32_t source_span = gather ? gather_span : high - low;
    /* whether the four PDS stride slots hold them, before any is staged */
    for (uint32_t i = 0; i < count; i++)
        source[i] = (struct poulsback_element_source){.stride = list[i].src_stride};
    bool coalesced =
        gather || count > POULSBACK_FRAME_GPU_ELEMENTS || !stage_strides_fit(source, count, 0);

    /* the bytes each element fetches, before any buffer is read: a buffer's read names them all */
    for (uint32_t i = 0; i < count; i++) {
        const struct pipe_vertex_element *a = &list[i];
        const struct pipe_vertex_buffer *vb = &vertex_buffer[a->vertex_buffer_index];
        const uint32_t bytes = dummy ? util_format_get_blocksize(a->src_format) : ve->u.ve.bytes[i];
        const int64_t origin = (int64_t)vb->buffer_offset + a->src_offset;
        const int64_t vertex = (int64_t)bias + first_vertex + low;
        if (a->src_stride && vertex > (INT64_MAX - origin) / a->src_stride)
            return POULSBACK_REFUSED(-EOVERFLOW);
        const int64_t first = origin + vertex * a->src_stride;
        if (first < 0)
            return POULSBACK_REFUSED(-EOPNOTSUPP); /* a fetch before its buffer: skipped */
        source[i] = (struct poulsback_element_source){
            (uint64_t)first,
            (uint64_t)first + (uint64_t)source_span * a->src_stride + bytes,
            bytes,
            (bytes + 3u) & ~3u,
            a->src_stride,
            0,
            a->vertex_buffer_index,
            false};
    }
    if (unlikely(p_atomic_read(c->buffers_in_parts)) &&
        (e = copied_buffers(c, source, count, vertex_buffer, vb_count, buffer)))
        return e;
    for (uint32_t i = 0; i < count; i++) {
        const struct pipe_vertex_buffer *vb = &vertex_buffer[source[i].buffer];
        struct poulsback_element_buffer *b = &buffer[source[i].buffer];
        const uint32_t bytes = source[i].bytes, dma_bytes = source[i].dma_bytes;
        const uint64_t first = source[i].first, end = source[i].end;
        if (!b->storage.cpu) {
            b->user = vb->is_user_buffer;
            b->resource = b->user ? NULL : vb->buffer.resource;
            b->from = UINT64_MAX;
            if (b->user) {
                b->storage.cpu = vb->buffer.user;
                b->storage.bytes = UINTPTR_MAX - (uintptr_t)vb->buffer.user;
            } else if (!vb->buffer.resource) {
                /* a zero-size or never-allocated buffer: every fetch lies beyond it */
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            } else {
                uint64_t fetch[2];
                fetch_span(source, count, vertex_buffer, vb->buffer.resource, fetch);
                e = poulsback_resource_buffer_fetch(vb->buffer.resource, 0, fetch[0], fetch[1],
                                                    &b->storage);
                if (e == -EINVAL && coalesced) /* storage the CPU alone holds */
                    e = poulsback_resource_buffer_fetch_borrow(vb->buffer.resource, fetch[0],
                                                               fetch[1], &b->storage.cpu,
                                                               &b->storage.bytes);
                if (e)
                    return e;
            }
        }
        if (!b->storage.cpu || first > b->storage.bytes || end - first > b->storage.bytes - first)
            return POULSBACK_REFUSED(
                -EOPNOTSUPP); /* a fetch beyond its buffer: the draw is skipped */
        const uint32_t stride = source[i].stride;
        source[i].staged = ((b->storage.gpu_va + first) & 3u) || (stride & 3u) ||
                           stride > 0xffffu || (b->user && bytes != dma_bytes) ||
                           dma_bytes - bytes > b->storage.bytes - end;
        if (source[i].staged && stride)
            row += dma_bytes;
    }
    p->count = count, p->low = low, p->vertices = vertices, p->coalesced = coalesced;
    p->vb_count = vb_count;
    p->gather = gather, p->gather_base = first_vertex;
    p->provoking = gather ? provoking : 0, p->per = per;
    p->flat = gather && provoking ? flat : NULL;
    if (coalesced && !gather && direct_spans(p)) {
        p->coalesced = false;
        return 0;
    }
    if (coalesced) {
        uint32_t stride = 0, coalesced_row = count * 16u;
        for (uint32_t i = 0; i < count; ++i)
            if (source[i].stride)
                stride = coalesced_row;
        p->upload_bytes = (uint64_t)(stride ? vertices : 1u) * coalesced_row;
        if (p->upload_bytes > UINT32_MAX)
            return -EOVERFLOW;
        p->element_count = (count + 3u) / 4u;
        for (uint32_t i = 0; i < p->element_count; ++i) {
            uint32_t words = count - 4u * i < 4u ? 4u * (count - 4u * i) : 16u;
            element[i] = (struct poulsback_frame_gpu_element){0, 0, words, stride};
        }
        return coalesced_upload(c, p);
    }
    p->element_count = count;
    for (uint32_t i = 0; i < count; ++i)
        p->descriptor_source[i] = (uint8_t)i;
    /* The PDS has four moving stride slots, and staging some elements can add one: then every
     * moving element goes into the staged row. */
    bool stage_moving = row && !stage_strides_fit(source, count, row);
    row = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct poulsback_element_source *s = &source[i];
        struct poulsback_element_buffer *b = &buffer[s->buffer];
        s->staged |= stage_moving && s->stride;
        if (s->staged) {
            uint32_t *width = s->stride ? &row : &fixed;
            s->column = *width;
            *width += s->dma_bytes;
            element[i] =
                (struct poulsback_frame_gpu_element){0, 0, s->dma_bytes / 4u, s->stride ? row : 0};
        } else if (b->user) {
            element[i] = (struct poulsback_frame_gpu_element){0, 0, s->dma_bytes / 4u, s->stride};
            if (s->first < b->from)
                b->from = s->first;
            if (s->end > b->to)
                b->to = s->end;
        } else {
            uint64_t span = s->end - s->first + s->dma_bytes - s->bytes;
            element[i] = (struct poulsback_frame_gpu_element){b->storage.handle, 0,
                                                              s->dma_bytes / 4u, s->stride};
            e = element_dma_base(b->storage.gpu_va, s->first, span, (uint64_t)low * s->stride,
                                 &element[i].address);
            if (e)
                return e;
        }
    }
    for (uint32_t i = 0; i < count; ++i)
        if (source[i].staged && source[i].stride)
            element[i].stride = row;
    const uint64_t moving = (uint64_t)row * vertices;
    uint64_t bytes = moving + fixed;
    for (uint32_t k = 0; k < vb_count; k++) {
        struct poulsback_element_buffer *b = &buffer[k];
        if (!b->to)
            continue;
        b->stream_offset = (bytes + 15u) & ~UINT64_C(15);
        bytes = b->stream_offset + b->to - b->from;
    }
    if (bytes > POULSBACK_FRAME_VERTEX_BYTES) /* no frame holds the copy: no reclaim helps */
        return -E2BIG;
    p->row = row, p->fixed = fixed, p->stream_bytes = (uint32_t)bytes;
    return 0;
}

int poulsback_vertex_elements_emit(struct poulsback_context *c,
                                   const struct poulsback_vertex_plan *p, uint64_t sequence,
                                   struct poulsback_frame_gpu_draw *g)
{
    if (p->coalesced)
        return coalesced_elements(p, sequence, g);
    struct poulsback_frame_gpu_element element[POULSBACK_FRAME_GPU_ELEMENTS];
    const struct poulsback_element_source *source = p->source;
    struct poulsback_element_buffer buffer[PB_VERTEX_BUFFERS];
    memcpy(buffer, p->buffer, p->vb_count * sizeof(*buffer));
    const uint32_t count = p->count, vertices = p->vertices, low = p->low, row = p->row,
                   fixed = p->fixed, bytes = p->stream_bytes;
    const uint64_t moving = (uint64_t)row * vertices;
    uint32_t stream_handle = 0;
    uint64_t stream_va = 0;
    void *stream = NULL;
    int e;
    memcpy(element, p->element, p->element_count * sizeof(*element));
    for (uint32_t k = 0; k < p->vb_count; ++k)
        if (buffer[k].resource) {
            uint64_t fetch[2];
            fetch_span(source, count, c->vb, buffer[k].resource, fetch);
            e = sequence ? poulsback_resource_buffer_fetch(buffer[k].resource, sequence, fetch[0],
                                                           fetch[1], &buffer[k].storage)
                         : -EINVAL;
            if (e)
                return e;
        }
    for (uint32_t i = 0; i < p->element_count; ++i) {
        const struct poulsback_element_source *a = &source[p->descriptor_source[i]];
        const struct poulsback_element_buffer *b = &buffer[a->buffer];
        if (!a->staged && !b->user) {
            element[i].handle = b->storage.handle;
            e = element_dma_base(b->storage.gpu_va, a->first,
                                 (uint64_t)(vertices - 1u) * a->stride + element[i].dwords * 4u,
                                 (uint64_t)low * a->stride, &element[i].address);
            if (e)
                return e;
        }
    }
    if (!bytes || p->element_count != count) {
        memcpy(g->element, element, p->element_count * sizeof(*element));
        g->element_count = p->element_count;
        return 0;
    }
    if (bytes) {
        e = poulsback_ws_render_stream(c->render, (uint32_t)bytes, 16, &stream, &stream_va,
                                       &stream_handle);
        if (e)
            return e == -E2BIG ? -ENOSPC : e;
        if (stream_va > UINT32_MAX || bytes - 1u > UINT32_MAX - stream_va)
            return POULSBACK_REFUSED(-EOVERFLOW);
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_element_source *s = &source[i];
        const struct poulsback_element_buffer *b = &buffer[s->buffer];
        const uint8_t *src = (const uint8_t *)b->storage.cpu + (size_t)s->first;
        if (s->staged) {
            uint32_t stride = s->stride ? row : 0, rows = stride ? vertices : 1;
            uint64_t offset = (stride ? 0 : moving) + s->column;
            uint64_t span = (uint64_t)(rows - 1u) * stride + s->dma_bytes;
            element[i] =
                (struct poulsback_frame_gpu_element){stream_handle, 0, s->dma_bytes / 4u, stride};
            e = element_dma_base(stream_va, offset, span, (uint64_t)low * stride,
                                 &element[i].address);
            if (e)
                return e;
            uint8_t *dst = (uint8_t *)stream + (size_t)offset;
            for (uint32_t k = 0; k < rows; k++) {
                uint8_t *cell = dst + k * stride;
                memcpy(cell, src + (size_t)k * s->stride, s->bytes);
                memset(cell + s->bytes, 0, s->dma_bytes - s->bytes);
            }
        } else if (b->user) {
            uint64_t offset = b->stream_offset + s->first - b->from;
            element[i] = (struct poulsback_frame_gpu_element){stream_handle, 0, s->dma_bytes / 4u,
                                                              s->stride};
            e = element_dma_base(stream_va, offset, s->end - s->first, (uint64_t)low * s->stride,
                                 &element[i].address);
            if (e)
                return e;
        }
    }
    for (uint32_t k = 0; k < p->vb_count; k++) {
        const struct poulsback_element_buffer *b = &buffer[k];
        if (b->to)
            memcpy((uint8_t *)stream + (size_t)b->stream_offset,
                   (const uint8_t *)b->storage.cpu + (size_t)b->from, (size_t)(b->to - b->from));
    }
    if (moving || fixed)
        POULSBACK_TRACE("vs: staged vertex elements, %u row bytes and %u fixed bytes\n", row,
                        fixed);
    memcpy(g->element, element, count * sizeof(*element));
    g->element_count = count;
    return 0;
}

/* The bounds are kept in the indices' own type: the compiler then compares a vector of them without
 * widening each. */
#define INDEX_BOUNDS(type)                                                                         \
    do {                                                                                           \
        type lo = (type)UINT32_MAX, hi = 0;                                                        \
        for (unsigned i = 0; i < count; i++) {                                                     \
            type v;                                                                                \
            memcpy(&v, (const uint8_t *)indices + (size_t)i * sizeof(v), sizeof(v));               \
            lo = v < lo ? v : lo;                                                                  \
            hi = v > hi ? v : hi;                                                                  \
        }                                                                                          \
        *low = lo, *high = hi;                                                                     \
    } while (0)
void poulsback_index_bounds(const void *indices, unsigned size, unsigned count, uint32_t *low,
                            uint32_t *high)
{
    if (size == 1)
        INDEX_BOUNDS(uint8_t);
    else if (size == 2)
        INDEX_BOUNDS(uint16_t);
    else
        INDEX_BOUNDS(uint32_t);
}
typedef uint32_t __attribute__((aligned(1), may_alias)) index_word;
/* ALL: every bit that an index has. While they fit 16 bits the bounds are those of OUT, compared as
 * signed words with the top bit changed: SSE2 has the least and the greatest of those in one
 * instruction, of unsigned words and of 32-bit integers in none.
 * Another thread may write the list meanwhile, and C does not promise one load for V. GCC makes OUT
 * and the bounds from one; were ALL made from another, an index that becomes wide in between would
 * count as its low 16 bits, and those are within the bounds. */
#define INDEX_TAKE(type)                                                                           \
    do {                                                                                           \
        type all = 0;                                                                              \
        int16_t lo = INT16_MAX, hi = INT16_MIN;                                                    \
        for (unsigned i = 0; i < count; i++) {                                                     \
            type v;                                                                                \
            memcpy(&v, (const uint8_t *)indices + (size_t)i * sizeof(v), sizeof(v));               \
            all |= v;                                                                              \
            out[i] = (uint16_t)v;                                                                  \
            const int16_t word = (int16_t)((uint16_t)v ^ 0x8000u);                                 \
            lo = word < lo ? word : lo;                                                            \
            hi = word > hi ? word : hi;                                                            \
        }                                                                                          \
        *low = (uint16_t)lo ^ 0x8000u, *high = (uint16_t)hi ^ 0x8000u;                             \
        wide = (uint32_t)all >> 16u;                                                               \
    } while (0)
void poulsback_index_take(uint16_t *restrict out, const void *restrict indices, unsigned size,
                          unsigned count, uint32_t *restrict low, uint32_t *restrict high)
{
    uint32_t wide;
    if (size == 1)
        INDEX_TAKE(uint8_t);
    else if (size == 2)
        INDEX_TAKE(uint16_t);
    else
        INDEX_TAKE(uint32_t);
    if (!wide)
        return;
    /* An index past 16 bits: the list again, and nothing of the first reading stays. Volatile: one
     * load for each index, where GCC would make a vector loop with several. */
    uint32_t lo = UINT32_MAX, hi = 0;
    for (unsigned i = 0; i < count; i++) {
        const uint32_t v = ((const volatile index_word *)indices)[i];
        out[i] = (uint16_t)v;
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
    }
    *low = lo, *high = hi;
}

static int generated_indices(struct poulsback_index_plan *p, enum mesa_prim mode, unsigned pv)
{
    enum mesa_prim prim;
    if (u_index_generator(1u << p->list, mode, p->start, p->input_count, pv, PV_LAST, &prim,
                          &p->size, &p->output_count, &p->generate) == U_TRANSLATE_ERROR ||
        prim != p->list)
        return -EOPNOTSUPP;
    p->sequence = mode == p->list && pv == PV_LAST && p->size == 2 &&
                  (uint64_t)p->start + p->input_count <= POULSBACK_FRAME_SEQUENCE;
    return 0;
}

/* P's converted indices from source START. Mesa's strip converters take the winding from the parity
 * of the index they run at, so from an odd START every triangle comes out reversed: swapping its
 * first two vertices restores it and keeps the last, the provoking one. */
static void indices_convert(const struct poulsback_index_plan *p, const void *indices,
                            uint32_t start, void *out)
{
    if (p->generate)
        p->generate(start, p->output_count, out);
    else
        p->translate(indices, start, p->input_count, p->output_count, 0, out);
    if (!p->strip || !(start & 1u))
        return;
    for (uint32_t i = 0; i < p->output_count; i += 3) {
        if (p->size == 2) {
            uint16_t *t = (uint16_t *)out + i, swap = t[0];
            t[0] = t[1], t[1] = swap;
        } else {
            uint32_t *t = (uint32_t *)out + i, swap = t[0];
            t[0] = t[1], t[1] = swap;
        }
    }
}

/* P's converted (and rebased) triangles at OUT rewritten in place as an EDGETRIS list: four shorts
 * [i0 i1 i2 flags] per triangle, flags bit 8 + k the edge from vertex k to the next visible: 0x0700
 * every edge (EMGD's word for a triangle of polygon mode LINE or POINT); a quad's pair (v0 v1
 * v3)(v1 v2 v3) hides its diagonal 1-3, 0x0500 and 0x0300 (EMGD's, all edge flags true; a slice
 * starts at a pair). Where the MTE's Sy > 0, a bottom-up FBO's viewport, an SGX535 reads bit 8 as the
 * edge i2->i0, 9 as i0->i1 and 10 as i1->i2, so each flag moves up one bit, 10 to 8.
 * 16-bit triangles widen from the last, 32-bit ones narrow from the first. Out of line: no other draw
 * asks for the core. */
static ATTRIBUTE_NOINLINE void edge_list(const struct poulsback_context *c,
                                         const struct poulsback_index_plan *p, void *out)
{
    const bool turned = c->viewport.scale[1] > 0 && !sgx_frame_core_of(c->core)->edges_stay;
    uint16_t *list = out;
    const uint32_t triangles = p->output_count / 3u;
    for (uint32_t n = 0; n < triangles; ++n) {
        const uint32_t t = p->size == 2 ? triangles - 1u - n : n;
        uint32_t v[3];
        for (uint32_t k = 0; k < 3; ++k) {
            if (p->size == 2) {
                uint16_t word;
                memcpy(&word, (const uint8_t *)out + ((size_t)t * 3u + k) * 2u, sizeof(word));
                v[k] = word;
            } else
                memcpy(&v[k], (const uint8_t *)out + ((size_t)t * 3u + k) * 4u, sizeof(v[k]));
        }
        for (uint32_t k = 0; k < 3; ++k)
            list[(size_t)t * 4u + k] = (uint16_t)(p->gather ? 3u * t + k : v[k]);
        uint16_t flags = 0x0700u; /* HW-RASTER-005 */
        if (p->edge_data) {
            flags = 0;
            for (uint32_t k = 0; k < 3; ++k) {
                const uint64_t original = (uint64_t)v[k] + p->first_vertex;
                const uint8_t *value = p->edge_data + (original - p->edge_first) * p->edge_stride;
                bool enabled;
                if (p->edge_float) {
                    float f;
                    memcpy(&f, value, sizeof(f));
                    enabled = f != 0.0f;
                } else
                    enabled = *value != 0;
                if (enabled)
                    flags |= (uint16_t)(0x0100u << k);
            }
        }
        if (p->quads)
            flags &= t & 1u ? 0x0300u : 0x0500u; /* HW-RASTER-005 */
        if (p->polygon) {
            const uint32_t tri = p->polygon_first + t;
            const uint16_t mask = 0x0100u | (tri == 0 ? 0x0400u : 0) |
                                  (tri + 1u == p->polygon_triangles ? 0x0200u : 0);
            flags &= mask; /* HW-RASTER-005: polygon boundary, no fan diagonals */
        }
        if (turned)
            flags = (uint16_t)((flags << 1 | flags >> 2) & 0x0700u); /* HW-RASTER-005 */
        list[(size_t)t * 4u + 3u] = flags;
    }
}

static uint32_t whole(const struct poulsback_index_plan *p)
{
    return p->quads ? 6u : mesa_vertices_per_prim(p->list);
}

/* An EDGETRIS list takes 8 bytes a triangle, 12 when its conversion writes 32-bit indices first. */
static uint64_t stream_bytes(bool edges, uint32_t count, uint32_t size)
{
    return edges ? (uint64_t)count / 3u * (size == 2 ? 8u : 12u) : (uint64_t)count * size;
}

/* Makes P canonical: 32-bit list indices the plan owns, from source START. */
static int indices_canonical(struct poulsback_index_plan *p, const struct pipe_draw_info *info,
                             bool unaligned, uint32_t start)
{
    const uint64_t output_bytes = (uint64_t)p->output_count * 4u;
    const uint64_t input_bytes = unaligned ? (uint64_t)p->input_count * info->index_size : 0u;
    const uint64_t bytes = output_bytes + input_bytes;
    if (bytes > SIZE_MAX)
        return -EOVERFLOW;
    p->canonical = malloc((size_t)bytes);
    if (!p->canonical)
        return -ENOMEM;
    const void *indices = p->indices;
    if (unaligned) {
        uint8_t *copy = (uint8_t *)p->canonical + (size_t)output_bytes;
        memcpy(copy, (const uint8_t *)indices + (size_t)start * info->index_size,
               (size_t)input_bytes);
        indices = copy;
        start = 0;
    }
    indices_convert(p, indices, start, p->canonical);
    if (p->size == 2)
        for (uint32_t i = p->output_count; i; --i) {
            uint16_t word;
            memcpy(&word, (const uint8_t *)p->canonical + (size_t)(i - 1u) * 2u, sizeof(word));
            p->canonical[i - 1u] = word;
        }
    p->size = 4;
    p->direct = false;
    return 0;
}

/* -EOPNOTSUPP: a range past its buffer. */
static int index_source(const struct pipe_draw_info *info,
                        const struct pipe_draw_start_count_bias *d, unsigned count,
                        const void **indices, struct pipe_resource **resource)
{
    size_t bytes;
    if (info->has_user_indices) {
        *indices = info->index.user;
        bytes = ((size_t)d->start + count) * info->index_size;
    } else {
        *resource = info->index.resource;
        const int e = poulsback_resource_buffer_borrow(*resource, indices, &bytes);
        if (e)
            return e;
    }
    if (!*indices || ((uint64_t)d->start + count) * info->index_size > bytes)
        return -EOPNOTSUPP; /* an index range beyond its buffer: the draw is skipped */
    return 0;
}

static int index_range(const struct pipe_draw_info *info,
                       const struct pipe_draw_start_count_bias *d, unsigned count,
                       const void **indices, struct pipe_resource **resource, uint32_t *low,
                       uint32_t *high)
{
    const int e = index_source(info, d, count, indices, resource);
    if (e)
        return e;
    /* a buffer's long range is scanned once until its next CPU write */
    struct poulsback_index_range range = {info->index_size, d->start, count};
    const bool kept = !info->has_user_indices && count >= POULSBACK_INDEX_RANGE_MIN;
    uint32_t writes = 0;
    if (!kept || !poulsback_resource_index_range(*resource, &range, &writes)) {
        poulsback_index_bounds((const uint8_t *)*indices + (size_t)d->start * info->index_size,
                               info->index_size, count, &range.low, &range.high);
        if (kept)
            poulsback_resource_index_range_keep(*resource, &range, writes);
    }
    *low = range.low, *high = range.high;
    return 0;
}

/* Vertices FIRST to LAST's rows; NULL: not all in the buffer, or it cannot be read now. */
static const uint8_t *element_rows(const struct poulsback_context *c,
                                   const struct pipe_vertex_element *element, int64_t first,
                                   int64_t last, uint64_t size)
{
    const struct pipe_vertex_buffer *vb = &c->vb[element->vertex_buffer_index];
    const void *data = NULL;
    size_t bytes = 0;
    if (vb->is_user_buffer) {
        data = vb->buffer.user;
        bytes = UINTPTR_MAX - (uintptr_t)data;
    }
    const uint64_t origin = (uint64_t)vb->buffer_offset + element->src_offset;
    const uint64_t stride = element->src_stride;
    if (first < 0 || last < first || (stride && (uint64_t)last > (UINT64_MAX - origin) / stride))
        return NULL;
    const uint64_t start = origin + (uint64_t)first * stride;
    const uint64_t end = origin + (uint64_t)last * stride;
    if (!vb->is_user_buffer && (!vb->buffer.resource || end > UINT64_MAX - size ||
                                poulsback_resource_buffer_fetch_borrow(vb->buffer.resource, start,
                                                                       end + size, &data, &bytes)))
        return NULL;
    if (!data || end > bytes || size > bytes - end)
        return NULL;
    return (const uint8_t *)data + start;
}

/* INPUT's element when its x and y are floats of a bound buffer without a divisor, else NULL. */
static const struct pipe_vertex_element *float_xy_element(const struct poulsback_context *c,
                                                          unsigned input)
{
    const struct state *ve = c->bound[ELEMENTS];
    if (!ve || input >= ve->u.ve.count)
        return NULL;
    const struct pipe_vertex_element *element = &ve->u.ve.element[input];
    return element->vertex_buffer_index < c->vb_count && !element->instance_divisor &&
                   (element->src_format == PIPE_FORMAT_R32G32_FLOAT ||
                    element->src_format == PIPE_FORMAT_R32G32B32_FLOAT ||
                    element->src_format == PIPE_FORMAT_R32G32B32A32_FLOAT)
               ? element
               : NULL;
}

/* Widens the box from LOW to HIGH to hold the N floats of V. A NaN widens it to everything: no box
 * holds it. */
static void widen(const float *v, unsigned n, float *low, float *high)
{
    for (unsigned k = 0; k < n; k++) {
        if (v[k] != v[k])
            low[k] = -INFINITY, high[k] = INFINITY;
        low[k] = v[k] < low[k] ? v[k] : low[k];
        high[k] = v[k] > high[k] ? v[k] : high[k];
    }
}

/* The vertices FIRST to LAST that D, which is not empty, can fetch; INDICES stays NULL without. */
static bool draw_span(const struct pipe_draw_info *info, const struct pipe_draw_start_count_bias *d,
                      const void **indices, int64_t *first, int64_t *last)
{
    uint32_t low = d->start, high = d->start + d->count - 1u;
    struct pipe_resource *resource = NULL;
    if (info->index_size && index_range(info, d, d->count, indices, &resource, &low, &high))
        return false;
    const int64_t bias = info->index_size ? d->index_bias : 0;
    *first = (int64_t)low + bias, *last = (int64_t)high + bias;
    return true;
}

int poulsback_vertex_input_bounds(struct poulsback_context *c, const struct pipe_draw_info *info,
                                  const struct pipe_draw_start_count_bias *draws, unsigned n,
                                  unsigned input, uint32_t cap, float low[2], float high[2],
                                  uint32_t *scanned)
{
    const struct pipe_vertex_element *element = float_xy_element(c, input);
    *scanned = 0;
    low[0] = low[1] = INFINITY, high[0] = high[1] = -INFINITY;
    if (!element)
        return -EOPNOTSUPP;
    for (unsigned i = 0; i < n; i++) {
        const struct pipe_draw_start_count_bias *d = &draws[i];
        const void *indices = NULL;
        int64_t first, last;
        if (!d->count)
            continue;
        if (!draw_span(info, d, &indices, &first, &last))
            return -EOPNOTSUPP;
        if (last >= first && (uint64_t)(last - first) >= cap - *scanned)
            return -E2BIG;
        const uint8_t *rows = element_rows(c, element, first, last, 8u);
        if (!rows)
            return -EOPNOTSUPP;
        for (int64_t v = 0; v <= last - first; v++) {
            float st[2];
            memcpy(st, rows + (uint64_t)v * element->src_stride, sizeof(st));
            widen(st, 2, low, high);
        }
        *scanned += (uint32_t)(last - first + 1);
    }
    return 0;
}

bool poulsback_vertex_input_level(struct poulsback_context *c, const struct pipe_draw_info *info,
                                  const uint8_t *modes,
                                  const struct pipe_draw_start_count_bias *draws, unsigned n,
                                  unsigned input, unsigned axis, float value)
{
    const struct pipe_vertex_element *element = float_xy_element(c, input);
    for (unsigned i = 0; i < n; i++) {
        const struct pipe_draw_start_count_bias *d = &draws[i];
        const enum mesa_prim mode = modes ? (enum mesa_prim)modes[i] : info->mode;
        const void *indices = NULL;
        const uint8_t *rows = NULL;
        int64_t from, to;
        if (!d->count)
            continue;
        if (!element || !draw_span(info, d, &indices, &from, &to) ||
            !(rows = element_rows(c, element, from, to, 8u)))
            return true;
        /* the last vertices, the newest in bit 0, and the first: set where the value is VALUE */
        unsigned last = 0;
        bool first = false;
        for (unsigned k = 0; k < d->count; k++) {
            const int64_t v =
                indices ? (int64_t)poulsback_index_at(indices, info->index_size, d->start + k) +
                              d->index_bias
                        : from + k;
            float at;
            if (v < from || v > to) /* another thread wrote the index meanwhile */
                return true;
            memcpy(&at, rows + (uint64_t)(v - from) * element->src_stride + axis * 4u, sizeof(at));
            last = last << 1 | (at == value);
            first = k ? first : last;
            bool level;
            switch (mode) {
            case MESA_PRIM_TRIANGLES:
                level = k % 3u == 2u && (last & 7u) == 7u;
                break;
            case MESA_PRIM_TRIANGLE_STRIP:
                level = (last & 7u) == 7u;
                break;
            case MESA_PRIM_TRIANGLE_FAN:
            case MESA_PRIM_POLYGON:
                level = k >= 2u && first && (last & 3u) == 3u;
                break;
            case MESA_PRIM_QUADS:
                level = k % 4u == 3u && util_bitcount(last & 15u) >= 3;
                break;
            case MESA_PRIM_QUAD_STRIP:
                level = k % 2u && util_bitcount(last & 15u) >= 3;
                break;
            default:
                level = last & 1u;
            }
            if (level)
                return true;
        }
    }
    return false;
}

int poulsback_vertex_input_xy(struct poulsback_context *c, const struct pipe_draw_info *info,
                              const struct pipe_draw_start_count_bias *d, unsigned input,
                              unsigned count, float xy[][2])
{
    const struct pipe_vertex_element *element = float_xy_element(c, input);
    if (!element || d->count != count)
        return -EOPNOTSUPP;
    const void *indices = NULL;
    if (info->index_size) {
        struct pipe_resource *resource = NULL;
        if (index_source(info, d, count, &indices, &resource))
            return -EOPNOTSUPP;
    }
    int64_t row[6], low = INT64_MAX, high = INT64_MIN;
    if (count > ARRAY_SIZE(row))
        return -EOPNOTSUPP;
    for (unsigned k = 0; k < count; k++) {
        row[k] = indices ? (int64_t)poulsback_index_at(indices, info->index_size, d->start + k) +
                               d->index_bias
                         : (int64_t)d->start + k;
        low = MIN2(low, row[k]), high = MAX2(high, row[k]);
    }
    const uint8_t *rows = element_rows(c, element, low, high, 8u);
    if (!rows)
        return -EOPNOTSUPP;
    for (unsigned k = 0; k < count; k++)
        memcpy(xy[k], rows + (uint64_t)(row[k] - low) * element->src_stride, 2u * sizeof(float));
    return 0;
}

bool poulsback_vertex_rect_corners(enum mesa_prim mode, const float xy[][2], const float low[2],
                                   const float high[2], unsigned corner[6])
{
    static const uint8_t triangles[3][2][3] = {
        {{0, 1, 2}, {3, 4, 5}}, {{0, 1, 2}, {1, 2, 3}}, {{0, 1, 2}, {0, 2, 3}}};
    const unsigned form = mode == MESA_PRIM_TRIANGLES        ? 0u
                          : mode == MESA_PRIM_TRIANGLE_STRIP ? 1u
                                                             : 2u;
    const unsigned count = form ? 4u : 6u;
    unsigned missing[2];
    for (unsigned k = 0; k < count; k++) {
        if ((xy[k][0] != low[0] && xy[k][0] != high[0]) ||
            (xy[k][1] != low[1] && xy[k][1] != high[1]))
            return false;
        corner[k] = (xy[k][0] == high[0]) | (unsigned)(xy[k][1] == high[1]) << 1;
    }
    for (unsigned t = 0; t < 2u; t++) {
        unsigned seen = 0, sum = 0;
        for (unsigned v = 0; v < 3u; v++) {
            seen |= 1u << corner[triangles[form][t][v]];
            sum += corner[triangles[form][t][v]];
        }
        if (util_bitcount(seen) != 3u)
            return false;
        missing[t] = 6u - sum; /* the corners 0 to 3 add up to 6 */
    }
    /* the two halves of one diagonal miss opposite corners: together all four */
    return (missing[0] ^ missing[1]) == 3u;
}

/* The components the element lacks are 0, 0, 0, 1; false where the CPU cannot read it. */
static bool rect_element_row(const struct poulsback_context *c,
                             const struct pipe_vertex_element *element, int64_t row, float out[4])
{
    const unsigned n = util_format_get_nr_components(element->src_format);
    const uint8_t *data = element_rows(c, element, row, row, 4u * n);
    if (!data)
        return false;
    out[0] = out[1] = out[2] = 0.0f, out[3] = 1.0f;
    memcpy(out, data, 4u * n);
    return true;
}

static bool rect_float_element(const struct pipe_vertex_element *e, unsigned vb_count)
{
    return e->vertex_buffer_index < vb_count && !e->instance_divisor &&
           (e->src_format == PIPE_FORMAT_R32_FLOAT || e->src_format == PIPE_FORMAT_R32G32_FLOAT ||
            e->src_format == PIPE_FORMAT_R32G32B32_FLOAT ||
            e->src_format == PIPE_FORMAT_R32G32B32A32_FLOAT) &&
           3u * e->src_stride + e->src_offset + 16u <= POULSBACK_RECT_ROW_BYTES;
}

int poulsback_vertex_rect_read(struct poulsback_context *c, const struct pipe_draw_info *info,
                               const struct pipe_draw_start_count_bias *d, unsigned position,
                               float w, uint32_t clamped, uint32_t same,
                               const struct pipe_viewport_state *vp,
                               struct poulsback_vertex_rect *out)
{
    const struct state *ve = c->bound[ELEMENTS];
    const unsigned count = info->mode == MESA_PRIM_TRIANGLES ? 6u : 4u;
    if (!ve || position >= ve->u.ve.count || ve->u.ve.count > SGX535_VERTEX_INPUTS ||
        info->instance_count != 1 || d->count != count ||
        (info->mode != MESA_PRIM_TRIANGLES && info->mode != MESA_PRIM_TRIANGLE_STRIP &&
         info->mode != MESA_PRIM_TRIANGLE_FAN) ||
        !(w >= 0.0f))
        return -EOPNOTSUPP;
    const bool w_input = w == 0.0f;
    for (unsigned e = 0; e < ve->u.ve.count; e++)
        if (!rect_float_element(&ve->u.ve.element[e], c->vb_count))
            return -EOPNOTSUPP;
    const void *indices = NULL;
    struct pipe_resource *resource = NULL;
    if (info->index_size && index_source(info, d, count, &indices, &resource))
        return -EOPNOTSUPP;
    float xy[6][2];
    float values[6][SGX535_VERTEX_INPUTS][4];
    for (unsigned k = 0; k < count; k++) {
        const int64_t row =
            indices ? (int64_t)poulsback_index_at(indices, info->index_size, d->start + k) +
                          d->index_bias
                    : (int64_t)d->start + k;
        for (unsigned e = 0; e < ve->u.ve.count; e++)
            if (!rect_element_row(c, &ve->u.ve.element[e], row, values[k][e]))
                return -EOPNOTSUPP;
        /* a w the program takes from the input: one positive value at every vertex */
        if (w_input && (k ? values[k][position][3] != w : !((w = values[k][position][3]) > 0.0f)))
            return -EOPNOTSUPP;
        for (unsigned a = 0; a < 2u; a++) {
            xy[k][a] = values[k][position][a] / w * vp->scale[a] + vp->translate[a];
            if (!isfinite(xy[k][a]))
                return -EOPNOTSUPP;
        }
    }
    float lo[2] = {xy[0][0], xy[0][1]}, hi[2] = {xy[0][0], xy[0][1]};
    for (unsigned k = 1; k < count; k++)
        for (unsigned a = 0; a < 2u; a++)
            lo[a] = MIN2(lo[a], xy[k][a]), hi[a] = MAX2(hi[a], xy[k][a]);
    if (!(lo[0] < hi[0]) || !(lo[1] < hi[1]))
        return -EOPNOTSUPP;
    unsigned corner[6], seen = 0, at[4] = {0};
    if (!poulsback_vertex_rect_corners(info->mode, xy, lo, hi, corner))
        return -EOPNOTSUPP;
    /* the first triangle's winding in window coordinates: the replayed fan keeps it */
    out->reversed = (xy[1][0] - xy[0][0]) * (xy[2][1] - xy[0][1]) -
                        (xy[1][1] - xy[0][1]) * (xy[2][0] - xy[0][0]) <
                    0.0f;
    for (unsigned k = 0; k < count; k++) {
        if (seen >> corner[k] & 1u) {
            if (memcmp(values[k], values[at[corner[k]]], sizeof(values[k][0]) * ve->u.ve.count))
                return -EOPNOTSUPP;
        } else {
            seen |= 1u << corner[k];
            at[corner[k]] = k;
        }
    }
    /* affine attributes: the fourth corner's values follow from the other three */
    for (unsigned e = 0; e < ve->u.ve.count; e++)
        for (unsigned j = 0; j < 4u; j++) {
            const float v00 = values[at[0]][e][j], v10 = values[at[1]][e][j],
                        v01 = values[at[2]][e][j], v11 = values[at[3]][e][j];
            const float scale = fabsf(v00) + fabsf(v10) + fabsf(v01) + fabsf(v11);
            if (!(fabsf(v00 + v11 - v10 - v01) <= 1e-5f * scale + 1e-6f))
                return -EOPNOTSUPP;
            /* a clamped copy clamps at the new corners: exact where it is the same at every
             * vertex (Mesa's raster colour) or never clamps */
            const bool equal = v00 == v10 && v00 == v01 && v00 == v11;
            if (same >> e & 1u && !equal)
                return -EOPNOTSUPP;
            if (clamped >> e & 1u && !equal &&
                !(MIN2(MIN2(v00, v10), MIN2(v01, v11)) >= 0.0f &&
                  MAX2(MAX2(v00, v10), MAX2(v01, v11)) <= 1.0f))
                return -EOPNOTSUPP;
            out->value[e][0][j] = v00, out->value[e][1][j] = v10, out->value[e][2][j] = v01;
        }
    out->x0 = lo[0], out->y0 = lo[1], out->x1 = hi[0], out->y1 = hi[1];
    out->elements = ve->u.ve.count;
    out->position = position;
    out->w = w;
    return 0;
}

static float rect_value(const struct poulsback_vertex_rect *r, unsigned e, unsigned k, float x,
                        float y)
{
    const float u = (x - r->x0) / (r->x1 - r->x0), v = (y - r->y0) / (r->y1 - r->y0);
    const float *a = r->value[e][0], *b = r->value[e][1], *d = r->value[e][2];
    return a[k] + u * (b[k] - a[k]) + v * (d[k] - a[k]);
}

void poulsback_vertex_rect_rows(const struct poulsback_context *c,
                                const struct poulsback_vertex_rect *r,
                                const struct pipe_viewport_state *vp, const float win[4],
                                uint8_t rows[][POULSBACK_RECT_ROW_BYTES], uint32_t *used)
{
    const struct state *ve = c->bound[ELEMENTS];
    /* the fan (x0, y0), (x1, y0), (x1, y1), (x0, y1) winds positively; reversed, the other way */
    const float corner[4][2] = {{win[0], win[1]},
                                {r->reversed ? win[0] : win[2], r->reversed ? win[3] : win[1]},
                                {win[2], win[3]},
                                {r->reversed ? win[2] : win[0], r->reversed ? win[1] : win[3]}};
    *used = 0;
    for (unsigned e = 0; e < r->elements; e++) {
        const struct pipe_vertex_element *element = &ve->u.ve.element[e];
        const unsigned b = element->vertex_buffer_index,
                       n = util_format_get_nr_components(element->src_format);
        if (!(*used >> b & 1u))
            memset(rows[b], 0, POULSBACK_RECT_ROW_BYTES);
        *used |= 1u << b;
        for (unsigned k = 0; k < 4u; k++) {
            float value[4];
            for (unsigned j = 0; j < n; j++)
                value[j] = rect_value(r, e, j, corner[k][0], corner[k][1]);
            /* the position at the corner exactly: window coordinates back through the viewport */
            if (e == r->position)
                for (unsigned a = 0; a < 2u; a++)
                    value[a] = (corner[k][a] - vp->translate[a]) / vp->scale[a] * r->w;
            memcpy(rows[b] + (size_t)k * element->src_stride + element->src_offset, value, 4u * n);
        }
    }
}

/* Before the indices are rebased. */
static int edge_source(struct poulsback_context *c, const struct pipe_draw_info *info,
                       const struct pipe_draw_start_count_bias *draw,
                       struct poulsback_index_plan *p)
{
    const struct poulsback_vertex_shader *vs = c->bound[VS] ? c->bound[VS]->u.vs.gpu : NULL;
    if (!p->edges || !vs || !vs->edge_flags || !poulsback_edge_flags_apply(info->mode))
        return 0;
    const int input = poulsback_vertex_shader_edge_input(vs);
    if (input < 0 || !c->bound[ELEMENTS] || (unsigned)input >= c->bound[ELEMENTS]->u.ve.count)
        return -EOPNOTSUPP;
    const struct pipe_vertex_element *element = &c->bound[ELEMENTS]->u.ve.element[input];
    if (element->vertex_buffer_index >= c->vb_count || element->instance_divisor ||
        (element->src_format != PIPE_FORMAT_R8_UNORM &&
         element->src_format != PIPE_FORMAT_R8_USCALED &&
         element->src_format != PIPE_FORMAT_R32_FLOAT))
        return -EOPNOTSUPP;
    const int64_t bias = info->index_size ? draw->index_bias : 0;
    const uint8_t *rows = element_rows(c, element, (int64_t)p->low + bias, (int64_t)p->high + bias,
                                       element->src_format == PIPE_FORMAT_R32_FLOAT ? 4u : 1u);
    if (!rows)
        return -EOPNOTSUPP;
    p->edge_data = rows;
    p->edge_stride = element->src_stride;
    p->edge_first = p->low;
    p->edge_float = element->src_format == PIPE_FORMAT_R32_FLOAT;
    return 0;
}

static void index_bounds_check(const struct poulsback_index_plan *p, unsigned size)
{
    uint32_t low, high;
    poulsback_index_bounds((const uint8_t *)p->indices + (size_t)p->start * size, size,
                           p->input_count, &low, &high);
    if (low != p->low || high != p->high) {
        fprintf(stderr, "poulsback: indices %u to %u, stated as %u to %u\n", low, high, p->low,
                p->high);
        abort();
    }
}

/* No stream write, buffer use or open frame. */
int poulsback_vertex_indices_prepare(struct poulsback_context *c, const struct pipe_draw_info *info,
                                     const struct pipe_draw_start_count_bias *d,
                                     struct poulsback_index_plan *p)
{
    const enum mesa_prim list = u_reduced_prim(info->mode);
    const unsigned hw = 1u << list;
    const unsigned pv = info->mode == MESA_PRIM_POLYGON ? PV_FIRST
                        : info->mode == MESA_PRIM_QUADS || info->mode == MESA_PRIM_QUAD_STRIP
                            ? PV_LAST
                        : c->bound[RASTER]->u.raster.flatshade_first ? PV_FIRST
                                                                     : PV_LAST;
    enum mesa_prim prim;
    int e;
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    *p = (struct poulsback_index_plan){.start = d->start,
                                       .input_count = d->count,
                                       .list = list,
                                       .strip = info->mode == MESA_PRIM_TRIANGLE_STRIP,
                                       .edges = list == MESA_PRIM_TRIANGLES &&
                                                !poulsback_polygon_fill_only(rs)};
    p->quads = p->edges && (info->mode == MESA_PRIM_QUADS || info->mode == MESA_PRIM_QUAD_STRIP);
    p->polygon = p->edges && info->mode == MESA_PRIM_POLYGON;
    if (p->edges && !p->quads && !p->polygon && info->mode != MESA_PRIM_TRIANGLES &&
        info->mode != MESA_PRIM_TRIANGLE_STRIP && info->mode != MESA_PRIM_TRIANGLE_FAN)
        return -EOPNOTSUPP;
    /* Mesa's converters step in whole primitives and keep the count of a tail
     * they cannot use (u_index_count_converted_indices): they see only whole ones. */
    if (!u_trim_pipe_prim(info->mode, &p->input_count))
        return 1;
    const unsigned count = p->input_count;
    if (!info->index_size) {
        e = generated_indices(p, info->mode, pv);
        if (e)
            return e;
        p->low = d->start, p->high = d->start + count - 1u;
    } else {
        enum indices_mode mode;
        /* A robust context's draw reads its own copy: no later write changes the indices that were
         * checked. */
        if (c->robust_access) {
            const size_t bytes = (size_t)count * info->index_size;
            e = index_source(info, d, count, &p->indices, &p->resource);
            if (!e && !(p->snapshot = malloc(bytes)))
                e = -ENOMEM;
            if (!e) {
                memcpy(p->snapshot,
                       (const uint8_t *)p->indices + (size_t)p->start * info->index_size, bytes);
                poulsback_index_bounds(p->snapshot, info->index_size, count, &p->low, &p->high);
                p->indices = p->snapshot, p->start = 0;
            }
        } else if (info->index_bounds_valid && count == d->count) {
            e = index_source(info, d, count, &p->indices, &p->resource);
            p->low = info->min_index, p->high = info->max_index;
            if (POULSBACK_SELFCHECK && !e)
                index_bounds_check(p, info->index_size);
        } else {
            e = index_range(info, d, count, &p->indices, &p->resource, &p->low, &p->high);
        }
        if (e)
            return e;
        mode = u_index_translator(hw, info->mode, info->index_size, count, pv, PV_LAST, 0, &prim,
                                  &p->size, &p->output_count, &p->translate);
        if (mode == U_TRANSLATE_ERROR || prim != list)
            return -EOPNOTSUPP;
        /* The GPU reads the buffer's own bytes: a later write renames or waits
         * (poulsback_resource_buffer_read), and only an unsynchronised map reaches the queued
         * draw. */
        p->direct = mode == U_TRANSLATE_MEMCPY && !info->has_user_indices &&
                    info->index_size != 1 && !c->robust_access;
    }
    p->count = p->output_count;
    p->polygon_triangles = p->polygon ? p->output_count / 3u : 0;
    e = edge_source(c, info, d, p);
    if (e)
        return e;
    /* The PDS multiplies the index's low sixteen bits: indices past 0xffff whose range fits sixteen
     * bits are rebased. */
    const bool unaligned = info->has_user_indices && info->index_size > 1u &&
                           ((uintptr_t)p->indices & (info->index_size - 1u));
    if (!unaligned && p->high > 0xffffu && p->high - p->low <= 0xffffu) {
        p->first_vertex = p->low;
        p->high -= p->low;
        p->low = 0;
        p->direct = false;
        if (!info->index_size) {
            p->start -= p->first_vertex;
            e = generated_indices(p, info->mode, pv);
            if (e)
                return e;
        }
    }
    if (unaligned || p->high > 0xffffu) {
        if (!unaligned && p->size != 4)
            return -EOVERFLOW;
        return indices_canonical(p, info, unaligned, p->start);
    }
    /* an EDGETRIS list interleaves its flags: neither the shared sequence nor the source buffer */
    if (p->edges)
        p->sequence = p->direct = false;
    if (!p->sequence && !p->direct) {
        uint64_t bytes = stream_bytes(p->edges, p->output_count, p->size);
        if (bytes > POULSBACK_FRAME_VERTEX_BYTES)
            return -E2BIG;
        p->stream_bytes = (uint32_t)bytes;
    }
    return 0;
}

/* A canonical list holds whole primitives, already rotated for the provoking vertex. */
int poulsback_vertex_indices_slice(const struct poulsback_index_plan *p, uint32_t offset,
                                   struct poulsback_index_plan *slice)
{
    if (offset >= p->count)
        return 1;
    if (!p->canonical) {
        if (offset)
            return -EINVAL;
        *slice = *p;
        return 0;
    }
    const uint32_t per = whole(p);
    const uint32_t limit = p->limit ? p->limit : 65536u / per * per;
    if (offset % per)
        return -EINVAL;
    const uint32_t count = p->count - offset < limit ? p->count - offset : limit;
    uint32_t low, high;
    const uint32_t *indices = p->canonical + offset;
    poulsback_index_bounds(indices, 4, count, &low, &high);
    *slice = (struct poulsback_index_plan){.indices = indices,
                                           .list = p->list,
                                           .input_count = count,
                                           .output_count = count,
                                           .count = count,
                                           .first_vertex = low,
                                           .high = high - low,
                                           .size = 4,
                                           .edges = p->edges,
                                           .quads = p->quads,
                                           .polygon = p->polygon,
                                           .polygon_first = p->polygon_first + offset / 3u,
                                           .polygon_triangles = p->polygon_triangles,
                                           .edge_data = p->edge_data,
                                           .edge_stride = p->edge_stride,
                                           .edge_first = p->edge_first,
                                           .edge_float = p->edge_float};
    /* the list of a polygon whose faces have different modes is never split and names 65536 rows:
     * a larger polygon keeps its own, and its cut corners mix their colours */
    if (!p->edges || count <= 65536u) {
        slice->provoking = p->provoking;
        slice->flat = !offset && count == p->count ? p->flat : NULL;
    }
    enum mesa_prim prim;
    const enum indices_mode mode =
        u_index_translator(1u << p->list, p->list, 4, count, PV_LAST, PV_LAST, 0, &prim,
                           &slice->size, &slice->output_count, &slice->translate);
    if (mode != U_TRANSLATE_MEMCPY || prim != p->list || slice->output_count != count)
        return -EOPNOTSUPP;
    slice->stream_bytes = (uint32_t)stream_bytes(p->edges, count, slice->size);
    if (slice->provoking || high - low > 0xffffu)
        poulsback_vertex_indices_gather(slice);
    return 0;
}

void poulsback_vertex_indices_gather(struct poulsback_index_plan *slice)
{
    slice->gather = slice->indices;
    slice->span = slice->high; /* low is 0: the slice was rebased by its lowest row */
    slice->high = slice->count - 1u;
    if (slice->edges) /* its list counts the rows beside the flags (edge_list) */
        return;
    slice->size = 2;
    slice->sequence = true;
    slice->stream_bytes = 0;
}

/* Canonical rows are source rows: the base that the rebasing removed comes back. */
static int indices_canonical_once(struct poulsback_index_plan *p, const struct pipe_draw_info *info)
{
    if (p->canonical)
        return 0;
    int e = indices_canonical(p, info, false, p->start);
    if (!e && !info->index_size)
        for (uint32_t i = 0; i < p->output_count; ++i)
            p->canonical[i] += p->first_vertex;
    return e;
}

/* A polygon is one primitive even though its boundary has a fan. */
int poulsback_vertex_indices_per_primitive(struct poulsback_index_plan *p,
                                           const struct pipe_draw_info *info)
{
    if (!p->count)
        return -EINVAL;
    int e = indices_canonical_once(p, info);
    if (!e)
        p->limit = p->polygon ? p->count : whole(p);
    return e;
}

/* memcmp for a colour's or a normal's bytes: the usual sizes compile to loads, not to a call. */
static bool same_bytes(const uint8_t *a, const uint8_t *b, uint32_t bytes)
{
    switch (bytes) {
    case 4:
        return !memcmp(a, b, 4);
    case 12:
        return !memcmp(a, b, 12);
    case 16:
        return !memcmp(a, b, 16);
    default:
        return !memcmp(a, b, bytes);
    }
}

/* The bytes of one element in a run of rows; ROW NULL: the CPU cannot read them. */
struct flat_rows {
    const uint8_t *row;
    uint32_t bytes, stride;
};
/* Takes the lowest element out of MOVING: its rows FIRST to LAST. */
static struct flat_rows flat_rows(const struct poulsback_context *c, uint32_t *moving,
                                  int64_t first, int64_t last)
{
    const struct state *ve = c->bound[ELEMENTS];
    const int i = u_bit_scan(moving);
    const struct pipe_vertex_element *element = &ve->u.ve.element[i];
    const uint32_t bytes = ve->u.ve.bytes[i];
    return (struct flat_rows){element_rows(c, element, first, last, bytes), bytes,
                              element->src_stride};
}

/* Whether each element of MOVING reads the same bytes at every corner of P's primitives as at the
 * provoking one. False when the CPU cannot read them. */
static bool provoking_equal(const struct poulsback_context *c, const struct poulsback_index_plan *p,
                            uint32_t moving, int64_t bias)
{
    const uint32_t per = mesa_vertices_per_prim(p->list);
    uint32_t low, high;
    poulsback_index_bounds(p->canonical, 4, p->count, &low, &high);
    while (moving) {
        const struct flat_rows r = flat_rows(c, &moving, (int64_t)low + bias, (int64_t)high + bias);
        for (uint32_t t = 0; r.row && t < p->count; t += per) {
            const uint8_t *last = r.row + (size_t)(p->canonical[t + per - 1u] - low) * r.stride;
            for (uint32_t k = 0; k + 1u < per; ++k)
                if (!same_bytes(r.row + (size_t)(p->canonical[t + k] - low) * r.stride, last,
                                r.bytes))
                    return false;
        }
        if (!r.row)
            return false;
    }
    return true;
}

/* Whether each element of MOVING reads the same bytes in every row from P's lowest to its highest:
 * then at every corner too, without a list. False past POULSBACK_FLAT_SCAN rows, whose verdict the
 * cache keeps, and for more rows than corners, where the list reads fewer. A row in between that no
 * index names is compared as well: at worst it sends the draw to the list. */
static bool rows_equal(const struct poulsback_context *c, const struct poulsback_index_plan *p,
                       uint32_t moving, int64_t bias)
{
    const uint32_t span = p->high - p->low;
    const int64_t first = (int64_t)p->low + p->first_vertex + bias;
    if (span >= POULSBACK_FLAT_SCAN || span >= p->count)
        return false;
    while (moving) {
        const struct flat_rows r = flat_rows(c, &moving, first, first + span);
        if (!r.row)
            return false;
        for (uint32_t k = 1; k <= span; k++)
            if (!same_bytes(r.row + (size_t)k * r.stride, r.row, r.bytes))
                return false;
    }
    return true;
}

/* The bounds of the rows FIRST to LAST of a float ELEMENT: components 0 to 3, a missing one 0 or, w,
 * 1. A NaN or an infinity makes the box hold everything. False when the CPU cannot read them. */
static bool rows_bounds(const struct poulsback_context *c,
                        const struct pipe_vertex_element *element, int64_t first, int64_t last,
                        struct poulsback_flat_bounds *b)
{
    const unsigned n = util_format_get_nr_components(element->src_format);
    const size_t stride = element->src_stride, count = (size_t)(last - first) + 1u;
    const uint8_t *rows = element_rows(c, element, first, last, 4u * n);
    float centre[4], longest = 0.0f;
    if (!rows)
        return false;
    for (unsigned k = 0; k < 4u; k++) { /* one component at a time: all in registers */
        float low = INFINITY, high = -INFINITY, zero = 0.0f, v;
        for (size_t row = 0; k < n && row < count; row++) {
            memcpy(&v, rows + row * stride + 4u * k, 4);
            low = v < low ? v : low;
            high = v > high ? v : high;
            zero += v * 0.0f;
        }
        if (k >= n)
            low = high = k == 3u ? 1.0f : 0.0f;
        if (zero != 0.0f)
            low = -INFINITY, high = INFINITY;
        b->low[k] = low, b->high[k] = high;
        centre[k] = 0.5f * low + 0.5f * high;
    }
    for (size_t row = 0; row < count; row++) {
        float v[4] = {centre[0], centre[1], centre[2], centre[3]};
        memcpy(v, rows + row * stride, 8);
        if (n > 2u)
            memcpy(v + 2, rows + row * stride + 8u, 4);
        if (n > 3u)
            memcpy(v + 3, rows + row * stride + 12u, 4);
        const float x = v[0] - centre[0], y = v[1] - centre[1], z = v[2] - centre[2],
                    w = v[3] - centre[3], square = x * x + y * y + z * z + w * w;
        longest = square > longest ? square : longest;
    }
    /* squares below F32's normal range lose the distance: then the box alone decides */
    b->radius =
        longest < FLT_MIN && memcmp(b->low, b->high, sizeof(b->low)) ? INFINITY : sqrtf(longest);
    return true;
}

/* Whether the clip coordinates M gives every point within B lie inside each plane of the view
 * volume (GL 2.1 2.12), by a margin far above what F32 rounding or the clipper's own can move them.
 * A plane's distance is affine in the input: over the box its least value is at the corner that the
 * signs of its factors name, over the ball at the radius against them. */
static bool bounds_inside(const float m[4][5], const struct poulsback_flat_bounds *b)
{
    for (unsigned plane = 0; plane < 6u; plane++) {
        const float *axis = m[plane >> 1];
        const float sign = plane & 1u ? -1.0f : 1.0f;
        float centre = m[3][4] + sign * axis[4], size = fabsf(m[3][4]) + fabsf(axis[4]);
        float reach = 0.0f, square = 0.0f;
        for (unsigned k = 0; k < 4u; k++) {
            const float factor = m[3][k] + sign * axis[k], half = 0.5f * (b->high[k] - b->low[k]);
            centre += factor * (0.5f * b->low[k] + 0.5f * b->high[k]);
            reach += fabsf(factor) * half;
            square += half > 0.0f ? factor * factor : 0.0f;
            size += (fabsf(m[3][k]) + fabsf(axis[k])) * MAX2(fabsf(b->low[k]), fabsf(b->high[k]));
        }
        const float least = centre - size * (1.0f / 1024.0f);
        /* (an infinite SIZE makes it -infinity or a NaN, which neither passes) */
        if (!(least > reach || least > sqrtf(square) * b->radius))
            return false;
    }
    return true;
}

/* Whether the clipper cuts no triangle of P: then FLATSHADE alone gives each its provoking vertex's
 * colours. F, P's entry, keeps the rows' bounds. Not known under a viewport that the draw narrows,
 * nor for a shape with more rows from its lowest to its highest than corners: a gather copies the
 * corners' rows alone. */
static bool unclipped(const struct poulsback_context *c, const struct poulsback_index_plan *p,
                      int64_t bias, struct poulsback_flat_entry *f)
{
    const struct state *vs = c->bound[VS], *ve = c->bound[ELEMENTS];
    float m[4][5];
    if (p->list != MESA_PRIM_TRIANGLES || c->bound[RASTER]->u.raster.clip_plane_enable || !vs ||
        p->high - p->low >= p->count || c->viewport_past)
        return false;
    const int input = poulsback_vertex_shader_position_matrix(vs->u.vs.gpu, c->constant[0].data,
                                                              c->constant[0].bytes, m);
    if (input < 0 || !float_xy_element(c, (unsigned)input))
        return false;
    if (f->bounded != input + 1) {
        const int64_t first = (int64_t)p->low + p->first_vertex + bias;
        if (!rows_bounds(c, &ve->u.ve.element[input], first, first + (p->high - p->low),
                         &f->bounds))
            return false;
        f->bounded = input + 1;
    }
    return bounds_inside(m, &f->bounds);
}

/* The elements of INPUTS that can differ within a primitive: a current value (stride 0) or an
 * instance's is the same at every corner. */
static uint32_t moving_inputs(const struct state *ve, uint32_t inputs)
{
    uint32_t moving = 0;
    for (uint32_t i = 0; i < ve->u.ve.count; i++)
        if (inputs >> i & 1u && ve->u.ve.element[i].src_stride &&
            !ve->u.ve.element[i].instance_divisor)
            moving |= 1u << i;
    return moving;
}

/* FNV-1a a word at a time; BYTES is a multiple of 4. */
static uint64_t flat_hash(const void *data, size_t bytes, uint64_t hash)
{
    for (size_t i = 0; i + 4u <= bytes; i += 4u) {
        uint32_t w;
        memcpy(&w, (const uint8_t *)data + i, sizeof(w));
        hash = (hash ^ w) * UINT64_C(0x100000001b3);
        hash ^= hash >> 31;
    }
    return hash;
}
/* The draw's key. False: a buffer without a write count now (user memory, mapped), or robust
 * access. */
static bool flat_key(const struct poulsback_context *c, const struct pipe_draw_info *info,
                     const struct pipe_draw_start_count_bias *d, uint32_t inputs, uint32_t shared,
                     struct poulsback_flat_key *k)
{
    const struct state *ve = c->bound[ELEMENTS];
    if (c->robust_access || (info->index_size && info->has_user_indices))
        return false;
    /* only the parts a key uses are written, hashed and compared: zero them (and their padding) */
    uint32_t buffers = 0;
    for (uint32_t i = 0; i < ve->u.ve.count; i++)
        buffers = MAX2(buffers, ve->u.ve.element[i].vertex_buffer_index + 1u);
    memset(k, 0, offsetof(struct poulsback_flat_key, buffer));
    memset(k->buffer, 0, buffers * sizeof(k->buffer[0]));
    memset(k->element, 0, ve->u.ve.count * sizeof(k->element[0]));
    k->mode = info->mode, k->index_size = info->index_size, k->start = d->start;
    k->count = d->count, k->elements = ve->u.ve.count, k->buffers = buffers;
    k->inputs = inputs, k->shared = shared;
    k->bias = info->index_size ? d->index_bias : 0;
    k->first = c->bound[RASTER]->u.raster.flatshade_first;
    if (info->index_size &&
        (!info->index.resource || !poulsback_resource_buffer_writes(
                                      info->index.resource, &k->index_serial, &k->index_writes)))
        return false;
    for (uint32_t i = 0; i < ve->u.ve.count; i++) {
        const struct pipe_vertex_element *e = &ve->u.ve.element[i];
        const struct pipe_vertex_buffer *vb = &c->vb[e->vertex_buffer_index];
        k->element[i].offset = e->src_offset, k->element[i].stride = e->src_stride;
        k->element[i].divisor = e->instance_divisor, k->element[i].format = e->src_format;
        k->element[i].buffer = (uint8_t)e->vertex_buffer_index;
        k->element[i].bytes = ve->u.ve.bytes[i];
        if (vb->is_user_buffer || !vb->buffer.resource)
            return false;
        if (k->buffer[e->vertex_buffer_index].serial)
            continue;
        k->buffer[e->vertex_buffer_index].offset = vb->buffer_offset;
        if (!poulsback_resource_buffer_writes(vb->buffer.resource,
                                              &k->buffer[e->vertex_buffer_index].serial,
                                              &k->buffer[e->vertex_buffer_index].writes))
            return false;
    }
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    hash = flat_hash(k, offsetof(struct poulsback_flat_key, buffer), hash);
    hash = flat_hash(k->buffer, k->buffers * sizeof(k->buffer[0]), hash);
    hash = flat_hash(k->element, k->elements * sizeof(k->element[0]), hash);
    k->hash = hash | 1u;
    return true;
}
static bool flat_same(const struct poulsback_flat_key *a, const struct poulsback_flat_key *b)
{
    return !memcmp(a, b, offsetof(struct poulsback_flat_key, buffer)) &&
           !memcmp(a->buffer, b->buffer, a->buffers * sizeof(a->buffer[0])) &&
           !memcmp(a->element, b->element, a->elements * sizeof(a->element[0]));
}
/* Whether A names a buffer of B at another write count: A can never hit again. */
static bool flat_stale(const struct poulsback_flat_key *a, const struct poulsback_flat_key *b)
{
    if (a->index_serial && a->index_serial == b->index_serial && a->index_writes != b->index_writes)
        return true;
    for (uint32_t i = 0; i < a->buffers; i++)
        for (uint32_t j = 0; a->buffer[i].serial && j < b->buffers; j++)
            if (a->buffer[i].serial == b->buffer[j].serial &&
                a->buffer[i].writes != b->buffer[j].writes)
                return true;
    return false;
}
static void flat_entry_drop(struct poulsback_flat_cache *cache, uint32_t i)
{
    struct poulsback_flat_entry *f = &cache->entry[i];
    cache->row_bytes -= f->row_bytes;
    cache->canonical_bytes -= f->canonical_bytes;
    pipe_resource_reference(&f->rows, NULL);
    free(f->canonical);
    *f = cache->entry[--cache->count];
    memset(&cache->entry[cache->count], 0, sizeof(*f));
}
void poulsback_vertex_flat_release(struct poulsback_flat_cache *cache)
{
    while (cache && cache->count)
        flat_entry_drop(cache, cache->count - 1u);
}
static struct poulsback_flat_entry *flat_find(struct poulsback_flat_cache *cache,
                                              const struct poulsback_flat_key *k)
{
    for (uint32_t i = 0; i < cache->count; i++) {
        struct poulsback_flat_entry *f = &cache->entry[i];
        if (f->key.hash == k->hash && flat_same(&f->key, k)) {
            f->used = ++cache->clock;
            f->hits++;
            return f;
        }
    }
    return NULL;
}
/* Drops the stale entries, then the oldest when full. No plan borrows an entry's list here: a
 * borrowing plan is released before the next lookup. */
static struct poulsback_flat_entry *flat_insert(struct poulsback_flat_cache *cache,
                                                const struct poulsback_flat_key *k)
{
    for (uint32_t i = cache->count; i-- > 0;)
        if (flat_stale(&cache->entry[i].key, k))
            flat_entry_drop(cache, i);
    if (cache->count == POULSBACK_FLAT_ENTRIES) {
        uint32_t oldest = 0;
        for (uint32_t i = 1; i < cache->count; i++)
            if (cache->entry[i].used < cache->entry[oldest].used)
                oldest = i;
        flat_entry_drop(cache, oldest);
    }
    struct poulsback_flat_entry *f = &cache->entry[cache->count++];
    f->key = *k;
    f->used = ++cache->clock;
    return f;
}
/* Keeps P's canonical list with F when the cap allows: P borrows it from then on. */
static void flat_keep_canonical(struct poulsback_flat_cache *cache, struct poulsback_flat_entry *f,
                                struct poulsback_index_plan *p)
{
    const uint64_t bytes = (uint64_t)p->output_count * sizeof(*p->canonical);
    if (cache->canonical_bytes + bytes > POULSBACK_FLAT_CANONICAL_BYTES)
        return;
    f->canonical = p->canonical, f->canonical_bytes = bytes;
    cache->canonical_bytes += bytes;
    p->canonical_kept = true;
}

/* D's entry in the flat cache, an earlier draw's or a new one; NULL without a key. */
static struct poulsback_flat_entry *flat_entry(struct poulsback_context *c,
                                               const struct pipe_draw_info *info,
                                               const struct pipe_draw_start_count_bias *d,
                                               uint32_t inputs, uint32_t shared)
{
    struct poulsback_flat_key key;
    if (!flat_key(c, info, d, inputs, shared, &key) ||
        (!c->flat && !(c->flat = calloc(1, sizeof(*c->flat)))))
        return NULL;
    struct poulsback_flat_entry *f = flat_find(c->flat, &key);
    return f ? f : flat_insert(c->flat, &key);
}

/* The ends of the line between the clip coordinates CLIP, cut to the view volume (GL 2.1 2.12), in
 * the target's pixels and rows and in the sixteenths of them that the hardware holds, a tie rounded
 * up as it does. False: none of it is inside. */
static bool line_window(const float clip[2][4], const struct pipe_viewport_state *v,
                        double at[2][2])
{
    double low = 0.0, high = 1.0;
    for (unsigned plane = 0; plane < 6u; plane++) {
        const double sign = plane & 1u ? -1.0 : 1.0;
        const double a = clip[0][3] + sign * clip[0][plane >> 1],
                     b = clip[1][3] + sign * clip[1][plane >> 1];
        if (a < 0.0 && b < 0.0)
            return false;
        if (a < 0.0)
            low = MAX2(low, a / (a - b));
        else if (b < 0.0)
            high = MIN2(high, a / (a - b));
    }
    for (unsigned end = 0; end < 2u; end++) {
        const double t = end ? high : low;
        const double w = clip[0][3] + t * ((double)clip[1][3] - clip[0][3]);
        for (unsigned a = 0; a < 2u; a++) {
            const double p = clip[0][a] + t * ((double)clip[1][a] - clip[0][a]);
            at[end][a] = floor((p / w * v->scale[a] + v->translate[a]) * 16.0 + 0.5) / 16.0;
        }
    }
    return low < high && isfinite(at[0][0] + at[0][1] + at[1][0] + at[1][1]);
}
/* The centre, along AXIS, of the pixel that a line through AT towards STEP has not left there: AT is
 * not past the centre, in the diamond around it (GL 2.1 3.4.1) or, of the diamond's edge, on the
 * corner that ends the pixel in a line towards larger places. */
static double line_pixel(const double at[2], unsigned axis, double step)
{
    const double centre = ceil(at[axis]) - 0.5, past = step * (at[axis] - centre);
    const double off = fabs(at[1u - axis] - (ceil(at[1u - axis]) - 0.5));
    const bool corner = step > 0.0 && past == 0.5 && off == 0.0;
    return past <= 0.0 || past + off < 0.5 || corner ? centre : centre + step;
}
/* The pattern (POULSBACK_LINE_PATTERN) of the line AT in a target of HEIGHT rows, which gl_FragCoord
 * counts from the last: a x + b y + c is (S + 1/2) / FACTOR at the centre of its fragment S (GL 2.1
 * 3.4.2), counted from BASE. Its fragments are those from the pixel at its start on and before the
 * one at its end. The count after it, which the pattern's 16 bits repeat. */
static uint32_t line_pattern(const double at[2][2], uint32_t height, uint32_t factor, uint32_t base,
                             float line[3])
{
    const unsigned axis = fabs(at[1][0] - at[0][0]) >= fabs(at[1][1] - at[0][1]) ? 0u : 1u;
    const double step = at[1][axis] < at[0][axis] ? -1.0 : 1.0;
    const double first = line_pixel(at[0], axis, step), end = line_pixel(at[1], axis, step);
    const double c = base + 0.5 - step * first;
    line[axis] = (float)((axis ? -step : step) / factor);
    line[1u - axis] = 0.0f;
    line[2] = (float)((axis ? c + step * height : c) / factor);
    return (uint32_t)(base + step * (end - first)) % (16u * factor);
}
/* The clip coordinates that M gives the row DATA of FORMAT. */
static void row_clip(const float m[4][5], enum pipe_format format, const uint8_t *data,
                     float clip[4])
{
    float v[4];
    util_format_unpack_rgba(format, v, data, 1);
    for (unsigned k = 0; k < 4u; k++)
        clip[k] = m[k][0] * v[0] + m[k][1] * v[1] + m[k][2] * v[2] + m[k][3] * v[3] + m[k][4];
}
/* A corner's row of ELEMENTS: the bound elements that move, copied to the vertex buffer after the
 * bound ones, and one more vec3 at AT. The row's bytes. */
static uint32_t line_elements(const struct poulsback_context *c, uint32_t moving, unsigned at,
                              struct state *elements)
{
    uint32_t bytes = 0;
    *elements = *c->bound[ELEMENTS];
    elements->u.ve.element[at] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32_FLOAT};
    elements->u.ve.components[at] = 3;
    elements->u.ve.bytes[at] = 12;
    elements->u.ve.count = at + 1u;
    moving |= 1u << at;
    for (uint32_t left = moving; left;) {
        const int i = u_bit_scan(&left);
        elements->u.ve.element[i].vertex_buffer_index = c->vb_count;
        elements->u.ve.element[i].src_offset = bytes;
        bytes += align(elements->u.ve.bytes[i], 4);
    }
    u_foreach_bit(i, moving) elements->u.ve.element[i].src_stride = bytes;
    return bytes;
}
const char *poulsback_vertex_stipple_lines(struct poulsback_context *c,
                                           const struct pipe_draw_info *info, const uint8_t *modes,
                                           const struct pipe_draw_start_count_bias *draws,
                                           unsigned n, const struct poulsback_vertex_shader *origin,
                                           uint32_t height, uint64_t corners,
                                           struct state *elements, uint32_t *count)
{
    const struct state *ve = c->bound[ELEMENTS];
    const struct pipe_rasterizer_state *rs = &c->bound[RASTER]->u.raster;
    const unsigned at = c->bound[VS]->u.vs.gpu->ir.input_count;
    float m[4][5], clip[2][4];
    const int input = poulsback_vertex_shader_position_matrix(origin, c->constant[0].data,
                                                              c->constant[0].bytes, m);
    if (input < 0)
        return "line stipple: a computed position";
    if (!ve || ve->u.ve.count < at)
        return "element count";
    const struct pipe_vertex_element *position = &ve->u.ve.element[input];
    const uint32_t moving = moving_inputs(ve, u_bit_consecutive(0, at));
    for (unsigned i = 0; i < at; i++)
        if (!ve->u.ve.components[i] || ve->u.ve.element[i].vertex_buffer_index >= c->vb_count)
            return "element format";
    const uint32_t row = line_elements(c, moving, at, elements);
    struct pipe_vertex_buffer *vb = &c->vb[c->vb_count];
    uint8_t *to = NULL;
    *vb = (struct pipe_vertex_buffer){0};
    if (corners * row <= UINT32_MAX / 2u)
        u_upload_alloc_ref(c->row_uploader, 0, (uint32_t)corners * row, 16, &vb->buffer_offset,
                           &vb->buffer.resource, (void **)&to);
    const char *refusal = to ? NULL : "line stipple: memory";
    struct pipe_draw_info part = *info;
    part.index_bounds_valid = false;
    *count = 0;
    for (unsigned d = 0; d < n && !refusal; d++) {
        struct poulsback_index_plan p;
        const int64_t bias = info->index_size ? draws[d].index_bias : 0;
        uint32_t low, high, base = 0;
        part.mode = modes ? modes[d] : info->mode;
        int e = poulsback_vertex_indices_prepare(c, &part, &draws[d], &p);
        if (e == 1) /* no complete line */
            continue;
        if (!e || e == -E2BIG)
            e = indices_canonical_once(&p, &part);
        const uint8_t *place = NULL;
        struct flat_rows source[SGX535_VERTEX_INPUTS];
        unsigned sources = 0;
        if (!e) {
            poulsback_index_bounds(p.canonical, 4, p.count, &low, &high);
            place = element_rows(c, position, low + bias, high + bias, ve->u.ve.bytes[input]);
            for (uint32_t left = moving; place && left; sources++) {
                source[sources] = flat_rows(c, &left, low + bias, high + bias);
                if (!source[sources].row)
                    place = NULL;
            }
        }
        if (e)
            refusal = e == -ENOMEM ? "line stipple: memory" : "indices the GPU path does not take";
        else if (!place)
            refusal = "line stipple: vertices past their buffer";
        for (uint32_t t = 0; place && t < p.count; t += 2u) {
            /* the list has the provoking vertex last: a line's start is its second where
             * FLATSHADE_FIRST makes that one the first */
            const uint32_t from = p.canonical[t + rs->flatshade_first] - low,
                           end = p.canonical[t + !rs->flatshade_first] - low;
            const uint32_t corner[2] = {from, end};
            double window[2][2];
            float line[3];
            for (unsigned k = 0; k < 2u; k++)
                row_clip(m, position->src_format, place + (size_t)corner[k] * position->src_stride,
                         clip[k]);
            if (part.mode == MESA_PRIM_LINES)
                base = 0;
            if (!line_window(clip, &c->wide.viewport, window))
                continue;
            base = line_pattern(window, height, rs->line_stipple_factor + 1u, base, line);
            for (unsigned k = 0; k < 2u; k++, to += row, ++*count) {
                for (unsigned i = 0, o = 0; i < sources; o += align(source[i++].bytes, 4))
                    memcpy(to + o, source[i].row + (size_t)corner[k] * source[i].stride,
                           source[i].bytes);
                memcpy(to + row - 12u, line, 12);
            }
        }
        poulsback_vertex_indices_release(&p);
    }
    if (to)
        u_upload_unmap(c->row_uploader);
    if (refusal)
        pipe_resource_reference(&vb->buffer.resource, NULL);
    return refusal;
}

bool poulsback_vertex_inputs_moving(const struct poulsback_context *c, uint32_t inputs)
{
    return moving_inputs(c->bound[ELEMENTS], inputs);
}
bool poulsback_vertex_draw_cut(struct poulsback_context *c, const struct pipe_draw_info *info,
                               const struct pipe_draw_start_count_bias *d, uint32_t shared,
                               struct poulsback_flat_entry **entry)
{
    struct poulsback_index_plan p;
    struct poulsback_flat_entry once = {.bounded = 0};
    *entry = NULL;
    const int e = poulsback_vertex_indices_prepare(c, info, d, &p);
    bool cut = !e || e == -E2BIG;
    if (cut) {
        *entry = flat_entry(c, info, d, poulsback_vertex_shader_flat_inputs(c->bound[VS]->u.vs.gpu),
                            shared);
        cut = !unclipped(c, &p, info->index_size ? d->index_bias : 0, *entry ? *entry : &once);
    }
    poulsback_vertex_indices_release(&p);
    return cut;
}

int poulsback_vertex_indices_flat(struct poulsback_context *c, const struct pipe_draw_info *info,
                                  const struct pipe_draw_start_count_bias *d,
                                  struct poulsback_index_plan *p, uint32_t inputs)
{
    if (p->list == MESA_PRIM_POINTS || !p->count)
        return 0;
    const uint32_t moving = moving_inputs(c->bound[ELEMENTS], inputs);
    const int64_t bias = info->index_size ? d->index_bias : 0;
    if (!moving || rows_equal(c, p, moving, bias))
        return 0;
    const bool was_canonical = p->canonical, direct = p->direct;
    const uint32_t size = p->size;
    /* the shape's earlier verdict and, once kept, its list */
    struct poulsback_flat_entry *f = was_canonical  ? NULL
                                     : c->cut_entry ? c->cut_entry
                                                    : flat_entry(c, info, d, inputs, 0);
    /* the shape was drawn before from the same bytes: only then are its bounds worth making */
    const bool scanned = f && f->scanned;
    if (scanned && (!f->provoking || unclipped(c, p, bias, f)))
        return 0;
    if (f && f->canonical) {
        p->canonical = f->canonical, p->canonical_kept = true;
        p->size = 4, p->direct = false;
    } else {
        const int e = indices_canonical_once(p, info);
        if (e)
            return e;
    }
    const bool equal = !scanned && provoking_equal(c, p, moving, bias);
    if (f && !scanned)
        f->scanned = true, f->provoking = equal ? 0 : moving;
    if (!equal) {
        p->provoking = moving, p->flat = f;
        if (f && f->hits && !f->canonical)
            flat_keep_canonical(c->flat, f, p);
    } else if (!was_canonical) { /* drawn as it was prepared */
        free(p->canonical);
        p->canonical = NULL, p->size = size, p->direct = direct;
    }
    return 0;
}

int poulsback_vertex_indices_split(struct poulsback_index_plan *p,
                                   const struct pipe_draw_info *info)
{
    const uint32_t per = whole(p);
    uint32_t limit = p->limit ? p->limit : 65536u / per * per;
    if (limit > p->count)
        limit = p->count;
    limit = limit / 2u / per * per;
    if (!limit)
        return -E2BIG;
    /* Nothing is drawn yet: a plan that is not canonical is one slice. Canonical indices are source
     * rows, so a rebased sequence gets its origin back. */
    int e = indices_canonical_once(p, info);
    if (e)
        return e;
    p->limit = limit;
    return 0;
}

void poulsback_vertex_indices_list(const struct poulsback_index_plan *p,
                                   struct poulsback_frame_gpu_draw *g)
{
    g->count = p->edges ? p->count / 3u * 4u : p->count;
    g->points = p->list == MESA_PRIM_POINTS;
    g->lines = p->list == MESA_PRIM_LINES;
    g->edges = p->edges;
    g->index32 = p->size == 4 && !p->edges;
}

void poulsback_vertex_indices_release(struct poulsback_index_plan *p)
{
    if (!p->canonical_kept)
        free(p->canonical);
    p->canonical_kept = false, p->flat = NULL;
    free(p->snapshot);
    p->canonical = NULL, p->snapshot = NULL;
}

/* A list that the GPU reads where it lies, too long to copy for one hardware draw less. */
static bool list_stays(const struct poulsback_index_plan *p)
{
    return (p->direct || p->sequence) && p->count > POULSBACK_OPEN_SEQUENCE;
}
bool poulsback_vertex_indices_join(struct poulsback_index_plan *run,
                                   const struct poulsback_index_plan *q)
{
    const uint32_t low = run->part_count ? MIN2(run->low, q->low) : q->low;
    const uint32_t high = MAX2(run->high, q->high), rows = q->high - q->low + 1u;
    if (run->part_count == POULSBACK_MERGE_PARTS || q->canonical || q->snapshot ||
        q->first_vertex || (run->part_count && q->size != run->size) ||
        run->count + q->count > POULSBACK_FRAME_SEQUENCE)
        return false;
    if (unlikely((uint64_t)high - low >= (uint64_t)run->part_rows + rows)) {
        if (!run->spread || list_stays(q) || (run->part_count == 1u && list_stays(&run->parts[0])))
            return false;
        run->apart = true;
    }
    run->parts[run->part_count++] = *q;
    run->list = q->list, run->size = q->size;
    run->low = low, run->high = high;
    run->part_rows += rows;
    run->count = run->output_count = run->count + q->count;
    run->stream_bytes = run->count * run->size;
    return true;
}

/* Whether P's converted list is rewritten after the conversion. */
static bool indices_rewritten(const struct poulsback_index_plan *p)
{
    if ((p->first_vertex && !p->generate) || p->edges)
        return true;
    if (!p->parts)
        return p->strip && (p->start & 1u);
    for (uint32_t k = 0; k < p->part_count; ++k)
        if (p->parts[k].strip && (p->parts[k].start & 1u))
            return true;
    return false;
}

int poulsback_vertex_indices_emit(struct poulsback_context *c, const struct poulsback_index_plan *p,
                                  uint64_t sequence, struct poulsback_frame_gpu_draw *g)
{
    int e = 0;
    if (p->sequence) {
        poulsback_ws_render_sequence(c->render, &g->index_address, &g->index_handle);
        g->index_address += 2u * p->start;
    } else if (p->direct) {
        struct poulsback_resource_gpu buffer;
        e = sequence
                ? poulsback_resource_buffer_read(p->resource, sequence, (size_t)p->start * p->size,
                                                 (size_t)p->count * p->size, &buffer)
                : -EINVAL;
        if (!e) {
            g->index_handle = buffer.handle;
            g->index_address = buffer.gpu_va + (uint64_t)p->start * p->size;
        }
    } else {
        void *stream, *out;
        e = poulsback_ws_render_stream(c->render, p->stream_bytes, 4, &stream, &g->index_address,
                                       &g->index_handle);
        /* The stream is write-combined: every CPU load from it is an uncached bus read. A list
         * rewritten after conversion is built in cached memory and copied into it once. */
        out = stream;
        if (!e && indices_rewritten(p)) {
            if (c->index_scratch_room < p->stream_bytes) {
                void *grown = realloc(c->index_scratch, p->stream_bytes);
                if (grown)
                    c->index_scratch = grown, c->index_scratch_room = p->stream_bytes;
                else
                    e = -ENOMEM;
            }
            out = c->index_scratch;
        }
        if (!e && p->parts) {
            uint8_t *at = out;
            for (uint32_t k = 0; k < p->part_count; ++k) {
                const struct poulsback_index_plan *q = &p->parts[k];
                indices_convert(q, q->indices, q->start, at);
                at += (size_t)q->output_count * p->size;
            }
        } else if (!e)
            indices_convert(p, p->indices, p->start, out);
        if (!e && p->first_vertex && !p->generate) {
            for (uint32_t i = 0; i < p->output_count; ++i) {
                if (p->size == 2)
                    ((uint16_t *)out)[i] = (uint16_t)(((uint16_t *)out)[i] - p->first_vertex);
                else
                    ((uint32_t *)out)[i] -= p->first_vertex;
            }
        }
        if (!e && p->edges)
            edge_list(c, p, out);
        if (!e && out != stream)
            memcpy(stream, out, p->stream_bytes);
    }
    if (!e)
        poulsback_vertex_indices_list(p, g);
    return e;
}
