// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A point sprite's coordinate (HW-PNT-001): the context's own gpu_fragment_bind
 * gives a point sprite whose fragment program reads gl_PointCoord the sprite type that fills TC0
 * with the coordinate, by the rasterizer's sprite_coord_mode as st/mesa hands it (UPPER_LEFT:
 * SPRITE01UV, LOWER_LEFT: SPRITE10UV); a point draw without GL_POINT_SPRITE (point quad
 * rasterization off) or whose program does not read gl_PointCoord keeps the plain point object,
 * lines and triangles theirs; on the SGX545 the program asks for the coordinate, too.
 * GL_COORD_REPLACE units are read as the sprite coordinate by a
 * variant of the program (poulsback_nir_sprite_fragment): its NIR, the units a draw replaces
 * (sprite_mask), the variant the draw runs and when it is made again (sprite_prepare, draw_fragment,
 * a refusal), and that the variant's slots, the fragment's iterations and the vertex program's
 * outputs are one layout when a replaced unit sits between two ordinary ones. A smooth point's
 * variant: what it makes of the alpha at every pixel of points of many sizes. The fragment and
 * vertex backends are real; the winsys's open-frame call is wrapped. No GPU, GL or device.
 *
 * usage: poulsback-point-sprite */
#include "poulsback_context.c"
#include "nir_builder.h"
#include "sgx535_fs_nir.h"
#include "sgx535_texture_words.h"
#include "sgx545_pixel_pds.h"
#include <math.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* the variants the context asks for */
struct nir_shader *__real_poulsback_nir_sprite_fragment(const struct nir_shader *, unsigned);
struct nir_shader *__wrap_poulsback_nir_sprite_fragment(const struct nir_shader *, unsigned);
static unsigned variants;
struct nir_shader *__wrap_poulsback_nir_sprite_fragment(const struct nir_shader *nir, unsigned mask)
{
    variants++;
    return __real_poulsback_nir_sprite_fragment(nir, mask);
}
uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r);
uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r)
{
    CHECK(!r);
    return 0;
}

/* ---- fragment programs: gl_PointCoord (and a generic varying) passed through ---- */
static struct poulsback_fragment *fragment(enum sgx_use_core core, unsigned location,
                                           nir_shader **nir)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "point-sprite");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *uv =
        nir_load_interpolated_input(&b, 2, 32, bary, zero, .dest_type = nir_type_float32,
                                    .io_semantics = {.location = location, .num_slots = 1});
    nir_store_output(&b, nir_vec4(&b, nir_channel(&b, uv, 0), nir_channel(&b, uv, 1), zero, zero),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "point sprite test program");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(core, b.shader, &refusal);
    CHECK(f && !refusal);
    *nir = b.shader;
    return f;
}

/* ---- the context: a colour attachment, one fragment program, a rasterizer ---- */
static struct pipe_screen screen;
static struct state states[STATE_KINDS];
static struct pipe_resource colour_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM};

static struct poulsback_context *context(struct poulsback_fragment *f)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour_image, .format = colour_image.format};
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[FS].kind = FS;
    states[FS].u.fs.backend = f;
    states[BLEND].u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    return c;
}

/* ISPA's object field of a draw of MODE under a rasterizer with point quad rasterization QUAD
 * and the coordinate origin ORIGIN. */
static unsigned object_of(struct poulsback_context *c, enum mesa_prim mode, bool quad,
                          enum pipe_sprite_coord_mode origin)
{
    struct pipe_draw_info info = {.mode = mode};
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    memset(textures, 0, sizeof(textures));
    states[RASTER].u.raster = (struct pipe_rasterizer_state){.depth_clip_near = 1,
                                                             .depth_clip_far = 1,
                                                             .point_quad_rasterization = quad,
                                                             .sprite_coord_mode = origin};
    c->state_serial++;
    f = gpu_fragment_bind(c, &info, textures, false, false, 0, 0, 0, &wants, &dirty, &refusal);
    CHECK(f && !refusal);
    const unsigned object = f->isp[0] >> 15 & 15u;
    /* the SGX545's program asks for the pixel's place in the point, of a sprite alone */
    if (c->core == SGX_USE_SGX545)
        CHECK(!(f->iteration[0] & SGX545_PIXEL_PDS_POINT_PLACE) ==
              (object != SGX535_ISP_SPRITE01UV && object != SGX535_ISP_SPRITE10UV));
    return object;
}

static void objects(enum sgx_use_core core)
{
    nir_shader *sprite_nir, *plain_nir;
    struct poulsback_fragment *sprite = fragment(core, VARYING_SLOT_PNTC, &sprite_nir),
                              *plain = fragment(core, VARYING_SLOT_VAR0, &plain_nir);
    struct poulsback_context *c = context(sprite);
    c->core = core;
    states[FS].u.fs.nir = sprite_nir;
    const enum pipe_sprite_coord_mode upper = PIPE_SPRITE_COORD_UPPER_LEFT,
                                      lower = PIPE_SPRITE_COORD_LOWER_LEFT;
    CHECK(poulsback_fragment_reads_point_coord(sprite) &&
          !poulsback_fragment_reads_point_coord(plain));
    /* a sprite that reads gl_PointCoord: the origin picks the object, draw after draw on the one
     * program (the cached ISP words follow the state) */
    CHECK(object_of(c, MESA_PRIM_POINTS, true, upper) == SGX535_ISP_SPRITE01UV);
    CHECK(object_of(c, MESA_PRIM_POINTS, true, lower) == SGX535_ISP_SPRITE10UV);
    CHECK(object_of(c, MESA_PRIM_POINTS, true, upper) == SGX535_ISP_SPRITE01UV);
    CHECK(SGX535_ISP_SPRITE01UV == 4 && SGX535_ISP_SPRITE10UV == 2);
    /* without GL_POINT_SPRITE: the plain point object, whichever the origin */
    CHECK(object_of(c, MESA_PRIM_POINTS, false, upper) == SGX535_ISP_SPRITES);
    CHECK(object_of(c, MESA_PRIM_POINTS, false, lower) == SGX535_ISP_SPRITES);
    /* lines and triangles keep theirs, a sprite state or not */
    CHECK(object_of(c, MESA_PRIM_LINES, true, upper) == SGX535_ISP_LINES);
    CHECK(object_of(c, MESA_PRIM_TRIANGLES, true, lower) == SGX535_ISP_TRIANGLES);
    /* a program that does not read gl_PointCoord: the plain point object, sprite on */
    states[FS].u.fs.backend = plain;
    states[FS].u.fs.nir = plain_nir;
    CHECK(object_of(c, MESA_PRIM_POINTS, true, upper) == SGX535_ISP_SPRITES);
    CHECK(object_of(c, MESA_PRIM_POINTS, true, lower) == SGX535_ISP_SPRITES);
    free(c);
    poulsback_fragment_destroy(sprite);
    poulsback_fragment_destroy(plain);
    ralloc_free(sprite_nir);
    ralloc_free(plain_nir);
}

/* ISPA of a draw of MODE under a rasterizer whose line width is LINE_WIDTH. */
static uint32_t ispa_of(struct poulsback_context *c, enum mesa_prim mode, float line_width)
{
    struct pipe_draw_info info = {.mode = mode};
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    memset(textures, 0, sizeof(textures));
    states[RASTER].u.raster = (struct pipe_rasterizer_state){
        .depth_clip_near = 1, .depth_clip_far = 1, .line_width = line_width};
    c->state_serial++;
    f = gpu_fragment_bind(c, &info, textures, false, false, 0, 0, 0, &wants, &dirty, &refusal);
    CHECK(f && !refusal);
    return f->isp[0];
}

/* A line's width is ISPA 31:28, the width in pixels - 1: GL's width rounded to the nearest pixel,
 * from 1 to 16 (EMGD's range); the capture's width-1 line word is unchanged. Points and
 * triangles keep the field clear whatever the line width. */
static void line_widths(void)
{
    static const struct {
        float width;
        unsigned field;
    } lines[] = {{1, 0},      {1.49f, 0}, {1.5f, 1}, {2, 1},       {2.5f, 2},   {3, 2},
                 {5.49f, 4},  {5.5f, 5},  {16, 15},  {16.49f, 15}, {16.5f, 15}, {17, 15},
                 {1e30f, 15}, {0.4f, 0},  {0, 0},    {-3, 0},      {NAN, 0},    {INFINITY, 15}};
    nir_shader *nir;
    struct poulsback_fragment *f = fragment(SGX_USE_SGX535, VARYING_SLOT_VAR0, &nir);
    struct poulsback_context *c = context(f);
    states[FS].u.fs.nir = nir;
    CHECK(POULSBACK_LINE_WIDTH_MAX == 16);
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        const uint32_t ispa = ispa_of(c, MESA_PRIM_LINES, lines[i].width);
        CHECK(ispa >> 28 == lines[i].field && (ispa & 0x0fffffffu) == 0x01d08200u);
        CHECK(ispa_of(c, MESA_PRIM_POINTS, lines[i].width) >> 28 == 0);
        CHECK(ispa_of(c, MESA_PRIM_TRIANGLES, lines[i].width) >> 28 == 0);
    }
    CHECK(ispa_of(c, MESA_PRIM_LINES, 1) == 0x01d08200u &&
          ispa_of(c, MESA_PRIM_LINES, 3) == 0x21d08200u);
    free(c);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
}

/* ---- GL_COORD_REPLACE: programs that read texture coordinates, and the variant that reads the
 * sprite coordinate in their place ---- */
enum form {
    SUM,      /* the units' coordinates (vec4 each) added; one unit alone is stored as it is */
    SAMPLE,   /* a 2D read per unit at its coordinate's first two components (a vec2 input) */
    PROJECT,  /* the same through a vec4 input, projectively (an ARB TXP) */
    FLAT_MIX, /* gl_PointCoord smooth and the first unit's coordinate flat */
    ZW        /* the z and w of the first unit alone */
};
#define TEX(unit) (VARYING_SLOT_TEX0 + (unit))

static nir_def *input(nir_builder *b, unsigned location, unsigned components, unsigned component,
                      bool flat)
{
    nir_def *zero = nir_imm_int(b, 0);
    if (flat)
        return nir_load_input(b, components, 32, zero, .component = component,
                              .dest_type = nir_type_float32,
                              .io_semantics = {.location = location, .num_slots = 1});
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    return nir_load_interpolated_input(b, components, 32, bary, zero, .component = component,
                                       .dest_type = nir_type_float32,
                                       .io_semantics = {.location = location, .num_slots = 1});
}
static nir_def *read_unit(nir_builder *b, unsigned unit, nir_def *coord, nir_def *projector)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, projector ? 2 : 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    if (projector)
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_projector, projector);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
/* The read of UNIT's coordinate in a program of FORM. */
static nir_def *unit_term(nir_builder *b, enum form form, unsigned unit)
{
    nir_def *term = input(b, TEX(unit), form == SAMPLE ? 2 : 4, 0, false);
    if (form == SAMPLE || form == PROJECT)
        term = read_unit(b, unit, nir_trim_vector(b, term, 2),
                         form == PROJECT ? nir_channel(b, term, 3) : NULL);
    return term;
}
/* A program of FORM over the texture units in UNITS (the mixed and zw forms read unit 0 alone),
 * as st leaves one: io lowered, its inputs gathered. */
static nir_shader *program(enum form form, unsigned units)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "coord-replace");
    nir_def *value = NULL;
    if (form == FLAT_MIX) {
        nir_def *uv = input(&b, VARYING_SLOT_PNTC, 2, 0, false);
        value = nir_fadd(&b,
                         nir_vec4(&b, nir_channel(&b, uv, 0), nir_channel(&b, uv, 1),
                                  nir_channel(&b, uv, 0), nir_channel(&b, uv, 1)),
                         input(&b, TEX(0), 4, 0, true));
    } else if (form == ZW) {
        nir_def *zw = input(&b, TEX(0), 2, 2, false);
        value = nir_vec4(&b, nir_channel(&b, zw, 0), nir_channel(&b, zw, 1), nir_channel(&b, zw, 0),
                         nir_channel(&b, zw, 1));
    } else {
        for (unsigned unit = 0; unit < 8; unit++)
            if (units >> unit & 1u) {
                nir_def *term = unit_term(&b, form, unit);
                value = value ? nir_fadd(&b, value, term) : term;
            }
    }
    nir_store_output(&b, value, nir_imm_int(&b, 0), .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
    nir_validate_shader(b.shader, "coord replace test program");
    return b.shader;
}
static struct poulsback_fragment *backend_of(const nir_shader *nir)
{
    const char *why = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, nir, &why);
    CHECK(f && !why);
    return f;
}

/* The loads of LOCATION in NIR: how many, and the width and first component of the last. */
static unsigned loads_of(const nir_shader *nir, unsigned location, unsigned *components,
                         unsigned *first)
{
    unsigned n = 0;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
        if ((in->intrinsic != nir_intrinsic_load_input &&
             in->intrinsic != nir_intrinsic_load_interpolated_input) ||
            nir_intrinsic_io_semantics(in).location != location)
            continue;
        n++;
        *components = in->def.num_components;
        *first = nir_intrinsic_component(in);
    }
    return n;
}
/* Whether F's slots, as the vertex stage is asked for them, are WANT: locations and widths. */
static bool slots_are(const struct poulsback_fragment *f, unsigned count,
                      const struct sgx535_vertex_tc *want)
{
    struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS];
    if (poulsback_fragment_tcs(f, tc) != count)
        return false;
    for (unsigned k = 0; k < count; k++)
        if (tc[k].location != want[k].location || tc[k].components != want[k].components)
            return false;
    return true;
}

/* The variant of a program for MASK: its NIR holds the sprite coordinate where the units were,
 * no wider than the two components the ISP fills, with z 0 and w 1; the others stay; the
 * program it was made from does not change. Through the backend: gl_PointCoord is the first slot
 * however wide the coordinate it replaced, a unit read at its zw alone leaves no slot. */
static void variant_nir(void)
{
    unsigned width = 0, first = 9;
    /* a coordinate stored whole: (x, y, 0, 1) of the sprite coordinate */
    nir_shader *nir = program(SUM, 0x1), *v;
    CHECK(loads_of(nir, TEX(0), &width, &first) == 1 && width == 4);
    v = poulsback_nir_sprite_fragment(nir, 0x1);
    CHECK(v && loads_of(nir, TEX(0), &width, &first) == 1 && width == 4 &&
          !loads_of(nir, VARYING_SLOT_PNTC, &width, &first));
    CHECK(!loads_of(v, TEX(0), &width, &first) &&
          loads_of(v, VARYING_SLOT_PNTC, &width, &first) == 1 && width == 2 && first == 0);
    nir_foreach_function_impl(impl, v) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic ||
            nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_output)
            continue;
        nir_def *colour = nir_instr_as_intrinsic(instr)->src[0].ssa;
        for (unsigned c = 0; c < 4; c++) {
            const nir_scalar s = nir_scalar_resolved(colour, c);
            if (c < 2) {
                CHECK(nir_def_is_intrinsic(s.def) &&
                      nir_scalar_intrinsic_op(s) == nir_intrinsic_load_interpolated_input &&
                      s.comp == c);
            } else {
                CHECK(nir_scalar_is_const(s) && nir_scalar_as_float(s) == (c == 2 ? 0.0 : 1.0));
            }
        }
    }
    struct poulsback_fragment *f = backend_of(v);
    CHECK(poulsback_fragment_reads_point_coord(f) &&
          slots_are(f, 1, (struct sgx535_vertex_tc[]){{VARYING_SLOT_PNTC, 2}}));
    poulsback_fragment_destroy(f);
    ralloc_free(v);
    ralloc_free(nir);
    /* two of three units: the sprite coordinate first wherever the unit was, the rest in
     * location order */
    static const struct {
        unsigned mask, count;
        struct sgx535_vertex_tc slot[3];
    } rows[] = {
        {0x1, 3, {{VARYING_SLOT_PNTC, 2}, {TEX(1), 4}, {TEX(2), 4}}},
        {0x2, 3, {{VARYING_SLOT_PNTC, 2}, {TEX(0), 4}, {TEX(2), 4}}},
        {0x4, 3, {{VARYING_SLOT_PNTC, 2}, {TEX(0), 4}, {TEX(1), 4}}},
        {0x5, 2, {{VARYING_SLOT_PNTC, 2}, {TEX(1), 4}}},
        {0x7, 1, {{VARYING_SLOT_PNTC, 2}}},
    };
    nir = program(SUM, 0x7);
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        v = poulsback_nir_sprite_fragment(nir, rows[i].mask);
        f = backend_of(v);
        CHECK(slots_are(f, rows[i].count, rows[i].slot) && poulsback_fragment_reads_point_coord(f));
        poulsback_fragment_destroy(f);
        ralloc_free(v);
    }
    ralloc_free(nir);
    /* the zw of a unit: constants, the dead load goes with the backend's clean-up */
    nir = program(ZW, 0x1);
    v = poulsback_nir_sprite_fragment(nir, 0x1);
    f = backend_of(v);
    CHECK(!poulsback_fragment_reads_point_coord(f) && slots_are(f, 0, NULL));
    poulsback_fragment_destroy(f);
    ralloc_free(v);
    ralloc_free(nir);
}

/* ---- the context: the units a draw replaces, the variant it runs ---- */
static void raster(struct poulsback_context *c, bool quad, unsigned enable,
                   enum pipe_sprite_coord_mode origin)
{
    states[RASTER].u.raster = (struct pipe_rasterizer_state){.depth_clip_near = 1,
                                                             .depth_clip_far = 1,
                                                             .point_quad_rasterization = quad,
                                                             .sprite_coord_enable = enable,
                                                             .sprite_coord_mode = origin};
    c->state_serial++;
}
static void bind_program(nir_shader *nir, struct poulsback_fragment *f)
{
    poulsback_fragment_destroy(states[FS].u.fs.sprite);
    states[FS].u.fs.sprite = NULL;
    states[FS].u.fs.sprite_mask = 0;
    states[FS].u.fs.sprite_units = nir ? poulsback_nir_sprite_units(nir) : 0;
    states[FS].u.fs.nir = nir;
    states[FS].u.fs.backend = f;
}

/* sprite_mask: bit k of sprite_coord_enable counts when the program reads unit k, the sprite is
 * on and the draw is of points; bit 8 (gl_PointCoord's own, st's) and the bits above never,
 * though the program's inputs have bits there (WIDE: the program also reads the slot the
 * enable's bit 8 would name). */
static void masks(void)
{
    static const enum mesa_prim others[] = {
        MESA_PRIM_LINES,          MESA_PRIM_LINE_LOOP,    MESA_PRIM_LINE_STRIP, MESA_PRIM_TRIANGLES,
        MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,      MESA_PRIM_POLYGON};
    static const struct {
        unsigned read, enable, want;
        bool wide;
    } rows[] = {{0x7, 0x000, 0x0, false}, {0x7, 0x001, 0x1, false}, {0x7, 0x002, 0x2, false},
                {0x7, 0x005, 0x5, false}, {0x7, 0x007, 0x7, false}, {0x7, 0x0ff, 0x7, false},
                {0x7, 0x1f8, 0x0, false}, {0x7, 0x107, 0x7, false}, {0x7, 0x100, 0x0, false},
                {0x2, 0x007, 0x2, false}, {0x2, 0x001, 0x0, false}, {0x80, 0x0ff, 0x80, false},
                {0x7, 0x100, 0x0, true},  {0x7, 0x107, 0x7, true},  {0x7, 0x1ff, 0x7, true}};
    nir_shader *nir = program(SUM, 0x7);
    struct poulsback_fragment *f = backend_of(nir);
    struct poulsback_context *c = context(f);
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        nir_shader *read = program(SUM, rows[i].read);
        if (rows[i].wide)
            read->info.inputs_read |= BITFIELD64_BIT(VARYING_SLOT_TEX0 + 8);
        bind_program(read, f);
        raster(c, true, rows[i].enable, PIPE_SPRITE_COORD_UPPER_LEFT);
        CHECK(sprite_mask(c, MESA_PRIM_POINTS) == rows[i].want);
        /* without GL_POINT_SPRITE nothing is replaced, and no other primitive has a sprite */
        raster(c, false, rows[i].enable, PIPE_SPRITE_COORD_UPPER_LEFT);
        CHECK(!sprite_mask(c, MESA_PRIM_POINTS));
        raster(c, true, rows[i].enable, PIPE_SPRITE_COORD_UPPER_LEFT);
        for (unsigned k = 0; k < ARRAY_SIZE(others); k++)
            CHECK(!sprite_mask(c, others[k]));
        ralloc_free(read);
    }
    /* no rasterizer bound yet: nothing to replace, and nothing to prepare */
    bind_program(nir, f);
    c->bound[RASTER] = NULL;
    CHECK(!sprite_mask(c, MESA_PRIM_POINTS) && sprite_prepare(c, MESA_PRIM_POINTS));
    c->bound[RASTER] = &states[RASTER];
    free(c);
    bind_program(NULL, NULL);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
}

/* The ISPA object of a point draw that has been prepared, the variant it runs through. */
static unsigned prepared_object(struct poulsback_context *c, enum pipe_sprite_coord_mode origin)
{
    struct pipe_draw_info info = {.mode = MESA_PRIM_POINTS};
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    memset(textures, 0, sizeof(textures));
    raster(c, true, states[RASTER].u.raster.sprite_coord_enable, origin);
    CHECK(sprite_prepare(c, info.mode));
    f = gpu_fragment_bind(c, &info, textures, false, false, 0, 0, 0, &wants, &dirty, &refusal);
    CHECK(f && !refusal);
    return f->isp[0] >> 15 & 15u;
}

/* sprite_prepare and draw_fragment: no variant without a replaced unit, one per mask made when
 * the mask first appears and kept across draws of other masks and primitives, made again when the
 * mask changes; the variant is what a replaced point draw runs, and takes the sprite object; a
 * variant the backend refuses is a refused draw for its mask, named, made once. */
static void variant_draws(void)
{
    nir_shader *nir = program(SUM, 0x7);
    struct poulsback_fragment *f = backend_of(nir), *first;
    struct poulsback_context *c = context(f);
    const enum pipe_sprite_coord_mode upper = PIPE_SPRITE_COORD_UPPER_LEFT,
                                      lower = PIPE_SPRITE_COORD_LOWER_LEFT;
    struct state *fs = &states[FS];
    const struct sgx535_vertex_tc one[3] = {{VARYING_SLOT_PNTC, 2}, {TEX(1), 4}, {TEX(2), 4}},
                                  two[3] = {{VARYING_SLOT_PNTC, 2}, {TEX(0), 4}, {TEX(2), 4}};
    bind_program(nir, f);
    variants = 0;
    /* nothing replaced: the program itself, no variant made, whatever the draws */
    raster(c, true, 0, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && draw_fragment(c, MESA_PRIM_POINTS) == f);
    raster(c, true, 0x1f8, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && draw_fragment(c, MESA_PRIM_POINTS) == f);
    raster(c, false, 0x7, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && draw_fragment(c, MESA_PRIM_POINTS) == f);
    raster(c, true, 0x7, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_TRIANGLES) && draw_fragment(c, MESA_PRIM_TRIANGLES) == f);
    CHECK(sprite_prepare(c, MESA_PRIM_LINES) && draw_fragment(c, MESA_PRIM_LINES) == f);
    CHECK(!variants && !fs->u.fs.sprite && !fs->u.fs.sprite_mask);
    /* unit 0: the variant, for points alone, kept for the mask */
    raster(c, true, 0x1, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && variants == 1 && fs->u.fs.sprite_mask == 0x1);
    first = fs->u.fs.sprite;
    CHECK(first && first != f && draw_fragment(c, MESA_PRIM_POINTS) == first &&
          draw_fragment(c, MESA_PRIM_TRIANGLES) == f && draw_fragment(c, MESA_PRIM_LINES) == f);
    CHECK(slots_are(first, 3, one) && poulsback_fragment_reads_point_coord(first));
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && sprite_prepare(c, MESA_PRIM_TRIANGLES) &&
          variants == 1 && fs->u.fs.sprite == first);
    /* the variant takes the sprite object of the origin; the plain program does not */
    CHECK(prepared_object(c, upper) == SGX535_ISP_SPRITE01UV);
    CHECK(prepared_object(c, lower) == SGX535_ISP_SPRITE10UV);
    CHECK(variants == 1);
    /* other bits of the state, GL's other units and a draw of another primitive leave it */
    raster(c, true, 0x101, lower);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && variants == 1 && fs->u.fs.sprite == first);
    raster(c, true, 0x0, lower);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && draw_fragment(c, MESA_PRIM_POINTS) == f &&
          variants == 1);
    raster(c, true, 0x1, lower);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && variants == 1 && fs->u.fs.sprite == first);
    /* unit 1 instead: made again, now with the middle unit replaced */
    raster(c, true, 0x2, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && variants == 2 && fs->u.fs.sprite_mask == 0x2);
    CHECK(draw_fragment(c, MESA_PRIM_POINTS) == fs->u.fs.sprite &&
          slots_are(fs->u.fs.sprite, 3, two) && prepared_object(c, upper) == SGX535_ISP_SPRITE01UV);
    raster(c, true, 0x1, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && variants == 3 &&
          slots_are(fs->u.fs.sprite, 3, one));
    free(c);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);

    /* a variant the backend refuses: gl_PointCoord read smooth and unit 0 flat make one varying
     * both, which the program alone does not have. The draw is refused, named, once per mask;
     * the program itself is unharmed. */
    nir = program(FLAT_MIX, 0x1);
    f = backend_of(nir);
    c = context(f);
    bind_program(nir, f);
    variants = 0;
    raster(c, true, 0x1, upper);
    CHECK(!sprite_prepare(c, MESA_PRIM_POINTS) && variants == 1 && !fs->u.fs.sprite &&
          c->refusal == fs->u.fs.sprite_refusal &&
          !strcmp(c->refusal, "point sprite coordinates: flat and smooth reads of one varying"));
    c->refusal = NULL;
    CHECK(!sprite_prepare(c, MESA_PRIM_POINTS) && variants == 1 &&
          c->refusal == fs->u.fs.sprite_refusal);
    raster(c, true, 0x0, upper);
    CHECK(sprite_prepare(c, MESA_PRIM_POINTS) && draw_fragment(c, MESA_PRIM_POINTS) == f);
    free(c);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
    bind_program(NULL, NULL);
}

/* One layout: a replaced unit between two ordinary ones. The variant's slots, what its iterations
 * deliver as TC k (a USEISSUE of the varying, or the TEXISSUE of a direct read at the unit's
 * coordinate) and what the vertex program a point draw links writes as TC k are one list: slot 0
 * the sprite coordinate, two dwords the vertex stage leaves zero for the ISP to fill, the unit
 * before the replaced one at TC1 and the one after it at TC2, however the read is made. */
static void layout(void)
{
    static const unsigned tc_of_unit[3] = {1, 0, 2};
    struct sgx535_texture_layout texture_layout;
    const struct sgx535_texture_sampler clamp = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    struct poulsback_fragment_texture texture[3];
    CHECK(sgx535_texture_layout_init(&texture_layout, SGX535_TEXTURE_2D,
                                     SGX535_TEXEL_B8G8R8A8_UNORM, 4, 4, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    for (unsigned u = 0; u < 3; u++) {
        texture[u] = (struct poulsback_fragment_texture){
            .form = {.result = SGX535_FS_RESULT_U8X4}, .handle = 42 + u, .width = 4, .height = 4};
        /* each unit's words carry its own base address */
        CHECK(sgx535_texture_words(&texture_layout, &clamp, &view, 0x50000000u + 0x1000u * u,
                                   &texture[u].words) == SGX535_TEXTURE_OK);
    }
    /* the vertex program: the position and each coordinate a copy of the one input */
    static const nir_shader_compiler_options options = {0};
    nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "layout");
    nir_variable *in = nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    in->data.location = VERT_ATTRIB_GENERIC0;
    nir_def *v = nir_load_var(&vb, in);
    for (unsigned k = 0; k < 4; k++) {
        nir_variable *out =
            nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        out->data.location = k ? TEX(k - 1) : VARYING_SLOT_POS;
        nir_store_var(&vb, out, v, 0xf);
    }
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, vb.shader, &refusal);
    CHECK(vs && !refusal);
    ralloc_free(vb.shader);

    for (enum form form = SAMPLE; form <= PROJECT; form++) {
        /* a read at a vec2 coordinate is the TEXISSUE of a direct read per unit; one through a
         * vec4 and its w (an ARB TXP) divides by the replaced unit's w of 1, which folds away
         * for it alone */
        const unsigned width = form == SAMPLE ? 2 : 4;
        const struct sgx535_vertex_tc want[3] = {
            {VARYING_SLOT_PNTC, 2}, {TEX(0), width}, {TEX(2), width}};
        nir_shader *nir = program(form, 0x7), *replaced = poulsback_nir_sprite_fragment(nir, 0x2);
        struct poulsback_fragment *f = backend_of(replaced);
        struct poulsback_fragment_state state = {
            .height = 32,
            .key = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
            .isp = {.front_ccw = 1, .colormask = 15}};
        const char *why = NULL;
        CHECK(slots_are(f, 3, want) && poulsback_fragment_samplers(f) == 0x7);
        for (unsigned u = 0; u < 3; u++)
            state.texture[u] = &texture[u];
        const struct poulsback_frame_fragment *bound = poulsback_fragment_draw(f, &state, &why);
        CHECK(bound && !why);
        /* the iterations deliver TC0 to TC2 once each, at the slots' widths, and a direct read
         * takes the TC of its own unit's coordinate */
        unsigned delivered = 0, reads = 0;
        for (unsigned i = 0; i < bound->iteration_count; i++) {
            const uint32_t douti = bound->iteration[i];
            unsigned tc, unit = 3;
            if ((douti >> 12 & 15u) == 15u) { /* TEXISSUE: no USE issue */
                tc = douti & 0xffu;
                for (unsigned u = 0; u < 3; u++)
                    if (!memcmp(&bound->texture[i], &texture[u].words, sizeof(texture[u].words)))
                        unit = u;
                CHECK(unit < 3 && tc == tc_of_unit[unit]);
                reads++;
            } else {
                tc = douti >> 12 & 15u;
                CHECK(tc < 3 && (douti >> 22 & 3u) + 1u == want[tc].components);
            }
            CHECK(tc < 3 && !(delivered >> tc & 1u));
            delivered |= 1u << tc;
        }
        CHECK(delivered == 0x7 && reads == (form == SAMPLE ? 3u : 1u));
        poulsback_fragment_destroy(f);
        ralloc_free(replaced);
        ralloc_free(nir);
    }

    /* the draw: a point draw of the program with unit 1 replaced links the vertex program for the
     * variant's slots, not the program's (a draw of no vertices goes as far as the link) */
    nir_shader *nir = program(SAMPLE, 0x7);
    struct poulsback_fragment *plain = backend_of(nir);
    struct poulsback_context *c = context(plain);
    static uint8_t cb0[64];
    const struct pipe_draw_info info = {.mode = MESA_PRIM_POINTS};
    const struct pipe_draw_start_count_bias none = {.count = 0};
    struct sgx535_vertex_tc tc[SGX535_VERTEX_LINK_TCS], other[SGX535_VERTEX_LINK_TCS];
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    bind_program(nir, plain);
    states[VS].u.vs.gpu = vs;
    states[ELEMENTS].u.ve.count = 1;
    states[ELEMENTS].u.ve.components[0] = 4;
    c->vb_count = 1;
    c->constant[0].data = cb0;
    c->constant[0].bytes = sizeof(cb0);
    raster(c, true, 0x2, PIPE_SPRITE_COORD_UPPER_LEFT);
    CHECK(sprite_prepare(c, info.mode) && gpu_draw(c, &info, NULL, &none, 1, false) == 1 &&
          !c->refusal);
    /* the variant's slots and the program's, each with the point size after them as the draw
     * asks (colours unclamped: the rasterizer's clamp_vertex_color is off) */
    const unsigned count = poulsback_fragment_tcs(states[FS].u.fs.sprite, tc),
                   plain_count = poulsback_fragment_tcs(plain, other);
    CHECK(count == 3 && plain_count == 3 && tc[0].location == VARYING_SLOT_PNTC &&
          tc[1].location == TEX(0) && tc[2].location == TEX(2) && other[0].location == TEX(0));
    for (unsigned k = 0; k < 3; k++)
        tc[k].unclamped = other[k].unclamped = 1;
    tc[3] = other[3] = (struct sgx535_vertex_tc){SGX535_VERTEX_POINT_SIZE, 1, 0};
    /* the one the draw made is already there, so the program of the other layout is the newer */
    const struct poulsback_frame_gpu_program *made = poulsback_vertex_shader_program_biased(
                                                 vs, components, tc, 4, 0, NULL, NULL),
                                             *newer = poulsback_vertex_shader_program_biased(
                                                 vs, components, other, 4, 0, NULL, NULL);
    CHECK(made && newer && made->id < newer->id && made != newer);
    /* four position moves, the sprite's two zero dwords and two coordinates, the point size */
    CHECK(made->instruction_count == 4 + 2 + 2 + 2 + 1 + 1);
    free(c);
    states[VS].u.vs.gpu = NULL;
    bind_program(NULL, NULL);
    poulsback_fragment_destroy(plain);
    ralloc_free(nir);
    poulsback_vertex_shader_destroy(vs);
}

/* ---- a smooth point: the alpha of a pixel ---- */
struct pixel {
    double place[2], step; /* the sprite coordinate at its centre, and from pixel to pixel */
};
static bool place_pixel(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    const struct pixel *p = data;
    nir_def *value;
    b->cursor = nir_before_instr(&in->instr);
    if (in->intrinsic == nir_intrinsic_load_interpolated_input) {
        CHECK(nir_intrinsic_io_semantics(in).location == VARYING_SLOT_PNTC);
        value = nir_imm_vec2(b, (float)p->place[0], (float)p->place[1]);
    } else if (in->intrinsic == nir_intrinsic_ddx) {
        value = nir_imm_float(b, (float)p->step);
    } else {
        return false;
    }
    nir_def_replace(&in->def, value);
    return true;
}
/* The hardware takes a square root as the reciprocal of a reciprocal one. STEPS: how many rounding
 * steps that comes out beside the host's. */
static bool hardware_root(nir_builder *b, nir_alu_instr *alu, void *steps)
{
    if (alu->op != nir_op_fsqrt)
        return false;
    b->cursor = nir_before_instr(&alu->instr);
    nir_def *root = nir_frcp(b, nir_frsq(b, nir_ssa_for_alu_src(b, alu, 0)));
    nir_def_replace(&alu->def, nir_fmul_imm(b, root, 1.0 + *(const int *)steps * 0x1p-23));
    return true;
}
/* The colour that a smooth point's variant of a program with the colour (1/4, 1/2, 3/4, 1/2) writes
 * at pixel P, with roots that come out STEPS beside the host's; false: discarded. */
static bool colour_at(const nir_shader *variant, struct pixel p, int steps, double colour[4])
{
    nir_shader *s = nir_shader_clone(NULL, variant);
    bool kept = true, stored = false;
    NIR_PASS(_, s, nir_shader_intrinsics_pass, place_pixel, nir_metadata_none, &p);
    CHECK(nir_shader_alu_pass(s, hardware_root, nir_metadata_none, &steps));
    for (bool more = true; more;) {
        more = false;
        NIR_PASS(more, s, nir_opt_copy_prop);
        NIR_PASS(more, s, nir_opt_constant_folding);
    }
    nir_foreach_block(block, nir_shader_get_entrypoint(s)) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
        CHECK(in->intrinsic != nir_intrinsic_terminate_if &&
              in->intrinsic != nir_intrinsic_demote_if); /* folded */
        if (in->intrinsic == nir_intrinsic_terminate || in->intrinsic == nir_intrinsic_demote) {
            kept = false;
        } else if (in->intrinsic == nir_intrinsic_store_output) {
            for (unsigned c = 0; c < 4; c++) {
                const nir_scalar v = nir_scalar_resolved(in->src[0].ssa, c);
                CHECK(nir_scalar_is_const(v));
                colour[c] = nir_scalar_as_float(v);
            }
            stored = true;
        }
    }
    CHECK(stored);
    ralloc_free(s);
    return kept;
}
/* Every pixel of the square of each point, its sides included, against the disc of the asked size:
 * full inside, none half a pixel past its edge, also with a root that is a step too small, and
 * falling by the distance between, GL's coverage of a straight edge. */
static void smooth_alpha(void)
{
    static const nir_shader_compiler_options options = {0};
    static const double sizes[] = {1, 1.5, 2, 3, 5, 7.25, 9, 16}, centres[] = {0, 0.25, 0.5};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "smooth-point");
    nir_store_output(&b, nir_imm_vec4(&b, 0.25f, 0.5f, 0.75f, 0.5f), nir_imm_int(&b, 0),
                     .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_shader *v = poulsback_nir_sprite_fragment(b.shader, POULSBACK_SMOOTH_POINT);
    unsigned edge = 0, full = 0, none = 0, met = 0;
    CHECK(v && v->info.fs.uses_discard && !b.shader->info.fs.uses_discard);
    for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++)
        for (unsigned at = 0; at < ARRAY_SIZE(centres); at++)
            for (int y = -9; y <= 9; y++)
                for (int x = -9; x <= 9; x++) {
                    const double side = sizes[i] + 1,
                                 off[2] = {x + 0.5 - centres[at], y + 0.5 - centres[at]},
                                 far = sqrt(off[0] * off[0] + off[1] * off[1]),
                                 want = CLAMP(sizes[i] / 2 + 0.5 - far, 0, 1);
                    double colour[4];
                    if (fabs(off[0]) > side / 2 || fabs(off[1]) > side / 2) {
                        CHECK(want == 0); /* the square holds the whole disc */
                        continue;
                    }
                    met += far == side / 2;
                    const struct pixel p = {{off[0] / side + 0.5, off[1] / side + 0.5}, 1 / side};
                    for (int steps = -2; steps <= 2; steps++) {
                        const bool kept = colour_at(v, p, steps, colour);
                        CHECK(kept ? want > 1.0 / 513 : want < 1.0 / 511);
                        if (!kept) {
                            none++;
                            continue;
                        }
                        CHECK(colour[0] == 0.25 && colour[1] == 0.5 && colour[2] == 0.75 &&
                              fabs(colour[3] - 0.5 * want) < 1e-5);
                        edge += want < 1, full += want == 1;
                    }
                }
    CHECK(edge > 500 && full > 500 && none > 500 && met > 10);
    struct poulsback_fragment *f = backend_of(v);
    CHECK(poulsback_fragment_reads_point_coord(f) &&
          slots_are(f, 1, (struct sgx535_vertex_tc[]){{VARYING_SLOT_PNTC, 2}}));
    poulsback_fragment_destroy(f);
    ralloc_free(v);
    ralloc_free(b.shader);
}

int main(void)
{
    smooth_alpha();
    objects(SGX_USE_SGX535);
    objects(SGX_USE_SGX545);
    line_widths();
    variant_nir();
    masks();
    variant_draws();
    layout();
    printf("poulsback-point-sprite: %u checks\n", checks);
    return 0;
}
