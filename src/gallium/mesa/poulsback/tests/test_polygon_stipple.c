// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* GL_POLYGON_STIPPLE (docs/internals/mesa/draw-state.md#polygon-stipple): the sampler unit its
 * pattern takes, the program variant with the pattern's discard, the pattern
 * texture and when it is written, the program a draw runs, and that the depth state
 * (the depth test, its function and write mask, stencil) refuses nothing. The context's own
 * stipple_prepare and draw_fragment run on a bare context with a fake screen and
 * fake transfers behind the context's own texture_map (map_texture in
 * poulsback_context_state.c: before a write into storage the open frame samples, the
 * storage is renamed or the frame submitted); the resource layer's current image,
 * rename and depth history are wrapped by a storage model; the variants are compiled by the
 * real fragment backend. Also the unit projector mask that is kept between binds, against every
 * state it is made from (unproj_kept), and the texel that GL_LINE_STIPPLE's variant reads
 * (line_variant). No GPU, GL or device.
 *
 * usage: poulsback-polygon-stipple */
#include "poulsback_context.c"
#include "nir_builder.h"
#include "sgx535_fs_nir.h"
#include "sgx535_texture_words.h"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* ---- the fake screen: one texture, its storages and its transfers counted ---- */
enum { STRIDE = 64, FILL = 0x5a, STORAGES = 4 };
static struct pipe_resource fake_texture;
/* The texture's storages, renames apart: TEXELS is the current one, which a map writes; the
 * earlier ones keep the bytes a frame that holds them reads. A storage's address stands for
 * its image. */
static uint8_t storage[STORAGES][32 * STRIDE];
static uint8_t *texels = storage[0];
static struct pipe_transfer fake_transfer = {.stride = STRIDE};
static unsigned creates, destroys, maps, unmaps, renames;
static bool create_fails, map_fails;
/* The resource layer refuses every rename (as with an open transfer, or no storage without a
 * wait), so a write into storage the open frame samples submits the frame; the rename cases
 * clear it. */
static bool rename_refused = true;
/* The texture stands for depth planes: the resource has no image, so nothing to rename. */
static bool planes;

static struct pipe_resource *fake_create(struct pipe_screen *screen,
                                         const struct pipe_resource *template)
{
    CHECK(template->target == PIPE_TEXTURE_2D && template->format == PIPE_FORMAT_A8_UNORM &&
          template->width0 == 32 && template->height0 == 32 && template->depth0 == 1 &&
          !template->last_level && template->bind == PIPE_BIND_SAMPLER_VIEW);
    if (create_fails)
        return NULL;
    creates++;
    texels = storage[0];
    fake_texture = *template;
    fake_texture.screen = screen;
    pipe_reference_init(&fake_texture.reference, 1);
    return &fake_texture;
}
static void fake_destroy(struct pipe_screen *screen, struct pipe_resource *r)
{
    CHECK(screen && r == &fake_texture);
    destroys++;
}
/* The resource layer's view of the texture (wrapped: the fake screen has no resource
 * domain). The current image is the current storage; a rename leaves the old storage and
 * its bytes to its holders and makes a new one current, with the same bytes unless the write
 * replaces them all. */
bool __wrap_poulsback_resource_current_image(struct pipe_resource *r,
                                             const struct poulsback_ws_image *image);
bool __wrap_poulsback_resource_current_image(struct pipe_resource *r,
                                             const struct poulsback_ws_image *image)
{
    CHECK(r == &fake_texture);
    return image == (const struct poulsback_ws_image *)texels;
}
int __wrap_poulsback_resource_texture_rename(struct pipe_resource *r, uint64_t budget, bool discard,
                                             uint64_t *charged);
int __wrap_poulsback_resource_texture_rename(struct pipe_resource *r, uint64_t budget, bool discard,
                                             uint64_t *charged)
{
    CHECK(r == &fake_texture && charged);
    if (planes)
        return -EINVAL;
    if (rename_refused || budget < sizeof(storage[0]))
        return -EOPNOTSUPP;
    CHECK(texels != storage[STORAGES - 1]);
    if (!discard)
        memcpy(texels + sizeof(storage[0]), texels, sizeof(storage[0]));
    texels += sizeof(storage[0]);
    *charged = sizeof(storage[0]);
    renames++;
    return 0;
}
/* The depth history that a map of the texture notes: the fake texture has no driver fields. */
static struct poulsback_depth_history wrap_depth_history;
struct poulsback_depth_history *__wrap_poulsback_resource_depth_history(struct pipe_resource *r);
struct poulsback_depth_history *__wrap_poulsback_resource_depth_history(struct pipe_resource *r)
{
    CHECK(r == &fake_texture);
    return &wrap_depth_history;
}
/* Whether the open frame reads the storage a write now goes into: it holds the current
 * image, or the planes. */
static bool frame_sees_write(const struct poulsback_context *c)
{
    for (uint32_t i = 0; i < c->frame_texture_count; i++)
        if (c->frame_texture[i] == &fake_texture &&
            (!c->frame_image[i] || c->frame_image[i] == (struct poulsback_ws_image *)texels))
            return true;
    return false;
}
/* The resource layer's map (the context's resource_map, under map_texture). A write
 * that the open frame would see is a failure: the storage has to be renamed or the frame
 * submitted first. */
static void *fake_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                      unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    CHECK(r == &fake_texture && !level && (usage & PIPE_MAP_WRITE) && !(usage & PIPE_MAP_READ) &&
          box->x == 0 && box->y == 0 && box->z == 0 && box->width == 32 && box->height == 32 &&
          box->depth == 1);
    CHECK(!frame_sees_write(ctx(p)));
    if (map_fails)
        return NULL;
    maps++;
    memset(texels, FILL, sizeof(storage[0]));
    *out = &fake_transfer;
    return texels;
}
static void fake_unmap(struct pipe_context *p, struct pipe_transfer *t)
{
    (void)p;
    CHECK(t == &fake_transfer);
    unmaps++;
}
/* The flush of an open frame, whose job reads the texels of the storage it holds as they
 * are now: SUBMITTED keeps those of its first hold (what its earliest stippled draw reads;
 * the current storage for a frame without one), and the frame's holds go. */
static unsigned flushes;
static uint8_t submitted[sizeof(storage[0])];
static uint32_t submitted_rows; /* the height mod 32 the texels were written for */
static void fake_flush(struct pipe_context *p, struct pipe_fence_handle **fence, unsigned flags)
{
    struct poulsback_context *c = ctx(p);
    CHECK(!fence && !flags && c->frame);
    flushes++;
    memcpy(submitted,
           c->frame_texture_count && c->frame_image[0] ? (const uint8_t *)c->frame_image[0]
                                                       : texels,
           sizeof(submitted));
    submitted_rows = c->stipple.rows;
    c->frame = false;
    while (c->frame_texture_count) {
        const uint32_t i = --c->frame_texture_count;
        c->frame_image[i] = NULL;
        c->frame_depth[i] = NULL;
        pipe_resource_reference(&c->frame_texture[i], NULL);
    }
}

/* ---- fragment programs: VAR0 passed through, plus a read of each unit in UNITS ---- */
static nir_def *read_unit(nir_builder *b, nir_def *uv, unsigned unit)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, uv, 2));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
/* What a program does beside its reads. */
enum work { NOTHING, GRADIENT, FINE_GRADIENT, LOOP };
static nir_shader *program(uint32_t units, enum work work)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "stipple");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_def *colour = uv;
    for (unsigned unit = 0; unit < 32; unit++)
        if (units >> unit & 1u)
            colour = nir_fadd(&b, colour, read_unit(&b, uv, unit));
    if (work == GRADIENT)
        colour = nir_ddx(&b, colour);
    if (work == FINE_GRADIENT)
        colour = nir_ddx_fine(&b, colour);
    if (work == LOOP) { /* each pixel leaves it by itself */
        nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
        nir_store_var(&b, sum, colour, 15);
        nir_loop *loop = nir_push_loop(&b);
        nir_def *so_far = nir_load_var(&b, sum);
        nir_break_if(&b, nir_flt(&b, nir_imm_float(&b, 1.0f), nir_channel(&b, so_far, 0)));
        nir_store_var(&b, sum, nir_fadd(&b, so_far, nir_imm_vec4(&b, .25f, .5f, .125f, .0625f)),
                      15);
        nir_pop_loop(&b, loop);
        colour = nir_load_var(&b, sum);
    }
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "stipple test program");
    return b.shader;
}

/* What the NIR of a program holds. */
static unsigned reads_of(const nir_shader *nir, unsigned unit)
{
    unsigned n = 0;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block) n +=
        instr->type == nir_instr_type_tex &&
        (unit == ~0u || nir_instr_as_tex(instr)->sampler_index == unit);
    return n;
}
static unsigned intrinsics_of(const nir_shader *nir, nir_intrinsic_op op)
{
    unsigned n = 0;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block) n +=
        instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == op;
    return n;
}
/* The backend's IR of a program: its reads, its discards and its sampler units. */
static void backend_of(const nir_shader *nir, unsigned *reads, unsigned *kills, uint32_t *units)
{
    struct sgx535_fs_nir *ir = calloc(1, sizeof(*ir));
    CHECK(ir && sgx535_fs_from_nir_reserved(SGX_USE_SGX535, nir, 0, ir) == SGX535_FS_OK);
    *reads = *kills = 0;
    for (uint32_t i = 0; i < ir->count; i++) {
        *reads += ir->ir[i].op == SGX535_FS_TEX;
        *kills += ir->ir[i].op == SGX535_FS_KILL;
    }
    *units = ir->sampler_mask;
    free(ir);
}

/* The textures of UNITS in STATE and TEXTURE (the pattern's is a twiddled 32x32 U8 texture, read
 * nearest and repeating). */
static void bind_units(uint32_t units, struct poulsback_fragment_texture *texture,
                       struct poulsback_fragment_state *state)
{
    struct sgx535_texture_layout layout;
    const struct sgx535_texture_sampler repeat = {
        .wrap = {SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    *state = (struct poulsback_fragment_state){
        .height = 32,
        .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        .isp = {.front_ccw = 1, .colormask = 15}};
    memset(texture, 0, SGX535_FS_MAX_SAMPLERS * sizeof(*texture));
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 32, 32, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    for (unsigned unit = 0; unit < SGX535_FS_MAX_SAMPLERS; unit++) {
        if (!(units >> unit & 1u))
            continue;
        texture[unit] = (struct poulsback_fragment_texture){
            .form = {.result = SGX535_FS_RESULT_U8,
                     .swizzle = {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
                                 SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_R}},
            .level0 = true,
            .handle = 100 + unit,
            .width = 32,
            .height = 32};
        CHECK(sgx535_texture_words(&layout, &repeat, &view, 0x50000000, &texture[unit].words) ==
              SGX535_TEXTURE_OK);
        state->texture[unit] = &texture[unit];
    }
}

/* A draw of F with the textures of UNITS: its USE instructions, and its temporaries in *TEMPS. */
static unsigned draw_cost(struct poulsback_fragment *f, uint32_t units, unsigned *temps)
{
    struct poulsback_fragment_texture texture[SGX535_FS_MAX_SAMPLERS];
    struct poulsback_fragment_state state;
    const char *why = NULL;
    bind_units(units, texture, &state);
    const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
    CHECK(bound && !why && bound->texture_bo_count == (unsigned)__builtin_popcount(units));
    *temps = bound->temps;
    return bound->instruction_count;
}

/* ---- the context ---- */
static struct pipe_screen screen = {.resource_create = fake_create,
                                    .resource_destroy = fake_destroy};
static struct state states[STATE_KINDS];

static struct poulsback_context *context(void)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    poulsback_context_state_init(c);
    /* texture_map stays the context's own wrapper (map_texture) over the resource layer's map,
     * which the fake replaces */
    CHECK(c->base.texture_map && c->resource_map && c->resource_map != c->base.texture_map);
    c->resource_map = fake_map;
    c->base.texture_unmap = fake_unmap;
    c->base.flush = fake_flush;
    c->fb.width = c->fb.height = 64;
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[RASTER].u.raster = (struct pipe_rasterizer_state){.poly_stipple_enable = 1};
    return c;
}
/* A bound fragment program of NIR (its backend a stand-in no draw here reads). */
static struct poulsback_fragment *const backend = (struct poulsback_fragment *)&states[BLEND];
static void bind_fragment(nir_shader *nir)
{
    poulsback_fragment_destroy(states[FS].u.fs.stipple[0].fragment);
    poulsback_fragment_destroy(states[FS].u.fs.stipple[1].fragment);
    ralloc_free(states[FS].u.fs.nir);
    memset(&states[FS], 0, sizeof(states[FS]));
    states[FS].kind = FS;
    states[FS].u.fs.nir = nir;
    states[FS].u.fs.backend = backend;
}
static void set_pattern(struct poulsback_context *c, const uint32_t pattern[32])
{
    struct pipe_poly_stipple s;
    memcpy(s.stipple, pattern, sizeof(s.stipple));
    c->base.set_polygon_stipple(&c->base, &s);
}
/* The texels hold PATTERN as a draw reads it: Gallium's window row R of the pattern is read at
 * texel row (height - 1 - R) mod 32 (ROWS = height mod 32), as gl_FragCoord is delivered with y
 * up; a clear texel keeps the fragment; nothing past the 32 texels of a row is written. */
static void check_texels(const uint8_t *texel, uint32_t rows, const uint32_t pattern[32])
{
    for (uint32_t r = 0; r < 32; r++)
        for (uint32_t x = 0; x < STRIDE; x++) {
            const uint32_t y = (rows - 1u - r) & 31u;
            if (x < 32)
                CHECK(texel[y * STRIDE + x] ==
                      (pattern[r] & (UINT32_C(0x80000000) >> x) ? 0 : 255));
            else
                CHECK(texel[y * STRIDE + x] == FILL);
        }
}
static void check_texture(const struct poulsback_context *c, const uint32_t pattern[32])
{
    check_texels(texels, c->fb.height & 31u, pattern);
}

static void unit_choice(void)
{
    /* the lowest unit below the limit that the program does not read */
    static const struct {
        uint32_t read;
        unsigned limit, unit;
    } rows[] = {{0, 8, 0},     {0x1, 8, 1},     {0x7, 8, 3},      {0x2, 8, 0},     {0x1d, 8, 1},
                {0x7f, 8, 7},  {0xff, 8, 8},    {0xf, 4, 4},      {0xff00, 8, 0},  {0x1fe, 8, 0},
                {0x1ff, 8, 8}, {0x10000, 8, 0}, {0x7fff, 16, 15}, {0xffff, 16, 16}};
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        nir_shader *nir = program(rows[i].read, NOTHING);
        CHECK(poulsback_nir_stipple_unit(nir, rows[i].limit) == rows[i].unit);
        ralloc_free(nir);
    }
    /* a read on a unit past what a bitmask holds hides none */
    nir_shader *nir = program(0x1, NOTHING);
    nir_foreach_instr(instr, nir_start_block(nir_shader_get_entrypoint(
                                 nir))) if (instr->type == nir_instr_type_tex)
        nir_instr_as_tex(instr)
            ->sampler_index = 40;
    CHECK(poulsback_nir_stipple_unit(nir, 8) == 0);
    ralloc_free(nir);
    /* every element of an array of samplers is read, though its read names the first alone */
    nir = program(0x1, NOTHING);
    nir->info.textures_used[0] = 0xf;
    CHECK(poulsback_nir_stipple_unit(nir, 8) == 4);
    ralloc_free(nir);
}

/* The variant: one read more, on the chosen unit and first in the entry block, a discard on it, and the
 * window position it reads; the program it is made from is left as it was. */
static void variants(void)
{
    static const struct {
        uint32_t read;
        unsigned unit;
    } rows[] = {{0, 0}, {0x1, 1}, {0x1, 5}, {0x5, 1}, {0x7f, 7}};
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        nir_shader *nir = program(rows[i].read, NOTHING);
        const unsigned reads = reads_of(nir, ~0u);
        unsigned base_reads, base_kills, variant_reads, variant_kills;
        uint32_t base_units, variant_units;
        backend_of(nir, &base_reads, &base_kills, &base_units);
        nir_shader *variant = poulsback_nir_stipple_fragment(nir, rows[i].unit, false);
        CHECK(variant && reads_of(nir, ~0u) == reads &&
              !intrinsics_of(nir, nir_intrinsic_terminate_if) &&
              !intrinsics_of(nir, nir_intrinsic_demote_if));
        CHECK(reads_of(variant, ~0u) == reads + 1 && reads_of(variant, rows[i].unit) == 1);
        for (unsigned unit = 0; unit < 32; unit++)
            CHECK(reads_of(variant, unit) == (rows[i].read >> unit & 1u) + (unit == rows[i].unit));
        CHECK(intrinsics_of(variant, nir_intrinsic_terminate_if) +
                  intrinsics_of(variant, nir_intrinsic_demote_if) ==
              1);
        CHECK(intrinsics_of(variant, nir_intrinsic_load_frag_coord) == 1);
        /* the pattern's read is the entry block's first, on 2D coordinates alone */
        nir_foreach_instr(instr, nir_start_block(nir_shader_get_entrypoint(variant)))
        {
            if (instr->type != nir_instr_type_tex)
                continue;
            const nir_tex_instr *tex = nir_instr_as_tex(instr);
            CHECK(tex->sampler_index == rows[i].unit && tex->texture_index == rows[i].unit &&
                  tex->num_srcs == 1 && tex->coord_components == 2 &&
                  tex->sampler_dim == GLSL_SAMPLER_DIM_2D && tex->op == nir_texop_tex);
            break;
        }
        /* and the backend takes it: one read and one discard more, one unit more */
        backend_of(variant, &variant_reads, &variant_kills, &variant_units);
        CHECK(base_kills == 0 && variant_kills == 1 && variant_reads == base_reads + 1);
        CHECK(base_units == rows[i].read && variant_units == (rows[i].read | 1u << rows[i].unit));
        ralloc_free(variant);
        ralloc_free(nir);
    }
}

/* Makes the window position and the line's numbers constants (DATA: seven floats). */
static bool fragment_values(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    const float *from = data;
    if (in->intrinsic == nir_intrinsic_load_interpolated_input &&
        nir_intrinsic_io_semantics(in).location == POULSBACK_LINE_PATTERN)
        from += 4 + nir_intrinsic_component(in);
    else if (in->intrinsic != nir_intrinsic_load_frag_coord)
        return false;
    nir_def *value[4];
    b->cursor = nir_after_instr(&in->instr);
    for (unsigned k = 0; k < in->def.num_components; k++)
        value[k] = nir_imm_float(b, from[k]);
    nir_def_rewrite_uses(&in->def, nir_vec(b, value, in->def.num_components));
    return true;
}
/* A line's variant reads the pattern in row 0, at the middle of the texel that the line's three
 * numbers count at the fragment, and the backend takes it beside the program's own inputs. */
static void line_variant(void)
{
    static const float v[][7] = {{10.5f, 20.5f, 0, 1, 1, 0, -10},
                                 {10.5f, 20.5f, 0, 1, 0, 1, -10},
                                 {200.5f, 3.5f, 0, 1, -0.5f, 0, 101.5f},
                                 {2047.5f, 7.5f, 0, 1, 0.00390625f, 0, 15},
                                 {11.5f, 30.5f, 0, 1, 0, -1.0f / 3, 31.0f / 3}};
    static const unsigned texel[] = {0, 10, 1, 22, 0};
    nir_shader *nir = program(0x5, NOTHING);
    nir_shader *variant = poulsback_nir_stipple_fragment(nir, 1, true);
    unsigned reads, kills;
    uint32_t units;
    backend_of(variant, &reads, &kills, &units);
    CHECK(units == 0x7 && kills == 1);
    for (unsigned i = 0; i < ARRAY_SIZE(v); i++) {
        nir_shader *s = nir_shader_clone(NULL, variant);
        float values[7];
        bool found = false;
        memcpy(values, v[i], sizeof(values));
        NIR_PASS(_, s, nir_shader_intrinsics_pass, fragment_values, nir_metadata_control_flow,
                 values);
        NIR_PASS(_, s, nir_opt_copy_prop);
        NIR_PASS(_, s, nir_opt_constant_folding);
        nir_foreach_instr(instr, nir_start_block(nir_shader_get_entrypoint(s)))
        {
            if (instr->type != nir_instr_type_tex || nir_instr_as_tex(instr)->sampler_index != 1)
                continue;
            const nir_src at = nir_instr_as_tex(instr)->src[0].src;
            CHECK(nir_src_is_const(at) && nir_src_comp_as_float(at, 1) == 0.5 / 32 &&
                  nir_src_comp_as_float(at, 0) == (texel[i] + 0.5) / 32);
            found = true;
        }
        CHECK(found);
        ralloc_free(s);
    }
    ralloc_free(variant);
    ralloc_free(nir);
}

/* What the pattern's read costs each fragment, from the backend's own words. */
static void costs(void)
{
    static const uint32_t read[] = {0, 0x1, 0x7, 0x7fff, 0};
    for (unsigned i = 0; i < ARRAY_SIZE(read); i++) {
        const char *why = NULL;
        const bool loop = i == ARRAY_SIZE(read) - 1u;
        nir_shader *nir = program(read[i], loop ? LOOP : NOTHING);
        const unsigned unit = poulsback_nir_stipple_unit(nir, POULSBACK_FRAME_FRAGMENT_TEXTURES);
        nir_shader *lowered = poulsback_nir_stipple_fragment(nir, unit, false);
        struct poulsback_fragment *base = poulsback_fragment_create(SGX_USE_SGX535, nir, &why);
        struct poulsback_fragment *stippled =
            poulsback_fragment_create(SGX_USE_SGX535, lowered, &why);
        unsigned base_temps, stipple_temps;
        CHECK(base && stippled);
        const unsigned base_words = draw_cost(base, read[i], &base_temps);
        const unsigned stipple_words = draw_cost(stippled, read[i] | 1u << unit, &stipple_temps);
        CHECK(poulsback_fragment_samplers(base) == read[i] &&
              poulsback_fragment_samplers(stippled) == (read[i] | 1u << unit));
        printf(
            "stipple cost, %u texture reads%s: %u -> %u USE instructions (+%u), %u -> %u temporaries\n",
            (unsigned)__builtin_popcount(read[i]), loop ? " and a loop" : "", base_words,
            stipple_words, stipple_words - base_words, base_temps, stipple_temps);
        /* the window position, one dependent read and a discard: a few instructions */
        CHECK(stipple_words > base_words && stipple_words <= base_words + 16 &&
              stipple_temps <= base_temps + 6);
        poulsback_fragment_destroy(stippled);
        poulsback_fragment_destroy(base);
        ralloc_free(lowered);
        ralloc_free(nir);
    }
}

/* A draw of a program that reads all sixteen units, each another texture: every one is in the
 * draw's list (draw_cost). So is a texture that alone differs from the last draw's, on each unit in
 * turn; a draw with the same ones is the last draw again. */
static void every_unit(void)
{
    struct poulsback_fragment_texture texture[SGX535_FS_MAX_SAMPLERS];
    struct poulsback_fragment_state state;
    const struct poulsback_frame_fragment *bound;
    const char *why = NULL;
    nir_shader *nir = program(0xffff, NOTHING);
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, nir, &why);
    unsigned temps;
    CHECK(f && !why);
    printf("sixteen textures: %u USE instructions, ", draw_cost(f, 0xffff, &temps));
    printf("%u temporaries\n", temps);
    bind_units(0xffff, texture, &state);
    CHECK((bound = poulsback_fragment_draw(f, &state, &why)));
    for (unsigned unit = 0; unit < 16; unit++) {
        const uint64_t generation = bound->generation;
        unsigned listed = 0;
        CHECK((bound = poulsback_fragment_draw(f, &state, &why)) &&
              bound->generation == generation);
        texture[unit].handle = 200 + unit;
        CHECK((bound = poulsback_fragment_draw(f, &state, &why)) &&
              bound->generation != generation && bound->texture_bo_count == 16);
        for (uint32_t i = 0; i < bound->texture_bo_count; i++)
            listed += bound->texture_bo[i] == 200 + unit;
        CHECK(listed == 1);
    }
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
}

static void draws(void)
{
    static const enum mesa_prim polygons[] = {MESA_PRIM_TRIANGLES,    MESA_PRIM_TRIANGLE_STRIP,
                                              MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
                                              MESA_PRIM_QUAD_STRIP,   MESA_PRIM_POLYGON};
    static const enum mesa_prim others[] = {MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_LOOP,
                                            MESA_PRIM_LINE_STRIP};
    uint32_t diagonal[32], bars[32], odd[32];
    for (uint32_t i = 0; i < 32; i++) {
        diagonal[i] = UINT32_C(0x80000000) >> i; /* row I keeps column I */
        bars[i] = i & 1u ? 0xffffffffu : 0;
        odd[i] = 0x0f0f0f0fu ^ (i * 0x01010101u);
    }
    struct poulsback_context *c = context();
    struct pipe_rasterizer_state *raster = &states[RASTER].u.raster;
    bind_fragment(program(0, NOTHING));
    set_pattern(c, diagonal);

    /* no stipple on a draw it does not apply to: nothing is made or written */
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++) {
        CHECK(stipple_prepare(c, others[i]) && draw_fragment(c, others[i]) == backend);
        CHECK(!states[FS].u.fs.stipple[0].tried && !creates && !maps && !c->stipple.texture);
    }
    raster->poly_stipple_enable = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(polygons); i++) {
        CHECK(stipple_prepare(c, polygons[i]) && draw_fragment(c, polygons[i]) == backend);
        CHECK(!states[FS].u.fs.stipple[0].tried && !creates && !maps && !c->stipple.texture);
    }
    raster->poly_stipple_enable = 1;
    /* nor where the faces are drawn as lines or points; a culled face does not count */
    for (unsigned fill = PIPE_POLYGON_MODE_LINE; fill <= PIPE_POLYGON_MODE_POINT; fill++) {
        raster->fill_front = raster->fill_back = fill;
        CHECK(stipple_prepare(c, MESA_PRIM_QUADS) && draw_fragment(c, MESA_PRIM_QUADS) == backend);
        CHECK(!states[FS].u.fs.stipple[0].tried && !creates && !maps && !c->stipple.texture);
        raster->fill_front = PIPE_POLYGON_MODE_FILL, raster->cull_face = PIPE_FACE_BACK;
        CHECK(stippled(c, MESA_PRIM_QUADS));
        raster->cull_face = PIPE_FACE_NONE;
    }
    raster->fill_back = PIPE_POLYGON_MODE_FILL;

    /* the first stippled draw makes the variant on the free unit and writes the texture */
    CHECK(!maps && !c->stipple.current);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
    CHECK(states[FS].u.fs.stipple[0].tried && states[FS].u.fs.stipple[0].fragment &&
          !states[FS].u.fs.stipple_unit &&
          poulsback_fragment_samplers(states[FS].u.fs.stipple[0].fragment) == 1);
    CHECK(creates == 1 && maps == 1 && unmaps == 1 && c->stipple.texture == &fake_texture);
    check_texture(c, diagonal);
    for (unsigned i = 0; i < ARRAY_SIZE(polygons); i++)
        CHECK(stipple_prepare(c, polygons[i]) &&
              draw_fragment(c, polygons[i]) == states[FS].u.fs.stipple[0].fragment);
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++)
        CHECK(stipple_prepare(c, others[i]) && draw_fragment(c, others[i]) == backend);
    CHECK(creates == 1 && maps == 1);

    /* written again only when the pattern or the height mod 32 changed */
    set_pattern(c, diagonal);
    CHECK(c->stipple.current && stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 1);
    set_pattern(c, bars);
    CHECK(!c->stipple.current && maps == 1); /* not at the setter: at the draw */
    set_pattern(c, odd);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 2 && unmaps == 2);
    check_texture(c, odd);
    c->fb.height = 96; /* 0 mod 32, as 64 */
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 2);
    c->fb.width = 17; /* the width is not read */
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 2);
    c->fb.height = 101; /* 5 mod 32 */
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 3);
    check_texture(c, odd);
    c->fb.height = 100;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 4);
    check_texture(c, odd);
    c->fb.height = 33;
    set_pattern(c, diagonal);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == 5 && creates == 1);
    check_texture(c, diagonal);
    /* a draw of lines under a changed pattern writes nothing */
    set_pattern(c, bars);
    CHECK(stipple_prepare(c, MESA_PRIM_LINES) && stipple_prepare(c, MESA_PRIM_POINTS) && maps == 5);

    /* another program: its own variant on its own free unit, the texture is shared */
    bind_fragment(program(0x1, NOTHING));
    CHECK(stipple_prepare(c, MESA_PRIM_QUADS) && maps == 6 && creates == 1);
    CHECK(states[FS].u.fs.stipple[0].fragment && states[FS].u.fs.stipple_unit == 1 &&
          poulsback_fragment_samplers(states[FS].u.fs.stipple[0].fragment) == 0x3);
    check_texture(c, bars);
    bind_fragment(program(0x2, NOTHING));
    CHECK(stipple_prepare(c, MESA_PRIM_QUADS) && maps == 6);
    CHECK(states[FS].u.fs.stipple[0].fragment && states[FS].u.fs.stipple_unit == 0 &&
          poulsback_fragment_samplers(states[FS].u.fs.stipple[0].fragment) == 0x3);

    /* no unit left: refused by name, once decided; lines and points still draw */
    bind_fragment(program(0xffff, NOTHING));
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_TRIANGLES) &&
          !strcmp(c->refusal, "polygon stipple sampler") && !states[FS].u.fs.stipple[0].fragment &&
          states[FS].u.fs.stipple[0].tried && maps == 6);
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_POLYGON) && !strcmp(c->refusal, "polygon stipple sampler"));
    c->refusal = NULL;
    CHECK(stipple_prepare(c, MESA_PRIM_LINES) && stipple_prepare(c, MESA_PRIM_POINTS) &&
          !c->refusal);
    raster->poly_stipple_enable = 0;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && !c->refusal);
    raster->poly_stipple_enable = 1;
    raster->line_stipple_enable = 1;
    CHECK(!stipple_prepare(c, MESA_PRIM_LINES) && !strcmp(c->refusal, "line stipple sampler") &&
          !states[FS].u.fs.stipple[1].fragment && maps == 6);
    raster->line_stipple_enable = 0;
    /* fifteen reads leave one */
    bind_fragment(program(0x7fff, NOTHING));
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && states[FS].u.fs.stipple_unit == 15 &&
          poulsback_fragment_samplers(states[FS].u.fs.stipple[0].fragment) == 0xffff && maps == 6);
    /* a program that reads every unit GL reports: the pattern takes the one past them */
    bind_fragment(program(0xff, NOTHING));
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && states[FS].u.fs.stipple_unit == 8 &&
          poulsback_fragment_samplers(states[FS].u.fs.stipple[0].fragment) == 0x1ff && maps == 6);

    /* a program with a gradient */
    bind_fragment(program(0, GRADIENT));
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && states[FS].u.fs.stipple[0].fragment);

    /* a program that the backend refuses, by name */
    bind_fragment(program(0, FINE_GRADIENT));
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_TRIANGLES) &&
          !strcmp(c->refusal, "polygon stipple: derivatives") &&
          !states[FS].u.fs.stipple[0].fragment);
    CHECK(stipple_prepare(c, MESA_PRIM_LINES));

    /* a texture that cannot be made or written: refused by name, tried again at the next draw */
    bind_fragment(program(0, NOTHING));
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == 1);
    c->stipple.current = false;
    create_fails = true;
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_TRIANGLES) &&
          !strcmp(c->refusal, "polygon stipple texture") && !c->stipple.texture &&
          !c->stipple.current);
    create_fails = false;
    map_fails = true;
    c->refusal = NULL;
    const unsigned made = creates, written = maps;
    CHECK(!stipple_prepare(c, MESA_PRIM_TRIANGLES) &&
          !strcmp(c->refusal, "polygon stipple texture") && creates == made + 1 &&
          maps == written && !c->stipple.current);
    map_fails = false;
    c->refusal = NULL;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && !c->refusal && creates == made + 1 &&
          maps == written + 1 && c->stipple.current);
    check_texture(c, bars);
    /* the same for a line's pattern, under its own name */
    raster->line_stipple_enable = 1, raster->line_stipple_pattern = 0x00ff;
    map_fails = true;
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_LINES) && !strcmp(c->refusal, "line stipple texture") &&
          maps == written + 1);
    map_fails = false;
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == 2);
    c->stipple.current = false;
    create_fails = true;
    c->refusal = NULL;
    CHECK(!stipple_prepare(c, MESA_PRIM_LINES) && !strcmp(c->refusal, "line stipple texture") &&
          !c->stipple.texture);
    create_fails = false;
    raster->line_stipple_enable = 0;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == written + 2);
    /* a wide window's stage takes the window's row phase (gl_FragCoord is the window's), not the
     * stage's height */
    c->wide.active = true;
    c->wide.view.height = (c->fb.height & ~31u) + 64u + ((c->fb.height + 5u) & 31u);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == written + 3);
    check_texels(texels, c->wide.view.height & 31u, bars);
    c->wide.active = false;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && maps == written + 4);
    check_texture(c, bars);

    /* the pattern's texture is the context's: released with it */
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == 3);
    bind_fragment(NULL);
    free(c);
}

/* The rest of a stippled draw once stipple_prepare has written its pattern: the frame is
 * open and holds the pattern texture's current storage, which it samples
 * (poulsback_context_stipple_capture's capture, adopted by the frame; once per storage, as
 * the frame holds it). */
static void stippled_draw(struct poulsback_context *c)
{
    c->frame = true;
    if (!frame_sees_write(c)) {
        struct poulsback_texture_capture capture = {.count = 1,
                                                    .image = {(struct poulsback_ws_image *)texels}};
        pipe_resource_reference(&capture.resource[0], c->stipple.texture);
        CHECK(!poulsback_context_texture_capture_adopt(c, &capture) && !capture.count);
    }
}

/* The pattern changes in the middle of a frame, between a draw that sampled the old one and
 * the next draw, and the storage cannot be renamed: the write goes through the context's own
 * texture_map, which submits the frame first, so the first draw reads the old pattern and
 * the second the new. Removing that flush (sampled_write's in poulsback_context_state.c)
 * fails here: fake_map refuses a write that an open frame would see, and SUBMITTED would hold
 * the new pattern. */
static void mid_frame(void)
{
    uint32_t first[32], second[32], third[32];
    for (uint32_t i = 0; i < 32; i++) {
        first[i] = UINT32_C(0x80000000) >> i;
        second[i] = i & 1u ? 0xffffffffu : 0;
        third[i] = 0xaaaaaaaau ^ (i * 0x01010101u);
    }
    struct poulsback_context *c = context();
    const unsigned base = flushes, made = destroys;
    bind_fragment(program(0, NOTHING));

    /* the first stippled draw: no frame is open, so nothing is submitted for the write */
    set_pattern(c, first);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && !c->frame && flushes == base);
    check_texture(c, first);
    stippled_draw(c);
    CHECK(c->frame && poulsback_context_samples(c, c->stipple.texture));

    /* the same pattern again, and lines under a new one: no write, so the frame stays open */
    set_pattern(c, first);
    CHECK(stipple_prepare(c, MESA_PRIM_QUADS) && c->frame && flushes == base);
    set_pattern(c, second);
    CHECK(stipple_prepare(c, MESA_PRIM_LINES) && stipple_prepare(c, MESA_PRIM_POINTS) && c->frame &&
          flushes == base);
    check_texture(c, first);

    /* the next polygon under the new pattern: the open frame is submitted with the old texels,
     * then the texture is written, before the frame opens again */
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
    CHECK(flushes == base + 1 && !c->frame && !c->frame_texture_count);
    check_texels(submitted, submitted_rows, first);
    CHECK(submitted_rows == 0);
    check_texture(c, second);
    stippled_draw(c);
    CHECK(c->frame && poulsback_context_samples(c, c->stipple.texture));
    CHECK(stipple_prepare(c, MESA_PRIM_POLYGON) && flushes == base + 1 && c->frame);

    /* the framebuffer height mod 32 changes under a frame that samples the pattern: the same */
    c->fb.height = 70;
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
    CHECK(flushes == base + 2 && !c->frame);
    check_texels(submitted, submitted_rows, second); /* written for 64 rows */
    CHECK(submitted_rows == 0);
    check_texture(c, second); /* and now for 70 */
    stippled_draw(c);
    c->base.flush(&c->base, NULL, 0);
    CHECK(flushes == base + 3 && submitted_rows == 6);
    check_texels(submitted, submitted_rows, second);

    /* a frame that does not sample the pattern is no reason to submit it */
    c->frame = true;
    set_pattern(c, third);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && c->frame && flushes == base + 3);
    check_texture(c, third);
    stippled_draw(c);
    c->base.flush(&c->base, NULL, 0);
    CHECK(flushes == base + 4 && !c->frame);
    check_texels(submitted, submitted_rows, third);

    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == made + 1);
    bind_fragment(NULL);
    free(c);
}

/* The same change when the storage can be renamed: the write takes new storage and the
 * frame stays open, its earlier draw reading the old pattern from the storage it holds and
 * the next draw the new one. A later write that the frame does not yet sample goes into the
 * same new storage. */
static void mid_frame_renamed(void)
{
    uint32_t first[32], second[32], third[32];
    for (uint32_t i = 0; i < 32; i++) {
        first[i] = UINT32_C(0x80000000) >> i;
        second[i] = i & 1u ? 0xffffffffu : 0;
        third[i] = 0xaaaaaaaau ^ (i * 0x01010101u);
    }
    struct poulsback_context *c = context();
    const unsigned base = flushes, renamed = renames, made = destroys;
    bind_fragment(program(0, NOTHING));
    rename_refused = false;

    set_pattern(c, first);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && texels == storage[0]);
    stippled_draw(c);
    set_pattern(c, second);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
    CHECK(c->frame && flushes == base && renames == renamed + 1 && texels == storage[1]);
    CHECK(c->frame_texture_count == 1 && c->frame_renamed_bytes == sizeof(storage[0]));
    check_texels(storage[0], 0, first);
    check_texture(c, second);

    /* not sampled since the rename: no second rename, the same storage is written again */
    set_pattern(c, third);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
    CHECK(c->frame && flushes == base && renames == renamed + 1 && texels == storage[1]);
    check_texels(storage[0], 0, first);
    check_texture(c, third);

    /* the next draw holds the new storage beside the old; the job reads both */
    stippled_draw(c);
    CHECK(c->frame_texture_count == 2 && poulsback_context_samples(c, c->stipple.texture));
    c->base.flush(&c->base, NULL, 0);
    CHECK(flushes == base + 1 && !c->frame && !c->frame_texture_count);
    check_texels(submitted, submitted_rows, first);
    check_texture(c, third);

    rename_refused = true;
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == made + 1);
    bind_fragment(NULL);
    free(c);
}

/* A texture the open frame samples through depth planes is held without an image
 * (poulsback_context_textures.c, the depth texture's capture), and planes are never renamed:
 * a write map of it submits the frame first, whatever the resource layer would rename. */
static void planes_write(void)
{
    static const uint32_t pattern[32] = {0};
    const struct pipe_box box = {.width = 32, .height = 32, .depth = 1};
    struct pipe_transfer *transfer = NULL;
    struct poulsback_context *c = context();
    const unsigned base = flushes, renamed = renames, made = destroys;
    bind_fragment(program(0, NOTHING));
    set_pattern(c, pattern);
    CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && c->stipple.texture == &fake_texture);
    rename_refused = false;
    planes = true;

    struct poulsback_texture_capture capture = {
        .count = 1, .depth = {(struct poulsback_ws_depth *)&fake_transfer}};
    pipe_resource_reference(&capture.resource[0], &fake_texture);
    CHECK(!poulsback_context_texture_capture_adopt(c, &capture) && !capture.count);
    c->frame = true;
    CHECK(poulsback_context_samples(c, &fake_texture) && frame_sees_write(c));
    CHECK(c->base.texture_map(&c->base, &fake_texture, 0, PIPE_MAP_WRITE, &box, &transfer) ==
          texels);
    c->base.texture_unmap(&c->base, transfer);
    CHECK(flushes == base + 1 && !c->frame && !c->frame_texture_count && renames == renamed);

    planes = false;
    rename_refused = true;
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == made + 1);
    bind_fragment(NULL);
    free(c);
}

/* One stippled draw of MODE under the context's current depth state is drawn through the
 * program's variant: not refused, the variant made once for the program (VARIANT, the one its
 * earlier draws used, NULL at its first draw), the pattern texture made and written once
 * (since MADE and WRITTEN), the texels as PATTERN holds them. */
static void through_variant(struct poulsback_context *c, enum mesa_prim mode,
                            const struct poulsback_fragment *variant, const uint32_t pattern[32],
                            unsigned made, unsigned written)
{
    c->refusal = NULL;
    CHECK(stipple_prepare(c, mode) && !c->refusal);
    CHECK(states[FS].u.fs.stipple[0].tried && states[FS].u.fs.stipple[0].fragment &&
          (!variant || states[FS].u.fs.stipple[0].fragment == variant) &&
          draw_fragment(c, mode) == states[FS].u.fs.stipple[0].fragment);
    CHECK(creates == made + 1 && maps == written + 1 && c->stipple.current);
    if (!variant) /* the texels are written once: read once, at the program's first draw */
        check_texture(c, pattern);
}

/* A stippled polygon draw with the depth test on is not refused, whatever the depth function
 * and write mask: the variant is a discard program, and its survivors get their depth
 * right. The draw goes through the
 * variant exactly as with the depth test off, with stencil on or with the depth write mask: the
 * variant is made once per program, the pattern written once, and a program with no free
 * sampler unit is still refused by its own reason. Lines and points ignore the stipple flag and
 * stipple off draws unchanged, under any depth state.
 *
 * The test catches that refusal: putting it back into stipple_prepare, before
 * the test of stipple[lines].tried,
 *     if (c->bound[DEPTH] && c->bound[DEPTH]->u.depth.depth_enabled)
 *         return refused(c, "polygon stipple with depth");
 * fails this test at through_variant's first CHECK (the first stippled draw with depth on). */
static void with_depth(void)
{
    static const enum mesa_prim polygons[] = {MESA_PRIM_TRIANGLES,    MESA_PRIM_TRIANGLE_STRIP,
                                              MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
                                              MESA_PRIM_QUAD_STRIP,   MESA_PRIM_POLYGON};
    static const enum mesa_prim others[] = {MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_LOOP,
                                            MESA_PRIM_LINE_STRIP};
    uint32_t first[32], second[32];
    for (uint32_t i = 0; i < 32; i++) {
        first[i] = UINT32_C(0x80000000) >> i;
        second[i] = i & 1u ? 0xffffffffu : 0;
    }
    struct poulsback_context *c = context();
    struct pipe_depth_stencil_alpha_state *depth = &states[DEPTH].u.depth;
    struct pipe_rasterizer_state *raster = &states[RASTER].u.raster;
    const unsigned made = creates, written = maps, base = flushes, released = destroys;
    memset(depth, 0, sizeof(*depth));
    bind_fragment(program(0, NOTHING));
    set_pattern(c, first);

    /* depth test on, any function and write mask: lines and points ignore the stipple flag (not
     * refused, nothing made) and polygons without the flag run the program unchanged */
    for (unsigned func = PIPE_FUNC_NEVER; func <= PIPE_FUNC_ALWAYS; func++)
        for (unsigned write = 0; write < 2; write++) {
            depth->depth_enabled = 1;
            depth->depth_func = func;
            depth->depth_writemask = write;
            c->refusal = NULL;
            for (unsigned i = 0; i < ARRAY_SIZE(others); i++)
                CHECK(stipple_prepare(c, others[i]) && !c->refusal &&
                      draw_fragment(c, others[i]) == backend);
            raster->poly_stipple_enable = 0;
            for (unsigned i = 0; i < ARRAY_SIZE(polygons); i++)
                CHECK(stipple_prepare(c, polygons[i]) && !c->refusal &&
                      draw_fragment(c, polygons[i]) == backend);
            raster->poly_stipple_enable = 1;
            CHECK(!states[FS].u.fs.stipple[0].tried && creates == made && maps == written &&
                  !c->stipple.texture && flushes == base);
        }

    /* depth test on, any function and write mask, every polygon primitive: not refused, drawn
     * through the variant; the first draw makes it and writes the pattern, no other does */
    {
        const struct poulsback_fragment *variant = NULL;
        for (unsigned func = PIPE_FUNC_NEVER; func <= PIPE_FUNC_ALWAYS; func++)
            for (unsigned write = 0; write < 2; write++)
                for (unsigned i = 0; i < ARRAY_SIZE(polygons); i++) {
                    depth->depth_enabled = 1;
                    depth->depth_func = func;
                    depth->depth_writemask = write;
                    through_variant(c, polygons[i], variant, first, made, written);
                    variant = states[FS].u.fs.stipple[0].fragment;
                    CHECK(flushes == base);
                }
        CHECK(creates == made + 1 && maps == written + 1 && c->stipple.texture == &fake_texture);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++)
        CHECK(stipple_prepare(c, others[i]) && draw_fragment(c, others[i]) == backend);

    /* the program that has no free unit is refused by its own reason with the depth test on, as
     * with it off: once decided, the pattern left as written */
    depth->depth_enabled = 1;
    depth->depth_func = PIPE_FUNC_LESS;
    depth->depth_writemask = 1;
    bind_fragment(program(0xffff, NOTHING));
    for (unsigned i = 0; i < ARRAY_SIZE(polygons); i++) {
        c->refusal = NULL;
        CHECK(!stipple_prepare(c, polygons[i]) && c->refusal &&
              !strcmp(c->refusal, "polygon stipple sampler") &&
              !states[FS].u.fs.stipple[0].fragment && states[FS].u.fs.stipple[0].tried &&
              maps == written + 1);
    }
    c->refusal = NULL;
    CHECK(stipple_prepare(c, MESA_PRIM_LINES) && stipple_prepare(c, MESA_PRIM_POINTS) &&
          !c->refusal);
    bind_fragment(program(0, NOTHING));

    /* depth test off: drawn through the variant too, the depth write mask and stencil on or not;
     * the program is new, its variant is made once, the pattern is as written */
    {
        const struct poulsback_fragment *variant = NULL;
        for (unsigned variants = 0; variants < 3; variants++) {
            memset(depth, 0, sizeof(*depth));
            depth->depth_func = PIPE_FUNC_LESS;
            depth->depth_writemask = variants == 1;
            depth->stencil[0].enabled = depth->stencil[1].enabled = variants == 2;
            through_variant(c, MESA_PRIM_TRIANGLES, variant, first, made, written);
            variant = states[FS].u.fs.stipple[0].fragment;
            CHECK(draw_fragment(c, MESA_PRIM_QUADS) == variant);
        }
        /* depth and stencil together */
        depth->depth_enabled = 1;
        depth->stencil[0].enabled = depth->stencil[1].enabled = 1;
        through_variant(c, MESA_PRIM_POLYGON, variant, first, made, written);
    }

    /* depth turned on in the middle of a frame that samples the pattern, under a new pattern:
     * the draw is not refused, so the open frame is submitted with the old texels and the
     * pattern written, as with the depth test off */
    memset(depth, 0, sizeof(*depth));
    stippled_draw(c);
    CHECK(c->frame && poulsback_context_samples(c, c->stipple.texture));
    set_pattern(c, second);
    depth->depth_enabled = 1;
    depth->depth_func = PIPE_FUNC_LEQUAL;
    depth->depth_writemask = 1;
    {
        const unsigned flushed = flushes, mapped = maps;
        c->refusal = NULL;
        CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        CHECK(flushes == flushed + 1 && !c->frame && maps == mapped + 1 && c->stipple.current);
        check_texels(submitted, submitted_rows, first); /* the frame was submitted with the old */
        check_texture(c, second);
        stippled_draw(c);
        CHECK(stipple_prepare(c, MESA_PRIM_QUADS) && flushes == flushed + 1 && c->frame &&
              maps == mapped + 1);
        c->base.flush(&c->base, NULL, 0); /* the frame lets go of the texture */
        CHECK(flushes == flushed + 2 && !c->frame);
        check_texels(submitted, submitted_rows, second);
    }

    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == released + 1);
    memset(depth, 0, sizeof(*depth));
    bind_fragment(NULL);
    free(c);
}

/* The pattern's orientation against texels written out by hand, not by the formula the
 * implementation and check_texels share (texel row (height - 1 - R) mod 32 for the
 * pattern's row R). The pattern keeps three texels: row 0 column 0 (bit 31), row 1 column 31
 * (bit 0) and row 31 column 16 (bit 15); everything else discards (255). A fragment of the
 * window row R from the top has gl_FragCoord.y = height - R - 1/2, so it reads texel row
 * floor(height - R - 1/2) mod 32:
 *   height 161 (the piglit window is 160x161; 161 & 31 == 1): row 0 reads 160 mod 32 = 0,
 *     row 1 reads 159 mod 32 = 31, row 31 reads 129 mod 32 = 1;
 *   height 160 (& 31 == 0): row 0 reads 159 mod 32 = 31, row 1 reads 158 mod 32 = 30,
 *     row 31 reads 128 mod 32 = 0.
 * The same two tables hold for every height with the same remainder (193, 96, 64), and the
 * texture is rewritten whenever the remainder changes. A flipped or unshifted orientation
 * changes where all three kept texels sit. */
static void orientation(void)
{
    struct kept {
        uint8_t row, column;
    };
    static const struct kept at_1[3] = {{0, 0}, {31, 31}, {1, 16}};
    static const struct kept at_0[3] = {{31, 0}, {30, 31}, {0, 16}};
    static const struct {
        uint32_t height;
        const struct kept *kept;
    } heights[] = {{161, at_1}, {160, at_0}, {193, at_1}, {96, at_0}, {64, at_0}, {161, at_1}};
    uint32_t pattern[32] = {0};
    pattern[0] = 0x80000000u;
    pattern[1] = 0x00000001u;
    pattern[31] = 0x00008000u;
    struct poulsback_context *c = context();
    const unsigned base = maps, released = destroys;
    bind_fragment(program(0, NOTHING));
    set_pattern(c, pattern);
    for (unsigned i = 0; i < ARRAY_SIZE(heights); i++) {
        const unsigned before = maps;
        c->fb.height = heights[i].height;
        CHECK(stipple_prepare(c, MESA_PRIM_TRIANGLES));
        /* written for the first height and each change of the remainder, not for 96 -> 64 */
        CHECK(maps == before + (!i || (heights[i - 1].height & 31u) != (heights[i].height & 31u)));
        for (uint32_t row = 0; row < 32; row++)
            for (uint32_t x = 0; x < STRIDE; x++) {
                unsigned expected = x < 32 ? 255 : FILL;
                for (unsigned k = 0; k < 3; k++)
                    if (heights[i].kept[k].row == row && heights[i].kept[k].column == x)
                        expected = 0;
                CHECK(texels[row * STRIDE + x] == expected);
            }
    }
    CHECK(maps == base + 5);
    pipe_resource_reference(&c->stipple.texture, NULL);
    CHECK(destroys == released + 1);
    bind_fragment(NULL);
    free(c);
}

/* Projective TEX0 read when TEX0.w is provably 1.0f drops nir_tex_src_projector so the fragment
 * backend uses direct PDS DOUTT instead of USE RCP + dependent sample. */
static nir_shader *proj_tex_program(unsigned slot)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "proj_tex");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *tc = nir_load_interpolated_input(
        &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_TEX0 + slot, .num_slots = 1});
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = 0;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, tc, 2));
    tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, tc, 3));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_store_output(&b, &tex->def, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "proj_tex test program");
    return b.shader;
}

static void unproj_texcoords(void)
{
    nir_shader *proj = proj_tex_program(0);
    CHECK(poulsback_nir_proj_tex_mask(proj) == 0x1u);

    nir_shader *kept = poulsback_nir_drop_unit_projector_fragment(proj, 0xfeu);
    nir_shader *unproj = poulsback_nir_drop_unit_projector_fragment(proj, 0x01u);
    CHECK(kept && unproj);
    CHECK(poulsback_nir_proj_tex_mask(unproj) == 0u);

    const char *why = NULL;
    struct poulsback_fragment *f_proj = poulsback_fragment_create(SGX_USE_SGX535, kept, &why);
    struct poulsback_fragment *f_unproj = poulsback_fragment_create(SGX_USE_SGX535, unproj, &why);
    CHECK(f_proj && f_unproj && !why);

    unsigned proj_temps = 0, unproj_temps = 0;
    const unsigned proj_words = draw_cost(f_proj, 0x1u, &proj_temps);
    const unsigned unproj_words = draw_cost(f_unproj, 0x1u, &unproj_temps);
    CHECK(unproj_words < proj_words);
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    CHECK(poulsback_fragment_tcs(f_unproj, tc) == 1u && tc[0].location == VARYING_SLOT_TEX0);

    poulsback_fragment_destroy(f_unproj);
    poulsback_fragment_destroy(f_proj);
    ralloc_free(unproj);
    ralloc_free(kept);
    ralloc_free(proj);
}

/* A state of its own kind as the driver keeps it, for poulsback_context_bind_state. */
static void own_state(struct poulsback_context *c, struct state *s, enum state_kind kind)
{
    s->owner = c, s->kind = kind, s->caller = true, s->refs = 1;
    list_addtail(&s->link, &c->states);
}
/* POSITION and TEX0 from inputs 0 and 1, or TEX0.w from input 0's. */
static struct poulsback_vertex_shader *texcoord_program(bool own_w)
{
    static const nir_shader_compiler_options options = {.lower_fdiv = true};
    const char *refusal = NULL;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "texcoord");
    nir_variable *in[2], *out[2];
    for (unsigned i = 0; i < 2; i++) {
        in[i] = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
        out[i] = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        in[i]->data.location = VERT_ATTRIB_GENERIC0 + (int)i;
        in[i]->data.driver_location = i;
    }
    out[0]->data.location = VARYING_SLOT_POS, out[1]->data.location = VARYING_SLOT_TEX0;
    nir_def *position = nir_load_var(&b, in[0]), *tc = nir_load_var(&b, in[1]);
    nir_store_var(&b, out[0], position, 0xf);
    nir_store_var(&b, out[1],
                  own_w ? nir_vector_insert_imm(&b, tc, nir_channel(&b, position, 3), 3) : tc, 0xf);
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(vs && !refusal);
    ralloc_free(b.shader);
    return vs;
}
/* The kept mask follows every state it is made from: a draw after a bind of the vertex program,
 * the fragment program or the vertex elements asks again, a bind of another state does not, and a
 * second context has its own. So does the mask of the outputs that pass byte elements, but for the
 * fragment program. */
static void unproj_kept(void)
{
    static struct state vs[2], fs[2], ve[2], blend;
    struct poulsback_context *c = calloc(1, sizeof(*c)), *other = calloc(1, sizeof(*other));
    CHECK(c && other);
    glsl_type_singleton_init_or_ref();
    list_inithead(&c->states);
    for (unsigned i = 0; i < 2; i++) {
        own_state(c, &vs[i], VS), own_state(c, &fs[i], FS), own_state(c, &ve[i], ELEMENTS);
        vs[i].u.vs.gpu = texcoord_program(i);
        fs[i].u.fs.proj_mask = i ? 0 : 1u;
        ve[i].u.ve.count = 2;
        ve[i].u.ve.components[0] = 4;
        ve[i].u.ve.components[1] = i ? 4 : 2; /* two components: w is one */
        ve[i].u.ve.unorm8 = i ? 2u : 0;
    }
    own_state(c, &blend, BLEND);
    CHECK(!unproj_mask(c)); /* nothing bound */
    poulsback_context_bind_state(c, &vs[0], VS);
    poulsback_context_bind_state(c, &fs[0], FS);
    poulsback_context_bind_state(c, &ve[0], ELEMENTS);
    CHECK(!c->unproj_known && unproj_mask(c) == 1u && c->unproj_known && unproj_mask(c) == 1u);
    poulsback_context_bind_state(c, &blend, BLEND);
    CHECK(c->unproj_known && !other->unproj_known && !unproj_mask(other));
    CHECK(!c->vertex_unorm);
    poulsback_context_bind_state(c, &ve[1], ELEMENTS);
    CHECK(!unproj_mask(c) && c->vertex_unorm == UINT64_C(1) << VARYING_SLOT_TEX0);
    poulsback_context_bind_state(c, &vs[1], VS); /* its TEX0 takes w from another input */
    CHECK(!c->vertex_unorm);
    poulsback_context_bind_state(c, &vs[0], VS);
    CHECK(c->vertex_unorm == UINT64_C(1) << VARYING_SLOT_TEX0 && !other->vertex_unorm);
    poulsback_context_bind_state(c, NULL, VS);
    CHECK(!c->vertex_unorm);
    poulsback_context_bind_state(c, &vs[0], VS);
    poulsback_context_bind_state(c, &ve[0], ELEMENTS);
    CHECK(unproj_mask(c) == 1u && !c->vertex_unorm);
    poulsback_context_bind_state(c, &vs[1], VS);
    CHECK(!unproj_mask(c));
    poulsback_context_bind_state(c, &vs[0], VS);
    CHECK(unproj_mask(c) == 1u);
    poulsback_context_bind_state(c, &fs[1], FS);
    CHECK(!unproj_mask(c));
    poulsback_context_bind_state(c, &fs[0], FS);
    CHECK(unproj_mask(c) == 1u);
    poulsback_context_bind_state(c, NULL, VS);
    CHECK(!unproj_mask(c));
    poulsback_vertex_shader_destroy(vs[0].u.vs.gpu);
    poulsback_vertex_shader_destroy(vs[1].u.vs.gpu);
    glsl_type_singleton_decref();
    free(other);
    free(c);
}

int main(void)
{
    unit_choice();
    variants();
    line_variant();
    costs();
    every_unit();
    draws();
    mid_frame();
    mid_frame_renamed();
    planes_write();
    with_depth();
    orientation();
    unproj_texcoords();
    unproj_kept();
    printf("poulsback-polygon-stipple: %u checks\n", checks);
    return 0;
}
