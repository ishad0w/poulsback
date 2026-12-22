// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* libglvnd entrypoint patching (src/gallium/mesa/patches/glvnd-entrypoint-patching.patch):
 * stubs handed out by a modelled libglvnd lookup are rewritten, then called. A
 * call must reach the function in the calling thread's Mesa dispatch table, also
 * through an alias name; names Mesa does not export stay untouched. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "glapi/glapi/glapi.h"
#include "glapi/glvnd_patch.h"

#if MESA_GLVND_PATCH

#define STUB_SIZE 32

/* Referenced by the no-op table of shared glapi; never called here. */
void _mesa_noop_entrypoint(const char *name);
void _mesa_noop_entrypoint(const char *name)
{
    (void)name;
    abort();
}

static const char *const names[] = {"glClear", "glActiveTextureARB", "glNotAMesaFunction"};
static uint8_t *stubs;
static unsigned cleared, activated;

static GLboolean lookup(const char *name, void **write, const void **exec)
{
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!strcmp(name, names[i])) {
            *write = stubs + i * STUB_SIZE;
            *exec = stubs + i * STUB_SIZE;
            return GL_TRUE;
        }
    }
    return GL_FALSE;
}

static void clear(unsigned mask)
{
    cleared = mask;
}

static void active_texture(unsigned unit)
{
    activated = unit;
}

static void other_clear(unsigned mask)
{
    cleared = mask + 1;
}

static void **table_with(void (*clear_fn)(unsigned))
{
    void **table = calloc(_mesa_glapi_get_dispatch_table_size(), sizeof(*table));
    table[_mesa_glapi_get_proc_offset("glClear")] = (void *)clear_fn;
    table[_mesa_glapi_get_proc_offset("glActiveTexture")] = (void *)active_texture;
    return table;
}

static void *other_thread(void *table)
{
    _mesa_glapi_set_dispatch(table);
    ((void (*)(unsigned))(void *)stubs)(7);
    return NULL;
}

int main(void)
{
    uint8_t untouched[STUB_SIZE];
    void **mine = table_with(clear), **theirs = table_with(other_clear);
    pthread_t thread;
    int failures = 0;

    stubs = mmap(NULL, 3 * STUB_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stubs == MAP_FAILED)
        return 1;
    memset(stubs, 0xcc, 3 * STUB_SIZE);
    memcpy(untouched, stubs + 2 * STUB_SIZE, STUB_SIZE);
    failures += !_mesa_glapi_glvnd_patch_supported(__GLDISPATCH_STUB_X86, STUB_SIZE);
    failures += _mesa_glapi_glvnd_patch_supported(__GLDISPATCH_STUB_X86_64, STUB_SIZE);
    failures += _mesa_glapi_glvnd_patch_supported(__GLDISPATCH_STUB_X86, 8);
    failures += _mesa_glapi_glvnd_patch(__GLDISPATCH_STUB_X86, 8, lookup) != GL_FALSE;
    failures += !_mesa_glapi_glvnd_patch(__GLDISPATCH_STUB_X86, STUB_SIZE, lookup);

    _mesa_glapi_set_dispatch((struct _glapi_table *)mine);
    ((void (*)(unsigned))(void *)stubs)(0x4100);
    ((void (*)(unsigned))(void *)(stubs + STUB_SIZE))(3);
    failures += cleared != 0x4100 || activated != 3;
    if (pthread_create(&thread, NULL, other_thread, theirs) || pthread_join(thread, NULL))
        return 1;
    failures += cleared != 8; /* the other thread's own table */
    failures += memcmp(untouched, stubs + 2 * STUB_SIZE, STUB_SIZE) != 0;

    printf("%s glvnd stubs patched to Mesa's per-thread dispatch (%d failures)\n",
           failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
#else
int main(void)
{
    puts("SKIP this build has no libglvnd entrypoint patching");
    return 77;
}
#endif
