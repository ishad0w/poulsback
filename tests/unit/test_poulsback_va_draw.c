// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* On which cores VA draws (src/va/va_draw.c), over a model of the engine: vaPutSurface's draw and
 * both passes of Bob on each core that the driver knows, with that core's programs and texture words,
 * and the engine's own refusal of any other. CPU only. */
#include "sgx_frame_core.h"
/* The cores' records as far as VA asks them: their texture words. */
static struct sgx_frame_core cores[2];
#define sgx_frame_core_of(core) (&cores[(core) == SGX_USE_SGX545])
#include "va_draw.c"
#include <stdio.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The one engine: its core, and what its creation returns. */
struct poulsback_engine {
    enum sgx_use_core core;
};
static struct poulsback_engine engine;
static int create_error;
/* Engines made and not destroyed, programs built, and jobs. */
static int engines;
static unsigned programs, jobs;

int poulsback_engine_create(int fd, struct poulsback_engine **out)
{
    (void)fd;
    if (create_error)
        return create_error;
    engines++;
    *out = &engine;
    return 0;
}
int poulsback_engine_destroy(struct poulsback_engine *e, int *status)
{
    CHECK(e == &engine);
    engines--;
    *status = 1;
    return 0;
}
enum sgx_use_core poulsback_engine_core(const struct poulsback_engine *e)
{
    return e->core;
}
int poulsback_engine_idle(struct poulsback_engine *e)
{
    (void)e;
    return 0;
}
void poulsback_engine_abort(struct poulsback_engine *e)
{
    (void)e;
    CHECK(!"no job here fails");
}
int poulsback_engine_submit(struct poulsback_engine *e,
                            const struct poulsback_engine_buffer *target,
                            const struct poulsback_engine_buffer *depth,
                            struct pipe_fence_handle **completion,
                            enum poulsback_publication *publication)
{
    CHECK(e == &engine && target->handle == 2 && !depth);
    jobs++;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_CONFIRMED;
    return 0;
}
void poulsback_fence_reference(struct pipe_fence_handle **to, struct pipe_fence_handle *from)
{
    *to = from;
}
int poulsback_fence_completion(struct pipe_fence_handle *fence, int *status)
{
    (void)fence;
    *status = 1;
    return 0;
}

/* A program is made for the engine's core. */
static bool program_for(enum sgx_use_core core)
{
    CHECK(core == engine.core);
    programs++;
    return true;
}
bool poulsback_video_program(enum sgx_use_core core, const struct sgx535_render_key *key,
                             const struct sgx535_fs_epilogue_key *epilogue,
                             struct sgx535_fs_variant *out)
{
    (void)key, (void)epilogue, (void)out;
    return program_for(core);
}
bool poulsback_video_program_ir(enum sgx_use_core core, const struct sgx535_render_ir *ir,
                                const struct sgx535_fs_epilogue_key *epilogue,
                                struct sgx535_fs_variant *out)
{
    (void)ir, (void)epilogue, (void)out;
    return program_for(core);
}
enum sgx535_vertex_status sgx535_vertex_passthrough(uint8_t core, uint32_t outputs,
                                                    struct sgx535_vertex_code *out)
{
    (void)outputs, (void)out;
    return program_for((enum sgx_use_core)core) ? SGX535_VERTEX_OK : SGX535_VERTEX_INVALID;
}
const struct sgx535_fs_epilogue_key pb_va_epilogue;
int pb_va_bob_ir(bool chroma, struct sgx535_render_ir *out)
{
    (void)chroma, (void)out;
    return SGX535_FS_OK;
}

/* Each core's texture words name it. */
static enum sgx535_texture_status rows(struct sgx535_texture_layout *layout,
                                       enum sgx535_texel_format format, uint32_t width,
                                       uint32_t height, uint32_t pitch)
{
    (void)layout, (void)format, (void)width, (void)height, (void)pitch;
    return SGX535_TEXTURE_OK;
}
static enum sgx535_texture_status words(const struct sgx535_texture_layout *layout,
                                        const struct sgx535_texture_sampler *sampler,
                                        const struct sgx535_texture_view *view, uint32_t address,
                                        struct sgx_texture_words *out, enum sgx_use_core core)
{
    (void)layout, (void)sampler, (void)view, (void)address;
    *out = (struct sgx_texture_words){.word = {(uint32_t)core + 1u}};
    return SGX535_TEXTURE_OK;
}
static enum sgx535_texture_status words_535(const struct sgx535_texture_layout *layout,
                                            const struct sgx535_texture_sampler *sampler,
                                            const struct sgx535_texture_view *view,
                                            uint32_t address, struct sgx_texture_words *out)
{
    return words(layout, sampler, view, address, out, SGX_USE_SGX535);
}
static enum sgx535_texture_status words_545(const struct sgx535_texture_layout *layout,
                                            const struct sgx535_texture_sampler *sampler,
                                            const struct sgx535_texture_view *view,
                                            uint32_t address, struct sgx_texture_words *out)
{
    return words(layout, sampler, view, address, out, SGX_USE_SGX545);
}
bool poulsback_video_fragment(const struct sgx535_fs_variant *v, uint64_t id, uint32_t generation,
                              const struct poulsback_video_sources *src, uint32_t *constants,
                              struct poulsback_frame_fragment *f)
{
    (void)v, (void)id, (void)generation, (void)constants, (void)f;
    CHECK(src->samplers == 2 && src->bo_count == 1 && src->bos[0] == 1);
    for (unsigned i = 0; i < 2; i++)
        CHECK(src->words[i].word[0] == (uint32_t)engine.core + 1u);
    return true;
}
void poulsback_video_draw_init(const struct poulsback_frame_gpu_program *vertex,
                               const struct poulsback_frame_fragment *fragment,
                               struct poulsback_frame_gpu_draw *draw)
{
    (void)fragment;
    *draw = (struct poulsback_frame_gpu_draw){0};
    CHECK(vertex->core == engine.core);
}
void poulsback_video_shape(uint32_t width, uint32_t height, struct poulsback_frame_shape *s)
{
    (void)width, (void)height;
    *s = (struct poulsback_frame_shape){0};
}
int poulsback_video_prepare(struct poulsback_engine *e, const struct poulsback_frame_shape *s,
                            const struct poulsback_frame_gpu_draw *draw, uint32_t count)
{
    (void)e, (void)s, (void)draw, (void)count;
    return 0;
}
int poulsback_video_draws(struct poulsback_engine *e, const struct poulsback_frame_shape *s,
                          struct poulsback_frame_gpu_draw *draw, uint32_t count,
                          poulsback_video_vertices_fn vertices, void *user)
{
    (void)e, (void)s, (void)draw, (void)count, (void)vertices, (void)user;
    return 0;
}
int poulsback_video_draws_covered(struct poulsback_engine *e, const struct poulsback_frame_shape *s,
                                  struct poulsback_frame_gpu_draw *draw, uint32_t count,
                                  poulsback_video_vertices_fn vertices, void *user)
{
    return poulsback_video_draws(e, s, draw, count, vertices, user);
}

static void *state;

static void reset(enum sgx_use_core core)
{
    pb_va_draw_release(NULL, state);
    CHECK(!engines);
    state = NULL;
    engine.core = core;
    create_error = 0;
    programs = jobs = 0;
    for (unsigned i = 0; i < 2; i++)
        cores[i] = (struct sgx_frame_core){.texture_rows = rows,
                                           .texture_words = i ? words_545 : words_535};
}

static int put_surface(void)
{
    static const struct pb_va_rect all = {.width = 64, .height = 32};
    const struct pb_va_draw d = {.src_handle = 1,
                                 .src_width = 64,
                                 .src_height = 32,
                                 .src_stride = 64,
                                 .chroma_offset = 64 * 32,
                                 .dst_handle = 2,
                                 .dst_width = 64,
                                 .dst_height = 32,
                                 .dst_pitch = 256,
                                 .src = all,
                                 .dst = all,
                                 .clip = &all,
                                 .clip_count = 1};
    return pb_va_draw_nv12(NULL, 3, &state, &d);
}

static int bob(void)
{
    const struct pb_va_bob_surface s = {
        .stride = 64, .chroma_offset = 64 * 32, .width = 64, .height = 32};
    const struct pb_va_bob_draw d = {.src_handle = 1,
                                     .dst_handle = 2,
                                     .dst_size = 64 * 48,
                                     .job = {.src = s, .out = s, .width = 64, .height = 32}};
    return pb_va_draw_bob(NULL, 3, &state, &d);
}

int main(void)
{
    static const enum sgx_use_core known[2] = {SGX_USE_SGX535, SGX_USE_SGX545};
    for (unsigned i = 0; i < 2; i++) {
        reset(known[i]);
        CHECK(!put_surface() && jobs == 1 && programs == 2);
        CHECK(!bob() && jobs == 3 && programs == 4);
        CHECK(!put_surface() && !bob() && jobs == 6 && programs == 4 && engines == 1);
    }
    /* An unknown core has no engine. */
    reset(SGX_USE_SGX535);
    create_error = -EOPNOTSUPP;
    CHECK(put_surface() == -EOPNOTSUPP && bob() == -EOPNOTSUPP);
    CHECK(!jobs && !programs && !engines);
    reset(SGX_USE_SGX535);
    pb_va_draw_release(NULL, state);
    printf("va-draw: %u checks passed\n", checks);
    return 0;
}
