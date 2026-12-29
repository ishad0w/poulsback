// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What writes into buffers cost while queued frames read them, through a GL context of the locked
 * Mesa on the product's screen and context, over the capability table's kernel
 * (test_captable_kernel.c), whose jobs run on until something waits for them:
 *
 * - An application that records some of its display lists again in each frame: they go into space
 *   that no list had, so that hardly any 1 MiB buffer of lists is copied
 *   (patches/display-list-pool.patch).
 *
 * usage: poulsback-buffer-writes */
#include "test_captable.h"
#include "poulsback_public.h"
#include "poulsback_slab.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* The bytes copied out of busy storage that a write replaced, since the last reset. */
static uint64_t copied;
int __real_poulsback_slab_rename(struct poulsback_slab *, struct poulsback_slab_entry **, uint64_t,
                                 uint64_t, bool);
int __wrap_poulsback_slab_rename(struct poulsback_slab *, struct poulsback_slab_entry **, uint64_t,
                                 uint64_t, bool);
int __wrap_poulsback_slab_rename(struct poulsback_slab *s, struct poulsback_slab_entry **entry,
                                 uint64_t offset, uint64_t bytes, bool zero)
{
    const struct poulsback_slab_entry *old = *entry;
    const uint64_t size = old->size;
    const int e = __real_poulsback_slab_rename(s, entry, offset, bytes, zero);
    if (!e && *entry != old)
        copied += size - bytes;
    return e;
}

/* ---- display lists ---- */
#define LISTS 100u
#define FRAMES 60u
/* A list of QUADS quadrangles: 128 bytes of vertices and 24 of indices each. */
static void record(GLuint list, unsigned quads)
{
    GL(NewList)(list, GL_COMPILE);
    GL(Begin)(GL_QUADS);
    for (unsigned q = 0; q < quads; q++)
        for (unsigned v = 0; v < 4; v++) {
            GL(Color3f)((float)(q % 7u), (float)v, 0.5f);
            GL(TexCoord2f)((float)(v & 1u), (float)(v >> 1));
            GL(Vertex3f)((float)(v == 1 || v == 2), (float)(v >= 2), (float)q);
        }
    GL(End)();
    GL(EndList)();
}
static void display_lists(void)
{
    unsigned next = 0;
    const GLuint first = GL(GenLists)(LISTS);
    for (unsigned k = 0; k < LISTS; k++)
        record(first + k, 100u + k);
    copied = 0;
    uint64_t held = 0;
    for (unsigned f = 0; f < FRAMES; f++) {
        for (unsigned k = 0; k < 4; k++, next += 37u)
            record(first + next % LISTS, 100u + next % 101u);
        for (unsigned k = 0; k < LISTS; k++)
            GL(CallList)(first + k);
        GL(Flush)();
        held = MAX2(held, captable_bytes());
    }
    const double mib = (double)copied / (1024 * 1024) / FRAMES;
    printf("display lists: %.2f MiB copied a frame, %.0f MiB of buffers at most\n", mib,
           (double)held / (1024 * 1024));
    CHECK(mib <= 0.2);
    GL(DeleteLists)(first, LISTS);
}

int main(void)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {.screen = poulsback_drm_screen_create(fd, NULL)};
    CHECK(frontend.screen && frontend.screen->caps.video_memory == 288);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(64);
    captable_jobs_run(true);

    display_lists();
    CHECK(GL(GetError)() == GL_NO_ERROR);

    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-buffer-writes: PASS\n");
    return 0;
}
