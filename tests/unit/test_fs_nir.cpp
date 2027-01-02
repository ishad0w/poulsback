// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The fragment backend against NIR: one GLSL pair is
 * compiled by Mesa's standalone frontend and lowered as st/mesa lowers I/O
 * (dword uniforms, I/O intrinsics, sampler indices). Then
 *  - the adapter and backend compile it (sgx535_fs_from_nir_reserved, sgx535_fs_compile);
 *  - a NIR interpreter (Mesa's own constant evaluator, four lanes of a quad,
 *    control flow by lane masks on an out-of-SSA clone) and the USSE model
 *    (tests/unit/sgx535_use_sim.c) run the original NIR and our words on
 *    the same random inputs, and COLOR0, depth and discard must agree (not
 *    in a lane where NIR computed a NaN: GLSL's undefined results). The interpreter's sums
 *    and products round as the USSE's (sgx535_sim_multiply_add). COLOR0 is
 *    the body's four F32 operands, or for a colour of bytes the B8G8R8A8 dword
 *    the linked variant writes to o0 (sgx535_fs_color_form).
 * usage: poulsback-fs-nir [--words] [--rounds N] [--seed S] VERT FRAG
 *        poulsback-fs-nir --vertex [--words] [--rounds N] [--seed S] VERT FRAG
 *        poulsback-fs-nir --link-verdict VERT FRAG
 *        poulsback-fs-nir --checks
 * Prints one SHADER line; --words prints every word with the model's text
 * for independent decoding. A source comment `compare-marks MARKED PLAIN` states how many
 * of the adapter's SEQ and SNE carry imm 1 (compares of integers, Booleans and converted
 * integers, fs_nir.c mark_finite_compares) and how many are plain (float compares). Comments
 * `instructions-at-most N`, `instructions-at-least N` and `waits-at-most N` bound the body's
 * instructions and its wdf (without nop.end and the epilogue); a stated bound implies
 * --require-admitted. A comment `alpha-dead-saves-at-least N` also compiles the body under key
 * alpha_dead (a target that stores no alpha): it has at least N instructions fewer, an F32 colour
 * like the body's, and its R, G and B equal the body's bit for bit in every round. A comment
 * `reserved-constants N` adapts it as for a draw that wants N more constant words
 * (sgx535_fs_from_nir_reserved), which the body must then leave.
 * Exit 0: agreed (the line says OK), refused (named site), or GLSL that does not compile, link or
 * lower here;
 * 1: a difference, no value compared, more than half of the lanes with a NaN in NIR, a word the
 * model cannot decode, other compare counts than stated, a body outside its stated bounds, a body
 * or linked variant with two branches or two pcoeff in one instruction pair, or a refusal or such
 * GLSL under --require-admitted.
 * The body that leaves its work on uniforms to the draw (key compute) runs in every round too and
 * gives the first one's colour, depth and discard bit for bit.
 * --vertex does the same for the pair's vertex stage (vertex_words below): its linked words against
 * NIR, every output NIR stores, with all instances valid and with some of them invalid. It
 * prints one VERTEX line; a comment `vertex-instructions-at-most N` in VERT bounds the linked
 * program and makes a refusal a failure.
 * --link-verdict instead prints one LINK line: what a GLSL link of the pair does on the GPU path
 * (link_verdict below); exit 1 when the link would fail.
 * CPU only. */
#ifdef NDEBUG
#error "Actual NIR validation must remain enabled"
#endif
#include "compiler/glsl/standalone.h"
#include "compiler/glsl/gl_nir_linker.h"
#include "compiler/glsl/linker_util.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "compiler/glsl/gl_nir.h"
#include "main/mtypes.h"
#include "main/shader_types.h"
#include "main/shaderobj.h"
#include "pipe/p_screen.h"
extern "C" {
#include "poulsback_context.h"
#include "sgx535_fs_nir.h"
#define _Static_assert static_assert
#include "sgx535_vertex_nir.h"
#undef _Static_assert
#include "poulsback_fragment.h"
#include "poulsback_nir.h"
#define _Static_assert static_assert
#include "poulsback_vertex.h"
#undef _Static_assert
#include "sgx535_loop_budget.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_use_sim.h"
}
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

static unsigned rng = 1;
static unsigned rnd()
{
    rng = rng * 1103515245u + 12345u;
    return rng >> 16 & 0x7fffu;
}
static float rndf(float lo, float hi)
{
    return lo + (hi - lo) * (float)rnd() / 32767.0f;
}
static uint32_t bits(float f)
{
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
static float f32(uint32_t u)
{
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

/* ---- the texture both sides read ------------------------------------------------------- */
struct Texture {
    float size[3];
    explicit Texture(unsigned dim)
    {
        static const float extent[3] = {64.0f, 32.0f, 16.0f};
        for (unsigned c = 0; c < 3; c++)
            size[c] = c < dim ? extent[c] : 1.0f;
    }
};
using Textures = std::vector<Texture>;

/* A coordinate to 1/16384: a byte of a texel would else step where the last bit of a coordinate that
 * is meant to be a texel's centre does. The largest size here has 256 of these steps a texel. */
static float texel_step(float c)
{
    return std::ldexp(std::nearbyint(std::ldexp(c, 14)), -14);
}
static uint32_t texel(void *data, unsigned sampler, unsigned, const float c[3], unsigned dim)
{
    const Texture &resource = static_cast<const Textures *>(data)->at(sampler);
    /* A singleton axis cannot vary with a coordinate inserted by lowering. */
    float u = resource.size[0] > 1 ? texel_step(c[0]) : 0.0f,
          v = dim > 1 && resource.size[1] > 1 ? texel_step(c[1]) : 0.0f,
          w = dim > 2 && resource.size[2] > 1 ? texel_step(c[2]) : 0.0f;
    float r = u * 3.7f + (float)sampler * 0.13f, g = v * 2.3f, b = (u + v + w) * 1.9f;
    unsigned R = (unsigned)lrintf(255.0f * (r - floorf(r))),
             G = (unsigned)lrintf(255.0f * (g - floorf(g)));
    unsigned B = (unsigned)lrintf(255.0f * (b - floorf(b))), A = 64u + sampler * 7u;
    return B | G << 8 | R << 16 | A << 24;
}

/* The same texture in RGBA32F: PLANE's channel, as NIR has it of the bytes. */
static uint32_t wide_texel(void *data, unsigned sampler, unsigned plane, const float c[3],
                           unsigned dim)
{
    static const unsigned byte[4] = {2, 1, 0, 3};
    const uint32_t w = texel(data, sampler, 0, c, dim);
    return bits((float)(w >> (8 * byte[plane & 3u]) & 0xffu) / 255.0f);
}

static void check_texture_resources()
{
    Textures textures = {Texture(1), Texture(2)};
    const float a[3] = {0.25f, 0, 0}, b[3] = {0.25f, 0.5f, 0}, c[3] = {0.75f, 0.5f, 0};
    uint32_t one = texel(&textures, 0, 0, a, 1);
    assert(one == texel(&textures, 0, 0, b, 2));
    assert((one >> 8 & 255u) == 0);
    assert(one != texel(&textures, 0, 0, c, 2));
    uint32_t two = texel(&textures, 1, 0, b, 2);
    assert((two >> 8 & 255u) != 0);
    assert(two != texel(&textures, 1, 0, a, 2));
    /* one bit off is the same texel, one texel off another, on both axes */
    for (unsigned k = 0; k < 64u * 32u; k++) {
        const float at[3] = {((float)(k % 64u) + 0.5f) / 64.0f, ((float)(k / 64u) + 0.5f) / 32.0f};
        const uint32_t here = texel(&textures, 1, 0, at, 2);
        const float bit[3] = {std::nextafter(at[0], 2.0f), std::nextafter(at[1], -1.0f)},
                    right[3] = {at[0] + 1.0f / 64.0f, at[1]},
                    down[3] = {at[0], at[1] + 1.0f / 32.0f};
        assert(here == texel(&textures, 1, 0, bit, 2));
        assert(here != texel(&textures, 1, 0, right, 2) && here != texel(&textures, 1, 0, down, 2));
    }
    /* The binding, not the shader's name or the physical instruction, owns size. */
    textures[1].size[1] = 1;
    assert(texel(&textures, 1, 0, a, 2) == texel(&textures, 1, 0, b, 2));
}

/* ---- st/mesa's I/O lowering ------------------------------------------------------------------ */
static unsigned io_slots(const glsl_type *type, bool)
{
    return glsl_count_attribute_slots(type, false);
}
static unsigned dwords(const glsl_type *type, bool)
{
    return glsl_count_dword_slots(type, false);
}

/* The samplers of a uniform that share a name, whatever arrays stand round it: s[].t of an array of
 * structs is one, of as many units as the arrays have elements. */
struct SamplerName {
    const nir_variable *var;
    std::string path; /* the struct members below VAR */
    unsigned base;
    bool shadow;
};
/* The units of the fragment stage whose sampler compares. */
static bool shadow_unit[SGX535_FS_MAX_SAMPLERS];

static void name_samplers(const nir_variable *var, const glsl_type *type, const std::string &path,
                          unsigned count, std::vector<SamplerName> &names, Textures &textures)
{
    if (glsl_type_is_array(type)) {
        name_samplers(var, glsl_get_array_element(type), path, count * glsl_get_length(type), names,
                      textures);
        return;
    }
    if (glsl_type_is_struct(type))
        for (unsigned k = 0; k < glsl_get_length(type); k++)
            name_samplers(var, glsl_get_struct_field(type, k), path + "." + std::to_string(k),
                          count, names, textures);
    if (!glsl_type_is_sampler(type))
        return;
    names.push_back({var, path, (unsigned)textures.size(), glsl_sampler_type_is_shadow(type)});
    enum glsl_sampler_dim dim = glsl_get_sampler_dim(type);
    unsigned axes = dim == GLSL_SAMPLER_DIM_1D                                   ? 1u
                    : dim == GLSL_SAMPLER_DIM_3D || dim == GLSL_SAMPLER_DIM_CUBE ? 3u
                                                                                 : 2u;
    for (unsigned element = 0; element < count; element++) {
        textures.emplace_back(axes);
        /* no two units of one size, so that a program that asks for another's is caught */
        textures.back().size[0] += (float)(textures.size() - 1);
    }
}

/* Sampler uniforms in declaration order are units 0, 1, ...; arrays take one per element. */
static bool lower_samplers(nir_shader *nir, Textures &textures)
{
    std::vector<SamplerName> names;
    nir_foreach_variable_with_modes(var, nir, nir_var_uniform)
        name_samplers(var, var->type, "", 1, names, textures);
    for (const SamplerName &name : names)
        for (unsigned unit = name.base;
             nir->info.stage == MESA_SHADER_FRAGMENT && unit < SGX535_FS_MAX_SAMPLERS; unit++)
            shadow_unit[unit] = name.shadow;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_tex)
            continue;
        nir_tex_instr *t = nir_instr_as_tex(instr);
        int k = nir_tex_instr_src_index(t, nir_tex_src_texture_deref);
        int s = nir_tex_instr_src_index(t, nir_tex_src_sampler_deref);
        if (k < 0)
            continue;
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        unsigned element = 0, stride = 1;
        nir_def *index = nullptr; /* what is no constant: held under the length, as Mesa has it */
        std::string path;
        nir_deref_instr *d = nir_src_as_deref(t->src[k].src);
        for (; d->deref_type != nir_deref_type_var; d = nir_deref_instr_parent(d)) {
            if (d->deref_type == nir_deref_type_struct) {
                path = "." + std::to_string(d->strct.index) + path;
                continue;
            }
            const unsigned length = glsl_get_length(nir_deref_instr_parent(d)->type);
            if (nir_src_is_const(d->arr.index))
                element += stride * (unsigned)nir_src_as_uint(d->arr.index);
            else {
                nir_def *at = nir_umin(&b, d->arr.index.ssa, nir_imm_int(&b, (int)length - 1));
                at = stride == 1 ? at : nir_imul_imm(&b, at, stride);
                index = index ? nir_iadd(&b, index, at) : at;
            }
            stride *= length;
        }
        for (const SamplerName &name : names)
            if (name.var == d->var && name.path == path)
                t->texture_index = t->sampler_index = name.base + element;
        if (index) {
            nir_src_rewrite(&t->src[k].src, index);
            t->src[k].src_type = nir_tex_src_texture_offset;
            if (s >= 0) {
                nir_src_rewrite(&t->src[s].src, index);
                t->src[s].src_type = nir_tex_src_sampler_offset;
            }
            continue;
        }
        if (s >= 0)
            nir_tex_instr_remove_src(t, s);
        nir_tex_instr_remove_src(t, nir_tex_instr_src_index(t, nir_tex_src_texture_deref));
    }
    return true;
}

/* The uniform variables lower_io placed, of the fragment stage and of the vertex stage. */
struct Uniform {
    const glsl_type *type;
    unsigned word;
};
static std::vector<Uniform> uniforms_of[2];

static bool lower_io(nir_shader *nir, Textures &textures)
{
    std::vector<Uniform> &placed = uniforms_of[nir->info.stage == MESA_SHADER_VERTEX];
    unsigned uniforms = 0;
    placed.clear();
    nir_lower_global_vars_to_local(nir);
    nir_lower_vars_to_ssa(nir);
    /* st_link_glsl_to_nir for poulsback_screen.c's fragment caps, with indirect constant
     * addressing: an indexed uniform array stays a load_uniform at a dword offset that is no
     * constant (nir_lower_io below). The adapter takes temporaries. */
    nir_opt_dce(nir);
    nir_lower_io_array_vars_to_elements_no_indirects(nir, false);
    if (!lower_samplers(nir, textures))
        return false;
    nir_foreach_variable_with_modes(var, nir, nir_var_uniform)
    {
        if (glsl_type_is_sampler(glsl_without_array(var->type)))
            continue;
        var->data.driver_location = uniforms;
        placed.push_back({var->type, uniforms});
        uniforms += glsl_count_dword_slots(var->type, false);
    }
    nir_foreach_variable_with_modes(var, nir, nir_var_shader_in | nir_var_shader_out)
        var->data.driver_location = (unsigned)var->data.location;
    nir_lower_io(nir, (nir_variable_mode)(nir_var_shader_in | nir_var_shader_out), io_slots,
                 nir_lower_io_use_interpolated_input_intrinsics);
    nir_lower_io(nir, nir_var_uniform, dwords, (nir_lower_io_options)0);
    nir_opt_dce(nir);
    /* The vertex stage keeps its uniform variables, as the driver gets it: the compiler reads the
     * dwords' types from them. poulsback_nir_finalize_fragment removes the fragment stage's. */
    nir_remove_dead_variables(
        nir,
        (nir_variable_mode)(nir_var_shader_in | nir_var_shader_out | nir_var_function_temp |
                            nir_var_shader_temp |
                            (nir->info.stage == MESA_SHADER_VERTEX ? 0 : nir_var_uniform)),
        nullptr);
    nir_opt_constant_folding(nir);
    nir_opt_dce(nir);
    nir_validate_shader(nir, "fs-nir fixture: st-like I/O");
    return true;
}

/* ---- inputs ----------------------------------------------------------------------------------- */
struct Inputs {
    Textures *textures;
    float varying[4][VARYING_SLOT_MAX][4];
    uint32_t uniform[SGX535_FS_UNIFORM_DWORDS];
    float window[4][4]; /* x, y (down), z, w */
    float height, ysign;
    unsigned back[4], sense;
};
static float frag(const Inputs &in, unsigned lane, unsigned c)
{
    return c == 1 ? in.ysign * in.window[lane][1] + in.height : in.window[lane][c];
}
static bool front(const Inputs &in, unsigned lane)
{
    return !((in.back[lane] ^ in.sense) & 1u);
}

/* ---- the NIR interpreter ----------------------------------------------------------------------- */
struct Lanes {
    nir_const_value c[4][NIR_MAX_VEC_COMPONENTS];
};
struct Result {
    float color[4][4];
    float depth[4];
    bool killed[4], wrote_depth;
    float output[4][VARYING_SLOT_MAX][4]; /* the vertex stage's, by location */
    uint8_t written[VARYING_SLOT_MAX];    /* masks of their components */
};
struct Interp {
    nir_shader *s;
    const Inputs &in; /* the vertex stage's attributes are in its varying */
    const bool vertex = s->info.stage == MESA_SHADER_VERTEX;
    std::vector<Lanes> v;
    Result out;
    unsigned steps = 0;
    bool error = false, runaway = false; /* runaway: the step limit (a loop that never ends) */
    /* A lane that computed a NaN: GLSL 1.20 leaves those inputs' results
     * undefined (pow of a negative base, log of a non-positive value, ...),
     * and the inputs here are never NaN. */
    bool undefined[4] = {false, false, false, false};
    struct Loop {
        unsigned broken, continued;
    };
    std::vector<Loop> loops;

    Interp(nir_shader *shader, const Inputs &inputs) : s(shader), in(inputs)
    {
        nir_function_impl *impl = nir_shader_get_entrypoint(s);
        v.resize(impl->ssa_alloc);
        std::memset(&out, 0, sizeof(out));
    }
    nir_const_value &at(nir_def *d, unsigned lane, unsigned c)
    {
        return v[d->index].c[lane][c];
    }
    float scalar(nir_src *src, unsigned lane, unsigned c)
    {
        return f32(at(src->ssa, lane, c).u32);
    }
    /* Component C of the sums and products OP as the USSE rounds them; any other operation keeps the
     * evaluator's DST. */
    static void round_as_usse(nir_op op, const nir_const_value (*src)[NIR_MAX_VEC_COMPONENTS],
                              unsigned c, uint32_t *dst)
    {
        const auto x = [&](unsigned k, unsigned at) { return f32(src[k][at].u32); };
        const auto product = [&](unsigned at) {
            return sgx535_sim_multiply_add(x(0, at), x(1, at), -0.0f);
        };
        const auto sum = [](float a, float b) { return sgx535_sim_multiply_add(a, 1.0f, b); };
        if (op == nir_op_fadd)
            *dst = bits(sum(x(0, c), x(1, c)));
        else if (op == nir_op_fsub)
            *dst = bits(sum(x(0, c), -x(1, c)));
        else if (op == nir_op_fmul)
            *dst = bits(product(c));
        else if (op == nir_op_ffma)
            *dst = bits(sgx535_sim_multiply_add(x(0, c), x(1, c), x(2, c)));
        else if (op == nir_op_fdot2)
            *dst = bits(sum(product(1), product(0)));
        else if (op == nir_op_fdot3)
            *dst = bits(sum(sum(product(2), product(1)), product(0)));
        else if (op == nir_op_fdot4)
            *dst = bits(sum(sum(product(3), product(2)), sum(product(1), product(0))));
    }
    void alu(nir_alu_instr *alu, unsigned mask)
    {
        const nir_op_info *info = &nir_op_infos[alu->op];
        unsigned bit_size = 0;
        if (!nir_alu_type_get_type_size(info->output_type))
            bit_size = alu->def.bit_size;
        for (unsigned i = 0; i < info->num_inputs; i++)
            if (!bit_size && !nir_alu_type_get_type_size(info->input_types[i]))
                bit_size = alu->src[i].src.ssa->bit_size;
        if (!bit_size)
            bit_size = 32;
        for (unsigned lane = 0; lane < 4; lane++) {
            if (!(mask >> lane & 1u))
                continue;
            nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS],
                *ptr[NIR_ALU_MAX_INPUTS];
            nir_const_value dst[NIR_MAX_VEC_COMPONENTS];
            std::memset(src, 0, sizeof(src));
            std::memset(dst, 0, sizeof(dst));
            for (unsigned i = 0; i < info->num_inputs; i++) {
                for (unsigned j = 0; j < nir_ssa_alu_instr_src_components(alu, i); j++)
                    src[i][j] = at(alu->src[i].src.ssa, lane, alu->src[i].swizzle[j]);
                ptr[i] = src[i];
            }
            nir_eval_const_opcode(alu->op, dst, NULL, alu->def.num_components, bit_size, ptr,
                                  s->info.float_controls_execution_mode);
            for (unsigned c = 0; c < alu->def.num_components; c++) {
                if (bit_size == 32)
                    round_as_usse(alu->op, src, c, &dst[c].u32);
                at(&alu->def, lane, c) = dst[c];
                if (nir_alu_type_get_base_type(info->output_type) == nir_type_float &&
                    bit_size == 32 && std::isnan(f32(dst[c].u32)))
                    undefined[lane] = true;
            }
        }
    }
    void tex(nir_tex_instr *t)
    {
        int coord = nir_tex_instr_src_index(t, nir_tex_src_coord);
        int proj = nir_tex_instr_src_index(t, nir_tex_src_projector);
        int index = nir_tex_instr_src_index(t, nir_tex_src_texture_offset);
        for (unsigned lane = 0; lane < 4; lane++) {
            const unsigned unit =
                t->texture_index + (index >= 0 ? at(t->src[index].src.ssa, lane, 0).u32 : 0u);
            if (t->op == nir_texop_txs) {
                for (unsigned c = 0; c < t->def.num_components; c++)
                    at(&t->def, lane, c).i32 = (int32_t)in.textures->at(unit).size[c];
                continue;
            }
            float c[3] = {0, 0, 0};
            unsigned n = t->coord_components;
            for (unsigned k = 0; k < n && k < 3; k++)
                c[k] = scalar(&t->src[coord].src, lane, k);
            /* A projective read as nir_lower_tex's lower_txp makes it for the backend
             * (fs_nir.c lowered): the coordinate and the comparator times the projector's
             * reciprocal. Their quotient is the last bit off for a quarter of the values, and
             * a byte of the texel turns on that where it rounds. */
            const float rcp = proj >= 0 ? 1.0f / scalar(&t->src[proj].src, lane, 0) : 1.0f;
            for (unsigned k = 0; k < n && k < 3; k++)
                c[k] *= rcp;
            if (t->sampler_dim == GLSL_SAMPLER_DIM_RECT)
                for (unsigned k = 0; k < n && k < 2; k++)
                    c[k] /= in.textures->at(unit).size[k];
            uint32_t w = texel(in.textures, unit, 0, c,
                               t->sampler_dim == GLSL_SAMPLER_DIM_1D ? 1u
                               : n > 2                               ? 3u
                                                                     : 2u);
            static const unsigned byte[4] = {2, 1, 0, 3};
            if (t->is_shadow) {
                /* GL's default: LEQUAL of the reference, clamped to [0, 1], against R; LUMINANCE
                 * (r r r 1) */
                int ref = nir_tex_instr_src_index(t, nir_tex_src_comparator);
                float r = std::fmin(std::fmax(scalar(&t->src[ref].src, lane, 0) * rcp, 0.0f), 1.0f),
                      d = (float)(w >> 16 & 0xffu) / 255.0f;
                for (unsigned k = 0; k < t->def.num_components && k < 4; k++)
                    at(&t->def, lane, k).u32 = bits(k == 3 ? 1.0f : r <= d ? 1.0f : 0.0f);
                continue;
            }
            for (unsigned k = 0; k < t->def.num_components && k < 4; k++)
                at(&t->def, lane, k).u32 = bits((float)(w >> (8 * byte[k]) & 0xffu) / 255.0f);
        }
    }
    void intrinsic(nir_intrinsic_instr *i, unsigned mask)
    {
        nir_def *d = nir_intrinsic_infos[i->intrinsic].has_dest ? &i->def : nullptr;
        switch (i->intrinsic) {
        case nir_intrinsic_load_barycentric_pixel:
        case nir_intrinsic_load_barycentric_centroid:
        case nir_intrinsic_decl_reg:
            return;
        case nir_intrinsic_load_interpolated_input:
        case nir_intrinsic_load_input: {
            unsigned loc = nir_intrinsic_io_semantics(i).location,
                     first = nir_intrinsic_component(i);
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned c = 0; c < d->num_components; c++) {
                    if (vertex)
                        at(d, lane, c).u32 = bits(in.varying[lane][loc][first + c]);
                    else if (loc == VARYING_SLOT_POS)
                        at(d, lane, c).u32 = bits(frag(in, lane, first + c));
                    else if (loc == VARYING_SLOT_FACE) {
                        if (d->bit_size == 1)
                            at(d, lane, c).b = front(in, lane);
                        else if (nir_alu_type_get_base_type(nir_intrinsic_dest_type(i)) ==
                                 nir_type_bool)
                            at(d, lane, c).u32 = front(in, lane) ? ~0u : 0u;
                        else
                            at(d, lane, c).u32 = bits(front(in, lane) ? 1.0f : -1.0f);
                    } else
                        at(d, lane, c).u32 = bits(in.varying[lane][loc][first + c]);
                }
            return;
        }
        case nir_intrinsic_load_frag_coord:
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned c = 0; c < d->num_components; c++)
                    at(d, lane, c).u32 = bits(frag(in, lane, c));
            return;
        case nir_intrinsic_load_front_face:
            for (unsigned lane = 0; lane < 4; lane++)
                if (d->bit_size == 1)
                    at(d, lane, 0).b = front(in, lane);
                else
                    at(d, lane, 0).u32 = front(in, lane) ? ~0u : 0u;
            return;
        case nir_intrinsic_load_uniform:
            /* the offset per lane: an indexed uniform array keeps its index here. An offset
             * out of the variable's range is clamped to its dwords as the adapter's fetch does
             * (GLSL leaves it undefined): this copies the adapter's clamp and so checks the
             * fetch's addressing only, not the language. */
            for (unsigned lane = 0; lane < 4; lane++) {
                int64_t offset = nir_src_is_const(i->src[0])
                                     ? (int64_t)nir_src_as_uint(i->src[0])
                                     : (int64_t)(int32_t)at(i->src[0].ssa, lane, 0).u32;
                if (!nir_src_is_const(i->src[0])) {
                    const int64_t last = (int64_t)nir_intrinsic_range(i) - d->num_components;
                    assert(last >= 0);
                    offset = offset < 0 ? 0 : offset > last ? last : offset;
                }
                const unsigned first = nir_intrinsic_base(i) + (unsigned)offset;
                assert(first + d->num_components <= SGX535_FS_UNIFORM_DWORDS);
                for (unsigned c = 0; c < d->num_components; c++)
                    at(d, lane, c).u32 = in.uniform[first + c];
            }
            return;
        case nir_intrinsic_store_output: {
            nir_io_semantics io = nir_intrinsic_io_semantics(i);
            unsigned wm = nir_intrinsic_write_mask(i), first = nir_intrinsic_component(i);
            for (unsigned lane = 0; lane < 4; lane++) {
                if (!(mask >> lane & 1u))
                    continue;
                for (unsigned c = 0; c < i->src[0].ssa->num_components; c++) {
                    if (!(wm >> c & 1u))
                        continue;
                    float f = scalar(&i->src[0], lane, c);
                    if (vertex) {
                        out.output[lane][io.location][first + c] = f;
                        out.written[io.location] |= 1u << (first + c);
                    } else if (io.location == FRAG_RESULT_DEPTH) /* GL cuts it to 0..1 */
                        out.depth[lane] = std::fmin(std::fmax(f, 0.0f), 1.0f),
                        out.wrote_depth = true;
                    else if (first + c < 4)
                        out.color[lane][first + c] = f;
                }
            }
            return;
        }
        case nir_intrinsic_ddx:
        case nir_intrinsic_ddx_fine:
        case nir_intrinsic_ddx_coarse:
        case nir_intrinsic_ddy:
        case nir_intrinsic_ddy_fine:
        case nir_intrinsic_ddy_coarse: {
            /* One value per quad, the hardware's FDSX and FDSY (docs/internals/compiler/fragment.md#fragment-backend:
             * coarse, top right - top left and bottom left - top left), which GLSL's dFdx and
             * dFdy allow: every lane takes lane 1 - lane 0 in x and lane 2 - lane 0 in y. */
            bool y = i->intrinsic == nir_intrinsic_ddy || i->intrinsic == nir_intrinsic_ddy_fine ||
                     i->intrinsic == nir_intrinsic_ddy_coarse;
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned c = 0; c < d->num_components; c++) {
                    float g = f32(at(i->src[0].ssa, y ? 2u : 1u, c).u32) -
                              f32(at(i->src[0].ssa, 0u, c).u32);
                    at(d, lane, c).u32 = bits(g);
                }
            return;
        }
        case nir_intrinsic_terminate:
        case nir_intrinsic_demote:
            for (unsigned lane = 0; lane < 4; lane++)
                if (mask >> lane & 1u)
                    out.killed[lane] = true;
            return;
        case nir_intrinsic_terminate_if:
        case nir_intrinsic_demote_if:
            for (unsigned lane = 0; lane < 4; lane++)
                if ((mask >> lane & 1u) && at(i->src[0].ssa, lane, 0).b)
                    out.killed[lane] = true;
            return;
        case nir_intrinsic_load_reg:
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned c = 0; c < d->num_components; c++)
                    at(d, lane, c) = at(i->src[0].ssa, lane, c);
            return;
        case nir_intrinsic_store_reg: {
            unsigned wm = nir_intrinsic_write_mask(i);
            for (unsigned lane = 0; lane < 4; lane++)
                if (mask >> lane & 1u)
                    for (unsigned c = 0; c < i->src[0].ssa->num_components; c++)
                        if (wm >> c & 1u)
                            at(i->src[1].ssa, lane, c) = at(i->src[0].ssa, lane, c);
            return;
        }
        default:
            std::fprintf(stderr, "interpreter: %s\n", nir_intrinsic_infos[i->intrinsic].name);
            error = true;
        }
    }
    unsigned block(nir_block *b, unsigned mask)
    {
        nir_foreach_instr(instr, b)
        {
            if (++steps > 200000) {
                error = runaway = true;
                return 0;
            }
            switch (instr->type) {
            case nir_instr_type_alu:
                alu(nir_instr_as_alu(instr), mask);
                break;
            case nir_instr_type_load_const: {
                nir_load_const_instr *k = nir_instr_as_load_const(instr);
                for (unsigned lane = 0; lane < 4; lane++)
                    for (unsigned c = 0; c < k->def.num_components; c++)
                        at(&k->def, lane, c) = k->value[c];
                break;
            }
            case nir_instr_type_undef:
                break;
            case nir_instr_type_intrinsic:
                intrinsic(nir_instr_as_intrinsic(instr), mask);
                break;
            case nir_instr_type_tex:
                tex(nir_instr_as_tex(instr));
                break;
            case nir_instr_type_jump: {
                nir_jump_instr *j = nir_instr_as_jump(instr);
                if (j->type == nir_jump_break)
                    loops.back().broken |= mask;
                else if (j->type == nir_jump_continue)
                    loops.back().continued |= mask;
                else {
                    std::fprintf(stderr, "interpreter: jump %d\n", (int)j->type);
                    error = true;
                }
                return 0;
            }
            default:
                std::fprintf(stderr, "interpreter: instruction type %d\n", (int)instr->type);
                error = true;
                return 0;
            }
        }
        return mask;
    }
    unsigned list(struct exec_list *l, unsigned mask)
    {
        foreach_list_typed(nir_cf_node, node, node, l)
        {
            if (error)
                return 0;
            switch (node->type) {
            case nir_cf_node_block:
                mask = block(nir_cf_node_as_block(node), mask);
                break;
            case nir_cf_node_if: {
                nir_if *nif = nir_cf_node_as_if(node);
                unsigned yes = 0;
                for (unsigned lane = 0; lane < 4; lane++) {
                    nir_const_value cv = at(nif->condition.ssa, lane, 0);
                    if (nif->condition.ssa->bit_size == 1 ? cv.b : cv.u32 != 0)
                        yes |= 1u << lane;
                }
                unsigned t = list(&nif->then_list, mask & yes);
                unsigned e = list(&nif->else_list, mask & ~yes);
                mask = t | e;
                break;
            }
            case nir_cf_node_loop: {
                nir_loop *loop = nir_cf_node_as_loop(node);
                unsigned active = mask;
                loops.push_back({0, 0});
                while (active && !error) {
                    unsigned rest = list(&loop->body, active);
                    active = (rest | loops.back().continued) & ~loops.back().broken;
                    loops.back().continued = 0;
                    if (++steps > 200000)
                        error = runaway = true;
                }
                mask = loops.back().broken & mask;
                loops.pop_back();
                break;
            }
            default:
                error = true;
            }
        }
        return mask;
    }
    bool run()
    {
        list(&nir_shader_get_entrypoint(s)->body, 0xfu);
        return !error;
    }
};

/* ---- the words on the model -------------------------------------------------------------------- */
static float operand(const struct sgx535_sim *sim, unsigned lane, struct sgx535_use_operand o)
{
    uint32_t w = 0;
    switch (o.bank) {
    case SGX535_USE_R:
        w = sim->pixel[lane].r[o.number];
        break;
    case SGX535_USE_PA:
        w = sim->pixel[lane].pa[o.number];
        break;
    case SGX535_USE_SA:
        w = sim->sa[o.number];
        break;
    case SGX535_USE_C:
        w = o.number == SGX535_USE_C_ONE ? 0x3f800000u : o.number == 15 ? 0x3e800000u : 0u;
        break;
    default:
        break;
    }
    if (o.mod & SGX535_USE_ABS)
        w &= 0x7fffffffu;
    if (o.mod & SGX535_USE_NEG)
        w ^= 0x80000000u;
    return f32(w);
}

/* poulsback_vertex_stream_memory's layout: a leading dword, the words, then the draw's constant
 * buffer up to the dwords the program reads (IN's uniforms, CB_WORDS of them) when it reads
 * dwords from it, zeros to the power of two and three more: a copy that is rarely a power of two
 * itself, which the index mask must handle. */
static uint32_t memory_copy[SGX535_FS_MAX_MEMORY_WORDS + SGX535_FS_UNIFORM_DWORDS + 8u];
static uint32_t memory_extent(const struct sgx535_fs_nir *ir, const Inputs &in)
{
    const uint32_t buffer = ir->cb_words;
    uint32_t words = 1;
    while (words < ir->memory_words + buffer)
        words <<= 1;
    std::memset(memory_copy, 0, sizeof(memory_copy));
    std::memcpy(memory_copy + 1, ir->memory, ir->memory_words * 4u);
    std::memcpy(memory_copy + 1 + ir->memory_words, in.uniform, buffer * 4u);
    sgx535_fs_nir_integers(ir, in.uniform, memory_copy + 1 + ir->memory_words);
    return words;
}

/* The local area (SGX535_FS_LOCAL_*) the model addresses, at an address the draw would give: all
 * 128 instances of the largest stride; a round numbers a quad's instances and picks its pipe. */
static const uint32_t local_va = 0x30000000u;
static uint32_t local_mem[32768u], local_instance[4], local_pipe;
/* The instances the loop cap counts (the model's quad, unless a check draws more). */
static uint64_t cap_pixels = 4u;
/* The draw's truncation witness dword (SGX535_FS_CONSTANT_WITNESS), at an address of its own. */
static const uint32_t witness_va = 0x38000000u;
static uint32_t witness_word;

static uint32_t constant_word(const struct sgx535_fs_constant *c, const Inputs &in, uint32_t extent)
{
    switch (c->kind) {
    case SGX535_FS_CONSTANT_MEMORY_MASK:
        return extent - 1u;
    case SGX535_FS_CONSTANT_UNIFORM:
        return in.uniform[c->value];
    case SGX535_FS_CONSTANT_UNIFORM_INT:
        return bits((float)(int32_t)in.uniform[c->value]);
    case SGX535_FS_CONSTANT_UNIFORM_BOOL:
        return bits(in.uniform[c->value] ? 1.0f : 0.0f);
    case SGX535_FS_CONSTANT_LITERAL:
        return c->value;
    case SGX535_FS_CONSTANT_TEXTURE:
        return 0x7e000000u | (c->value & ~SGX535_FS_TEXTURE_EXPLICIT);
    case SGX535_FS_CONSTANT_TEXSIZE:
        return bits(in.textures->at(c->value >> 2).size[c->value & 3u]);
    case SGX535_FS_CONSTANT_FRAG_Y:
        return bits(in.height);
    case SGX535_FS_CONSTANT_FRAG_YSIGN:
        return bits(in.ysign);
    case SGX535_FS_CONSTANT_FRAG_X: /* the window itself: column 0 at 0 */
        return 0;
    case SGX535_FS_CONSTANT_FACING:
        return in.sense;
    case SGX535_FS_CONSTANT_LOOP_CAP:
        return bits((float)sgx535_loop_cap(cap_pixels, c->value & 0xffffu));
    case SGX535_FS_CONSTANT_LOCAL:
        return local_va;
    case SGX535_FS_CONSTANT_WITNESS:
        return witness_va;
    }
    return 0;
}
/* False where the program's work on uniforms is not the draw's to do (sgx535_fs_compute). */
static bool load(struct sgx535_sim *sim, const struct sgx535_fs_nir *ir,
                 const struct sgx535_fs_program *p, const Inputs &in)
{
    std::memset(sim, 0, sizeof(*sim));
    sim->sample = texel;
    sim->sample_data = in.textures;
    const uint32_t extent = memory_extent(ir, in);
    sim->memory = memory_copy;
    sim->memory_base = sim->sa[0] = 0x10000u;
    sim->memory_words = extent + 4u;
    uint32_t work[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS];
    for (unsigned k = 0; k < p->work.inputs; k++)
        work[k] = constant_word(&p->work.input[k], in, extent);
    const bool computed = sgx535_fs_compute(&p->work, work);
    for (uint32_t k = 1; k < p->constant_count; k++)
        sim->sa[k] = p->constant[k].kind == SGX535_FS_CONSTANT_COMPUTED
                         ? work[SGX535_FS_MAX_INPUTS + p->constant[k].value]
                         : constant_word(&p->constant[k], in, extent);
    sim->local = local_mem, sim->local_base = local_va;
    sim->local_words = (uint32_t)(sizeof(local_mem) / sizeof(local_mem[0]));
    sim->store = &witness_word, sim->store_base = witness_va, sim->store_words = 1;
    std::memcpy(sim->instance, local_instance, sizeof(local_instance)), sim->pipe = local_pipe;
    for (unsigned lane = 0; lane < 4; lane++) {
        sim->pixel[lane].g16 = in.back[lane];
        for (uint32_t t = 0; t < p->iteration_count; t++) {
            const struct sgx535_fs_iteration *it = &p->iteration[t];
            for (unsigned c = 0; c < it->dwords; c++) {
                uint32_t value;
                if (it->texture) {
                    unsigned loc = ir->varying_location[it->varying],
                             first = ir->varying_component[it->varying];
                    float coord[3] = {in.varying[lane][loc][first],
                                      in.varying[lane][loc][first + 1u], 0};
                    value = texel(in.textures, it->sampler, 0, coord, 2);
                } else if (it->source == SGX535_FS_FROM_POSITION)
                    value = bits(in.window[lane][c]);
                else if (ir->guest[it->varying].component && c == ir->guest[it->varying].component)
                    value = bits(in.varying[lane][ir->guest[it->varying].location][0]);
                else
                    value = bits(in.varying[lane][ir->varying_location[it->varying]]
                                           [ir->varying_component[it->varying] + c]);
                sim->pixel[lane].pa[it->pa + c] = value;
            }
        }
    }
    return computed;
}

/* C as a UNORM8 target stores it: PCKU8F32's byte (docs/internals/compiler/fragment.md#fragment-backend, colour in
 * bytes: modelled as lrint(c x 255)). */
static unsigned unorm8(float c)
{
    return (unsigned)lrintf(255.0f * (c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c));
}

static bool close_enough(float got, float want, float *error)
{
    float d;
    if (std::isnan(want) || std::isnan(got))
        return std::isnan(want) && std::isnan(got);
    if (std::isinf(want) || std::isinf(got))
        return got == want || (std::fabs(want) > 1e30f && std::fabs(got) > 1e30f &&
                               std::signbit(want) == std::signbit(got));
    d = std::fabs(got - want) / std::fmax(1.0f, std::fabs(want));
    if (d > *error)
        *error = d;
    return d <= 2e-3f;
}

/* The number after KEY in the first line of FILES (vertex, fragment) that holds KEY, or -1. */
static long stated(char **files, const char *key)
{
    long n = -1;
    for (unsigned f = 0; f < 2 && n < 0; f++) {
        std::FILE *in = std::fopen(files[f], "r");
        char line[512];
        while (in && n < 0 && std::fgets(line, sizeof(line), in)) {
            const char *at = std::strstr(line, key);
            if (at && std::sscanf(at + std::strlen(key), "%ld", &n) != 1)
                n = -1;
        }
        if (in)
            std::fclose(in);
    }
    return n;
}

/* The backend's pair rule (unverified: a hardware rule) on the words as they run: a pair (an even index
 * and the next) holds at most one branch (BR or BA) and at most one pcoeff. */
static bool flow_branch(const uint32_t *w)
{
    return w[1] >> 27 == 31u && (w[1] >> 20 & 3u) == 0 && (w[1] >> 6 & 7u) <= 1u;
}
static bool pcoeff_word(const uint32_t *w)
{
    return w[1] >> 27 == 31u && (w[1] >> 20 & 3u) == 3u && (w[1] >> 24 & 3u) == 0;
}
static bool pairs_legal(const uint32_t *words, uint32_t count)
{
    for (uint32_t i = 0; i + 1 < count; i += 2) {
        const uint32_t *a = &words[2 * i], *b = &words[2 * i + 2];
        if ((flow_branch(a) && flow_branch(b)) || (pcoeff_word(a) && pcoeff_word(b)))
            return false;
    }
    return true;
}
/* The body, its plain variant and (a program without varying flow) its visibility variant, which
 * puts pcoeff before the body: every final word sequence keeps the pair rule. */
static bool linked_pairs_legal(const struct sgx535_fs_program &body, const char *name)
{
    static struct sgx535_fs_variant variant;
    struct sgx535_fs_epilogue_key key = {};
    key.target = SGX535_FS_TARGET_B8G8R8A8;
    key.colormask = 15;
    bool ok = pairs_legal(body.words, body.instruction_count);
    for (unsigned visible = 0; ok && visible < 2u - body.per_instance; visible++) {
        key.alpha_test = (uint8_t)visible;
        ok = sgx535_fs_link(&body, &key, &variant) != SGX535_FS_OK ||
             pairs_legal(variant.words, variant.instruction_count);
    }
    if (!ok)
        std::printf("SHADER %s: two branches or two pcoeff in one instruction pair\n", name);
    return ok;
}

/* The body's instructions and wdf against the bounds a source states (see the usage). */
static bool counts_as_stated(const struct sgx535_fs_program &body, char **files, const char *name)
{
    const long most = stated(files, "instructions-at-most "),
               least = stated(files, "instructions-at-least "),
               waits_most = stated(files, "waits-at-most ");
    long waits = 0;
    for (uint32_t k = 0; k < body.instruction_count; k++) {
        char text[160];
        waits += sgx535_sim_text(body.words[2 * k], body.words[2 * k + 1], text, sizeof(text)) &&
                 !std::strncmp(text, "wdf", 3);
    }
    if ((most < 0 || (long)body.instruction_count <= most) &&
        (least < 0 || (long)body.instruction_count >= least) &&
        (waits_most < 0 || waits <= waits_most))
        return true;
    std::printf("SHADER %s: %u instructions and %ld waits, stated at most %ld, at least %ld and "
                "at most %ld waits\n",
                name, body.instruction_count, waits, most, least, waits_most);
    return false;
}

/* The compare counts a source states (see the usage), against the adapter's. */
static bool compare_marks_as_stated(const struct sgx535_fs_nir &ir, char **files, const char *name)
{
    unsigned want_marked = 0, want_plain = 0, marked = 0, plain = 0;
    bool stated = false;
    for (unsigned f = 0; f < 2 && !stated; f++) {
        std::FILE *in = std::fopen(files[f], "r");
        char line[512];
        while (in && !stated && std::fgets(line, sizeof(line), in)) {
            const char *at = std::strstr(line, "compare-marks ");
            stated = at && std::sscanf(at, "compare-marks %u %u", &want_marked, &want_plain) == 2;
        }
        if (in)
            std::fclose(in);
    }
    for (uint32_t i = 0; stated && i < ir.count; i++)
        if (ir.ir[i].op == SGX535_FS_SEQ || ir.ir[i].op == SGX535_FS_SNE)
            (ir.ir[i].imm ? marked : plain)++;
    if (!stated || (marked == want_marked && plain == want_plain))
        return true;
    std::printf("SHADER %s: compare marks %u marked and %u plain, stated %u and %u\n", name, marked,
                plain, want_marked, want_plain);
    return false;
}

/* The fragment stage of the pair FILES (vertex, fragment) as the fixture takes it: compiled by the
 * standalone frontend, linked for the screen's fragment options, then lowered as st/mesa lowers
 * I/O. NULL with the SHADER line's reason when it cannot. */
/* check_split_limits: link with the varying space of ten slots plus the colours */
static bool lift_varying_limit;
/* check_packable_varyings: link as st/mesa does for poulsback_screen.c's caps */
static bool screen_varying_limits;
/* check_spill_plan: the vertex stage of the pair as well, lowered alike, in VERTEX_STAGE */
static bool want_vertex;
/* The reference of a program: no pass before the interpreter takes a floor apart. */
static bool keep_floors;
/* --vertex: link the vertex stage for the screen's options, too, not the frontend's */
static bool screen_vertex_options;
static nir_shader *vertex_stage;
static Textures vertex_textures;
static nir_shader *fragment_nir(gl_context *context, unsigned glsl_version, char *const files[2],
                                Textures &textures, std::string &why)
{
    standalone_options options = {};
    options.glsl_version = glsl_version;
    options.do_link = 0;
    options.just_log = 1;
    gl_shader_program *program = standalone_compile_shader(&options, 2, files, context);
    if (!program || program->NumShaders != 2 ||
        program->Shaders[0]->CompileStatus != COMPILE_SUCCESS ||
        program->Shaders[1]->CompileStatus != COMPILE_SUCCESS) {
        why = "GLSL compile failed";
        return nullptr;
    }
    _mesa_clear_shader_program_data(context, program);
    /* the uniform space st_extensions.c gives the screen's constant buffer 0 (poulsback_screen.c
     * max_const_buffer0_size), not the standalone frontend's: a quarter of its bytes in
     * components, less four per clip plane for the vertex stage (the screen has no clip_planes
     * cap, so st reserves MAX_CLIP_PLANES); the fragment stage reserves nothing (alpha_test is a
     * cap), and with one constant buffer there are no uniform blocks to add */
    const unsigned fragment_uniforms = POULSBACK_FRAGMENT_UNIFORM_BYTES / 4u,
                   vertex_uniforms = POULSBACK_VERTEX_UNIFORM_BYTES / 4u - 4u * MAX_CLIP_PLANES;
    context->Const.Program[MESA_SHADER_FRAGMENT].MaxUniformComponents = fragment_uniforms;
    context->Const.Program[MESA_SHADER_FRAGMENT].MaxCombinedUniformComponents = fragment_uniforms;
    context->Const.Program[MESA_SHADER_VERTEX].MaxUniformComponents = vertex_uniforms;
    context->Const.Program[MESA_SHADER_VERTEX].MaxCombinedUniformComponents = vertex_uniforms;
    /* GL_MAX_VERTEX_ATTRIBS, not the frontend's 8 */
    context->Const.Program[MESA_SHADER_VERTEX].MaxAttribs = 16;
    /* and its fragment samplers (poulsback_screen.c: 8 reported, and the linker takes
     * POULSBACK_FRAME_FRAGMENT_TEXTURES, 16), not the frontend's two; the combined count of this
     * fragment-only fixture is the same 8 (the screen's adds the vertex stage's) */
    context->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 8;
    context->Const.Program[MESA_SHADER_FRAGMENT].MaxLinkedSamplers = 16;
    context->Const.MaxCombinedTextureImageUnits = 8;
    if (screen_vertex_options)
        context->Const.Program[MESA_SHADER_VERTEX].MaxTextureImageUnits =
            POULSBACK_VERTEX_TEXTURE_UNITS,
        context->Const.MaxCombinedTextureImageUnits = 8 + POULSBACK_VERTEX_TEXTURE_UNITS;
    if (screen_varying_limits)
        /* varying packing off (8 texture indirections, no transform feedback: st_extensions.c),
         * 8 varyings (u_screen's default), the vertex stage's 32 outputs and the fragment
         * stage's 10 inputs (TC0-9) */
        context->Const.DisableVaryingPacking = true, context->Const.MaxVarying = 8,
        context->Const.Program[MESA_SHADER_VERTEX].MaxOutputComponents = 128,
        context->Const.Program[MESA_SHADER_FRAGMENT].MaxInputComponents = 40;
    if (lift_varying_limit)
        context->Const.MaxVarying = 16,
        context->Const.Program[MESA_SHADER_VERTEX].MaxOutputComponents = 64,
        context->Const.Program[MESA_SHADER_FRAGMENT].MaxInputComponents = 64;
    pipe_screen *screen = static_cast<pipe_screen *>(std::calloc(1, sizeof(pipe_screen)));
    assert(screen);
    poulsback_nir_screen_init(screen);
    for (unsigned k = 0; k < program->NumShaders; k++) {
        const auto stage = program->Shaders[k]->Stage;
        if (stage == MESA_SHADER_FRAGMENT || screen_vertex_options)
            program->Shaders[k]->nir->options = screen->nir_options[stage];
        if (stage == MESA_SHADER_FRAGMENT && keep_floors) {
            static nir_shader_compiler_options whole;
            whole = *screen->nir_options[stage];
            whole.lower_ffloor = whole.lower_fceil = whole.lower_ftrunc = false;
            program->Shaders[k]->nir->options = &whole;
        }
    }
    std::free(screen);
    program->data->LinkStatus = LINKING_SUCCESS;
    link_shaders_init(context, program);
    gl_nir_link_glsl(context, program);
    gl_linked_shader *fs = program->_LinkedShaders[MESA_SHADER_FRAGMENT];
    gl_linked_shader *vs = program->_LinkedShaders[MESA_SHADER_VERTEX];
    /* before any lowering: an unlinked stage holds variables that Mesa's passes do not take */
    if (program->data->LinkStatus != LINKING_SUCCESS || !fs || !fs->Program || !fs->Program->nir) {
        why = std::string("GLSL link failed: ") +
              (program->data->InfoLog ? program->data->InfoLog : "");
        return nullptr;
    }
    if (want_vertex) {
        vertex_textures.clear();
        vertex_stage =
            vs && vs->Program && vs->Program->nir && lower_io(vs->Program->nir, vertex_textures)
                ? vs->Program->nir
                : nullptr;
    }
    if (!lower_io(fs->Program->nir, textures)) {
        why = "fixture lowering refused (indexed sampler)";
        return nullptr;
    }
    return fs->Program->nir;
}

/* The backend's IR IR and compiled body BODY of the fragment stage of the GLSL pair VERTEX,
 * FRAGMENT, written as files into DIRECTORY (removed by remove_pair). */
static void compile_pair(const char *directory, unsigned glsl_version, const char *vertex,
                         const char *fragment, struct sgx535_fs_nir &ir,
                         struct sgx535_fs_program &body)
{
    static gl_context context;
    std::string files[2] = {std::string(directory) + "/pair.vert",
                            std::string(directory) + "/pair.frag"};
    const char *const sources[2] = {vertex, fragment};
    for (unsigned i = 0; i < 2; i++) {
        FILE *f = std::fopen(files[i].c_str(), "w");
        bool written = f && std::fputs(sources[i], f) >= 0;
        written = f && !std::fclose(f) && written;
        assert(written);
    }
    char *const names[2] = {&files[0][0], &files[1][0]};
    Textures textures;
    std::string why;
    nir_shader *nir = fragment_nir(&context, glsl_version, names, textures, why);
    if (!nir)
        std::fprintf(stderr, "%s: %s\n", fragment, why.c_str());
    assert(nir);
    enum sgx535_fs_status status = sgx535_fs_from_nir_reserved(SGX_USE_SGX535, nir, 0, &ir);
    if (status != SGX535_FS_OK)
        std::fprintf(stderr, "%s: the backend refused: %s\n", fragment, ir.reason);
    assert(status == SGX535_FS_OK);
    status = sgx535_fs_compile(ir.ir, ir.count, &ir.key, &body);
    assert(status == SGX535_FS_OK);
}
static void remove_pair(const char *directory)
{
    for (const char *name : {"/pair.vert", "/pair.frag"})
        std::remove((std::string(directory) + name).c_str());
    rmdir(directory);
}

/* A coordinate of three components takes four dwords (UVST) and one of one component two (UV),
 * so that the coordinates after them keep their place (docs/re/register.md, HW-TEX-003): a varying
 * slot of which the fragment program reads three components is carried as four and one read as
 * one as two, in the key, the iterator's component field and the PA layout, and the vertex stage
 * writes the key's count. Each case is a program pair and the key slots it must give, in order,
 * with the components of each (two and four stay) and how many are flat; the iterators follow in
 * slot order, each PA even. The linker packs the generic varyings into whole slots (10
 * components: 4, 4 and 2; 11: 4, 4 and 3; 5: 4 and 1), so a slot of three or one components is
 * the last of them or a colour, fog or flat slot before another; the vertex programs write
 * distinct values and the fragment programs add them, so that no component is merged away. */
static void check_three_component_slots_are_uvst()
{
    static const struct {
        unsigned version, want[4], flat;
        const char *vertex, *fragment;
    } cases[] = {
        /* a vec3 and a vec4: 4 and 3 components, the three rounded */
        {120,
         {4, 4},
         0,
         "varying vec3 a;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    a = gl_Vertex.xyz * 2.0;\n    b = gl_Vertex * 3.0;\n}\n",
         "varying vec3 a;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(a, 1.0) + b;\n}\n"},
        /* two vec3 and a vec4: 4, 4 and 2, the two stays */
        {120,
         {4, 4, 2},
         0,
         "varying vec3 a;\nvarying vec3 c;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    a = gl_Normal;\n    c = gl_MultiTexCoord0.xyz;\n    b = gl_Vertex * 3.0;\n}\n",
         "varying vec3 a;\nvarying vec3 c;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(a, 1.0) + vec4(c, 0.0) + b;\n}\n"},
        /* two vec3, a vec4 and a float: 4, 4 and 3, the three rounded after full slots */
        {120,
         {4, 4, 4},
         0,
         "varying vec3 a;\nvarying vec3 c;\nvarying vec4 b;\nvarying float f;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    a = gl_Normal;\n    c = gl_MultiTexCoord0.xyz;\n    b = gl_Vertex * 3.0;\n"
         "    f = gl_Color.r;\n}\n",
         "varying vec3 a;\nvarying vec3 c;\nvarying vec4 b;\nvarying float f;\n"
         "void main()\n{\n    gl_FragColor = vec4(a, f) + vec4(c, 0.0) + b;\n}\n"},
        /* the secondary colour's rgb, before a generic slot */
        {120,
         {4, 4},
         0,
         "varying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    gl_FrontSecondaryColor = gl_MultiTexCoord0;\n    b = gl_Vertex * 3.0;\n}\n",
         "varying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(gl_SecondaryColor.rgb, 1.0) + b;\n}\n"},
        /* a flat vec3, which shares no slot with a smooth one */
        {130,
         {4, 4},
         1,
         "#version 130\nflat out vec3 a;\nout vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    a = gl_Vertex.xyz * 2.0;\n    b = gl_Vertex * 3.0;\n}\n",
         "#version 130\nflat in vec3 a;\nin vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(a, 1.0) + b;\n}\n"},
        /* the fog coordinate, a float, which packs behind the texture coordinate: 4 and 2 */
        {120,
         {4, 2},
         0,
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    gl_FogFragCoord = gl_Normal.x * 4.0;\n    gl_TexCoord[0] = gl_Vertex * 3.0;\n}\n",
         "void main()\n{\n    gl_FragColor = vec4(gl_FogFragCoord) + gl_TexCoord[0];\n}\n"},
        /* the secondary colour's red alone, before a generic slot: 2 and 4 */
        {120,
         {2, 4},
         0,
         "varying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    gl_FrontSecondaryColor = gl_MultiTexCoord0;\n    b = gl_Vertex * 3.0;\n}\n",
         "varying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(gl_SecondaryColor.r) + b;\n}\n"},
        /* a float and a vec4: five components, 4 and 1, the one rounded to two */
        {120,
         {4, 2},
         0,
         "varying float f;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    f = gl_Normal.x * 4.0;\n    b = gl_Vertex * 3.0;\n}\n",
         "varying float f;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(f) + b;\n}\n"},
        /* a flat float, which shares no slot with a smooth vec4 */
        {130,
         {4, 2},
         1,
         "#version 130\nflat out float f;\nout vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    f = gl_Normal.x * 4.0;\n    b = gl_Vertex * 3.0;\n}\n",
         "#version 130\nflat in float f;\nin vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(f) + b;\n}\n"},
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-nir-XXXXXX";
    bool made = mkdtemp(directory) != nullptr;
    assert(made);
    for (const auto &c : cases) {
        compile_pair(directory, c.version, c.vertex, c.fragment, ir, body);
        unsigned slots = 0, flat = 0, pa = 0;
        for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
            const struct sgx535_fs_varying &v = ir.key.varying[s];
            if (!v.components)
                continue;
            assert(slots < 4 && slots < body.iteration_count && v.components == c.want[slots]);
            const struct sgx535_fs_iteration &it = body.iteration[slots++];
            assert(!it.texture && it.source == SGX535_FS_FROM_TC + s && it.varying == s &&
                   it.components == v.components);
            assert(it.dwords == v.components && it.pa == pa);
            flat += v.interp == SGX535_FS_FLAT;
            pa = (pa + v.components + 1u) & ~1u;
        }
        assert((slots == 4 || !c.want[slots]) && flat == c.flat);
    }
    remove_pair(directory);
}

/* gl_PointCoord is the sprite's TC0 (HW-PNT-001): the first key slot of the fragment program,
 * two components however much of it is read (the coordinate the hardware fills is UV), iterated
 * as USEISSUE TC0 with its PA first; the colour and generic varyings follow at TC1 on in
 * location order, the vec3 beside the vec4 carried as four (UVST) as without it. A direct
 * texture2D(s, gl_PointCoord) has no iteration of the varying but TEXISSUE TC0 with the
 * projective RHW (EMGD's form of a texture read). WANT lists the components of the key slots in
 * order, LOCATION their locations where it names one (0: any). */
static void check_point_coord_is_tc0()
{
    static const struct {
        unsigned version, want[4], location[4];
        bool texture;
        const char *vertex, *fragment;
    } cases[] = {
        /* alone */
        {120,
         {2},
         {VARYING_SLOT_PNTC},
         false,
         "#version 120\nvoid main()\n{\n    gl_Position = gl_Vertex;\n}\n",
         "#version 120\nvoid main()\n{\n    gl_FragColor = vec4(gl_PointCoord, 0.0, 1.0);\n}\n"},
        /* one component read: still UV */
        {120,
         {2},
         {VARYING_SLOT_PNTC},
         false,
         "#version 120\nvoid main()\n{\n    gl_Position = gl_Vertex;\n}\n",
         "#version 120\nvoid main()\n{\n    gl_FragColor = vec4(gl_PointCoord.y);\n}\n"},
        /* a vec3 and a vec4 behind it: the two whole slots they pack into, as without it */
        {120,
         {2, 4, 4},
         {VARYING_SLOT_PNTC},
         false,
         "#version 120\nvarying vec3 a;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_Position = gl_Vertex;\n"
         "    a = gl_Vertex.xyz * 2.0;\n    b = gl_Vertex * 3.0;\n}\n",
         "#version 120\nvarying vec3 a;\nvarying vec4 b;\n"
         "void main()\n{\n    gl_FragColor = vec4(a + gl_PointCoord.xyx, 1.0) + b;\n}\n"},
        /* the colour behind it */
        {120,
         {2, 4},
         {VARYING_SLOT_PNTC, VARYING_SLOT_COL0},
         false,
         "#version 120\nvoid main()\n{\n    gl_Position = gl_Vertex;\n    gl_FrontColor = gl_Color;\n}\n",
         "#version 120\nvoid main()\n{\n    gl_FragColor = gl_Color * vec4(gl_PointCoord, 0.0, 1.0);\n}\n"},
        /* a texture read at it: TEXISSUE TC0 and no USEISSUE */
        {120,
         {2},
         {VARYING_SLOT_PNTC},
         true,
         "#version 120\nvoid main()\n{\n    gl_Position = gl_Vertex;\n}\n",
         "#version 120\nuniform sampler2D s;\n"
         "void main()\n{\n    gl_FragColor = texture2D(s, gl_PointCoord);\n}\n"},
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-nir-XXXXXX";
    bool made = mkdtemp(directory) != nullptr;
    assert(made);
    for (const auto &c : cases) {
        compile_pair(directory, c.version, c.vertex, c.fragment, ir, body);
        unsigned slots = 0, pa = 0;
        for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
            const struct sgx535_fs_varying &v = ir.key.varying[s];
            if (!v.components)
                continue;
            assert(slots < 4 && v.components == c.want[slots]);
            assert(!c.location[slots] || ir.varying_location[s] == c.location[slots]);
            assert(slots || ir.varying_location[0] == VARYING_SLOT_PNTC);
            if (c.texture)
                assert(body.iteration_count == 1 && body.iteration[0].texture &&
                       sgx535_pixel_pds_douti(&body.iteration[0], false) == 0x0c00f100u);
            else {
                const struct sgx535_fs_iteration &it = body.iteration[slots];
                assert(slots < body.iteration_count && !it.texture &&
                       it.source == SGX535_FS_FROM_TC + s && it.varying == s &&
                       it.components == v.components);
                assert(it.dwords == v.components && it.pa == pa);
            }
            slots++;
            pa = (pa + v.components + 1u) & ~1u;
        }
        assert(slots && (slots == 4 || !c.want[slots]));
    }
    remove_pair(directory);
}

/* A small loop under a varying guard must keep the ordinary blended path. */
static void check_guarded_loop_blend()
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    static struct sgx535_fs_variant variant;
    char directory[] = "/tmp/poulsback-fs-guard-XXXXXX";
    assert(mkdtemp(directory));
    compile_pair(directory, 120,
                 "varying vec4 v; void main() { gl_Position = gl_Vertex; v = gl_Vertex; }\n",
                 "varying vec4 v; void main() { vec4 c = v; if (v.x > 0.0) "
                 "{ for (int i = 0; i < 2; i++) c = c.yzwx * 1.01 + "
                 "vec4(0.01, 0.02, 0.03, 0.04); } gl_FragColor = c; }\n",
                 ir, body);
    assert(!body.per_instance);
    struct sgx535_fs_epilogue_key key = {};
    key.target = SGX535_FS_TARGET_B8G8R8A8;
    key.colormask = 15;
    key.blend = 1;
    key.rgb_src = key.alpha_src = SGX535_FS_ONE;
    key.rgb_dst = key.alpha_dst = SGX535_FS_ONE;
    assert(sgx535_fs_link(&body, &key, &variant) == SGX535_FS_OK);
    assert(!variant.per_instance && !variant.no_color);
    remove_pair(directory);
}

/* The loops' known bounds (sgx535_loop_trips, docs/internals/compiler/index.md#known-bounds)
 * against the model: each program counts its bodies in COLOR0's red; for uniform values around
 * the cap of an unknown loop in a draw of 4, 1024 x 600, 1280 x 800 and 4096 x 4096 pixels, the
 * model's count falls short of GLSL's exactly when the known tops pass the cap (for (i < u)
 * acc += 1 with u = 64 at 1024 x 600 among them), or, where they are one of two bounds, only then.
 * A loop whose counter is no add of a constant, or whose limit is computed, has no known bound: its
 * program stores the truncation witness exactly when the cap cut it short, and a known one's stores
 * none. */
static float loop_bodies(const struct sgx535_fs_nir &ir, const struct sgx535_fs_program &body,
                         Textures &textures, const uint32_t uniform[2], uint64_t pixels)
{
    static Inputs in;
    static struct sgx535_sim sim;
    std::memset(&in, 0, sizeof(in));
    in.textures = &textures;
    in.uniform[0] = uniform[0], in.uniform[1] = uniform[1];
    in.height = 64.0f;
    in.ysign = 1.0f;
    cap_pixels = pixels;
    load(&sim, &ir, &body, in);
    cap_pixels = 4u;
    std::vector<uint32_t> code(body.words, body.words + 2 * body.instruction_count);
    code.push_back(0);
    code.push_back(0xf8040140u);
    sim.max_steps = 4000000u;
    witness_word = 0;
    const bool ran = sgx535_sim_run(&sim, code.data(), (uint32_t)code.size() / 2u);
    if (!ran)
        std::fprintf(stderr, "loop_bodies: %s\n", sim.error);
    assert(ran);
    return operand(&sim, 0, body.color[0]);
}
/* A loop the cap ends leaves with whole rounds: its values are those of the rounds the cap let run,
 * at a cap of 0 those from before it, whatever the temporaries held. Each program is compared with
 * the same loops on the host, whose tops count as the cap does; as a vertex program
 * (capped_vertex), then as a fragment program. */
static bool keeps(const struct sgx535_fs_nir &ir)
{
    return std::any_of(ir.ir, ir.ir + ir.count, [](const struct sgx535_fs_instruction &in) {
        return (in.op == SGX535_FS_LOAD || in.op == SGX535_FS_STORE) && in.comp;
    });
}
static bool capped_fragment;
static void capped_vertex(const char *fragment, bool per_instance,
                          void (*run)(int n, unsigned cap, float x, float y, float out[2]));
static void check_capped_values()
{
    static const char *const vertex =
        "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n";
    using Run = void (*)(int n, unsigned cap, float x, float y, float out[2]);
    /* a program for FRAGMENT alone keeps values. One for SURE makes them in its first loop, which
     * every draw gives a round: it keeps none there, but behind another loop it does. INNER: the same,
     * but it also keeps a value of a loop in the first one. HANDED: the same, but the rounds hand the
     * values on, so that it never keeps one */
    enum Stage { BOTH, VERTEX, FRAGMENT, HANDED, SURE, INNER };
#define TWELVE_STEPS                                                                               \
    "a = max(b - 0.25, -a); b = max(a - 0.5, -b); a = max(b - 0.25, -a); b = max(a - 0.5, -b); "   \
    "a = max(b - 0.25, -a); b = max(a - 0.5, -b); a = max(b - 0.25, -a); b = max(a - 0.5, -b); "   \
    "a = max(b - 0.25, -a); b = max(a - 0.5, -b); a = max(b - 0.25, -a); b = max(a - 0.5, -b); "
#define EACH_COLUMN(x, m)                                                                          \
    x " = max(" x " - " m ".x, -" x "); " x " = max(" x " - " m ".y, -" x "); " x " = max(" x      \
      " - " m ".z, -" x "); " x " = max(" x " - " m ".w, -" x "); "
#define EACH_OF(x, m)                                                                              \
    EACH_COLUMN(x, m "[0]") EACH_COLUMN(x, m "[1]") EACH_COLUMN(x, m "[2]") EACH_COLUMN(x, m "[3]")
#define EACH_UNIFORM(x)                                                                            \
    EACH_OF(x, "t")                                                                                \
    EACH_OF(x, "u")                                                                                \
    EACH_OF(x, "v") EACH_OF(x, "w") EACH_OF(x, "c") EACH_OF(x, "d") EACH_OF(x, "e") EACH_OF(x, "f")
    static const struct {
        const char *fragment;
        bool per_instance;
        Run run;
        Stage stage;
    } cases[] = {
        /* two values handed on, each to the other */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, b = gl_TexCoord[0].y; "
         "for (int i = 0; i < n; i++) { float t = a; a = b * 0.5; b = t + 0.25; } "
         "gl_FragColor = vec4(a, b, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             for (int i = 0; ++top <= cap && i < n; i++) {
                 const float t = a;
                 a = b * 0.5f, b = t + 0.25f;
             }
             out[0] = a, out[1] = b;
         }},
        /* the condition at the round's end: the values behind the loop are the round's own */
        {"uniform int n; void main() { vec2 a = gl_TexCoord[0].xy; int i = 0; "
         "do { a = a * 0.5 + 0.25; i++; } while (i < n); "
         "gl_FragColor = vec4(a, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             for (int i = 0; ++top <= cap && (i < n || !i); i++)
                 a = a * 0.5f + 0.25f, b = b * 0.5f + 0.25f;
             out[0] = a, out[1] = b;
         }},
        /* a second exit, per pixel, with values of its own */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h = 0.125; "
         "for (int i = 0; i < n; i++) { a = a * 0.5 + 0.25; "
         "if (a > gl_TexCoord[0].y) { h = a * 2.0; break; } a += 0.125; } "
         "gl_FragColor = vec4(a, h, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             float h = 0.125f;
             for (int i = 0; ++top <= cap && i < n; i++) {
                 a = a * 0.5f + 0.25f;
                 if (a > b) {
                     h = a * 2.0f;
                     break;
                 }
                 a += 0.125f;
             }
             out[0] = a, out[1] = h;
         }},
        /* two exits each: the outer round in which the cap ends the inner loop goes on, and when its
         * own exit ends it, a fragment program's values are those of that round's top */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, c = 0.0; "
         "for (int i = 0; i < n; i++) { float b = gl_TexCoord[0].y; "
         "for (int j = 0; j < n; j++) { b = b * 0.5 + 0.25; if (b > a) break; } "
         "a += b * 0.25; c += 1.0; if (a > 1.0) break; } gl_FragColor = vec4(a, c, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float y, float out[2]) {
             unsigned top = 0;
             float c = 0.0f;
             for (int i = 0; ++top <= cap && i < n; i++) {
                 const float a0 = a, c0 = c;
                 float b = y;
                 for (int j = 0; ++top <= cap && j < n; j++) {
                     b = b * 0.5f + 0.25f;
                     if (b > a)
                         break;
                 }
                 a += b * 0.25f, c += 1.0f;
                 if (a > 1.0f) {
                     if (top > cap && capped_fragment)
                         a = a0, c = c0;
                     break;
                 }
             }
             out[0] = a, out[1] = c;
         }},
        /* uniform loops behind a per-pixel guard, whose values are registers */
        {"uniform int n; void main() { vec2 v = vec2(0.5, 0.75); if (gl_TexCoord[0].x > 0.0) { "
         "for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) { "
         "float a = v.x; v.x = v.y; v.y = a + 0.25; } } gl_FragColor = vec4(v, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float x, float, float out[2]) {
             unsigned top = 0;
             float a = 0.5f, b = 0.75f;
             for (int i = 0; x > 0.0f && ++top <= cap && i < n; i++)
                 for (int j = 0; ++top <= cap && j < n; j++) {
                     const float t = a;
                     a = b, b = t + 0.25f;
                 }
             out[0] = a, out[1] = b;
         }},
        /* a value each round computes anew, and one that every round computes alike */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h = 0.0, u = 0.0; "
         "for (int i = 0; i < n; i++) { h = a * 3.0; u = float(n) * 0.5; a = a * 0.5 + 0.25; } "
         "gl_FragColor = vec4(h, u + a, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             float h = 0.0f, u = 0.0f;
             for (int i = 0; ++top <= cap && i < n; i++)
                 h = a * 3.0f, u = (float)n * 0.5f, a = a * 0.5f + 0.25f;
             out[0] = h, out[1] = u + a;
         }},
        /* a vector chosen in a round, whose components are read behind the loop */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x; "
         "vec4 h = vec4(0.5, 0.75, 0.0, 1.0); int i = 0; "
         "do { a = a * 0.5 + 0.25; if (a > gl_TexCoord[0].y) h = vec4(1.0, 0.25, 0.0, 1.0); i++; } "
         "while (i < n); gl_FragColor = vec4(h.y, h.x + a, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             float x = 0.5f, y = 0.75f;
             for (int i = 0; ++top <= cap && (i < n || !i); i++) {
                 a = a * 0.5f + 0.25f;
                 if (a > b)
                     x = 1.0f, y = 0.25f;
             }
             out[0] = y, out[1] = x + a;
         }},
        /* what every round computes alike is read behind the loop too */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x; int i = 0; "
         "do { a = a * 0.5 + float(n) * 0.25; i++; } while (i < n); "
         "gl_FragColor = vec4(a, float(n) * 0.25, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             for (int i = 0; ++top <= cap && (i < n || !i); i++)
                 a = a * 0.5f + (float)n * 0.25f;
             out[0] = a, out[1] = (float)n * 0.25f;
         },
         VERTEX},
        /* Loops whose rounds no draw knows, and values that a round makes and does not hand on:
         * those of the last round that made them, or 0 where the cap let none do so. A loop that
         * pixels leave by themselves: */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h; "
         "for (;;) { h = a * 3.0; a = a * 0.5 + 0.25; if (h > float(n) * 0.25) break; } "
         "gl_FragColor = vec4(h, a, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             float h = 0.0f;
             while (++top <= cap) {
                 h = a * 3.0f, a = a * 0.5f + 0.25f;
                 if (h > (float)n * 0.25f)
                     break;
             }
             out[0] = h, out[1] = a;
         },
         SURE},
        /* a loop that they leave together, behind another one that may use the cap up; its value a
         * sum, one of two by an if, or a sign's change of one */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h, g, k = 1.0; "
         "for (int i = 0; i < n; i++) a = a * 0.5 + 0.25; "
         "for (;;) { h = a * 3.0; if (n > 3) g = -h; else { g = h + 1.0; a += 0.5; } a = a * 0.5; "
         "k *= 2.0; if (k > float(n)) break; } gl_FragColor = vec4(-h + a, g, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             float h = 0.0f, g = 0.0f, k = 1.0f;
             for (int i = 0; ++top <= cap && i < n; i++)
                 a = a * 0.5f + 0.25f;
             while (++top <= cap) {
                 h = a * 3.0f, g = n > 3 ? -h : h + 1.0f;
                 a = (n > 3 ? a : a + 0.5f) * 0.5f;
                 k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = -h + a, out[1] = g;
         },
         FRAGMENT},
        /* one loop in another: the inner one's value read in the outer one and behind both */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h, s = 0.0, k = 1.0; "
         "for (;;) { float j = 1.0; for (;;) { h = a * 3.0; a = a * 0.5 + 0.25; j *= 2.0; "
         "if (j > float(n)) break; } s += h; k *= 2.0; if (k > float(n)) break; } "
         "gl_FragColor = vec4(h, s, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             float h = 0.0f, s = 0.0f, k = 1.0f;
             while (++top <= cap) {
                 const float s0 = s;
                 float j = 1.0f;
                 while (++top <= cap) {
                     h = a * 3.0f, a = a * 0.5f + 0.25f, j *= 2.0f;
                     if (j > (float)n)
                         break;
                 }
                 s += h, k *= 2.0f;
                 if (k > (float)n) {
                     if (top > cap)
                         s = s0;
                     break;
                 }
             }
             out[0] = h, out[1] = s;
         },
         FRAGMENT},
        /* what the inner loop hands on, which is a value the outer one's rounds make */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, s, k = 1.0; "
         "for (;;) { float j = 1.0; s = a; for (;;) { s = s * 0.5 + 0.25; j *= 2.0; "
         "if (j > float(n)) break; } a = max(s * 3.0, -1.0); k *= 2.0; if (k > float(n)) break; } "
         "gl_FragColor = vec4(s, a, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float, float out[2]) {
             unsigned top = 0;
             float s = 0.0f, k = 1.0f;
             while (++top <= cap) {
                 const float a0 = a;
                 float j = 1.0f;
                 s = a;
                 while (++top <= cap) {
                     s = s * 0.5f + 0.25f, j *= 2.0f;
                     if (j > (float)n)
                         break;
                 }
                 a = std::fmax(s * 3.0f, -1.0f), k *= 2.0f;
                 if (k > (float)n) {
                     if (top > cap)
                         a = a0;
                     break;
                 }
             }
             out[0] = s, out[1] = a;
         },
         SURE},
        /* behind a per-pixel guard */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h = 0.5; "
         "if (gl_TexCoord[0].y > 0.5) { float k = 1.0; for (;;) { "
         "h = max(a * 3.0, -1.0); a = h * 0.25 + 0.25; k *= 2.0; if (k > float(n)) break; } h += 1.0; } "
         "gl_FragColor = vec4(h, a, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float y, float out[2]) {
             unsigned top = 0;
             float h = 0.5f, k = 1.0f;
             if (y > 0.5f) {
                 h = 0.0f;
                 while (++top <= cap) {
                     h = std::fmax(a * 3.0f, -1.0f), a = h * 0.25f + 0.25f, k *= 2.0f;
                     if (k > (float)n)
                         break;
                 }
                 h += 1.0f;
             }
             out[0] = h, out[1] = a;
         },
         SURE},
        /* the same, whose value is read behind the guard alone, where 0.5 stands for the others; and
         * one that a loop in another makes, beside a value that has one from before the loops */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h = 0.5; "
         "if (gl_TexCoord[0].y > 0.5) { float k = 1.0; for (;;) { "
         "h = max(a * 3.0, -1.0); a = h * 0.25 + 0.25; k *= 2.0; if (k > float(n)) break; } } "
         "gl_FragColor = vec4(h, a, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float y, float out[2]) {
             unsigned top = 0;
             float h = y > 0.5f ? 0.0f : 0.5f;
             for (float k = 1.0f; y > 0.5f && ++top <= cap;) {
                 h = std::fmax(a * 3.0f, -1.0f), a = h * 0.25f + 0.25f, k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = h, out[1] = a;
         },
         SURE},
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h = 0.5, g = 0.25; "
         "if (gl_TexCoord[0].y > 0.5) { float k = 1.0; g = a - 0.5; for (;;) { float j = 1.0; "
         "for (;;) { h = max(a * 3.0, -1.0); a = h * 0.25 + 0.25; if (a > 0.0) g = -a; j *= 2.0; "
         "if (j > float(n)) break; } k *= 2.0; if (k > float(n)) break; } } "
         "gl_FragColor = vec4(h, g, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float y, float out[2]) {
             unsigned top = 0;
             const bool in = y > 0.5f;
             float h = in ? 0.0f : 0.5f, g = in ? a - 0.5f : 0.25f;
             for (float k = 1.0f; in && ++top <= cap;) {
                 for (float j = 1.0f; ++top <= cap;) {
                     h = std::fmax(a * 3.0f, -1.0f), a = h * 0.25f + 0.25f, j *= 2.0f;
                     g = a > 0.0f ? -a : g;
                     if (j > (float)n)
                         break;
                 }
                 k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = h, out[1] = g;
         },
         FRAGMENT},
        /* one of the inner loop that only the outer one's rounds read, behind the inner */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, h, t = 0.5; "
         "if (gl_TexCoord[0].y > 0.5) { float k = 1.0; for (;;) { float j = 1.0; "
         "for (;;) { h = max(a * 3.0, -1.0); a = h * 0.25 + 0.25; j *= 2.0; if (j > float(n)) break; "
         "h = a + 1.0; if (j * k > 7.0) break; } "
         "t = h > 0.25 ? h : -a; k *= 2.0; if (k > float(n)) break; } } "
         "gl_FragColor = vec4(t, a, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float y, float out[2]) {
             unsigned top = 0;
             const bool in = y > 0.5f;
             float h = 0.0f, t = in ? 0.0f : 0.5f;
             for (float k = 1.0f; in && ++top <= cap;) {
                 for (float j = 1.0f; ++top <= cap;) {
                     h = std::fmax(a * 3.0f, -1.0f), a = h * 0.25f + 0.25f, j *= 2.0f;
                     if (j > (float)n)
                         break;
                     h = a + 1.0f;
                     if (j * k > 7.0f)
                         break;
                 }
                 t = h > 0.25f ? h : -a, k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = t, out[1] = a;
         },
         INNER},
        /* one that a round reads from its register behind other code: the cap ends the loop there */
        {"uniform int n; void main() { float a, h = gl_TexCoord[0].y, g = 0.25, t = h; "
         "if (gl_TexCoord[0].y > 0.6) { float k = 1.0; for (;;) { float j = 1.0; for (;;) { "
         "g = j > 3.0 ? -g : g; a = -t; t = max(g - 0.25, -g); j *= 2.0; if (j > float(n)) break; } "
         "h = max(a - 0.25, -h); k *= 2.0; if (k > float(n)) break; } } "
         "gl_FragColor = vec4(h, t, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float, float y, float out[2]) {
             unsigned top = 0;
             float a = 0.0f, h = y, g = 0.25f, t = y, last = y > 0.6f ? 0.0f : y;
             for (float k = 1.0f; y > 0.6f && ++top <= cap;) {
                 for (float j = 1.0f; ++top <= cap;) {
                     g = j > 3.0f ? -g : g, a = -t, j *= 2.0f;
                     last = t = std::fmax(g - 0.25f, -g);
                     if (j > (float)n)
                         break;
                 }
                 h = std::fmax(a - 0.25f, -h), k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = h, out[1] = last;
         },
         FRAGMENT},
        /* a register that no code behind its loop reads needs no 0: this program keeps nothing */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, b = gl_TexCoord[0].y; "
         "if (gl_TexCoord[0].y > 0.5) { float k = 1.0; for (;;) { float j = k; for (;;) { "
         "a = a * 0.5 + 0.25; j *= 2.0; if (j > float(n)) break; } k *= 2.0; "
         "if (k > float(n)) break; } } gl_FragColor = vec4(a, b, 0.0, 1.0); }\n",
         true,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             for (float k = 1.0f; b > 0.5f && ++top <= cap;) {
                 for (float j = k; ++top <= cap;) {
                     a = a * 0.5f + 0.25f, j *= 2.0f;
                     if (j > (float)n)
                         break;
                 }
                 k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = a, out[1] = b;
         }},
        /* a vector whose parts the rounds hand on */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, k = 1.0; vec4 r; "
         "r.yzw = gl_TexCoord[0].yzw; r.x = a; for (;;) { r = r * 0.5 + 0.25; k *= 2.0; if (k > float(n)) break; } "
         "gl_FragColor = r; }\n",
         false,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             for (float k = 1.0f; ++top <= cap;) {
                 a = a * 0.5f + 0.25f, b = b * 0.5f + 0.25f, k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = a, out[1] = b;
         },
         HANDED},
        /* a condition that only a branch behind the loop reads */
        {"uniform int n; void main() { float a = gl_TexCoord[0].x, b = gl_TexCoord[0].y, k = 1.0; "
         "bool late; for (;;) { a = a * 0.5 + 0.25; k *= 2.0; late = k > 3.0; "
         "if (k > float(n)) break; } if (late) { " TWELVE_STEPS "} "
         "gl_FragColor = vec4(a, b, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float b, float out[2]) {
             unsigned top = 0;
             bool late = false;
             for (float k = 1.0f; ++top <= cap;) {
                 a = a * 0.5f + 0.25f, k *= 2.0f, late = k > 3.0f;
                 if (k > (float)n)
                     break;
             }
             for (unsigned i = 0; late && i < 12; i++)
                 a = std::fmax(b - 0.25f, -a), b = std::fmax(a - 0.5f, -b);
             out[0] = a, out[1] = b;
         },
         SURE},
        /* uniforms past the registers, which the program reads from memory in the loop, the last one also
         * behind it */
        {"uniform int n; uniform mat4 t, u, v, w, c, d, e, f; void main() { float a = gl_TexCoord[0].x, "
         "s = gl_TexCoord[0].y, k = 1.0; for (;;) { " EACH_UNIFORM(
             "a") "k *= 2.0; "
                  "if (k > float(n)) break; } gl_FragColor = vec4(a, s + f[3].w, 0.0, 1.0); }\n",
         false,
         [](int n, unsigned cap, float a, float s, float out[2]) {
             unsigned top = 0;
             for (float k = 1.0f; ++top <= cap;) {
                 for (unsigned i = 0; i < 128; i++)
                     a = std::fmax(a - 0.25f, -a);
                 k *= 2.0f;
                 if (k > (float)n)
                     break;
             }
             out[0] = a, out[1] = cap ? s + 0.25f : s;
         },
         SURE},
    };
#undef TWELVE_STEPS
#undef EACH_UNIFORM
#undef EACH_OF
#undef EACH_COLUMN
    /* a loop of tops of its own ahead of the first one, whose number is above 0.5 on each way out */
    const auto behind = [](std::string f) {
        f.insert(f.find("for (;;)"),
                 "float past = 1.0; for (;;) { past *= 2.0; if (past > float(n)) break; } "
                 "a = past > 0.5 ? a : 9.0; ");
        return f;
    };
    for (unsigned way = 0; way < 2u * std::size(cases); way++) {
        const auto &k = cases[way / 2u];
        const bool second = way & 1u;
        if (second && k.stage < HANDED)
            continue;
        const std::string fragment = second ? behind(k.fragment) : k.fragment;
        const bool kept = k.stage == FRAGMENT || k.stage == INNER || (second && k.stage == SURE);
        capped_fragment = false;
        if (k.stage == BOTH || k.stage == VERTEX || (k.stage == HANDED && !second))
            capped_vertex(k.fragment, k.per_instance, k.run);
        if (k.stage == VERTEX)
            continue;
        capped_fragment = true;
        static struct sgx535_fs_nir ir;
        static struct sgx535_fs_program body;
        static Inputs in;
        static struct sgx535_sim sim;
        Textures textures;
        char directory[] = "/tmp/poulsback-fs-cap-XXXXXX";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, fragment.c_str(), ir, body);
        remove_pair(directory);
        uint32_t slot = 0;
        for (uint32_t c = 1; c < body.constant_count; c++)
            if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                slot = c;
        assert(slot && body.color_form == SGX535_FS_COLOR_FLOAT &&
               (bool)body.per_instance == k.per_instance);
        if (keeps(ir) != kept) {
            std::fprintf(stderr, "%s: keeps %d\n", fragment.c_str(), keeps(ir));
            assert(false);
        }
        std::vector<uint32_t> code(body.words, body.words + 2 * body.instruction_count);
        code.push_back(0);
        code.push_back(0xf8040140u);
        for (unsigned cap = k.stage >= HANDED && !second; cap <= 9; cap++)
            for (int n = 0; n <= 7; n++)
                for (int pixel = -8; pixel <= 8; pixel++) {
                    const unsigned tops = !second ? 0 : n < 2 ? 1 : n < 4 ? 2 : 3; /* PAST's loop */
                    /* one pixel in all lanes: per-pixel flow runs alone */
                    const float x = (float)pixel * 0.125f, y = 0.6875f - x * 0.5f,
                                limit = (float)cap;
                    float want[2];
                    std::memset(&in, 0, sizeof(in));
                    in.textures = &textures;
                    std::fill(std::begin(in.uniform), std::end(in.uniform), bits(0.25f));
                    in.uniform[0] = (uint32_t)n;
                    in.height = 64.0f, in.ysign = 1.0f;
                    for (auto &varying : in.varying)
                        varying[VARYING_SLOT_TEX0][0] = x, varying[VARYING_SLOT_TEX0][1] = y;
                    load(&sim, &ir, &body, in);
                    sim.sa[slot] = bits(limit);
                    for (auto &lane : sim.pixel)
                        std::fill(std::begin(lane.r), std::end(lane.r), bits(77.0f));
                    if (!sgx535_sim_run(&sim, code.data(), (uint32_t)code.size() / 2u)) {
                        std::fprintf(stderr, "%s: %s\n", fragment.c_str(), sim.error);
                        assert(false);
                    }
                    k.run(n, cap > tops ? cap - tops : 0, x, y, want);
                    for (unsigned c = 0; c < 2; c++)
                        if (operand(&sim, 0, body.color[c]) != want[c]) {
                            std::fprintf(stderr,
                                         "%s: cap %u, n %d, x %g, component %u: %g, want %g\n",
                                         fragment.c_str(), cap, n, (double)x, c,
                                         (double)operand(&sim, 0, body.color[c]), (double)want[c]);
                            assert(false);
                        }
                }
    }
}
/* Values kept for a loop that no round enters never cost a program its draw, nor memory that it does
 * not need without them: vectors that each round makes and the code behind the loop reads, and one
 * number of a branch. Every program computes the same as on the host, and as many are kept as the
 * program has room for. A first loop ahead of it (W) lets the second one keep any. */
static void check_kept_room()
{
    static const char *const vertex =
        "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n";
    static struct sgx535_fs_nir ir, bare;
    static struct sgx535_fs_program body, without;
    static struct sgx535_sim sim;
    static Inputs in;
    Textures textures;
    unsigned kept = 0, dropped = 0, refused = 0;
    const auto local = [](const struct sgx535_fs_program &p) {
        return std::any_of(p.constant + 1, p.constant + p.constant_count,
                           [](const auto &c) { return c.kind == SGX535_FS_CONSTANT_LOCAL; });
    };
    for (unsigned count = 1; count <= 17; count++) {
        std::string f = "uniform int n; void main() { vec4 x = gl_TexCoord[0]; float g, k = 1.0; "
                        "vec4 q = vec4(0.0)";
        char directory[] = "/tmp/poulsback-fs-kept-XXXXXX";
        for (unsigned i = 0; i < count; i++)
            f += ", h" + std::to_string(i);
        f += "; float w = 1.0; for (;;) { w *= 2.0; if (w > float(n)) break; } "
             "x = w > 0.5 ? x : x.yzwx; for (;;) { x = x.yzwx * 0.5 + 0.25; ";
        for (unsigned i = 0; i < count; i++)
            f += "h" + std::to_string(i) + (i & 1u ? " = -max(x, " : " = max(x.wzyx, ") +
                 std::to_string(i) + ".0 * 0.0625); ";
        f += "g = x.x; if (k > 3.0) { ";
        for (unsigned i = 0; i < 16; i++)
            f += "g = max(x.y - 0.25, -g); g = max(x.z - 0.5, -g); ";
        f += "} k *= 2.0; if (k > float(n)) break; } ";
        for (unsigned i = 0; i < count; i++)
            f += "q = max(q.yzwx - 0.125, h" + std::to_string(i) + "); ";
        f += "gl_FragColor = q + g; }\n";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, f.c_str(), ir, body);
        remove_pair(directory);
        /* the same program with nothing left out, which needs memory or is refused */
        bare = ir;
        for (uint32_t i = 0; i < bare.count; i++)
            if (bare.ir[i].op == SGX535_FS_LOAD || bare.ir[i].op == SGX535_FS_STORE)
                bare.ir[i].comp = 0;
        const bool whole =
                       sgx535_fs_compile(bare.ir, bare.count, &bare.key, &without) == SGX535_FS_OK,
                   same = whole && without.instruction_count == body.instruction_count &&
                          !std::memcmp(without.words, body.words, 8u * body.instruction_count);
        if (local(body) && count < 13) {
            std::fprintf(stderr, "%u kept vectors: memory\n", count);
            assert(false);
        }
        assert(same || !whole || local(without));
        kept += keeps(ir) && same, dropped += keeps(ir) && !same, refused += !keeps(ir);
        std::vector<uint32_t> code(body.words, body.words + 2 * body.instruction_count);
        code.push_back(0);
        code.push_back(0xf8040140u);
        for (int n = 0; n <= 5; n++) {
            float x[4] = {0.5f, -0.25f, 0.75f, 1.0f}, q[4] = {}, g;
            std::memset(&in, 0, sizeof(in));
            in.textures = &textures;
            in.uniform[0] = (uint32_t)n;
            in.height = 64.0f, in.ysign = 1.0f;
            for (auto &varying : in.varying)
                std::copy(x, x + 4, varying[VARYING_SLOT_TEX0]);
            load(&sim, &ir, &body, in);
            for (auto &lane : sim.pixel)
                std::fill(std::begin(lane.r), std::end(lane.r), bits(77.0f));
            if (!sgx535_sim_run(&sim, code.data(), (uint32_t)code.size() / 2u)) {
                std::fprintf(stderr, "%s: %s\n", f.c_str(), sim.error);
                assert(false);
            }
            for (float k = 2.0f;; k *= 2.0f) {
                const float y = x[0];
                for (unsigned c = 0; c < 4; c++)
                    x[c] = (c < 3 ? x[c + 1] : y) * 0.5f + 0.25f;
                g = x[0];
                for (unsigned i = 0; k > 6.0f && i < 16; i++)
                    g = std::fmax(x[1] - 0.25f, -g), g = std::fmax(x[2] - 0.5f, -g);
                if (k > (float)n)
                    break;
            }
            for (unsigned i = 0; i < count; i++) {
                const float y = q[0], least = (float)i * 0.0625f;
                for (unsigned c = 0; c < 4; c++)
                    q[c] = std::fmax((c < 3 ? q[c + 1] : y) - 0.125f,
                                     i & 1u ? -std::fmax(x[c], least) : std::fmax(x[3 - c], least));
            }
            for (unsigned c = 0; c < 4; c++)
                if (operand(&sim, 0, body.color[c]) != q[c] + g) {
                    std::fprintf(stderr, "%s: n %d, component %u: %g, want %g\n", f.c_str(), n, c,
                                 (double)operand(&sim, 0, body.color[c]), (double)(q[c] + g));
                    assert(false);
                }
        }
    }
    std::printf("KEPT_ROOM %u with the values, %u without, %u past the IR\n", kept, dropped,
                refused);
    assert(kept && dropped && refused);
}
/* The 0 of a register (keep_registers) does not cost a program its draw either: with every length up
 * to the one where it no longer fits the IR. */
static void check_kept_register_room()
{
    static const char *const vertex =
        "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n";
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    unsigned steps = 0;
    do {
        std::string f = "uniform int n; void main() { float a = gl_TexCoord[0].x, "
                        "b = gl_TexCoord[0].y, h = 0.5; ";
        for (unsigned i = 0; i < steps; i++)
            f += i & 1u ? "b = a + b; " : "a = a * b; ";
        f += "if (gl_TexCoord[0].y > 0.5) { float k = 1.0, w = 1.0; for (;;) { w *= 2.0; "
             "if (w > float(n)) break; } a = w > 0.5 ? a : b; for (;;) { h = max(a * 3.0, -1.0); "
             "a = h * 0.25 + 0.25; k *= 2.0; if (k > float(n)) break; } } "
             "gl_FragColor = vec4(h, a, b, 1.0); }\n";
        char directory[] = "/tmp/poulsback-fs-kept-XXXXXX";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, f.c_str(), ir, body);
        remove_pair(directory);
        assert(keeps(ir) || steps);
        steps += steps ? 1u : SGX535_FS_MAX_INSTRUCTIONS - ir.count - 8u;
    } while (keeps(ir));
    std::printf("KEPT_REGISTER_ROOM %u steps, IR %u\n", steps - 1u, ir.count);
}
/* The first loop keeps a value for a cap of 0 only where its reads could make a round too dear for a
 * draw to give it one (SGX535_LOOP_SURE_READS): each as many as its form may become, one where the
 * pixels leave by themselves. */
static void check_sure_reads()
{
    static const char *const vertex =
        "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n";
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    static const struct {
        const char *read;
        unsigned most; /* reads of the unit */
        bool per_pixel;
    } forms[] = {{"texture2D(s, x.xy)", 48, false},         {"texture2D(s, x.xy, 0.5)", 48, false},
                 {"texture2DLod(s, x.xy, 1.0)", 48, false}, {"texture3D(v, x.xyz)", 16, false},
                 {"textureCube(c, x.xyz)", 16, false},      {"shadow2D(d, x.xyz)", 16, false},
                 {"texture2DLod(s, x.xy, 1.0)", 1, true}};
    const auto kept = [](const std::string &rounds, bool per_pixel) {
        const std::string f =
            "#extension GL_ARB_shader_texture_lod : enable\n"
            "uniform int n; uniform sampler2D s; uniform sampler3D v; uniform samplerCube c; "
            "uniform sampler2DShadow d; void main() { vec4 x = gl_TexCoord[0]; float h, k = 1.0; "
            "for (;;) { " +
            rounds + "k *= 2.0; if (" + (per_pixel ? "h" : "k") +
            " > float(n)) break; } gl_FragColor = vec4(h, x.xyz); }\n";
        char directory[] = "/tmp/poulsback-fs-sure-XXXXXX";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, f.c_str(), ir, body);
        remove_pair(directory);
        assert((bool)body.per_instance == per_pixel);
        return keeps(ir);
    };
    for (const auto &form : forms)
        for (unsigned more = 0; more < 2; more++) {
            std::string rounds;
            for (unsigned i = 0; i < SGX535_LOOP_SURE_READS / form.most + more; i++)
                rounds += std::string("x = x.yzwx * 0.5 + ") + form.read + "; ";
            if (kept(rounds + "h = x.x * 3.0; ", form.per_pixel) != (bool)more) {
                std::fprintf(stderr, "%s, %u: keeps %d\n", form.read, more, !more);
                assert(false);
            }
        }
}
/* An AND of a varying's compare and a uniform's becomes a select by the first, in either order: the
 * draw supplies the other one's number, and the program keeps the difference and two moves. */
static void check_logic_of_uniforms()
{
    static const char *const vertex = "varying vec4 v; void main() { v = gl_MultiTexCoord0; "
                                      "gl_Position = gl_Vertex; }\n",
                             *const fragments[] = {
                                 "uniform vec4 a; varying vec4 v; void main() { gl_FragColor = "
                                 "vec4(a.x > 0.5 && v.x > a.y ? v.z : a.z, 0.0, 0.0, 1.0); }\n",
                                 "uniform vec4 a; varying vec4 v; void main() { gl_FragColor = "
                                 "vec4(v.x > a.y && a.x > 0.5 ? v.z : a.z, 0.0, 0.0, 1.0); }\n"};
    for (const char *fragment : fragments) {
        static struct sgx535_fs_nir ir;
        static struct sgx535_fs_program body;
        char directory[] = "/tmp/poulsback-fs-logic-XXXXXX";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, fragment, ir, body);
        remove_pair(directory);
        struct sgx535_fs_key key = ir.key;
        key.compute = 1;
        assert(sgx535_fs_compile(ir.ir, ir.count, &key, &body) == SGX535_FS_OK);
        assert(body.work.steps == 1 && body.instruction_count == 3);
    }
}
static void check_loop_trips()
{
    static const char *const vertex = "void main() { gl_Position = gl_Vertex; }\n";
    /* the bodies GLSL runs for the uniforms A and B, the tops its loops pass, and how many of these
     * come behind the last body */
    using Want = double (*)(double a, double b);
    static const struct {
        const char *fragment;
        bool known, integer;
        unsigned loops;
        Want want, tops, idle;
        bool looser = false; /* the known bound may be above the loop's own */
    } cases[] = {
        {"uniform int u; uniform int v; void main() { float acc = 0.0; int i = 0; "
         "for (;;) { i++; if (i >= u) break; acc += 1.0; } "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double) { return a > 1 ? a - 1 : 0.0; },
         [](double a, double) { return a > 1 ? a : 1.0; }, [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < min(u, 25); i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double) { return std::fmin(a, 25.0); },
         [](double a, double) { return std::fmin(a, 25.0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0, end = 0.0; "
         "for (int i = 0;; i++) { if (i >= u) { end = acc * 0.5; break; } acc += 1.0; } "
         "gl_FragColor = vec4(acc, end, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double) { return a; }, [](double a, double) { return a + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < u && i < v; i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double b) { return std::fmin(a, b); },
         [](double a, double b) { return std::fmin(a, b) + 1; }, [](double, double) { return 1.0; },
         true},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < u + v; i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double b) { return a + b; },
         [](double a, double b) { return a + b + 1; }, [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < max(u, 25); i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double) { return std::fmax(a, 25.0); },
         [](double a, double) { return std::fmax(a, 25.0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 40; i > min(u, v); i--) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double b) { return 40 - std::fmin(a, b); },
         [](double a, double b) { return 41 - std::fmin(a, b); },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0, x = 1.0; "
         "for (int i = 0;; i++) { if (i >= u && x > 3.0) break; x *= 2.0; acc += 1.0; } "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, true, 1, [](double a, double) { return std::fmax(a, 2.0); },
         [](double a, double) { return std::fmax(a, 2.0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < u; i++) acc += 1.0; gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double) { return a > 0 ? a : 0.0; },
         [](double a, double) { return (a > 0 ? a : 0.0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform float u; uniform float v; void main() { float acc = 0.0; "
         "for (float i = 1.0; i < u; i += 2.0) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, false, 1, [](double a, double) { return a > 1.0 ? std::ceil((a - 1.0) / 2.0) : 0; },
         [](double a, double) { return (a > 1.0 ? std::ceil((a - 1.0) / 2.0) : 0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < 300; i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         /* its first round is certain: NIR puts the test behind the body */
         true, true, 1, [](double, double) { return 300.0; }, [](double, double) { return 300.0; },
         [](double, double) { return 0.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < u; i++) { acc += 1000.0; for (int j = 0; j < v; j++) acc += 1.0; } "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 2,
         [](double a, double b) { return a > 0 ? a * (1000.0 + (b > 0 ? b : 0.0)) : 0.0; },
         [](double a, double b) { return a > 0 ? a + 1 + a * ((b > 0 ? b : 0.0) + 1) : 1.0; },
         [](double a, double) { return a > 0 ? 2.0 : 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < u; i++) acc += 1.0; for (int j = 10; j > v; j--) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 2,
         [](double a, double b) { return (a > 0 ? a : 0.0) + (b < 10 ? 10 - b : 0.0); },
         [](double a, double b) { return (a > 0 ? a : 0.0) + (b < 10 ? 10 - b : 0.0) + 2; },
         [](double, double b) { return b < 10 ? 1.0 : 2.0; }},
        {"uniform float u; uniform float v; void main() { float acc = 0.0; float x = 1.0; "
         "while (x < u) { x *= 2.0; acc += 1.0; } gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, false, 1,
         [](double a, double) {
             double n = 0;
             for (double x = 1.0; x < a; x *= 2.0)
                 n++;
             return n;
         },
         [](double a, double) {
             double n = 1;
             for (double x = 1.0; x < a; x *= 2.0)
                 n++;
             return n;
         },
         [](double, double) { return 1.0; }},
        /* the limit is a vector's second component */
        {"uniform vec2 u; void main() { float acc = 0.0; "
         "for (float i = 0.0; i < u.y; i += 1.0) acc += 1.0; "
         "gl_FragColor = vec4(acc, u.x, 0.0, 1.0); }\n",
         true, false, 1, [](double, double b) { return b; }, [](double, double b) { return b + 1; },
         [](double, double) { return 1.0; }},
        /* a blur's count from its width, and other sums that the shader makes */
        {"uniform float u; uniform float v; void main() { float acc = 0.0; "
         "int n = int(ceil(1.5 * u)) * 2; for (int i = 1; i < n; i += 2) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, false, 1, [](double a, double) { return std::ceil(1.5 * a); },
         [](double a, double) { return std::ceil(1.5 * a) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform float u; uniform float v; void main() { float acc = 0.0; "
         "for (int i = 0; i < int(u * 0.375 + v); i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, false, 1, [](double a, double b) { return std::floor(a * 0.375 + b); },
         [](double a, double b) { return std::floor(a * 0.375 + b) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "int n = v > 10 ? 2 * u : u - v; for (int i = n; i > 0; i -= 1) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, true, 1, [](double a, double b) { return std::fmax(b > 10 ? 2 * a : a - b, 0.0); },
         [](double a, double b) { return std::fmax(b > 10 ? 2 * a : a - b, 0.0) + 1; },
         [](double, double) { return 1.0; }},
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "int n = v > 10 ? 2 * u : u - v; for (int i = 0; i < n; i++) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         true, true, 1, [](double a, double b) { return std::fmax(b > 10 ? 2 * a : a - b, 0.0); },
         [](double a, double b) { return std::fmax(b > 10 ? 2 * a : a - b, 0.0) + 1; },
         [](double, double) { return 1.0; }},
        /* how the USSE rounds an exponential is not known */
        {"uniform float u; uniform float v; void main() { float acc = 0.0; "
         "for (float i = 0.0; i < exp2(u * 0.0625); i += 1.0) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, false, 1, [](double a, double) { return std::ceil(std::exp2(a * 0.0625)); },
         [](double a, double) { return std::ceil(std::exp2(a * 0.0625)) + 1; },
         [](double, double) { return 1.0; }},
        /* a constant past 2^23 is none that a known bound counts with */
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = -9000000; i < u; i += 9000000) acc += 1.0; "
         "gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, true, 1, [](double a, double) { return a > 0 ? 2.0 : 1.0; },
         [](double a, double) { return a > 0 ? 3.0 : 2.0; }, [](double, double) { return 1.0; }},
        /* 16^12 rounds in a branch that is not taken, beside a loop that runs: only the witness
         * tells whether one was cut */
        {"uniform int u; uniform int v; void main() { float acc = 0.0; "
         "for (int i = 0; i < v; i++) acc += 1.0; if (u > 1000) "
         "for (int a = 0; a < 16; a++) for (int b = 0; b < 16; b++) "
         "for (int c = 0; c < 16; c++) for (int d = 0; d < 16; d++) "
         "for (int e = 0; e < 16; e++) for (int f = 0; f < 16; f++) "
         "for (int g = 0; g < 16; g++) for (int h = 0; h < 16; h++) "
         "for (int j = 0; j < 16; j++) for (int k = 0; k < 16; k++) "
         "for (int l = 0; l < 16; l++) for (int m = 0; m < 16; m++) "
         "acc = exp2(acc); gl_FragColor = vec4(acc, 0.0, 0.0, 1.0); }\n",
         false, true, 11, [](double, double b) { return b; },
         [](double, double b) { return b + 1; }, [](double, double) { return 1.0; }},
    };
    static const uint64_t draws[] = {4u, 1024u * 600u, 1280u * 800u, 4096u * 4096u};
    static const int values[] = {0, 1, 2, 5, 13, 20, 21, 22, 23, 28, 29, 30, 31, 63, 64, 65, 120};
    for (const auto &k : cases) {
        static struct sgx535_fs_nir ir;
        static struct sgx535_fs_program body;
        Textures textures;
        char directory[] = "/tmp/poulsback-fs-trips-XXXXXX";
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, k.fragment, ir, body);
        remove_pair(directory);
        uint32_t loop = 0;
        for (uint32_t c = 1; c < body.constant_count; c++)
            if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                loop = body.constant[c].value & 0xffffu;
        assert(loop && body.color_form == SGX535_FS_COLOR_FLOAT && !body.per_instance);
        if (ir.trips.known != k.known || ir.trips.count != k.loops) {
            std::fprintf(stderr, "%s: trips known %d count %u\n", k.fragment, ir.trips.known,
                         ir.trips.count);
            assert(false);
        }
        for (uint64_t pixels : draws)
            for (int a : values)
                for (int b : {0, 3, 30}) {
                    uint32_t uniform[2];
                    const float fa = (float)a, fb = (float)b;
                    if (k.integer)
                        uniform[0] = (uint32_t)a, uniform[1] = (uint32_t)b;
                    else
                        std::memcpy(&uniform[0], &fa, 4), std::memcpy(&uniform[1], &fb, 4);
                    const uint32_t cap = sgx535_loop_cap(pixels, loop);
                    const double want = k.want(a, b);
                    const float got = loop_bodies(ir, body, textures, uniform, pixels);
                    const double bound = (double)sgx535_loop_tops(&ir.trips, uniform, 2);
                    const bool reported = ir.trips.known && bound > cap;
                    /* The known bound reports before the draw, the witness after it: whenever the
                     * cap ends a loop. Behind the last body that costs nothing here, where each
                     * loop's first statement ends it; a cap of 0 (N' K past the budget) runs no
                     * body. */
                    const double tops = k.tops(a, b);
                    const bool cut = tops > cap;
                    if ((k.known ? bound < tops || (!k.looser && bound != tops) || witness_word
                                 : cut != (witness_word != 0)) ||
                        (got == want) != (!want || tops <= cap + k.idle(a, b)) ||
                        (!cap && got != 0.0f)) {
                        std::fprintf(stderr,
                                     "%s: u %d v %d, %llu pixels, K %u, cap %u: ran %g of %g, "
                                     "bound %g, witness %08x\n",
                                     k.fragment, a, b, (unsigned long long)pixels, loop, cap,
                                     (double)got, want, bound, witness_word);
                        for (uint32_t w = 0; w < body.instruction_count; w++) {
                            char text[160];
                            if (!sgx535_sim_text(body.words[2 * w], body.words[2 * w + 1], text,
                                                 sizeof(text)))
                                std::snprintf(text, sizeof(text), "?");
                            std::fprintf(stderr, "%3u %s\n", w, text);
                        }
                        assert(false);
                    }
                    if (std::strstr(k.fragment, "i < u; i++) acc += 1.0; gl_") &&
                        pixels == 1024u * 600u && a == 64 && !b)
                        std::printf("LOOP_TRUNCATE for (i < u) acc += 1, u 64 at 1024 x 600: K %u, "
                                    "cap %u, %g bodies, reported %d\n",
                                    loop, cap, (double)got, reported);
                }
    }
}

/* Each loop's bound in the IR, by which its price counts, also of one in another; and whether the
 * adapter takes a pixel to leave its loops early: on a value the rounds compute from one another,
 * not on the counter and what is fetched or calculated by it. */
static void check_loop_exits()
{
    static const char *const vertex = "varying vec4 v; varying vec4 w;\n"
                                      "void main() { gl_Position = gl_Vertex; v = gl_Vertex; "
                                      "w = gl_Vertex.wzyx; }\n";
    static const struct {
        const char *body;
        uint16_t bounds[2]; /* 0: none */
        unsigned loops;
        bool early;
    } cases[] = {
        {"for (int i = 0; i < 18; i++) { if (a > 4.0) break; for (int j = 0; j < 20; j++) { "
         "if (a > w.x) break; a = a * a + v.y; } a += v.z; }",
         {18, 20},
         2,
         true},
        {"for (int i = 0; i < 19; i++) { if (float(i) > v.x * 9.0) break; "
         "for (int j = 0; j < 21; j++) { if (float(j) > w.x * 9.0) break; a = a * a + v.y; } }",
         {19, 21},
         2,
         false},
        /* The inner loop is left by its counter, the outer one on what that computed. Mesa moves the
         * outer one's compare behind its body, so 19 rounds go back to the top 18 times. */
        {"for (int i = 0; i < 19; i++) { float b = v.y; for (int j = 0; j < 21; j++) { "
         "if (float(j) > w.x * 9.0) break; b = b * b + v.y; } if (b > 4.0) break; a += b; }",
         {18, 21},
         2,
         true},
        {"for (int i = 0; i < n; i++) { if (v.x < table[i]) break; a = a * a + v.y; }",
         {0},
         1,
         false},
        {"for (int i = 0; i < n; i++) { if (a > 4.0) break; a = a * a + v.y; }", {0}, 1, true},
        /* a second counter, whose step is the pixel's own */
        {"float x = v.x; for (int i = 0; i < n; i++) { if (x * 2.0 > w.x) break; x += v.y; "
         "a = a * a + x; }",
         {0},
         1,
         false},
        /* its step is computed */
        {"float x = v.x; for (int i = 0; i < n; i++) { if (x * 2.0 > w.x) break; x += a; "
         "a = a * a + x; }",
         {0},
         1,
         true},
        /* counters whose step every round loads or calculates alike, or takes twice */
        {"float x = v.x; for (int i = 0; i < n; i++) { if (x > w.x) break; x += st; a = a * a "
         "+ v.y; }",
         {0},
         1,
         false},
        {"float x = v.x; for (int i = 0; i < n; i++) { if (x > w.x) break; x += st * v.w; a = "
         "a * a + v.y; }",
         {0},
         1,
         false},
        {"float x = v.x; for (int i = 0; i < n; i++) { x += st; if (x > w.x) break; a = a * a "
         "+ v.y; x += v.y; }",
         {0},
         1,
         false},
        {"vec2 p = v.xy; for (int i = 0; i < n; i++) { if (p.x > w.x) break; p += table[3]; a "
         "= a * a + p.y; }",
         {0},
         1,
         false},
        /* multiplied by one */
        {"float f = v.x; for (int i = 0; i < n; i++) { if (f > w.x) break; f *= 2.0; a = a * a "
         "+ v.y * f; }",
         {0},
         1,
         false},
        {"float f = 1.0; for (int i = 0; i < n; i++) { if (f < 0.02) break; f *= v.y; a = a * "
         "a + f; }",
         {0},
         1,
         false},
        /* a step made of the value itself, and a sum of a table's elements, are computed */
        {"float f = v.x; for (int i = 0; i < n; i++) { if (f > w.x) break; f += f * f * st; a = a "
         "* a + f; }",
         {0},
         1,
         true},
        {"float f = w.x; for (int i = 0; i < n; i++) { f -= table[i]; if (f < 0.0) break; a = "
         "a * a + f; }",
         {0},
         1,
         true},
        /* chosen by the counter, and by what the rounds compute */
        {"for (int i = 0; i < n; i++) { float t = v.x; if (i > 3) { t = w.x; a += exp2(a); } "
         "if (t < table[i]) break; a = a * a + v.y; }",
         {0},
         1,
         false},
        {"for (int i = 0; i < n; i++) { float t = v.x; if (a > 3.0) { t = w.x; a += exp2(a); } "
         "if (t < table[i]) break; a = a * a + v.y; }",
         {0},
         1,
         true},
        {"for (int i = 0; i < n; i++) { if (texture2DLod(s, v.xy * float(i), 0.0).x > w.x) break; "
         "a = a * a + v.y; }",
         {0},
         1,
         true},
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-exits-XXXXXX";
    assert(mkdtemp(directory));
    for (const auto &k : cases) {
        const std::string fragment =
            std::string("#extension GL_ARB_shader_texture_lod : enable\n"
                        "uniform int n; uniform float st, table[40]; uniform sampler2D s;\n"
                        "varying vec4 v; varying vec4 w;\nvoid main() { float a = v.z; ") +
            k.body + " gl_FragColor = vec4(a); }\n";
        compile_pair(directory, 120, vertex, fragment.c_str(), ir, body);
        unsigned loops = 0;
        bool same = ir.leaves_early == k.early;
        std::string found;
        for (uint32_t i = 0; i < ir.count; i++)
            if (ir.ir[i].op == SGX535_FS_LOOP) {
                same &= loops < k.loops && ir.ir[i].index == k.bounds[loops];
                loops++;
                found += " " + std::to_string(ir.ir[i].index);
            }
        if (!same || loops != k.loops) {
            std::fprintf(stderr, "%s: bounds%s, leaves early %d\n", k.body, found.c_str(),
                         ir.leaves_early);
            assert(false);
        }
    }
    remove_pair(directory);
}

/* The vertex adapter's loops alike: a loop with a uniform bound is known (n + 1 tops for n rounds),
 * one with a constant or the lesser of both, too; a doubling one is not, nor nested constant
 * rounds that no draw could run. */
static void check_vertex_loop_trips()
{
    static gl_context context;
    static struct sgx535_vertex_nir_program vp;
    static const char *const fragment =
        "varying float a; void main() { gl_FragColor = vec4(a); }\n";
#define LIMITED(loop)                                                                              \
    "uniform int n; varying float a; void main() { float acc = 0.0, m = float(n); "                \
    "for (" loop ") acc += 1.0; a = acc; gl_Position = gl_Vertex; }\n"
    static const struct {
        const char *vertex;
        uint64_t tops; /* for n = 10; 0: not known */
        unsigned loops = 1;
    } cases[] = {
        {"uniform int n; varying float a; void main() { float acc = 0.0; "
         "for (int i = 0; i < n; i++) acc += gl_Vertex.x; a = acc; gl_Position = gl_Vertex; }\n",
         11},
        /* its first round is certain: the test stands behind the step's store */
        {"uniform int n; varying float a; void main() { float acc = 0.0; "
         "for (int i = 0; i < 300; i++) acc += gl_Vertex.x; a = acc; gl_Position = gl_Vertex; }\n",
         300},
        {"uniform int n; varying float a; void main() { float acc = 0.0; "
         "for (int i = 0; i < min(n, 7); i++) acc += gl_Vertex.x; a = acc; "
         "gl_Position = gl_Vertex; }\n",
         8},
        {"uniform int n; varying float a; void main() { float acc = 0.0; "
         "for (int i = 0; i < int(ceil(float(n) * 0.75)) * 2; i += 2) acc += gl_Vertex.x; a = acc; "
         "gl_Position = gl_Vertex; }\n",
         9},
        {"uniform float n; varying float a; void main() { float x = 1.0; "
         "while (x < n) x *= 2.0; a = x * gl_Vertex.y; gl_Position = gl_Vertex; }\n",
         0},
        {LIMITED("float i = 0.0; i < float(int(m * 0.25)); i += 1.0"), 3},
        {LIMITED("float i = 0.0; i > float(int(m * -0.25)); i -= 1.0"), 3},
        /* the USSE may take a denormal limit for the zero that the last round has */
        {LIMITED("float i = 300.0; i >= 1e-40; i -= 1.0"), 301},
        {LIMITED("float i = -300.0; i <= -1e-40; i += 1.0"), 301},
        /* limits with a value that no uniform bounds, whose end that counts is open or not */
        {LIMITED("float i = 0.0; i < min(m, gl_Vertex.x); i += 1.0"), 11},
        {LIMITED("float i = 0.0; i < max(m, gl_Vertex.x); i += 1.0"), 0},
        {LIMITED("float i = 40.0; i > max(m, gl_Vertex.x); i -= 1.0"), 31},
        {LIMITED("float i = 40.0; i > min(m, gl_Vertex.x); i -= 1.0"), 0},
        {LIMITED("float i = 0.0; i < m - max(gl_Vertex.x, 3.5); i += 1.0"), 8},
        {LIMITED("float i = 0.0; i < m - min(gl_Vertex.x, 3.5); i += 1.0"), 0},
        {LIMITED("float i = 0.0; i < min(m, gl_Vertex.x) * gl_Vertex.y; i += 1.0"), 0},
        {LIMITED("float i = 0.0; i < min(m, gl_Vertex.x) * 0.3; i += 1.0"), 0},
        {LIMITED("float i = 0.0; i < (gl_Vertex.x > 2.0 ? 20.0 : m); i += 1.0"), 21},
        {LIMITED("float i = 0.0; i < (gl_Vertex.x > 2.0 ? gl_Vertex.y : m); i += 1.0"), 0},
        {LIMITED("float i = 0.0; i < m + gl_Vertex.x; i += 1.0"), 0},
        /* its counter passes 2^23: endless, and reported as cut */
        {"varying float a; void main() { float acc = 0.0; "
         "for (int i = 0; i < 10000000; i++) acc += gl_Vertex.x; a = acc; "
         "gl_Position = gl_Vertex; }\n",
         SGX535_LOOP_ENDLESS},
        {"varying float a; void main() { float acc = 0.1; if (gl_Vertex.x > 2.0) "
         "for (int a = 0; a < 16; a++) for (int b = 0; b < 16; b++) "
         "for (int c = 0; c < 16; c++) for (int d = 0; d < 16; d++) "
         "for (int e = 0; e < 16; e++) for (int f = 0; f < 16; f++) "
         "for (int g = 0; g < 16; g++) for (int h = 0; h < 16; h++) "
         "for (int j = 0; j < 16; j++) for (int k = 0; k < 16; k++) "
         "for (int l = 0; l < 16; l++) for (int m = 0; m < 16; m++) "
         "acc = exp2(acc); a = acc; gl_Position = gl_Vertex; }\n",
         0, 12}};
#undef LIMITED
    for (const auto &k : cases) {
        char directory[] = "/tmp/poulsback-vs-trips-XXXXXX";
        assert(mkdtemp(directory));
        std::string files[2] = {std::string(directory) + "/pair.vert",
                                std::string(directory) + "/pair.frag"};
        const char *const sources[2] = {k.vertex, fragment};
        for (unsigned i = 0; i < 2; i++) {
            FILE *f = std::fopen(files[i].c_str(), "w");
            bool written = f && std::fputs(sources[i], f) >= 0;
            written = f && !std::fclose(f) && written;
            assert(written);
        }
        char *const names[2] = {&files[0][0], &files[1][0]};
        Textures textures;
        std::string why;
        want_vertex = true;
        vertex_stage = nullptr;
        nir_shader *nir = fragment_nir(&context, 120, names, textures, why);
        want_vertex = false;
        remove_pair(directory);
        assert(nir && vertex_stage);
        std::memset(&vp, 0, sizeof(vp));
        const bool compiled =
            sgx535_nir_vertex_ir(SGX_USE_SGX535, vertex_stage, &vp) == SGX535_VERTEX_OK;
        const uint32_t ten = 10;
        if (!compiled || vp.trips.count != k.loops || vp.trips.known != !!k.tops ||
            (k.tops && sgx535_loop_tops(&vp.trips, &ten, 1) != k.tops)) {
            std::fprintf(stderr, "vertex trips: %s: compiled %d, count %u, known %d\n", k.vertex,
                         compiled, vp.trips.count, vp.trips.known);
            assert(false);
        }
    }
}

/* A samplerExternalOES read compiles as the sampler2D one (GLSL_SAMPLER_DIM_EXTERNAL is 2D: the
 * texture behind an RGB EGLImage is a PIPE_TEXTURE_2D): the same IR, key and words, byte for
 * byte, for the extension's plain and projective reads and beside a sampler2D of another unit. */
static void check_external_sampler_is_2d()
{
    static const char *const vertex =
        "#version 100\nattribute vec4 p;\nvarying vec4 t;\n"
        "void main()\n{\n    gl_Position = p;\n    t = p.yxwz * 0.5;\n}\n";
    static const char *const fragments[] = {
        "uniform SAMPLER s;\n"
        "void main()\n{\n    gl_FragColor = texture2D(s, t.xy);\n}\n",
        "uniform SAMPLER s;\n"
        "void main()\n{\n    gl_FragColor = texture2DProj(s, t.xyz) + texture2DProj(s, t);\n}\n",
        "uniform sampler2D a;\nuniform SAMPLER s;\n"
        "void main()\n{\n    gl_FragColor = texture2D(a, t.zw) * texture2D(s, t.xy);\n}\n",
    };
    static struct sgx535_fs_nir ir[2];
    static struct sgx535_fs_program body[2];
    char directory[] = "/tmp/poulsback-fs-external-XXXXXX";
    assert(mkdtemp(directory));
    for (const char *fragment : fragments) {
        for (unsigned k = 0; k < 2; k++) {
            std::string source = std::string("#version 100\n"
                                             "#extension GL_OES_EGL_image_external : require\n"
                                             "precision mediump float;\nvarying vec4 t;\n") +
                                 fragment;
            source.replace(source.find("SAMPLER"), 7, k ? "samplerExternalOES" : "sampler2D");
            std::memset(&ir[k], 0, sizeof(ir[k]));
            std::memset(&body[k], 0, sizeof(body[k]));
            compile_pair(directory, 100, vertex, source.c_str(), ir[k], body[k]);
        }
        assert(ir[0].count && ir[0].sampler_mask);
        assert(!std::memcmp(&ir[0], &ir[1], sizeof(ir[0])));
        assert(!std::memcmp(&body[0], &body[1], sizeof(body[0])));
    }
    remove_pair(directory);
}

/* The one spill plan of both stages (sgx535_spill.h). Each case
 * is a GLSL pair whose uniform dwords overflow SA, compiled by the adapter of each stage:
 *  - fragment, a loop bound by u[15].w beside 64 float uniform dwords and as many distinct
 *    literals (fract chain) as leave the other SA words no room for the epilogue's: the counting
 *    attempt fetches every uniform, the loop's bound included, so the program is refused by
 *    name (it was the counting attempt's); without the loop the same layout is admitted;
 *  - vertex, a loop bound by table[127].x, read once beside 140 dwords read more: the bound
 *    stays an SA register ahead of the dwords read most, so the program is admitted;
 *  - vertex, two float uniforms beside 122 distinct literals: SA fits exactly with both
 *    uniforms read from the copy (budget 0), so the program is admitted.
 * The literal counts place each layout on its edge: a change in what takes SA words moves them. */
/* Varying packing: with the GLSL linker's packing off (the screen's 8 indirections), sets
 * that GLSL ES 1.00's packing rules fit in 8 vec4 rows (Appendix A §7: they must link) and GL
 * 2.1's 32 varying floats still link: nir_opt_varyings compacts them before the input limit,
 * a varying array indexed in the fragment stage (and written so in the vertex stage) included.
 * Both stages' adapters and the fragment backend take every set. The values are sines, so no
 * varying moves into the fragment stage. */
static void check_packable_varyings()
{
    static const struct {
        unsigned version;
        const char *types[3];
        unsigned counts[3];
    } sets[] = {
        {100, {"vec3", "float"}, {8, 8}},    {100, {"vec2"}, {16}},
        {100, {"mat2", "vec4"}, {4, 4}},     {120, {"float"}, {32}},
        {120, {"float[8]", "vec3"}, {1, 8}}, {120, {"vec2[8]", "vec2"}, {1, 8}},
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    static struct sgx535_vertex_nir_program vp;
    char directory[] = "/tmp/poulsback-fs-pack-XXXXXX";
    assert(mkdtemp(directory));
    for (const auto &set : sets) {
        const std::string head =
            set.version == 100 ? "#version 100\nprecision mediump float;\n" : "#version 120\n";
        std::string decls, writes, reads;
        unsigned n = 0;
        /* a distinct sine per component (equal or constant ones would merge), and a read of every
         * component */
        auto value = [](const std::string &base, unsigned k) {
            const std::string at = " * " + std::to_string(k + 1) + ".37)";
            return base == "mat2"    ? "mat2(sin(p" + at + ")"
                   : base == "float" ? "sin(p.x" + at
                                     : "sin(p." + std::string("xyzw").substr(0, base[3] - '0') + at;
        };
        auto use = [](const std::string &base, const std::string &x) {
            return base == "float"  ? x + " * " + x
                   : base == "mat2" ? "dot(" + x + "[0], " + x + "[1])"
                                    : "dot(" + x + ", " + x + ")";
        };
        for (unsigned t = 0; t < 3 && set.types[t]; t++)
            for (unsigned k = 0; k < set.counts[t]; k++, n++) {
                const std::string type = set.types[t], name = "v" + std::to_string(n);
                const size_t array = type.find('[');
                const std::string base = type.substr(0, array);
                decls += "varying " + type.substr(0, array) + " " + name +
                         (array == std::string::npos ? "" : type.substr(array)) + ";\n";
                if (array == std::string::npos) {
                    writes += "    " + name + " = " + value(base, n) + ";\n";
                    reads += "    s += vec4(" + use(base, name) + ");\n";
                    continue;
                }
                for (unsigned e = 0; e < 8; e++)
                    writes += "    " + name + "[" + std::to_string(e) +
                              "] = " + value(base, 40 + e) + ";\n";
                writes += "    " + name + "[j] = " + value(base, 50) + ";\n";
                reads +=
                    "    s += vec4(" + use(base, name + "[int(mod(gl_FragCoord.x, 8.0))]") + ");\n";
            }
        const std::string vertex = head + "attribute vec4 p;\nuniform int j;\n" + decls +
                                   "void main()\n{\n    gl_Position = p;\n" + writes + "}\n",
                          fragment = head + decls + "void main()\n{\n    vec4 s = vec4(0.0);\n" +
                                     reads + "    gl_FragColor = s;\n}\n";
        screen_varying_limits = want_vertex = true;
        vertex_stage = nullptr;
        compile_pair(directory, set.version, vertex.c_str(), fragment.c_str(), ir, body);
        screen_varying_limits = want_vertex = false;
        std::memset(&vp, 0, sizeof(vp));
        assert(vertex_stage &&
               sgx535_nir_vertex_ir(SGX_USE_SGX535, vertex_stage, &vp) == SGX535_VERTEX_OK);
    }
    remove_pair(directory);
}

/* A colour declared behind shorter varyings stays one varying (varying-whole-vec4.patch), which its
 * byte form needs, and the program takes no more slots than its components fill. */
static void check_whole_colour()
{
    static const struct {
        const char *a, *b;
        unsigned slots;
    } shorter[] = {{"vec2", "float", 2}, {"vec3", "vec2", 3}};
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-whole-XXXXXX";
    assert(mkdtemp(directory));
    for (const auto &c : shorter) {
        const std::string a = c.a, b = c.b,
                          head = "#version 120\nvarying " + a + " a;\nvarying " + b +
                                 " b;\nvarying vec4 colour;\n",
                          vertex = head +
                                   "attribute vec4 p, c;\nvoid main()\n{\n"
                                   "    gl_Position = p;\n    a = sin(" +
                                   a + "(p));\n    b = cos(" + b + "(p));\n    colour = c;\n}\n",
                          fragment = head +
                                     "uniform sampler2D t;\nvoid main()\n{\n    gl_FragColor = "
                                     "texture2D(t, a.xy * dot(b, b) + dot(a, a)) * colour;\n}\n";
        screen_varying_limits = true;
        compile_pair(directory, 120, vertex.c_str(), fragment.c_str(), ir, body);
        screen_varying_limits = false;
        unsigned slots = 0;
        for (const auto &v : ir.key.varying)
            slots += v.components != 0;
        assert(slots == c.slots);
        ir.key.unorm = sgx535_fs_color_varyings(ir.ir, ir.count);
        assert(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &body) == SGX535_FS_OK &&
               body.color_form != SGX535_FS_COLOR_FLOAT);
    }
    /* Ten slots, the last of them read in part: with the vec4s first there would be eleven. */
    std::string head = "#version 120\nvarying vec2 v;\n", writes, reads;
    for (unsigned i = 0; i < 7; i++) {
        const std::string n = std::to_string(i);
        head += "varying vec4 w" + n + ";\n";
        writes += "    w" + n + " = sin(p * " + n + ".37);\n";
        reads += i < 6 ? " + w" + n : " + w6.xyxy";
    }
    const std::string vertex = head +
                               "attribute vec4 p;\nvoid main()\n{\n    gl_Position = p;\n"
                               "    gl_FrontColor = cos(p);\n"
                               "    gl_FrontSecondaryColor = cos(p * 2.0);\n"
                               "    v = cos(p.xy * 3.0);\n" +
                               writes + "}\n",
                      fragment = head +
                                 "void main()\n{\n    gl_FragColor = gl_Color + "
                                 "gl_SecondaryColor + vec4(v, gl_PointCoord)" +
                                 reads + ";\n}\n";
    screen_varying_limits = true;
    compile_pair(directory, 120, vertex.c_str(), fragment.c_str(), ir, body);
    screen_varying_limits = false;
    for (const auto &v : ir.key.varying)
        assert(v.components);
    remove_pair(directory);
}

static void check_spill_plan()
{
    static gl_context context;
    char directory[] = "/tmp/poulsback-fs-spill-XXXXXX";
    assert(mkdtemp(directory));
    const std::string files[2] = {std::string(directory) + "/pair.vert",
                                  std::string(directory) + "/pair.frag"};
    auto compile = [&](const std::string &vertex, const std::string &fragment,
                       struct sgx535_fs_nir &ir, struct sgx535_vertex_nir_program &vp,
                       enum sgx535_fs_status &fs_status, enum sgx535_vertex_status &vs_status,
                       bool vertex_case) {
        const std::string *sources[2] = {&vertex, &fragment};
        for (unsigned i = 0; i < 2; i++) {
            FILE *f = std::fopen(files[i].c_str(), "w");
            bool written = f && std::fputs(sources[i]->c_str(), f) >= 0;
            written = f && !std::fclose(f) && written;
            assert(written);
        }
        char *const names[2] = {const_cast<char *>(files[0].c_str()),
                                const_cast<char *>(files[1].c_str())};
        Textures textures;
        std::string why;
        want_vertex = vertex_case;
        vertex_stage = nullptr;
        nir_shader *nir = fragment_nir(&context, 120, names, textures, why);
        want_vertex = false;
        if (!nir || (vertex_case && !vertex_stage))
            std::fprintf(stderr, "spill plan: %s\n", nir ? "no vertex stage" : why.c_str());
        assert(nir && (!vertex_case || vertex_stage));
        std::memset(&ir, 0, sizeof(ir));
        std::memset(&vp, 0, sizeof(vp));
        if (vertex_case)
            vs_status = sgx535_nir_vertex_ir(SGX_USE_SGX535, vertex_stage, &vp);
        else
            fs_status = sgx535_fs_from_nir_reserved(SGX_USE_SGX535, nir, 0, &ir);
    };
    auto chain = [](const char *v, unsigned n) {
        std::string body;
        char line[96];
        for (unsigned k = 0; k < n; k++) {
            std::snprintf(line, sizeof(line), "    s = fract(s * %.9g + %s.y);\n",
                          1.0 + (k + 1) / 1024.0, v);
            body += line;
        }
        return body;
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_vertex_nir_program vp;
    enum sgx535_fs_status fs_status;
    enum sgx535_vertex_status vs_status;
    const std::string plain_vertex = "#version 120\nattribute vec4 p;\nvarying vec4 v;\n"
                                     "void main()\n{\n    gl_Position = p;\n    v = p;\n}\n";
    for (unsigned loop = 0; loop < 2; loop++) {
        std::string fragment = "#version 120\nuniform vec4 u[16];\nvarying vec4 v;\n"
                               "void main()\n{\n    float s = v.x;\n" +
                               chain("v", 124) + "    vec4 c = (u[0]";
        for (unsigned k = 1; k < 16; k++)
            fragment += " + u[" + std::to_string(k) + "]";
        fragment += ") * s;\n";
        if (loop)
            fragment += "    for (float i = 0.0; i < u[15].w; i += 1.0)\n        c = c * v.z;\n";
        fragment += "    gl_FragColor = c;\n}\n";
        compile(plain_vertex, fragment, ir, vp, fs_status, vs_status, false);
        /* the loop's condition dword past the registers is fetched in the invalid pixels too,
         * so both forms compile */
        if (fs_status != SGX535_FS_OK) {
            std::fprintf(stderr, "spill plan: fragment %s: status %d: %s (ir %u)\n%s",
                         loop ? "loop" : "no loop", fs_status, ir.reason, ir.count,
                         fragment.c_str());
            assert(false);
        }
    }
    const std::string plain_fragment =
        "#version 120\nvarying vec4 color;\nvoid main()\n{\n    gl_FragColor = color;\n}\n";
    std::string vertex = "#version 120\nuniform vec4 table[128];\nattribute vec4 position;\n"
                         "varying vec4 color;\nvoid main()\n{\n    vec4 sum = table[0]";
    for (unsigned k = 1; k < 34; k++)
        vertex += " + table[" + std::to_string(k) + "]";
    vertex += " + table[3] + table[4];\n"
              "    for (float i = 0.0; i < table[127].x; i += 1.0)\n"
              "        sum = sum * position.y;\n"
              "    gl_Position = position;\n    color = sum;\n}\n";
    compile(vertex, plain_fragment, ir, vp, fs_status, vs_status, true);
    if (vs_status != SGX535_VERTEX_OK || !vp.cb0_words) {
        std::fprintf(stderr, "spill plan: vertex condition: status %d: %s\n", vs_status,
                     vp.refusal ? vp.refusal : "no dword from the copy");
        assert(false);
    }
    vertex = "#version 120\nuniform float a;\nuniform float b;\nattribute vec4 position;\n"
             "varying vec4 color;\nvoid main()\n{\n    float s = position.x;\n" +
             chain("position", 122) +
             "    gl_Position = position;\n    color = vec4(s * a, b, 0.0, 1.0);\n}\n";
    compile(vertex, plain_fragment, ir, vp, fs_status, vs_status, true);
    bool kept = false;
    for (uint32_t k = 0; k < vp.constant_count; k++)
        kept |= vp.constant[k].kind == SGX535_VERTEX_WORD;
    if (vs_status != SGX535_VERTEX_OK || kept || vp.constant_count != SGX535_VERTEX_CONSTANTS) {
        std::fprintf(stderr, "spill plan: vertex budget 0: status %d, %u SA words: %s\n", vs_status,
                     vp.constant_count, vp.refusal ? vp.refusal : "a uniform kept in SA");
        assert(false);
    }
    /* no room even for a condition's dword: as the literals grow, b is first a register, then
     * fetched and refused by name, then nothing fits at all; never a fetched condition */
    bool named = false;
    for (unsigned n = 110; n <= 122; n++) {
        vertex = "#version 120\nuniform float a;\nuniform float b;\nattribute vec4 position;\n"
                 "varying vec4 color;\nvoid main()\n{\n    float s = position.x;\n" +
                 chain("position", n) +
                 "    for (float i = 0.0; i < b; i += 1.0)\n        s = s * position.z;\n"
                 "    gl_Position = position;\n    color = vec4(s * a, b, 0.0, 1.0);\n}\n";
        compile(vertex, plain_fragment, ir, vp, fs_status, vs_status, true);
        const bool refused_named = vs_status != SGX535_VERTEX_OK && vp.refusal &&
                                   !std::strcmp(vp.refusal, "memory word in a branch condition");
        bool b_register = false;
        for (uint32_t k = 0; k < vp.constant_count; k++)
            b_register |= vp.constant[k].kind == SGX535_VERTEX_WORD && vp.constant[k].value == 1;
        named |= refused_named;
        if (vs_status == SGX535_VERTEX_OK
                ? !b_register
                : !refused_named &&
                      (!vp.refusal || std::strcmp(vp.refusal, "constant registers"))) {
            std::fprintf(stderr, "spill plan: vertex condition, %u literals: status %d: %s\n", n,
                         vs_status, vp.refusal ? vp.refusal : "b fetched");
            assert(false);
        }
    }
    if (!named) {
        std::fprintf(stderr, "spill plan: no vertex condition refused by name\n");
        assert(false);
    }
    for (const std::string &file : files)
        std::remove(file.c_str());
    rmdir(directory);
}

/* Two 2D coordinates the linker packs into one smooth slot (mpv's NV12 pass: luma in x, y and
 * chroma in z, w) split into two two-component slots, the second from the location's z
 * (fs_nir.c split_pairs), and each plane is the pixel PDS's own read: TC0 for unit 0, TC1 for
 * unit 1 and no iteration for USE. Any other use of the slot keeps one four-component slot: a
 * flat or centroid one, an arithmetic use of z and a projective read. */
static void check_split_pairs()
{
    static const char *const vertex =
        "#version 120\nattribute vec4 p;\nvarying vec2 a;\nvarying vec2 b;\n"
        "void main()\n{\n    gl_Position = p;\n    a = p.xy;\n    b = p.zw;\n}\n";
    static const char *const nv12 =
        "#version 120\nvarying vec2 a;\nvarying vec2 b;\nuniform sampler2D y, uv;\n"
        "uniform mat3 m;\nuniform vec3 o;\n"
        "void main()\n{\n"
        "    vec3 c = vec3(texture2D(y, a).r, texture2D(uv, b).rg);\n"
        "    gl_FragColor = vec4(m * c + o, 1.0);\n}\n";
    static const struct {
        unsigned version;
        const char *vertex, *fragment;
    } kept[] = {
        {130,
         "#version 130\nin vec4 p;\nflat out vec2 a;\nflat out vec2 b;\n"
         "void main()\n{\n    gl_Position = p;\n    a = p.xy;\n    b = p.zw;\n}\n",
         "#version 130\nflat in vec2 a;\nflat in vec2 b;\nuniform sampler2D y, uv;\n"
         "void main()\n{\n    gl_FragColor = texture2D(y, a) + texture2D(uv, b);\n}\n"},
        {120,
         "#version 120\nattribute vec4 p;\ncentroid varying vec2 a;\ncentroid varying vec2 b;\n"
         "void main()\n{\n    gl_Position = p;\n    a = p.xy;\n    b = p.zw;\n}\n",
         "#version 120\ncentroid varying vec2 a;\ncentroid varying vec2 b;\n"
         "uniform sampler2D y, uv;\n"
         "void main()\n{\n    gl_FragColor = texture2D(y, a) + texture2D(uv, b);\n}\n"},
        {120, vertex,
         "#version 120\nvarying vec2 a;\nvarying vec2 b;\nuniform sampler2D y, uv;\n"
         "void main()\n{\n    gl_FragColor = texture2D(y, a) + texture2D(uv, b) * b.x;\n}\n"},
        {120,
         "#version 120\nattribute vec4 p;\nvarying vec4 t;\n"
         "void main()\n{\n    gl_Position = p;\n    t = p.yxwz;\n}\n",
         "#version 120\nvarying vec4 t;\nuniform sampler2D y, uv;\n"
         "void main()\n{\n    gl_FragColor = texture2D(y, t.xy) + texture2DProj(uv, t);\n}\n"},
    };
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-split-XXXXXX";
    assert(mkdtemp(directory));
    compile_pair(directory, 120, vertex, nv12, ir, body);
    assert(ir.key.varying[0].components == 2 && ir.key.varying[1].components == 2 &&
           !ir.key.varying[2].components && ir.key.varying[1].interp == SGX535_FS_SMOOTH &&
           ir.varying_location[0] == ir.varying_location[1] && !ir.varying_component[0] &&
           ir.varying_component[1] == 2);
    assert(body.iteration_count == 2);
    for (unsigned t = 0; t < 2; t++)
        assert(body.iteration[t].texture && body.iteration[t].sampler == t &&
               sgx535_pixel_pds_douti(&body.iteration[t], false) == (0x0c00f100u | t) &&
               body.iteration[t].pa == t);
    for (const auto &c : kept) {
        compile_pair(directory, c.version, c.vertex, c.fragment, ir, body);
        /* the precondition: the linker packed the pair into one four-component slot, so the
         * absence of a split below is the guard's, not the linker's */
        assert(ir.key.varying[0].components == 4 && !ir.key.varying[1].components);
        for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
            assert(!ir.varying_component[s]);
            for (unsigned u = 0; ir.key.varying[s].components && u < s; u++)
                assert(ir.varying_location[u] != ir.varying_location[s]);
        }
    }
    remove_pair(directory);
}

/* The split's limit (fs_nir.c split_pairs) is a free slot (TC0-9), not the number of reads: the
 * backend leaves the ones past the pixel PDS's twelve iterations to the USE. (A ten-slot shape through the GLSL linker, where the
 * free-slot guard refuses, could not be built reliably: the linker folds the extra colour and fog
 * varyings into the pair's slot.) */
static void check_split_limits()
{
    /* ten slots need 40 varying floats with the colours: the fixture's limit is lifted */
    static const char *const
        vertex =
            "#version 120\nattribute vec4 p, q0, q1, q2, q3, q4, q5, q6;\nvarying vec2 a;\nvarying vec2 b;\n"
            "varying vec4 v0, v1, v2, v3, v4, v5, v6;\n"
            "void main()\n{\n    gl_Position = p;\n    a = p.xy;\n    b = p.zw;\n"
            "    v0 = q0; v1 = q1; v2 = q2; v3 = q3; v4 = q4; v5 = q5;\n"
            "    v6 = q6;\n    gl_FrontColor = p;\n    gl_FrontSecondaryColor = p.wzyx;\n    gl_FogFragCoord = p.z;\n}\n",
        *const vertex_reads =
            "#version 120\nattribute vec4 p, r;\nvarying vec2 a;\nvarying vec2 b;\nvarying vec2 c;\n"
            "void main()\n{\n    gl_Position = p;\n    a = p.xy;\n    b = p.zw;\n    c = r.xy;\n}\n";
    std::string slots =
        "#version 120\nvarying vec2 a;\nvarying vec2 b;\nvarying vec4 v0, v1, v2, v3, v4, v5, v6;\n"
        "uniform sampler2D y, uv;\nvoid main()\n{\n"
        "    gl_FragColor = gl_Color + v0 + v1 + v2 + v3 + v4 + v5 + v6 + texture2D(y, a) +\n"
        "                   texture2D(uv, b)";
    std::string loop;
    for (unsigned t = 0; t < 8; t++)
        loop += "uniform sampler2D s" + std::to_string(t) + ";\n";
    std::string reads_few = "#version 120\nvarying vec2 a;\nvarying vec2 b;\nvarying vec2 c;\n" +
                            loop +
                            "void main()\n{\n    vec4 r = texture2D(s0, a) + texture2D(s1, b);\n",
                reads_many = reads_few;
    for (unsigned t = 0; t < 8; t++) {
        const std::string n = std::to_string(t);
        reads_few += "    r += texture2D(s" + n + ", c) + texture2D(s" + n + ", c.yx);\n";
        reads_many += "    r += texture2D(s" + n + ", c) + texture2D(s" + n +
                      ", c.yx) + texture2D(s" + n + ", c + c.yx);\n";
    }
    reads_few += "    gl_FragColor = r;\n}\n";
    reads_many += "    gl_FragColor = r;\n}\n";
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    char directory[] = "/tmp/poulsback-fs-limit-XXXXXX";
    assert(mkdtemp(directory));
    /* nine slots: the pair splits into the tenth */
    lift_varying_limit = true;
    compile_pair(directory, 120, vertex, (slots + ";\n}\n").c_str(), ir, body);
    unsigned count = 0, split = 0;
    for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
        count += ir.key.varying[s].components != 0;
        split += ir.varying_component[s] != 0;
    }
    assert(count == 10 && split == 1);
    lift_varying_limit = false;
    /* 18 reads, then 26 */
    compile_pair(directory, 120, vertex_reads, reads_few.c_str(), ir, body);
    count = 0, split = 0;
    for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
        count += ir.key.varying[s].components != 0;
        split += ir.varying_component[s] != 0;
    }
    assert(count == 3 && split == 1);
    compile_pair(directory, 120, vertex_reads, reads_many.c_str(), ir, body);
    count = 0, split = 0;
    for (unsigned s = 0; s < SGX535_FS_MAX_VARYINGS; s++) {
        count += ir.key.varying[s].components != 0;
        split += ir.varying_component[s] != 0;
    }
    assert(count == 3 && split == 1);
    remove_pair(directory);
}

/* --link-verdict: the GPU path's part of a GLSL link of the pair, as poulsback_context_state.c's
 * create_fs and create_vs take a linked program's compile (report_compile_error): each stage is
 * created (the fragment stage finalized first, with the screen's packed uniforms; the vertex stage
 * then linked by its trial, poulsback_vertex_shader_trial), and a refusal fails the link only when
 * poulsback_link_limit names it a resource limit; any other refusal links a program whose draws
 * are skipped. One line: LINK NAME: fragment VERDICT; vertex VERDICT, each "runs", "links, its
 * draws are skipped: REASON" or "fails the link: REASON". The vertex stage is the fixture's I/O
 * lowering of the pair's own vertex shader (lower_io), not st/mesa's. Exit 1 when either stage
 * fails the link. */
static int link_verdict(const char *name, nir_shader *fragment, nir_shader *vertex)
{
    const char *refusal = nullptr;
    bool failed = false;
    std::string line = std::string("LINK ") + name + ": fragment ";
    poulsback_nir_finalize_fragment(fragment);
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, fragment, &refusal);
    if (f) {
        line += "runs";
        poulsback_fragment_destroy(f);
    } else {
        failed |= poulsback_link_limit(refusal);
        line += std::string(poulsback_link_limit(refusal) ? "fails the link: "
                                                          : "links, its draws are skipped: ") +
                (refusal ? refusal : "shader");
    }
    line += "; vertex ";
    refusal = nullptr;
    struct poulsback_vertex_shader *v =
        vertex ? poulsback_vertex_shader_create(SGX_USE_SGX535, vertex, &refusal) : nullptr;
    if (v && (refusal = poulsback_vertex_shader_trial(v))) {
        poulsback_vertex_shader_destroy(v);
        v = nullptr;
    }
    if (v) {
        line += "runs";
        poulsback_vertex_shader_destroy(v);
    } else if (!vertex) {
        failed = true;
        line += "fails the link: no vertex stage";
    } else {
        failed |= poulsback_link_limit(refusal);
        line += std::string(poulsback_link_limit(refusal) ? "fails the link: "
                                                          : "links, its draws are skipped: ") +
                (refusal ? refusal : "shader");
    }
    std::printf("%s\n", line.c_str());
    return failed ? 1 : 0;
}

/* The I/O-lowered NIR out of SSA, as the interpreter runs it. */
static nir_shader *interpretable(const nir_shader *nir)
{
    nir_shader *ref = nir_shader_clone(nullptr, nir);
    nir_lower_indirect_derefs_to_if_else_trees(ref, nir_var_function_temp, UINT32_MAX);
    nir_opt_dce(ref);
    nir_lower_vars_to_ssa(ref);
    nir_opt_dce(ref);
    nir_convert_from_ssa(ref, true, false);
    nir_foreach_function_impl(impl, ref) nir_index_ssa_defs(impl);
    return ref;
}
/* The uniform dwords that are integers (1) or Booleans (2), by the types of NIR's stage. */
static uint8_t int_uniform[SGX535_FS_UNIFORM_DWORDS];
/* The same for TYPE at dword WORD; returns the dword behind it. */
static unsigned typed_uniforms(const glsl_type *type, unsigned word)
{
    if (glsl_type_is_array(type) || glsl_type_is_struct(type)) {
        for (unsigned k = 0; k < glsl_get_length(type); k++)
            word = typed_uniforms(glsl_type_is_array(type) ? glsl_get_array_element(type)
                                                           : glsl_get_struct_field(type, k),
                                  word);
        return word;
    }
    const unsigned end = word + glsl_count_dword_slots(type, false);
    const glsl_base_type base = glsl_get_base_type(type);
    for (; word < end; word++)
        int_uniform[word] = base == GLSL_TYPE_BOOL                            ? 2
                            : base == GLSL_TYPE_INT || base == GLSL_TYPE_UINT ? 1
                                                                              : 0;
    return end;
}
static void integer_uniforms(const nir_shader *nir)
{
    for (const Uniform &u : uniforms_of[nir->info.stage == MESA_SHADER_VERTEX])
        typed_uniforms(u.type, u.word);
}
/* Integer uniforms get small values (loop counts), Boolean ones Mesa's 0 or ~0 (native
 * integers). The sequence goes on as if there were 4096 dwords: the few programs that have more
 * change no other's inputs. */
static void random_uniforms(Inputs &in)
{
    unsigned after = rng;
    for (unsigned u = 0; u < SGX535_FS_UNIFORM_DWORDS; u++) {
        in.uniform[u] = int_uniform[u] == 2   ? ((rnd() & 1u) ? ~0u : 0u)
                        : int_uniform[u] == 1 ? (uint32_t)(rnd() % 6)
                                              : bits(rndf(-2.0f, 2.0f));
        if (u == 4095u)
            after = rng;
    }
    rng = after;
}

/* ---- the vertex stage's words ---------------------------------------------------------------- */
/* The constants of VS's program returned last, P, whose loops only VERTEX_CAP ends, when it is set,
 * and its memory: the copy as for the fragment stage, with every uniform dword in it. False: the
 * driver refuses. */
static float vertex_cap = -1.0f;
/* The form of every vertex texture: RGBA8, read by the unit alone, or (WIDE) RGBA32F, whose four
 * planes the program reads with words of their own. */
static struct sgx535_vertex_sampler vertex_forms[SGX535_VERTEX_SAMPLERS];
static bool vertex_wide;
static void set_vertex_wide(bool wide)
{
    vertex_wide = wide;
    for (struct sgx535_vertex_sampler &form : vertex_forms) {
        form = {};
        form.texel = wide ? SGX535_VERTEX_TEXEL_F32X4 : SGX535_VERTEX_TEXEL_U8X4;
        form.expand = wide;
    }
}
static bool load_vertex(struct sgx535_sim *sim, const struct poulsback_vertex_shader *vs,
                        const struct sgx535_vertex_nir_program &p, const Inputs &in)
{
    static uint32_t copy[SGX535_VERTEX_MAX_MEMORY_WORDS + 2u * SGX535_FS_UNIFORM_DWORDS + 8u];
    uint32_t extent = 1, mask_slot = 0;
    struct poulsback_local_area local = {};
    std::memset(sim, 0, sizeof(*sim));
    while (extent < p.memory_words + SGX535_FS_UNIFORM_DWORDS)
        extent <<= 1;
    assert(extent + 4u <= sizeof(copy) / sizeof(copy[0]));
    std::memset(copy, 0, sizeof(copy));
    std::memcpy(copy + 1, p.memory, p.memory_words * 4u);
    std::memcpy(copy + 1 + p.memory_words, in.uniform, sizeof(in.uniform));
    sim->memory = copy, sim->memory_base = 0x10000u, sim->memory_words = extent + 4u;
    /* an entry of an array the shader reads unwritten is 0 in NIR's evaluation */
    std::memset(local_mem, 0, sizeof(local_mem));
    sim->local = local_mem, sim->local_base = local_va;
    sim->local_words = (uint32_t)(sizeof(local_mem) / sizeof(local_mem[0]));
    std::memcpy(sim->instance, local_instance, sizeof(local_instance));
    sim->sample = vertex_wide ? wide_texel : texel, sim->sample_data = in.textures;
    sim->max_steps = 1000000u;
    if (!poulsback_vertex_shader_constants(vs, in.uniform, sizeof(in.uniform), 20000, sim->sa,
                                           &mask_slot) ||
        !poulsback_vertex_shader_local_area(vs, &local))
        return false;
    for (uint32_t k = 0; k < p.constant_count; k++)
        if (p.constant[k].kind == SGX535_VERTEX_TEXTURE)
            sim->sa[k] = 0x7e000000u | (p.constant[k].value >> 2) << 4 | (p.constant[k].value & 3u);
        else if (p.constant[k].kind == SGX535_VERTEX_STATE &&
                 p.constant[k].value >> 16 == SGX535_FS_CONSTANT_TEXTURE)
            /* a plane's: the unit and the plane */
            sim->sa[k] =
                0x7e000000u | (p.constant[k].value & 0xffffu & ~SGX535_FS_TEXTURE_EXPLICIT);
        else if (p.constant[k].kind == SGX535_VERTEX_STATE &&
                 p.constant[k].value >> 16 == SGX535_FS_CONSTANT_TEXSIZE)
            sim->sa[k] = bits(
                in.textures->at(p.constant[k].value >> 2 & 0x3fffu).size[p.constant[k].value & 3u]);
        else if (p.constant[k].kind == SGX535_VERTEX_LOOP_CAP && vertex_cap >= 0.0f)
            sim->sa[k] = bits(vertex_cap);
    if (mask_slot)
        sim->sa[0] = sim->memory_base, sim->sa[mask_slot] = extent - 1u;
    if (local.slot)
        sim->sa[local.slot] = local_va;
    return true;
}
/* The program on the attributes of IN, LANES[l] the vertex instance l runs. An invalid instance's
 * attributes, and every temporary at the start, hold what a program must not depend on. */
static bool run_vertex(struct sgx535_sim *sim, const struct poulsback_vertex_shader *vs,
                       const struct sgx535_vertex_nir_program &p,
                       const struct sgx535_vertex_code &code, const Inputs &in,
                       const std::vector<unsigned> &attributes, const unsigned lanes[4],
                       unsigned invalid)
{
    const uint32_t stale = 0x7f7f7f7fu;
    /* the emit that ends the program as nop.end: the outputs stay in o */
    std::vector<uint32_t> words(code.words, code.words + 2 * code.instruction_count);
    if (words[words.size() - 2] != 0xa0200000u || words[words.size() - 1] != 0xfb275000u) {
        std::snprintf(sim->error, sizeof(sim->error), "the last word is not the emit");
        return false;
    }
    words[words.size() - 2] = 0, words[words.size() - 1] = 0xf8040140u;
    if (!load_vertex(sim, vs, p, in)) {
        std::snprintf(sim->error, sizeof(sim->error), "the draw's constants are refused");
        return false;
    }
    for (unsigned l = 0; l < 4; l++) {
        sim->invalid[l] = invalid >> l & 1u;
        std::fill_n(sim->pixel[l].r, 128, stale);
        std::fill_n(sim->pixel[l].pa, 128, stale);
        for (size_t i = 0; i < attributes.size() && !sim->invalid[l]; i++)
            std::memcpy(&sim->pixel[l].pa[4 * i], in.varying[lanes[l]][attributes[i]], 16);
    }
    if (!sgx535_sim_run(sim, words.data(), code.instruction_count))
        return false;
    for (unsigned l = 0; l < 4; l++)
        for (unsigned k = code.temps; k < 128; k++)
            if (sim->pixel[l].r[k] != stale) {
                std::snprintf(sim->error, sizeof(sim->error), "r%u written, %u temporaries stated",
                              k, code.temps);
                return false;
            }
    return true;
}
/* The components NIR stores to each output. */
static std::vector<unsigned> stored_outputs(nir_shader *nir)
{
    std::vector<unsigned> stored(VARYING_SLOT_MAX);
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic ||
            nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_output)
            continue;
        const nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
        stored[nir_intrinsic_io_semantics(store).location] |= nir_intrinsic_write_mask(store)
                                                              << nir_intrinsic_component(store);
    }
    return stored;
}
/* The program that VS links for a draw of vec4 attributes and TC, as its own compile of TAKEN gives
 * it: into P, and its link into CODE. False: the draw has none. With RGBA32F textures P has the reads
 * of their planes, and the program is taken only when it links with uniforms fetched alone: false
 * for another too. */
static bool link_vertex(const nir_shader *taken, struct poulsback_vertex_shader *vs,
                        const std::vector<struct sgx535_vertex_tc> &tc,
                        struct sgx535_vertex_nir_program *p, struct sgx535_vertex_code *code)
{
    static struct sgx535_vertex_nir_program first, read;
    uint8_t components[SGX535_VERTEX_INPUTS];
    std::memset(components, 4, sizeof(components));
    const struct poulsback_frame_gpu_program *own = poulsback_vertex_shader_program_biased(
        vs, components, tc.data(), tc.size(), 0, vertex_forms, nullptr);
    if (!own)
        return false;
    const uint32_t memory_words = poulsback_vertex_shader_memory_bytes(vs, 0) / 4u;
    const enum sgx535_vertex_status made = sgx535_nir_vertex_ir(SGX_USE_SGX535, taken, &first);
    const unsigned shorter = 2u * SGX535_VERTEX_STEP_UNPACK;
    for (unsigned k = 0; k < shorter + 6u; k++) {
        enum sgx535_vertex_status status = made;
        if (k < shorter)
            status = sgx535_nir_vertex_ir_shorter(taken, &first, k & 1u,
                                                  (enum sgx535_vertex_step)(k >> 1), p);
        else if (k == shorter)
            *p = first;
        else if (k == shorter + 1u)
            status =
                sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, taken, SGX535_VERTEX_SCRATCH_F32, p);
        else if (k == shorter + 2u)
            status =
                sgx535_nir_vertex_ir_scratch(SGX_USE_SGX535, taken, SGX535_VERTEX_SCRATCH_ALL, p);
        else
            status = sgx535_nir_vertex_ir_last(SGX_USE_SGX535, taken,
                                               (enum sgx535_vertex_scratch)(k - shorter - 3u), p);
        if (status != SGX535_VERTEX_OK || p->memory_words != memory_words)
            continue;
        const auto same = [&](const struct sgx535_vertex_nir_program *q) {
            return sgx535_vertex_nir_link_forms(q, components, tc.data(), tc.size(), 0,
                                                vertex_forms, code) == SGX535_VERTEX_OK &&
                   own->instruction_count == code->instruction_count && own->temps == code->temps &&
                   !std::memcmp(own->words, code->words, 8u * own->instruction_count);
        };
        if (!vertex_wide && same(p))
            return true;
        if (vertex_wide && sgx535_vertex_nir_texture(p, vertex_forms, &read) == SGX535_VERTEX_OK &&
            same(&read))
            return false;
        if (vertex_wide &&
            sgx535_vertex_nir_texture_spill(p, vertex_forms, &read) == SGX535_VERTEX_OK &&
            same(&read)) {
            *p = read;
            return true;
        }
    }
    std::printf("the driver's words are none of the shader's programs\n");
    std::exit(1);
}
/* Whether NIR reads textures, all of them 2D and none compared. */
static bool reads_plain_textures(nir_shader *nir)
{
    unsigned reads = 0, others = 0;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_tex)
            continue;
        const nir_tex_instr *t = nir_instr_as_tex(instr);
        reads++, others += t->sampler_dim != GLSL_SAMPLER_DIM_2D || t->is_shadow;
    }
    return reads && !others;
}
/* The driver's shader of NIR, a vertex stage as lower_io leaves it, as the driver takes it from
 * st/mesa: into TAKEN, with ATTRIBUTES numbered without gaps and uniforms as byte offsets into UBO
 * 0. NULL: refused for REFUSAL. */
static struct poulsback_vertex_shader *create_vertex(nir_shader *nir, nir_shader *&taken,
                                                     std::vector<unsigned> &attributes,
                                                     const char *&refusal)
{
    taken = nir_shader_clone(nullptr, nir);
    nir_shader_gather_info(taken, nir_shader_get_entrypoint(taken));
    for (unsigned a = 0; a < VERT_ATTRIB_MAX; a++)
        if (taken->info.inputs_read & BITFIELD64_BIT(a))
            attributes.push_back(a);
    nir_foreach_function_impl(impl, taken) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic ||
            nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_input)
            continue;
        nir_intrinsic_instr *input = nir_instr_as_intrinsic(instr);
        const uint64_t below = BITFIELD64_MASK(nir_intrinsic_io_semantics(input).location);
        nir_intrinsic_set_base(input, util_bitcount64(taken->info.inputs_read & below));
    }
    nir_lower_uniforms_to_ubo(taken, true, false);
    gl_nir_opts(taken); /* the adapter needs st/mesa's folded offsets */
    return poulsback_vertex_shader_create(SGX_USE_SGX535, taken, &refusal);
}
/* FRAGMENT as a vertex program: its coordinate an attribute, its colour a texture coordinate. */
struct VertexTwin {
    std::string source;
    std::vector<unsigned> attributes;
    nir_shader *taken;
    struct poulsback_vertex_shader *vs;
    struct sgx535_vertex_nir_program p;
    struct sgx535_vertex_code code;
};
static void vertex_twin(const char *fragment, VertexTwin &twin)
{
    static gl_context context;
    std::string why;
    twin.source = fragment;
    twin.attributes.clear();
    for (size_t at; (at = twin.source.find("gl_TexCoord[0]")) != std::string::npos;)
        twin.source.replace(at, 14, "gl_MultiTexCoord0");
    twin.source.replace(twin.source.find("gl_FragColor"), 12,
                        "gl_Position = gl_Vertex; gl_TexCoord[1]");
    char directory[] = "/tmp/poulsback-vs-twin-XXXXXX";
    assert(mkdtemp(directory));
    std::string files[2] = {std::string(directory) + "/pair.vert",
                            std::string(directory) + "/pair.frag"};
    const char *const sources[2] = {twin.source.c_str(),
                                    "void main() { gl_FragColor = gl_TexCoord[1]; }\n"};
    for (unsigned i = 0; i < 2; i++) {
        FILE *f = std::fopen(files[i].c_str(), "w");
        const bool written = f && std::fputs(sources[i], f) >= 0;
        assert(written && !std::fclose(f));
    }
    char *const names[2] = {&files[0][0], &files[1][0]};
    Textures textures;
    want_vertex = true;
    const bool linked = fragment_nir(&context, 120, names, textures, why);
    want_vertex = false;
    remove_pair(directory);
    assert(linked && vertex_stage);
    const char *refusal = nullptr;
    twin.vs = create_vertex(vertex_stage, twin.taken, twin.attributes, refusal);
    const std::vector<struct sgx535_vertex_tc> tc = {
        {.location = VARYING_SLOT_TEX1, .components = 4, .unclamped = 1}};
    assert(twin.vs && link_vertex(twin.taken, twin.vs, tc, &twin.p, &twin.code));
}
static void drop(VertexTwin &twin)
{
    poulsback_vertex_shader_destroy(twin.vs);
    ralloc_free(twin.taken);
}
/* One of check_capped_values' programs, FRAGMENT, as a vertex program. */
static void capped_vertex(const char *fragment, bool per_instance,
                          void (*run)(int n, unsigned cap, float x, float y, float out[2]))
{
    static VertexTwin twin;
    static Inputs in;
    static struct sgx535_sim sim;
    vertex_twin(fragment, twin);
    assert(twin.code.per_instance == per_instance);
    for (unsigned cap = 0; cap <= 9; cap++)
        for (int n = 0; n <= 7; n++)
            for (int k = -8; k <= 8; k++) {
                const float x = (float)k * 0.125f, y = 0.6875f - x * 0.5f;
                const unsigned lanes[4] = {0, 0, 0, 0};
                float want[2];
                std::memset(&in, 0, sizeof(in));
                in.uniform[0] = (uint32_t)n;
                in.varying[0][VERT_ATTRIB_TEX0][0] = x, in.varying[0][VERT_ATTRIB_TEX0][1] = y;
                vertex_cap = (float)cap;
                const bool ran =
                    run_vertex(&sim, twin.vs, twin.p, twin.code, in, twin.attributes, lanes, 0);
                vertex_cap = -1.0f;
                if (!ran)
                    std::fprintf(stderr, "%s: %s\n", twin.source.c_str(), sim.error);
                assert(ran);
                run(n, cap, x, y, want);
                for (unsigned c = 0; c < 2; c++)
                    if (f32(sim.pixel[0].o[4 + c]) != want[c]) {
                        std::fprintf(stderr, "%s: cap %u, n %d, x %g, component %u: %g, want %g\n",
                                     twin.source.c_str(), cap, n, (double)x, c,
                                     (double)f32(sim.pixel[0].o[4 + c]), (double)want[c]);
                        assert(false);
                    }
            }
    drop(twin);
}
/* A program's own test for a NaN, x != x or x == x: in both stages it answers as IEEE 754 says, for
 * a NaN of either sign that comes in or that the program computes, and an infinity equals itself.
 * Each program is compared with the same expressions on the host. */
static float flushed(float x)
{
    return std::fpclassify(x) == FP_SUBNORMAL ? 0.0f : x;
}
static void check_own_nan()
{
    static const char *const vertex =
        "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n";
    static const struct {
        const char *fragment;
        void (*run)(float x, float y, float out[2]);
        bool (*killed)(float x); /* a discard, which no vertex program has */
        bool numbers = false;    /* no test for a NaN: only numbers go in */
    } cases[] = {
        {"void main() { float x = gl_TexCoord[0].x; "
         "gl_FragColor = vec4(x != x ? 1.0 : 0.0, x == x ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float, float out[2]) { out[0] = x != x, out[1] = x == x; }, nullptr},
        /* what reads the answer: a select, and a logic with a compare of another value */
        {"void main() { float x = gl_TexCoord[0].x, y = gl_TexCoord[0].y; "
         "gl_FragColor = vec4(x != x ? 0.25 : 0.5, x == x && y > 0.0 ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float y, float out[2]) {
             out[0] = x != x ? 0.25f : 0.5f, out[1] = x == x && flushed(y) > 0.0f;
         },
         nullptr},
        /* a NaN of the program's own, behind a sign */
        {"void main() { float q = gl_TexCoord[0].x * gl_TexCoord[0].y; "
         "gl_FragColor = vec4(q != q ? 1.0 : 0.0, -q == -q ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float y, float out[2]) {
             const float q = flushed(x) * flushed(y);
             out[0] = q != q, out[1] = q == q;
         },
         nullptr},
        /* vectors */
        {"void main() { vec2 v = gl_TexCoord[0].xy; "
         "gl_FragColor = vec4(v != v ? 1.0 : 0.0, all(equal(v, v)) ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float y, float out[2]) {
             out[0] = x != x || y != y, out[1] = x == x && y == y;
         },
         nullptr},
        /* no such test: a value beside itself under another sign, and two components of one vector */
        {"void main() { float x = gl_TexCoord[0].x; "
         "gl_FragColor = vec4(abs(x) != -x ? 1.0 : 0.0, abs(x) == -x ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float, float out[2]) {
             out[0] = std::fabs(flushed(x)) != -flushed(x);
             out[1] = std::fabs(flushed(x)) == -flushed(x);
         },
         nullptr, true},
        {"void main() { vec4 p = gl_TexCoord[0]; "
         "gl_FragColor = vec4(p.x != p.y ? 1.0 : 0.0, p.x == p.y ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float y, float out[2]) {
             out[0] = flushed(x) != flushed(y), out[1] = flushed(x) == flushed(y);
         },
         nullptr, true},
        /* a uniform (uniform dword 0 is X) */
        {"uniform float u; void main() { gl_FragColor = vec4(u != u ? 1.0 : 0.0, "
         "u == u ? gl_TexCoord[0].w : 0.5, 0.0, 1.0); }\n",
         [](float x, float, float out[2]) { out[0] = x != x, out[1] = x == x ? 1.0f : 0.5f; },
         nullptr},
        /* a branch */
        {"uniform float u; uniform int n; void main() { float a = gl_TexCoord[0].x, c = 0.0; "
         "for (int i = 0; i < n; i++) { if (a != a) break; c += 1.0; a *= gl_TexCoord[0].y; } "
         "gl_FragColor = vec4(c, u == u ? 1.0 : 0.0, 0.0, 1.0); }\n",
         [](float x, float y, float out[2]) {
             float a = flushed(x);
             out[0] = 0.0f, out[1] = x == x;
             for (int i = 0; i < 3 && a == a; i++)
                 out[0] += 1.0f, a = flushed(a * flushed(y));
         },
         nullptr},
        {"void main() { if (gl_TexCoord[0].x != gl_TexCoord[0].x) discard; "
         "gl_FragColor = vec4(0.5, 0.25, 0.0, 1.0); }\n",
         [](float, float, float out[2]) { out[0] = 0.5f, out[1] = 0.25f; },
         [](float x) { return x != x; }},
        {"void main() { if (gl_TexCoord[0].x == gl_TexCoord[0].x) discard; "
         "gl_FragColor = vec4(0.5, 0.25, 0.0, 1.0); }\n",
         [](float, float, float out[2]) { out[0] = 0.5f, out[1] = 0.25f; },
         [](float x) { return x == x; }},
    };
    static const uint32_t values[] = {
        0x7fc00000u, 0xffc00000u, 0x7fffffffu, 0x7f800001u, 0xff800001u,              /* NaNs */
        0x7f800000u, 0xff800000u, 0x7f7fffffu, 0xff7fffffu, 0x00000000u, 0x80000000u, /* ends */
        0x00000001u, 0x807fffffu, 0x00800000u, 0x3f800000u, 0xbf800000u, 0x3f000000u, 0xc0490fdbu};
    static struct sgx535_sim sim;
    static Inputs in;
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    static VertexTwin twin;
    const unsigned lanes[4] = {0, 0, 0, 0};
    for (const auto &k : cases) {
        char directory[] = "/tmp/poulsback-fs-nan-XXXXXX";
        Textures textures;
        assert(mkdtemp(directory));
        compile_pair(directory, 120, vertex, k.fragment, ir, body);
        remove_pair(directory);
        assert(body.color_form == SGX535_FS_COLOR_FLOAT);
        std::vector<uint32_t> code(body.words, body.words + 2 * body.instruction_count);
        code.push_back(0);
        code.push_back(0xf8040140u);
        if (!k.killed)
            vertex_twin(k.fragment, twin);
        for (const uint32_t x : values)
            for (const uint32_t y : values) {
                float want[2], got[2][2] = {};
                if (k.numbers && !(std::isfinite(f32(x)) && std::isfinite(f32(y))))
                    continue;
                std::memset(&in, 0, sizeof(in));
                in.textures = &textures;
                in.uniform[0] = x, in.uniform[1] = 3;
                in.height = 64.0f, in.ysign = 1.0f;
                for (auto &varying : in.varying)
                    for (const unsigned at :
                         {(unsigned)VARYING_SLOT_TEX0, (unsigned)VERT_ATTRIB_TEX0})
                        varying[at][0] = f32(x), varying[at][1] = f32(y), varying[at][3] = 1.0f;
                k.run(f32(x), f32(y), want);
                load(&sim, &ir, &body, in);
                bool ran = sgx535_sim_run(&sim, code.data(), (uint32_t)code.size() / 2u);
                const bool killed =
                    (body.kill != 0xffu && f32(sim.pixel[0].r[body.kill]) != 0.0f) ||
                    (body.kill_pred && !sim.pixel[0].p[1]);
                for (unsigned c = 0; c < 2; c++)
                    got[0][c] = got[1][c] = operand(&sim, 0, body.color[c]);
                if (ran && !k.killed) {
                    ran =
                        run_vertex(&sim, twin.vs, twin.p, twin.code, in, twin.attributes, lanes, 0);
                    for (unsigned c = 0; c < 2; c++)
                        got[1][c] = f32(sim.pixel[0].o[4 + c]);
                }
                if (!ran || killed != (k.killed && k.killed(f32(x))) ||
                    std::memcmp(got[0], want, sizeof(want)) ||
                    std::memcmp(got[1], want, sizeof(want))) {
                    std::fprintf(
                        stderr,
                        "%s: x %08x, y %08x: fragment %g %g%s, vertex %g %g, want %g %g%s\n",
                        k.fragment, x, y, (double)got[0][0], (double)got[0][1],
                        killed ? " killed" : "", (double)got[1][0], (double)got[1][1],
                        (double)want[0], (double)want[1], ran ? "" : sim.error);
                    assert(false);
                }
            }
        if (!k.killed)
            drop(twin);
    }
}
/* --vertex: NIR, the pair's vertex stage as lower_io leaves it, compiled as the driver takes it
 * from st/mesa (create_vertex) and linked
 * for vec4 attributes and every output NIR stores, ten to a link as a draw has them, the point size
 * in one of its own. Each link's words run on the model for ROUNDS random draws of four vertices,
 * each once with four valid instances and once with one to three invalid ones, whose registers a
 * fetch leaves as they were. The valid instances' outputs must be NIR's. A program that runs per
 * instance has no invalid ones in it; each vertex runs alone. A vertex in which NIR computes a NaN
 * is not compared, and more than half of them is a failure. The textures are RGBA8, read by the unit
 * alone. A shader of 2D ones whose program with RGBA32F ones links only with uniforms fetched to
 * make room for their planes' words is compared with those too; one that states
 * "vertex-fetches-at-least N" must have such a program with N loads or more. Not covered: packed
 * attributes, clamped colours, clip planes, a texture read's LOD, any other texture, and whether a
 * program had to run per instance. */
static long vertex_fetches = -1;
static int vertex_words(const char *name, nir_shader *nir, long most, unsigned rounds, bool print)
{
    static struct sgx535_vertex_nir_program p;
    static struct sgx535_vertex_code code;
    nir_shader *taken;
    std::vector<unsigned> attributes;
    const char *refusal = nullptr;
    struct poulsback_vertex_shader *vs = create_vertex(nir, taken, attributes, refusal);
    if (!vs) {
        std::printf("VERTEX %s: REFUSED %s\n", name, refusal ? refusal : "");
        return most >= 0;
    }
    const std::vector<unsigned> stored = stored_outputs(nir);
    std::vector<std::vector<struct sgx535_vertex_tc>> draws(1);
    for (uint16_t location = 0; location < VARYING_SLOT_MAX; location++) {
        if (!stored[location] || location == VARYING_SLOT_POS || location == VARYING_SLOT_PSIZ)
            continue;
        if (draws.back().size() == SGX535_VERTEX_TCS)
            draws.emplace_back();
        draws.back().push_back({.location = location, .components = 4, .unclamped = 1});
    }
    if (stored[VARYING_SLOT_PSIZ])
        draws.push_back({{.location = SGX535_VERTEX_POINT_SIZE, .components = 1}});
    nir_shader *ref = interpretable(nir);
    integer_uniforms(nir);
    float worst = 0.0f;
    unsigned compared = 0, undefined = 0, vertices = 0, wide_loads = 0;
    std::string summary;
    const size_t links = draws.size() * (!print && reads_plain_textures(nir) ? 2u : 1u);
    for (size_t link = 0; link < links; link++) {
        const std::vector<struct sgx535_vertex_tc> &tc = draws[link % draws.size()];
        const bool wide = link >= draws.size();
        const char *const textures = wide ? " with RGBA32F textures" : "";
        set_vertex_wide(wide);
        if (!link_vertex(taken, vs, tc, &p, &code)) {
            if (wide)
                continue;
            std::printf("VERTEX %s: REFUSED link\n", name);
            return most >= 0;
        }
        if (print) {
            for (uint32_t k = 0; k < code.instruction_count; k++) {
                char text[160];
                if (!sgx535_sim_text(code.words[2 * k], code.words[2 * k + 1], text, sizeof(text)))
                    std::snprintf(text, sizeof(text), "?");
                std::printf("%08x %08x %s\n", code.words[2 * k], code.words[2 * k + 1], text);
            }
            continue;
        }
        if (!wide && most >= 0 && (long)code.instruction_count > most) {
            std::printf("VERTEX %s: %u instructions, stated at most %ld\n", name,
                        code.instruction_count, most);
            return 1;
        }
        unsigned fetches = 0;
        for (uint32_t k = 0; k < p.count; k++)
            fetches += p.instruction[k].opcode == SGX535_VERTEX_LOAD4;
        if (wide)
            wide_loads = std::max(wide_loads, fetches);
        if (summary.empty()) {
            char text[128];
            std::snprintf(text, sizeof(text),
                          "ir %u, fetches %u, instructions %u, temps %u, sa %u%s", p.count, fetches,
                          code.instruction_count, code.temps, p.constant_count,
                          code.per_instance ? ", per instance" : "");
            summary = text;
        }
        for (unsigned r = 0; r < rounds; r++) {
            static Inputs in;
            std::memset(&in, 0, sizeof(in));
            in.textures = &vertex_textures;
            for (unsigned lane = 0; lane < 4; lane++) {
                for (unsigned a = 0; a < VERT_ATTRIB_MAX; a++)
                    for (unsigned c = 0; c < 4; c++)
                        in.varying[lane][a][c] = rndf(-1.0f, 1.5f);
                local_instance[lane] = (r * 7u + lane * 16u + 3u) % 64u;
            }
            random_uniforms(in);
            Interp interp(ref, in);
            if (!interp.run()) {
                std::printf("VERTEX %s: interpreter failed\n", name);
                return 1;
            }
            for (unsigned l = 0; l < 4; l++)
                vertices++, undefined += interp.undefined[l];
            for (unsigned pass = 0; pass < (code.per_instance ? 4u : 2u); pass++) {
                /* per instance: a pass a vertex */
                const unsigned invalid = pass && !code.per_instance ? 1u + rnd() % 14u : 0u;
                unsigned lanes[4];
                for (unsigned l = 0; l < 4; l++)
                    lanes[l] = code.per_instance ? pass : l;
                static struct sgx535_sim sim;
                if (!run_vertex(&sim, vs, p, code, in, attributes, lanes, invalid)) {
                    std::printf("VERTEX %s: DIFF model%s, invalid instances %x: %s\n", name,
                                textures, invalid, sim.error);
                    return 1;
                }
                for (unsigned l = 0; l < (code.per_instance ? 1u : 4u); l++) {
                    if (interp.undefined[lanes[l]] || invalid >> l & 1u)
                        continue;
                    /* POSITION, then the link's coordinates, each from a dword on */
                    unsigned at = 0;
                    for (unsigned t = 0; t <= tc.size(); t++) {
                        const unsigned location = t ? tc[t - 1u].location : VARYING_SLOT_POS,
                                       n = t ? tc[t - 1u].components : 4u;
                        for (unsigned c = 0; c < n; c++) {
                            const float got = f32(sim.pixel[l].o[at + c]),
                                        want = interp.out.output[lanes[l]][location][c];
                            if (!(interp.out.written[location] >> c & 1u))
                                continue;
                            compared++;
                            if (!close_enough(got, want, &worst)) {
                                std::printf("VERTEX %s: DIFF%s round %u vertex %u, invalid "
                                            "instances %x, output %u.%u: %g, NIR %g\n",
                                            name, textures, r, lanes[l], invalid, location, c, got,
                                            want);
                                return 1;
                            }
                        }
                        at += n;
                    }
                }
            }
        }
    }
    set_vertex_wide(false);
    poulsback_vertex_shader_destroy(vs);
    if (print)
        return 0;
    if (vertex_fetches >= 0 && (long)wide_loads < vertex_fetches) {
        std::printf("VERTEX %s: %u fetches with RGBA32F textures, stated at least %ld\n", name,
                    wide_loads, vertex_fetches);
        return 1;
    }
    const bool few = !compared || 2u * undefined > vertices;
    std::printf("VERTEX %s: %s %s, %u values, worst relative error %.2e", name,
                few ? "DIFF too few vertices compared," : "OK", summary.c_str(), compared,
                (double)worst);
    if (undefined)
        std::printf(", %u of %u vertices undefined (a NaN in NIR)", undefined, vertices);
    if (wide_loads)
        std::printf(", RGBA32F textures too with %u fetches", wide_loads);
    std::printf("\n");
    return few;
}

/* What needs no shader of the caller's: once for a list of shaders (--checks). */
static void self_checks()
{
    check_texture_resources();
    check_three_component_slots_are_uvst();
    check_point_coord_is_tc0();
    check_guarded_loop_blend();
    check_external_sampler_is_2d();
    check_split_pairs();
    check_split_limits();
    check_spill_plan();
    check_packable_varyings();
    check_whole_colour();
    check_logic_of_uniforms();
    check_loop_trips();
    check_loop_exits();
    check_capped_values();
    check_kept_room();
    check_kept_register_room();
    check_sure_reads();
    check_own_nan();
    check_vertex_loop_trips();
}

int main(int argc, char **argv)
{
    static gl_context context;
    bool words = false, require_admitted = false;
    bool gles2 = false, require_per_instance = false;
    bool verdict = false, vertex = false, checks = false;
    unsigned rounds = 64;
    int arg = 1;
    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1] == '-'; arg++) {
        if (!std::strcmp(argv[arg], "--words"))
            words = true;
        else if (!std::strcmp(argv[arg], "--gles2"))
            gles2 = true;
        else if (!std::strcmp(argv[arg], "--require-per-instance"))
            require_per_instance = true;
        else if (!std::strcmp(argv[arg], "--require-admitted"))
            require_admitted = true;
        else if (!std::strcmp(argv[arg], "--link-verdict"))
            verdict = true;
        else if (!std::strcmp(argv[arg], "--vertex"))
            vertex = true;
        else if (!std::strcmp(argv[arg], "--checks"))
            checks = true;
        else if (!std::strcmp(argv[arg], "--rounds") && arg + 1 < argc)
            rounds = (unsigned)std::atoi(argv[++arg]);
        else if (!std::strcmp(argv[arg], "--seed") && arg + 1 < argc)
            rng = (unsigned)std::atoi(argv[++arg]);
        else
            return 2;
    }
    if (checks && argc == arg) {
        self_checks();
        std::puts("CHECKS: OK");
        return 0;
    }
    if (checks || argc - arg != 2)
        return 2;
    const long reserved = stated(argv + arg, "reserved-constants ");
    /* a stated bound pins the compiled program: a refusal must fail it, not skip its check */
    require_admitted |= require_per_instance || stated(argv + arg, "instructions-at-most ") >= 0 ||
                        stated(argv + arg, "instructions-at-least ") >= 0 ||
                        stated(argv + arg, "waits-at-most ") >= 0 ||
                        stated(argv + arg, "compare-marks ") >= 0 ||
                        stated(argv + arg, "alpha-dead-saves-at-least ") >= 0 || reserved >= 0;
    const char *name = argv[arg + 1];
    Textures textures;
    std::string why;
    /* as st/mesa links for poulsback_screen.c's caps, with the vertex stage */
    want_vertex = screen_varying_limits = verdict || vertex;
    screen_vertex_options = vertex;
    nir_shader *nir = fragment_nir(&context, gles2 ? 100 : 120, argv + arg, textures, why);
    if (!nir) {
        std::printf("%s %s: %s\n",
                    verdict  ? "LINK"
                    : vertex ? "VERTEX"
                             : "SHADER",
                    name, why.c_str());
        return require_admitted || verdict || vertex ? 1 : 0;
    }
    if (vertex) {
        assert(vertex_stage);
        vertex_fetches = stated(argv + arg, "vertex-fetches-at-least ");
        return vertex_words(argv[arg], vertex_stage,
                            stated(argv + arg, "vertex-instructions-at-most "), rounds, words);
    }
    if (verdict)
        return link_verdict(name, nir, vertex_stage);

    if (std::getenv("POULSBACK_FS_NIR_PRINT"))
        nir_print_shader(nir, stderr);
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program body;
    enum sgx535_fs_status status = sgx535_fs_from_nir_reserved(
        SGX_USE_SGX535, nir, reserved > 0 ? (uint32_t)reserved : 0u, &ir);
    if (status != SGX535_FS_OK) {
        std::printf("SHADER %s: REFUSED adapter: %s\n", name, ir.reason);
        return require_admitted ? 1 : 0;
    }
    if (!compare_marks_as_stated(ir, argv + arg, name))
        return 1;
    /* a shadow sampler's variant: GL's defaults, LEQUAL and LUMINANCE */
    for (unsigned unit = 0; unit < SGX535_FS_MAX_SAMPLERS; unit++) {
        struct sgx535_fs_sampler *s = &ir.key.sampler[unit];
        if (!shadow_unit[unit] || !(ir.sampler_mask >> unit & 1u))
            continue;
        s->compare = 3 + 1;
        s->swizzle[0] = s->swizzle[1] = s->swizzle[2] = SGX535_FS_SWIZZLE_R;
        s->swizzle[3] = SGX535_FS_SWIZZLE_ONE;
    }
    /* a fog colour's variant: that of a draw whose three values lie in [0, 1], as the rounds' do */
    const int32_t fog = sgx535_fs_fog_uniform(ir.ir, ir.count);
    ir.key.unorm_fog = (uint16_t)(fog + 1);
    status = sgx535_fs_compile(ir.ir, ir.count, &ir.key, &body);
    if (status != SGX535_FS_OK) {
        std::printf("SHADER %s: REFUSED backend at %u: %s\n", name, body.failed_at,
                    body.reason ? body.reason : "");
        return require_admitted ? 1 : 0;
    }
    if (require_per_instance && !body.per_instance) {
        std::printf("SHADER %s: required varying-loop admission absent\n", name);
        return 1;
    }
    if (reserved > 0 && body.constant_count + reserved > (long)SGX535_FS_BODY_CONSTANTS) {
        std::printf("SHADER %s: %u constants leave no %ld\n", name, body.constant_count, reserved);
        return 1;
    }
    if (!counts_as_stated(body, argv + arg, name) || !linked_pairs_legal(body, name))
        return 1;
    static struct sgx535_fs_program dead;
    std::vector<uint32_t> dead_code;
    const long saves = stated(argv + arg, "alpha-dead-saves-at-least ");
    if (saves >= 0) {
        struct sgx535_fs_key key = ir.key;
        key.alpha_dead = 1;
        if (sgx535_fs_compile(ir.ir, ir.count, &key, &dead) != SGX535_FS_OK ||
            dead.color_form != SGX535_FS_COLOR_FLOAT || body.color_form != SGX535_FS_COLOR_FLOAT ||
            body.per_instance ||
            (long)dead.instruction_count + saves > (long)body.instruction_count) {
            std::printf("SHADER %s: alpha-dead body: %u instructions, %u: %s\n", name,
                        dead.instruction_count, body.instruction_count,
                        dead.reason ? dead.reason : "not an F32 colour saving that many");
            return 1;
        }
        dead_code.assign(dead.words, dead.words + 2 * dead.instruction_count);
        dead_code.push_back(0);
        dead_code.push_back(0xf8040140u);
    }
    /* the form that leaves its work on uniforms to the draw */
    static struct sgx535_fs_program computed;
    std::vector<uint32_t> computed_code;
    struct sgx535_fs_key computed_key = ir.key;
    computed_key.compute = 1;
    if (sgx535_fs_compile(ir.ir, ir.count, &computed_key, &computed) != SGX535_FS_OK ||
        computed.color_form != body.color_form || !linked_pairs_legal(computed, name)) {
        std::printf("SHADER %s: DIFF compiled for work on uniforms: %s\n", name,
                    computed.reason ? computed.reason : "another colour");
        return 1;
    }
    std::printf("FLOW_ADMISSION per_instance=%u scalar_lanes=%u\n", body.per_instance,
                body.per_instance ? 4u : 0u);
    /* the scratch accesses of the program and the instructions its loops hold (the loop cap's K,
     * local accesses weighted) */
    {
        unsigned accesses = 0, loop = 0;
        for (uint32_t k = 0; k < ir.count; k++)
            accesses += ir.ir[k].op == SGX535_FS_LOCAL_LOAD || ir.ir[k].op == SGX535_FS_LOCAL_STORE;
        for (uint32_t k = 1; k < body.constant_count; k++)
            if (body.constant[k].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                loop = body.constant[k].value & 0xffffu;
        std::printf("LOCAL_MEMORY accesses=%u loop_instructions=%u\n", accesses, loop);
    }
    /* The body and nop.end: the epilogue is the variant's. */
    std::vector<uint32_t> code(body.words, body.words + 2 * body.instruction_count);
    code.push_back(0);
    code.push_back(0xf8040140u);
    if (words) {
        for (size_t k = 0; k < code.size(); k += 2) {
            char text[160];
            if (!sgx535_sim_text(code[k], code[k + 1], text, sizeof(text)))
                std::snprintf(text, sizeof(text), "?");
            std::printf("%08x %08x %s\n", code[k], code[k + 1], text);
        }
        return 0;
    }

    /* A colour of bytes has no F32 operands (color[] is the epilogue's input for an F32 colour
     * only): the epilogue forms the dword, so the model runs the variant of a plain B8G8R8A8
     * target, which adds no SA word or iteration to the body's, and reads o0. Each byte is
     * compared with the byte the target stores of NIR's value: equal, or within one step where
     * the form rounds twice (a chain's first SOP2, an F32 colour's pack), two where a chain
     * doubles its first SOP2's rounding twice (a scale of 8), and one more in R, G and B under
     * GL's fog (docs/internals/compiler/fragment.md#fragment-backend, colour in bytes and GL's fog in bytes;
     * tests/unit/test_sgx535_fs.c color_word_combine and color_word_fog pin those bounds). */
    const bool bytes = body.color_form != SGX535_FS_COLOR_FLOAT;
    const unsigned twice = body.color_form == SGX535_FS_COLOR_CHAINED_WORD && body.color_doubles
                               ? 2u
                               : body.color_form == SGX535_FS_COLOR_CHAINED_WORD ||
                                     body.color_form == SGX535_FS_COLOR_PACKED_WORD;
    /* PROGRAM's words for the model, colour included */
    const auto runnable = [&](const struct sgx535_fs_program &program,
                              std::vector<uint32_t> &text) {
        static struct sgx535_fs_variant variant;
        struct sgx535_fs_epilogue_key plain = {};
        if (!bytes) {
            text.assign(program.words, program.words + 2 * program.instruction_count);
            text.push_back(0);
            text.push_back(0xf8040140u);
            return true;
        }
        plain.target = SGX535_FS_TARGET_B8G8R8A8;
        plain.colormask = 15;
        if (sgx535_fs_link(&program, &plain, &variant) != SGX535_FS_OK || variant.phase2 ||
            variant.constant_count != program.constant_count ||
            variant.iteration_count != program.iteration_count) {
            std::printf("SHADER %s: DIFF link of a colour of bytes: %s\n", name,
                        variant.reason ? variant.reason : "not the plain variant");
            return false;
        }
        text.assign(variant.words, variant.words + 2 * variant.instruction_count);
        return true;
    };
    if (!runnable(body, code) || !runnable(computed, computed_code))
        return 1;

    static gl_context reference_context;
    Textures same;
    keep_floors = true;
    nir_shader *reference =
        fragment_nir(&reference_context, gles2 ? 100 : 120, argv + arg, same, why);
    assert(reference && same.size() == textures.size());
    nir_shader *ref = interpretable(reference);
    integer_uniforms(reference);
    float worst = 0.0f;
    unsigned lanes = 0, compared = 0, undefined = 0, endless = 0, worked = 0, left = 0;
    for (unsigned r = 0; r < rounds; r++) {
        static Inputs in;
        std::memset(&in, 0, sizeof(in));
        in.textures = &textures;
        float x0 = 10.5f + (float)(rnd() % 50);
        for (unsigned lane = 0; lane < 4; lane++) {
            for (unsigned l = 0; l < VARYING_SLOT_MAX; l++)
                for (unsigned c = 0; c < 4; c++)
                    in.varying[lane][l][c] = rndf(-1.0f, 1.5f);
            in.window[lane][0] = x0 + (float)(lane & 1u);
            in.window[lane][1] = 20.5f + (float)(lane >> 1);
            in.window[lane][2] = rndf(-0.25f, 1.25f); /* a polygon offset may leave 0..1 */
            in.window[lane][3] = rndf(0.5f, 2.0f);
            in.back[lane] = rnd() & 1u;
        }
        random_uniforms(in);
        for (unsigned c = 0; fog >= 0 && c < 3; c++)
            in.uniform[(unsigned)fog + c] = bits(r < 2 ? (float)r : rndf(0.0f, 1.0f));
        if (body.per_instance && r < 2) {
            /* Mixed scalar loop inputs with distinct vector components. The
             * independent NIR interpreter supplies every expected result. */
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned slot = 0; slot < SGX535_FS_MAX_VARYINGS; slot++) {
                    const auto &v = ir.key.varying[slot];
                    if (!v.components)
                        continue;
                    unsigned loc = ir.varying_location[slot], first = ir.varying_component[slot];
                    for (unsigned c = 0; c < v.components; c++)
                        in.varying[lane][loc][first + c] =
                            v.components == 1 ? (float)lane : (float)(1u << (first + c)) / 16.0f;
                    if (ir.guest[slot].component)
                        in.varying[lane][ir.guest[slot].location][0] = (float)lane;
                }
            for (unsigned u = 0; u < SGX535_FS_UNIFORM_DWORDS; u++)
                if (int_uniform[u] == 1)
                    in.uniform[u] = r ? 3u : 1u;
        }
        in.height = 64.0f;
        in.ysign = (rnd() & 1u) ? -1.0f : 1.0f;
        in.sense = rnd() & 1u;
        for (unsigned lane = 0; lane < 4; lane++)
            local_instance[lane] = (r * 7u + lane * 16u + 3u) % 64u; /* four of the pipe's 64 */
        local_pipe = r & 1u;
        std::memset(local_mem, 0, sizeof(local_mem));
        Interp interp(ref, in);
        if (!interp.run()) {
            if (interp.runaway) { /* these inputs never end (piglit's do-while (f)) */
                endless++;
                continue;
            }
            if (std::getenv("POULSBACK_FS_NIR_PRINT"))
                nir_print_shader(ref, stderr);
            std::printf("SHADER %s: interpreter failed\n", name);
            return 1;
        }
        /* False where the model cannot run TEXT; WORK: whether the draw did the work on uniforms */
        const auto model = [&](const struct sgx535_fs_program &program,
                               const std::vector<uint32_t> &text, struct sgx535_sim &sim,
                               bool &work) {
            work = load(&sim, &ir, &program, in);
            if (!program.per_instance)
                return sgx535_sim_run(&sim, text.data(), (uint32_t)text.size() / 2u);
            /* This admitted family has no quad effects. Replicate one lane's
             * inputs, run the existing uniform-flow machine, then join the
             * scalar results. Do not invent a general divergent ISA model. */
            static struct sgx535_sim scalar;
            for (unsigned lane = 0; lane < 4; lane++) {
                Inputs single = in;
                for (unsigned other = 0; other < 4; other++) {
                    std::memcpy(single.varying[other], in.varying[lane], sizeof(in.varying[lane]));
                    std::memcpy(single.window[other], in.window[lane], sizeof(in.window[lane]));
                    single.back[other] = in.back[lane];
                }
                load(&scalar, &ir, &program, single);
                if (!sgx535_sim_run(&scalar, text.data(), (uint32_t)text.size() / 2u)) {
                    std::memcpy(sim.error, scalar.error, sizeof(sim.error));
                    return false;
                }
                sim.pixel[lane] = scalar.pixel[0];
            }
            return true;
        };
        const auto killed_by = [](const struct sgx535_fs_program &program,
                                  const struct sgx535_sim_pixel &pixel) {
            /* the kill flag's temporary, or p1 holding the pass (EMGD's form) */
            return (program.kill != 0xffu && f32(pixel.r[program.kill]) != 0.0f) ||
                   (program.kill_pred && !pixel.p[1]);
        };
        static struct sgx535_sim sim, drawn;
        bool work;
        if (!model(body, code, sim, work)) {
            std::printf("SHADER %s: DIFF model: %s\n", name, sim.error);
            return 1;
        }
        if (computed.work.steps) {
            if (!model(computed, computed_code, drawn, work)) {
                std::printf("SHADER %s: DIFF model with work on uniforms: %s\n", name, drawn.error);
                return 1;
            }
            worked += work;
            left += !work;
        }
        for (unsigned lane = 0; computed.work.steps && work && lane < 4; lane++) {
            const bool gone = killed_by(body, sim.pixel[lane]);
            bool same = gone == killed_by(computed, drawn.pixel[lane]);
            if (!gone && bytes)
                same &= sim.pixel[lane].o[0] == drawn.pixel[lane].o[0];
            for (unsigned c = 0; !gone && !bytes && c < 4; c++)
                same &= bits(operand(&sim, lane, body.color[c])) ==
                        bits(operand(&drawn, lane, computed.color[c]));
            if (!gone && interp.out.wrote_depth)
                same &= bits(operand(&sim, lane, body.depth)) ==
                        bits(operand(&drawn, lane, computed.depth));
            if (!same) {
                std::printf("SHADER %s: DIFF round %u lane %u: work on uniforms gives other bits\n",
                            name, r, lane);
                return 1;
            }
        }
        if (saves >= 0) {
            static struct sgx535_sim other;
            load(&other, &ir, &dead, in);
            if (!sgx535_sim_run(&other, dead_code.data(), (uint32_t)dead_code.size() / 2u)) {
                std::printf("SHADER %s: DIFF model of the alpha-dead body: %s\n", name,
                            other.error);
                return 1;
            }
            for (unsigned lane = 0; lane < 4; lane++)
                for (unsigned c = 0; c < 3; c++)
                    if (bits(operand(&sim, lane, body.color[c])) !=
                        bits(operand(&other, lane, dead.color[c]))) {
                        std::printf("SHADER %s: DIFF round %u lane %u comp %u: alpha-dead %g, %g\n",
                                    name, r, lane, c, operand(&other, lane, dead.color[c]),
                                    operand(&sim, lane, body.color[c]));
                        return 1;
                    }
        }
        for (unsigned lane = 0; lane < 4; lane++) {
            lanes++;
            if (interp.undefined[lane]) {
                undefined++;
                continue;
            }
            const bool killed = killed_by(body, sim.pixel[lane]);
            if (killed != interp.out.killed[lane]) {
                std::printf("SHADER %s: DIFF round %u lane %u: discard %d, NIR %d\n", name, r, lane,
                            killed, interp.out.killed[lane]);
                return 1;
            }
            if (killed)
                continue;
            for (unsigned c = 0; c < 4; c++) {
                static const unsigned shift[4] = {16, 8, 0, 24}; /* R, G, B, A in B8G8R8A8 */
                float got, want = interp.out.color[lane][c];
                bool agree;
                compared++;
                if (bytes) {
                    const unsigned byte = sim.pixel[lane].o[0] >> shift[c] & 0xffu;
                    const unsigned off = (unsigned)std::abs((int)byte - (int)unorm8(want));
                    got = (float)byte / 255.0f;
                    worst = std::fmax(worst, (float)off / 255.0f);
                    agree = off <= twice + (c < 3 ? body.fog : 0u);
                } else {
                    got = operand(&sim, lane, body.color[c]);
                    agree = close_enough(got, want, &worst);
                }
                if (!agree) {
                    std::printf("SHADER %s: DIFF round %u lane %u comp %u: %g, NIR %g\n", name, r,
                                lane, c, got, want);
                    return 1;
                }
            }
            if (interp.out.wrote_depth) {
                float got = operand(&sim, lane, body.depth);
                if (!close_enough(got, interp.out.depth[lane], &worst)) {
                    std::printf("SHADER %s: DIFF round %u lane %u depth: %g, NIR %g\n", name, r,
                                lane, got, interp.out.depth[lane]);
                    return 1;
                }
            }
        }
    }
    const bool few = !compared || 2u * undefined > lanes;
    std::printf("SHADER %s: %s ir %u, instructions %u, temps %u, pa %u, sa %u, %u values, "
                "worst relative error %.2e",
                name, few ? "DIFF too few lanes compared," : "OK", ir.count, body.instruction_count,
                body.temps, body.primary, body.constant_count, compared, (double)worst);
    if (computed.work.steps)
        std::printf(", %u steps on uniforms leave %u instructions, alike in %u rounds and the "
                    "program's in %u",
                    computed.work.steps, computed.instruction_count, worked, left);
    if (undefined)
        std::printf(", %u of %u lanes undefined (a NaN in NIR)", undefined, lanes);
    if (endless)
        std::printf(", %u rounds without an end (not run)", endless);
    std::printf("\n");
    return few;
}
