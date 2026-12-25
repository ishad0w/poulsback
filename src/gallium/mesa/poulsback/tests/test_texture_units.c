// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Fixed-function draws after a change of state. Mesa keeps the generated programs over a change that
 * leaves what they depend on alone; a change it overlooks draws with the program of the draw before.
 *
 * One context lives through a random list of changes to two texture units: textures of every base
 * format and target, complete or not, their images, parameters and sampler objects, every texture
 * environment, coordinate generation and matrices, the texture and lighting attribute stacks, a
 * second context of the share group, and what else the same programs depend on: lighting, fog,
 * points, draw buffers, the render mode, vertex arrays and shaders. After each change it draws, and
 * so does a new context given the same state at once. Both draws must hand the driver the same
 * shaders, samplers and views, or return the same feedback.
 *
 * The contexts are real GL contexts of the locked Mesa on the product's screen, over the
 * capability table's kernel (test_captable_kernel.c); the draws end at draw_vbo.
 *
 * usage: poulsback-texture-units [LIST [STEP]]: one list, up to a step whose state it prints */
#include "test_captable.h"
#include "poulsback_public.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_serialize.h"
#include "frontend/api.h"
#define GL_GLEXT_PROTOTYPES
#include "util/glheader.h"
#include "glapi/glapi/glapi.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "state_tracker/st_context.h"
#include "util/blob.h"
#include "util/mesa-blake3.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#define GL(name) ((__typeof__(&gl##name))_mesa_glapi_get_proc_address("gl" #name))

/* ---- what the driver holds at a draw ---- */
enum { STAGES = 2, SLOTS = 4 }; /* vertex and fragment; samplers and views */
struct part {
    uint8_t digest[BLAKE3_KEY_LEN];
};
/* Of a stage: its shader, a sampler and a view for each slot. */
enum { PARTS = 1 + 2 * SLOTS };
struct result {
    struct part part[STAGES][PARTS];
};
/* An object of the driver with the digest of what it was made from, and a shader's slots. */
struct object {
    void *driver;
    struct part from;
    unsigned samplers, views;
};
static struct spy {
    struct st_context *st;
    struct pipe_context real;
    struct object objects[4096]; /* shaders and samplers; the newest entry of an address counts */
    unsigned count;
    struct object shader[STAGES];
    struct part sampler[STAGES][SLOTS], view[STAGES][SLOTS];
    struct result drawn;
} spies[3]; /* the living context, the new one, the living one's share group */
static struct pipe_frontend_screen frontend;

static struct spy *spy(struct pipe_context *p)
{
    for (unsigned i = 0; i < ARRAY_SIZE(spies); i++)
        if (spies[i].st && spies[i].st->pipe == p)
            return &spies[i];
    CHECK(!"a context of the test");
}
static struct part digest(const void *data, size_t bytes)
{
    struct part r;
    _mesa_blake3_compute(data, bytes, r.digest);
    return r;
}
static void *note(struct spy *s, void *driver, struct object made)
{
    CHECK(driver && s->count < ARRAY_SIZE(s->objects));
    made.driver = driver;
    s->objects[s->count++] = made;
    return driver;
}
static struct object noted(const struct spy *s, const void *driver)
{
    for (unsigned i = s->count; driver && i--;)
        if (s->objects[i].driver == driver)
            return s->objects[i];
    CHECK(!driver);
    return (struct object){0};
}
/* Before the driver takes the shader over. */
static struct object shader(const struct pipe_shader_state *state)
{
    struct blob blob;
    CHECK(state->type == PIPE_SHADER_IR_NIR);
    nir_shader *nir = state->ir.nir;
    const unsigned uniforms = nir->num_uniforms;
    blob_init(&blob);
    nir->num_uniforms = 0; /* also counts what the program's other variants have added */
    nir_serialize(&blob, nir, true);
    nir->num_uniforms = uniforms;
    const struct object made = {.from = digest(blob.data, blob.size),
                                .samplers = nir->info.samplers_used[0],
                                .views = nir->info.textures_used[0]};
    blob_finish(&blob);
    return made;
}
static void *create_vs(struct pipe_context *p, const struct pipe_shader_state *state)
{
    const struct object made = shader(state);
    return note(spy(p), spy(p)->real.create_vs_state(p, state), made);
}
static void *create_fs(struct pipe_context *p, const struct pipe_shader_state *state)
{
    const struct object made = shader(state);
    return note(spy(p), spy(p)->real.create_fs_state(p, state), made);
}
static void *create_sampler(struct pipe_context *p, const struct pipe_sampler_state *state)
{
    const struct object made = {.from = digest(state, sizeof(*state))};
    return note(spy(p), spy(p)->real.create_sampler_state(p, state), made);
}
static void bind_vs(struct pipe_context *p, void *driver)
{
    spy(p)->shader[0] = noted(spy(p), driver);
    spy(p)->real.bind_vs_state(p, driver);
}
static void bind_fs(struct pipe_context *p, void *driver)
{
    spy(p)->shader[1] = noted(spy(p), driver);
    spy(p)->real.bind_fs_state(p, driver);
}
static void bind_samplers(struct pipe_context *p, mesa_shader_stage stage, unsigned start,
                          unsigned count, void **samplers)
{
    for (unsigned i = 0; i < count && start + i < SLOTS; i++)
        spy(p)->sampler[stage == MESA_SHADER_FRAGMENT][start + i] =
            noted(spy(p), samplers ? samplers[i] : NULL).from;
    spy(p)->real.bind_sampler_states(p, stage, start, count, samplers);
}
static void set_views(struct pipe_context *p, mesa_shader_stage stage, unsigned start,
                      unsigned count, unsigned trailing, struct pipe_sampler_view **views)
{
    for (unsigned i = 0; i < count + trailing && start + i < SLOTS; i++) {
        const struct pipe_sampler_view *v = views && i < count ? views[i] : NULL;
        const unsigned words[] = {
            v ? v->format : 0,
            v ? v->target : 0,
            v ? v->swizzle_r : 0,
            v ? v->swizzle_g : 0,
            v ? v->swizzle_b : 0,
            v ? v->swizzle_a : 0,
            v ? v->u.tex.first_level : 0,
            v ? v->texture->format : 0,
            v ? v->texture->width0 : 0, /* the last level depends on the images it has had */
        };
        spy(p)->view[stage == MESA_SHADER_FRAGMENT][start + i] = digest(words, sizeof(words));
    }
    spy(p)->real.set_sampler_views(p, stage, start, count, trailing, views);
}
static void draw_vbo(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                     const struct pipe_draw_indirect_info *indirect,
                     const struct pipe_draw_start_count_bias *draws, unsigned count)
{
    (void)info, (void)drawid, (void)indirect, (void)draws, (void)count;
    struct spy *s = spy(p);
    memset(&s->drawn, 0, sizeof(s->drawn));
    for (unsigned stage = 0; stage < STAGES; stage++) {
        const struct object *o = &s->shader[stage];
        struct part *r = s->drawn.part[stage];
        r[0] = o->from;
        for (unsigned i = 0; i < SLOTS; i++) {
            if (o->samplers >> i & 1)
                r[1 + i] = s->sampler[stage][i];
            if (o->views >> i & 1)
                r[1 + SLOTS + i] = s->view[stage][i];
        }
    }
}

/* ---- the contexts ---- */
static void context_use(unsigned which)
{
    CHECK(st_api_make_current(spies[which].st, NULL, NULL));
}
static void context_open(unsigned which, bool share)
{
    struct st_context_attribs attribs = {.profile = API_OPENGL_COMPAT};
    enum st_context_error error;
    struct spy *s = &spies[which];
    memset(s, 0, sizeof(*s));
    s->st = st_api_create_context(&frontend, &attribs, &error, share ? spies[0].st : NULL);
    CHECK(s->st);
    struct pipe_context *p = s->st->pipe;
    s->real = *p;
    p->create_vs_state = create_vs, p->bind_vs_state = bind_vs;
    p->create_fs_state = create_fs, p->bind_fs_state = bind_fs;
    p->create_sampler_state = create_sampler, p->bind_sampler_states = bind_samplers;
    p->set_sampler_views = set_views, p->draw_vbo = draw_vbo;
    context_use(which);
}
static void context_close(unsigned which)
{
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(spies[which].st);
    spies[which].st = NULL;
}
static void platform_open(void)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    frontend.screen = poulsback_drm_screen_create(fd, NULL);
    CHECK(frontend.screen);
}
/* What the draw just made in the current context comes to. */
static struct result drawn(unsigned which)
{
    return spies[which].drawn;
}
/* What a draw in feedback mode comes to: it does not reach the driver. */
static struct result fed(const GLfloat *values, unsigned count)
{
    struct result r = {0};
    r.part[0][0] = digest(values, count * sizeof(*values));
    return r;
}

static void show_difference(const struct result *a, const struct result *b)
{
    for (unsigned stage = 0; stage < STAGES; stage++)
        for (unsigned i = 0; i < PARTS; i++)
            if (memcmp(&a->part[stage][i], &b->part[stage][i], sizeof(a->part[0][0])))
                fprintf(stderr, "%s %s %u\n", stage ? "fragment" : "vertex",
                        !i           ? "shader"
                        : i <= SLOTS ? "sampler"
                                     : "view",
                        i ? (i - 1) % SLOTS : 0);
}

/* ---- the state: a model of it, and its parts put into the current context ---- */
enum { UNITS = 2, TARGETS = 5, PER_TARGET = 5, TEXTURES = TARGETS * PER_TARGET, SAMPLERS = 2 };
static const GLenum targets[TARGETS] = {GL_TEXTURE_1D, GL_TEXTURE_2D, GL_TEXTURE_RECTANGLE,
                                        GL_TEXTURE_3D, GL_TEXTURE_CUBE_MAP};
enum { T_2D = 1, T_3D = 3 }; /* a depth texture has a target before T_3D */
static const GLenum formats[] = {GL_RGB,
                                 GL_RGBA,
                                 GL_ALPHA,
                                 GL_LUMINANCE,
                                 GL_INTENSITY,
                                 GL_LUMINANCE_ALPHA,
                                 GL_DEPTH_COMPONENT,
                                 GL_DEPTH_STENCIL};
enum { COLOUR_FORMATS = 6 };
struct sampling {
    unsigned filter, wrap, compare, function;
};
struct state {
    struct texture {
        GLenum format[2]; /* of level 0, of the levels below it */
        bool small;       /* it has the levels below 0 */
        bool broken;      /* level 0 (a cube's last face of it) has no size */
        struct sampling sampling;
        unsigned base, depth_mode, swizzle;
    } texture[TEXTURES];
    struct sampling sampler[SAMPLERS];
    struct unit {
        bool on[TARGETS];
        unsigned bound[TARGETS]; /* the texture of each target, 0 to PER_TARGET - 1 */
        unsigned mode, colour, generate, matrix, sampler;
        bool other_generation; /* the same coordinates in another mode */
        unsigned combine[2], source[2][3], operand[2][3], scale[2];
    } unit[UNITS];
    unsigned toggle; /* 1 << enum toggle */
    unsigned fog, program, target;
    bool feedback; /* for one draw */
};
static struct state now;
enum toggle {
    ALPHA_TEST,
    FOG,
    FOG_FROM_ARRAY,
    FOG_SIGNED,
    COLOUR_SUM,
    COLOURS,
    NORMALIZE,
    RESCALE,
    SPRITES,
    REPLACE_0, /* the coordinates of a point sprite, by unit */
    REPLACE_1,
    POINT_DISTANCE,
    SHADER_TWO_SIDE, /* a vertex shader's own */
    LIGHT,           /* from here on what GL_LIGHTING_BIT saves */
    SEPARATE,
    TWO_SIDE,
    LOCAL_VIEWER,
    SECOND_LIGHT,
    POSITIONAL,
    SPOT,
    ATTENUATED,
    DULL,
    COLOUR_MATERIAL,
    TOGGLES
};
static const GLenum modes[] = {GL_MODULATE, GL_REPLACE, GL_DECAL, GL_BLEND, GL_ADD, GL_COMBINE};
static const GLenum combines[] = {GL_REPLACE,  GL_MODULATE,    GL_ADD,      GL_ADD_SIGNED,
                                  GL_SUBTRACT, GL_INTERPOLATE, GL_DOT3_RGB, GL_DOT3_RGBA};
enum { ALPHA_COMBINES = 6 };
static const GLenum sources[] = {GL_TEXTURE,       GL_PREVIOUS, GL_CONSTANT,
                                 GL_PRIMARY_COLOR, GL_TEXTURE0, GL_TEXTURE1};
static const GLenum operands[] = {GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_COLOR,
                                  GL_ONE_MINUS_SRC_COLOR};
static const GLenum depth_modes[] = {GL_LUMINANCE, GL_INTENSITY, GL_ALPHA, GL_RED};
static const GLint swizzles[][4] = {{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA},
                                    {GL_BLUE, GL_ALPHA, GL_RED, GL_ONE},
                                    {GL_ALPHA, GL_ALPHA, GL_ZERO, GL_RED}};
static const GLfloat colours[][4] = {{0, 0, 0, 0}, {.9f, .2f, .5f, .7f}, {.3f, .8f, .1f, .4f}};

static void put_image(GLenum target, unsigned t, unsigned level, unsigned seed, bool sized)
{
    static uint32_t texels[4 * 4 * 4];
    const struct texture *x = &now.texture[t];
    const GLenum format = x->format[level > 0];
    const GLsizei n = sized ? 4 >> level : 0;
    const bool depth = format == GL_DEPTH_COMPONENT, both = format == GL_DEPTH_STENCIL;
    const GLenum layout = depth || both ? format : GL_RGBA;
    const GLenum type = depth ? GL_UNSIGNED_INT : both ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_BYTE;
    for (unsigned i = 0; i < ARRAY_SIZE(texels); i++)
        texels[i] = (seed * 977u + level * 131u + i + 1u) * 2654435761u;
    if (target == GL_TEXTURE_1D)
        GL(TexImage1D)(target, level, format, n, 0, layout, type, texels);
    else if (target == GL_TEXTURE_3D)
        GL(TexImage3D)(target, level, format, n, n, n, 0, layout, type, texels);
    else
        GL(TexImage2D)(target, level, format, n, n, 0, layout, type, texels);
}
static void put_sampling(const struct sampling *s, GLenum target, GLuint sampler)
{
    const GLint wrap = target == GL_TEXTURE_RECTANGLE || !s->wrap ? GL_CLAMP_TO_EDGE
                       : s->wrap == 1                             ? GL_REPEAT
                                                                  : GL_CLAMP_TO_BORDER;
    const GLint filter =
        target == GL_TEXTURE_RECTANGLE || !s->filter ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    const GLint values[][2] = {
        {GL_TEXTURE_MIN_FILTER, filter},
        {GL_TEXTURE_MAG_FILTER, GL_NEAREST},
        {GL_TEXTURE_WRAP_S, wrap},
        {GL_TEXTURE_COMPARE_MODE, s->compare ? GL_COMPARE_R_TO_TEXTURE : GL_NONE},
        {GL_TEXTURE_COMPARE_FUNC, s->function ? GL_GEQUAL : GL_LEQUAL},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(values); i++)
        if (sampler)
            GL(SamplerParameteri)(sampler, values[i][0], values[i][1]);
        else
            GL(TexParameteri)(target, values[i][0], values[i][1]);
}
/* Texture T is made and changed on a unit no draw uses, or on UNIT where it is bound. */
static void on_unit(unsigned t, unsigned unit)
{
    GL(ActiveTexture)(GL_TEXTURE0 + unit);
    GL(BindTexture)(targets[t / PER_TARGET], t + 1);
}
static void put_images(unsigned t)
{
    const GLenum target = targets[t / PER_TARGET];
    const struct texture *x = &now.texture[t];
    for (unsigned level = 0; level < (target == GL_TEXTURE_RECTANGLE ? 1 : 3); level++)
        for (unsigned face = 0; face < (target == GL_TEXTURE_CUBE_MAP ? 6 : 1); face++)
            put_image(target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face
                                                    : target,
                      t, level, t * 8 + face,
                      level ? x->small : !x->broken || (target == GL_TEXTURE_CUBE_MAP && face < 5));
}
static void put_parameters(unsigned t)
{
    const GLenum target = targets[t / PER_TARGET];
    const struct texture *x = &now.texture[t];
    put_sampling(&x->sampling, target, 0);
    GL(TexParameteri)(target, GL_TEXTURE_BASE_LEVEL, target == GL_TEXTURE_RECTANGLE ? 0 : x->base);
    GL(TexParameteri)(target, GL_TEXTURE_MAX_LEVEL, target == GL_TEXTURE_RECTANGLE ? 0 : 2);
    GL(TexParameteri)(target, GL_DEPTH_TEXTURE_MODE, depth_modes[x->depth_mode]);
    GL(TexParameteriv)(target, GL_TEXTURE_SWIZZLE_RGBA, swizzles[x->swizzle]);
}
static void put_sampler(unsigned s)
{
    put_sampling(&now.sampler[s], 0, 1 + s);
}
static void put_bound(unsigned u, unsigned target)
{
    on_unit(target * PER_TARGET + now.unit[u].bound[target], u);
}
static void put_flag(GLenum name, bool on)
{
    if (on)
        GL(Enable)(name);
    else
        GL(Disable)(name);
}
static void put_on(unsigned u, unsigned target)
{
    GL(ActiveTexture)(GL_TEXTURE0 + u);
    put_flag(targets[target], now.unit[u].on[target]);
}
static void put_environment(unsigned u)
{
    const struct unit *x = &now.unit[u];
    GL(ActiveTexture)(GL_TEXTURE0 + u);
    GL(TexEnvi)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)modes[x->mode]);
    GL(TexEnvfv)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, colours[x->colour]);
    for (unsigned a = 0; a < 2; a++) { /* RGB, alpha */
        GL(TexEnvi)(GL_TEXTURE_ENV, a ? GL_COMBINE_ALPHA : GL_COMBINE_RGB,
                    (GLint)combines[x->combine[a]]);
        GL(TexEnvi)(GL_TEXTURE_ENV, a ? GL_ALPHA_SCALE : GL_RGB_SCALE, 1 << x->scale[a]);
        for (unsigned i = 0; i < 3; i++) {
            GL(TexEnvi)(GL_TEXTURE_ENV, (a ? GL_SOURCE0_ALPHA : GL_SOURCE0_RGB) + i,
                        (GLint)sources[x->source[a][i]]);
            GL(TexEnvi)(GL_TEXTURE_ENV, (a ? GL_OPERAND0_ALPHA : GL_OPERAND0_RGB) + i,
                        (GLint)operands[x->operand[a][i]]);
        }
    }
}
/* None; S; S and T; S, T and R. */
static void put_generation(unsigned u)
{
    static const GLenum mode[2][4] = {{0, GL_OBJECT_LINEAR, GL_SPHERE_MAP, GL_REFLECTION_MAP},
                                      {0, GL_EYE_LINEAR, GL_OBJECT_LINEAR, GL_NORMAL_MAP}};
    const unsigned g = now.unit[u].generate;
    GL(ActiveTexture)(GL_TEXTURE0 + u);
    for (unsigned i = 0; i < 3; i++) {
        if (i < g)
            GL(TexGeni)(GL_S + i, GL_TEXTURE_GEN_MODE,
                        (GLint)mode[now.unit[u].other_generation][g]);
        put_flag(GL_TEXTURE_GEN_S + i, i < g);
    }
}
static void put_matrix(unsigned u)
{
    GL(ActiveTexture)(GL_TEXTURE0 + u);
    GL(MatrixMode)(GL_TEXTURE);
    GL(LoadIdentity)();
    if (now.unit[u].matrix)
        GL(Translatef)(.25f * (GLfloat)now.unit[u].matrix, .5f, 0);
    GL(MatrixMode)(GL_MODELVIEW);
}
static void put_unit_sampler(unsigned u)
{
    GL(BindSampler)(u, now.unit[u].sampler); /* 0: none */
}
static void put_toggle(unsigned i)
{
    static const GLenum enables[TOGGLES] = {[ALPHA_TEST] = GL_ALPHA_TEST,
                                            [FOG] = GL_FOG,
                                            [COLOUR_SUM] = GL_COLOR_SUM,
                                            [NORMALIZE] = GL_NORMALIZE,
                                            [RESCALE] = GL_RESCALE_NORMAL,
                                            [SPRITES] = GL_POINT_SPRITE,
                                            [SHADER_TWO_SIDE] = GL_VERTEX_PROGRAM_TWO_SIDE,
                                            [LIGHT] = GL_LIGHTING,
                                            [SECOND_LIGHT] = GL_LIGHT1,
                                            [COLOUR_MATERIAL] = GL_COLOR_MATERIAL};
    const bool on = now.toggle >> i & 1;
    if (enables[i])
        put_flag(enables[i], on);
    switch (i) {
    case FOG_FROM_ARRAY:
        GL(Fogi)(GL_FOG_COORD_SRC, on ? GL_FOG_COORD : GL_FRAGMENT_DEPTH);
        break;
    case FOG_SIGNED:
        GL(Fogi)(GL_FOG_DISTANCE_MODE_NV, on ? GL_EYE_PLANE : GL_EYE_PLANE_ABSOLUTE_NV);
        break;
    case COLOURS:
        if (on)
            GL(EnableClientState)(GL_COLOR_ARRAY);
        else
            GL(DisableClientState)(GL_COLOR_ARRAY);
        break;
    case REPLACE_0:
    case REPLACE_1:
        GL(ActiveTexture)(GL_TEXTURE0 + i - REPLACE_0);
        GL(TexEnvi)(GL_POINT_SPRITE, GL_COORD_REPLACE, on);
        break;
    case POINT_DISTANCE:
        GL(PointParameterfv)(GL_POINT_DISTANCE_ATTENUATION, (const GLfloat[]){1, on ? .5f : 0, 0});
        break;
    case SEPARATE:
        GL(LightModeli)(GL_LIGHT_MODEL_COLOR_CONTROL,
                        on ? GL_SEPARATE_SPECULAR_COLOR : GL_SINGLE_COLOR);
        break;
    case TWO_SIDE:
        GL(LightModeli)(GL_LIGHT_MODEL_TWO_SIDE, on);
        break;
    case LOCAL_VIEWER:
        GL(LightModeli)(GL_LIGHT_MODEL_LOCAL_VIEWER, on);
        break;
    case POSITIONAL:
        GL(Lightfv)(GL_LIGHT0, GL_POSITION, (const GLfloat[]){.2f, .1f, 1, on});
        break;
    case SPOT:
        GL(Lightf)(GL_LIGHT0, GL_SPOT_CUTOFF, on ? 60 : 180);
        break;
    case ATTENUATED:
        GL(Lightf)(GL_LIGHT0, GL_LINEAR_ATTENUATION, on ? .5f : 0);
        break;
    case DULL:
        GL(Materialf)(GL_FRONT_AND_BACK, GL_SHININESS, on ? 0 : 3);
        break;
    case COLOUR_MATERIAL: /* what has followed the colour keeps the last one */
        if (!on)
            GL(Materialfv)(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, colours[1]);
        break;
    default:
        break;
    }
}
static void put_fog(void)
{
    static const GLint mode[] = {GL_LINEAR, GL_EXP, GL_EXP2};
    GL(Fogi)(GL_FOG_MODE, mode[now.fog]);
}
enum { FIXED, FRAGMENT_ARB, BOTH_GLSL, VERTEX_GLSL, PROGRAMS };
static void put_program(void)
{
    put_flag(GL_FRAGMENT_PROGRAM_ARB, now.program == FRAGMENT_ARB);
    GL(UseProgram)(now.program == BOTH_GLSL ? 1 : now.program == VERTEX_GLSL ? 2 : 0);
}

/* Into a colour buffer; into none of the framebuffer's; into a framebuffer that has only depth. */
enum { TO_COLOUR, TO_NONE, TO_DEPTH, DRAW_TARGETS };
static void put_target(void)
{
    GL(BindFramebuffer)(GL_FRAMEBUFFER, now.target == TO_DEPTH ? 2 : 1);
    if (now.target != TO_DEPTH)
        GL(DrawBuffer)(now.target == TO_NONE ? GL_NONE : GL_COLOR_ATTACHMENT0);
}

/* ---- a context with all of the state ---- */
static GLuint compile(GLenum stage, const char *source)
{
    GLint good = 0;
    const GLuint shader = GL(CreateShader)(stage);
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(GetShaderiv)(shader, GL_COMPILE_STATUS, &good);
    CHECK(good);
    return shader;
}
static void make_programs(void)
{
    static const char arb[] = "!!ARBfp1.0\nTEMP t;\nTEX t, fragment.texcoord[0], texture[0], 2D;\n"
                              "MUL result.color, t, fragment.color;\nEND\n",
                      vertex[] =
                          "void main() { gl_Position = ftransform();\n"
                          "gl_FrontColor = gl_Color.bgra; gl_TexCoord[0] = gl_MultiTexCoord0;\n"
                          "gl_TexCoord[1] = gl_MultiTexCoord1; gl_FogFragCoord = 0.5; }\n",
                      fragment[] =
                          "uniform sampler2D image;\nvoid main() {\n"
                          "gl_FragColor = texture2D(image, gl_TexCoord[0].xy) + gl_Color\n"
                          /* all of the coordinate: feedback returns no more than is read */
                          "+ gl_TexCoord[0].zwzw * 0.1; }\n";
    GLint linked = 0;
    GL(BindProgramARB)(GL_FRAGMENT_PROGRAM_ARB, 1);
    GL(ProgramStringARB)(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, sizeof(arb) - 1,
                         arb);
    const GLuint both = GL(CreateProgram)(), first = GL(CreateProgram)();
    CHECK(both == 1 && first == 2);
    const GLuint v = compile(GL_VERTEX_SHADER, vertex);
    GL(AttachShader)(both, v);
    GL(AttachShader)(both, compile(GL_FRAGMENT_SHADER, fragment));
    GL(AttachShader)(first, v);
    for (GLuint p = both; p <= first; p++) {
        GL(LinkProgram)(p);
        GL(GetProgramiv)(p, GL_LINK_STATUS, &linked);
        CHECK(linked);
    }
}
enum { SIZE = 8, SPARE_UNIT = 3 };
static void make_context(void)
{
    static const GLfloat vertices[4][16] = {
        /* position, normal, colour, coordinates of unit 0, of unit 1 */
        {-1, -1, .9f, 0, 0, 1, .9f, .1f, .4f, .9f, .1f, .1f, .2f, .9f, .1f, .4f},
        {1, -1, .1f, .6f, 0, .8f, .2f, .8f, .3f, .6f, .9f, .1f, .8f, .9f, .9f, .1f},
        {-1, 1, -.2f, 0, .6f, .8f, .5f, .4f, .9f, .3f, .1f, .9f, .9f, .1f, .1f, .7f},
        {1, 1, -.9f, -.6f, 0, .8f, .7f, .9f, .2f, .8f, .9f, .9f, .6f, .1f, .9f, .9f}};
    GLuint image[2], framebuffer[2], samplers[SAMPLERS];
    GL(GenFramebuffers)(2, framebuffer);
    CHECK(framebuffer[0] == 1 && framebuffer[1] == 2);
    GL(GenRenderbuffers)(2, image);
    for (unsigned depth = 0; depth < 2; depth++) {
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer[depth]);
        GL(BindRenderbuffer)(GL_RENDERBUFFER, image[depth]);
        GL(RenderbufferStorage)(GL_RENDERBUFFER, depth ? GL_DEPTH_COMPONENT24 : GL_RGBA8, SIZE,
                                SIZE);
        GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER,
                                    depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                                    GL_RENDERBUFFER, image[depth]);
        if (depth) {
            GL(DrawBuffer)(GL_NONE);
            GL(ReadBuffer)(GL_NONE);
        }
        CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    }
    GL(Viewport)(0, 0, SIZE, SIZE);
    GL(ClearColor)(.1f, .2f, .3f, .4f);
    GL(AlphaFunc)(GL_GREATER, .5f);
    GL(FogCoordf)(.4f);
    GL(Color4f)(.8f, .7f, .6f, .9f);
    GL(SecondaryColor3f)(.1f, .3f, .2f);
    GL(PointSize)(3);
    GL(Enable)(GL_LIGHT0);
    GL(Lightfv)(GL_LIGHT1, GL_DIFFUSE, colours[2]);
    GL(Materialfv)(GL_FRONT_AND_BACK, GL_SPECULAR, colours[2]);
    GL(VertexPointer)(3, GL_FLOAT, 64, vertices[0]);
    GL(NormalPointer)(GL_FLOAT, 64, &vertices[0][3]);
    GL(ColorPointer)(4, GL_FLOAT, 64, &vertices[0][6]);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_NORMAL_ARRAY);
    for (unsigned u = 0; u < UNITS; u++) {
        GL(ClientActiveTexture)(GL_TEXTURE0 + u);
        GL(TexCoordPointer)(3, GL_FLOAT, 64, &vertices[0][10 + 3 * u]);
        GL(EnableClientState)(GL_TEXTURE_COORD_ARRAY);
    }
    make_programs();
    GL(GenSamplers)(SAMPLERS, samplers);
    CHECK(samplers[0] == 1 && samplers[SAMPLERS - 1] == SAMPLERS);
    for (unsigned t = 0; t < TEXTURES; t++) {
        on_unit(t, SPARE_UNIT);
        put_images(t);
        put_parameters(t);
        /* Only here: GL takes the border's colour for a change even where it is the same. */
        GL(TexParameterfv)(targets[t / PER_TARGET], GL_TEXTURE_BORDER_COLOR, colours[1]);
    }
    for (unsigned s = 0; s < SAMPLERS; s++) {
        put_sampler(s);
        GL(SamplerParameterfv)(samplers[s], GL_TEXTURE_BORDER_COLOR, colours[1]);
    }
    for (unsigned u = 0; u < UNITS; u++) {
        for (unsigned target = 0; target < TARGETS; target++)
            put_bound(u, target), put_on(u, target);
        put_environment(u), put_generation(u), put_matrix(u), put_unit_sampler(u);
    }
    for (unsigned i = 0; i < TOGGLES; i++)
        put_toggle(i);
    put_fog();
    put_program();
    put_target();
}
static struct result draw(unsigned which, bool clear)
{
    static GLfloat values[256];
    GLint count = 0;
    if (clear) /* brings the framebuffer's state up to date before the draw */
        GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (now.feedback) {
        GL(FeedbackBuffer)(ARRAY_SIZE(values), GL_4D_COLOR_TEXTURE, values);
        GL(RenderMode)(GL_FEEDBACK);
    }
    GL(DrawArrays)(now.toggle >> SPRITES & 1 ? GL_POINTS : GL_TRIANGLE_STRIP, 0, 4);
    if (now.feedback) {
        count = GL(RenderMode)(GL_RENDER);
        CHECK(count > 0);
    }
    const GLenum error = GL(GetError)();
    if (error)
        fprintf(stderr, "GL error 0x%x\n", error);
    CHECK(!error);
    return now.feedback ? fed(values, (unsigned)count) : drawn(which);
}
/* Back to the living context. Making it current asks for its programs again; a draw takes that away,
 * so that the next change stands alone. */
static void live_on(void)
{
    const bool feedback = now.feedback;
    context_use(0);
    now.feedback = false;
    draw(0, true);
    now.feedback = feedback;
}

/* ---- the changes ---- */
static uint32_t seed;
static unsigned any(unsigned below)
{
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 16) % below;
}
static GLenum any_format(unsigned target)
{
    if (target < T_3D && !any(3))
        return formats[COLOUR_FORMATS + any(ARRAY_SIZE(formats) - COLOUR_FORMATS)];
    return formats[any(COLOUR_FORMATS)];
}
static void any_images(unsigned t)
{
    struct texture *x = &now.texture[t];
    x->format[0] = any_format(t / PER_TARGET);
    x->format[1] = any(2) ? x->format[0] : any_format(t / PER_TARGET);
    x->small = any(4), x->broken = !any(8);
}
static void any_sampling(struct sampling *s)
{
    s->filter = !any(4), s->wrap = any(3), s->compare = any(2), s->function = any(2);
}
static void any_parameters(unsigned t)
{
    struct texture *x = &now.texture[t];
    any_sampling(&x->sampling);
    x->base = !any(3), x->depth_mode = any(ARRAY_SIZE(depth_modes));
    x->swizzle = any(2) ? 0 : any(ARRAY_SIZE(swizzles));
}
static void any_environment(struct unit *x)
{
    x->mode = any(3) ? any(ARRAY_SIZE(modes)) : ARRAY_SIZE(modes) - 1; /* more of GL_COMBINE */
    x->colour = any(ARRAY_SIZE(colours));
    for (unsigned a = 0; a < 2; a++) {
        x->combine[a] = any(a ? ALPHA_COMBINES : ARRAY_SIZE(combines)), x->scale[a] = any(3);
        for (unsigned i = 0; i < 3; i++) {
            x->source[a][i] = any(ARRAY_SIZE(sources));
            x->operand[a][i] = any(a ? 2 : ARRAY_SIZE(operands));
        }
    }
}
/* A texture that unit U samples, or could. */
static unsigned near_texture(unsigned u)
{
    const unsigned target = any(2) ? T_2D : any(TARGETS);
    return target * PER_TARGET + (any(4) ? now.unit[u].bound[target] : any(PER_TARGET));
}
enum change {
    BIND,
    BIND_AGAIN,
    ENABLE,
    ENVIRONMENT,
    SCALE,
    GENERATION,
    GENERATION_MODE, /* up to here also between glPushAttrib and glPopAttrib */
    MATRIX,
    IMAGES,
    IMAGES_ELSEWHERE,
    PARAMETERS,
    SAMPLER,
    UNIT_SAMPLER,
    COMPARE,
    TOGGLE,
    TOGGLE_FOG,
    TOGGLE_POINTS,
    TOGGLE_LIGHT,
    FOG_MODE,
    PROGRAM,
    TARGET,
    FEEDBACK,
    BLIT,
    CHANGES
};
static void turn(unsigned toggle)
{
    now.toggle ^= 1u << toggle;
    put_toggle(toggle);
}
static void change(enum change what)
{
    const unsigned u = any(UNITS), target = any(TARGETS), t = near_texture(u);
    struct unit *x = &now.unit[u];
    switch (what) {
    case BIND:
    case BIND_AGAIN:
        x->bound[target] = any(PER_TARGET);
        put_bound(u, target);
        break;
    case ENABLE:
        x->on[target] = !x->on[target];
        put_on(u, target);
        break;
    case ENVIRONMENT:
        any_environment(x);
        put_environment(u);
        break;
    case SCALE:
        x->scale[any(2)] = any(3);
        put_environment(u);
        break;
    case GENERATION:
        x->generate = any(2) ? 0 : any(4);
        put_generation(u);
        break;
    case GENERATION_MODE:
        x->other_generation = !x->other_generation;
        put_generation(u);
        break;
    case MATRIX:
        x->matrix = any(3);
        put_matrix(u);
        break;
    case IMAGES:
        any_images(t);
        on_unit(t, u);
        put_images(t);
        put_bound(u, t / PER_TARGET);
        break;
    case IMAGES_ELSEWHERE: /* GL shows the change to a context that binds the texture again */
        any_images(t);
        context_use(2);
        on_unit(t, 0);
        put_images(t);
        GL(Finish)();
        live_on();
        for (unsigned i = 0; i < UNITS; i++)
            put_bound(i, t / PER_TARGET);
        break;
    case PARAMETERS:
        any_parameters(t);
        on_unit(t, u);
        put_parameters(t);
        put_bound(u, t / PER_TARGET);
        break;
    case SAMPLER: {
        const unsigned s = any(SAMPLERS);
        any_sampling(&now.sampler[s]);
        put_sampler(s);
        break;
    }
    case UNIT_SAMPLER:
        x->sampler = any(2) ? 0 : 1 + any(SAMPLERS);
        put_unit_sampler(u);
        break;
    case COMPARE: /* alone, where the unit takes it from */
        if (x->sampler) {
            now.sampler[x->sampler - 1].compare ^= 1;
            put_sampler(x->sampler - 1);
            break;
        }
        now.texture[t].sampling.compare ^= 1;
        on_unit(t, u);
        put_parameters(t);
        put_bound(u, t / PER_TARGET);
        break;
    case TOGGLE:
        turn(any(TOGGLES));
        break;
    case TOGGLE_FOG:
        turn(FOG + any(FOG_SIGNED - FOG + 1));
        break;
    case TOGGLE_POINTS:
        turn(SPRITES + any(REPLACE_1 - SPRITES + 1));
        break;
    case TOGGLE_LIGHT:
        turn(LIGHT + any(TWO_SIDE - LIGHT + 1));
        break;
    case FOG_MODE:
        now.fog = any(3);
        put_fog();
        break;
    case PROGRAM:
        now.program = any(2) ? FIXED : any(PROGRAMS);
        put_program();
        break;
    case TARGET: /* without a colour buffer the fragment program has nothing to compute */
        now.target = any(3) ? TO_COLOUR : any(DRAW_TARGETS);
        put_target();
        break;
    case FEEDBACK:
        now.feedback = true;
        break;
    case BLIT: { /* Mesa's own draws, which put the samplers back */
        static const uint8_t texel[4] = {1, 2, 3, 4};
        GL(ActiveTexture)(GL_TEXTURE0 + SPARE_UNIT);
        GL(BindTexture)(GL_TEXTURE_2D, TEXTURES + 1);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
        GL(GenerateMipmap)(GL_TEXTURE_2D);
        GL(DrawPixels)(1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texel);
        break;
    }
    case CHANGES:
        break;
    }
}
/* The end of a list: with fixed-function lighting each toggle alone, there and back; the comparison
 * of a depth texture, its own and a sampler object's; into GL_COMBINE and back; two-sided colour of a
 * vertex shader; and the alpha test without a colour buffer. */
enum { SWEEP_COMPARE = 1 + 2 * TOGGLES, SWEEP = SWEEP_COMPARE + 14 };
static void sweep(unsigned n)
{
    struct unit *x = &now.unit[0];
    const unsigned t = T_2D * PER_TARGET + x->bound[T_2D], part = n - SWEEP_COMPARE;
    if (!n) {
        now.program = FIXED, now.target = TO_COLOUR;
        put_program(), put_target();
        now.toggle |= 1u << LIGHT;
        put_toggle(LIGHT);
    } else if (n < SWEEP_COMPARE) {
        turn((n - 1) / 2);
    } else if (!part) {
        now.texture[t] = (struct texture){.format = {GL_DEPTH_COMPONENT, GL_DEPTH_COMPONENT}};
        x->mode = 0, x->sampler = 0;
        for (unsigned target = 0; target < TARGETS; target++) {
            x->on[target] = target == T_2D;
            put_on(0, target);
        }
        on_unit(t, 0);
        put_images(t), put_parameters(t);
        put_environment(0), put_unit_sampler(0);
    } else if (part < 3) {
        now.texture[t].sampling.compare ^= 1;
        on_unit(t, 0);
        put_parameters(t);
    } else if (part == 3) {
        x->sampler = 1;
        now.sampler[0].filter = 0;
        put_sampler(0), put_unit_sampler(0);
    } else if (part < 6) {
        now.sampler[0].compare ^= 1;
        put_sampler(0);
    } else if (part < 8) {
        x->mode = part == 6 ? ARRAY_SIZE(modes) - 1 : 0;
        put_environment(0);
    } else if (part == 8) {
        now.program = VERTEX_GLSL;
        put_program();
    } else if (part < 11) {
        turn(SHADER_TWO_SIDE);
    } else if (part == 11) {
        now.program = FIXED, now.target = TO_NONE;
        put_program(), put_target();
    } else {
        turn(ALPHA_TEST);
    }
}

/* ---- the comparison ---- */
static void show(void)
{
    for (unsigned u = 0; u < UNITS; u++) {
        const struct unit *x = &now.unit[u];
        fprintf(stderr, "unit %u: mode 0x%x, generate %u, matrix %u, sampler %u\n", u,
                modes[x->mode], x->generate, x->matrix, x->sampler);
        for (unsigned target = 0; target < TARGETS; target++) {
            const struct texture *t = &now.texture[target * PER_TARGET + x->bound[target]];
            fprintf(stderr, "  %s 0x%x: texture %u, formats 0x%x 0x%x%s%s, base %u, compare %u\n",
                    x->on[target] ? "on " : "off", targets[target],
                    target * PER_TARGET + x->bound[target] + 1, t->format[0], t->format[1],
                    t->small ? "" : ", no small levels", t->broken ? ", broken" : "", t->base,
                    t->sampling.compare);
        }
    }
    fprintf(stderr, "toggles 0x%x, fog %u, program %u, target %u, feedback %u\n", now.toggle,
            now.fog, now.program, now.target, now.feedback);
}
/* Draws in the living context and in a new one with the same state. */
static bool same_draw(unsigned list, unsigned step, struct result *r)
{
    *r = draw(0, any(4));
    context_open(1, false);
    make_context();
    const struct result fresh = draw(1, true);
    context_close(1);
    live_on();
    if (!memcmp(r, &fresh, sizeof(fresh)))
        return true;
    fprintf(stderr, "list %u, step %u: not what a new context draws\n", list, step);
    show_difference(r, &fresh);
    show();
    return false;
}
/* A draw in feedback mode is followed by one that is not. */
static bool same(unsigned list, unsigned step, struct result *r)
{
    if (now.feedback) {
        const bool good = same_draw(list, step, r);
        now.feedback = false;
        if (!good)
            return false;
    }
    return same_draw(list, step, r);
}
enum { LISTS = 16, RANDOM = 100, STEPS = RANDOM + SWEEP };
static unsigned run(unsigned list, unsigned steps, unsigned *different)
{
    struct result last = {{0}}, r;
    unsigned failed = 0;
    seed = list;
    memset(&now, 0, sizeof(now));
    for (unsigned t = 0; t < TEXTURES; t++) {
        any_images(t);
        any_parameters(t);
    }
    now.toggle = any(1u << 16) << 8 ^ any(1u << 16);
    now.toggle &= (1u << TOGGLES) - 1;
    for (unsigned u = 0; u < UNITS; u++) {
        now.unit[u].on[T_2D] = true;
        any_environment(&now.unit[u]);
    }
    context_open(0, false);
    make_context();
    context_open(2, true);
    live_on();
    for (unsigned step = 0; step < steps && !failed; step++) {
        if (step >= RANDOM) {
            sweep(step - RANDOM);
            failed += !same(list, step, &r);
        } else if (any(8)) {
            for (unsigned n = 1 + !any(3); n--;)
                change(any(CHANGES));
            failed += !same(list, step, &r);
        } else if (any(2)) {
            if (any(4)) { /* with one of the two stages a shader */
                now.program = any(2) ? VERTEX_GLSL : FRAGMENT_ARB;
                put_program();
                now.toggle |= 1u << LIGHT;
                put_toggle(LIGHT);
            }
            const unsigned saved = now.toggle;
            GL(PushAttrib)(GL_LIGHTING_BIT);
            for (unsigned n = 1 + !any(3); n--;)
                turn(LIGHT + any(TOGGLES - LIGHT));
            failed += !same(list, step, &r);
            GL(PopAttrib)();
            now.toggle = saved;
            failed += !same(list, step, &r);
        } else {
            struct unit saved[UNITS];
            memcpy(saved, now.unit, sizeof(saved));
            GL(PushAttrib)(GL_TEXTURE_BIT);
            for (unsigned n = 1 + any(3); n--;)
                change(any(GENERATION_MODE + 1));
            failed += !same(list, step, &r);
            GL(PopAttrib)();
            memcpy(now.unit, saved, sizeof(saved));
            failed += !same(list, step, &r);
        }
        *different += !!memcmp(&last, &r, sizeof(r));
        last = r;
    }
    context_close(2);
    context_close(0);
    return failed;
}
int main(int argc, char **argv)
{
    unsigned failed = 0, different = 0;
    platform_open();
    if (argc > 1) {
        const unsigned steps = argc > 2 ? (unsigned)atoi(argv[2]) + 1 : STEPS;
        failed = run((unsigned)atoi(argv[1]), steps, &different);
        show();
    } else {
        for (unsigned list = 1; list <= LISTS; list++)
            failed += run(list, STEPS, &different);
    }
    printf("texture units: %u lists differ from new contexts, %u changes seen\n", failed,
           different);
    return failed || !different;
}
