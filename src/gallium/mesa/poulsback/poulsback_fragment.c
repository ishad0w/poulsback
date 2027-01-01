// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_fragment.h"
#include "poulsback_image.h"
#include "poulsback_metrics.h"
#include "poulsback_refuse.h"
#include "poulsback_scene_color.h"
#include "poulsback_vertex.h"
#include "compiler/shader_enums.h"
#include "nir.h"
#include "pipe/p_state.h"
#include "sgx535_fs_nir.h"
#include "sgx535_texture_layout.h"
#include "sgx535_texture_words.h"
#include "sgx_frame_core.h"
#include "util/u_math.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct poulsback_fragment_coordinate) == 3u * sizeof(uint16_t),
               "no unnamed bytes");
_Static_assert(SGX535_FS_MAX_VARYINGS == SGX535_VERTEX_TCS &&
                   SGX535_VERTEX_TCS == POULSBACK_FRAME_TCS,
               "a varying per texture coordinate");

#define BODIES 4u
struct body {
    uint64_t id, used; /* id 0: empty */
    /* Its forms, each with an id of its own: owned, in no slot, gone with this body. WHOLE does its
     * work on uniforms itself, for the draws that give that work up (NULL: none asked for it yet).
     * DEAD is the one under key alpha_dead where a draw that never reads the alpha takes that one
     * (NULL: none worth taking once dead_tried). */
    struct body *whole, *dead;
    bool dead_tried;
    bool alpha_dead, whole_work; /* it is such a form */
    /* from here to PACKED the key, which those forms share */
    bool flat;
    bool flat_last;         /* flat filled triangles whose epilogue issues nothing (body_packed) */
    uint16_t unorm;         /* the key's: a clamped COL0 and byte vertex attributes */
    uint16_t routed;        /* the TC slots iterated flat for the vertex program */
    uint16_t unorm_uniform; /* 1 + the uniform colour's dword when its values lie in [0, 1] */
    uint16_t unorm_fog;     /* the same for the fog colour's */
    uint8_t reduction;      /* which of the program's */
    bool color_matrix_f16;
    bool swap_rb;
    bool frag_origin; /* the target stands at a window column other than 0 */
    bool zabs;        /* it leaves an issue for the link's ZABS */
    uint16_t level0;  /* the key's */
    struct sgx535_fs_sampler sampler[SGX535_FS_MAX_SAMPLERS];
    /* COL0 iterates from the vertex's BASE colour as one U8 dword (key packed V0, body_packed) */
    bool packed;
    uint8_t flat_colours; /* the first slots, iterated so on a core with flat_colours */
    const char *refusal;
    struct sgx535_fs_program program;
};
#define VARIANTS 16u
struct variant {
    uint64_t body;
    struct sgx535_fs_epilogue_key key;
    uint64_t id, used;
    const char *refusal;
    struct sgx535_fs_variant linked;
    bool isp_valid, isp_ok;
    struct sgx535_isp_state isp_state;
    uint32_t isp[6], isp_groups;
};
/* The program as uniforms holding +0.0 and 1.0 reduce it (sgx535_fs_fold_products), and what a draw
 * checks of that form. The first is the whole program. */
#define REDUCTIONS BODIES
struct reduction {
    uint32_t zero, one; /* bit k: dword k of the products holds that */
    /* COLOR0 as a colour matrix (sgx535_fs_color_matrix), when has_color_matrix */
    struct sgx535_fs_color_matrix color_matrix;
    bool has_color_matrix;
    /* COLOR0's alpha is 1.0 where the texel channels and uniforms in ALPHA are
     * (sgx535_fs_alpha_one) */
    bool alpha_one;
    struct sgx535_fs_alpha_one alpha;
    int32_t color_uniform;  /* the uniform colour's first dword (sgx535_fs_color_uniform), or -1 */
    uint8_t color_channels; /* the channels COLOR0 may read */
    bool color_bytes;       /* bytes may take the whole colour, not only a part of it */
};
struct poulsback_fragment {
    struct sgx535_fs_nir ir;
    char name[64];
    int color; /* the TC slot the colour iterates in, or -1 */
    /* 1 + the fog colour's first dword, 0: no fog */
    uint16_t fog_uniform;
    struct sgx535_fs_products products;
    struct reduction reduction[REDUCTIONS];
    uint8_t reductions; /* those in use: the first ones the draws asked for */
    /* The products of the whole program's uniform colour, and of the one it has once its added
     * uniforms are 0 and those of joint_rest folded (JOINT, as color_uniform and color_channels).
     * While the colour is there and in range, a 1.0 in color_ones needs no fold and those of
     * joint_ones fold together only, where none of joint_zero is 0. */
    uint32_t color_ones, joint_ones, joint_zero, joint_rest;
    int32_t joint_uniform;
    uint8_t joint_channels;
    uint32_t colors; /* the TC slots of the secondary and back colours */
    uint32_t tcs;    /* the TC slots in use */
    /* a twin variant's TC slots that copy another slot's output, and those the vertex program
     * scales */
    uint32_t twins, scaled;
    uint16_t scale[SGX535_FS_MAX_VARYINGS][2];
    /* the units whose every read takes one coordinate, and of those the ones a draw may move */
    uint32_t coordinate_units, twin_candidates;
    struct poulsback_fragment_coordinate coordinate[SGX535_FS_MAX_SAMPLERS];
    bool flat;    /* a generic varying is flat */
    bool guarded; /* poulsback_fragment_guarded */
    /* the TC slots whose varying may iterate flat when the vertex program writes it alike on every
     * vertex */
    uint16_t routable;
    uint64_t routable_locations; /* their locations */
    uint64_t unorm_locations;    /* of these, those of sgx535_fs_color_varyings */
    bool derivatives;
    /* the units with an implicit 2D read in a program with per-pixel flow, which takes it where the
     * draw's texture has level0 */
    uint16_t level0_units;
    struct body body[BODIES];
    struct variant *variant[VARIANTS];
    uint32_t body_at, variant_at; /* the last search's slots, where the next begins */
    uint64_t uses;
    uint32_t memory_mask; /* the last draw's SA slot, 0: none */
    struct poulsback_local_area local;
    uint32_t loop, loop_slot; /* the cap constant's value (0: no loop) and SA slot */
    struct sgx535_loop_draw loops;
    uint32_t witness; /* an SA slot, 0: none */
    /* the work on uniforms the last draw's body leaves to the draw (NULL: none), and the values it
     * gave, for as long as WORK_BODY and the inputs stay (WORKED) */
    const struct sgx535_fs_work *work;
    uint64_t work_body;
    bool worked;
    uint32_t work_value[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS];
    /* the frame of the last memory copy, and its address and mask words */
    uint64_t memory_frame;
    uint32_t memory_address, memory_words;
    uint32_t sa[SGX535_FS_MAX_CONSTANTS];
    struct poulsback_frame_fragment frame;
    struct sgx535_isp_words count; /* its ISPA 0: the last draw counts itself, or not at all */
    bool chained;
    bool fogged;
    bool level_in_flow; /* poulsback_fragment_level_in_flow */
    bool last_valid;
    uint8_t last_alpha_test, last_blend; /* the last draw's key by tested_state() */
    const struct sgx535_fs_variant *last_variant;
    struct poulsback_fragment_state last_state;
    uint32_t last_viewport[6];
    uint32_t last_cb0[SGX535_FS_MAX_CONSTANTS];
    /* the range check that chose the last draw's body */
    uint16_t last_unorm_uniform, last_unorm_fog;
    uint8_t last_reduction;
    bool last_color_matrix_f16;
    bool last_whole_work; /* the body did the work on uniforms itself, for these values of them */
    uint16_t last_level0;
    struct {
        struct sgx535_fs_sampler form;
        struct sgx_texture_words words;
        uint32_t handle;
    } last_texture[SGX535_FS_MAX_SAMPLERS];
};

/* Apart from the vertex programs' identities (poulsback_vertex.c). */
static uint64_t next_id(void)
{
    static uint64_t id;
    return UINT64_C(1) << 63 | __atomic_add_fetch(&id, 1, __ATOMIC_RELAXED);
}

static uint32_t bits(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

/* What draws check of the program IR, which R's keys gave. */
static void reduction_facts(const struct sgx535_fs_instruction *ir, uint32_t count,
                            struct reduction *r)
{
    r->has_color_matrix = sgx535_fs_color_matrix(ir, count, &r->color_matrix);
    r->alpha_one = sgx535_fs_alpha_one(ir, count, &r->alpha);
    r->color_uniform = sgx535_fs_color_uniform(ir, count, &r->color_channels, &r->color_bytes);
}

/* the colour uniform is uploaded as four dwords, or one */
static uint32_t color_dwords(uint8_t channels)
{
    return channels & SGX535_FS_UNIFORM_SCALAR ? 1u : 4u;
}

/* The products of P that a uniform colour at dword FIRST (-1: none) with these CHANNELS reads. */
static uint32_t color_products(const struct sgx535_fs_products *p, int32_t first, uint8_t channels)
{
    uint32_t mask = 0;
    for (unsigned k = 0; first >= 0 && k < p->count; k++) {
        const uint32_t at = p->dword[k] - (uint32_t)first; /* below FIRST: past every channel */
        mask |= (uint32_t)(at < color_dwords(channels) &&
                           (color_dwords(channels) == 1u || channels >> at & 1u))
                << k;
    }
    return mask;
}

/* F's products whose 1.0 counts for less (docs/internals/compiler/fragment.md#reductions). */
static void color_ones(struct poulsback_fragment *f)
{
    const struct reduction *whole = &f->reduction[0];
    const uint32_t own = color_products(&f->products, whole->color_uniform, whole->color_channels);
    f->color_ones = own;
    if (!whole->color_bytes)
        f->color_ones = f->products.idle_ones &
                        color_products(&f->products, whole->color_uniform,
                                       whole->color_channels | (f->products.lit ? 0u : 15u));
    const uint32_t terms = f->products.terms;
    if (!terms && (whole->color_bytes || whole->color_uniform < 0))
        return;
    struct sgx535_fs_instruction *ir = malloc(f->ir.count * sizeof(*ir));
    if (!ir) /* without the memory each 1.0 counts by itself */
        return;
    /* the added uniforms at 0, then every product but the colour's folded too */
    uint32_t rest = 0;
    for (unsigned round = 0; round < 2 && !f->joint_ones; round++) {
        bool bytes;
        sgx535_fs_fold_products(f->ir.ir, f->ir.count, terms, rest, ir);
        f->joint_uniform = sgx535_fs_color_uniform(ir, f->ir.count, &f->joint_channels, &bytes);
        const uint32_t ones =
            color_products(&f->products, f->joint_uniform, f->joint_channels) & ~f->color_ones;
        if (bytes) {
            const uint32_t rgb =
                color_products(&f->products, f->joint_uniform, f->joint_channels & (uint8_t)~8u);
            f->joint_ones = ones, f->joint_rest = rest;
            f->joint_zero = ones & (rgb | ~own);
        }
        rest = (uint32_t)((UINT64_C(1) << f->products.count) - 1u) & ~(terms | (ones ? ones : own));
    }
    free(ir);
}

static uint16_t level0_units(const struct sgx535_fs_instruction *ir, uint32_t count)
{
    uint16_t units = 0;
    bool per_pixel = false;
    for (uint32_t i = 0; i < count; i++) {
        per_pixel |= ir[i].op == SGX535_FS_LOOP && ir[i].imm;
        if (ir[i].op == SGX535_FS_TEX && ir[i].comp == SGX535_FS_TEX_IMPLICIT && ir[i].dim == 2)
            units |= (uint16_t)(1u << ir[i].index);
    }
    return per_pixel ? units : 0;
}

/* The key's level0 in a draw with the textures T. */
static uint16_t level0(const struct poulsback_fragment *f,
                       const struct poulsback_fragment_texture *const *t)
{
    uint16_t units = f->level0_units;
    for (uint32_t m = units; m; m &= m - 1u)
        if (!t[__builtin_ctz(m)]->level0)
            units &= (uint16_t)~(m & -m);
    return units;
}

/* F's TC slots; NULL, or the refusal. No vertex program writes gl_PointCoord: the vertex stage
 * gives its slot zeros and a sprite's ISP object fills it (HW-PNT-001). */
static const char *slots(struct poulsback_fragment *f)
{
    f->color = -1;
    f->colors = 0;
    f->routable = 0;
    f->fog_uniform = (uint16_t)(sgx535_fs_fog_uniform(f->ir.ir, f->ir.count) + 1);
    sgx535_fs_products(f->ir.ir, f->ir.count, &f->products);
    reduction_facts(f->ir.ir, f->ir.count, &f->reduction[0]);
    f->reductions = 1;
    color_ones(f);
    f->level0_units = level0_units(f->ir.ir, f->ir.count);
    for (uint32_t i = 0; i < f->ir.count; i++)
        f->guarded |= f->ir.ir[i].op == SGX535_FS_IF && f->ir.ir[i].imm;
    for (uint32_t v = 0; v < SGX535_FS_MAX_VARYINGS; v++) {
        const unsigned location = f->ir.varying_location[v];
        if (!f->ir.key.varying[v].components)
            continue;
        f->tcs = v + 1u;
        if (location == VARYING_SLOT_COL0)
            f->color = (int)v;
        else if (location != VARYING_SLOT_FOGC && location != VARYING_SLOT_COL1 &&
                 location != VARYING_SLOT_BFC0 && location != VARYING_SLOT_BFC1 &&
                 location != VARYING_SLOT_PNTC && location < VARYING_SLOT_VAR0 &&
                 (location < VARYING_SLOT_TEX0 || location > VARYING_SLOT_TEX7))
            return "an input other than the colour and generic varyings";
        else {
            if (location == VARYING_SLOT_COL1 || location == VARYING_SLOT_BFC0 ||
                location == VARYING_SLOT_BFC1)
                f->colors |= UINT32_C(1) << v;
            if (f->ir.key.varying[v].interp != SGX535_FS_SMOOTH)
                f->flat = true;
            /* A slot with a guest (sgx535_fs_guest) iterates another output in its free dword,
             * which may differ by vertex and leave [0, 1]: never routed. */
            else if (!(f->colors >> v & 1u) && location != VARYING_SLOT_PNTC &&
                     f->ir.key.varying[v].components == 4u && !f->ir.guest[v].component)
                f->routable |= (uint16_t)(1u << v);
        }
    }
    for (uint32_t i = 0; i < f->ir.count; i++)
        for (unsigned k = 0; f->ir.ir[i].op == SGX535_FS_TEX && k < sgx535_fs_sources(&f->ir.ir[i]);
             k++)
            if (f->ir.ir[f->ir.ir[i].src[k]].op == SGX535_FS_INPUT)
                f->routable &= (uint16_t)~(1u << f->ir.ir[f->ir.ir[i].src[k]].index);
    const uint16_t colours = sgx535_fs_color_varyings(f->ir.ir, f->ir.count);
    f->routable_locations = f->unorm_locations = 0;
    for (uint32_t v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
        if (f->routable >> v & 1u && f->ir.varying_location[v] < 64u) {
            f->routable_locations |= UINT64_C(1) << f->ir.varying_location[v];
            f->unorm_locations |= (uint64_t)(colours >> v & 1u) << f->ir.varying_location[v];
        }
    /* smooth, a varying that is alike on every vertex has the same value */
    if (sgx_use_target[f->ir.key.core].flat_colours)
        f->routable = 0;
    return NULL;
}

/* Read before the adapter scalarizes derivatives and drops their fine and coarse forms, which the
 * screen does not offer (fs_fine_derivative): whether NIR has none of those. Their size is the
 * adapter's matter, and what stands beside them the finished program's (derivative_ir). */
static bool derivative_nir(const nir_shader *nir)
{
    nir_foreach_block(block, nir_shader_get_entrypoint(nir)) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        switch (nir_instr_as_intrinsic(instr)->intrinsic) {
        case nir_intrinsic_ddx_fine:
        case nir_intrinsic_ddx_coarse:
        case nir_intrinsic_ddy_fine:
        case nir_intrinsic_ddy_coarse:
            return false;
        default:
            break;
        }
    }
    return true;
}

/* Whether a program with derivatives holds nothing that spoils them. The invalid pixels of a quad
 * compute all that a gradient or an implicit read takes (fs_emit.c compile_once), so either may
 * take any value, a texel or another gradient too, also in a loop or a branch that every pixel runs
 * alike. A discarded pixel runs to the program's end. */
static bool derivative_ir(const struct sgx535_fs_nir *fs)
{
    for (uint32_t i = 0; i < fs->count; i++) {
        const struct sgx535_fs_instruction *in = &fs->ir[i];
        if (in->op >= SGX535_FS_MOV && in->op <= SGX535_FS_SEL)
            continue;
        switch (in->op) {
        case SGX535_FS_INPUT:
            if (fs->key.varying[in->index].interp != SGX535_FS_SMOOTH)
                return false;
            break;
        case SGX535_FS_IF:
        case SGX535_FS_LOOP:
            if (in->imm) /* per pixel */
                return false;
            break;
        case SGX535_FS_CONST:
        case SGX535_FS_UNIFORM:
        case SGX535_FS_SYSTEM:
        case SGX535_FS_TEX:
        case SGX535_FS_TEXC:
        case SGX535_FS_TEXSIZE:
        case SGX535_FS_FETCH:
        case SGX535_FS_FETCHC:
        case SGX535_FS_STORE:
        case SGX535_FS_LOAD:
        case SGX535_FS_ELSE:
        case SGX535_FS_ENDIF:
        case SGX535_FS_BREAK:
        case SGX535_FS_CONTINUE:
        case SGX535_FS_ENDLOOP:
        case SGX535_FS_LOCAL_INDEX:
        case SGX535_FS_LOCAL_LOAD:
        case SGX535_FS_LOCAL_STORE:
        case SGX535_FS_KILL:
        case SGX535_FS_OUTPUT:
            break;
        default:
            return false;
        }
    }
    return true;
}

static void unit_coordinates(struct poulsback_fragment *f);
static struct poulsback_fragment *
create_with(enum sgx_use_core core, const struct nir_shader *nir,
            enum sgx535_fs_status (*adapt)(uint8_t, const struct nir_shader *, uint32_t,
                                           struct sgx535_fs_nir *),
            uint32_t reserved, const char **refusal)
{
    /* the adapter's reason outlives the program it came with */
    static _Thread_local char reason[sizeof(((struct sgx535_fs_nir *)0)->reason)];
    struct poulsback_fragment *f = calloc(1, sizeof(*f));
    *refusal = "memory";
    if (f && adapt(core, nir, reserved, &f->ir) == SGX535_FS_OK) {
        *refusal = slots(f);
        for (uint32_t i = 0; !*refusal && i < f->ir.count; i++)
            if (f->ir.ir[i].op == SGX535_FS_DDX || f->ir.ir[i].op == SGX535_FS_DDY) {
                f->derivatives = derivative_nir(nir) && derivative_ir(&f->ir);
                *refusal = f->derivatives ? NULL : "derivatives";
                break;
            }
    } else if (f) {
        memcpy(reason, f->ir.reason, sizeof(reason));
        reason[sizeof(reason) - 1u] = 0;
        *refusal = reason[0] ? reason : "no reason from the compiler";
    }
    if (*refusal) {
        free(f);
        return NULL;
    }
    poulsback_program_name(f->name, sizeof(f->name), "fragment", nir);
    unit_coordinates(f);
    return f;
}
struct poulsback_fragment *poulsback_fragment_create_reserved(enum sgx_use_core core,
                                                              const struct nir_shader *nir,
                                                              uint32_t reserved,
                                                              const char **refusal)
{
    return create_with(core, nir, sgx535_fs_from_nir_reserved, reserved, refusal);
}
struct poulsback_fragment *poulsback_fragment_create(enum sgx_use_core core,
                                                     const struct nir_shader *nir,
                                                     const char **refusal)
{
    return create_with(core, nir, sgx535_fs_from_nir_reserved, 0, refusal);
}
struct poulsback_fragment *poulsback_fragment_create_unguarded(enum sgx_use_core core,
                                                               const struct nir_shader *nir,
                                                               uint32_t reserved,
                                                               const char **refusal)
{
    return create_with(core, nir, sgx535_fs_from_nir_unguarded, reserved, refusal);
}
bool poulsback_fragment_guarded(const struct poulsback_fragment *f)
{
    return f->guarded;
}

struct poulsback_fragment *poulsback_fragment_create_load(enum sgx_use_core core)
{
    struct poulsback_fragment *f = calloc(1, sizeof(*f));
    struct sgx535_fs_instruction *in;
    if (!f)
        return NULL;
    in = f->ir.ir;
    in[0] = (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT, .comp = 0};
    in[1] = (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT, .comp = 1};
    in[2] = (struct sgx535_fs_instruction){
        .op = SGX535_FS_TEX, .comp = SGX535_FS_TEX_IMPLICIT, .dim = 2, .src = {0, 1}};
    for (uint16_t c = 0; c < 4; c++) {
        in[3 + c] =
            (struct sgx535_fs_instruction){.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {2}};
        in[7 + c] = (struct sgx535_fs_instruction){.op = SGX535_FS_OUTPUT,
                                                   .index = (uint16_t)(SGX535_FS_COLOR_R + c),
                                                   .src = {(uint16_t)(3 + c)}};
    }
    f->ir.key.core = core;
    f->ir.count = 11;
    f->ir.key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    f->ir.varying_location[0] = VARYING_SLOT_VAR0;
    f->ir.sampler_mask = 1;
    slots(f);
    return f;
}

/* The inverse of the physical volume's Y/X/Z order. */
static uint16_t slice_emit(struct sgx535_fs_nir *ir, struct sgx535_fs_instruction instruction)
{
    uint16_t n = (uint16_t)ir->count++;
    ir->ir[n] = instruction;
    return n;
}
static uint16_t slice_const(struct sgx535_fs_nir *ir, float value)
{
    return slice_emit(ir,
                      (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = bits(value)});
}
static uint16_t slice_op(struct sgx535_fs_nir *ir, uint8_t op, uint16_t a, uint16_t b, uint16_t c)
{
    return slice_emit(ir, (struct sgx535_fs_instruction){.op = op, .src = {a, b, c}});
}
static bool slice_shape(uint32_t px, uint32_t py, uint32_t pz, uint32_t width, uint32_t height,
                        uint32_t slice)
{
    return px && py && pz && px <= 128 && py <= 128 && pz <= 128 && !(px & (px - 1u)) &&
           !(py & (py - 1u)) && !(pz & (pz - 1u)) && width && width <= px && height &&
           height <= py && slice < pz;
}
static void slice_output(struct poulsback_fragment *f, uint16_t x, uint16_t y, uint16_t z,
                         uint8_t dimension)
{
    struct sgx535_fs_nir *ir = &f->ir;
    const uint16_t tex = slice_emit(
        ir,
        (struct sgx535_fs_instruction){.op = SGX535_FS_TEX, .dim = dimension, .src = {x, y, z}});
    uint16_t channels[4];
    for (uint16_t c = 0; c < 4; c++)
        channels[c] = slice_emit(ir, (struct sgx535_fs_instruction){
                                         .op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {tex}});
    for (uint16_t c = 0; c < 4; c++)
        slice_emit(ir, (struct sgx535_fs_instruction){
                           .op = SGX535_FS_OUTPUT, .index = c, .src = {channels[c]}});
    ir->sampler_mask = 1;
    slots(f);
}
static struct poulsback_fragment *slice_new(enum sgx_use_core core)
{
    struct poulsback_fragment *f = calloc(1, sizeof(*f));
    if (f)
        f->ir.key.core = core;
    return f;
}
struct poulsback_fragment *poulsback_fragment_create_slice_load(enum sgx_use_core core, uint32_t px,
                                                                uint32_t py, uint32_t pz,
                                                                uint32_t width, uint32_t height,
                                                                uint32_t slice)
{
    struct poulsback_fragment *f;
    struct sgx535_fs_nir *ir;
    uint16_t x, y, z;
    if (!slice_shape(px, py, pz, width, height, slice))
        return NULL;
    if (!(f = slice_new(core)))
        return NULL;
    ir = &f->ir;
    x = slice_emit(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT, .comp = 0});
    y = slice_emit(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT, .comp = 1});
    x = slice_op(ir, SGX535_FS_MUL, x, slice_const(ir, (float)width / (float)px), 0);
    y = slice_op(ir, SGX535_FS_MUL, y, slice_const(ir, (float)height / (float)py), 0);
    z = slice_const(ir, ((float)slice + .5f) / (float)pz);
    ir->key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    ir->varying_location[0] = VARYING_SLOT_VAR0;
    slice_output(f, x, y, z, 3);
    return f;
}

struct poulsback_fragment *poulsback_fragment_create_slice(enum sgx_use_core core, uint32_t px,
                                                           uint32_t py, uint32_t pz, uint32_t width,
                                                           uint32_t height, uint32_t slice,
                                                           bool preserve)
{
    uint8_t axes[21], bits_of_axis[21];
    uint32_t n, raw_width, raw_height, count = 0;
    uint16_t x, y, q, axis[3];
    struct poulsback_fragment *f;
    struct sgx535_fs_nir *ir;
    if (!slice_shape(px, py, pz, width, height, slice))
        return NULL;
    n = px * py * pz;
    raw_width = n < 2048u ? n : 2048u;
    raw_height = n / raw_width;
    for (unsigned bit = 0; bit < 7; bit++) {
        if ((1u << bit) < py)
            axes[count] = 1, bits_of_axis[count++] = (uint8_t)bit;
        if ((1u << bit) < px)
            axes[count] = 0, bits_of_axis[count++] = (uint8_t)bit;
        if ((1u << bit) < pz)
            axes[count] = 2, bits_of_axis[count++] = (uint8_t)bit;
    }
    if (!(f = slice_new(core)))
        return NULL;
    ir = &f->ir;
    x = slice_emit(
        ir, (struct sgx535_fs_instruction){.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X});
    y = slice_emit(
        ir, (struct sgx535_fs_instruction){.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_Y});
    uint16_t minus = slice_const(ir, -1.0f), half = slice_const(ir, .5f);
    uint16_t fractional = slice_op(ir, SGX535_FS_FRACT, x, 0, 0);
    x = slice_op(ir, SGX535_FS_MAD, fractional, minus, x);
    y = slice_op(ir, SGX535_FS_MAD, y, minus, slice_const(ir, (float)raw_height));
    fractional = slice_op(ir, SGX535_FS_FRACT, y, 0, 0);
    y = slice_op(ir, SGX535_FS_MAD, fractional, minus, y);
    q = slice_op(ir, SGX535_FS_MAD, y, slice_const(ir, (float)raw_width), x);
    axis[0] = axis[1] = axis[2] = slice_const(ir, 0.0f);
    for (unsigned bit = count; bit-- > 0;) {
        const uint16_t flag =
            slice_op(ir, SGX535_FS_SGE, q, slice_const(ir, (float)(1u << bit)), 0);
        const unsigned a = axes[bit];
        q = slice_op(ir, SGX535_FS_MAD, flag, slice_const(ir, -(float)(1u << bit)), q);
        axis[a] = slice_op(ir, SGX535_FS_MAD, flag,
                           slice_const(ir, (float)(1u << bits_of_axis[bit])), axis[a]);
    }
    if (!preserve) {
        uint16_t bad = slice_op(ir, SGX535_FS_SNE, axis[2], slice_const(ir, (float)slice), 0);
        const uint16_t bad_x =
            slice_op(ir, SGX535_FS_SGE, axis[0], slice_const(ir, (float)width), 0);
        const uint16_t bad_y =
            slice_op(ir, SGX535_FS_SGE, axis[1], slice_const(ir, (float)height), 0);
        bad = slice_op(ir, SGX535_FS_MAX, bad, bad_x, 0);
        bad = slice_op(ir, SGX535_FS_MAX, bad, bad_y, 0);
        slice_emit(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_KILL, .src = {bad}});
    }
    x = slice_op(ir, SGX535_FS_ADD, axis[0], half, 0);
    x = slice_op(ir, SGX535_FS_MUL, x, slice_const(ir, 1.0f / (float)(preserve ? px : width)), 0);
    y = slice_op(ir, SGX535_FS_ADD, axis[1], half, 0);
    y = slice_op(ir, SGX535_FS_MUL, y, slice_const(ir, 1.0f / (float)(preserve ? py : height)), 0);
    uint16_t z = slice_op(ir, SGX535_FS_ADD, axis[2], half, 0);
    z = slice_op(ir, SGX535_FS_MUL, z, slice_const(ir, 1.0f / (float)pz), 0);
    slice_output(f, x, y, z, preserve ? 3 : 2);
    return f;
}

static void free_forms(struct body *b)
{
    if (b->whole)
        free(b->whole->dead);
    free(b->whole);
    free(b->dead);
    b->whole = b->dead = NULL, b->dead_tried = false;
}

void poulsback_fragment_destroy(struct poulsback_fragment *f)
{
    for (uint32_t i = 0; f && i < VARIANTS; i++)
        free(f->variant[i]);
    for (uint32_t i = 0; f && i < BODIES; i++)
        free_forms(&f->body[i]);
    free(f);
}

bool poulsback_fragment_reads_color(const struct poulsback_fragment *f)
{
    return f->color >= 0;
}

bool poulsback_fragment_reads_point_coord(const struct poulsback_fragment *f)
{
    return f->ir.key.varying[0].components && f->ir.varying_location[0] == VARYING_SLOT_PNTC;
}

uint32_t poulsback_fragment_loop_instructions(const struct poulsback_fragment *f)
{
    return f->loop & 0xffffu;
}

const struct sgx535_loop_draw *poulsback_fragment_loops(const struct poulsback_fragment *f)
{
    return f->loop ? &f->loops : NULL;
}

bool poulsback_fragment_level_in_flow(const struct poulsback_fragment *f)
{
    return f->level_in_flow;
}

bool poulsback_fragment_loops_at_all(const struct poulsback_fragment *f)
{
    return f->ir.trips.count != 0;
}

const char *poulsback_fragment_name(const struct poulsback_fragment *f)
{
    return f->name;
}

bool poulsback_fragment_unrolled(const struct poulsback_fragment *f)
{
    return f->ir.unrolled;
}

/* Whether IN is a 2D read at the implicit LOD, without offset or projector, at one smooth varying's
 * components 0 and 1, or (*PAIR 1) 2 and 3, a coordinate the linker packed there and USE issues. */
static bool coordinate_read(const struct poulsback_fragment *f,
                            const struct sgx535_fs_instruction *in, unsigned *pair)
{
    uint32_t v;
    return sgx535_fs_pair_read(f->ir.ir, in, &v, pair) &&
           f->ir.key.varying[v].interp == SGX535_FS_SMOOTH;
}
static bool direct_read(const struct poulsback_fragment *f, const struct sgx535_fs_instruction *in)
{
    unsigned pair;
    return coordinate_read(f, in, &pair) && !pair;
}

int poulsback_fragment_unit_varying(const struct poulsback_fragment *f, unsigned unit,
                                    uint32_t *readers)
{
    const struct sgx535_fs_instruction *ir = f->ir.ir;
    int v = -1;
    *readers = 0;
    for (uint32_t i = 0; i < f->ir.count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        if (in->op != SGX535_FS_TEX || in->index != unit)
            continue;
        if (!direct_read(f, in) || (v >= 0 && v != ir[in->src[0]].index))
            return -1;
        v = ir[in->src[0]].index;
    }
    /* every other use must be such a read; a split pair's second slot is no coordinate of its
     * own */
    uint32_t pairs;
    /* such a slot is no input of the program's own */
    return v < 0 || f->ir.varying_component[v] || ((f->twins | f->scaled) >> v & 1u) ||
                   !poulsback_fragment_varying_readers(f, (uint32_t)v, readers, &pairs) ||
                   pairs != 1u
               ? -1
               : f->ir.varying_location[v];
}

bool poulsback_fragment_varying_readers(const struct poulsback_fragment *f, uint32_t v,
                                        uint32_t *readers, uint32_t *pairs)
{
    const struct sgx535_fs_instruction *ir = f->ir.ir;
    *readers = *pairs = 0;
    for (uint32_t i = 0; i < f->ir.count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        for (unsigned k = 0; k < sgx535_fs_sources(in); k++) {
            const struct sgx535_fs_instruction *x = &ir[in->src[k]];
            unsigned pair;
            if (x->op != SGX535_FS_INPUT || x->index != v)
                continue;
            if (k > 1 || !coordinate_read(f, in, &pair))
                return false;
            *readers |= 1u << in->index;
            *pairs |= 1u << pair;
        }
    }
    return true;
}

/* The coordinate of IN, a 2D read at the implicit LOD, into *C: a smooth slot's components 0 and 1,
 * unchanged or each times a uniform dword. */
static bool read_coordinate(const struct sgx535_fs_nir *ir, const struct sgx535_fs_instruction *in,
                            struct poulsback_fragment_coordinate *c)
{
    if (in->op != SGX535_FS_TEX || in->dim != 2 || in->comp != SGX535_FS_TEX_IMPLICIT ||
        in->mod[0] || in->mod[1] || in->imm)
        return false;
    memset(c, 0, sizeof(*c));
    for (unsigned k = 0; k < 2u; k++) {
        const struct sgx535_fs_instruction *x = &ir->ir[in->src[k]], *input = x, *uniform = NULL;
        if (x->op == SGX535_FS_MUL && !x->mod[0] && !x->mod[1]) {
            const unsigned a = ir->ir[x->src[0]].op == SGX535_FS_INPUT ? 0u : 1u;
            input = &ir->ir[x->src[a]], uniform = &ir->ir[x->src[1u - a]];
            if (uniform->op != SGX535_FS_UNIFORM || uniform->comp)
                return false;
        }
        if (input->op != SGX535_FS_INPUT || input->comp != k || (k && input->index != c->slot) ||
            (k && (c->scale[0] == UINT16_MAX) != !uniform))
            return false;
        c->slot = input->index;
        c->scale[k] = uniform ? uniform->index : UINT16_MAX;
    }
    /* never gl_PointCoord, which the sprite fills in slot 0 alone, nor a colour */
    const unsigned location = ir->varying_location[c->slot];
    return ((location >= VARYING_SLOT_TEX0 && location <= VARYING_SLOT_TEX7) ||
            location >= VARYING_SLOT_VAR0) &&
           ir->key.varying[c->slot].interp == SGX535_FS_SMOOTH &&
           !ir->key.varying[c->slot].packed && !ir->varying_component[c->slot] &&
           !ir->guest[c->slot].component;
}

static void unit_coordinates(struct poulsback_fragment *f)
{
    uint32_t read = 0, bad = 0;
    for (uint32_t i = 0; i < f->ir.count; i++) {
        const struct sgx535_fs_instruction *in = &f->ir.ir[i];
        struct poulsback_fragment_coordinate here;
        if (in->op != SGX535_FS_TEX || in->index >= SGX535_FS_MAX_SAMPLERS)
            continue;
        const uint32_t bit = 1u << in->index;
        if (!read_coordinate(&f->ir, in, &here) ||
            (read & bit && memcmp(&here, &f->coordinate[in->index], sizeof(here))))
            bad |= bit;
        else
            f->coordinate[in->index] = here;
        read |= bit;
    }
    f->coordinate_units = read & ~bad;
    f->twin_candidates = 0;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        const struct poulsback_fragment_coordinate *c = &f->coordinate[u];
        bool shared = false;
        for (uint32_t w = 0; w < SGX535_FS_MAX_SAMPLERS; w++)
            shared |= w != u && f->coordinate_units >> w & 1u && f->coordinate[w].slot == c->slot &&
                      f->coordinate[w].scale[0] == UINT16_MAX;
        if (f->coordinate_units >> u & 1u && (c->scale[0] != UINT16_MAX || shared))
            f->twin_candidates |= 1u << u;
    }
}

bool poulsback_fragment_unit_coordinate(const struct poulsback_fragment *f, unsigned unit,
                                        struct poulsback_fragment_coordinate *c)
{
    if (unit >= SGX535_FS_MAX_SAMPLERS || !(f->coordinate_units >> unit & 1u))
        return false;
    *c = f->coordinate[unit];
    return true;
}

uint32_t poulsback_fragment_twin_candidates(const struct poulsback_fragment *f)
{
    return f->twin_candidates;
}

bool poulsback_fragment_slot_scale(const struct poulsback_fragment *f, uint32_t slot,
                                   uint16_t scale[2])
{
    if (!(f->scaled >> slot & 1u))
        return false;
    memcpy(scale, f->scale[slot], sizeof(f->scale[slot]));
    return true;
}

static bool slot_live(const struct sgx535_fs_nir *ir, uint32_t v)
{
    bool live[SGX535_FS_MAX_INSTRUCTIONS] = {false};
    for (uint32_t i = ir->count; i-- > 0;) {
        const struct sgx535_fs_instruction *in = &ir->ir[i];
        live[i] |=
            !(in->op <= SGX535_FS_SEL || in->op == SGX535_FS_TEX || in->op == SGX535_FS_TEXC ||
              in->op == SGX535_FS_TEXSIZE || in->op == SGX535_FS_FETCH ||
              in->op == SGX535_FS_FETCHC || in->op == SGX535_FS_LOAD);
        if (!live[i])
            continue;
        if (in->op == SGX535_FS_INPUT && in->index == v)
            return true;
        for (unsigned k = 0; k < sgx535_fs_sources(in); k++)
            if (in->src[k] < i)
                live[in->src[k]] = true;
    }
    return false;
}

static void drop_slot(struct poulsback_fragment *n, uint32_t s)
{
    struct sgx535_fs_nir *ir = &n->ir;
    const uint32_t low = (1u << s) - 1u;
    for (uint32_t u = s; u + 1u < SGX535_FS_MAX_VARYINGS; u++) {
        ir->key.varying[u] = ir->key.varying[u + 1u];
        ir->varying_location[u] = ir->varying_location[u + 1u];
        ir->varying_component[u] = ir->varying_component[u + 1u];
        ir->guest[u] = ir->guest[u + 1u];
        memcpy(n->scale[u], n->scale[u + 1u], sizeof(n->scale[u]));
    }
    ir->key.varying[SGX535_FS_MAX_VARYINGS - 1u] = (struct sgx535_fs_varying){0};
    n->twins = (n->twins & low) | (n->twins >> (s + 1u)) << s;
    n->scaled = (n->scaled & low) | (n->scaled >> (s + 1u)) << s;
    for (uint32_t i = 0; i < ir->count; i++)
        if (ir->ir[i].op == SGX535_FS_INPUT && ir->ir[i].index > s)
            ir->ir[i].index--;
}

struct poulsback_fragment *
poulsback_fragment_create_twins(const struct poulsback_fragment *f,
                                const uint8_t group[SGX535_FS_MAX_SAMPLERS])
{
    struct poulsback_fragment_coordinate at[SGX535_FS_MAX_SAMPLERS + 1u];
    uint32_t units[SGX535_FS_MAX_SAMPLERS + 1u] = {0}, groups = 0;
    uint8_t slot_of[SGX535_FS_MAX_SAMPLERS + 1u];
    if (f->derivatives || f->twins || f->scaled)
        return NULL;
    for (unsigned u = 0; u < SGX535_FS_MAX_SAMPLERS; u++) {
        struct poulsback_fragment_coordinate c;
        const unsigned g = group[u];
        if (!g)
            continue;
        if (g > SGX535_FS_MAX_SAMPLERS || !poulsback_fragment_unit_coordinate(f, u, &c) ||
            (units[g] && memcmp(&at[g], &c, sizeof(c))))
            return NULL;
        groups += !units[g];
        at[g] = c, units[g] |= 1u << u;
    }
    /* room for a slot each */
    if (!groups || f->tcs + groups > SGX535_FS_MAX_VARYINGS ||
        f->tcs + groups > SGX535_VERTEX_TCS ||
        f->ir.count + 2u * groups > SGX535_FS_MAX_INSTRUCTIONS)
        return NULL;
    struct poulsback_fragment *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    struct sgx535_fs_nir *ir = &n->ir;
    *ir = f->ir;
    const uint16_t shift = (uint16_t)(2u * groups);
    memmove(&ir->ir[shift], ir->ir, ir->count * sizeof(ir->ir[0]));
    ir->count += shift;
    for (uint32_t i = shift; i < ir->count; i++)
        for (unsigned k = 0; k < sgx535_fs_sources(&ir->ir[i]); k++)
            ir->ir[i].src[k] = (uint16_t)(ir->ir[i].src[k] + shift);
    uint32_t s = f->tcs, j = 0;
    for (unsigned g = 1; g <= SGX535_FS_MAX_SAMPLERS; g++) {
        if (!units[g])
            continue;
        slot_of[g] = (uint8_t)s;
        for (uint8_t k = 0; k < 2u; k++)
            ir->ir[2u * j + k] = (struct sgx535_fs_instruction){
                .op = SGX535_FS_INPUT, .comp = k, .index = (uint16_t)s};
        for (uint32_t i = shift; i < ir->count; i++)
            if (ir->ir[i].op == SGX535_FS_TEX && units[g] >> ir->ir[i].index & 1u)
                ir->ir[i].src[0] = (uint16_t)(2u * j), ir->ir[i].src[1] = (uint16_t)(2u * j + 1u);
        ir->key.varying[s] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        ir->varying_location[s] = ir->varying_location[at[g].slot];
        ir->varying_component[s] = 0;
        ir->guest[s] = (struct sgx535_fs_guest){0, 0};
        n->twins |= 1u << s;
        if (at[g].scale[0] != UINT16_MAX) {
            n->scaled |= 1u << s;
            memcpy(n->scale[s], at[g].scale, sizeof(n->scale[s]));
        }
        s++, j++;
    }
    /* A slot whose every read moved gives its place to its first own coordinate. */
    for (unsigned g = SGX535_FS_MAX_SAMPLERS; g >= 1u; g--) {
        const uint32_t v = units[g] ? at[g].slot : 0u;
        bool first = units[g] != 0;
        for (unsigned h = 1; first && h < g; h++)
            first = !units[h] || at[h].slot != v;
        if (!first || slot_live(ir, v))
            continue;
        const uint32_t own = slot_of[g];
        for (uint32_t i = 0; i < ir->count; i++) {
            struct sgx535_fs_instruction *x = &ir->ir[i];
            if (x->op == SGX535_FS_INPUT && x->index == v)
                *x = (struct sgx535_fs_instruction){.op = SGX535_FS_CONST};
            else if (x->op == SGX535_FS_INPUT && x->index == own)
                x->index = (uint16_t)v;
        }
        ir->key.varying[v] = ir->key.varying[own];
        n->scaled = (n->scaled & ~(1u << v)) | (n->scaled >> own & 1u) << v;
        memcpy(n->scale[v], n->scale[own], sizeof(n->scale[v]));
        drop_slot(n, own);
    }
    n->tcs = 0;
    slots(n);
    return n;
}

bool poulsback_fragment_unit_slots(const struct poulsback_fragment *f, unsigned unit,
                                   uint32_t *slots)
{
    const struct sgx535_fs_instruction *ir = f->ir.ir;
    *slots = 0;
    for (uint32_t i = 0; i < f->ir.count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        uint32_t v;
        unsigned pair;
        if (in->op != SGX535_FS_TEX || in->index != unit)
            continue;
        if (!sgx535_fs_pair_read(ir, in, &v, &pair) ||
            f->ir.key.varying[v].interp != SGX535_FS_SMOOTH)
            return false;
        *slots |= 1u << v;
    }
    return true;
}

uint32_t poulsback_fragment_folds(const struct poulsback_fragment *f, const struct nir_shader *nir,
                                  struct sgx535_fs_fold out[SGX535_FS_FOLDS])
{
    const uint32_t counts = f->ir.folds_counts ? sgx535_fs_nir_fold_candidates(nir, out) : 0;
    return counts ? counts : sgx535_fs_fold_candidates(f->ir.ir, f->ir.count, out);
}
uint32_t poulsback_fragment_samplers(const struct poulsback_fragment *f)
{
    return f->ir.sampler_mask;
}

uint32_t poulsback_fragment_tcs(const struct poulsback_fragment *f,
                                struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS])
{
    for (uint32_t v = 0; v < f->tcs; v++)
        tc[v] = (struct sgx535_vertex_tc){
            .location = (uint16_t)(f->ir.varying_location[v] |
                                   (f->ir.varying_component[v] ? SGX535_VERTEX_FROM_Z : 0u) |
                                   (f->twins >> v & 1u ? SGX535_VERTEX_TWIN : 0u)),
            .components = (int)v == f->color ? 4u : f->ir.key.varying[v].components,
            .guest = f->ir.guest[v].location,
            .guest_component = f->ir.guest[v].component};
    return f->tcs;
}

static enum sgx535_fs_status body_compile(struct poulsback_fragment *f,
                                          const struct sgx535_fs_key *key,
                                          struct sgx535_fs_program *out)
{
    poulsback_metrics_compiled(POULSBACK_METRICS_FS_BODY);
    const enum sgx535_fs_status status = sgx535_fs_compile(f->ir.ir, f->ir.count, key, out);
    /* a looped body without its truncation witness stays silent past its cap: counted */
    if (status == SGX535_FS_OK && out->unwitnessed)
        poulsback_metrics_loop_unwitnessed();
    return status;
}
/* COL0 as one U8 dword from the vertex's BASE colour (V0; USECOLFLOAT clear, EMGD's 0x0dc0a00f) in
 * place of four F32 words through TC0: B takes that body when it compiles no longer and no wider
 * than the F32 one. Only a clamped colour (GL 2.1 2.14.9) that is the first varying, whose place
 * after POSITION is the BASE colour's. V0's U8 interpolation rounds one step apart from PCKU8F32 at
 * some values, so a smooth colour that reaches COLOR0 alone, or a chain scaled by 4 or 8, keeps
 * F32, and the compiler counts it among a product's rounded bytes (fs_emit.c rounding_bounded).
 * Only the layouts read back on both devices pack: a smooth V0 as the first issue and nothing but
 * texture reads after it, each right after the one before (one texel, with or without the alpha
 * test's ZABS, and two texels, read back with the view model's chain, where EMGD issues texture 0
 * with V0; docs/internals/compiler/index.md). Not known: where the issue after a flat V0 lands
 * (docs/internals/compiler/fragment.md#packed-col0), so a flat one packs only as the draw's one
 * issue, with none after it. Not measured: an F32 coordinate after V0. Both stay F32. */
static void body_packed(struct poulsback_fragment *f, const struct sgx535_fs_key *f32,
                        struct body *b)
{
    struct sgx535_fs_key key = *f32;
    const bool flat = key.varying[0].interp == SGX535_FS_FLAT;
    struct sgx535_fs_program *p = malloc(sizeof(*p));
    if (!p || key.varying[0].components != 4u ||
        (flat && (!b->flat_last || b->program.iteration_count != 1u || b->program.kill != 0xffu ||
                  b->program.kill_pred))) {
        free(p);
        return;
    }
    key.varying[0].packed = SGX535_FS_PACKED_V0;
    key.unorm &= (uint16_t)~1u;
    bool proven = body_compile(f, &key, p) == SGX535_FS_OK &&
                  (p->color_form == SGX535_FS_COLOR_WORD ||
                   (p->color_form == SGX535_FS_COLOR_CHAINED_WORD && p->color_scale <= 2u &&
                    p->color_pre.opcode == SGX535_USE_SOP2)) &&
                  (flat || p->color_word.opcode == SGX535_USE_SOP2) &&
                  p->instruction_count <= b->program.instruction_count &&
                  p->primary <= b->program.primary;
    for (uint32_t i = 0; proven && i < p->iteration_count; i++)
        proven = p->iteration[i].texture || p->iteration[i].source == SGX535_FS_FROM_PACKED_V0;
    if (proven) {
        b->program = *p;
        b->packed = true;
    }
    free(p);
}

/* The slots of the colours, which the shade model makes flat. */
static uint32_t flat_slots(const struct poulsback_fragment *f)
{
    return f->colors | (f->color >= 0 ? 1u << f->color : 0u);
}

/* B's program for its key, under an id of its own. */
static void body_build(struct poulsback_fragment *f, struct body *b)
{
    struct sgx535_fs_key key = f->ir.key;
    const struct reduction *r = &f->reduction[b->reduction];
    b->id = next_id(), b->refusal = NULL, b->packed = false;
    if (f->color >= 0) {
        key.varying[f->color].interp = b->flat ? SGX535_FS_FLAT : SGX535_FS_SMOOTH;
        key.varying[f->color].packed = 0;
    }
    key.unorm = b->unorm;
    /* The secondary and back colours follow the shade model too; one the program declares flat
     * stays flat. */
    for (uint32_t v = 0; b->flat && v < SGX535_FS_MAX_VARYINGS; v++)
        if (f->colors >> v & 1u)
            key.varying[v].interp = SGX535_FS_FLAT;
    b->flat_colours = 0;
    if (b->flat && sgx_use_target[key.core].flat_colours)
        for (uint32_t m = flat_slots(f); m; m &= m - 1u) {
            key.varying[b->flat_colours].packed = (uint8_t)(SGX535_FS_PACKED_V0 + b->flat_colours);
            key.unorm &= (uint16_t)~(1u << b->flat_colours++);
        }
    /* Alike on every vertex: any provoking vertex gives the same value
     * (docs/internals/mesa/draw-state.md#constants-flat-shading-and-ownership). */
    for (uint32_t v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
        if (b->routed >> v & 1u)
            key.varying[v].interp = SGX535_FS_FLAT;
    key.unorm_uniform = b->unorm_uniform;
    key.unorm_channels = b->unorm_uniform ? r->color_channels : 0u;
    key.unorm_fog = b->unorm_fog;
    key.zero_uniforms = r->zero, key.one_uniforms = r->one;
    key.color_matrix_f16 = b->color_matrix_f16;
    key.swap_rb = b->swap_rb;
    key.alpha_dead = b->alpha_dead;
    key.compute = !b->whole_work;
    key.frag_origin = b->frag_origin;
    key.level0 = b->level0;
    memcpy(key.sampler, b->sampler, sizeof(key.sampler));
    if (body_compile(f, &key, &b->program) != SGX535_FS_OK)
        b->refusal = b->program.reason ? b->program.reason : "no reason from the compiler";
    else if (b->unorm & 1u && f->color == 0 && !b->flat_colours)
        body_packed(f, &key, b);
}

/* Whether X was compiled for the forms of the UNITS a program samples in T; its others are zero. */
static bool body_forms(const struct body *x, uint32_t units,
                       const struct poulsback_fragment_texture *const *t)
{
    for (; units; units &= units - 1u) {
        const uint32_t u = (uint32_t)__builtin_ctz(units);
        if (memcmp(&x->sampler[u], &t[u]->form, sizeof(x->sampler[u])))
            return false;
    }
    return true;
}

static struct body *body(struct poulsback_fragment *f, bool flat, bool flat_last, uint16_t unorm,
                         uint16_t routed, uint16_t unorm_uniform, uint16_t unorm_fog,
                         uint8_t reduction, bool color_matrix_f16, bool swap_rb, bool frag_origin,
                         const struct poulsback_fragment_texture *const *texture)
{
    struct body *b = &f->body[0];
    const uint16_t at_level0 = level0(f, texture);
    for (uint32_t i = 0; i < BODIES; i++) {
        struct body *x = &f->body[(f->body_at + i) % BODIES];
        if (x->id && x->flat == flat && x->flat_last == flat_last && x->unorm == unorm &&
            x->routed == routed && x->unorm_uniform == unorm_uniform && x->unorm_fog == unorm_fog &&
            x->reduction == reduction && x->color_matrix_f16 == color_matrix_f16 &&
            x->swap_rb == swap_rb && x->frag_origin == frag_origin && x->zabs == f->ir.key.zabs &&
            x->level0 == at_level0 && body_forms(x, f->ir.sampler_mask, texture)) {
            x->used = ++f->uses;
            f->body_at = (uint32_t)(x - f->body);
            return x;
        }
        if (!x->id ? b->id != 0 : b->id && x->used < b->used)
            b = x;
    }
    free_forms(b);
    b->used = ++f->uses, b->flat = flat, b->flat_last = flat_last, b->unorm = unorm;
    b->routed = routed;
    b->unorm_uniform = unorm_uniform, b->unorm_fog = unorm_fog, b->reduction = reduction;
    b->color_matrix_f16 = color_matrix_f16, b->swap_rb = swap_rb;
    b->frag_origin = frag_origin, b->zabs = f->ir.key.zabs;
    b->level0 = at_level0;
    memset(b->sampler, 0, sizeof(b->sampler));
    for (uint32_t m = f->ir.sampler_mask; m; m &= m - 1u)
        b->sampler[__builtin_ctz(m)] = texture[__builtin_ctz(m)]->form;
    f->body_at = (uint32_t)(b - f->body);
    body_build(f, b);
    return b;
}

/* A form of B's key that takes no slot, where it would push out a body that draws use: WHOLE_WORK
 * or ALPHA_DEAD beside what B is. NULL: no memory. */
static struct body *body_form(struct poulsback_fragment *f, const struct body *b, bool whole_work,
                              bool alpha_dead)
{
    struct body *x = malloc(sizeof(*x));
    if (!x)
        return NULL;
    *x = *b;
    x->whole = x->dead = NULL, x->dead_tried = false;
    x->whole_work |= whole_work, x->alpha_dead |= alpha_dead;
    body_build(f, x);
    return x;
}

/* B's form without the alpha, for a key that never reads it: where it compiles and is shorter, or
 * has the byte form B lacks. NULL: B itself. B's key alone decides, so it is asked once in B's
 * life. Without memory for it the next draw asks again; a compiler that has none refuses it for
 * good, as it does any body. */
static const struct body *body_dead(struct poulsback_fragment *f, struct body *b)
{
    if (b->dead_tried)
        return b->dead;
    struct body *d = body_form(f, b, false, true);
    if (!d)
        return NULL;
    if (d->refusal ||
        (!b->program.alpha_dead_bytes &&
         d->program.instruction_count + sgx535_fs_color_instructions(&d->program) >=
             b->program.instruction_count + sgx535_fs_color_instructions(&b->program))) {
        free(d);
        d = NULL;
    }
    b->dead = d, b->dead_tried = true;
    return d;
}

/* NULL, or why a draw cannot use the link. One for want of constants is named so, as another
 * program may leave more of them (room_make). */
static const char *link_variant(const struct body *b, const struct sgx535_fs_epilogue_key *key,
                                struct sgx535_fs_variant *out)
{
    const enum sgx535_fs_status status = sgx535_fs_link(&b->program, key, out);
    if (status == SGX535_FS_ERR_LIMIT && out->stencil_pt)
        return out->reason && !strncmp(out->reason, "constants", 9)
                   ? "constants for the stencil workaround of a cut draw mask"
                   : "no room for the stencil workaround of a cut draw mask";
    return status == SGX535_FS_OK ? NULL : out->reason ? out->reason : "the epilogue";
}

/* NULL: no memory. A refused link is cached with its reason. */
static struct variant *variant(struct poulsback_fragment *f, const struct body *b,
                               const struct sgx535_fs_epilogue_key *key)
{
    struct sgx535_fs_epilogue_key one_sided;
    struct variant *v;
    uint32_t slot = 0;
    /* a program that does not decide on its pixel has one variant for equal and different faces */
    if (key->two_sided && !sgx535_fs_visibility(&b->program, key)) {
        one_sided = *key;
        one_sided.two_sided = 0;
        key = &one_sided;
    }
    for (uint32_t k = 0; k < VARIANTS; k++) {
        const uint32_t i = (f->variant_at + k) % VARIANTS;
        v = f->variant[i];
        if (v && v->body == b->id && !memcmp(&v->key, key, sizeof(*key))) {
            v->used = ++f->uses;
            f->variant_at = i;
            return v;
        }
        if (!v || (f->variant[slot] && v->used < f->variant[slot]->used))
            slot = i;
    }
    if (!f->variant[slot] && !(f->variant[slot] = malloc(sizeof(*v))))
        return NULL;
    v = f->variant[slot];
    f->variant_at = slot;
    *v = (struct variant){b->id, *key, next_id(), ++f->uses, NULL, {{0}}};
    v->refusal = link_variant(b, key, &v->linked);
    if (!v->refusal && poulsback_trace_on()) {
        const uint32_t *w = v->linked.words, n = 2u * v->linked.instruction_count;
        fprintf(stderr,
                "poulsback trace: fs: variant %llu%s: blend %u alpha test %u logic %u "
                "stencil_pt %u%s target %u colormask %x, %u instructions:",
                (unsigned long long)v->id, b->alpha_dead ? " (alpha-dead body)" : "", key->blend,
                key->alpha_test, key->logic, key->stencil_pt, key->two_sided ? " two_sided" : "",
                key->target, key->colormask, n / 2u);
        for (uint32_t k = 0; k < n; k += 2u)
            fprintf(stderr, " %08x:%08x", w[k], w[k + 1u]);
        fputc('\n', stderr);
    }
    return v;
}

/* Whether K is word 0 of a unit's words for a read at an explicit LOD. */
static bool explicit_word0(const struct sgx535_fs_constant *k)
{
    return (k->kind == SGX535_FS_CONSTANT_TEXTURE ||
            k->kind == SGX535_FS_CONSTANT_TEXTURE_DECODE) &&
           (k->value & SGX535_FS_TEXTURE_EXPLICIT) && !(k->value & 3u);
}
/* T's *WORD0 for a read at a LOD of its own, which no gradient on a copy's texels or on a texture in
 * rows made larger and no MIN_LOD's level smaller. False: the field has no such bias. */
static bool own_lod_word0(uint32_t *word0, const struct poulsback_fragment_texture *t)
{
    return sgx535_texture_word0_explicit(word0, t->lod_rebase,
                                         (uint32_t)t->lod_copy + t->rows_bias);
}

/* constant() for every kind but a uniform's own word. */
static bool other_constant(const struct sgx535_fs_constant *k,
                           const struct poulsback_fragment_state *s, uint32_t *word)
{
    const uint8_t *cb0 = s->cb0;
    const uint32_t bytes = cb0 ? s->bytes : 0, height = s->height;
    const struct poulsback_fragment_texture *t;
    uint32_t u = 0, feedback[2];
    struct sgx535_fs_feedback face;
    if (k->kind == SGX535_FS_CONSTANT_UNIFORM_INT || k->kind == SGX535_FS_CONSTANT_UNIFORM_BOOL) {
        if (k->value >= bytes / 4u)
            return false;
        memcpy(&u, cb0 + 4u * k->value, 4);
    }
    switch (k->kind) {
    case SGX535_FS_CONSTANT_NONE:
        *word = 0;
        return true;
    case SGX535_FS_CONSTANT_UNIFORM_INT:
        *word = bits((float)(int32_t)u);
        return true;
    case SGX535_FS_CONSTANT_UNIFORM_BOOL:
        *word = bits(u ? 1.0f : 0.0f);
        return true;
    case SGX535_FS_CONSTANT_UNIFORM_U8X4: {
        /* the blend colour's order: B8G8R8A8, R in byte 2 */
        float c[4];
        if (k->value > bytes / 4u || bytes / 4u - k->value < 4u)
            return false;
        memcpy(c, cb0 + 4u * k->value, sizeof(c));
        *word = (uint32_t)float_to_ubyte(c[2]) | (uint32_t)float_to_ubyte(c[1]) << 8 |
                (uint32_t)float_to_ubyte(c[0]) << 16 | (uint32_t)float_to_ubyte(c[3]) << 24;
        return true;
    }
    case SGX535_FS_CONSTANT_UNIFORM_U8X1: {
        float c;
        if (k->value >= bytes / 4u)
            return false;
        memcpy(&c, cb0 + 4u * k->value, sizeof(c));
        *word = (uint32_t)float_to_ubyte(c) * 0x01010101u;
        return true;
    }
    case SGX535_FS_CONSTANT_UNIFORM_F16X2:
        *word = 0;
        for (unsigned half = 0; half < 2; half++) {
            const uint32_t spec = k->value >> (16u * half) & 0xffffu;
            uint32_t f = 0;
            if (spec == SGX535_FS_F16_ONE)
                f = 0x3c00u;
            else if (spec != SGX535_FS_F16_ZERO) {
                if (spec >= bytes / 4u)
                    return false;
                memcpy(&u, cb0 + 4u * spec, 4);
                f = sgx535_fs_f32_to_f16(u);
            }
            *word |= f << (16u * half);
        }
        return true;
    case SGX535_FS_CONSTANT_LITERAL:
        *word = k->value;
        return true;
    case SGX535_FS_CONSTANT_MEMORY_MASK: /* poulsback_fragment_memory */
        *word = 0;
        return true;
    case SGX535_FS_CONSTANT_FRAG_Y: /* the window: y = height - y */
        *word = bits((float)height);
        return true;
    case SGX535_FS_CONSTANT_FRAG_X:
        *word = bits((float)s->frag_x);
        return true;
    case SGX535_FS_CONSTANT_FRAG_YSIGN:
        *word = bits(-1.0f);
        return true;
    case SGX535_FS_CONSTANT_FACING: /* the window: g16 bit 0 is clear for CW */
        *word = s->isp.front_ccw;
        return true;
    case SGX535_FS_CONSTANT_EPILOGUE:
        face = s->feedback;
        if (k->value >= SGX535_FS_FEEDBACK2) {
            /* the second face's words: its reference and masks in the first's place */
            face.stencil_ref = face.back_ref;
            face.stencil_mask = face.back_mask;
            face.stencil_writemask = face.back_writemask;
        }
        sgx535_fs_feedback_words(&face, feedback);
        *word = k->value == SGX535_FS_BLEND_COLOR ? s->blend_color
                : k->value == SGX535_FS_FEEDBACK0 || k->value == SGX535_FS_FEEDBACK2 ? feedback[0]
                                                                                     : feedback[1];
        return k->value <= SGX535_FS_FEEDBACK3;
    case SGX535_FS_CONSTANT_TEXTURE_DECODE:
        t = s->texture[k->value >> 4 & 15u];
        if (!t)
            return false;
        *word = t->words.word[k->value & 3u];
        if (!(k->value & 3u)) /* the unit filters only what USE decodes behind it */
            *word = sgx535_texture_word0_decoded(
                &t->words, t->form.decode != SGX535_FS_DECODE_NONE && !t->form.decode_linear);
        return !explicit_word0(k) || own_lod_word0(word, t);
    case SGX535_FS_CONSTANT_TEXTURE_LEVEL0:
        t = s->texture[k->value >> 4 & 15u];
        if (!t)
            return false;
        *word =
            (k->value & 3u) ? t->words.word[k->value & 3u] : sgx535_texture_word0_level0(&t->words);
        return true;
    case SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL:
        t = s->texture[k->value >> 8 & 15u];
        if (!t || (k->value >> 4 & 15u) >= (t->form.depth_levels    ? t->form.depth_levels
                                            : t->form.volume_levels ? t->form.volume_levels
                                                                    : t->form.stride_levels))
            return false;
        *word = t->level_words[k->value >> 4 & 15u][k->value >> 2 & 3u].word[k->value & 3u];
        return true;
    case SGX535_FS_CONSTANT_LEVEL_SIZE: { /* sampler << 8 | level << 1 | axis */
        const uint32_t level = k->value >> 1 & 127u;
        t = s->texture[k->value >> 8 & 15u];
        if (!t || level >= (t->form.depth_levels ? t->form.depth_levels : t->form.stride_levels))
            return false;
        *word = t->level_size[level][k->value & 1u];
        return true;
    }
    case SGX535_FS_CONSTANT_TEXTURE_LOD:
        t = s->texture[k->value >> 4 & 15u];
        if (!t || !t->form.fractional_lod_clamp)
            return false;
        *word = t->lod_words.word[k->value & 3u];
        return true;
    case SGX535_FS_CONSTANT_LOD:
    case SGX535_FS_CONSTANT_BORDER: /* sampler << 2 | one of four F32 words */
        t = s->texture[k->value >> 2 & 15u];
        if (!t)
            return false;
        *word = (k->kind == SGX535_FS_CONSTANT_LOD ? t->lod : t->border)[k->value & 3u];
        return true;
    case SGX535_FS_CONSTANT_CUBE_SCALE: /* sampler << 5 | level << 1 | field */
        t = s->texture[k->value >> 5 & 15u];
        if (t && (k->value >> 1 & 15u) < t->form.padded_levels) {
            *word = t->cube_scale[k->value >> 1 & 15u][k->value & 1u];
            return true;
        }
        return false;
    case SGX535_FS_CONSTANT_TEXTURE: /* sampler << 4 | plane << 2 | word */
        t = s->texture[k->value >> 4 & 15u];
        if (!t || (k->value >> 2 & 3u && !t->plane_bytes))
            return false;
        /* a plane's words: the first's, its address PLANE steps on */
        *word = t->words.word[k->value & 3u] +
                ((k->value & 3u) == 2u ? (k->value >> 2 & 3u) * t->plane_bytes : 0u);
        return !explicit_word0(k) || own_lod_word0(word, t);
    case SGX535_FS_CONSTANT_VOLUME_SCALE: {
        t = s->texture[k->value >> 4 & 15u];
        const unsigned axis = k->value >> 2 & 3u, part = k->value & 3u;
        if (!t || axis >= 3 || !t->stored_size[axis])
            return false;
        const uint32_t logical[3] = {t->width, t->height, t->depth};
        const float n = (float)logical[axis], p = (float)t->stored_size[axis];
        *word = bits(part == 0   ? n / p
                     : part == 1 ? 0.5f / p
                     : part == 2 ? (n - 0.5f) / p
                                 : 1.0f / p);
        return true;
    }
    case SGX535_FS_CONSTANT_APRON: { /* sampler << 2 | axis << 1 | part */
        t = s->texture[k->value >> 2 & 15u];
        if (!t || !t->form.apron)
            return false;
        const unsigned axis = k->value >> 1 & 1u;
        const uint32_t size = axis ? t->height : t->width;
        const bool container = t->form.apron == SGX535_FS_APRON_CONTAINER;
        const float n = (float)size, p = t->form.apron == SGX535_FS_APRON_COPY || container
                                             ? (float)t->stored_size[axis]
                                             : n;
        /* 1/128 texel on a wrapped or folded axis; on one the unit clamps,
         * sgx535_fs_npot_bias_steps / 1024 texel when NPOT, none when POT
         * (docs/internals/mesa/resources.md#linear-coordinate-bias) */
        const float bias = t->form.wrap[axis] != SGX535_FS_WRAP_HW ? 1.0f / 128.0f
                           : !container && size & (size - 1u)
                               ? (float)sgx535_fs_npot_bias_steps(size) / 1024.0f
                               : 0.0f; /* a container's P is a power of two */
        /* a copy's border is centred; a container's texels start at its corner */
        *word = bits(k->value & 1u ? ((container ? 0.0f : (p - n) * 0.5f) + bias) / p : n / p);
        return true;
    }
    case SGX535_FS_CONSTANT_TEXSIZE: /* sampler << 2 | dimension */
        t = s->texture[k->value >> 2 & 15u];
        if (!t)
            return false;
        /* A LOD made of the program's own gradients counts from the view's first level, also where
         * the words name the chain from level 0; cube_lambda() has that one's size (3). */
        const unsigned from =
            t->form.padded_cube == SGX535_FS_PADDED_POT_BASE ? t->form.padded_first : 0u;
        *word = bits((k->value & 3u) == 0   ? (float)(t->width >> from)
                     : (k->value & 3u) == 1 ? (float)(t->height >> from)
                     : (k->value & 3u) == 2 ? (float)MAX2(t->depth, 1u)
                                            : log2f((float)t->width) - 1.0f);
        return true;
    case SGX535_FS_CONSTANT_LOOP_CAP: /* draw_constants */
    case SGX535_FS_CONSTANT_LOCAL:    /* poulsback_fragment_local */
    case SGX535_FS_CONSTANT_COMPUTED: /* draw_constants */
    case SGX535_FS_CONSTANT_WITNESS:  /* poulsback_fragment_witness */
        *word = 0;
        return true;
    default:
        return false;
    }
}

/* False when a draw cannot supply constant K. */
static inline bool constant(const struct sgx535_fs_constant *k,
                            const struct poulsback_fragment_state *s, uint32_t *word)
{
    if (k->kind != SGX535_FS_CONSTANT_UNIFORM)
        return other_constant(k, s, word);
    if (!s->cb0 || k->value >= s->bytes / 4u)
        return false;
    memcpy(word, (const uint8_t *)s->cb0 + 4u * k->value, 4);
    return true;
}

bool poulsback_fragment_texture_constant(const struct poulsback_fragment_texture *t, uint32_t units,
                                         uint32_t kind, uint32_t value, uint32_t *word)
{
    struct poulsback_fragment_state s = {0};
    const struct sgx535_fs_constant k = {kind, value};
    switch (kind) { /* the kinds a texture alone fills */
    case SGX535_FS_CONSTANT_TEXTURE:
    case SGX535_FS_CONSTANT_TEXTURE_DECODE:
    case SGX535_FS_CONSTANT_TEXTURE_LEVEL0:
    case SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL:
    case SGX535_FS_CONSTANT_TEXSIZE:
    case SGX535_FS_CONSTANT_BORDER:
    case SGX535_FS_CONSTANT_LOD:
    case SGX535_FS_CONSTANT_APRON:
    case SGX535_FS_CONSTANT_VOLUME_SCALE:
    case SGX535_FS_CONSTANT_CUBE_SCALE:
    case SGX535_FS_CONSTANT_LEVEL_SIZE:
        break;
    default:
        return false;
    }
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        s.texture[u] = units >> u & 1u ? &t[u] : NULL;
    return constant(&k, &s, word);
}

/* A Gallium stencil face as the ISP's: Gallium's ops INCR_WRAP, DECR_WRAP and
 * INVERT are 5, 6 and 7, GL's (the ISP's) INVERT, INCR_WRAP and DECR_WRAP. */
static struct sgx535_isp_stencil isp_stencil(const struct pipe_stencil_state *s, uint8_t ref)
{
    static const uint8_t op[8] = {0, 1, 2, 3, 4, 6, 7, 5};
    return (struct sgx535_isp_stencil){(uint8_t)s->func,      ref,
                                       (uint8_t)s->valuemask, (uint8_t)s->writemask,
                                       op[s->fail_op],        op[s->zfail_op],
                                       op[s->zpass_op]};
}

/* Gallium's blend factor F as the epilogue's, plus 1; 0: none (SRC1). ONE ..
 * CONST_ALPHA are 1 .. 8, PIPE_BLENDFACTOR_INVERT_BIT their inverses (ZERO the
 * inverted ONE). */
static uint8_t blend_factor(unsigned f)
{
    static const uint8_t plain[9] = {0, 2, 3, 7, 9, 5, 15, 11, 13};
    static const uint8_t inverted[9] = {0, 1, 4, 8, 10, 6, 0, 12, 14};
    unsigned base = f & ~(unsigned)PIPE_BLENDFACTOR_INVERT_BIT;
    return base < 9u ? (f & PIPE_BLENDFACTOR_INVERT_BIT ? inverted : plain)[base] : 0;
}

static void stencil_feedback(struct poulsback_fragment_state *s)
{
    struct sgx535_fs_feedback *k = &s->feedback;
    const struct sgx535_isp_stencil *main_face = sgx535_isp_main_face(&s->isp),
                                    *other =
                                        main_face == &s->isp.back ? &s->isp.front : &s->isp.back;
    k->stencil_func = main_face->func, k->stencil_ref = main_face->ref;
    k->stencil_mask = main_face->value_mask, k->stencil_writemask = main_face->write_mask;
    k->stencil_fail = main_face->fail, k->stencil_zfail = main_face->zfail;
    k->stencil_zpass = main_face->zpass;
    k->back_func = other->func, k->back_fail = other->fail;
    k->back_zfail = other->zfail, k->back_zpass = other->zpass;
    k->back_ref = other->ref;
    k->back_mask = other->value_mask;
    k->back_writemask = other->write_mask;
    /* with two references the faces are drawn apart, or the program tests the face (two_face) */
    s->key.two_sided = poulsback_fragment_one_reference(&s->isp) &&
                       (k->back_func != k->stencil_func || k->back_fail != k->stencil_fail ||
                        k->back_zfail != k->stencil_zfail || k->back_zpass != k->stencil_zpass);
}
void poulsback_fragment_one_face(struct poulsback_fragment_state *s, bool back)
{
    if (back)
        s->isp.front = s->isp.back;
    else
        s->isp.back = s->isp.front;
    stencil_feedback(s);
}

bool poulsback_fragment_multisample(const struct pipe_rasterizer_state *rs,
                                    const struct pipe_framebuffer_state *fb)
{
    return rs->multisample && fb->samples != 1;
}
/* GL's compare functions and colour mask bits are Gallium's. The faces are as sgx535_isp_words
 * takes them: the window's GL back face first with CCW front faces. */
bool poulsback_fragment_state(const struct pipe_rasterizer_state *rs,
                              const struct pipe_depth_stencil_alpha_state *z,
                              const struct pipe_blend_state *b,
                              const struct pipe_blend_color *color,
                              const struct pipe_stencil_ref *ref,
                              const struct pipe_framebuffer_state *fb, bool flat,
                              struct poulsback_fragment_state *s)
{
    /* Gallium's logic ops (by truth table) in GL's order */
    static const uint8_t logic[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const struct pipe_rt_blend_state *rt = &b->rt[0];
    const uint8_t f[4] = {blend_factor(rt->rgb_src_factor), blend_factor(rt->rgb_dst_factor),
                          blend_factor(rt->alpha_src_factor), blend_factor(rt->alpha_dst_factor)};
    struct sgx535_fs_feedback *k = &s->feedback;
    const bool swap = poulsback_scene_color_swap_rb(fb->cbufs[0].format);
    *s = (struct poulsback_fragment_state){
        .flat = flat,
        .clamped = rs->clamp_vertex_color,
        .height = fb->height,
        .pixels = (uint64_t)fb->width * fb->height,
        .band_pixels = 2u * (uint64_t)fb->width,
        .isp = {.depth_test = z->depth_enabled,
                .depth_func = (uint8_t)z->depth_func,
                .depth_write = z->depth_writemask,
                .stencil_test = z->stencil[0].enabled,
                .front = isp_stencil(&z->stencil[0], ref->ref_value[0]),
                .back = z->stencil[1].enabled ? isp_stencil(&z->stencil[1], ref->ref_value[1])
                                              : isp_stencil(&z->stencil[0], ref->ref_value[0]),
                .offset = rs->offset_tri,
                .offset_factor = rs->offset_scale,
                .offset_units = rs->offset_tri ? rs->offset_units : 0,
                .front_ccw = rs->front_ccw,
                .colormask = poulsback_scene_color_mask((uint8_t)rt->colormask, swap)},
        .key = {.target = poulsback_scene_color_opaque(fb->cbufs[0].format)
                              ? SGX535_FS_TARGET_RGB8
                              : SGX535_FS_TARGET_B8G8R8A8,
                .colormask = poulsback_scene_color_mask((uint8_t)rt->colormask, swap)},
        .swap_rb = swap};
    /* a logic op replaces blending */
    if (b->logicop_enable) {
        s->key.logic = 1;
        s->key.logic_op = logic[b->logicop_func & 15u];
    } else if (rt->blend_enable) {
        if (!f[0] || !f[1] || !f[2] || !f[3])
            return false;
        s->key.blend = 1;
        s->key.rgb_src = (uint8_t)(f[0] - 1u), s->key.rgb_dst = (uint8_t)(f[1] - 1u);
        s->key.alpha_src = (uint8_t)(f[2] - 1u), s->key.alpha_dst = (uint8_t)(f[3] - 1u);
        s->key.rgb_eq = (uint8_t)rt->rgb_func, s->key.alpha_eq = (uint8_t)rt->alpha_func;
    }
    s->blend_color = (uint32_t)float_to_ubyte(color->color[swap ? 0 : 2]) |
                     (uint32_t)float_to_ubyte(color->color[1]) << 8 |
                     (uint32_t)float_to_ubyte(color->color[swap ? 2 : 0]) << 16 |
                     (uint32_t)float_to_ubyte(color->color[3]) << 24;
    k->depth_func = z->depth_enabled ? (uint8_t)z->depth_func : PIPE_FUNC_ALWAYS;
    k->depth_write = z->depth_enabled && z->depth_writemask;
    k->stencil_func = k->back_func = k->alpha_func = PIPE_FUNC_ALWAYS;
    k->stencil_mask = k->stencil_writemask = 0xff;
    if (s->isp.stencil_test)
        stencil_feedback(s);
    if (z->alpha_enabled) {
        s->key.alpha_test = 1;
        k->alpha_func = (uint8_t)z->alpha_func;
        k->alpha_ref = float_to_ubyte(z->alpha_ref_value);
    }
    return true;
}

/* Any finite factor and units have words. On the SGX535 ISPB takes them truncated and clamped to
 * -16..15 (sgx535_isp_words), and the draw's viewport a step of the depth buffer for each unit
 * (poulsback_context_draw_viewport); the SGX545 has them apart (sgx545_isp_offset). Neither gets an
 * offset clamp from here. Without offset_tri or a filled face the values do nothing here. */
bool poulsback_fragment_offset_supported(const struct pipe_rasterizer_state *r)
{
    return !r->offset_tri ||
           (r->fill_front != PIPE_POLYGON_MODE_FILL && r->fill_back != PIPE_POLYGON_MODE_FILL) ||
           (isfinite(r->offset_scale) && isfinite(r->offset_units) && r->offset_clamp == 0);
}
bool poulsback_fragment_writes_stencil(const struct sgx535_isp_state *s)
{
    const struct sgx535_isp_stencil *f[2] = {&s->front, &s->back};
    bool writes = false;
    for (unsigned i = 0; i < 2 && s->stencil_test; i++)
        writes |= f[i]->write_mask && (f[i]->fail || f[i]->zfail || f[i]->zpass);
    return writes;
}

bool poulsback_fragment_alpha_translucent(const struct poulsback_fragment_state *s)
{
    return s->key.alpha_test && s->isp.object == SGX535_ISP_TRIANGLES && !s->isp.back_own &&
           !s->isp.vistest && !s->isp.stencil_test && s->feedback.depth_func == PIPE_FUNC_ALWAYS &&
           !s->feedback.depth_write;
}

const char poulsback_two_references[] = "a visibility test with two stencil references or masks";
bool poulsback_fragment_one_reference(const struct sgx535_isp_state *s)
{
    return s->front.ref == s->back.ref && s->front.value_mask == s->back.value_mask &&
           s->front.write_mask == s->back.write_mask;
}

static bool isp_groups(struct variant *x, const struct sgx535_isp_state *isp,
                       struct poulsback_frame_fragment *out)
{
    struct sgx535_isp_state s = *isp;
    struct sgx535_isp_words w = {0};
    s.pass_type = x->linked.pass_type;
    s.no_color = x->linked.no_color;
    s.colormask = x->linked.colormask;
    if (!x->isp_valid || memcmp(&x->isp_state, &s, sizeof(s))) {
        x->isp_valid = true;
        x->isp_state = s;
        x->isp_ok = sgx535_isp_words(x->linked.core, &s, &w);
        x->isp[0] = w.ispa, x->isp[1] = w.ispb, x->isp[2] = w.ispc;
        x->isp[3] = w.bf_ispa, x->isp[4] = w.bf_ispb, x->isp[5] = w.bf_ispc;
        x->isp_groups = 3u | (w.has_ispc ? 4u : 0) | (w.two_sided ? 0x38u : 0);
    }
    memcpy(out->isp, x->isp, sizeof(out->isp));
    out->isp_groups = x->isp_groups;
    return x->isp_ok;
}

/* False for an entry the encoder would not have written: a stride it refuses, a second area, or
 * sa0. */
static bool local_table(uint8_t core, const struct sgx535_fs_constant *constant, uint32_t count,
                        struct poulsback_local_area *local)
{
    *local = (struct poulsback_local_area){0};
    for (uint32_t c = 0; c < count; c++)
        if (constant[c].kind == SGX535_FS_CONSTANT_LOCAL &&
            !poulsback_local_area_add(local, core, c, constant[c].value))
            return false;
    return true;
}

static bool fill_texture_bos(uint32_t sampler_mask,
                             const struct poulsback_fragment_texture *const *tex, uint32_t *bos,
                             uint32_t *count_out)
{
    uint32_t count = 0;
    for (uint32_t m = sampler_mask; m; m &= m - 1u) {
        uint32_t u = (uint32_t)__builtin_ctz(m);
        uint32_t h = tex[u]->handle;
        bool seen = false;
        for (uint32_t k = 0; k < count; k++)
            if (bos[k] == h) {
                seen = true;
                break;
            }
        if (seen)
            continue;
        if (count == POULSBACK_FRAME_FRAGMENT_TEXTURES)
            return false;
        bos[count++] = h;
    }
    *count_out = count;
    return true;
}
/* 1 + FIRST when the values there lie in [0, 1] (a NaN does not), else 0. Only CHANNELS of the
 * DWORDS a program reads count: the others are other uniforms. */
static uint16_t unorm_range(int32_t first, uint8_t channels, uint32_t dwords,
                            const struct poulsback_fragment_state *s)
{
    float c[4] = {0};
    if (first < 0 || !s->cb0 || s->bytes / 4u < (uint32_t)first + dwords)
        return 0;
    memcpy(c, (const uint8_t *)s->cb0 + 4u * (uint32_t)first, 4u * dwords);
    for (unsigned k = 0; k < 4; k++) {
        const float x = c[dwords > 1u ? k : 0u];
        if ((channels >> k & 1u) && !(x >= 0.0f && x <= 1.0f))
            return 0;
    }
    return (uint16_t)(first + 1);
}
static uint16_t color_range(const struct reduction *r, const struct poulsback_fragment_state *s)
{
    return unorm_range(r->color_uniform, r->color_channels, color_dwords(r->color_channels), s);
}
/* the fog colour's three; the alpha is never the fog's */
static uint16_t fog_range(const struct poulsback_fragment *f,
                          const struct poulsback_fragment_state *s)
{
    return unorm_range((int32_t)f->fog_uniform - 1, 7u, 3u, s);
}
static bool color_matrix_f16(const struct reduction *r, const struct poulsback_fragment_state *s)
{
    return r->has_color_matrix &&
           sgx535_fs_color_matrix_f16(&r->color_matrix, s->cb0, s->cb0 ? s->bytes / 4u : 0u);
}
/* The reduction S draws with. A program keeps the first ones its draws ask for and compiles no
 * more: a draw with other uniforms takes the one that folds the most of what it may fold. So values
 * that change with every draw ask for no more than REDUCTIONS forms
 * (docs/internals/compiler/fragment.md#products-with-uniforms-of-0-and-1). */
static uint8_t reduction(struct poulsback_fragment *f, const struct poulsback_fragment_state *s)
{
    uint32_t zero, one;
    uint8_t best = 0;
    if (!f->products.count)
        return 0;
    sgx535_fs_product_bits(&f->products, s->cb0, s->bytes / 4u, &zero, &one);
    if (!(zero | one))
        return 0;
    /* a coefficient of 1.0 belongs to that form */
    if (one && color_matrix_f16(&f->reduction[0], s))
        one = 0;
    /* a uniform colour that may enter in bytes costs nothing at 1.0, which fades pass */
    if (one & f->color_ones && color_range(&f->reduction[0], s))
        one &= ~f->color_ones;
    /* A channel of 0 is folded, which leaves F32, where each 1.0 saves its product. The whole
     * program's colour keeps its bytes in the others where that is the alpha. */
    if (one & f->joint_ones && ~one & f->joint_ones && !(zero & f->joint_zero) &&
        !(~zero & f->products.terms) && !(~(zero | one) & f->joint_rest) &&
        unorm_range(f->joint_uniform, f->joint_channels, color_dwords(f->joint_channels), s))
        one &= ~f->joint_ones;
    for (uint32_t m = f->products.units; zero | one && m; m &= m - 1u) {
        const struct poulsback_fragment_texture *t = s->texture[__builtin_ctz(m)];
        if (!t || !sgx535_fs_sampler_finite(&t->form))
            return 0;
    }
    if (!(zero | one))
        return 0;
    for (uint8_t k = 1; k < f->reductions; k++) {
        const struct reduction *r = &f->reduction[k], *b = &f->reduction[best];
        if (r->zero == zero && r->one == one)
            return k;
        if (!(r->zero & ~zero) && !(r->one & ~one) &&
            util_bitcount(r->zero) + util_bitcount(r->one) >
                util_bitcount(b->zero) + util_bitcount(b->one))
            best = k;
    }
    struct sgx535_fs_instruction *ir =
        f->reductions < REDUCTIONS ? malloc(f->ir.count * sizeof(*ir)) : NULL;
    if (!ir)
        return best;
    best = f->reductions++;
    f->reduction[best].zero = zero, f->reduction[best].one = one;
    sgx535_fs_fold_products(f->ir.ir, f->ir.count, zero, one, ir);
    reduction_facts(ir, f->ir.count, &f->reduction[best]);
    free(ir);
    /* The compile may keep the whole program, whose colour reads the folded channels too. Another
     * uniform is the form's colour only where bytes take all of it: behind a folded channel of a
     * fog the search finds the fog's. */
    struct reduction *r = &f->reduction[best];
    const struct reduction *whole = &f->reduction[0];
    if (whole->color_uniform >= 0 &&
        (r->color_uniform < 0 || r->color_uniform == whole->color_uniform || !r->color_bytes)) {
        r->color_uniform = whole->color_uniform;
        r->color_channels = color_dwords(r->color_channels) == color_dwords(whole->color_channels)
                                ? r->color_channels | whole->color_channels
                                : whole->color_channels;
    }
    return best;
}

/* Whether COLOR0's alpha is 1.0, which packs as 255, at every pixel S draws. */
static bool alpha_is_one(const struct reduction *r, const struct poulsback_fragment_state *s)
{
    if (!r->alpha_one)
        return false;
    for (uint32_t k = 0; k < r->alpha.texels; k++) {
        const struct poulsback_fragment_texture *t = s->texture[r->alpha.unit[k]];
        if (!t || !sgx535_fs_sampler_one(&t->form, r->alpha.comp[k]))
            return false;
    }
    for (uint32_t k = 0; k < r->alpha.uniforms; k++) {
        uint32_t u;
        if (!s->cb0 || r->alpha.dword[k] >= s->bytes / 4u)
            return false;
        memcpy(&u, (const uint8_t *)s->cb0 + 4u * r->alpha.dword[k], 4);
        if (u != bits(1.0f))
            return false;
    }
    return true;
}
/* Whether S's alpha test passes for every pixel: the function is ALWAYS, or passes 255 against the
 * 8-bit reference the visibility test feeds back and the alpha is 1.0 everywhere. */
static bool alpha_test_passes(const struct reduction *r, const struct poulsback_fragment_state *s)
{
    return s->key.alpha_test &&
           (s->feedback.alpha_func == PIPE_FUNC_ALWAYS ||
            ((s->feedback.alpha_func >> (s->feedback.alpha_ref == 255u ? 1 : 2) & 1u) &&
             alpha_is_one(r, s)));
}
/* Whether K's blend gives the source where its alpha is 1.0: each half adds the source times
 * ONE or SRC_ALPHA and the target times ZERO or ONE_MINUS_SRC_ALPHA. */
static bool blend_gives_source(const struct sgx535_fs_epilogue_key *k)
{
    const uint32_t one = 1u << SGX535_FS_ONE | 1u << SGX535_FS_SRC_ALPHA,
                   zero = 1u << SGX535_FS_ZERO | 1u << SGX535_FS_ONE_MINUS_SRC_ALPHA;
    return k->blend && k->rgb_eq == SGX535_FS_EQ_ADD && k->alpha_eq == SGX535_FS_EQ_ADD &&
           (one >> k->rgb_src & one >> k->alpha_src & zero >> k->rgb_dst & zero >> k->alpha_dst &
            1u);
}
/* S without a test that always passes and without a blend that gives the source, as if they were
 * off. */
static const struct poulsback_fragment_state *tested_state(const struct reduction *r,
                                                           const struct poulsback_fragment_state *s,
                                                           struct poulsback_fragment_state *copy)
{
    const bool untested = alpha_test_passes(r, s),
               opaque = blend_gives_source(&s->key) && alpha_is_one(r, s);
    if (!untested && !opaque)
        return s;
    *copy = *s;
    if (untested) {
        copy->key.alpha_test = copy->key.alpha_translucent = 0;
        copy->feedback.alpha_func = PIPE_FUNC_ALWAYS;
        copy->feedback.alpha_ref = 0;
    }
    if (opaque)
        copy->key.blend = copy->key.rgb_src = copy->key.rgb_dst = copy->key.alpha_src =
            copy->key.alpha_dst = 0;
    return copy;
}

/* F's work on S's uniforms, which is done again only when one of them has changed. False where S
 * cannot supply an input or a result is the USSE's to make. */
static bool work_done(struct poulsback_fragment *f, const struct poulsback_fragment_state *s)
{
    const struct sgx535_fs_work *w = f->work;
    bool same = f->worked;
    f->worked = false;
    for (unsigned k = 0; k < w->inputs; k++) {
        const uint32_t before = f->work_value[k];
        if (!constant(&w->input[k], s, &f->work_value[k]))
            return false;
        same &= f->work_value[k] == before;
    }
    if (!same && !sgx535_fs_compute(w, f->work_value))
        return false;
    f->worked = true;
    return true;
}

/* The same for the work of body B, F's from here on. */
static bool body_work_done(struct poulsback_fragment *f, const struct body *b,
                           const struct poulsback_fragment_state *s)
{
    f->work = b->program.work.steps ? &b->program.work : NULL;
    f->worked &= f->work_body == b->id;
    f->work_body = b->id;
    return !f->work || work_done(f, s);
}

/* False when S cannot supply a word. The work of F is done. */
static bool draw_constants(struct poulsback_fragment *f, const struct sgx535_fs_variant *v,
                           uint32_t count, const struct poulsback_fragment_state *s, uint32_t *sa)
{
    for (uint32_t c = 0; c < count; c++)
        if (!constant(&v->constant[c], s, &sa[c]))
            return false;
    for (unsigned k = 0; f->work && count && k < f->work->steps; k++)
        if (f->work->step[k].sa)
            sa[f->work->step[k].sa] = f->work_value[SGX535_FS_MAX_INPUTS + k];
    if (f->loop) {
        if (!s->second_face) {
            const uint32_t instructions = f->loop & 0xffffu, all = v->instruction_count,
                           straight = all > instructions ? all - instructions : 0;
            f->loops = sgx535_loop_draw(
                &f->ir.trips, s->cb0, s->bytes / 4u, s->pixels, s->band_pixels,
                SGX535_LOOP_PRICE_OCC, sgx535_loop_pixel_price(instructions, f->loop >> 16),
                sgx535_loop_pixel_cap(s->pixels, s->band_pixels, straight, instructions),
                sgx535_loop_room(s->vertex_loops), s->vertex_loops);
        }
        sa[f->loop_slot] = bits((float)f->loops.cap);
    }
    /* the last draw's address, until poulsback_fragment_local gives this one's */
    if (f->local.slot)
        sa[f->local.slot] = f->sa[f->local.slot];
    /* the same, until poulsback_fragment_witness */
    if (f->witness)
        sa[f->witness] = f->sa[f->witness];
    /* The frame's memory copy is reused; one that holds buffer dwords is made again for every draw
     * after its binding. */
    if (f->ir.cb_words || (f->ir.memory_words && s->frame && s->frame == f->memory_frame)) {
        sa[f->memory_mask] = f->memory_words; /* into sa0, the address's, without a slot */
        sa[0] = f->memory_address;
    }
    return true;
}

static void keep_texture_words(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s)
{
    for (uint32_t m = f->ir.sampler_mask; m; m &= m - 1u) {
        uint32_t u = (uint32_t)__builtin_ctz(m);
        f->last_texture[u].words = s->texture[u]->words;
        f->last_texture[u].handle = s->texture[u]->handle;
    }
}

/* Whether S draws as the last draw did, in state and choice of body. The words of its constants and
 * textures may be others: the frame then gets them. REDUCED is reduction(f, s). */
static bool fragment_last_matches(struct poulsback_fragment *f,
                                  const struct poulsback_fragment_state *s, uint8_t reduced)
{
    const struct poulsback_fragment_state *l = &f->last_state;
    struct poulsback_fragment_state copy;
    const struct reduction *r = &f->reduction[reduced];
    const struct poulsback_fragment_state *drawn = tested_state(r, s, &copy);
    uint32_t sa[SGX535_FS_MAX_CONSTANTS];
    if (!f->last_valid || drawn->key.alpha_test != f->last_alpha_test ||
        drawn->key.blend != f->last_blend || s->flat != l->flat || s->clamped != l->clamped ||
        ((s->invariant ^ l->invariant) & f->routable_locations) ||
        ((s->unorm ^ l->unorm) & f->unorm_locations) || s->height != l->height ||
        s->frag_x != l->frag_x || s->blend_color != l->blend_color || s->swap_rb != l->swap_rb ||
        (s->viewport != NULL) != (l->viewport != NULL) ||
        (s->viewport && memcmp(s->viewport, f->last_viewport, sizeof(f->last_viewport))) ||
        (f->ir.cb_words && (!s->cb0 || s->bytes / 4u < f->ir.cb_words ||
                            memcmp(s->cb0, f->last_cb0, f->ir.cb_words * 4u))) ||
        (f->ir.memory_words && !f->ir.cb_words && (!s->frame || s->frame != f->memory_frame)) ||
        memcmp(&s->isp, &l->isp, sizeof(s->isp)) || memcmp(&s->key, &l->key, sizeof(s->key)) ||
        memcmp(&s->feedback, &l->feedback, sizeof(s->feedback)))
        return false;
    if (reduced != f->last_reduction || color_range(r, s) != f->last_unorm_uniform ||
        fog_range(f, s) != f->last_unorm_fog ||
        color_matrix_f16(r, s) != f->last_color_matrix_f16 ||
        (f->work && f->frame.constant_count && !work_done(f, drawn)) ||
        !draw_constants(f, f->last_variant, f->frame.constant_count, drawn, sa))
        return false;
    bool tex_words_changed = false;
    for (uint32_t m = f->ir.sampler_mask; m; m &= m - 1u) {
        uint32_t u = (uint32_t)__builtin_ctz(m);
        const struct poulsback_fragment_texture *t = s->texture[u];
        if (!t || memcmp(&t->form, &f->last_texture[u].form, sizeof(t->form)))
            return false;
        if (t->handle != f->last_texture[u].handle ||
            memcmp(&t->words, &f->last_texture[u].words, sizeof(t->words)))
            tex_words_changed = true;
    }
    if (f->level0_units && level0(f, s->texture) != f->last_level0)
        return false;
    if (memcmp(f->sa, sa, f->frame.constant_count * 4u)) {
        if (f->last_whole_work)
            return false;
        memcpy(f->sa, sa, f->frame.constant_count * 4u);
        f->frame.generation++;
    }
    if (!tex_words_changed)
        return true;
    uint32_t bos[POULSBACK_FRAME_FRAGMENT_TEXTURES] = {0}, bo_count = 0;
    if (!fill_texture_bos(f->ir.sampler_mask, s->texture, bos, &bo_count))
        return false;
    bool gen_bump = bo_count != f->frame.texture_bo_count ||
                    memcmp(bos, f->frame.texture_bo, bo_count * sizeof(*bos));
    for (uint32_t i = 0; i < f->frame.iteration_count; i++)
        if (f->last_variant->iteration[i].texture) {
            const struct sgx_texture_words *w =
                &s->texture[f->last_variant->iteration[i].sampler]->words;
            if (memcmp(&f->frame.texture[i], w, sizeof(*w))) {
                f->frame.texture[i] = *w;
                gen_bump = true;
            }
        }
    f->frame.texture_bo_count = bo_count;
    memcpy(f->frame.texture_bo, bos, sizeof(bos));
    if (gen_bump)
        f->frame.generation++;
    keep_texture_words(f, s);
    return true;
}

static bool filled_triangles(const struct sgx535_isp_state *isp)
{
    return isp->object == SGX535_ISP_TRIANGLES &&
           (!isp->back_own || isp->back_object == SGX535_ISP_TRIANGLES);
}

static bool sprites(const struct sgx535_isp_state *isp)
{
    return isp->object >= SGX535_ISP_SPRITE10UV && isp->object <= SGX535_ISP_SPRITE01UV;
}

static const struct poulsback_frame_fragment *
fragment_draw_uncached(struct poulsback_fragment *f, const struct poulsback_fragment_state *in,
                       uint8_t reduced, bool whole_work, const char **refusal);
/* The draw IN by the body that does its work on uniforms itself. */
static const struct poulsback_frame_fragment *
draw_work_given_up(struct poulsback_fragment *f, const struct poulsback_fragment_state *in,
                   uint8_t reduced, const char **refusal)
{
    poulsback_metrics_work_given_up();
    return fragment_draw_uncached(f, in, reduced, true, refusal);
}

/* What V asks of its core that it cannot draw, or NULL. */
static const char *core_refusal(const struct sgx535_fs_variant *v)
{
    for (uint32_t i = 0; sgx_use_target[v->core].flat_colours && i < v->iteration_count; i++)
        if (v->iteration[i].interp == SGX535_FS_FLAT &&
            v->iteration[i].source > SGX535_FS_FROM_PACKED_V1)
            return "a flat varying on this GPU";
    return NULL;
}

/* WHOLE_WORK: with the body that does its work on uniforms itself. */
static const struct poulsback_frame_fragment *
fragment_draw_uncached(struct poulsback_fragment *f, const struct poulsback_fragment_state *in,
                       uint8_t reduced, bool whole_work, const char **refusal)
{
    struct poulsback_fragment_state copy;
    const struct reduction *r = &f->reduction[reduced];
    const struct poulsback_fragment_state *s = tested_state(r, in, &copy);
    f->last_valid = false;
    /* Padding zeroed: the words compare whole. */
    struct poulsback_frame_fragment next, *out = &next;
    uint32_t sa[SGX535_FS_MAX_CONSTANTS];
    const struct sgx535_fs_variant *v;
    struct variant *x;
    const struct body *b;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        if (f->ir.sampler_mask >> u & 1u && !s->texture[u]) {
            *refusal = "a sampler unit without a texture";
            return NULL;
        }
    const uint16_t unorm_uniform = color_range(r, s), unorm_fog = fog_range(f, s);
    const bool f16 = color_matrix_f16(r, s);
    /* Filled triangles only: a line's last vertex is 1 and a sprite has one. Not measured: vertex 2
     * of those. A derivative program reuses only smooth varyings' PAs. */
    const bool triangles = filled_triangles(&s->isp);
    uint16_t routed = 0;
    for (uint32_t m = f->routable; m; m &= m - 1u) {
        const uint32_t k = (uint32_t)__builtin_ctz(m), location = f->ir.varying_location[k];
        if (location >= 64u)
            continue;
        if (triangles && !f->derivatives && s->invariant >> location & 1u)
            routed |= (uint16_t)(1u << k);
    }
    /* a clamped colour has the target's 8-bit precision, a byte attribute lies in [0, 1] */
    uint16_t unorm = (uint16_t)(s->clamped && f->color >= 0 ? 1u << f->color : 0u);
    for (uint32_t k = 0; s->unorm & f->unorm_locations && k < SGX535_FS_MAX_VARYINGS; k++)
        if (f->ir.varying_location[k] < 64u &&
            s->unorm & f->unorm_locations & UINT64_C(1) << f->ir.varying_location[k])
            unorm |= (uint16_t)(1u << k);
    const bool flat_colours = sgx_use_target[f->ir.key.core].flat_colours;
    /* a point has one vertex, and its own coordinate the slot of a flat colour */
    const bool flat = s->flat && !(flat_colours && sprites(&s->isp));
    /* only of a program whose one input is COL0: body_packed takes no other */
    const bool flat_last = flat && triangles && f->color == 0 && unorm & 1u && f->tcs == 1u &&
                           !f->ir.sampler_mask && !s->key.alpha_test && !s->key.stencil_pt;
    /* The core makes bytes of a flat colour and holds it to [0, 1] itself, also where the state
     * does not clamp it (OpenGL ES 1). It has two, in the first slots. */
    const uint32_t bytes = flat && flat_colours ? flat_slots(f) : 0u;
    if (bytes > 1u && bytes != 3u) {
        *refusal = "a third flat colour, or one beside gl_PointCoord, on this GPU";
        return NULL;
    }
    struct body *own = body(f, flat, flat_last, unorm, routed, unorm_uniform, unorm_fog, reduced,
                            f16, s->swap_rb, s->frag_x != 0, s->texture);
    if (whole_work) {
        if (!own->whole && !(own->whole = body_form(f, own, true, false))) {
            *refusal = "memory";
            return NULL;
        }
        own = own->whole;
    }
    b = own;
    /* Under a key that never reads alpha, the body without it where it is shorter; the ordinary
     * body where that one or its variant refuses. A draw without a colour effect binds the masked
     * write alike for each form (docs/internals/mesa/draw-state.md#occlusion-queries). */
    struct sgx535_fs_epilogue_key key = s->key;
    key.not_triangle = !triangles && sgx_use_target[f->ir.key.core].lines_feed_depth;
    x = NULL;
    bool settled = true; /* false: chosen for want of memory; the same draw may choose again */
    if (!b->refusal &&
        (b->program.alpha_dead_bytes ||
         (b->program.alpha_values && !sgx535_fs_epilogue_no_color(&s->key))) &&
        sgx535_fs_alpha_dead(&s->key)) {
        const struct body *dead = body_dead(f, own);
        /* before the link: a variant that no draw takes would push out one that draws use */
        if (dead && !body_work_done(f, dead, s))
            return draw_work_given_up(f, in, reduced, refusal);
        struct variant *y = dead ? variant(f, dead, &key) : NULL;
        settled = own->dead_tried && (!dead || y);
        if (y && !y->refusal)
            b = dead, x = y;
    }
    *refusal = b->refusal;
    if (b->refusal)
        return NULL;
    if (!x && !body_work_done(f, b, s))
        return draw_work_given_up(f, in, reduced, refusal);
    if (!x)
        x = variant(f, b, &key);
    /* the body holds every issue and the variant's ZABS needs one: the body that leaves it one */
    if (x && x->refusal && !f->ir.key.zabs && !sgx535_fs_zabs_fits(&b->program)) {
        f->ir.key.zabs = 1;
        const struct poulsback_frame_fragment *drawn =
            fragment_draw_uncached(f, in, reduced, whole_work, refusal);
        f->ir.key.zabs = 0;
        return drawn;
    }
    *refusal = x ? x->refusal : "memory";
    if (!x || x->refusal)
        return NULL;
    v = &x->linked;
    if (v->per_instance && v->pass_type && !v->phase2 &&
        poulsback_fragment_writes_stencil(&s->isp)) {
        *refusal = "a stencil write beside a one-phase blend behind a per-pixel loop";
        return NULL;
    }
    /* a visibility test feeds back one stencil reference and mask pair, two only for a variant
     * that tests the face */
    if (v->phase2 && s->isp.stencil_test && !v->two_face &&
        !poulsback_fragment_one_reference(&s->isp)) {
        *refusal = poulsback_two_references;
        return NULL;
    }
    /* the two faces share the program, and a triangle has another than a line */
    if (v->phase2 && key.not_triangle && s->isp.back_own &&
        (s->isp.object == SGX535_ISP_TRIANGLES || s->isp.back_object == SGX535_ISP_TRIANGLES)) {
        *refusal = "a visibility test on a polygon with one face filled on this GPU";
        return NULL;
    }
    const struct sgx_frame_core *const core = sgx_frame_core_of(v->core);
    if ((*refusal = core_refusal(v)))
        return NULL;
    /* Only a variant with no colour or visibility effect omits its pixel task. */
    poulsback_frame_fragment_init(v, x->id, f->sa, out);
    out->base = !out->iteration_count ? 0u : b->packed ? 1u : b->flat_colours;
    /* a sprite's own coordinate is the program's first input */
    const uint32_t place =
        sprites(&s->isp) && s->isp.object != SGX535_ISP_SPRITES ? core->point_place : 0u;
    for (uint32_t i = 0; i < out->iteration_count; i++) {
        const struct sgx535_fs_iteration *it = &v->iteration[i];
        /* The colour arrives as F32 through its TC, where V0 would exchange R and B. FLATSHADE
         * takes effect on a colour iteration only, so in a flat draw the secondary and back
         * colours, and every four-dword varying iterated at vertex 2, are colours too
         * (HW-RASTER-H003). Sound while every flat input is convergent or a colour: GLSL 1.20 and
         * ES 2 have no flat qualifier. */
        const bool color = it->varying != SGX535_FS_NO_VARYING &&
                           it->source > SGX535_FS_FROM_PACKED_V1 &&
                           (it->varying == f->color || (flat && f->colors >> it->varying & 1u) ||
                            (triangles && it->interp == SGX535_FS_FLAT && it->components == 4));
        out->iteration[i] = core->iterate(it, color) | (it->varying ? 0u : place);
        /* a non-dependent texture read, issued with its unit's words */
        if (it->texture) {
            out->texture_mask |= 1u << i;
            out->texture[i] = s->texture[it->sampler]->words;
        }
    }
    if (!fill_texture_bos(f->ir.sampler_mask, s->texture, out->texture_bo,
                          &out->texture_bo_count)) {
        *refusal = "more textures than a draw's BO list takes";
        return NULL;
    }
    if (f->ir.cb_words && (!s->cb0 || s->bytes / 4u < f->ir.cb_words)) {
        *refusal = "constants";
        return NULL;
    }
    f->loop = f->witness = f->memory_mask = 0;
    if (!local_table(b->program.core, v->constant, out->constant_count, &f->local)) {
        *refusal = "scratch area";
        return NULL;
    }
    for (uint32_t c = 0; c < out->constant_count; c++) {
        if (v->constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
            f->loop = v->constant[c].value, f->loop_slot = c;
        if (v->constant[c].kind == SGX535_FS_CONSTANT_WITNESS)
            f->witness = c;
    }
    /* the mask's slot in the variant's own table: a variant without a pixel task binds none, but
     * the frame's memory copy it takes serves the frame's later draws */
    for (uint32_t c = 0; c < v->constant_count; c++)
        if (v->constant[c].kind == SGX535_FS_CONSTANT_MEMORY_MASK)
            f->memory_mask = c;
    if (!draw_constants(f, v, out->constant_count, s, sa)) {
        *refusal = "a constant a draw cannot supply";
        for (uint32_t c = 0; c < out->constant_count; c++)
            if (explicit_word0(&v->constant[c]) && !constant(&v->constant[c], s, &sa[c]) &&
                s->texture[v->constant[c].value >> 4 & 15u]->lod_rebase)
                *refusal = "an explicit texture level under a minimum LOD that the texture unit's "
                           "bias cannot take off";
        return NULL;
    }
    struct sgx535_isp_state isp = s->isp;
    struct sgx535_isp_words count = {0};
    if (isp.vistest && v->pass_type > 1u && core->counts_apart) {
        const struct sgx535_isp_state apart = sgx535_isp_counting(&isp, b->program.writes_depth);
        /* a state without words has none for the draw either, which is refused below */
        (void)sgx535_isp_words(v->core, &apart, &count);
        isp.vistest = 0;
    }
    if (!isp_groups(x, &isp, out)) {
        *refusal = v->pass_type > 1u && core->lacks & SGX_FRAME_LACKS_DISCARDS
                       ? "a discard or a written depth with a polygon mode on this GPU"
                   : s->isp.offset ? "a polygon offset without a form"
                                   : "ISP state without a form";
        return NULL;
    }
    if (s->viewport) {
        out->has_viewport = true;
        memcpy(out->viewport, s->viewport, sizeof(out->viewport));
    }
    /* a new generation only when program state or constants changed */
    if (memcmp(&f->frame, out, offsetof(struct poulsback_frame_fragment, generation)) ||
        f->frame.per_instance != out->per_instance || memcmp(f->sa, sa, out->constant_count * 4u)) {
        out->generation = f->frame.generation + 1u;
        memcpy(f->sa, sa, out->constant_count * 4u);
        memcpy(&f->frame, out, sizeof(*out));
    }
    f->count = count;
    f->chained = b->packed && b->program.color_form == SGX535_FS_COLOR_CHAINED_WORD;
    f->fogged = b->program.fog;
    f->level_in_flow = b->program.level_in_flow;
    f->last_state = *in;
    f->last_alpha_test = s->key.alpha_test, f->last_blend = s->key.blend;
    if (s->viewport)
        memcpy(f->last_viewport, s->viewport, sizeof(f->last_viewport));
    /* a fetched range longer than last_cb0 is not kept: the program stays uncached */
    if (f->ir.cb_words > SGX535_FS_MAX_CONSTANTS)
        return &f->frame;
    if (f->ir.cb_words)
        memcpy(f->last_cb0, s->cb0, f->ir.cb_words * 4u);
    for (uint32_t m = f->ir.sampler_mask; m; m &= m - 1u) {
        uint32_t u = (uint32_t)__builtin_ctz(m);
        f->last_texture[u].form = s->texture[u]->form;
    }
    keep_texture_words(f, s);
    f->last_variant = v;
    f->last_unorm_uniform = unorm_uniform;
    f->last_unorm_fog = unorm_fog;
    f->last_reduction = reduced;
    f->last_color_matrix_f16 = f16;
    f->last_whole_work = whole_work;
    f->last_level0 = own->level0;
    f->last_valid = settled;
    return &f->frame;
}

/* POULSBACK_SELFCHECK builds draw every hit again uncached and abort on a difference. */
const struct poulsback_frame_fragment *
poulsback_fragment_draw(struct poulsback_fragment *f, const struct poulsback_fragment_state *s,
                        const char **refusal)
{
    const uint8_t reduced = reduction(f, s);
    if (!fragment_last_matches(f, s, reduced))
        return fragment_draw_uncached(f, s, reduced, false, refusal);
    if (POULSBACK_SELFCHECK) {
        struct poulsback_frame_fragment hit;
        uint32_t hit_sa[SGX535_FS_MAX_CONSTANTS];
        memcpy(&hit, &f->frame, sizeof(hit));
        memcpy(hit_sa, f->sa, hit.constant_count * 4u);
        const struct poulsback_frame_fragment *again =
            fragment_draw_uncached(f, s, reduced, false, refusal);
        if (!again || memcmp(&hit, again, sizeof(hit)) ||
            memcmp(hit_sa, f->sa, hit.constant_count * 4u)) {
            fprintf(stderr, "poulsback: a fragment draw cache hit differs from the draw\n");
            abort();
        }
    }
    return &f->frame;
}

/* The kinds that neither a texture nor a loop fills, and of the frame's only the memory copy's, whose
 * address and mask poulsback_fragment_memory has given; COMPUTED as its work's inputs. */
static bool lasting_constant(uint32_t kind)
{
#define KIND(name) (UINT64_C(1) << SGX535_FS_CONSTANT_##name)
    static const uint64_t uniform = KIND(UNIFORM) | KIND(UNIFORM_INT) | KIND(UNIFORM_BOOL) |
                                    KIND(UNIFORM_U8X4) | KIND(UNIFORM_U8X1) | KIND(UNIFORM_F16X2),
                          other = KIND(NONE) | KIND(LITERAL) | KIND(COMPUTED) | KIND(EPILOGUE) |
                                  KIND(FACING) | KIND(FRAG_X) | KIND(FRAG_Y) | KIND(FRAG_YSIGN) |
                                  KIND(MEMORY_MASK);
#undef KIND
    return kind < 64u && (uniform | other) >> kind & 1u;
}
bool poulsback_fragment_keep(const struct poulsback_fragment *f,
                             const struct poulsback_frame_fragment *drawn, uint32_t generation,
                             struct poulsback_fragment_kept *k)
{
    const struct sgx535_fs_variant *v = f->last_variant;
    if (drawn != &f->frame || !f->last_valid || f->ir.trips.count || f->loop || f->witness ||
        f->local.slot)
        return false;
    for (uint32_t c = 0; c < drawn->constant_count; c++)
        if (!lasting_constant(v->constant[c].kind))
            return false;
    for (uint32_t i = 0; f->work && i < f->work->inputs; i++)
        if (!lasting_constant(f->work->input[i].kind))
            return false;
    k->frame = *drawn;
    k->frame.generation = generation;
    k->frame.constants = k->sa;
    memcpy(k->sa, f->sa, drawn->constant_count * sizeof(k->sa[0]));
    k->units = f->ir.sampler_mask;
    k->level0_units = f->level0_units;
    for (uint32_t i = 0; i < drawn->iteration_count; i++)
        k->unit[i] = drawn->texture_mask >> i & 1u ? (uint8_t)v->iteration[i].sampler : 0u;
    k->chained = poulsback_fragment_chained(f);
    k->memory = f->ir.memory_words || f->ir.cb_words;
    k->fog = poulsback_fragment_fog(f);
    return true;
}

/* Whether ID is B or one of its forms. */
static bool body_has(const struct body *b, uint64_t id)
{
    return b && (b->id == id || body_has(b->whole, id) || body_has(b->dead, id));
}
bool poulsback_fragment_holds(struct poulsback_fragment *f, uint64_t id, bool use)
{
    for (uint32_t k = 0; k < VARIANTS; k++) {
        const uint32_t slot = (f->variant_at + k) % VARIANTS;
        struct variant *v = f->variant[slot];
        if (!v || v->id != id)
            continue;
        for (uint32_t i = 0; i < BODIES; i++) {
            const uint32_t at = (f->body_at + i) % BODIES;
            if (!f->body[at].id || !body_has(&f->body[at], v->body))
                continue;
            if (use) {
                f->body[at].used = ++f->uses, f->body_at = at;
                v->used = ++f->uses, f->variant_at = slot;
            }
            return true;
        }
        return false;
    }
    return false;
}

bool poulsback_fragment_kept_textures(struct poulsback_fragment_kept *k,
                                      const struct poulsback_fragment_texture *textures,
                                      uint32_t *generation)
{
    const struct poulsback_fragment_texture *t[SGX535_FS_MAX_SAMPLERS] = {NULL};
    uint32_t bos[POULSBACK_FRAME_FRAGMENT_TEXTURES] = {0}, count = 0;
    for (uint32_t m = k->units; m; m &= m - 1u)
        t[__builtin_ctz(m)] = &textures[__builtin_ctz(m)];
    if (!fill_texture_bos(k->units, t, bos, &count))
        return false;
    bool changed = count != k->frame.texture_bo_count ||
                   memcmp(bos, k->frame.texture_bo, count * sizeof(bos[0]));
    for (uint32_t m = k->frame.texture_mask; m; m &= m - 1u) {
        const uint32_t i = (uint32_t)__builtin_ctz(m);
        const struct sgx_texture_words *w = &textures[k->unit[i]].words;
        if (memcmp(&k->frame.texture[i], w, sizeof(*w))) {
            k->frame.texture[i] = *w;
            changed = true;
        }
    }
    if (!changed)
        return true;
    k->frame.texture_bo_count = count;
    memcpy(k->frame.texture_bo, bos, sizeof(bos));
    k->frame.generation = ++*generation;
    return true;
}

bool poulsback_fragment_count(const struct poulsback_fragment *f,
                              struct poulsback_frame_fragment *out)
{
    const struct sgx535_isp_words *w = &f->count;
    if (!w->ispa)
        return false;
    /* no pixel program and no tag: the vertices, their outputs and the viewport are the draw's */
    *out = (struct poulsback_frame_fragment){
        .id = f->frame.id,
        .isp_groups = 3u | (w->has_ispc ? 4u : 0) | (w->two_sided ? 0x38u : 0),
        .isp = {w->ispa, w->ispb, w->ispc, w->bf_ispa, w->bf_ispb, w->bf_ispc},
        .has_viewport = f->frame.has_viewport,
        .base = f->frame.base,
        .core = f->frame.core};
    memcpy(out->viewport, f->frame.viewport, sizeof(out->viewport));
    return true;
}

bool poulsback_fragment_chained(const struct poulsback_fragment *f)
{
    return f->chained;
}

enum poulsback_fragment_fog poulsback_fragment_fog(const struct poulsback_fragment *f)
{
    return !f->fog_uniform ? POULSBACK_FRAGMENT_FOG_NONE
           : f->fogged     ? POULSBACK_FRAGMENT_FOG_BYTES
                           : POULSBACK_FRAGMENT_FOG_PROGRAM;
}

uint32_t poulsback_fragment_memory_bytes(const struct poulsback_fragment *f)
{
    return (f->ir.memory_words + f->ir.cb_words) * 4u;
}

int poulsback_fragment_memory(struct poulsback_fragment *f, struct poulsback_ws_render *render,
                              uint64_t frame, const void *cb0, uint32_t bytes)
{
    /* The program's own words are copied once a frame; with buffer dwords the copy is the draw's,
     * as the buffer may change between draws. */
    if (!f->ir.cb_words) {
        if (frame == f->memory_frame)
            return 0;
    } else if (!cb0 || bytes / 4u < f->ir.cb_words) {
        return -EINVAL;
    } else {
        frame = 0;
    }
    /* another address: another block of SECONDARY words */
    f->frame.generation++;
    uint32_t copy[2]; /* its address and mask */
    void *buffer;
    int e = poulsback_vertex_stream_memory(render, f->ir.memory, f->ir.memory_words * 4u, cb0,
                                           f->ir.cb_words * 4u, 1, copy, &buffer);
    if (!e) {
        sgx535_fs_nir_integers(&f->ir, cb0, buffer);
        f->memory_frame = frame;
        f->sa[f->memory_mask] = f->memory_words = copy[1];
        f->sa[0] = f->memory_address = copy[0];
    }
    return e;
}

void poulsback_fragment_local_area(const struct poulsback_fragment *f,
                                   struct poulsback_local_area *local)
{
    *local = f->local;
}

int poulsback_fragment_local(struct poulsback_fragment *f, struct poulsback_ws_render *render)
{
    uint32_t before;
    int e;
    if (!f->local.slot)
        return 0;
    before = f->sa[f->local.slot];
    e = poulsback_local_area_take(render, POULSBACK_LOCAL_FRAGMENT, &f->local, f->sa);
    if (!e && f->sa[f->local.slot] != before)
        f->frame.generation++;
    return e;
}

int poulsback_fragment_witness(struct poulsback_fragment *f, struct poulsback_ws_render *render)
{
    uint32_t before, address;
    int e;
    if (!f->witness)
        return 0;
    before = f->sa[f->witness];
    e = poulsback_ws_render_witness(render, f->name, &address);
    if (e < 0)
        return e;
    /* the frame's witness BO was refused: the draw stores to a sink, its truncation unreported */
    if (e > 0)
        poulsback_metrics_loop_unwitnessed();
    f->sa[f->witness] = address;
    if (address != before)
        f->frame.generation++;
    return 0;
}

/* util_blitter's depth copy reads only the packed source's depth. */
static bool depth_copy_shader(const struct sgx535_fs_nir *ir)
{
    unsigned sample = ir->count, output = ir->count;
    if (ir->sampler_mask != 1)
        return false;
    for (unsigned i = 0; i < ir->count; i++) {
        const struct sgx535_fs_instruction *in = &ir->ir[i];
        if (in->op == SGX535_FS_TEX) {
            if (sample != ir->count || in->index || in->dim != 2 ||
                in->comp != SGX535_FS_TEX_IMPLICIT)
                return false;
            sample = i;
        } else if (in->op == SGX535_FS_OUTPUT) {
            if (output != ir->count || in->index != SGX535_FS_DEPTH || in->mod[0] ||
                in->src[0] >= i)
                return false;
            output = in->src[0];
        } else if (in->op != SGX535_FS_CONST && in->op != SGX535_FS_INPUT &&
                   in->op != SGX535_FS_TEXC) {
            return false;
        }
    }
    if (sample >= output || output == ir->count)
        return false;
    const struct sgx535_fs_instruction *texture = &ir->ir[sample];
    for (unsigned axis = 0; axis < 2; axis++) {
        if (texture->mod[axis] || texture->src[axis] >= sample)
            return false;
        const struct sgx535_fs_instruction *coord = &ir->ir[texture->src[axis]];
        if (coord->op != SGX535_FS_INPUT || coord->index || coord->comp != axis ||
            ir->varying_location[0] != VARYING_SLOT_VAR0 ||
            ir->key.varying[0].interp != SGX535_FS_SMOOTH)
            return false;
    }
    const struct sgx535_fs_instruction *channel = &ir->ir[output];
    return channel->op == SGX535_FS_TEXC && !channel->comp && !channel->mod[0] &&
           channel->src[0] == sample;
}

const struct poulsback_frame_fragment *
poulsback_fragment_draw_depth_sink(struct poulsback_fragment *f,
                                   const struct poulsback_fragment_state *s, const char **refusal,
                                   bool depth_copy)
{
    if (!depth_copy && (!s->isp.vistest || s->key.colormask))
        return poulsback_fragment_draw(f, s, refusal);
    const struct poulsback_fragment_texture *source = s->texture[0];
    if (depth_copy &&
        (!depth_copy_shader(&f->ir) || !source || source->form.result != SGX535_FS_RESULT_D24S8 ||
         source->form.compare || source->form.linear || source->form.wrap[0] ||
         source->form.wrap[1] || source->form.swizzle[0] != SGX535_FS_SWIZZLE_R || s->isp.vistest ||
         s->isp.stencil_test || s->isp.colormask || !s->isp.depth_test || !s->isp.depth_write ||
         s->isp.depth_func != PIPE_FUNC_ALWAYS || s->feedback.depth_func != PIPE_FUNC_ALWAYS ||
         !s->feedback.depth_write || s->key.colormask || s->key.alpha_test || s->key.blend ||
         s->key.logic)) {
        *refusal = "depth copy shader, sampler or feedback state";
        return NULL;
    }
    /* A queried draw keeps its tag by a colour write into the private PBE sink, the program's own
     * or zero; the depth copy's DEPTHF second phase writes zero there. */
    struct poulsback_fragment_state tagged = *s;
    tagged.key.colormask = tagged.isp.colormask = PIPE_MASK_RGBA;
    return poulsback_fragment_draw(f, &tagged, refusal);
}
