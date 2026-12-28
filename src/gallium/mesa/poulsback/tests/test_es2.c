// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What an OpenGL ES 2 program is promised, through a real GL context of the locked Mesa on the
 * product's screen, over the capability table's kernel (test_captable_kernel.c).
 *
 * GL_EXT_shadow_samplers gives sampler2DShadow a default precision in both stages, so a shader that
 * enables it need not name one (lowp), and may set another with a precision statement. Without the
 * extension the type stays refused.
 *
 * Both stages compute integers in 32-bit floats, which hold them exactly up to 2^24, and
 * glGetShaderPrecisionFormat says so for every precision. That of floats is IEEE's.
 *
 * usage: poulsback-es2 */
#include "test_captable.h"
#include "poulsback_public.h"
#include "compiler/nir/nir.h"
#include "main/mtypes.h"
#include "main/shaderobj.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* Whether BODY compiles for STAGE behind HEAD. */
static bool compiles(GLenum stage, const char *head, const char *body)
{
    const char *const text[] = {"#version 100\n", head, body};
    const GLuint shader = GL(CreateShader)(stage);
    GLint status;
    GL(ShaderSource)(shader, ARRAY_SIZE(text), text, NULL);
    GL(CompileShader)(shader);
    GL(GetShaderiv)(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[256] = "";
        GL(GetShaderInfoLog)(shader, sizeof(log), NULL, log);
        printf("not compiled: %s", log);
    }
    GL(DeleteShader)(shader);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    return status;
}
static void shadow_precision(void)
{
    static const char enable[] = "#extension GL_EXT_shadow_samplers : require\n",
                      lowp[] = "#extension GL_EXT_shadow_samplers : require\n"
                               "precision lowp sampler2DShadow;\n";
    static const char fragment[] =
        "precision mediump float; varying vec4 v; uniform sampler2DShadow s;\n"
        "void main() { gl_FragColor = vec4(shadow2DEXT(s, v.xyz), shadow2DProjEXT(s, v), 0, 1); }";
    static const char vertex[] = "uniform sampler2DShadow s; attribute vec4 a;\n"
                                 "void main() { gl_Position = a; }\n";
    CHECK(strstr((const char *)GL(GetString)(GL_EXTENSIONS), "GL_EXT_shadow_samplers"));
    CHECK(compiles(GL_FRAGMENT_SHADER, lowp, fragment) && compiles(GL_VERTEX_SHADER, lowp, vertex));
    CHECK(compiles(GL_FRAGMENT_SHADER, enable, fragment));
    CHECK(compiles(GL_VERTEX_SHADER, enable, vertex));
    CHECK(!compiles(GL_FRAGMENT_SHADER, "", fragment) && !compiles(GL_VERTEX_SHADER, "", vertex));
}
/* The precision of a sampler2DShadow without one, in the fragment stage. */
static unsigned default_precision(struct st_context *st)
{
    static const char *const text =
        "#extension GL_EXT_shadow_samplers : require\n"
        "precision mediump float; varying vec4 v; uniform sampler2DShadow s;\n"
        "void main() { gl_FragColor = vec4(shadow2DEXT(s, v.xyz)); }";
    const GLuint shader = GL(CreateShader)(GL_FRAGMENT_SHADER);
    unsigned precision = GLSL_PRECISION_NONE;
    GL(ShaderSource)(shader, 1, &text, NULL);
    GL(CompileShader)(shader);
    nir_foreach_variable_with_modes(v, _mesa_lookup_shader(st->ctx, shader)->nir, nir_var_uniform)
    {
        if (!strcmp(v->name, "s"))
            precision = v->data.precision;
    }
    GL(DeleteShader)(shader);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    return precision;
}
static void integer_precision(void)
{
    static const GLenum stages[] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    static const GLenum types[] = {GL_LOW_INT,   GL_MEDIUM_INT,   GL_HIGH_INT,
                                   GL_LOW_FLOAT, GL_MEDIUM_FLOAT, GL_HIGH_FLOAT};
    for (unsigned k = 0; k < ARRAY_SIZE(stages); k++)
        for (unsigned n = 0; n < ARRAY_SIZE(types); n++) {
            GLint range[2] = {-1, -1}, precision = -1;
            GL(GetShaderPrecisionFormat)(stages[k], types[n], range, &precision);
            CHECK(n < 3 ? range[0] == 24 && range[1] == 24 && precision == 0
                        : range[0] == 127 && range[1] == 127 && precision == 23);
        }
    CHECK(GL(GetError)() == GL_NO_ERROR);
}

int main(void)
{
    static struct pipe_frontend_screen frontend;
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    frontend.screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGLES2, NULL);
    shadow_precision();
    CHECK(default_precision(st) == GLSL_PRECISION_LOW);
    integer_precision();
    st_destroy_context(st);
    frontend.screen->destroy(frontend.screen);
    CHECK(!captable_held());
    return 0;
}
