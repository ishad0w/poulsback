// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Mesa's on-disk cache of linked GLSL programs behind the published screen: the screen's
 * get_disk_shader_cache, the inputs of its key, and that a program taken from the cache is the
 * program a fresh link makes.
 *
 * Each run is a process of its own with real GL contexts of the locked Mesa on the product's
 * screen and context, over the capability table's kernel (test_captable_kernel.c); runs share only
 * the cache directory. What the driver is handed is compared as the serialized NIR of every
 * create_vs_state and create_fs_state, so an equal digest is equal machine code.
 *
 * usage: poulsback-disk-cache */
#include "test_captable.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "compiler/nir/nir_serialize.h"
#include "main/mtypes.h"
#include "main/shaderobj.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/blob.h"
#include "util/build_id.h"
#include "util/disk_cache.h"
#include "util/mesa-blake3.h"
#include <ftw.h>
#include <link.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* ---- the identity the driver reads: the real build id, another build's, or none ---- */
static enum { BUILD_REAL, BUILD_OTHER, BUILD_NONE } build = BUILD_REAL;
static const struct {
    ElfW(Nhdr) header;
    char name[4];
    uint8_t id[20];
} other_build = {{4, 20, NT_GNU_BUILD_ID}, "GNU", {1, 2, 3}};
const struct build_id_note *__real_build_id_find_nhdr_for_addr(const void *addr);
const struct build_id_note *__wrap_build_id_find_nhdr_for_addr(const void *addr);
const struct build_id_note *__wrap_build_id_find_nhdr_for_addr(const void *addr)
{
    if (build == BUILD_REAL)
        return __real_build_id_find_nhdr_for_addr(addr);
    return build == BUILD_OTHER ? (const struct build_id_note *)&other_build : NULL;
}
/* a setuid process, as Mesa's __normal_user sees one */
static bool setuid_process;
uid_t __real_geteuid(void);
uid_t __wrap_geteuid(void);
uid_t __wrap_geteuid(void)
{
    return __real_geteuid() + (setuid_process ? 1u : 0u);
}

/* ---- the programs ---- */
#define VERTEX                                                                                     \
    "#version 120\n"                                                                               \
    "attribute vec4 position, extra;\n"                                                            \
    "uniform mat4 matrix;\n"                                                                       \
    "varying vec4 colour;\n"                                                                       \
    "void main() { gl_Position = matrix * position; colour = extra; }\n"
static char too_long[1u << 20];
static const struct program {
    const char *name, *vertex, *fragment;
    bool es, links;
} programs[] = {
    {"plain", VERTEX,
     "#version 120\n"
     "uniform sampler2D image;\n"
     "uniform vec4 tint = vec4(0.25, 0.5, 0.75, 1.0);\n"
     "uniform float table[3] = float[3](1.0, 2.0, 3.0);\n"
     "varying vec4 colour;\n"
     "void main() { gl_FragColor = texture2D(image, colour.xy) * tint + table[1] * colour; }\n",
     false, true},
    /* the backend refuses it for a construct: it links with a warning, and its draws are skipped */
    {"no position",
     "attribute vec4 position, extra;\n"
     "uniform mat4 matrix;\n"
     "varying vec4 colour;\n"
     "void main() { colour = matrix * position + extra; }\n",
     "precision mediump float;\n"
     "varying vec4 colour;\n"
     "void main() { gl_FragColor = colour; }\n",
     true, true},
    /* and for a resource limit: its link fails */
    {"too long", VERTEX, too_long, false, false},
};
enum { PROGRAMS = ARRAY_SIZE(programs) };

/* What a client sees of a program, and what the driver was handed for it. */
struct seen {
    GLint compiled[2], linked, uniforms, matrix, tint, table, position, extra;
    GLfloat tint_value[4], table_value;
    char log[256];
    uint8_t handed[BLAKE3_KEY_LEN];   /* of every shader handed over, from the link to the draw */
    unsigned at_link, shaders, skips; /* AT_LINK of the SHADERS were handed over by the link */
    char skip[96];
    bool cached; /* taken from the cache: never part of the comparison */
};
struct run {
    bool hook, cache;
    GLint formats;
    uint8_t key[BLAKE3_KEY_LEN];
    struct seen program[PROGRAMS];
    GLint stage_compiled, es_compiled, es_linked, extension_compiled;
    bool es_cached;
    char link_log[128];
    GLint binary_linked, binary_length;
    unsigned worker_links;
};

static struct seen *current;
static blake3_hasher handed;
static void *(*real_vs)(struct pipe_context *, const struct pipe_shader_state *);
static void *(*real_fs)(struct pipe_context *, const struct pipe_shader_state *);
static void note_shader(const struct pipe_shader_state *s)
{
    if (!current || s->type != PIPE_SHADER_IR_NIR)
        return;
    struct blob blob;
    blob_init(&blob);
    nir_serialize(&blob, s->ir.nir, true);
    _mesa_blake3_update(&handed, blob.data, blob.size);
    blob_finish(&blob);
    current->shaders++;
}
static void *spy_vs(struct pipe_context *p, const struct pipe_shader_state *s)
{
    note_shader(s);
    return real_vs(p, s);
}
static void *spy_fs(struct pipe_context *p, const struct pipe_shader_state *s)
{
    note_shader(s);
    return real_fs(p, s);
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    (void)what;
    if (current && !current->skips++)
        snprintf(current->skip, sizeof(current->skip), "%s", why ? why : "");
}

/* ---- a process's GL ---- */
static struct pipe_frontend_screen frontend;
/* A context made current, its shaders noted, in the share group of SHARE. */
static struct st_context *context_shared(gl_api api, struct st_context *share)
{
    struct st_context *st = gl_context_current(&frontend, api, share);
    real_vs = st->pipe->create_vs_state, real_fs = st->pipe->create_fs_state;
    st->pipe->create_vs_state = spy_vs, st->pipe->create_fs_state = spy_fs;
    return st;
}
static struct st_context *context(gl_api api)
{
    return context_shared(api, NULL);
}
static void context_end(struct st_context *st)
{
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
}
static GLuint compile(GLenum stage, const char *source, GLint *status)
{
    const GLuint shader = GL(CreateShader)(stage);
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(GetShaderiv)(shader, GL_COMPILE_STATUS, status);
    return shader;
}
static GLuint link_shaders(GLuint vertex, GLuint fragment, GLint *linked, bool *cached)
{
    const GLuint program = GL(CreateProgram)();
    GL(AttachShader)(program, vertex);
    GL(AttachShader)(program, fragment);
    GL(BindAttribLocation)(program, 3, "extra");
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, linked);
    GET_CURRENT_CONTEXT(ctx);
    *cached = _mesa_lookup_shader_program(ctx, program)->data->LinkStatus == LINKING_SKIPPED;
    return program;
}
static GLuint link_pair(const char *vertex, const char *fragment, GLint compiled[2], GLint *linked,
                        bool *cached)
{
    const GLuint first = compile(GL_VERTEX_SHADER, vertex, &compiled[0]),
                 second = compile(GL_FRAGMENT_SHADER, fragment, &compiled[1]);
    return link_shaders(first, second, linked, cached);
}
/* A 64 x 64 target and a texture to read. */
static void target(void)
{
    GLuint texture;
    gl_target(64);
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
}
/* Draws with PROGRAM as it is, then under a user clip plane, which is lowered into another variant
 * of the vertex program. */
static void draw(GLuint program)
{
    static const GLfloat vertices[3][8] = {
        {-1, -1, 0, 1, 0, 0, 0, 1}, {1, -1, 0, 1, 1, 0, 0, 1}, {-1, 1, 0, 1, 0, 1, 0, 1}};
    const GLfloat identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    GL(UseProgram)(program);
    GL(UniformMatrix4fv)(GL(GetUniformLocation)(program, "matrix"), 1, GL_FALSE, identity);
    const GLint position = GL(GetAttribLocation)(program, "position");
    GL(VertexAttribPointer)((GLuint)position, 4, GL_FLOAT, GL_FALSE, 32, vertices[0]);
    GL(VertexAttribPointer)(3, 4, GL_FLOAT, GL_FALSE, 32, &vertices[0][4]);
    GL(EnableVertexAttribArray)((GLuint)position);
    GL(EnableVertexAttribArray)(3);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Enable)(GL_CLIP_PLANE0);
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Disable)(GL_CLIP_PLANE0);
    GL(Finish)();
}
static void see(const struct program *p, struct seen *s)
{
    current = s;
    _mesa_blake3_init(&handed);
    const GLuint program = link_pair(p->vertex, p->fragment, s->compiled, &s->linked, &s->cached);
    s->at_link = s->shaders;
    GL(GetProgramInfoLog)(program, sizeof(s->log), NULL, s->log);
    if (s->linked) {
        GL(GetProgramiv)(program, GL_ACTIVE_UNIFORMS, &s->uniforms);
        s->matrix = GL(GetUniformLocation)(program, "matrix");
        s->tint = GL(GetUniformLocation)(program, "tint");
        s->table = GL(GetUniformLocation)(program, "table[1]");
        s->position = GL(GetAttribLocation)(program, "position");
        s->extra = GL(GetAttribLocation)(program, "extra");
        if (s->tint >= 0)
            GL(GetUniformfv)(program, s->tint, s->tint_value);
        if (s->table >= 0)
            GL(GetUniformfv)(program, s->table, &s->table_value);
        draw(program);
    }
    _mesa_blake3_final(&handed, s->handed);
    current = NULL;
}

/* Links the first program in ST and draws with it in another context of ST's share group. S has
 * what the link handed over, and of the rest what the draws did. */
static void see_shared(struct st_context *st, struct seen *s)
{
    struct st_context *other = context_shared(API_OPENGL_COMPAT, st);
    CHECK(st_api_make_current(st, NULL, NULL));
    current = s;
    _mesa_blake3_init(&handed);
    const GLuint program =
        link_pair(programs[0].vertex, programs[0].fragment, s->compiled, &s->linked, &s->cached);
    CHECK(s->linked);
    s->at_link = s->shaders, s->shaders = 0;
    CHECK(st_api_make_current(other, NULL, NULL));
    target();
    _mesa_blake3_init(&handed);
    draw(program);
    _mesa_blake3_final(&handed, s->handed);
    current = NULL;
    context_end(other);
    CHECK(st_api_make_current(st, NULL, NULL));
}

/* ---- the runs ---- */
static char directory[] = "/tmp/poulsback-disk-cache-XXXXXX";
static struct run *shared; /* the results a forked run leaves */
enum what {
    KEY,
    PROGRAM_SET,
    SHARE_GROUP,
    BINARY_SAVE,
    BINARY_LOAD,
    REFUSED_ELSEWHERE,
    REFUSED_AT_LINK,
    EXTENSION,
    WORKERS
};
static struct {
    size_t bytes;
    GLenum format;
    uint8_t data[1u << 20];
} *binary;

/* An application's own cache (eglSetBlobCacheFuncsANDROID), shared by the runs. */
static struct store {
    unsigned count;
    struct blob_entry {
        uint8_t key[BLAKE3_KEY_LEN];
        size_t size;
        uint8_t data[1u << 14];
    } entry[64];
} *store;
static bool with_store;
static pthread_mutex_t store_lock = PTHREAD_MUTEX_INITIALIZER; /* Mesa puts from its writer */
static struct blob_entry *store_find(const void *key, signed long bytes)
{
    CHECK(bytes == BLAKE3_KEY_LEN);
    for (unsigned i = 0; i < store->count; i++)
        if (!memcmp(store->entry[i].key, key, BLAKE3_KEY_LEN))
            return &store->entry[i];
    return NULL;
}
static void store_put(const void *key, signed long key_bytes, const void *data, signed long bytes)
{
    pthread_mutex_lock(&store_lock);
    if (!store_find(key, key_bytes)) {
        CHECK(store->count < ARRAY_SIZE(store->entry) &&
              (size_t)bytes <= sizeof(store->entry->data));
        struct blob_entry *e = &store->entry[store->count++];
        memcpy(e->key, key, sizeof(e->key));
        memcpy(e->data, data, (size_t)bytes);
        e->size = (size_t)bytes;
    }
    pthread_mutex_unlock(&store_lock);
}
static signed long store_get(const void *key, signed long key_bytes, void *data, signed long bytes)
{
    pthread_mutex_lock(&store_lock);
    const struct blob_entry *e = store_find(key, key_bytes);
    if (e && (size_t)bytes >= e->size)
        memcpy(data, e->data, e->size);
    pthread_mutex_unlock(&store_lock);
    return e ? (signed long)e->size : 0;
}

/* Legal in GLSL 1.10; GLSL ES 1.00 wants a default precision for the fragment's float. */
static const char no_precision[] = "varying vec4 colour;\n"
                                   "void main() { gl_FragColor = colour; }\n",
                  no_precision_vertex[] = "attribute vec4 position;\nvarying vec4 colour;\n"
                                          "void main() { gl_Position = colour = position; }\n";

static void *worker(void *arg)
{
    struct st_context *st = arg;
    unsigned good = 0;
    CHECK(st_api_make_current(st, NULL, NULL));
    for (unsigned i = 0; i < 24; i++) {
        char fragment[256];
        GLint compiled[2], linked;
        bool cached;
        snprintf(
            fragment, sizeof(fragment),
            "#version 120\nvarying vec4 colour;\nvoid main() { gl_FragColor = colour * %u.5; }\n",
            i);
        link_pair(VERTEX, fragment, compiled, &linked, &cached);
        good += compiled[0] && compiled[1] && linked;
    }
    CHECK(st_api_make_current(NULL, NULL, NULL));
    return (void *)(uintptr_t)good;
}
static void child(enum what what, struct run *r)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    struct pipe_screen *screen = poulsback_drm_screen_create(fd, NULL);
    CHECK(screen);
    struct disk_cache *cache =
        screen->get_disk_shader_cache ? screen->get_disk_shader_cache(screen) : NULL;
    r->hook = screen->get_disk_shader_cache;
    r->cache = cache;
    if (cache)
        disk_cache_compute_key(cache, NULL, 0, r->key);
    if (with_store)
        disk_cache_set_callbacks(cache, store_put, store_get);
    if (what == KEY) {
        screen->destroy(screen);
        return;
    }
    frontend.screen = screen;
    struct st_context *st = context(API_OPENGL_COMPAT);
    GL(GetIntegerv)(GL_NUM_PROGRAM_BINARY_FORMATS, &r->formats);
    GLint compiled[2];
    bool cached;
    if (what == PROGRAM_SET) {
        for (unsigned i = 0; i < PROGRAMS; i++) {
            context_end(st);
            st = context(programs[i].es ? API_OPENGLES2 : API_OPENGL_COMPAT);
            target();
            see(&programs[i], &r->program[i]);
        }
    } else if (what == SHARE_GROUP) {
        see_shared(st, &r->program[0]);
    } else if (what == BINARY_SAVE) {
        const GLuint p = link_pair(programs[0].vertex, programs[0].fragment, compiled,
                                   &r->binary_linked, &cached);
        GLsizei length = 0;
        GL(GetProgramiv)(p, GL_PROGRAM_BINARY_LENGTH, &r->binary_length);
        GL(GetProgramBinary)(p, sizeof(binary->data), &length, &binary->format, binary->data);
        binary->bytes = (size_t)length;
    } else if (what == BINARY_LOAD) {
        const GLuint p = GL(CreateProgram)();
        GL(ProgramBinary)(p, binary->format, binary->data, (GLsizei)binary->bytes);
        GL(GetProgramiv)(p, GL_LINK_STATUS, &r->binary_linked);
    } else if (what == REFUSED_ELSEWHERE) {
        link_pair(no_precision_vertex, no_precision, compiled, &r->binary_linked, &cached);
        CHECK(compiled[0] && compiled[1] && r->binary_linked);
        compile(GL_FRAGMENT_SHADER, no_precision_vertex, &r->stage_compiled);
        context_end(st);
        st = context(API_OPENGLES2);
        link_pair(no_precision_vertex, no_precision, compiled, &r->es_linked, &r->es_cached);
        r->es_compiled = compiled[1];
    } else if (what == REFUSED_AT_LINK) {
        /* compiled in GL, linked by the ES context of its share group */
        const GLuint vertex = compile(GL_VERTEX_SHADER, no_precision_vertex, &compiled[0]),
                     fragment = compile(GL_FRAGMENT_SHADER, no_precision, &compiled[1]);
        CHECK(compiled[0] && compiled[1]);
        struct st_context *es = context_shared(API_OPENGLES2, st);
        const GLuint p = link_shaders(vertex, fragment, &r->es_linked, &r->es_cached);
        GL(GetProgramInfoLog)(p, sizeof(r->link_log), NULL, r->link_log);
        context_end(es);
        CHECK(st_api_make_current(st, NULL, NULL));
    } else if (what == EXTENSION) {
        compile(GL_FRAGMENT_SHADER,
                "#extension GL_ARB_texture_rectangle : require\n"
                "void main() { gl_FragColor = vec4(1.0); }\n",
                &r->extension_compiled);
    } else {
        enum { THREADS = 3 };
        struct st_context *own[THREADS];
        pthread_t thread[THREADS];
        for (unsigned i = 0; i < THREADS; i++)
            own[i] = context(API_OPENGL_COMPAT);
        CHECK(st_api_make_current(NULL, NULL, NULL));
        for (unsigned i = 0; i < THREADS; i++)
            CHECK(!pthread_create(&thread[i], NULL, worker, own[i]));
        for (unsigned i = 0; i < THREADS; i++) {
            void *good;
            CHECK(!pthread_join(thread[i], &good));
            r->worker_links += (unsigned)(uintptr_t)good;
        }
        for (unsigned i = 0; i < THREADS; i++)
            st_destroy_context(own[i]);
    }
    context_end(st);
    screen->destroy(screen); /* finishes the writes */
}
static pid_t start(enum what what, struct run *r)
{
    memset(r, 0, sizeof(*r));
    fflush(NULL);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        child(what, r);
        _exit(0);
    }
    return pid;
}
static bool finished(pid_t pid)
{
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (status)
        fprintf(stderr, "a run ended with status 0x%x\n", status);
    return !status;
}
static struct run run(enum what what)
{
    CHECK(finished(start(what, shared)));
    return *shared;
}

/* ---- the cache directory ---- */
static unsigned entries;
static enum { COUNT, REMOVE, EMPTY, TRUNCATE, FLIP } each;
static int visit(const char *path, const struct stat *st, int kind, struct FTW *at)
{
    if (each == REMOVE)
        return at->level ? remove(path) : 0;
    /* a program's file: DIRECTORY/mesa_shader_cache/xx/digest */
    if (kind != FTW_F || at->level != 3)
        return 0;
    entries++;
    if (each == EMPTY || each == TRUNCATE)
        return truncate(path, each == EMPTY ? 0 : st->st_size / 2);
    if (each == COUNT)
        return 0;
    FILE *f = fopen(path, "r+b");
    CHECK(f);
    CHECK(!fseek(f, -1, SEEK_END)); /* of the compressed program */
    const int c = fgetc(f);
    CHECK(!fseek(f, -1, SEEK_CUR) && fputc(c ^ 0xff, f) != EOF && !fclose(f));
    return 0;
}
static unsigned walk(int what)
{
    each = what, entries = 0;
    CHECK(!nftw(directory, visit, 16, FTW_PHYS | FTW_DEPTH));
    return entries;
}

/* All but the log of a program that linked: Mesa keeps no warnings in its cache. */
static bool same(const struct seen *a, const struct seen *b)
{
    struct seen x = *a, y = *b;
    if (x.cached != y.cached)
        memset(x.log, 0, sizeof(x.log)), memset(y.log, 0, sizeof(y.log));
    x.cached = y.cached = false;
    return !memcmp(&x, &y, sizeof(x));
}
static void same_programs(const struct run *a, const struct run *b)
{
    for (unsigned i = 0; i < PROGRAMS; i++)
        if (!same(&a->program[i], &b->program[i])) {
            const struct seen *s[2] = {&a->program[i], &b->program[i]};
            for (unsigned k = 0; k < 2; k++)
                fprintf(stderr,
                        "%s: linked %d, %d uniforms, %u shaders, %u skips (%s), log \"%s\"\n",
                        programs[i].name, s[k]->linked, s[k]->uniforms, s[k]->shaders, s[k]->skips,
                        s[k]->skip, s[k]->log);
            CHECK(!"a cached program differs from a fresh one");
        }
}
static bool key_differs(const char *name, const char *value, const uint8_t *key)
{
    setenv(name, value, 1);
    const struct run r = run(KEY);
    unsetenv(name);
    return !r.cache || memcmp(r.key, key, sizeof(r.key));
}

int main(void)
{
    /* one instruction or more a line, past the fragment backend's count */
    char *at = too_long + sprintf(too_long, "#version 120\nvarying vec4 colour;\n"
                                            "uniform vec4 k[8];\nvoid main() { vec4 a = colour;\n");
    for (unsigned i = 0; i < 2000; i++)
        at += sprintf(at, "a = fract(a.yzwx * k[%u] + a * a);\n", i % 8u);
    sprintf(at, "gl_FragColor = a; }\n");
    shared =
        mmap(NULL, 8 * sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    binary = mmap(NULL, sizeof(*binary), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    store = mmap(NULL, sizeof(*store), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED && binary != MAP_FAILED && store != MAP_FAILED &&
          mkdtemp(directory));
    static const char *const ours[] = {"MESA_SHADER_CACHE_DISABLE",   "MESA_GLSL_CACHE_DISABLE",
                                       "MESA_EXTENSION_OVERRIDE",     "NIR_SKIP",
                                       "MESA_GLSL_DISABLE_IO_OPT",    "MESA_SHADER_CACHE_MAX_SIZE",
                                       "MESA_DISK_CACHE_SINGLE_FILE", "MESA_DISK_CACHE_DATABASE",
                                       "MESA_DISK_CACHE_MULTI_FILE"};
    for (unsigned i = 0; i < ARRAY_SIZE(ours); i++)
        unsetenv(ours[i]);
    setenv("MESA_SHADER_CACHE_DIR", directory, 1);

    /* the hook and its key */
    const struct run first = run(KEY), again = run(KEY);
    CHECK(first.hook && first.cache && !memcmp(first.key, again.key, sizeof(first.key)));
    build = BUILD_OTHER;
    const struct run other = run(KEY);
    CHECK(other.cache && memcmp(first.key, other.key, sizeof(first.key)));
    captable_device_id(0x4102);
    build = BUILD_REAL;
    const struct run chip = run(KEY);
    CHECK(chip.cache && memcmp(first.key, chip.key, sizeof(first.key)));
    captable_device_id(0x8108);
    CHECK(key_differs("NIR_SKIP", "nir_opt_dce", first.key));
    /* no build id, no cache: never the library's timestamp in its place */
    build = BUILD_NONE;
    const struct run none = run(PROGRAM_SET);
    build = BUILD_REAL;
    CHECK(!none.cache && !none.formats && !walk(COUNT));

    /* fresh, cold and warm runs of the same programs */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    const struct run fresh = run(PROGRAM_SET);
    CHECK(!walk(COUNT));
    unsetenv("MESA_SHADER_CACHE_DISABLE");
    const struct run cold = run(PROGRAM_SET), warm = run(PROGRAM_SET);
    CHECK(cold.formats == 1 && walk(COUNT) == 2);
    for (unsigned i = 0; i < PROGRAMS; i++) {
        const struct seen *s = &fresh.program[i];
        CHECK(s->compiled[0] && s->compiled[1] && s->linked == programs[i].links);
        CHECK(!s->cached && !cold.program[i].cached);
        CHECK(warm.program[i].cached == programs[i].links);
    }
    CHECK(!fresh.program[0].skips && fresh.program[1].skips && fresh.program[2].log[0]);
    CHECK(fresh.program[0].shaders == 3 && fresh.program[0].extra == 3 &&
          fresh.program[0].tint_value[2] == 0.75f && fresh.program[0].table_value == 2.0f);
    CHECK(strstr(cold.program[1].log, "warning") && !warm.program[1].log[0]);
    same_programs(&none, &fresh);
    same_programs(&fresh, &cold);
    same_programs(&fresh, &warm);

    /* damaged files are programs to link again, never a wrong one, and are replaced
     * (patches/disk-cache-damaged-entry.patch) */
    for (int damage = EMPTY; damage <= FLIP; damage++) {
        CHECK(walk(damage) == 2);
        const struct run after = run(PROGRAM_SET), next = run(PROGRAM_SET);
        CHECK(!after.program[0].cached && !after.program[1].cached);
        CHECK(next.program[0].cached && next.program[1].cached);
        same_programs(&fresh, &after);
        same_programs(&fresh, &next);
    }

    /* a context alone makes a cached program's shaders at the link, as a fresh one's (same()); in a
     * share group the contexts that draw with it do, and make the same
     * (patches/late-cached-program.patch) */
    CHECK(fresh.program[0].at_link == 2);
    walk(REMOVE);
    const struct run linked = run(SHARE_GROUP), taken = run(SHARE_GROUP);
    CHECK(!linked.program[0].cached && linked.program[0].at_link == 2);
    CHECK(taken.program[0].cached && !taken.program[0].at_link);
    CHECK(linked.program[0].shaders == 3 && taken.program[0].shaders == 3 &&
          !linked.program[0].skips && !taken.program[0].skips &&
          !memcmp(linked.program[0].handed, taken.program[0].handed, BLAKE3_KEY_LEN));

    /* an application's own cache takes the place of the files, also where they are turned off */
    walk(REMOVE);
    with_store = true;
    const struct run filled = run(PROGRAM_SET);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    const struct run from_store = run(PROGRAM_SET);
    unsetenv("MESA_SHADER_CACHE_DISABLE");
    with_store = false;
    CHECK(store->count && !walk(COUNT));
    CHECK(!filled.program[0].cached && from_store.program[0].cached &&
          from_store.program[1].cached);
    same_programs(&fresh, &filled);
    same_programs(&fresh, &from_store);

    /* no directory to write, and a setuid process: no cache files, the same programs */
    setenv("MESA_SHADER_CACHE_DIR", "/dev/null/none", 1);
    const struct run nowhere = run(PROGRAM_SET);
    same_programs(&fresh, &nowhere);
    setenv("MESA_SHADER_CACHE_DIR", directory, 1);
    walk(REMOVE);
    setuid_process = true;
    const struct run privileged = run(PROGRAM_SET);
    setuid_process = false;
    same_programs(&fresh, &privileged);
    CHECK(!walk(COUNT));

    /* a source that compiled is still refused as another stage's, by GLSL ES and without the
     * extension it asks for (patches/glsl-cache-compile-key.patch) */
    for (unsigned i = 0; i < 2; i++) {
        const struct run r = run(REFUSED_ELSEWHERE);
        CHECK(!r.stage_compiled && !r.es_compiled && !r.es_linked && !r.es_cached);
    }
    /* and a compile put off to the link that fails there is a failed link; without a cache there is
     * none to put off */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    CHECK(run(REFUSED_AT_LINK).es_linked);
    unsetenv("MESA_SHADER_CACHE_DISABLE");
    const struct run deferred = run(REFUSED_AT_LINK);
    CHECK(!deferred.es_linked && !deferred.es_cached && strstr(deferred.link_log, "error: "));
    CHECK(run(EXTENSION).extension_compiled);
    setenv("MESA_EXTENSION_OVERRIDE", "-GL_ARB_texture_rectangle", 1);
    CHECK(!run(EXTENSION).extension_compiled);
    unsetenv("MESA_EXTENSION_OVERRIDE");

    /* program binaries: this build's load, another build's do not */
    const struct run saved = run(BINARY_SAVE);
    CHECK(saved.binary_linked && saved.binary_length > 0 && binary->bytes);
    CHECK(run(BINARY_LOAD).binary_linked);
    build = BUILD_OTHER;
    CHECK(!run(BINARY_LOAD).binary_linked);
    build = BUILD_REAL;

    /* four processes of three contexts, each on its own thread, over one empty cache */
    walk(REMOVE);
    pid_t pid[4];
    for (unsigned i = 0; i < ARRAY_SIZE(pid); i++)
        pid[i] = start(WORKERS, &shared[1 + i]);
    for (unsigned i = 0; i < ARRAY_SIZE(pid); i++)
        CHECK(finished(pid[i]) && shared[1 + i].worker_links == 3 * 24);
    CHECK(walk(COUNT) == 24);

    walk(REMOVE);
    CHECK(!rmdir(directory));
    printf("poulsback-disk-cache: %u programs alike fresh, cold and warm\n", PROGRAMS);
    return 0;
}
