// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Which body and variant a draw takes, and what the choice costs, CPU only.
 *
 * Programs with and without values that only COLOR0's alpha reads are drawn in a shuffled order of
 * states, more of them than there are body slots. Each draw's linked program must be the one the
 * rule of docs/internals/compiler/fragment.md#dead-alpha gives, worked out here from scratch: both
 * bodies compiled and compared for every state. Includes poulsback_fragment.c to count the
 * searches (its use counter) and the compiles, and to refuse a body, a link or an allocation, and
 * fs_nir.c to refuse the adapter's memory.
 *
 * usage: poulsback-fragment-bodies */
#include "poulsback_frame.h"
#include "sgx535_fs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static enum sgx535_fs_status fixture_compile(const struct sgx535_fs_instruction *ir, uint32_t count,
                                             const struct sgx535_fs_key *key,
                                             struct sgx535_fs_program *out);
static enum sgx535_fs_status fixture_link(const struct sgx535_fs_program *body,
                                          const struct sgx535_fs_epilogue_key *key,
                                          struct sgx535_fs_variant *out);
static bool fixture_compute(const struct sgx535_fs_work *work, uint32_t *value);
static void fixture_frame(const struct sgx535_fs_variant *v, uint64_t id, const uint32_t *sa,
                          struct poulsback_frame_fragment *out);
static void *fixture_malloc(size_t bytes);
static void fixture_free(void *p);
#define sgx535_fs_compile fixture_compile
#define sgx535_fs_link fixture_link
#define sgx535_fs_compute fixture_compute
#define poulsback_frame_fragment_init fixture_frame
#define malloc fixture_malloc
#define free fixture_free
#include "poulsback_fragment.c"
#undef sgx535_fs_compile
#undef sgx535_fs_link
#undef sgx535_fs_compute
#undef poulsback_frame_fragment_init
#undef malloc
#undef free
/* the adapter too, to refuse its allocations; two of its names are taken here */
#include "nir_builder.h"
static nir_shader *fixture_clone(void *memory, const nir_shader *shader);
static void *fixture_calloc(size_t count, size_t size);
#define nir_shader_clone fixture_clone
#define calloc fixture_calloc
#define constant(a, f) adapter_constant(a, f)
#define compiles(ir, spilled) adapter_compiles(ir, spilled)
#include "fs_nir.c"
#undef nir_shader_clone
#undef calloc
#undef constant
#undef compiles

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* Compiles by key alpha_dead; what to refuse. */
static unsigned compiles[2];
static bool refuse_body, refuse_dead_body, refuse_dead_link, refuse_form_memory,
    refuse_variant_memory;
/* the last alpha-dead program compiled */
static const struct sgx535_fs_program *dead_program;

static enum sgx535_fs_status fixture_compile(const struct sgx535_fs_instruction *ir, uint32_t count,
                                             const struct sgx535_fs_key *key,
                                             struct sgx535_fs_program *out)
{
    const enum sgx535_fs_status status = sgx535_fs_compile(ir, count, key, out);
    compiles[key->alpha_dead]++;
    if (key->alpha_dead)
        dead_program = out;
    if (key->alpha_dead ? !refuse_dead_body : !refuse_body)
        return status;
    out->reason = "the fixture";
    return SGX535_FS_ERR_LIMIT;
}
static unsigned links;
static enum sgx535_fs_status fixture_link(const struct sgx535_fs_program *body,
                                          const struct sgx535_fs_epilogue_key *key,
                                          struct sgx535_fs_variant *out)
{
    const enum sgx535_fs_status status = sgx535_fs_link(body, key, out);
    links++;
    if (!refuse_dead_link || body != dead_program)
        return status;
    out->reason = "the fixture";
    return SGX535_FS_ERR_UNSUPPORTED;
}
static unsigned computes;
static bool fixture_compute(const struct sgx535_fs_work *work, uint32_t *value)
{
    computes++;
    return sgx535_fs_compute(work, value);
}
/* the draws whose words were all made */
static unsigned frames;
static void fixture_frame(const struct sgx535_fs_variant *v, uint64_t id, const uint32_t *sa,
                          struct poulsback_frame_fragment *out)
{
    frames++;
    poulsback_frame_fragment_init(v, id, sa, out);
}
/* the forms of bodies that are allocated: without the alpha, with all of its work, both */
static void *forms[3 * BODIES + 1];
static unsigned form_count;
static void *fixture_malloc(size_t bytes)
{
    if ((refuse_form_memory && bytes == sizeof(struct body)) ||
        (refuse_variant_memory && bytes == sizeof(struct variant)))
        return NULL;
    void *p = malloc(bytes);
    if (p && bytes == sizeof(struct body)) {
        CHECK(form_count < ARRAY_SIZE(forms));
        forms[form_count++] = p;
    }
    return p;
}
static void fixture_free(void *p)
{
    for (unsigned i = 0; p && i < form_count; i++)
        if (forms[i] == p) {
            forms[i] = forms[--form_count];
            break;
        }
    free(p);
}
/* Every form allocated is one that a body of F keeps. */
static void check_forms(const struct poulsback_fragment *f)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < BODIES; i++) {
        const struct body *whole = f->body[i].whole;
        kept += (f->body[i].dead != NULL) + (whole != NULL) + (whole && whole->dead);
    }
    CHECK(form_count == kept);
}
static void destroy(struct poulsback_fragment *f)
{
    check_forms(f);
    poulsback_fragment_destroy(f);
    CHECK(!form_count);
}

static unsigned refused_clone; /* the adapter's clone that fails, counted from 1; 0: none */
static bool refuse_values;
static nir_shader *fixture_clone(void *memory, const nir_shader *shader)
{
    return refused_clone && !--refused_clone ? NULL : nir_shader_clone(memory, shader);
}
static void *fixture_calloc(size_t count, size_t size)
{
    return refuse_values && size == sizeof(struct ref) ? NULL : calloc(count, size);
}

enum program {
    REPLACE,    /* a texel */
    MODULATE,   /* a texel x a uniform colour: in range a byte form, no shorter without its alpha */
    COL0,       /* a texel x COL0, which may iterate packed */
    DITHER,     /* a video player's output: shorter without its alpha */
    FULLBRIGHT, /* two texels x 2 plus a third, a uniform alpha: bytes only without the alpha */
    TINT,       /* F32 products of each channel: shorter without its alpha, a body per +0.0 */
    KILL,       /* MODULATE that discards by the texel's alpha */
    LIT,        /* a texel x COL0, a sum in its alpha: packed COL0 only without the alpha */
    COLUMN,     /* a texel x gl_FragCoord.x: a body for a target at another window column */
    BYTES,      /* a texel x VAR0: bytes while the attribute behind VAR0 is bytes */
    BYTES_LIT,  /* LIT of VAR0 */
    WEIGHTED,   /* a texel x VAR0's red in every channel: no byte form */
    PROGRAMS,
    TABLE, /* a texel x an element of a constant array at a uniform index */
    WORK,  /* a texel x the product of two uniform colours, its alpha x the sum of their reds */
    GLOW,  /* TINT plus the sum of two uniforms */
    SIDES, /* a texel x COL0 + COL1 */
    THREE, /* the same + BFC0 */
    EDGE,  /* a texel's colour, half of COL0's alpha */
    POINT, /* a texel at the point's own coordinate x COL0 */
    SPOTS, /* the same + COL1 */
    SIZED  /* a texel x the product of a uniform colour and the texture's width */
};
static nir_def *texel(nir_builder *b, nir_def *uv, unsigned unit)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
static nir_def *varying(nir_builder *b, unsigned components, unsigned location)
{
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    return nir_load_interpolated_input(b, components, 32, bary, nir_imm_int(b, 0),
                                       .dest_type = nir_type_float32,
                                       .io_semantics = {.location = location, .num_slots = 1});
}
/* PROGRAM, or NULL and the refusal in WHY. */
static struct poulsback_fragment *try_create(enum program program, const char **why)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "bodies");
    const bool own = program == POINT || program == SPOTS;
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *uv = varying(&b, 2, own ? VARYING_SLOT_PNTC : VARYING_SLOT_TEX0), *out;
    nir_def *colour = program == COL0 || program == LIT || (program >= SIDES && program <= SPOTS)
                          ? varying(&b, 4, VARYING_SLOT_COL0)
                      : program == BYTES || program == BYTES_LIT || program == WEIGHTED
                          ? varying(&b, 4, VARYING_SLOT_VAR0)
                          : nir_load_uniform(&b, 4, 32, zero, .base = 4, .range = 4,
                                             .dest_type = nir_type_float32);
    nir_def *t0 = texel(&b, uv, 0);
    switch (program) {
    case REPLACE:
        out = t0;
        break;
    case DITHER: {
        nir_def *t = nir_fadd_imm(&b, nir_channel(&b, texel(&b, uv, 1), 0), 1.0 / 8192.0);
        nir_def *c = nir_vector_insert_imm(&b, t0, nir_imm_float(&b, 1.0f), 3);
        out = nir_fadd(&b, nir_fmul_imm(&b, c, 255.0), nir_replicate(&b, t, 4));
        out = nir_fmul_imm(&b, nir_ffloor(&b, out), 1.0 / 255.0);
        break;
    }
    case FULLBRIGHT: {
        nir_def *lit = nir_fmul_imm(&b, nir_fmul(&b, t0, texel(&b, uv, 1)), 2.0);
        out = nir_fadd(&b, nir_fsat(&b, lit), texel(&b, uv, 2));
        out = nir_vector_insert_imm(&b, nir_fsat(&b, out), nir_channel(&b, colour, 3), 3);
        break;
    }
    case TINT:
    case GLOW:
        out = nir_ffma(&b, nir_replicate(&b, nir_channel(&b, t0, 1), 4), colour,
                       nir_fmul_imm(&b, t0, 0.375));
        if (program == GLOW) {
            nir_def *two = nir_load_uniform(&b, 2, 32, zero, .base = 0, .range = 2,
                                            .dest_type = nir_type_float32);
            nir_def *sum = nir_fadd(&b, nir_channel(&b, two, 0), nir_channel(&b, two, 1));
            out = nir_fadd(&b, out, nir_replicate(&b, sum, 4));
        }
        break;
    case LIT:
    case BYTES_LIT: {
        nir_def *alpha =
            nir_load_uniform(&b, 1, 32, zero, .base = 7, .range = 1, .dest_type = nir_type_float32);
        out = nir_fmul(&b, t0, colour);
        alpha = nir_fadd(&b, nir_channel(&b, out, 3), alpha);
        out = nir_vector_insert_imm(&b, out, nir_fmul_imm(&b, alpha, 0.3), 3);
        break;
    }
    case SIDES:
    case THREE:
    case SPOTS:
        out = nir_fadd(&b, nir_fmul(&b, t0, colour), varying(&b, 4, VARYING_SLOT_COL1));
        if (program == THREE)
            out = nir_fadd(&b, out, varying(&b, 4, VARYING_SLOT_BFC0));
        break;
    case EDGE:
        out = nir_vector_insert_imm(&b, t0, nir_fmul_imm(&b, nir_channel(&b, colour, 3), 0.5), 3);
        break;
    case COLUMN:
        out = nir_fmul(&b, t0,
                       nir_fmul_imm(&b, nir_channel(&b, nir_load_frag_coord(&b), 0), 1.0 / 1024.0));
        break;
    case WEIGHTED:
        out = nir_fmul(&b, t0, nir_replicate(&b, nir_channel(&b, colour, 0), 4));
        break;
    case TABLE: {
        nir_variable *t =
            nir_local_variable_create(b.impl, glsl_array_type(glsl_float_type(), 4, 0), "t");
        for (unsigned k = 0; k < 4; k++)
            nir_store_array_var_imm(&b, t, k, nir_imm_float(&b, 0.25f * (float)k), 1);
        nir_def *at =
            nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
        out = nir_fmul(&b, t0, nir_replicate(&b, nir_load_array_var(&b, t, at), 4));
        break;
    }
    case SIZED: {
        nir_tex_instr *size = nir_tex_instr_create(b.shader, 1);
        size->op = nir_texop_txs;
        size->sampler_dim = GLSL_SAMPLER_DIM_2D;
        size->dest_type = nir_type_int32;
        size->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, zero);
        nir_def_init(&size->instr, &size->def, 2, 32);
        nir_builder_instr_insert(&b, &size->instr);
        out = nir_i2f32(&b, nir_channel(&b, &size->def, 0));
        out = nir_fmul(&b, t0, nir_fmul(&b, colour, nir_replicate(&b, out, 4)));
        break;
    }
    case WORK: {
        nir_def *other =
            nir_load_uniform(&b, 4, 32, zero, .base = 0, .range = 4, .dest_type = nir_type_float32);
        nir_def *sum = nir_fadd(&b, nir_channel(&b, other, 0), nir_channel(&b, colour, 0));
        out = nir_fmul(&b, t0, nir_fmul(&b, other, colour));
        out = nir_vector_insert_imm(&b, out, nir_fmul(&b, nir_channel(&b, t0, 3), sum), 3);
        break;
    }
    default:
        if (program == KILL)
            nir_terminate_if(&b, nir_flt_imm(&b, nir_channel(&b, t0, 3), 0.5));
        out = nir_fmul(&b, t0, colour);
        break;
    }
    nir_store_output(&b, out, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "bodies");
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, why);
    ralloc_free(b.shader);
    return f;
}
static struct poulsback_fragment *create(enum program program)
{
    const char *why = NULL;
    struct poulsback_fragment *f = try_create(program, &why);
    CHECK(f && !why);
    return f;
}

/* A draw's state: a target and epilogue, and a colour whose +0.0 channels choose the body. VAR0
 * comes from an attribute of bytes with every other colour. */
enum epilogue {
    BGRA8,
    RGB8,
    RGB_MASK,
    ALPHA_MASK, /* an A8 target's */
    NO_COLOUR,
    NO_COLOUR_QUERY,
    BLEND,
    BLEND_NOTHING, /* ZERO, ONE */
    LOGIC,
    LOGIC_NOOP,
    ALPHA_TEST,
    ALPHA_ALWAYS, /* a test that is dropped: the alpha is dead */
    SWAP_RB,
    FLAT,
    UNCLAMPED,
    STENCIL_PT,
    WINDOW_X,   /* a target at window column 512 */
    UNIT1_FORM, /* unit 1's channels in another order */
    EPILOGUES
};
#define COLOURS 6u
#define STATES (EPILOGUES * COLOURS)
struct draw {
    float cb[8];
    struct poulsback_fragment_texture texture, reordered;
    struct poulsback_fragment_state state;
};
static const struct poulsback_fragment_state *state(struct draw *d, unsigned epilogue,
                                                    unsigned colour)
{
    static const float colours[COLOURS][4] = {
        {1.0f, 0.5f, 0.25f, 0.75f}, {0.0f, 0.5f, 0.25f, 1.0f}, {0.5f, 0.0f, 0.25f, 1.0f},
        {0.5f, 0.25f, 0.0f, 1.0f},  {0.0f, 0.0f, 0.5f, 0.0f},  {0.5f, 1.5f, 0.25f, 1.0f}};
    struct poulsback_fragment_state *s = &d->state;
    memset(d, 0, sizeof(*d));
    memcpy(d->cb + 4, colours[colour], sizeof(colours[colour]));
    d->texture =
        (struct poulsback_fragment_texture){.words = {{0x11221122u, 0x22332233u, 0x33443344u}},
                                            .width = 32,
                                            .height = 32,
                                            .handle = 77};
    d->reordered = d->texture;
    memcpy(d->reordered.form.swizzle, (const uint8_t[4]){3, 2, 1, 4}, 4); /* B G R A */
    *s = (struct poulsback_fragment_state){
        .height = 64,
        .clamped = epilogue != UNCLAMPED,
        .flat = epilogue == FLAT,
        .swap_rb = epilogue == SWAP_RB,
        .unorm = colour & 1u ? UINT64_C(1) << VARYING_SLOT_VAR0 : 0,
        .frag_x = epilogue == WINDOW_X ? 512 : 0,
        .key = {.target = epilogue == BGRA8 || epilogue == RGB_MASK || epilogue == ALPHA_MASK
                              ? SGX535_FS_TARGET_B8G8R8A8
                              : SGX535_FS_TARGET_RGB8,
                .colormask = 15},
        .feedback = {.depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 7},
        .cb0 = d->cb,
        .bytes = sizeof(d->cb),
        .texture = {&d->texture, &d->texture, &d->texture}};
    switch (epilogue) {
    case RGB_MASK:
        s->key.colormask = 7;
        break;
    case ALPHA_MASK:
        s->key.colormask = 8;
        break;
    case NO_COLOUR:
    case NO_COLOUR_QUERY:
        s->key.colormask = 0, s->key.keep_tag = epilogue == NO_COLOUR_QUERY;
        break;
    case BLEND:
    case BLEND_NOTHING:
        s->key.blend = 1;
        s->key.rgb_src = s->key.alpha_src =
            epilogue == BLEND ? SGX535_FS_SRC_ALPHA : SGX535_FS_ZERO;
        s->key.rgb_dst = s->key.alpha_dst =
            epilogue == BLEND ? SGX535_FS_ONE_MINUS_SRC_ALPHA : SGX535_FS_ONE;
        break;
    case LOGIC:
    case LOGIC_NOOP:
        s->key.logic = 1, s->key.logic_op = epilogue == LOGIC ? 6 : 5;
        break;
    case ALPHA_TEST:
        s->feedback.alpha_func = 4, s->feedback.alpha_ref = 128;
        s->key.alpha_test = 1;
        break;
    case ALPHA_ALWAYS:
        s->key.alpha_test = 1;
        break;
    case STENCIL_PT:
        s->key.stencil_pt = 1;
        break;
    case UNIT1_FORM:
        s->texture[1] = &d->reordered;
        break;
    default:
        break;
    }
    s->isp.colormask = s->key.colormask;
    return s;
}

/* PROGRAM with the reductions that the first colours ask for, all it keeps: whatever is drawn first
 * then, a state draws alike. */
static struct poulsback_fragment *create_reduced(enum program program)
{
    struct poulsback_fragment *f = create(program);
    struct draw d;
    for (unsigned colour = 0; colour < REDUCTIONS; colour++)
        reduction(f, state(&d, RGB8, colour));
    CHECK(!f->products.count || f->reductions == REDUCTIONS);
    return f;
}

struct want {
    bool drawn, dead, bytes, packed; /* DEAD: without the alpha, there in BYTES or COL0 PACKED */
    struct sgx535_fs_variant linked;
};
/* What PROGRAM must draw with in S, worked out on a program object of its own: both forms compiled,
 * the rule applied, the form linked. */
static void want(enum program program, const struct poulsback_fragment_state *s, struct want *w)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_RGB8,
                                                         .colormask = 15};
    static struct sgx535_fs_variant with, without;
    static struct body whole, dead;
    struct poulsback_fragment *f = create_reduced(program);
    struct poulsback_fragment_state copy;
    const struct poulsback_fragment_state *t =
        tested_state(&f->reduction[reduction(f, s)], s, &copy);
    const struct sgx535_fs_epilogue_key *key = &t->key;
    const char *why = NULL;
    poulsback_fragment_draw(f, s, &why);
    CHECK(f->body[0].id && !f->body[1].id);
    whole = f->body[0];
    whole.unorm = 0;
    for (unsigned v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
        if ((s->clamped && f->ir.varying_location[v] == VARYING_SLOT_COL0) ||
            (s->unorm && program != WEIGHTED && f->ir.varying_location[v] == VARYING_SLOT_VAR0))
            whole.unorm |= (uint16_t)(1u << v);
    CHECK(whole.unorm == f->body[0].unorm);
    memset(whole.sampler, 0, sizeof(whole.sampler));
    for (unsigned u = 0; u < 3; u++)
        if (f->ir.sampler_mask >> u & 1u)
            whole.sampler[u] = s->texture[u]->form;
    body_build(f, &whole);
    dead = whole;
    dead.alpha_dead = true;
    body_build(f, &dead);
    CHECK(!whole.refusal && !dead.refusal);
    /* VAR0 combines in bytes where its attribute is bytes, under LIT only once the alpha is gone;
     * a target with R and B exchanged has no such form */
    if (program == BYTES || program == BYTES_LIT) {
        const bool combines = whole.unorm && !s->swap_rb;
        CHECK((dead.program.color_form != SGX535_FS_COLOR_FLOAT) == combines);
        CHECK((whole.program.color_form != SGX535_FS_COLOR_FLOAT) ==
              (combines && program == BYTES));
    }
    CHECK(!link_variant(&whole, &opaque, &with) && !link_variant(&dead, &opaque, &without));
    const bool reads_alpha =
        key->alpha_test || (key->blend && key->rgb_src == SGX535_FS_SRC_ALPHA) || key->logic ||
        key->stencil_pt || (key->target != SGX535_FS_TARGET_RGB8 && key->colormask & 8u);
    const bool shorter = without.instruction_count < with.instruction_count;
    w->dead = !reads_alpha &&
              (whole.program.alpha_dead_bytes ||
               (whole.program.alpha_values && shorter && !sgx535_fs_epilogue_no_color(key)));
    w->bytes = w->dead && whole.program.alpha_dead_bytes;
    w->packed = w->dead && dead.packed && !whole.packed;
    w->drawn = !link_variant(w->dead ? &dead : &whole, key, &w->linked);
    poulsback_fragment_destroy(f);
}
static bool linked_same(const struct sgx535_fs_variant *a, const struct sgx535_fs_variant *b)
{
    bool same = a->instruction_count == b->instruction_count && a->temps == b->temps &&
                a->primary == b->primary && a->iteration_count == b->iteration_count &&
                a->constant_count == b->constant_count && a->pass_type == b->pass_type &&
                a->phase2 == b->phase2 && a->colormask == b->colormask &&
                a->no_color == b->no_color && a->stencil_pt == b->stencil_pt &&
                !memcmp(a->words, b->words, a->instruction_count * 8u);
    for (uint32_t i = 0; same && i < a->iteration_count; i++)
        same = !memcmp(&a->iteration[i], &b->iteration[i], sizeof(a->iteration[i]));
    for (uint32_t c = 0; same && c < a->constant_count; c++)
        same = a->constant[c].kind == b->constant[c].kind &&
               a->constant[c].value == b->constant[c].value;
    return same;
}

/* One search of the body slots and one of the variants, or none for the last draw's state; the next
 * search begins at the variant drawn. */
static void draw_check(struct poulsback_fragment *f, const struct poulsback_fragment_state *s,
                       const struct want *w)
{
    const uint64_t uses = f->uses;
    const char *why = NULL;
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, s, &why);
    CHECK((bound != NULL) == w->drawn && (bound || why));
    CHECK(!bound || (linked_same(f->last_variant, &w->linked) && f->last_valid));
    CHECK(!bound || f->last_variant == &f->variant[f->variant_at]->linked);
    const struct body *at = &f->body[f->body_at];
    for (unsigned i = 0; i < BODIES; i++)
        CHECK(f->body[i].used <= at->used);
    CHECK(!bound || f->variant[f->variant_at]->body == (w->dead ? at->dead : at)->id);
    CHECK(f->uses - uses == 2u || f->uses == uses);
    check_forms(f);
}

static void shuffled_draws(void)
{
    struct want *w = malloc(STATES * sizeof(*w));
    unsigned draws = 0, dead = 0, bytes = 0, packed = 0;
    CHECK(w);
    for (unsigned program = 0; program < PROGRAMS; program++) {
        struct poulsback_fragment *f = create_reduced(program);
        struct draw d;
        unsigned taken = 0;
        for (unsigned n = 0; n < STATES; n++) {
            want(program, state(&d, n / COLOURS, n % COLOURS), &w[n]);
            taken += w[n].dead;
        }
        CHECK((program != DITHER && program != FULLBRIGHT && program != TINT) || taken);
        /* any state after any other, and spells of five states whose bodies may all stay */
        uint32_t r = 1;
        for (unsigned n = 0; n < 2000; n++) {
            r = r * 1103515245u + 12345u;
            const unsigned pick = r >> 16 & 0x7fffu,
                           at = (n % 200 < 100 ? pick : n / 200 * 7 + pick % 5) % STATES;
            draw_check(f, state(&d, at / COLOURS, at % COLOURS), &w[at]);
            draws++, dead += w[at].dead, bytes += w[at].bytes, packed += w[at].packed;
        }
        destroy(f);
    }
    free(w);
    CHECK(dead && bytes && packed);
    printf("shuffled draws: %u, %u of them without the alpha\n", draws, dead);
}

/* As many bodies as there are slots, drawn in turn on a target without alpha: each compiled in the
 * first round, with its form without the alpha, and never again, whether that form is taken (TINT)
 * or not (MODULATE). */
static void rounds_without_compiles(void)
{
    static const enum program programs[] = {MODULATE, TINT};
    for (unsigned p = 0; p < 2; p++) {
        struct poulsback_fragment *f = create(programs[p]);
        for (unsigned round = 0; round < 10; round++)
            for (unsigned colour = 0; colour < BODIES; colour++) {
                struct draw d;
                const char *why = NULL;
                const unsigned before[2] = {compiles[0], compiles[1]};
                const uint64_t uses = f->uses;
                CHECK(poulsback_fragment_draw(f, state(&d, RGB8, colour), &why) && !why);
                CHECK(f->uses - uses == 2u);
                CHECK((compiles[0] == before[0]) == (round != 0) &&
                      (compiles[1] == before[1]) == (round != 0));
            }
        for (unsigned i = 0; i < BODIES; i++)
            CHECK(f->body[i].id && f->body[i].dead_tried && !f->body[i].dead == !p);
        /* the same body for another form of a unit the program does not sample */
        const unsigned before = compiles[0];
        const uint32_t at = f->body_at;
        struct draw d;
        const char *why = NULL;
        CHECK(poulsback_fragment_draw(f, state(&d, UNIT1_FORM, BODIES - 1u), &why) && !why);
        CHECK(compiles[0] == before && f->body_at == at);
        destroy(f);
    }
    puts("as many bodies as slots in turn: compiled in the first round only");
}

/* A texel times a generic varying is bytes, its two packs and a SOP2, while the vertices' values
 * are normalized bytes: the next draw of others, all else alike, has the F32 body, and each keeps
 * its own. The varying's red in every channel is no byte form, so both draws have one body. */
static void unorm_varying(void)
{
    static const enum program programs[] = {BYTES, WEIGHTED};
    for (unsigned p = 0; p < 2; p++) {
        struct poulsback_fragment *f = create(programs[p]);
        struct draw d;
        for (unsigned n = 0; n < 6; n++) {
            const unsigned before = compiles[0];
            const char *why = NULL;
            const bool bytes = !p && !(n & 1u);
            state(&d, BGRA8, 1);
            if (n & 1u)
                d.state.unorm = 0;
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, &d.state, &why);
            CHECK(bound && !why && (compiles[0] != before) == (n < 2u - p));
            CHECK((bound->instruction_count == 3u) == bytes);
        }
        destroy(f);
    }
    puts("a generic varying in bytes for UNORM vertices alone");
}

/* What the form without the alpha may refuse: its body for good, its link per epilogue, its memory
 * until there is some. The draw takes the whole body then. */
static void refused_forms(void)
{
    enum { BODY, LINK, MEMORY };
    for (unsigned form = BODY; form <= MEMORY; form++) {
        struct poulsback_fragment *f = create(DITHER);
        struct draw d;
        const char *why = NULL;
        refuse_dead_body = form == BODY, refuse_dead_link = form == LINK;
        refuse_form_memory = form == MEMORY;
        const unsigned before = compiles[1];
        uint32_t count = 0;
        for (unsigned n = 0; n < 6; n++) {
            const struct poulsback_frame_fragment *bound =
                poulsback_fragment_draw(f, state(&d, n & 1u ? RGB_MASK : RGB8, 0), &why);
            CHECK(bound && !why && !f->body[1].id && f->last_valid == (form != MEMORY));
            count = n & 1u ? count : bound->instruction_count;
        }
        CHECK(compiles[1] - before == (form == MEMORY ? 0u : 1u));
        CHECK(!f->body[0].dead == (form != LINK) && f->body[0].dead_tried == (form != MEMORY));
        refuse_dead_body = refuse_dead_link = refuse_form_memory = false;
        const struct poulsback_frame_fragment *bound =
            poulsback_fragment_draw(f, state(&d, RGB8, 0), &why);
        CHECK(bound && !why);
        CHECK(form == MEMORY ? bound->instruction_count < count
                             : bound->instruction_count == count);
        destroy(f);
    }
    puts("refused forms: the whole body drawn, a refusal asked for once");
}

/* A whole body drawn for want of memory, first for its form without the alpha and then for that
 * form's variant, is no answer for the next draw of the same state: it takes the form as soon as
 * there is memory. */
static void without_memory(void)
{
    struct poulsback_fragment *f = create(DITHER);
    struct draw d;
    const char *why = NULL;
    uint32_t whole = 0;
    for (unsigned n = 0; n < 6; n++) {
        refuse_form_memory = n < 2, refuse_variant_memory = n == 2 || n == 3;
        const struct poulsback_frame_fragment *bound =
            poulsback_fragment_draw(f, state(&d, RGB8, 0), &why);
        CHECK(bound && !why);
        whole = n ? whole : bound->instruction_count;
        CHECK(n < 4 ? bound->instruction_count == whole : bound->instruction_count < whole);
        CHECK(f->body[0].dead_tried == (n >= 2) && f->last_valid == (n >= 4));
    }
    destroy(f);
    puts("without memory: the form taken as soon as there is some");
}

/* A refused body refuses the draw; its form without the alpha is not asked for. */
static void refused_body(void)
{
    struct poulsback_fragment *f = create(FULLBRIGHT);
    struct draw d;
    const unsigned before = compiles[1];
    refuse_body = true;
    for (unsigned n = 0; n < 2; n++) {
        const char *why = NULL;
        CHECK(!poulsback_fragment_draw(f, state(&d, RGB8, 0), &why) && why);
    }
    refuse_body = false;
    CHECK(compiles[1] == before && !f->body[0].dead_tried);
    destroy(f);
    puts("refused body: no form asked for");
}

/* On SGX545 a discard or alpha test of a line or point feeds back the depth it has, a triangle's
 * takes pass type 4. The faces of one polygon share their program, so they are of one kind. The
 * counters leave such a program out: under a query an object of the same kind counts for it. */
static void visibility_of_lines(void)
{
    for (unsigned n = 0; n < 2u * 2u * 4u * (SGX535_ISP_POINTTRI + 1u); n++) {
        const unsigned kills = n & 1u, query = n >> 1 & 1u, test = n >> 2 & 3u, object = n >> 4;
        struct poulsback_fragment *f = create(kills ? KILL : REPLACE);
        struct poulsback_frame_fragment count;
        struct draw d;
        const char *why = NULL;
        const bool visible = kills || test & 1u, back = test & 2u,
                   line = object != SGX535_ISP_TRIANGLES;
        /* a polygon's edges or corners: the frame has no words for them yet */
        const bool edges = object >= SGX535_ISP_LINETRI;
        const char *const refused = !visible || !line ? NULL
                                    : back            ? "one face filled"
                                    : edges           ? "with a polygon mode"
                                                      : NULL;
        f->ir.key.core = SGX_USE_SGX545;
        state(&d, test & 1u ? ALPHA_TEST : BGRA8, 0);
        d.state.isp.object = (uint8_t)object;
        d.state.isp.back_own = back; /* a filled back face */
        d.state.isp.vistest = (uint8_t)query;
        const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &d.state, &why);
        CHECK(!drawn == !!refused);
        if (drawn) {
            CHECK(f->last_variant->pass_type == (!visible ? 0 : line ? 5 : 4));
            /* bit 3 of ISPB: the object counts */
            CHECK((drawn->isp[1] >> 3 & 1u) == (query && !visible));
            CHECK(poulsback_fragment_count(f, &count) == (query && visible));
            CHECK(!(query && visible) ||
                  (count.isp[1] >> 3 & 1u && (count.isp[0] >> 15 & 15u) == object));
        } else {
            CHECK(strstr(why, refused));
        }
        destroy(f);
    }
    puts("SGX545: a visibility test on lines and points feeds back their depth, counted apart");
}

/* On SGX545 GL_FLAT takes the colours as bytes through V0 and V1, two at most, whether the state
 * clamps vertex colours (desktop GL) or not (OpenGL ES 1). A colour of an alpha that nothing reads
 * keeps its place in the vertices without being iterated. A point's stay as in a smooth draw, and
 * its own coordinate has the first slot, so that no flat colour fits beside it. */
static void flat_colours(void)
{
    static const struct {
        enum program program;
        unsigned state;
        bool flat;
        unsigned base, read; /* 0, 0 of a flat draw of no sprite: refused */
        uint8_t object;
    } rows[] = {{COL0, RGB8, true, 1, 1},
                {COL0, UNCLAMPED, true, 1, 1},
                {SIDES, RGB8, true, 2, 2},
                {SIDES, UNCLAMPED, true, 2, 2},
                {EDGE, RGB8, true, 1, 0},
                {EDGE, UNCLAMPED, true, 1, 0},
                {EDGE, BGRA8, true, 1, 1},
                {THREE, RGB8, true, 0, 0},
                {THREE, UNCLAMPED, true, 0, 0},
                {SIDES, BGRA8, false, 0, 0},
                {SIDES, UNCLAMPED, false, 0, 0},
                {THREE, RGB8, true, 0, 0, SGX535_ISP_SPRITES},
                {POINT, RGB8, true, 0, 0, SGX535_ISP_SPRITE01UV},
                {SPOTS, RGB8, true, 0, 0, SGX535_ISP_SPRITE01UV},
                {POINT, RGB8, true, 0, 0},
                {SPOTS, RGB8, true, 0, 0, SGX535_ISP_LINES},
                {SPOTS, RGB8, false, 0, 0}};
    for (unsigned r = 0; r < ARRAY_SIZE(rows); r++) {
        struct poulsback_fragment *f = create(rows[r].program);
        struct draw d;
        const char *why = NULL;
        f->ir.key.core = SGX_USE_SGX545;
        state(&d, rows[r].state, 0);
        const bool flat = rows[r].flat && (rows[r].object == SGX535_ISP_TRIANGLES ||
                                           rows[r].object == SGX535_ISP_LINES);
        d.state.flat = rows[r].flat;
        d.state.isp.object = rows[r].object;
        const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &d.state, &why);
        CHECK(!drawn == (flat && !rows[r].base));
        if (!drawn) {
            CHECK(strstr(why, "a third flat colour"));
        } else {
            unsigned colours = 0;
            for (uint32_t i = 0; i < f->last_variant->iteration_count; i++) {
                const struct sgx535_fs_iteration *it = &f->last_variant->iteration[i];
                if (it->varying == SGX535_FS_NO_VARYING || it->source > SGX535_FS_FROM_PACKED_V1)
                    continue;
                CHECK(it->source == SGX535_FS_FROM_PACKED_V0 + it->varying && it->dwords == 1);
                CHECK(flat && it->interp == SGX535_FS_FLAT);
                colours++;
            }
            CHECK(colours == rows[r].read && drawn->base == rows[r].base);
        }
        destroy(f);
    }
    puts("SGX545: flat colours, two at most");
}

/* A new body and a new variant take the slot not drawn with for longest: here the second filled,
 * after the first has been drawn with again. */
static void oldest_slot(void)
{
    struct poulsback_fragment *f = create(TINT);
    struct draw d;
    const char *why = NULL;
    uint64_t id[VARIANTS];
    const struct variant *drawn[VARIANTS];
    for (unsigned colour = 0; colour < BODIES; colour++) {
        CHECK(poulsback_fragment_draw(f, state(&d, BGRA8, colour), &why) && !why);
        id[colour] = f->body[colour].id;
    }
    CHECK(poulsback_fragment_draw(f, state(&d, BGRA8, 0), &why) && !why);
    /* the last colour is out of range: a body of its own, whatever its uniforms fold */
    CHECK(poulsback_fragment_draw(f, state(&d, BGRA8, COLOURS - 1u), &why) && !why);
    for (unsigned i = 0; i < BODIES; i++)
        CHECK((f->body[i].id == id[i]) == (i != 1));
    destroy(f);

    /* a variant for each colour mask with alpha, with and without blend, then one more */
    f = create(REPLACE);
    for (unsigned n = 0; n < VARIANTS + 2u; n++) {
        const unsigned at = n == VARIANTS ? 0 : n;
        state(&d, at < 8 ? BGRA8 : at < VARIANTS ? BLEND : ALPHA_TEST, 0);
        d.state.key.target = SGX535_FS_TARGET_B8G8R8A8;
        d.state.isp.colormask = d.state.key.colormask = (uint8_t)(8u + at % 8u);
        CHECK(poulsback_fragment_draw(f, &d.state, &why) && !why);
        for (unsigned i = 0; n < VARIANTS && i < VARIANTS; i++)
            if (f->variant[i] && f->last_variant == &f->variant[i]->linked)
                drawn[n] = f->variant[i], id[n] = drawn[n]->id;
    }
    for (unsigned i = 0; i < VARIANTS; i++)
        CHECK((drawn[i]->id == id[i]) == (i != 1));
    destroy(f);
    puts("a full cache: the slot not drawn with for longest is taken");
}

/* A body pushed out of its slot between two draws takes its form with it: both are made again,
 * under new ids that no older variant bears. */
static void evicted_form(void)
{
    static struct want w;
    struct poulsback_fragment *f = create(TINT);
    struct draw d;
    const char *why = NULL;
    want(TINT, state(&d, RGB8, 0), &w);
    CHECK(w.dead);
    draw_check(f, state(&d, RGB8, 0), &w);
    CHECK(f->body[0].dead);
    const uint64_t whole = f->body[0].id, dead = f->body[0].dead->id;
    for (unsigned n = 1; n <= BODIES; n++)
        CHECK(poulsback_fragment_draw(f, state(&d, BGRA8, n < BODIES ? n : COLOURS - 1u), &why) &&
              !why);
    /* the slot's new body has not been asked for its form */
    CHECK(f->body[0].id != whole && !f->body[0].dead && !f->body[0].dead_tried);
    const unsigned before = compiles[1];
    draw_check(f, state(&d, RGB8, 0), &w);
    CHECK(compiles[1] > before);
    for (unsigned i = 0; i < BODIES; i++)
        CHECK(f->body[i].id != whole && f->body[i].id != dead &&
              (!f->body[i].dead || f->body[i].dead->id != dead));
    destroy(f);
    puts("evicted form: made again with its body");
}

/* Whether a flat colour could be the draw's one issue tells no bodies apart where the program reads
 * a texel: triangles with and without the alpha test share one. */
static void flat_bodies(void)
{
    struct poulsback_fragment *f = create(COL0);
    struct draw d;
    const unsigned before = compiles[0];
    for (unsigned n = 0; n < 4; n++) {
        const char *why = NULL;
        state(&d, FLAT, 0);
        d.state.key.alpha_test = n & 1u;
        d.state.feedback.alpha_func = n & 1u ? 4 : 7, d.state.feedback.alpha_ref = 128;
        CHECK(poulsback_fragment_draw(f, &d.state, &why) && !why);
    }
    CHECK(compiles[0] - before == 1u && !f->body[1].id);
    destroy(f);
}

/* The draw makes the products and the sum of two uniforms once, and again only when one of them or
 * the body has changed; where one is a denormal, the body that makes them itself draws. */
static void work_on_uniforms(void)
{
    struct poulsback_fragment *f = create(WORK);
    struct draw d;
    const char *why = NULL;
    const struct {
        float red; /* of the first colour */
        enum epilogue epilogue;
        unsigned compiles, computes;
        bool whole;
    } draws
        [] = {{0.5f, BGRA8, 1, 1, false},   {0.5f, BGRA8, 0, 0, false},
              {0.5f, BLEND, 0, 0, false},   {0.625f, BLEND, 0, 1, false},
              {0.625f, RGB8, 0, 1, false}, /* the form without the alpha, whose steps are others */
              {0.625f, BLEND, 0, 1, false}, {1e-40f, BLEND, 1, 2, true},
              {1e-40f, BLEND, 0, 0, true},  {0.75f, BLEND, 0, 1, false}};
    for (unsigned n = 0; n < ARRAY_SIZE(draws); n++) {
        const unsigned compiled = compiles[0], computed = computes;
        const struct poulsback_fragment_state *s = state(&d, draws[n].epilogue, 1);
        unsigned products = 0, reds = 0;
        for (unsigned c = 0; c < 4; c++)
            d.cb[c] = c ? 0.5f : draws[n].red;
        d.cb[4] = 3.0f;
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, s, &why);
        CHECK(bound && !why && f->last_valid && !f->work == draws[n].whole);
        const struct body *taken = &f->body[f->body_at];
        taken = draws[n].whole ? taken->whole : taken;
        CHECK(taken && f->variant[f->variant_at]->body != taken->id == (draws[n].epilogue == RGB8));
        for (unsigned c = 1; c < bound->constant_count; c++) {
            products += bound->constants[c] == bits(draws[n].red * 3.0f);
            reds += bound->constants[c] == bits(draws[n].red);
        }
        CHECK(draws[n].whole ? reds == 1 : products == 1);
        CHECK(compiles[0] - compiled == draws[n].compiles);
        /* a self-checking build draws the same draw again, and has to give the work up again */
        const bool again = POULSBACK_SELFCHECK && draws[n].whole && !draws[n].compiles;
        CHECK(computes - computed == draws[n].computes + again);
    }
    d.state.bytes = 3 * sizeof(float);
    CHECK(!poulsback_fragment_draw(f, &d.state, &why) &&
          !strcmp(why, "a constant a draw cannot supply"));
    destroy(f);
}

/* A draw whose uniforms or textures alone are others gets the words that a program object of its own
 * gives it, without making them all: a new generation, and none for the same draw again. */
static void changed_words(void)
{
    static const enum program programs[] = {MODULATE, KILL, WORK, GLOW};
    for (unsigned p = 0; p < ARRAY_SIZE(programs); p++) {
        struct poulsback_fragment *f = create(programs[p]);
        struct draw d;
        const char *why = NULL;
        state(&d, BLEND, 0);
        for (unsigned c = 0; c < 8; c++) /* no 0.0 or 1.0, which choose a body */
            d.cb[c] = 0.25f + 0.0625f * (float)c;
        const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &d.state, &why);
        CHECK(drawn && !why);
        for (unsigned turn = 1; turn < 12; turn++) {
            const unsigned made = frames, before = drawn->generation;
            struct poulsback_fragment *g = create(programs[p]);
            if (turn % 4)
                d.cb[4 + turn % 3] = 0.5f + 0.03125f * (float)turn;
            if (turn % 3 == 0 || turn % 4 == 0)
                d.texture.words.word[turn % 2] += 16u, d.texture.handle++;
            CHECK(poulsback_fragment_draw(f, &d.state, &why) == drawn && !why);
            const unsigned generation = drawn->generation;
            CHECK(generation != before && (frames == made) == !POULSBACK_SELFCHECK);
            const struct poulsback_frame_fragment *own = poulsback_fragment_draw(g, &d.state, &why);
            CHECK(own && own->constant_count == drawn->constant_count);
            CHECK(!memcmp(f->sa, g->sa, own->constant_count * 4u));
            CHECK(!memcmp(own->texture, drawn->texture, sizeof(own->texture)) &&
                  !memcmp(own->texture_bo, drawn->texture_bo, sizeof(own->texture_bo)));
            poulsback_fragment_draw(f, &d.state, &why);
            CHECK(drawn->generation == generation);
            poulsback_fragment_destroy(g);
        }
        destroy(f);
    }
}
/* As many bodies in turn as there are places, whose draws all give their work up: the first round
 * compiles each body and the form that does the work, and no later one compiles. The bodies differ
 * by the state or by the values of the uniforms, these also in draws that never read the alpha. */
static void work_given_up_in_turn(void)
{
    enum { STATE, VALUES, ALPHA, TURNS };
    for (unsigned turn = STATE; turn < TURNS; turn++) {
        struct poulsback_fragment *f = create(turn == STATE ? WORK : GLOW);
        struct draw d;
        const char *why = NULL;
        for (unsigned n = 0; n < 5u * BODIES; n++) {
            const unsigned k = n % BODIES, before = compiles[0] + compiles[1];
            state(&d, turn == ALPHA ? RGB8 : BLEND, turn == STATE ? 0 : k);
            if (turn == STATE)
                d.state.swap_rb = k & 1u, d.state.frag_x = k & 2u ? 8 : 0;
            d.cb[0] = 1e-40f, d.cb[1] = 0.5f, d.cb[2] = 0.25f, d.cb[3] = 0.75f;
            CHECK(poulsback_fragment_draw(f, &d.state, &why) && !why && !f->work);
            CHECK((compiles[0] + compiles[1] != before) == (n < BODIES));
        }
        CHECK(f->reductions == (turn == STATE ? 1u : REDUCTIONS));
        for (unsigned i = 0; i < BODIES; i++)
            CHECK(f->body[i].id && f->body[i].whole && !f->body[i].whole->dead == (turn != ALPHA));
        destroy(f);
    }
    /* without memory for the form the draw is refused; the next one asks again */
    struct poulsback_fragment *f = create(WORK);
    struct draw d;
    const char *why = NULL;
    state(&d, BLEND, 0);
    d.cb[0] = 1e-40f;
    refuse_form_memory = true;
    CHECK(!poulsback_fragment_draw(f, &d.state, &why) && why && !strcmp(why, "memory"));
    refuse_form_memory = false;
    CHECK(poulsback_fragment_draw(f, &d.state, &why) && !why);
    destroy(f);
}

/* Draws of one program in twelve output and body states, whose work the draw does or gives up: each
 * state is linked once, for the body that draws it. */
static void links_of_work(void)
{
    static const enum epilogue ways[] = {BGRA8, BLEND, LOGIC};
    enum { TURNS = 4u * 3u };
    for (unsigned given_up = 0; given_up < 2; given_up++) {
        struct poulsback_fragment *f = create(WORK);
        struct draw d;
        const char *why = NULL;
        links = 0;
        for (unsigned n = 0; n < 4u * TURNS; n++) {
            const unsigned k = n % TURNS, before = links;
            state(&d, ways[k % 3u], 1);
            d.state.swap_rb = k / 3u & 1u, d.state.frag_x = k / 3u & 2u ? 8 : 0;
            d.cb[0] = given_up ? 1e-40f : 0.5f, d.cb[1] = d.cb[2] = d.cb[3] = 0.5f;
            CHECK(poulsback_fragment_draw(f, &d.state, &why) && !why &&
                  (f->work == NULL) == given_up);
            CHECK(links == before + (n < TURNS));
        }
        destroy(f);
    }
}

/* A program whose adapter gets no memory is refused by that name: for its values, its copy of the
 * shader, or the copy that tells which constant arrays go to memory. */
static void adapter_without_memory(void)
{
    glsl_type_singleton_init_or_ref();
    for (unsigned clone = 0; clone < 3; clone++) {
        const char *why = NULL;
        refused_clone = clone, refuse_values = !clone;
        CHECK(!try_create(TABLE, &why) && why && !strcmp(why, "memory"));
        CHECK(!refused_clone);
        refuse_values = false;
    }
    destroy(create(TABLE));
    glsl_type_singleton_decref();
}

/* A draw's pixel state is kept for another texture only without a word that is the texture's, also
 * where only the work on the uniforms reads it. */
static void kept_words(void)
{
    static const struct {
        enum program program;
        bool kept;
    } programs[] = {{MODULATE, true}, {WORK, true}, {SIZED, false}};
    static struct poulsback_fragment_kept kept;
    for (unsigned p = 0; p < ARRAY_SIZE(programs); p++) {
        struct poulsback_fragment *f = create(programs[p].program);
        struct draw d;
        const char *why = NULL;
        state(&d, BLEND, 0);
        for (unsigned c = 0; c < 8; c++)
            d.cb[c] = 0.25f + 0.0625f * (float)c;
        d.texture.width = d.texture.height = 64;
        const struct poulsback_frame_fragment *drawn = poulsback_fragment_draw(f, &d.state, &why);
        CHECK(drawn && !why);
        unsigned sizes = 0;
        for (unsigned i = 0; f->work && i < f->work->inputs; i++)
            sizes += f->work->input[i].kind == SGX535_FS_CONSTANT_TEXSIZE;
        CHECK(!f->work == (programs[p].program == MODULATE) && !sizes == programs[p].kept);
        CHECK(poulsback_fragment_keep(f, drawn, 7, &kept) == programs[p].kept);
        if (programs[p].kept)
            CHECK(kept.frame.generation == 7 && kept.frame.constants == kept.sa &&
                  !memcmp(kept.sa, drawn->constants, drawn->constant_count * 4u));
        destroy(f);
    }
}

int main(void)
{
    shuffled_draws();
    flat_bodies();
    rounds_without_compiles();
    unorm_varying();
    refused_forms();
    without_memory();
    refused_body();
    visibility_of_lines();
    flat_colours();
    evicted_form();
    oldest_slot();
    work_on_uniforms();
    changed_words();
    work_given_up_in_turn();
    links_of_work();
    adapter_without_memory();
    kept_words();
    return 0;
}
