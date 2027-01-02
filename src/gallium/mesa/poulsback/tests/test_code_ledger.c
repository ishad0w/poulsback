// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The CODE reclaim between the engines of one file (poulsback_engine.c, code_reclaim): every GL
 * context of a screen draws through its own engine on the screen's one file, whose CODE range
 * (six 512 KiB windows, 3 MiB) they share.
 * - Sixteen engines, each with its utility ring (256 KiB of CODE) and the four program chunks a
 *   heavy frame fills (132 KiB), take turns: without the reclaim the range is full before the
 *   first engine's programs fit; with it every engine's programs are placed, from the rings and
 *   programs of the engines between frames.
 * - An engine whose owner holds it (a frame open) keeps its caches; its claim is the owner's.
 * - With every other engine held, a new engine's first frame slot does not fit: its creation
 *   fails (-ENOSPC), and nothing of it stays registered.
 * - An engine whose frame job still runs keeps its caches (closing their BOs would wait for the
 *   job); once the job has ended, a reclaim frees them.
 * - A destroyed engine leaves the registry: a later reclaim does not reach it.
 * - A utility slot's truncation witnesses are reported before a reclaim frees the ring.
 * - A new engine without room for its BOs also has its caller reclaim, once.
 * Beside the reclaim, what an engine tells its callers: the GPU core the kernel named, and how
 * often its writer built a frame state.
 * drmIoctl is wrapped: BO_CREATE places a CODE BO in a model of the range (4 KiB pages, aligned to
 * its power-of-two size, as the kernel's drm_mm with the class's alignment), refuses it for room
 * with ENOSPC, and maps every BO from one memfd; ioctl answers a sync-file's status. No DRM node or
 * GPU.
 *
 * usage: poulsback-code-ledger */
#include "poulsback_engine.c"
/* the writer's header has an align() of its own */
#define align poulsback_frame_align
#include "poulsback_frame_private.h"
#undef align
#include <linux/sync_file.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/mman.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

#define CODE_START 0x40000000u
#define RANGE_PAGES 768u /* 3 MiB of 4 KiB pages */
#define FAKE_BOS 4096u
static uint32_t page_owner[RANGE_PAGES]; /* the handle holding each page, 0 free */
static struct {
    uint32_t first, pages; /* CODE only */
    uint64_t offset;       /* its bytes in the memfd */
    bool code;
} fake_bo[FAKE_BOS];
static uint32_t next_handle = 1;
static int job_status = 1; /* a job's status: 0 running, 1 signalled */
static uint64_t next_offset;
static unsigned code_refused, contexts;
static int context_errno; /* CONTEXT_CREATE's refusal */
static uint32_t core_id;  /* GPU_INFO's, with its capabilities; 0: a kernel without the query */
static uint32_t core_caps;

static uint32_t code_pages_used(void)
{
    uint32_t n = 0;
    for (uint32_t p = 0; p < RANGE_PAGES; p++)
        n += page_owner[p] != 0;
    return n;
}
static uint32_t features = POULSBACK_BO_FEATURE_CODE_WRITE; /* BO_INFO's */
static unsigned infos;
static int info_errno; /* BO_INFO's refusal */
static int code_place(uint32_t pages, uint32_t handle)
{
    for (uint32_t at = 0; at + pages <= RANGE_PAGES; at += pages) {
        uint32_t p = 0;
        while (p < pages && !page_owner[at + p])
            p++;
        if (p == pages) {
            for (p = 0; p < pages; p++)
                page_owner[at + p] = handle;
            return (int)at;
        }
    }
    return -1;
}

int __real_drmIoctl(int fd, unsigned long request, void *arg);
int __wrap_drmIoctl(int fd, unsigned long request, void *arg);
int __wrap_drmIoctl(int fd, unsigned long request, void *arg)
{
    (void)fd;
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *c = arg;
        const uint64_t size = (c->size + 4095u) & ~UINT64_C(4095);
        const uint32_t handle = next_handle;
        CHECK(handle < FAKE_BOS && size);
        if (c->bo_class == POULSBACK_BO_CLASS_CODE) {
            const uint32_t pages = (uint32_t)(size / 4096u);
            CHECK(!(pages & (pages - 1u)) && pages <= 128u); /* a power of two, one window */
            CHECK(c->flags & POULSBACK_BO_CPU_WC);           /* the kernel refuses others */
            const int at = code_place(pages, handle);
            if (at < 0) {
                code_refused++;
                errno = ENOSPC;
                return -1;
            }
            fake_bo[handle].first = (uint32_t)at, fake_bo[handle].pages = pages;
            fake_bo[handle].code = true;
            c->gpu_va = CODE_START + (uint64_t)at * 4096u;
        } else {
            c->gpu_va = 0x10000000u + next_offset;
        }
        next_handle++;
        c->handle = handle;
        c->size = size;
        c->mmap_offset = fake_bo[handle].offset = next_offset;
        next_offset += size;
        return 0;
    }
    if (request == DRM_IOCTL_GEM_CLOSE) {
        const uint32_t handle = ((struct drm_gem_close *)arg)->handle;
        CHECK(handle && handle < next_handle);
        if (fake_bo[handle].code)
            for (uint32_t p = 0; p < fake_bo[handle].pages; p++) {
                CHECK(page_owner[fake_bo[handle].first + p] == handle);
                page_owner[fake_bo[handle].first + p] = 0;
            }
        fake_bo[handle].code = false;
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_CREATE) {
        static uint32_t syncobjs;
        ((struct drm_syncobj_create *)arg)->handle = ++syncobjs;
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_DESTROY || request == DRM_IOCTL_PB_CONTEXT_DESTROY)
        return 0;
    if (request == DRM_IOCTL_PB_CONTEXT_CREATE && context_errno) {
        errno = context_errno;
        return -1;
    }
    if (request == DRM_IOCTL_PB_CONTEXT_CREATE) {
        ((struct poulsback_context_create *)arg)->handle = ++contexts;
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_WAIT) {
        errno = ETIME;
        return job_status ? 0 : -1;
    }
    if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
        ((struct drm_syncobj_handle *)arg)->fd = dup(fd);
        return 0;
    }
    if (request == DRM_IOCTL_PB_BO_INFO) {
        infos++;
        if (info_errno) {
            errno = info_errno;
            return -1;
        }
        ((struct poulsback_bo_info *)arg)->features = features;
        return 0;
    }
    if (request == DRM_IOCTL_PB_GPU_INFO && core_id) {
        ((struct poulsback_gpu_info *)arg)->core_id = core_id;
        ((struct poulsback_gpu_info *)arg)->caps = core_caps;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int __real_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);
    if (request != SYNC_IOC_FILE_INFO)
        return __real_ioctl(fd, request, arg);
    struct sync_file_info *info = arg;
    memset(info, 0, sizeof(*info));
    info->num_fences = 1;
    info->status = job_status;
    return 0;
}

/* A heavy frame's programs: four of 4,096 instructions, one 32 KiB chunk each, and the 4 KiB
 * first chunk the writer makes before them (132 KiB of CODE). Placed in a frame the engine opens
 * and gives up, as a context's frame that ends: 0 or the placement's error. */
#define HEAVY 4u
static uint32_t words[2u * 4096u];
static int heavy_frame(struct poulsback_engine *e, uint64_t id)
{
    struct poulsback_frame_plan plan = {.program_count = HEAVY};
    for (uint32_t i = 0; i < HEAVY; i++)
        plan.program[i] = (struct poulsback_frame_gpu_program){
            .id = id + i, .words = words, .instruction_count = 4096u};
    engine_enter(e);
    int ret = frame_open(e, false);
    if (!ret)
        ret = poulsback_frame_programs_prepare(e->writer, &plan);
    discard_owned(e);
    poulsback_frame_abort(e->writer);
    engine_leave(e);
    return ret;
}
static bool has_ring(const struct poulsback_engine *e)
{
    return e->ring == RING_MADE;
}
static unsigned registered(void)
{
    unsigned n = 0;
    pthread_mutex_lock(&registry_lock);
    for (const struct poulsback_engine *o = registry; o; o = o->registry_next)
        n++;
    pthread_mutex_unlock(&registry_lock);
    return n;
}

#define ENGINES 16u
static void test_turns(int fd)
{
    struct poulsback_engine *e[ENGINES];
    unsigned rings = 0;
    for (unsigned i = 0; i < ENGINES; i++) {
        CHECK(!poulsback_engine_create(fd, &e[i]));
        poulsback_engine_utility(e[i], true); /* its first pass makes its ring */
        poulsback_engine_utility(e[i], false);
        rings += has_ring(e[i]);
    }
    CHECK(registered() == ENGINES);
    CHECK(rings >= 10u && rings < ENGINES); /* the range is full of rings */
    const unsigned refused_before = code_refused;
    /* every engine's heavy frame in turn, twice: each finds room */
    for (unsigned round = 0; round < 2; round++)
        for (unsigned i = 0; i < ENGINES; i++) {
            const int ret = heavy_frame(e[i], 1000u * (i + 1u) + 100u * round);
            if (ret)
                fprintf(stderr, "engine %u round %u: heavy frame refused (%d), %u reclaims\n", i,
                        round, ret, code_reclaims);
            CHECK(ret == 0);
        }
    CHECK(code_reclaims > 0 && code_refused > refused_before);
    /* the engines between frames are free for a reclaim; none is left claimed */
    for (unsigned i = 0; i < ENGINES; i++)
        CHECK(__atomic_load_n(&e[i]->busy, __ATOMIC_RELAXED) == ENGINE_FREE);
    for (unsigned i = 0; i < ENGINES; i++) {
        int status;
        CHECK(!poulsback_engine_destroy(e[i], &status) && status == 1);
    }
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* An engine its owner holds (a frame open) is not trimmed; with all held, creation fails. */
#define HELD_MAX 32u /* 140 KiB each: about 21 fit */
static void test_held(int fd)
{
    struct poulsback_engine *e[HELD_MAX];
    uint32_t programs_from[HELD_MAX], programs_to[HELD_MAX]; /* each held engine's program BOs */
    unsigned made = 0;
    struct poulsback_frame_plan plan = {.program_count = HEAVY};
    for (; made < HELD_MAX; made++) {
        if (poulsback_engine_create(fd, &e[made]))
            break;
        for (uint32_t i = 0; i < HEAVY; i++)
            plan.program[i] = (struct poulsback_frame_gpu_program){
                .id = 50000u + 10u * made + i, .words = words, .instruction_count = 4096u};
        engine_enter(e[made]); /* held: its frame stays open */
        programs_from[made] = next_handle;
        const bool placed = !frame_open(e[made], false) &&
                            !poulsback_frame_programs_prepare(e[made]->writer, &plan);
        programs_to[made] = next_handle;
        if (!placed) {
            made++;
            break;
        }
    }
    const unsigned held = made;
    CHECK(held >= 2u && held < HELD_MAX);
    for (unsigned i = 0; i + 1u < held; i++) {
        CHECK(__atomic_load_n(&e[i]->busy, __ATOMIC_RELAXED) == ENGINE_OWNED);
        unsigned kept = 0; /* its five program chunks, 132 KiB */
        for (uint32_t h = programs_from[i]; h < programs_to[i]; h++)
            kept += fake_bo[h].code ? fake_bo[h].pages : 0;
        CHECK(kept == 33u);
    }
    /* fill what is left with one more engine's slot, then a new engine does not fit */
    struct poulsback_engine *extra[64];
    unsigned extras = 0;
    while (extras < 64u && !poulsback_engine_create(fd, &extra[extras])) {
        engine_enter(extra[extras]);
        CHECK(!frame_open(extra[extras], false)); /* held too */
        extras++;
    }
    CHECK(extras < 64u);
    const unsigned before = registered();
    struct poulsback_engine *refused = NULL;
    CHECK(poulsback_engine_create(fd, &refused) == -ENOSPC && !refused);
    CHECK(registered() == before);
    for (unsigned i = 0; i < extras; i++) {
        int status;
        abort_owned(extra[i]);
        engine_leave(extra[i]);
        CHECK(!poulsback_engine_destroy(extra[i], &status) && status == 1);
    }
    for (unsigned i = 0; i < held; i++) {
        int status;
        abort_owned(e[i]);
        engine_leave(e[i]);
        CHECK(!poulsback_engine_destroy(e[i], &status) && status == 1);
    }
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* A frame job still running on an engine keeps its caches from a reclaim; once it ended they go. */
static void test_running(int fd)
{
    struct poulsback_engine *a, *b;
    CHECK(!poulsback_engine_create(fd, &a) && !poulsback_engine_create(fd, &b));
    const uint32_t from = next_handle;
    CHECK(!heavy_frame(a, 90000u));
    const uint32_t to = next_handle;
    /* A's frame was submitted: its slot's job runs */
    CHECK(!poulsback_fence_prepare_native(&a->slots[0].completion));
    poulsback_fence_bind_job(a->slots[0].completion, &a->jobs, false, a->slots[0].syncobj);
    a->slots[0].used = OWNER_IN_FLIGHT;
    job_status = 0;
    const unsigned reclaims = code_reclaims;
    CHECK(!code_reclaim(fd, b) && code_reclaims == reclaims);
    unsigned kept = 0;
    for (uint32_t h = from; h < to; h++)
        kept += fake_bo[h].code ? fake_bo[h].pages : 0;
    CHECK(kept == 33u && a->slots[0].used == OWNER_IN_FLIGHT);
    job_status = 1; /* the job ended */
    CHECK(code_reclaim(fd, b) && code_reclaims == reclaims + 1u);
    for (uint32_t h = from; h < to; h++)
        CHECK(!fake_bo[h].code);
    CHECK(a->slots[0].used == OWNER_IDLE && !a->slots[0].completion);
    int status;
    CHECK(!poulsback_engine_destroy(a, &status) && status == 1);
    CHECK(!code_reclaim(fd, b)); /* A has left the registry */
    CHECK(!poulsback_engine_destroy(b, &status) && status == 1);
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* A utility frame's witnesses, whose job has ended, are read before a reclaim frees the ring. */
static char reported[64];
static unsigned reports;
static void report(const char *program)
{
    snprintf(reported, sizeof(reported), "%s", program);
    reports++;
}
static void test_witness_trim(int fd)
{
    struct poulsback_engine *a, *b;
    CHECK(!poulsback_engine_create(fd, &a) && !poulsback_engine_create(fd, &b));
    poulsback_engine_witness_report(a, report);
    poulsback_engine_utility(a, true); /* its first pass makes its ring */
    poulsback_engine_utility(a, false);
    CHECK(has_ring(a));
    struct slot *s = &a->slots[SLOTS];
    CHECK(!poulsback_bo_create(fd, POULSBACK_BO_CLASS_GENERAL, POULSBACK_BO_NO_WAIT,
                               POULSBACK_ENGINE_WITNESSES * 4u, PROT_READ | PROT_WRITE,
                               &s->witness_bo));
    snprintf(s->witness[0], sizeof(s->witness[0]), "%s", "utility-loop");
    s->witnesses = 1;
    ((uint32_t *)s->witness_bo.map)[0] = 25u; /* the rounds its loop ran past the cap */
    CHECK(code_reclaim(fd, b) && !has_ring(a));
    CHECK(reports == 1u && !strcmp(reported, "utility-loop"));
    CHECK(!s->witnesses && !s->witness_bo.handle);
    int status;
    CHECK(!poulsback_engine_destroy(a, &status) && status == 1 && reports == 1u);
    CHECK(!poulsback_engine_destroy(b, &status) && status == 1);
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* The process's maps of the memfd. */
static unsigned maps(void)
{
    char line[512];
    unsigned n = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    CHECK(f);
    while (fgets(line, sizeof(line), f))
        n += strstr(line, "poulsback-code-ledger") != NULL;
    fclose(f);
    return n;
}
/* An engine's shader code on both kernels. One with BO_CODE_WRITE: the CODE BOs are not mapped, a
 * put is noted for the request and the BO's own bytes stay. An older one: they are mapped, a put
 * goes straight there, and nothing is noted, so no request is ever sent. No map outlives the
 * engine, nor a creation that fails: BO_INFO refused, or no room for the first slot's code. */
static void test_kernels(int fd, bool writes)
{
    static const uint32_t nop[2] = {0x5a5a5a5au, 0xf8000140u};
    struct poulsback_engine *e = NULL;
    const unsigned asked = infos, mapped = maps();
    uint32_t stored[2] = {0};
    int status;
    features = writes ? POULSBACK_BO_FEATURE_CODE_WRITE : 0u;
    CHECK(!poulsback_engine_create(fd, &e) && e && infos == asked + 1u);
    CHECK(!e->code); /* nothing to write yet */
    for (unsigned b = 0; b < SLOT_BUFFERS; b++) {
        const struct poulsback_frame_bo *bo = &e->slots[0].bo[b];
        if (slot_class[b] != POULSBACK_BO_CLASS_CODE)
            continue;
        const off_t at = (off_t)fake_bo[bo->handle].offset + 64;
        CHECK(!bo->code == !writes && bo->map);
        poulsback_frame_put(bo, 64, nop, 8);
        CHECK(!memcmp(bo->map + 64, nop, 8) && e->code == bo->code);
        CHECK(pread(fd, stored, 8, at) == 8 && !memcmp(stored, nop, 8) == !writes);
        CHECK(writes || !e->code);
    }
    CHECK(!poulsback_engine_destroy(e, &status) && status == 1);
    CHECK(registered() == 0 && code_pages_used() == 0 && maps() == mapped);
    info_errno = EIO;
    CHECK(poulsback_engine_create(fd, &e) == -EIO && maps() == mapped);
    info_errno = 0;
    for (uint32_t p = 1; p < RANGE_PAGES; p++)
        page_owner[p] = UINT32_MAX;
    CHECK(poulsback_engine_create(fd, &e) == -ENOSPC && maps() == mapped);
    memset(page_owner, 0, sizeof(page_owner));
    CHECK(registered() == 0);
    features = POULSBACK_BO_FEATURE_CODE_WRITE;
}

/* An engine whose BOs find no room calls its caller's reclaim once and asks once more, and has the
 * other engines' caches freed. Only that second request may wait in the kernel, none after it. The
 * file's limit of contexts, the same errno, is no want of room: no reclaim, no second attempt. */
static unsigned reclaims_asked;
static void reclaim_code(void *room)
{
    reclaims_asked++;
    if (room)
        memset(page_owner, 0, sizeof(page_owner));
}
static void test_reclaiming(int fd)
{
    struct poulsback_engine *e = NULL, *other;
    int status;
    for (unsigned room = 0; room < 2; room++) {
        for (uint32_t p = 0; p < RANGE_PAGES; p++)
            page_owner[p] = UINT32_MAX;
        const unsigned refused = code_refused;
        reclaims_asked = 0;
        const int ret =
            poulsback_engine_create_reclaiming(fd, reclaim_code, room ? &room : NULL, &e);
        CHECK(ret == (room ? 0 : -ENOSPC) && reclaims_asked == 1 &&
              code_refused == refused + 2u - room);
    }
    CHECK(retried_flags(e) == POULSBACK_BO_NO_WAIT);
    CHECK(!poulsback_engine_destroy(e, &status) && status == 1);
    CHECK(registered() == 0 && code_pages_used() == 0);
    CHECK(!poulsback_engine_create(fd, &other) && !heavy_frame(other, 95000u));
    for (uint32_t p = 0; p < RANGE_PAGES; p++)
        page_owner[p] = page_owner[p] ? page_owner[p] : UINT32_MAX;
    const unsigned reclaims = code_reclaims;
    CHECK(!poulsback_engine_create(fd, &e) && code_reclaims == reclaims + 1u);
    CHECK(!poulsback_engine_destroy(e, &status) && status == 1);
    CHECK(!poulsback_engine_destroy(other, &status) && status == 1);
    memset(page_owner, 0, sizeof(page_owner));
    const unsigned asked = infos;
    context_errno = ENOSPC;
    CHECK(poulsback_engine_create_reclaiming(fd, reclaim_code, NULL, &e) == -ENOSPC &&
          reclaims_asked == 1 && infos == asked + 1u);
    context_errno = 0;
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* The core whose words the engine writes is the kernel's answer; a kernel from before the query
 * drives an SGX535 alone. Another core, or one without an engine, makes none. */
static void test_core(int fd)
{
    static const struct {
        uint32_t id, caps;
        int ret;
        enum sgx_use_core core;
        bool has_2d;
    } kernel[] = {
        {0, 0, 0, SGX_USE_SGX535, true},
        {POULSBACK_GPU_CORE_SGX535, POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D, 0,
         SGX_USE_SGX535, true},
        {POULSBACK_GPU_CORE_SGX545, POULSBACK_GPU_CAP_ENGINE, 0, SGX_USE_SGX545, false},
        {POULSBACK_GPU_CORE_SGX545, 0, -EOPNOTSUPP, SGX_USE_SGX545, false},
        {POULSBACK_GPU_CORE_SGX545 + 1u, POULSBACK_GPU_CAP_ENGINE, -EOPNOTSUPP, SGX_USE_SGX535,
         false},
    };
    for (unsigned i = 0; i < sizeof(kernel) / sizeof(kernel[0]); i++) {
        struct poulsback_engine *e = NULL;
        int status;
        core_id = kernel[i].id, core_caps = kernel[i].caps;
        CHECK(poulsback_engine_create(fd, &e) == kernel[i].ret && !e == !!kernel[i].ret);
        if (!e)
            continue;
        CHECK(poulsback_engine_core(e) == kernel[i].core);
        CHECK(poulsback_engine_has_2d(e) == kernel[i].has_2d);
        CHECK(!poulsback_engine_destroy(e, &status) && status == 1);
    }
    core_id = core_caps = 0;
    CHECK(registered() == 0 && code_pages_used() == 0);
}

/* A frame of one triangle of one colour, given up before its job. */
static void solid_frame(struct poulsback_engine *e, uint32_t width)
{
    static const float corner[3][4] = {
        {-1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, -1.0f, 0.5f, 1.0f}, {-1.0f, 1.0f, 0.5f, 1.0f}};
    uint32_t clip[12];
    const struct poulsback_frame_shape shape = {
        .width = width, .height = 64, .no_depth = true, .shade = POULSBACK_FRAME_SOLID};
    const struct poulsback_frame_vertices vertices = {.count = 3, .clip = clip};
    const struct poulsback_frame_prepare item = {.shape = &shape, .vertex_bytes = sizeof(clip)};
    const struct poulsback_frame_space space = {
        .items = &item, .item_count = 1, .objects = 1, .stream_bytes = sizeof(clip)};
    memcpy(clip, corner, sizeof(clip));
    CHECK(!poulsback_engine_prepare(e, &space, &item, 1));
    CHECK(!poulsback_engine_draw(e, &shape, &vertices));
    engine_enter(e);
    abort_owned(e);
    engine_leave(e);
}
/* The frame states an engine built, which the X driver logs at its end: one for the first frame of
 * a size, none for a later one of that size, and each engine counts its own. */
static void test_state_builds(int fd)
{
    static const struct {
        uint32_t width, builds;
    } frame[] = {{64, 1}, {64, 1}, {96, 2}, {64, 2}, {96, 2}};
    struct poulsback_engine *e, *other;
    int status;
    CHECK(!poulsback_engine_create(fd, &e) && !poulsback_engine_create(fd, &other));
    CHECK(!poulsback_engine_state_builds(e));
    for (unsigned i = 0; i < sizeof(frame) / sizeof(frame[0]); i++) {
        solid_frame(e, frame[i].width);
        CHECK(poulsback_engine_state_builds(e) == frame[i].builds);
    }
    CHECK(!poulsback_engine_state_builds(other));
    CHECK(!poulsback_engine_destroy(e, &status) && status == 1);
    CHECK(!poulsback_engine_destroy(other, &status) && status == 1);
    CHECK(registered() == 0 && code_pages_used() == 0);
}

int main(void)
{
    int fd = memfd_create("poulsback-code-ledger", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)1 << 30));
    test_turns(fd);
    test_held(fd);
    test_running(fd);
    test_witness_trim(fd);
    test_kernels(fd, true);
    test_kernels(fd, false);
    test_reclaiming(fd);
    test_core(fd);
    test_state_builds(fd);
    printf("poulsback-code-ledger: %u checks, %u reclaims, %u CODE refusals\n", checks,
           code_reclaims, code_refused);
    return 0;
}
