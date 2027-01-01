// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* SUBMIT and SUBMIT_2D (kernel/engine/poulsback_submit.c) at their trust
 * boundary, on CPU stand-ins (submit-mocks/ over vm-mocks/) for the device,
 * file, GEM, syncobj, reservation and scheduler calls, with the real register
 * table, engine121 programs, 2D planner and encoder. From a valid request, one
 * row per validation rule changes one field and expects its errno; then
 * random combinations of those edits and random field values must return an
 * errno of the documented set, queue a job exactly when the ioctl returns 0,
 * and hand back every allocation, BO hold, context and scene reference,
 * reservation lock, scheduler job and syncobj reference. Faults injected into
 * each call the ioctls make unwind the same way. CPU evidence only: what the
 * engine later does with a queued job is not modelled. */
#include "../../kernel/engine/poulsback_gpu.c"
#include "../../kernel/engine/poulsback_submit.c"
/* One translation unit with the stand-ins (the UAPI pulls them in). */
#include "../../kernel/engine/poulsback_twod.c"
#include "poulsback_vm_layout.h"

#include <stdio.h>
#include <stdlib.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "submit check %u line %d: %s\n", checks, __LINE__, #x);                \
        }                                                                                          \
    } while (0)

static struct drm_device dev;
static struct drm_file file;

static struct poulsback_gpu gpu; /* the SGX535; a test takes its 2D core away */
const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *d)
{
    CHECK(d == &dev);
    return &gpu;
}

/* The engine, the file's address space and its one context (handle 1). */
static int engine_error;
static char engine_token, vm_token;
struct poulsback_engine *poulsback_engine_get(struct drm_device *d)
{
    (void)d;
    return engine_error ? ERR_PTR(engine_error) : (struct poulsback_engine *)&engine_token;
}
/* The last accounted call: SUBMIT's phases and BOs, or SUBMIT_2D. */
static unsigned accounted, accounted_bos;
static u64 accounted_ns[POULSBACK_SUBMIT_PHASES];
static bool accounted_2d;
void poulsback_engine_account_submit(struct poulsback_engine *e,
                                     const u64 ns[POULSBACK_SUBMIT_PHASES], u32 bos)
{
    (void)e;
    memcpy(accounted_ns, ns, sizeof(accounted_ns));
    accounted_bos = bos;
    accounted_2d = false;
    accounted++;
}
void poulsback_engine_account_submit_2d(struct poulsback_engine *e, u64 ns)
{
    (void)e, (void)ns;
    accounted_2d = true;
    accounted++;
}
void poulsback_engine_twod_prepare_push(struct poulsback_engine *e, struct poulsback_job *job,
                                        const struct dma_fence *fence)
{
    (void)e, (void)job, (void)fence;
}
void poulsback_engine_prepare_push3d(struct poulsback_job *job, const struct dma_fence *fence)
{
    (void)job, (void)fence;
}
static bool vm_lost;
bool poulsback_engine_vm_lost(const struct poulsback_engine *e, const struct poulsback_vm *vm)
{
    CHECK((const char *)e == &engine_token && (const char *)vm == &vm_token);
    return vm_lost;
}
static bool mock_mk_enabled = true;
bool poulsback_engine_mk_enabled(const struct poulsback_engine *e)
{
    (void)e;
    return mock_mk_enabled;
}
/* The engine transition records: SUBMIT's one per queued job, with the
 * file's id; the ring's allocation before it. */
bool sgx535_engine_active = true;
static unsigned transitions_noted, transition_allocs;
static u32 transition_kind, transition_job, transition_aux;
void poulsback_transitions_alloc(void)
{
    transition_allocs++;
}
void poulsback_transition_note(u32 kind, u32 job, u32 aux)
{
    transitions_noted++;
    transition_kind = kind;
    transition_job = job;
    transition_aux = aux;
}
#define MOCK_FILE_ID 0x10007U
u32 poulsback_file_id(struct drm_file *f)
{
    (void)f;
    return MOCK_FILE_ID;
}
struct poulsback_vm *poulsback_file_vm(struct drm_file *f)
{
    (void)f;
    return (struct poulsback_vm *)&vm_token;
}
static int vm_refs;
struct poulsback_vm *poulsback_vm_get(struct poulsback_vm *vm)
{
    vm_refs++;
    return vm;
}
static int links_error;
static unsigned links_asked;
int poulsback_vm_links_alloc(struct poulsback_vm *vm)
{
    CHECK(vm == (struct poulsback_vm *)&vm_token);
    links_asked++;
    return links_error;
}
void poulsback_vm_put(struct poulsback_vm *vm)
{
    if (vm)
        vm_refs--;
}

static struct poulsback_scene scene;
static int scene_error;
void poulsback_scene_put(struct poulsback_scene *s)
{
    if (s && !--s->ref.refcount)
        abort(); /* the context keeps its own reference */
}
static unsigned scenes_retained, bos_retained;
void poulsback_scene_retain(struct poulsback_scene *s)
{
    scenes_retained += s != NULL;
}
u32 poulsback_scene_state_table(const struct poulsback_scene *s)
{
    return (u32)(s->node.start + (u64)(s->count - 1) * PAGE_SIZE);
}

/* holds: the submissions' (lookup to push); jobs: the pushed jobs' (push to
 * release), taken under the push lock. */
struct poulsback_exec_ctx {
    int holds, jobs;
    struct drm_sched_entity entity, entity2d;
    bool pushing;
};
/* The first of each entity's two fence contexts. */
#define ENTITY_3D 10U
#define ENTITY_2D 20U
static struct poulsback_exec_ctx ctx = {.entity.fence_context = ENTITY_3D,
                                        .entity2d.fence_context = ENTITY_2D};
int poulsback_exec_context(struct drm_device *d, struct drm_file *f, u32 handle,
                           struct poulsback_exec_ctx **held, struct drm_sched_entity **entity,
                           struct poulsback_scene **s)
{
    (void)f;
    CHECK(d == &dev);
    if (handle != 1)
        return -ENOENT;
    if (s && scene_error)
        return scene_error;
    if (s) {
        kref_get(&scene.ref);
        *s = &scene;
    }
    ctx.holds++;
    *held = &ctx;
    *entity = s ? &ctx.entity : &ctx.entity2d;
    return 0;
}
void poulsback_exec_ctx_lock(struct poulsback_exec_ctx *c)
{
    if (c->pushing)
        abort();
    c->pushing = true;
}
void poulsback_exec_ctx_unlock(struct poulsback_exec_ctx *c)
{
    c->pushing = false;
}
void poulsback_exec_ctx_put(struct poulsback_exec_ctx *c)
{
    if (c && --c->holds < 0)
        abort();
}
void poulsback_exec_ctx_job_get(struct poulsback_job *job, struct poulsback_exec_ctx *c)
{
    if (!c->pushing || c->holds < 1 || job->ctx)
        abort();
    c->jobs++;
    job->ctx = c;
}
void poulsback_exec_ctx_track(struct poulsback_job *job, struct dma_fence *fence)
{
    if (!job->ctx || !job->ctx->pushing || !fence)
        abort();
}
void poulsback_exec_ctx_job_put(struct poulsback_job *job)
{
    if (job->ctx && --job->ctx->jobs < 0)
        abort();
}

/* BOs by handle: 1 a 1 MiB GENERAL BO, 2 a 4 KiB write-back BO, 3 a PARAMETER
 * BO, 4 and 5 2D BOs (1 MiB, 4 KiB), 6 a 4 KiB GENERAL BO, 7 an 8 KiB GENERAL
 * BO across 0x70000000 (two 256 MiB ZLS windows), 8 a 4 KiB BO at 0x01000000
 * (window 0, where an unbound 0xcb0's 0 points); others unknown. */
#define BOS 137
#define CODE_BO 227 /* the last handle: shader code */
static struct drm_gem_object objs[BOS];
static u64 bo_va[BOS], bo_size[BOS];
static bool bo_wb[BOS];
static int bo_holds;
int poulsback_bo_resolve(struct drm_file *f, u32 handle, struct drm_gem_object **obj, u64 *va,
                         u64 *size)
{
    unsigned idx = handle;
    (void)f;
    if (handle >= 100 && handle < 228)
        idx = handle - 91;
    else if (handle < 1 || handle >= 9)
        return -ENOENT;
    *obj = &objs[idx];
    *va = bo_va[idx];
    *size = bo_size[idx];
    bo_holds++;
    return 0;
}
void poulsback_bo_release(struct drm_gem_object *obj, struct poulsback_vm *vm)
{
    (void)obj, (void)vm;
    bo_holds--;
}
void poulsback_bo_retain(struct drm_gem_object *obj)
{
    (void)obj;
    bos_retained++;
}
bool poulsback_bo_cpu_wb(struct drm_gem_object *obj)
{
    return bo_wb[obj - objs];
}

/* A job reaches its entity only with its context's entities already held: the
 * scheduler may free it as soon as it is pushed (KSCHED-UAF). */
static bool job_holds_context(struct drm_sched_job *base)
{
    const struct poulsback_job *job = container_of(base, struct poulsback_job, base);
    return job->ctx == &ctx && ctx.jobs > 0;
}

static void setup(void)
{
    u64 start, end;
    mock_push_ready = job_holds_context;
    for (unsigned i = 0; i < BOS; i++)
        objs[i].resv = &objs[i]._resv;
    CHECK(!poulsback_vm_class_range(POULSBACK_VM_GENERAL, &start, &end));
    bo_va[1] = start, bo_size[1] = 1 << 20;
    bo_va[2] = start + (2 << 20), bo_size[2] = PAGE_SIZE, bo_wb[2] = true;
    bo_va[6] = start + (4 << 20), bo_size[6] = PAGE_SIZE;
    bo_va[7] = 0x6ffff000ULL, bo_size[7] = 2 * PAGE_SIZE;
    bo_va[8] = 0x01000000ULL, bo_size[8] = PAGE_SIZE;
    for (unsigned i = 9; i < BOS; i++) {
        bo_va[i] = start + (6ULL << 20) + (u64)(i - 9) * (2u * PAGE_SIZE);
        bo_size[i] = PAGE_SIZE;
    }
    CHECK(!poulsback_vm_class_range(POULSBACK_VM_CODE, &start, &end));
    bo_va[CODE_BO - 91] = start, bo_wb[CODE_BO - 91] = true;
    CHECK(!poulsback_vm_class_range(POULSBACK_VM_PARAMETER, &start, &end));
    bo_va[3] = start, bo_size[3] = 1 << 20;
    CHECK(!poulsback_vm_class_range(POULSBACK_VM_2D, &start, &end));
    bo_va[4] = start, bo_size[4] = 1 << 20;
    bo_va[5] = start + (2 << 20), bo_size[5] = PAGE_SIZE;
    kref_init(&scene.ref);
    scene.count = 200;
    scene.node.start = POULSBACK_VM_SCENE_VA;
    scene.node.size = (u64)scene.count * PAGE_SIZE;
    mock_syncobjs[1].fence = mock_fence();
}

/* What a call may hold only while it runs; a queued job holds its BOs, the
 * scene, the address space and its context's entities until the test frees
 * it as free_job would. */
struct ledger {
    unsigned kv, fences, syncobj_refs, inited;
    int vm, bos, ctx, scene, ctx_jobs;
};
static struct ledger ledger(void)
{
    return (struct ledger){
        mock_kv_live, mock_fences_live, mock_syncobj_refs,       mock_jobs_inited, vm_refs,
        bo_holds,     ctx.holds,        (int)scene.ref.refcount, ctx.jobs};
}
static bool same(struct ledger a, struct ledger b)
{
    return !memcmp(&a, &b, sizeof(a));
}
static u32 pushed_planes; /* the last queued job's planes */
static bool pushed_splits;
static bool pushed_nostore; /* and whether its own ZLSCTL stores nothing */
/* the last queued job's DRAW_MASK_CUT and mask scratch */
static bool pushed_mask_cut, pushed_mask;
static u32 pushed_mask_depth, pushed_mask_stencil;
/* the last queued job's raster-only flag, its TA actions and MK quads, its client's raster writes
 * and its raster program's actions after them (a raster-only job has none before its start), with
 * their DPM_3D_DEALLOCATE and ISP_RGN_BASE (0x63c, 0x408); the region array its TA fills (0x21c) */
static bool pushed_ro, pushed_samples;
static u32 pushed_ta, pushed_quads, pushed_client, pushed_tail, pushed_dealloc, pushed_rgn,
    pushed_te_rgn;
/* its explicit dependencies, and the last one's fence */
static unsigned pushed_dependencies;
static const struct dma_fence *pushed_dependency;
static void free_pushed(void)
{
    struct poulsback_job *job = container_of(mock_last_pushed, struct poulsback_job, base);
    pushed_planes = job->planes;
    pushed_splits = job->splits;
    pushed_nostore = job->nostore;
    pushed_mask_cut = job->mask_cut, pushed_mask = job->mask;
    pushed_mask_depth = job->mask_depth, pushed_mask_stencil = job->mask_stencil;
    pushed_dependencies = job->base.dependencies;
    pushed_dependency = job->base.dependency;
    pushed_ro = job->raster_only;
    pushed_samples = job->ta_samples;
    pushed_ta = job->ta_count;
    pushed_quads = job->mk_ta_quads + job->mk_r3d_quads;
    pushed_client = job->raster_client;
    pushed_tail = job->raster_count ? job->raster_count - job->raster_client : 0;
    pushed_dealloc = pushed_rgn = ~0u;
    for (u32 i = job->raster_client; i < job->raster_count; i++) {
        if (job->raster[i].offset == 0x63c)
            pushed_dealloc = job->raster[i].value;
        if (job->raster[i].offset == 0x408)
            pushed_rgn = job->raster[i].value;
    }
    pushed_te_rgn = ~0u;
    for (u32 i = 0; i < job->ta_count; i++)
        if (job->ta[i].offset == 0x21c)
            pushed_te_rgn = job->ta[i].value;
    drm_sched_job_cleanup(&job->base);
    {
        /* a retention marks every BO and the scene, and drops nothing */
        unsigned bos = bos_retained, scenes = scenes_retained;
        int holds = bo_holds;
        poulsback_job_retain(job);
        CHECK(bos_retained == bos + job->bo_count &&
              scenes_retained == scenes + (job->scene != NULL) && bo_holds == holds);
    }
    poulsback_job_release(job);
    mock_last_pushed = NULL;
    /* Out-syncobj 2 stays empty for the next call. */
    dma_fence_put(mock_syncobjs[2].fence);
    mock_syncobjs[2].fence = NULL;
}
static bool unlocked(void)
{
    for (unsigned i = 0; i < BOS; i++)
        if (objs[i].resv->locked)
            return false;
    return !mock_locked_sets && !ctx.pushing && !mock_dev_entered;
}

/* One call: queued exactly when it returns 0, its out-syncobj (handle out,
 * 0 for none) then holding the job's finished fence, and everything handed
 * back once a queued job is freed. */
static int call(int (*ioctl)(struct drm_device *, void *, struct drm_file *), void *args, u32 out)
{
    struct ledger before = ledger();
    unsigned pushed = mock_jobs_pushed, replaced = mock_syncobj_replaced, acc = accounted,
             noted = transitions_noted, allocs = transition_allocs;
    int ret = ioctl(&dev, args, &file);
    CHECK((ret == 0) == (mock_jobs_pushed == pushed + 1));
    CHECK(transitions_noted == noted + (ret == 0) && (ret || transition_allocs == allocs + 1));
    CHECK(mock_syncobj_replaced == replaced + (ret == 0 && out));
    CHECK(ret || !out ||
          (out < 3 && mock_syncobjs[out].fence == &mock_last_pushed->s_fence->finished));
    CHECK((ret == 0) == (accounted == acc + 1));
    CHECK(unlocked());
    CHECK(ctx.holds == before.ctx && ctx.jobs == before.ctx_jobs + (ret == 0));
    if (!ret)
        free_pushed();
    CHECK(same(before, ledger()));
    return ret;
}

/* SUBMIT: a 64x64 job on BO 1 (VDM stream 0x238 and pixel event 0xa5c), the pixel event's
 * data size (0xa60) and task word (0xa64), every other register 0 without a BO. */
static const u32 ta_offsets[] = {0x204, 0x218, 0x23c, 0x240, 0x244, 0x250, 0x238};
static const u32 raster_offsets[] = {0x400, 0x404, 0x40c, 0x410, 0x414, 0x418, 0x41c, 0x420, 0x424,
                                     0x42c, 0x480, 0xcb0, 0x484, 0x488, 0x48c, 0x490, 0x494, 0x4c4,
                                     0x4bc, 0x4b8, 0x4c8, 0x4dc, 0x800, 0xa5c, 0xa60, 0xa64};
struct sub {
    struct poulsback_submit a;
    struct poulsback_submit_bo bos[POULSBACK_SUBMIT_MAX_BOS + 1];
    struct poulsback_submit_reg ta[POULSBACK_SUBMIT_MAX_REGS], raster[POULSBACK_SUBMIT_MAX_REGS];
};
static void sub_base(struct sub *s)
{
    memset(s, 0, sizeof(*s));
    s->a = (struct poulsback_submit){
        .abi = POULSBACK_EXEC_ABI,
        .context = 1,
        .width = 64,
        .height = 64,
        .bo_count = 1,
        .ta_reg_count = ARRAY_SIZE(ta_offsets),
        .raster_reg_count = ARRAY_SIZE(raster_offsets),
    };
    s->bos[0] = (struct poulsback_submit_bo){1, POULSBACK_SUBMIT_BO_WRITE};
    for (unsigned i = 0; i < ARRAY_SIZE(ta_offsets); i++)
        s->ta[i].offset = ta_offsets[i];
    for (unsigned i = 0; i < ARRAY_SIZE(raster_offsets); i++)
        s->raster[i].offset = raster_offsets[i];
    s->ta[6].bo = 1;
    s->raster[23].bo = 1;
    s->raster[24].value = 4;
    s->raster[25].value = 0x4fff;
}
static int sub_call(struct sub *s)
{
    s->a.bos = (uintptr_t)s->bos;
    s->a.ta_regs = (uintptr_t)s->ta;
    s->a.raster_regs = (uintptr_t)s->raster;
    return call(poulsback_submit_ioctl, &s->a, s->a.out_syncobj);
}

#define EDIT(name, body)                                                                           \
    static void name(struct sub *s)                                                                \
    {                                                                                              \
        body;                                                                                      \
    }
EDIT(s_none, (void)s)
EDIT(s_abi, s->a.abi++)
EDIT(s_flags, s->a.flags = 8)
EDIT(s_no_textures, s->a.flags = POULSBACK_SUBMIT_TA_NO_TEXTURES)
EDIT(s_context0, s->a.context = 0)
EDIT(s_context9, s->a.context = 9)
EDIT(s_width0, s->a.width = 0)
EDIT(s_width_big, s->a.width = POULSBACK_SUBMIT_MAX_SIZE + 1)
EDIT(s_height0, s->a.height = 0)
EDIT(s_height_big, s->a.height = POULSBACK_SUBMIT_MAX_SIZE + 1)
EDIT(s_max_size, s->a.width = s->a.height = POULSBACK_SUBMIT_MAX_SIZE)
EDIT(s_bos0, s->a.bo_count = 0)
EDIT(s_bos_big, s->a.bo_count = POULSBACK_SUBMIT_MAX_BOS + 1)
EDIT(s_bo_unknown, s->bos[0].handle = 99)
EDIT(s_bo_flag, s->bos[0].flags = 2)
EDIT(s_bo_twice, (s->a.bo_count = 2, s->bos[1] = s->bos[0]))
EDIT(s_bo_twice_apart,
     (s->a.bo_count = 3, s->bos[1] = (struct poulsback_submit_bo){7, POULSBACK_SUBMIT_BO_WRITE},
      s->bos[2] = s->bos[0]))
EDIT(s_bo_read, s->bos[0].flags = 0)
EDIT(s_ta_many, s->a.ta_reg_count = POULSBACK_REG_TA_SLOTS + 1)
EDIT(s_ta_short, s->a.ta_reg_count--)
EDIT(s_ta_none, s->a.ta_reg_count = 0)
EDIT(s_ta_twice, s->ta[0] = s->ta[1])
EDIT(s_ta_unknown, s->ta[0].offset = 0x208)
EDIT(s_ta_mask, s->ta[1].value = 1U << 24)
EDIT(s_ta_value_ok, s->ta[1].value = 0xfeffffffU)
EDIT(s_ta_plain_bo, s->ta[2].bo = 1)
EDIT(s_ta_va_nobo, s->ta[6].bo = 0)
EDIT(s_ta_va_value, s->ta[6].value = 4)
EDIT(s_ta_va_align, s->ta[6].bo_offset = 2)
EDIT(s_ta_bo_index, s->ta[6].bo = 2)
EDIT(s_ta_bo_offset, s->ta[6].bo_offset = 1 << 20)
EDIT(s_ta_offset_nobo, s->ta[2].bo_offset = 4)
EDIT(s_raster_short, s->a.raster_reg_count--)
EDIT(s_raster_many, s->a.raster_reg_count = POULSBACK_REG_RASTER_SLOTS + 1)
EDIT(s_raster_aa, s->raster[9].value = 1)
EDIT(s_raster_pixel_align, s->raster[23].bo_offset = 8)
EDIT(s_raster_pixel_size, s->raster[24].value = 0)
EDIT(s_raster_pixel_word, s->raster[25].value = 0x5fff)
EDIT(s_zls_nobo_value, s->raster[12].value = 1)
EDIT(s_zls_fits, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){6, 0},
                  s->a.width = s->a.height = 16, s->raster[11].bo = 2, s->raster[12].bo = 2))
/* ZLS addresses: 0xcb0 (raster[11]) gives a base its top 4 bits. */
/* ZSTOREEN, 0x484 and 0x488 on BO 8 in window 0: only the unbound 0xcb0 refuses it. */
EDIT(s_zls_no_high,
     (s_zls_fits(s), s->bos[1] = (struct poulsback_submit_bo){8, POULSBACK_SUBMIT_BO_WRITE},
      s->raster[11].bo = 0, s->raster[13].bo = 2, s->raster[10].value = 0x10))
/* A split's scratch depth: a base in another BO inside 0xcb0's window (BO 1 and BO 6 are
 * GENERAL, 0x6), and one in a BO across 0x70000000 while 0xcb0 is at 0x6. */
EDIT(s_zls_split, (s_zls_fits(s), s->raster[11].bo = 1))
EDIT(s_zls_split_window, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){7, 0},
                          s->a.width = s->a.height = 16, s->raster[11].bo = 1, s->raster[12].bo = 2,
                          s->raster[12].bo_offset = PAGE_SIZE))
/* ... and one starting in 0xcb0's window on another BO whose extent leaves it (BO 7, 32x64). */
EDIT(s_zls_split_extent,
     (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){7, 0}, s->a.width = 32,
      s->a.height = 64, s->raster[11].bo = 1, s->raster[12].bo = 2))
EDIT(s_zls_store_nobase, s->raster[10].value = 0x10)
EDIT(s_zls_storemask_nobase, s->raster[10].value = 0x400000)
EDIT(s_zls_loadmask_nobase, s->raster[10].value = 0x200000)
/* A store base (0x488, 0x490) names a BO the job writes: listed WRITE, the load bases'
 * BO may be read-only (s_zls_fits). */
EDIT(s_zls_store_ok, (s_zls_fits(s), s->bos[1].flags = POULSBACK_SUBMIT_BO_WRITE,
                      s->raster[12].bo = 0, s->raster[13].bo = 2, s->raster[10].value = 0x10))
EDIT(s_zls_store_read, (s_zls_store_ok(s), s->bos[1].flags = 0))
EDIT(s_zls_storemask_ok, (s_zls_store_ok(s), s->raster[10].value = 0x400000))
EDIT(s_zls_store_base_read, (s_zls_fits(s), s->raster[13].bo = 2))
EDIT(s_zls_sstore_ok, (s_zls_fits(s), s->bos[1].flags = POULSBACK_SUBMIT_BO_WRITE,
                       s->raster[12].bo = 0, s->raster[15].bo = 2, s->raster[10].value = 0x80))
EDIT(s_zls_sstore_read, (s_zls_sstore_ok(s), s->bos[1].flags = 0))
EDIT(s_zls_high_only, (s_zls_fits(s), s->raster[12].bo = 0))
EDIT(s_zls_window, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){7, 0},
                    s->a.width = s->a.height = 16, s->raster[11].bo = 2, s->raster[12].bo = 2,
                    s->raster[12].bo_offset = PAGE_SIZE))
EDIT(s_zls_extent, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){7, 0},
                    s->a.width = 32, s->a.height = 64, s->raster[11].bo = 2, s->raster[12].bo = 2))
EDIT(s_zls_small, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){6, 0},
                   s->raster[11].bo = 2, s->raster[12].bo = 2))
EDIT(s_bg_value_nobo, s->raster[17].value = 1U << 24)
EDIT(s_bg_class, s->raster[17].bo = 1)
EDIT(s_bg_ok, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){3, 0},
               s->raster[17].bo = 2, s->raster[17].value = 1U << 24))
EDIT(s_query_ok, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){2, 1},
                  s->a.query_bo = 2, s->a.query_mask = 0xff))
EDIT(s_query_nobo, (s_query_ok(s), s->a.query_bo = 0))
EDIT(s_query_index, (s_query_ok(s), s->a.query_bo = 3))
EDIT(s_query_mask0, (s_query_ok(s), s->a.query_mask = 0))
EDIT(s_query_mask_big, (s_query_ok(s), s->a.query_mask = 0x100))
EDIT(s_query_align, (s_query_ok(s), s->a.query_offset = 2))
EDIT(s_query_read, (s_query_ok(s), s->bos[1].flags = 0))
EDIT(s_query_room, (s_query_ok(s), s->a.query_offset = PAGE_SIZE - 28))
EDIT(s_query_last, (s_query_ok(s), s->a.query_offset = PAGE_SIZE - 32))
EDIT(s_query_wc, (s->a.query_bo = 1, s->a.query_mask = 1))
EDIT(s_query_offset_only, s->a.query_offset = 4)
EDIT(s_code_read, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){CODE_BO, 0}))
EDIT(s_code_write, (s_code_read(s), s->bos[1].flags = 1))
EDIT(s_code_query, (s_code_write(s), s->a.query_bo = 2, s->a.query_mask = 0xff))
EDIT(s_cont_bits, s->a.continuation = 1U << 8)
EDIT(s_cont_tsp_nobo, s->a.continuation = 1U << 24)
EDIT(s_cont_index, s->a.continuation = 2)
EDIT(s_cont_class, s->a.continuation = 1)
EDIT(s_cont_ok, (s->a.bo_count = 2, s->bos[1] = (struct poulsback_submit_bo){3, 0},
                 s->a.continuation = 2 | 1U << 24))
/* The draw-mask scratch: BO 1 (listed WRITE, 1 MiB, in 0xcb0's window with BO 6), the 16x16
 * job's F32Z depth plane (32 x 32 x 4 bytes) at 0 and its stencil plane after it. */
EDIT(s_mask_cut, s->a.flags = POULSBACK_SUBMIT_DRAW_MASK_CUT)
EDIT(s_mask_ok, (s_zls_fits(s), s_mask_cut(s), s->a.mask_bo = 1, s->a.mask_stencil = 4096))
EDIT(s_mask_noflag, (s_mask_ok(s), s->a.flags = 0))
EDIT(s_mask_stencil_only, (s_mask_cut(s), s->a.mask_stencil = 4096))
EDIT(s_mask_index, (s_mask_ok(s), s->a.mask_bo = 3))
EDIT(s_mask_read, (s_mask_ok(s), s->bos[0].flags = 0))
EDIT(s_mask_zls_bo, (s_mask_ok(s), s->a.mask_bo = 2))
EDIT(s_mask_high_bo, (s_mask_ok(s), s->raster[11].bo = 1))
EDIT(s_mask_align, (s_mask_ok(s), s->a.mask_stencil = 4104))
EDIT(s_mask_overlap, (s_mask_ok(s), s->a.mask_stencil = 4080))
EDIT(s_mask_room, (s_mask_ok(s), s->a.mask_stencil = (1u << 20) - 1008u))
EDIT(s_mask_last, (s_mask_ok(s), s->a.mask_stencil = (1u << 20) - 1024u))
EDIT(s_mask_window, (s_zls_fits(s), s_mask_cut(s), s->a.bo_count = 3,
                     s->bos[2] = (struct poulsback_submit_bo){7, POULSBACK_SUBMIT_BO_WRITE},
                     s->a.mask_bo = 3, s->a.mask_stencil = 4096))
EDIT(s_mask_no_high, (s_mask_ok(s), s->raster[11].bo = 0, s->raster[12].bo = 0))
/* A splittable job (docs/internals/kernel/engine.md, split scenes): depth planes with both bases on
 * BO 6 (listed WRITE) and a continuation background on BO 3. One that cuts its draw mask must
 * name its scratch: without one it is refused for capacity before publication. */
EDIT(s_split_ok, (s_zls_fits(s), s->bos[1].flags = POULSBACK_SUBMIT_BO_WRITE, s->raster[13].bo = 2,
                  s->a.bo_count = 3, s->bos[2] = (struct poulsback_submit_bo){3, 0},
                  s->a.continuation = 3 | 1U << 24))
EDIT(s_split_cut, (s_split_ok(s), s_mask_cut(s)))
EDIT(s_split_mask, (s_split_cut(s), s->a.mask_bo = 1, s->a.mask_stencil = 4096))
EDIT(s_split_mask_short, (s_split_mask(s), s->a.mask_stencil = (1u << 20) - 1008u))
EDIT(s_cut_cont_noplanes, (s_split_cut(s), s->raster[13].bo = 0))
EDIT(s_in_ok, s->a.in_syncobj = 1)
EDIT(s_in_empty, s->a.in_syncobj = 2)
EDIT(s_in_unknown, s->a.in_syncobj = 3)
EDIT(s_out_ok, s->a.out_syncobj = 2)
EDIT(s_out_unknown, s->a.out_syncobj = 3)
/* RASTER_ONLY: no TA table, PROCESSEMPTY in IPFMISC (raster[4]), ZLSCTL 0. */
EDIT(s_ro_ok,
     (s->a.flags = POULSBACK_SUBMIT_RASTER_ONLY, s->a.ta_reg_count = 0, s->raster[4].value = 0x100))
EDIT(s_ro_ta, (s_ro_ok(s), s->a.ta_reg_count = ARRAY_SIZE(ta_offsets)))
EDIT(s_ro_empty, (s_ro_ok(s), s->raster[4].value = 0xff))
EDIT(s_ro_zls, (s_zls_store_ok(s), s_ro_ok(s)))
EDIT(s_ro_store_read, (s_zls_store_base_read(s), s_ro_ok(s)))
EDIT(s_ro_store_ok, (s_ro_store_read(s), s->bos[1].flags = POULSBACK_SUBMIT_BO_WRITE))
EDIT(s_ro_query, (s_query_ok(s), s_ro_ok(s)))
EDIT(s_ro_cont, (s_cont_ok(s), s_ro_ok(s)))
EDIT(s_ro_bg, (s_bg_ok(s), s_ro_ok(s)))
EDIT(s_ro_samples, (s_ro_ok(s), s->a.flags |= POULSBACK_SUBMIT_TA_NO_TEXTURES))
EDIT(s_ro_max, (s_ro_ok(s), s->a.width = s->a.height = POULSBACK_SUBMIT_MAX_SIZE))
EDIT(s_ro_mask, (s_ro_ok(s), s->a.flags |= POULSBACK_SUBMIT_DRAW_MASK_CUT))

static const struct srow {
    const char *name;
    void (*edit)(struct sub *);
    int want;
} srows[] = {
    {"base", s_none, 0},
    {"abi", s_abi, -EINVAL},
    {"flags", s_flags, -EINVAL},
    {"TA samples no texture", s_no_textures, 0},
    {"raster-only", s_ro_ok, 0},
    {"raster-only with TA no textures", s_ro_samples, -EINVAL},
    {"raster-only with TA registers", s_ro_ta, -EINVAL},
    {"raster-only without PROCESSEMPTY", s_ro_empty, -EINVAL},
    {"raster-only with a ZLS store", s_ro_zls, -EINVAL},
    {"raster-only, a store base on a read-only BO", s_ro_store_read, -EINVAL},
    {"raster-only, a store base on a WRITE BO", s_ro_store_ok, 0},
    {"raster-only with a query", s_ro_query, -EINVAL},
    {"raster-only with a continuation", s_ro_cont, -EINVAL},
    {"raster-only with a background object", s_ro_bg, 0},
    {"raster-only 2048x2048", s_ro_max, 0},
    {"context 0", s_context0, -EINVAL},
    {"unknown context", s_context9, -ENOENT},
    {"width 0", s_width0, -EINVAL},
    {"width 2049", s_width_big, -EINVAL},
    {"height 0", s_height0, -EINVAL},
    {"height 2049", s_height_big, -EINVAL},
    {"2048x2048", s_max_size, 0},
    {"bo_count 0", s_bos0, -EINVAL},
    {"bo_count 129", s_bos_big, -EINVAL},
    {"unknown BO", s_bo_unknown, -ENOENT},
    {"BO flag", s_bo_flag, -EINVAL},
    {"BO listed twice", s_bo_twice, -EINVAL},
    {"BO listed twice, another between", s_bo_twice_apart, -EINVAL},
    {"BO read only", s_bo_read, 0},
    {"TA 8 registers", s_ta_many, -EINVAL},
    {"TA 6 registers", s_ta_short, -EINVAL},
    {"TA none", s_ta_none, -EINVAL},
    {"TA register twice", s_ta_twice, -EINVAL},
    {"TA unknown register", s_ta_unknown, -EINVAL},
    {"TE_PSG bit 24", s_ta_mask, -EINVAL},
    {"TE_PSG mask", s_ta_value_ok, 0},
    {"plain register with a BO", s_ta_plain_bo, -EINVAL},
    {"VA register without a BO", s_ta_va_nobo, -EINVAL},
    {"VA register with a value", s_ta_va_value, -EINVAL},
    {"VA register misaligned", s_ta_va_align, -EINVAL},
    {"register BO index", s_ta_bo_index, -EINVAL},
    {"register BO offset", s_ta_bo_offset, -EINVAL},
    {"BO offset without a BO", s_ta_offset_nobo, -EINVAL},
    {"raster 25 registers", s_raster_short, -EINVAL},
    {"raster 27 registers", s_raster_many, -EINVAL},
    {"3D_AA_MODE", s_raster_aa, -EINVAL},
    {"pixel event misaligned", s_raster_pixel_align, -EINVAL},
    {"pixel event data size", s_raster_pixel_size, -EINVAL},
    {"pixel event task word", s_raster_pixel_word, -EINVAL},
    {"ZLS base value without a BO", s_zls_nobo_value, -EINVAL},
    {"ZLS base fits", s_zls_fits, 0},
    {"ZLS base too small", s_zls_small, -EINVAL},
    {"ZLS store base without 0xcb0", s_zls_no_high, -EINVAL},
    {"ZLS base on another BO in 0xcb0's window", s_zls_split, 0},
    {"ZLS base on another BO outside 0xcb0's window", s_zls_split_window, -EINVAL},
    {"ZLS extent on another BO across 0xcb0's window", s_zls_split_extent, -EINVAL},
    {"ZLS store enabled, base unbound", s_zls_store_nobase, -EINVAL},
    {"ZLS STOREMASK alone, 0x488 unbound", s_zls_storemask_nobase, -EINVAL},
    {"ZLS LOADMASK alone, 0x484 unbound", s_zls_loadmask_nobase, -EINVAL},
    {"ZLS STOREMASK with 0xcb0 and 0x488", s_zls_storemask_ok, 0},
    {"ZLS store with 0xcb0 and its base", s_zls_store_ok, 0},
    {"ZLS store into a read-only BO", s_zls_store_read, -EINVAL},
    {"ZLS store base on a read-only BO, no store enabled", s_zls_store_base_read, -EINVAL},
    {"ZLS stencil store with 0xcb0 and its base", s_zls_sstore_ok, 0},
    {"ZLS stencil store into a read-only BO", s_zls_sstore_read, -EINVAL},
    {"0xcb0 alone", s_zls_high_only, 0},
    {"ZLS base outside 0xcb0's window", s_zls_window, -EINVAL},
    {"ZLS extent across 0xcb0's window", s_zls_extent, -EINVAL},
    {"BGOBJ value without a BO", s_bg_value_nobo, -EINVAL},
    {"BGOBJ outside PARAMETER", s_bg_class, -EINVAL},
    {"BGOBJ", s_bg_ok, 0},
    {"query", s_query_ok, 0},
    {"query without its BO", s_query_nobo, -EINVAL},
    {"query BO index", s_query_index, -EINVAL},
    {"query mask 0", s_query_mask0, -EINVAL},
    {"query mask 0x100", s_query_mask_big, -EINVAL},
    {"query offset misaligned", s_query_align, -EINVAL},
    {"query BO read only", s_query_read, -EINVAL},
    {"query past its BO", s_query_room, -EINVAL},
    {"query at its BO end", s_query_last, 0},
    {"query BO not write-back", s_query_wc, -EINVAL},
    {"query offset alone", s_query_offset_only, -EINVAL},
    {"shader code BO", s_code_read, 0},
    {"shader code BO listed WRITE", s_code_write, -EINVAL},
    {"query in a shader code BO", s_code_query, -EINVAL},
    {"continuation bits", s_cont_bits, -EINVAL},
    {"continuation TSP without a BO", s_cont_tsp_nobo, -EINVAL},
    {"continuation BO index", s_cont_index, -EINVAL},
    {"continuation outside PARAMETER", s_cont_class, -EINVAL},
    {"continuation", s_cont_ok, 0},
    {"draw mask cut, no scratch", s_mask_cut, 0},
    {"splittable job", s_split_ok, 0},
    {"splittable job cutting its draw mask, no scratch", s_split_cut, -ENOSPC},
    {"splittable job cutting its draw mask, with its scratch", s_split_mask, 0},
    {"splittable job cutting its draw mask, scratch too small", s_split_mask_short, -EINVAL},
    {"cut job with a continuation and no planes", s_cut_cont_noplanes, 0},
    {"mask scratch", s_mask_ok, 0},
    {"mask scratch without DRAW_MASK_CUT", s_mask_noflag, -EINVAL},
    {"mask stencil offset without a scratch", s_mask_stencil_only, -EINVAL},
    {"mask scratch BO index", s_mask_index, -EINVAL},
    {"mask scratch read only", s_mask_read, -EINVAL},
    {"mask scratch on a ZLS base's BO", s_mask_zls_bo, -EINVAL},
    {"mask scratch on 0xcb0's BO", s_mask_high_bo, -EINVAL},
    {"mask stencil plane misaligned", s_mask_align, -EINVAL},
    {"mask stencil plane over the depth plane", s_mask_overlap, -EINVAL},
    {"mask stencil plane past its BO", s_mask_room, -EINVAL},
    {"mask stencil plane at its BO end", s_mask_last, 0},
    {"mask scratch across 0xcb0's window", s_mask_window, -EINVAL},
    {"mask scratch without 0xcb0", s_mask_no_high, -EINVAL},
    {"raster-only with DRAW_MASK_CUT", s_ro_mask, -EINVAL},
    {"in-syncobj", s_in_ok, 0},
    {"in-syncobj without a fence", s_in_empty, -EINVAL},
    {"unknown in-syncobj", s_in_unknown, -ENOENT},
    {"out-syncobj", s_out_ok, 0},
    {"unknown out-syncobj", s_out_unknown, -ENOENT},
};

/* SUBMIT_2D: a 64x64 fill of a 256x128 ARGB surface in 2D BO 4. */
struct twod {
    struct poulsback_submit_2d a;
    struct poulsback_submit_bo bos[POULSBACK_2D_MAX_BOS + 1];
    struct poulsback_2d_surface surfaces[POULSBACK_2D_MAX_SURFACES + 1];
    struct poulsback_2d_op ops[POULSBACK_2D_MAX_OPS + 1];
};
static void twod_base(struct twod *t)
{
    memset(t, 0, sizeof(*t));
    t->a = (struct poulsback_submit_2d){
        .abi = POULSBACK_EXEC_ABI, .context = 1, .bo_count = 1, .surface_count = 1, .op_count = 1};
    t->bos[0].handle = 4;
    t->surfaces[0] = (struct poulsback_2d_surface){
        .bo = 0, .stride = 1024, .width = 256, .height = 128, .format = POULSBACK_2D_ARGB8888};
    t->ops[0] = (struct poulsback_2d_op){.kind = POULSBACK_2D_FILL,
                                         .rop = SGX535_2D_RASTER_COPY,
                                         .pixel = 7,
                                         .rect = {0, 0, 64, 64}};
}
static int twod_call(struct twod *t)
{
    t->a.bos = (uintptr_t)t->bos;
    t->a.surfaces = (uintptr_t)t->surfaces;
    t->a.ops = (uintptr_t)t->ops;
    return call(poulsback_submit_2d_ioctl, &t->a, t->a.out_syncobj);
}
#define EDIT2(name, body)                                                                          \
    static void name(struct twod *t)                                                               \
    {                                                                                              \
        body;                                                                                      \
    }
EDIT2(t_none, (void)t)
EDIT2(t_abi, t->a.abi = 0)
EDIT2(t_flags, t->a.flags = 1)
EDIT2(t_context0, t->a.context = 0)
EDIT2(t_context9, t->a.context = 9)
EDIT2(t_bos0, t->a.bo_count = 0)
EDIT2(t_bos_big, t->a.bo_count = POULSBACK_2D_MAX_BOS + 1)
EDIT2(t_surfaces0, t->a.surface_count = 0)
EDIT2(t_surfaces_big, t->a.surface_count = POULSBACK_2D_MAX_SURFACES + 1)
EDIT2(t_ops0, t->a.op_count = 0)
EDIT2(t_ops_big, t->a.op_count = POULSBACK_2D_MAX_OPS + 1)
EDIT2(t_reserved, t->a.reserved[3] = 1)
EDIT2(t_bo_flags, t->bos[0].flags = POULSBACK_SUBMIT_BO_WRITE)
EDIT2(t_bo_unknown, t->bos[0].handle = 0)
EDIT2(t_bo_class, t->bos[0].handle = 1)
EDIT2(t_bo_twice, (t->a.bo_count = 2, t->bos[1] = t->bos[0]))
EDIT2(t_surface_bo, t->surfaces[0].bo = 1)
EDIT2(t_surface_room, t->surfaces[0].height = 1025)
EDIT2(t_op_kind, t->ops[0].kind = 3)
EDIT2(t_op_dst, t->ops[0].dst = 1)
EDIT2(t_op_clip_unflagged, t->ops[0].clip.width = 1)
EDIT2(t_copy, (t->ops[0].kind = POULSBACK_2D_COPY, t->ops[0].pixel = 0, t->ops[0].src_x = 64))
EDIT2(t_copy_formats,
      (t->a.bo_count = 2, t->bos[1].handle = 5, t->a.surface_count = 2,
       t->surfaces[1] =
           (struct poulsback_2d_surface){
               .bo = 1, .stride = 128, .width = 32, .height = 32, .format = POULSBACK_2D_RGB565},
       t->ops[0].kind = POULSBACK_2D_COPY, t->ops[0].pixel = 0, t->ops[0].src = 1))
EDIT2(t_clipped_away, t->ops[0].rect.x = 4096)
EDIT2(t_in_unknown, t->a.in_syncobj = 3)
EDIT2(t_out_ok, t->a.out_syncobj = 1)

static const struct trow {
    const char *name;
    void (*edit)(struct twod *);
    int want;
} trows[] = {
    {"base", t_none, 0},
    {"abi", t_abi, -EINVAL},
    {"flags", t_flags, -EINVAL},
    {"context 0", t_context0, -EINVAL},
    {"unknown context", t_context9, -ENOENT},
    {"bo_count 0", t_bos0, -EINVAL},
    {"bo_count 17", t_bos_big, -EINVAL},
    {"surface_count 0", t_surfaces0, -EINVAL},
    {"surface_count 17", t_surfaces_big, -EINVAL},
    {"op_count 0", t_ops0, -EINVAL},
    {"op_count 257", t_ops_big, -EINVAL},
    {"reserved", t_reserved, -EINVAL},
    {"BO flags", t_bo_flags, -EINVAL},
    {"unknown BO", t_bo_unknown, -ENOENT},
    {"BO outside the 2D class", t_bo_class, -EINVAL},
    {"BO listed twice", t_bo_twice, -EINVAL},
    {"surface BO index", t_surface_bo, -EINVAL},
    {"surface past its BO", t_surface_room, -EINVAL},
    {"operation kind", t_op_kind, -EINVAL},
    {"operation surface", t_op_dst, -EINVAL},
    {"clip without its flag", t_op_clip_unflagged, -EINVAL},
    {"copy", t_copy, 0},
    {"copy between formats", t_copy_formats, -EOPNOTSUPP},
    {"clipped away", t_clipped_away, 0},
    {"unknown in-syncobj", t_in_unknown, -ENOENT},
    {"out-syncobj", t_out_ok, 0},
};

/* Device, engine, scene, copy, allocation, scheduler, dependency, lock and
 * reservation failures pass their errno through and unwind. The nth call of a
 * kind fails; a request that makes fewer succeeds. */
static void faults(void)
{
    struct mock_fault *f[] = {&mock_copy_fault, &mock_kv_fault,   &mock_job_init_fault,
                              &mock_dep_fault,  &mock_lock_fault, &mock_reserve_fault};
    const int error[] = {-EFAULT, -ENOMEM, -ENOMEM, -EINTR, -EDEADLK, -ENOMEM};
    struct sub s;
    struct twod t;
    for (unsigned k = 0; k < ARRAY_SIZE(f); k++)
        for (unsigned n = 1; n <= 4; n++) {
            int ret;
            *f[k] = (struct mock_fault){n, error[k]};
            sub_base(&s);
            s.a.in_syncobj = 1;
            ret = sub_call(&s);
            CHECK(ret == (f[k]->in ? 0 : error[k])); /* still set: no nth call */
            *f[k] = (struct mock_fault){n, error[k]};
            twod_base(&t);
            t.a.in_syncobj = 1;
            ret = twod_call(&t);
            CHECK(ret == (f[k]->in ? 0 : error[k])); /* still set: no nth call */
            *f[k] = (struct mock_fault){0, 0};
        }
    sub_base(&s);
    mock_unplugged = true;
    CHECK(sub_call(&s) == -ENODEV);
    mock_unplugged = false;
    engine_error = -EIO;
    CHECK(sub_call(&s) == -EIO);
    twod_base(&t);
    CHECK(twod_call(&t) == -EIO);
    engine_error = 0;
    /* A space a recovery held queues nothing: its job would only fail in run_job. */
    vm_lost = true;
    CHECK(sub_call(&s) == -EIO);
    CHECK(twod_call(&t) == -EIO);
    vm_lost = false;
    scene_error = -ENOSPC;
    CHECK(sub_call(&s) == -ENOSPC);
    CHECK(twod_call(&t) == 0); /* a 2D job takes no scene */
    scene_error = 0;
    s.a.ta_regs = 0;
    CHECK(call(poulsback_submit_ioctl, &s.a, s.a.out_syncobj) == -EFAULT);
    twod_base(&t);
    t.a.ops = 0;
    CHECK(call(poulsback_submit_2d_ioctl, &t.a, t.a.out_syncobj) == -EFAULT);
    /* a GPU without the core refuses every request alike and queues none */
    gpu.twod = false;
    CHECK(call(poulsback_submit_2d_ioctl, &t.a, t.a.out_syncobj) == -EOPNOTSUPP);
    twod_base(&t);
    CHECK(twod_call(&t) == -EOPNOTSUPP);
    gpu.twod = true;
}

/* A request with SGX545's registers: a TA and its raster, or ALONE a raster. */
static void sgx545_base(struct sub *s, bool alone)
{
    static const struct poulsback_submit_reg ta[] = {{.offset = 0x218, .value = 0x01400000},
                                                     {.offset = 0x23c, .value = 0xa2},
                                                     {.offset = 0x240, .value = 0x358637bd},
                                                     {.offset = 0x244, .value = 0x358637bd},
                                                     {.offset = 0x238, .bo = 1}},
                                             raster[] = {{.offset = 0x4bc},
                                                         {.offset = 0x414, .value = 0xf0100},
                                                         {.offset = 0x400, .value = 0x80},
                                                         {.offset = 0xa5c, .bo = 1},
                                                         {.offset = 0xa60, .value = 4},
                                                         {.offset = 0xa64, .value = 1},
                                                         {.offset = 0x41c},
                                                         {.offset = 0x420},
                                                         {.offset = 0x424},
                                                         {.offset = 0x480},
                                                         {.offset = 0xcb0},
                                                         {.offset = 0x484},
                                                         {.offset = 0x488},
                                                         {.offset = 0x48c},
                                                         {.offset = 0x490},
                                                         {.offset = 0x4b8},
                                                         {.offset = 0x4c4},
                                                         {.offset = 0x4dc}};
    sub_base(s);
    memcpy(s->ta, ta, sizeof(ta));
    memcpy(s->raster, raster, sizeof(raster));
    s->a.flags = alone ? POULSBACK_SUBMIT_RASTER_ONLY : 0;
    s->a.ta_reg_count = alone ? 0 : ARRAY_SIZE(ta);
    s->a.raster_reg_count = ARRAY_SIZE(raster);
    s->raster[0].value = alone ? 0x200 : 0x300;
}

/* The word that starts the raster (0x4bc) tells whether a TA ran, and the job's flag decides which of
 * the two passes. A job without a depth word can be split when it names a continuation, but not one
 * that cuts its draw mask, which such a job has no plane to keep in; and no job names a scratch for
 * the mask. */
static void sgx545_registers(void)
{
    static struct sub s;
    gpu = poulsback_sgx545;
    for (u32 i = 0; i < 4; i++) {
        const bool alone = i & 1, start = i & 2;
        sgx545_base(&s, alone);
        s.raster[0].value = start ? 0x300 : 0x200;
        CHECK(sub_call(&s) == (alone != start ? 0 : -EINVAL) && (alone == start || !pushed_splits));
    }
    sgx545_base(&s, false);
    s_query_ok(&s);
    CHECK(sub_call(&s) == 0);
    sgx545_base(&s, false);
    s_cont_ok(&s);
    s.a.continuation = 2 | 1U << 25; /* the object's one coordinate set */
    CHECK(!sub_call(&s) && pushed_splits && !pushed_planes);
    s_mask_cut(&s);
    CHECK(sub_call(&s) == -ENOSPC);
    s.a.mask_bo = 1;
    s.a.mask_stencil = 4096;
    CHECK(sub_call(&s) == -EINVAL);
    s.a.continuation = s.a.mask_bo = s.a.mask_stencil = 0;
    CHECK(!sub_call(&s) && !pushed_splits);
    gpu = poulsback_sgx535;
}

/* The SGX545's depth word with its planes: 64x64 pixels want 16 KiB of depth and 4 KiB of stencil.
 * The planes lie in BO 1, or the last bound one in SMALL, a page of it from the offset AT. Each job
 * names a continuation: it can be split with a plane that has both its bases, or without any depth
 * word, and may cut its draw mask when the depth plane is there to keep it. */
static void sgx545_planes(void)
{
    enum { ROWS = 8, LOADS = 0x106002, STORES = 0x160004, GIVEN = 0x100000 };
    static const struct {
        const char *name;
        u32 word, bound, small, at; /* bound: 0x484-0x490 as bits 0-3 */
        int ret;
        u32 planes;
        bool nostore, read_only;
    } rows[] = {
        {"no word, no plane", 0, 0, 0, 0, 0, 0, true, false},
        {"loads and stores", LOADS | STORES | ROWS, 0xf, 0, 0, 0, 3, false, false},
        {"depth alone", 0x144006 | ROWS, 0x3, 0, 0, 0, 1, false, false},
        {"nothing loaded or stored", GIVEN | ROWS, 0xf, 0, 0, 0, 3, true, false},
        {"the draw mask with the depth", 0x1cc006 | ROWS, 0x3, 0, 0, 0, 1, false, false},
        {"tiled planes", LOADS | STORES | 0x11000 | ROWS, 0xf, 0, 0, 0, 3, false, false},
        {"no word, every base", 0, 0xf, 0, 0, 0, 0, true, false},
        {"a word that gives no planes", 0x66006 | ROWS, 0xf, 0, 0, 0, 0, false, false},
        {"rows shorter than the frame", LOADS | STORES, 0xf, 0, 0, 0, 0, false, false},
        {"a word without a base", GIVEN | ROWS, 0, 0, 0, 0, 0, true, false},
        {"stores, no base to load", STORES | ROWS, 0xa, 0, 0, 0, 0, false, false},
        {"loads, no base to store", LOADS | ROWS, 0x5, 0, 0, 0, 0, true, false},
        {"a stencil load, no base to store it", 0x146006 | ROWS, 0x7, 0, 0, 0, 0, false, false},
        {"a depth load without its base", 0x104002 | ROWS, 0x2, 0, 0, -EINVAL, 0, false, false},
        {"a depth store without its base", 0x140004 | ROWS, 0x1, 0, 0, -EINVAL, 0, false, false},
        {"a stencil load without its base", 0x102000 | ROWS, 0xb, 0, 0, -EINVAL, 0, false, false},
        {"a stencil store without its base", 0x120000 | ROWS, 0x7, 0, 0, -EINVAL, 0, false, false},
        {"a mask store without its base", 0x180000 | ROWS, 0x1, 0, 0, -EINVAL, 0, false, false},
        {"a stencil of exactly its size", STORES | ROWS, 0xf, 6, 0, 0, 3, false, false},
        {"a stencil 16 bytes too small", STORES | ROWS, 0xf, 6, 16, -EINVAL, 0, false, false},
        {"a depth of a stencil's size", 0x140004 | ROWS, 0x3, 6, 0, -EINVAL, 0, false, false},
        {"a stencil in another window", STORES | ROWS, 0xf, 7, PAGE_SIZE, -EINVAL, 0, false, false},
        {"longer rows than the plane", STORES | 0xff8, 0xf, 6, 0, -EINVAL, 0, false, false},
        {"another format", STORES | ROWS | 0x200000, 0xf, 0, 0, -EINVAL, 0, false, false},
        {"a store into a BO that is read", STORES | ROWS, 0xf, 6, 0, -EINVAL, 0, false, true},
        {"the SGX535's word", 0x004500d0, 0xf, 0, 0, -EINVAL, 0, false, false},
    };
    gpu = poulsback_sgx545;
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        static struct sub s;
        const bool splits = rows[i].planes || (!rows[i].word && !rows[i].bound);
        unsigned b, last = 0;
        int ret;
        sgx545_base(&s, false);
        s.a.bo_count = 3;
        s.bos[1] = (struct poulsback_submit_bo){rows[i].small ? rows[i].small : 6,
                                                rows[i].read_only ? 0 : POULSBACK_SUBMIT_BO_WRITE};
        s.bos[2] = (struct poulsback_submit_bo){3, 0};
        s.a.continuation = 3 | 1U << 25;
        s.raster[9].value = rows[i].word;
        s.raster[10].bo = rows[i].bound ? 1 : 0;
        for (b = 0; b < 4; b++) {
            if (!(rows[i].bound >> b & 1))
                continue;
            s.raster[11 + b].bo = 1;
            s.raster[11 + b].bo_offset = (b + 1) << 16;
            s.raster[11 + b].value = b < 2 ? 0 : 0x80000000U;
            last = 11 + b;
        }
        if (rows[i].small) {
            s.raster[last].bo = 2;
            s.raster[last].bo_offset = rows[i].at;
        }
        pushed_planes = ~0U;
        pushed_nostore = !rows[i].nostore;
        ret = sub_call(&s);
        if (ret != rows[i].ret || (!ret && pushed_planes != rows[i].planes))
            fprintf(stderr, "SGX545 planes, %s: %d (%d), planes %u (%u)\n", rows[i].name, ret,
                    rows[i].ret, pushed_planes, rows[i].planes);
        CHECK(ret == rows[i].ret);
        CHECK(ret || (pushed_planes == rows[i].planes && pushed_nostore == rows[i].nostore &&
                      pushed_splits == splits));
        if (ret)
            continue;
        s_mask_cut(&s);
        CHECK(sub_call(&s) == (splits && !(rows[i].planes & 1) ? -ENOSPC : 0));
        if (!rows[i].planes || rows[i].small)
            continue;
        s.a.width = 96; /* wider than its rows, which are as long as the frame is high */
        CHECK(!sub_call(&s) && !pushed_planes && !pushed_splits);
    }
    gpu = poulsback_sgx535;
}

/* Only a job with a TA gives its space the free list's links; without the memory for them it is
 * refused with nothing queued. */
static void space_links(void)
{
    static struct sub s;
    unsigned asked = links_asked;
    sub_base(&s);
    s.a.flags = POULSBACK_SUBMIT_RASTER_ONLY;
    s.a.ta_reg_count = 0;
    s.raster[4].value = 0x100;
    CHECK(!sub_call(&s) && links_asked == asked);
    sub_base(&s);
    CHECK(!sub_call(&s) && links_asked == asked + 1U);
    links_error = -ENOMEM;
    CHECK(sub_call(&s) == -ENOMEM && links_asked == asked + 2U);
    links_error = 0;
}

/* ENOSPC only for a SUBMIT cut job without a scratch that names a continuation. */
static bool allowed(int ret, const struct sub *s)
{
    return ret == 0 || ret == -EINVAL || ret == -ENOENT || ret == -EOPNOTSUPP ||
           (ret == -ENOSPC && s && (s->a.flags & POULSBACK_SUBMIT_DRAW_MASK_CUT) && !s->a.mask_bo &&
            s->a.continuation);
}

/* Random edits from the rows, then random values in random fields. */
static void fuzz(unsigned rounds)
{
    unsigned accepted = 0;
    for (unsigned r = 0; r < rounds; r++) {
        struct sub s;
        struct twod t;
        int ret;
        sub_base(&s);
        for (unsigned k = rand() % 4; k; k--)
            srows[rand() % ARRAY_SIZE(srows)].edit(&s);
        if (rand() % 2) {
            u32 *w = (u32 *)&s.a;
            if (rand() % 2)
                w = (u32 *)(rand() % 2 ? (void *)s.ta : (void *)s.raster) + rand() % 64;
            else
                w += rand() % 8; /* abi .. raster_reg_count */
            *w = rand() % 3 ? (u32)rand() % 70 : (u32)rand();
        }
        ret = sub_call(&s);
        CHECK(allowed(ret, &s));
        accepted += !ret;
        twod_base(&t);
        for (unsigned k = rand() % 4; k; k--)
            trows[rand() % ARRAY_SIZE(trows)].edit(&t);
        if (rand() % 2) {
            u32 *w = rand() % 2 ? (u32 *)t.ops + rand() % (sizeof(t.ops[0]) / 4)
                                : (u32 *)t.surfaces + rand() % (sizeof(t.surfaces[0]) / 4);
            *w = rand() % 3 ? (u32)rand() % 300 : (u32)rand();
        }
        ret = twod_call(&t);
        CHECK(allowed(ret, NULL));
        accepted += !ret;
    }
    CHECK(accepted > rounds / 10 && accepted < 2 * rounds - rounds / 10);
}

/* A job's planes: its ZLSCTL store format's, with or without store bits (NOSTORE: none),
 * F32Z's stencil only with ENABLE in 0x490 (S490), each only with both of its bases bound
 * (depth 0x484 and 0x488, stencil 0x48c and 0x490), on 16x16 with 0xcb0 on BO 6. */
static void planes(void)
{
    static const struct {
        const char *name;
        u32 zlsctl, bound, s490, want; /* bound: 0x484-0x490 as bits 0-3 */
        bool nostore;
    } rows[] = {
        {"D24S8, all four bases", 0x004500d0, 0xf, 0, 3, false},
        {"D24S8, 0x484 unbound", 0x004500d0, 0xe, 0, 0, false},
        {"D24S8, stencil load base unbound", 0x004500d0, 0xb, 0, 0, false},
        {"D24S8 without a store bit, all four bases", 0x00050000, 0xf, 0, 3, true},
        {"D24S8 without a store bit, 0x488 unbound", 0x00050000, 0xd, 0, 0, true},
        {"F32Z, depth bases only", 0x00000010, 0x3, 0, 1, false},
        {"F32Z, 0x484 unbound", 0x00000010, 0xe, 0, 0, false},
        {"F32Z SSTOREEN, all four bases, ENABLE", 0x00000090, 0xf, 0x80000000U, 3, false},
        {"F32Z SSTOREEN, all four bases, no ENABLE", 0x00000090, 0xf, 0, 1, false},
        {"F32Z, all four bases, ENABLE", 0x00000010, 0xf, 0x80000000U, 3, false},
        {"F32Z SSTOREEN, 0x48c unbound", 0x00000090, 0xb, 0x80000000U, 0, false},
        {"D16, stencil bases and 0x488", 0x00080010, 0xe, 0, 0, false},
        {"D16, depth bases only", 0x00080010, 0x3, 0, 1, false},
        {"no store bit, all four bases", 0x00000000, 0xf, 0, 1, true},
        {"SSTOREEN alone stores, all four bases", 0x00000080, 0xf, 0, 1, false},
        {"STOREMASK alone stores, all four bases", 0x00400000, 0xf, 0, 1, false},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        struct sub s;
        int ret;
        sub_base(&s);
        s_zls_fits(&s);
        s.bos[1].flags = POULSBACK_SUBMIT_BO_WRITE;
        s.raster[10].value = rows[i].zlsctl;
        for (unsigned b = 0; b < 4; b++)
            s.raster[12 + b].bo = rows[i].bound >> b & 1 ? 2 : 0;
        if (rows[i].bound & 8) /* ENABLE on a bound stencil store base */
            s.raster[15].value = rows[i].s490;
        pushed_planes = ~0U;
        pushed_nostore = !rows[i].nostore;
        ret = sub_call(&s);
        if (ret || pushed_planes != rows[i].want || pushed_nostore != rows[i].nostore)
            fprintf(stderr, "SUBMIT planes %s: %d, planes %u, want %u\n", rows[i].name, ret,
                    pushed_planes, rows[i].want);
        CHECK(!ret && pushed_planes == rows[i].want && pushed_nostore == rows[i].nostore);
    }
}

/* A BO listed WRITE is refused in every code window, to the last page, and accepted beside them. */
static void code_window_writes(void)
{
    const u64 start = POULSBACK_VM_CODE_VA,
              end = start + (u64)POULSBACK_VM_CODE_WINDOWS * POULSBACK_VM_CODE_BANK;
    const struct {
        u64 va;
        int want;
    } rows[] = {{start - PAGE_SIZE, 0},
                {start, -EINVAL},
                {start + POULSBACK_VM_CODE_BANK, -EINVAL},
                {end - PAGE_SIZE, -EINVAL},
                {end, 0}};
    const u64 kept = bo_va[CODE_BO - 91];
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        struct sub s;
        sub_base(&s);
        s_code_write(&s);
        bo_va[CODE_BO - 91] = rows[i].va;
        CHECK(sub_call(&s) == rows[i].want);
    }
    bo_va[CODE_BO - 91] = kept;
}

/* The depth and stencil bases in the last 256 MiB, where SGX545 has its depth buffers: a plane may
 * end with the space, but not reach past it, where the sum's upper bits are 0 again. */
static void depth_at_the_top(void)
{
    const struct {
        u64 va;
        u32 height;
        int want;
    } rows[] = {{0xf0000000ULL, 64, 0},
                {0xffffe000ULL, 64, 0},
                {0xfffff000ULL, 32, 0},
                {0xfffff000ULL, 64, -EINVAL},
                {0x100000000ULL, 32, -EINVAL}};
    const u64 kept = bo_va[7];
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        struct sub s;
        int ret;
        sub_base(&s);
        s_zls_extent(&s);
        s.a.height = rows[i].height;
        bo_va[7] = rows[i].va;
        ret = sub_call(&s);
        if (ret != rows[i].want)
            fprintf(stderr, "SUBMIT depth row %u: %d, want %d\n", i, ret, rows[i].want);
        CHECK(ret == rows[i].want);
    }
    bo_va[7] = kept;
}

/* Write flags on BOs >= 64 still mark DMA_RESV_USAGE_WRITE (bitmap, not u64 shift). */
static void many_bos_writes(void)
{
    struct sub s;
    sub_base(&s);
    s.a.bo_count = POULSBACK_SUBMIT_MAX_BOS;
    s.bos[0] = (struct poulsback_submit_bo){1, POULSBACK_SUBMIT_BO_WRITE};
    for (unsigned i = 1; i < POULSBACK_SUBMIT_MAX_BOS - 1u; i++)
        s.bos[i] = (struct poulsback_submit_bo){100u + i - 1u, 0};
    s.bos[POULSBACK_SUBMIT_MAX_BOS - 1u] = (struct poulsback_submit_bo){
        100u + POULSBACK_SUBMIT_MAX_BOS - 2u, POULSBACK_SUBMIT_BO_WRITE};
    CHECK(!sub_call(&s));
    CHECK(objs[1]._resv.last_usage == DMA_RESV_USAGE_WRITE);
    CHECK(objs[9u + 63u]._resv.last_usage == DMA_RESV_USAGE_READ);
    CHECK(objs[9u + POULSBACK_SUBMIT_MAX_BOS - 2u]._resv.last_usage == DMA_RESV_USAGE_WRITE);
}

/* Implicit sync of a shared BO (zero-copy video): BO 6 carries a fence another
 * engine left, as MSVDX leaves its decode's WRITE fence on an exported surface.
 * A job reading BO 6 waits for a WRITE fence and adds its own as READ; a job
 * writing it waits for any fence; a read does not wait for a read; a job not
 * listing it waits for nothing. */
static unsigned zsync_waits(struct dma_fence *held, enum dma_resv_usage usage, bool list, u32 flags,
                            const struct dma_fence **first)
{
    struct sub s;
    objs[6]._resv.held[0] = held;
    objs[6]._resv.held_usage[0] = usage;
    objs[6]._resv.held_count = 1;
    mock_wait_count = 0;
    mock_waits[0] = NULL;
    sub_base(&s);
    if (list)
        s.a.bo_count = 2, s.bos[1] = (struct poulsback_submit_bo){6, flags};
    CHECK(!sub_call(&s));
    objs[6]._resv.held_count = 0;
    *first = mock_waits[0];
    return mock_wait_count;
}
static void zsync(void)
{
    struct dma_fence *decode = mock_fence(), *sample = mock_fence();
    const struct dma_fence *first;
    CHECK(zsync_waits(decode, DMA_RESV_USAGE_WRITE, true, 0, &first) == 1 && first == decode);
    CHECK(objs[6]._resv.last_usage == DMA_RESV_USAGE_READ);
    CHECK(zsync_waits(sample, DMA_RESV_USAGE_READ, true, POULSBACK_SUBMIT_BO_WRITE, &first) == 1 &&
          first == sample);
    CHECK(objs[6]._resv.last_usage == DMA_RESV_USAGE_WRITE);
    CHECK(zsync_waits(sample, DMA_RESV_USAGE_READ, true, 0, &first) == 0);
    CHECK(zsync_waits(decode, DMA_RESV_USAGE_WRITE, false, 0, &first) == 0);
    dma_fence_put(decode);
    dma_fence_put(sample);
}

/* Which fences a job's list takes, for a 3D job with BO 1 and for a 2D job with its target, BO 4:
 * not a signalled one and none of the job's own entity, by both of its contexts, but one of any
 * other entity, the context's other one included. A skipped fence does not end the walk, the list
 * takes a reference of its own, and a failed add queues nothing. */
static void resv_waits(void)
{
    static const struct {
        u64 context;
        bool signaled, waits3d, waits2d;
    } rows[] = {
        {ENTITY_3D, false, false, true},      {ENTITY_3D + 1U, false, false, true},
        {ENTITY_3D + 2U, false, true, true},  {ENTITY_3D - 1U, false, true, true},
        {ENTITY_2D, false, true, false},      {ENTITY_2D + 1U, false, true, false},
        {ENTITY_2D + 2U, false, true, true},  {ENTITY_2D - 1U, false, true, true},
        {ENTITY_3D + 2U, true, false, false}, {ENTITY_3D + 1U, true, false, false},
    };
    struct dma_fence *fence = mock_fence(), *other = mock_fence();
    other->context = 30;
    /* alone, then before and behind a fence that every job waits for */
    for (unsigned i = 0; i < 3 * ARRAY_SIZE(rows); i++)
        for (unsigned twod = 0; twod < 2; twod++) {
            struct dma_resv *resv = &objs[twod ? 4 : 1]._resv;
            unsigned row = i / 3, place = i % 3;
            bool waits = twod ? rows[row].waits2d : rows[row].waits3d;
            struct sub s;
            struct twod t;
            fence->context = rows[row].context;
            fence->signaled = rows[row].signaled;
            resv->held[place == 2] = fence;
            resv->held[place != 2] = other;
            resv->held_usage[0] = resv->held_usage[1] = DMA_RESV_USAGE_WRITE;
            resv->held_count = place ? 2 : 1;
            mock_wait_count = 0;
            sub_base(&s);
            twod_base(&t);
            CHECK(!(twod ? twod_call(&t) : sub_call(&s)));
            CHECK(mock_wait_count == (unsigned)waits + (place != 0));
            CHECK(!waits || mock_waits[place == 2] == fence);
            CHECK(!place || mock_waits[place == 1 && waits] == other);
            CHECK(fence->ref.refcount == 1 && other->ref.refcount == 1);
            mock_dep_fault = (struct mock_fault){1, -EINTR};
            CHECK((twod ? twod_call(&t) : sub_call(&s)) == (waits || place ? -EINTR : 0));
            mock_dep_fault = (struct mock_fault){0, 0};
            CHECK(fence->ref.refcount == 1 && other->ref.refcount == 1);
            resv->held_count = 0;
        }
    dma_fence_put(fence);
    dma_fence_put(other);
}

/* The job's packet list as the microkernel reads it: AT is the word where the next quad half starts. */
struct quad_reader {
    const u32 *words;
    u32 at, end;
};
static void quad_ext(struct quad_reader *r, u32 op, u32 offset, u32 w1, u32 w2)
{
    if (r->at < r->end && (r->at & 2U) && r->words[r->at] == POULSBACK_MK_PKT_NOP)
        r->at += 2U;
    CHECK(r->at + 4U <= r->end && !(r->at & 3U) &&
          r->words[r->at] == POULSBACK_MK_PKT_EXT(op, offset) && r->words[r->at + 1U] == w1 &&
          r->words[r->at + 2U] == w2);
    r->at += 4U;
}
/* Returns the index of the value's word. */
static u32 quad_write(struct quad_reader *r, u32 offset, u32 value)
{
    CHECK(r->at + 2U <= r->end && r->words[r->at] == offset >> 2 && r->words[r->at + 1U] == value);
    r->at += 2U;
    return r->at - 1U;
}
static void quad_actions(struct quad_reader *r, const struct sgx535_engine121_action *a, u32 count)
{
    for (u32 i = 0; i < count; i++) {
        if (a[i].kind == SGX535_ENGINE121_WRITE && a[i].offset == REG_USE_CACHE) {
            /* never a bare write; the SGX545's list names no readback */
            quad_ext(r, POULSBACK_MK_PKT_OP_USE_INV, REG_USE_CACHE, 1U, 0U);
            if (gpu.twod)
                CHECK(i + 1U < count && a[i + 1U].kind == SGX535_ENGINE121_READBACK &&
                      a[i + 1U].offset == REG_USE_CACHE);
            i += gpu.twod;
        } else if (a[i].kind == SGX535_ENGINE121_WRITE) {
            quad_write(r, a[i].offset, a[i].value);
        } else if (a[i].kind == SGX535_ENGINE121_READBACK) {
            quad_ext(r, POULSBACK_MK_PKT_OP_READ, a[i].offset, 0U, 0U);
        } else {
            CHECK(a[i].kind == SGX535_ENGINE121_WAIT_SET ||
                  a[i].kind == SGX535_ENGINE121_WAIT_CLEAR);
            quad_ext(r, POULSBACK_MK_PKT_OP_WAIT_EQ, a[i].offset, a[i].mask,
                     a[i].kind == SGX535_ENGINE121_WAIT_SET ? a[i].mask : 0U);
        }
    }
}
static void quad_end(struct quad_reader *r)
{
    if (r->at < r->end && r->words[r->at] == POULSBACK_MK_PKT_NOP)
        r->at += 2U;
    CHECK(r->at == r->end);
}

/* SUBMIT packs the whole TA and raster program for the microkernel, or nothing without it. */
static bool mk_pack_wanted, mk_pack_checked;
static struct {
    u32 ta_regs, raster_regs; /* that the request sets */
    u32 ta3d, base, host;     /* EVENT_PDS_ENABLE for a TA and after it, HOST_ENABLE */
} mk_pack_want;
static bool mk_pack_hook(struct drm_sched_job *base)
{
    const struct poulsback_job *j = container_of(base, struct poulsback_job, base);
    if (mk_pack_wanted) {
        struct quad_reader r = {.words = &j->mk_quads->w0, .end = j->mk_ta_quads * 4U};
        CHECK(j->mk_quads != NULL && j->ta_count > mk_pack_want.ta_regs &&
              j->raster_count > j->raster_client && j->raster_client == mk_pack_want.raster_regs);
        /* Phase 1: the TA program, with the invalidate and the TA_FINISHED arm before its kick. */
        quad_actions(&r, j->ta, j->ta_count - 1U);
        quad_ext(&r, POULSBACK_MK_PKT_OP_USE_INV, REG_USE_CACHE, 1U, 0U);
        quad_write(&r, POULSBACK_MK_REG_EVENT_PDS_ENABLE, mk_pack_want.ta3d);
        quad_actions(&r, &j->ta[j->ta_count - 1U], 1U);
        quad_end(&r);
        /* Phase 2: the TA's end, the raster program, the steady event routing. */
        r.end += j->mk_r3d_quads * 4U;
        quad_write(&r, REG_HOST_CLEAR, EV_TA_FINISHED);
        quad_write(&r, REG_TE_TPCCONTROL, TPC_FLUSH);
        quad_ext(&r, POULSBACK_MK_PKT_OP_WAIT_EQ, REG_EVENT_STATUS, EV_TPC_FLUSH, EV_TPC_FLUSH);
        quad_write(&r, REG_HOST_CLEAR, EV_TPC_FLUSH);
        CHECK(quad_write(&r, REG_DPM_CONTEXT_ID, 0U) == j->mk_dpm_word_idx);
        if (gpu.twod) {
            quad_write(&r, REG_SOFT_RESET, SOFT_RESET_ISP_TSP);
            quad_write(&r, REG_SOFT_RESET, 0U);
        }
        if (j->query)
            quad_write(&r, REG_ISP_VISTEST_CTRL, 0xffU);
        quad_actions(&r, j->raster, j->raster_count);
        quad_write(&r, POULSBACK_MK_REG_EVENT_PDS_ENABLE, mk_pack_want.base);
        quad_write(&r, REG_HOST_ENABLE, mk_pack_want.host);
        quad_end(&r);
    } else {
        CHECK(j->mk_quads == NULL && j->mk_ta_quads == 0U && j->mk_r3d_quads == 0U);
    }
    mk_pack_checked = true;
    return job_holds_context(base);
}

static void mk_pack(void)
{
    const struct poulsback_mk_image sgx545_image = {.events = 0x00040001U, .host = 0x0200700eU};
    static struct sub s;

    mock_push_ready = mk_pack_hook;
    mk_pack_want.ta_regs = ARRAY_SIZE(ta_offsets);
    mk_pack_want.raster_regs = ARRAY_SIZE(raster_offsets);
    mk_pack_want.ta3d = POULSBACK_MK_PDS_ENABLE_TA3D;
    mk_pack_want.base = POULSBACK_MK_PDS_ENABLE_BASE;
    mk_pack_want.host = ENGINE_HOST_ENABLE_MK;
    /* with the microkernel, without a query and with one; then without the microkernel */
    for (unsigned i = 0; i < 3; i++) {
        mock_mk_enabled = mk_pack_wanted = i < 2;
        mk_pack_checked = false;
        sub_base(&s);
        if (i == 1)
            s_query_ok(&s);
        CHECK(!sub_call(&s) && mk_pack_checked);
    }
    /* the SGX545's largest job, then with a query, then without the microkernel */
    gpu = poulsback_sgx545;
    gpu.microkernel = &sgx545_image;
    mk_pack_want.ta_regs = 5;
    mk_pack_want.raster_regs = 18;
    mk_pack_want.ta3d = 0x00042001U;
    mk_pack_want.base = 0x00040001U;
    mk_pack_want.host = 0x0200700eU;
    for (unsigned i = 0; i < 3; i++) {
        static const u32 quads[] = {56, 57, 0};
        mock_mk_enabled = mk_pack_wanted = i < 2;
        mk_pack_checked = false;
        sgx545_base(&s, false);
        if (i == 1)
            s_query_ok(&s);
        CHECK(!sub_call(&s) && mk_pack_checked && pushed_quads == quads[i]);
    }
    gpu = poulsback_sgx535;
    mock_mk_enabled = true;
    mock_push_ready = job_holds_context;
}

/* The job keeps DRAW_MASK_CUT and its scratch's two ZLS base values (low 28 address bits). */
static void mask_scratch(void)
{
    struct sub s;
    sub_base(&s);
    s_mask_ok(&s);
    CHECK(!sub_call(&s) && pushed_mask_cut && pushed_mask &&
          pushed_mask_depth == ((u32)bo_va[1] & 0x0fffffffU) &&
          pushed_mask_stencil == ((u32)(bo_va[1] + 4096u) & 0x0fffffffU));
    sub_base(&s);
    s_mask_cut(&s);
    CHECK(!sub_call(&s) && pushed_mask_cut && !pushed_mask && !pushed_mask_depth);
    sub_base(&s);
    CHECK(!sub_call(&s) && !pushed_mask_cut && !pushed_mask);
    /* Every admitted splittable job that cuts its mask owns its scratch; the uncut one has none.
     * The refused one queues nothing and returns its references (call's ledger). */
    sub_base(&s);
    s_split_mask(&s);
    pushed_planes = 0;
    CHECK(!sub_call(&s) && pushed_planes && pushed_mask_cut && pushed_mask);
    sub_base(&s);
    s_split_ok(&s);
    pushed_planes = 0;
    CHECK(!sub_call(&s) && pushed_planes && !pushed_mask_cut && !pushed_mask);
    sub_base(&s);
    s_split_cut(&s);
    CHECK(sub_call(&s) == -ENOSPC);
}

/* A raster-only job: no TA program, no MK quads and no raster program, only the client's raster
 * writes; a TA -> 3D job's raster frees its pages and reads the region array its TA fills. */
static void raster_only(void)
{
    struct sub s;
    sub_base(&s);
    s_ro_ok(&s);
    CHECK(!sub_call(&s) && pushed_ro && !pushed_samples && !pushed_ta && !pushed_quads &&
          pushed_client == s.a.raster_reg_count && !pushed_tail);
    sub_base(&s);
    CHECK(!sub_call(&s) && !pushed_ro && pushed_ta && pushed_samples &&
          pushed_client == s.a.raster_reg_count && pushed_tail == SGX535_ENGINE121_RASTER_ACTIONS &&
          pushed_dealloc == 3 && pushed_rgn == pushed_te_rgn);
    sub_base(&s);
    s_no_textures(&s);
    CHECK(!sub_call(&s) && !pushed_ro && !pushed_samples);
}

/* A job waits for its in-syncobj's fence and for no other explicit one; one without an in-syncobj
 * for none. */
static void explicit_dependency(void)
{
    struct sub s;
    struct twod t;
    for (unsigned in = 0; in < 2; in++) {
        const struct dma_fence *want = in ? mock_syncobjs[1].fence : NULL;
        pushed_dependencies = ~0U;
        sub_base(&s);
        s.a.in_syncobj = in;
        CHECK(!sub_call(&s) && pushed_dependencies == in && pushed_dependency == want);
        pushed_dependencies = ~0U;
        twod_base(&t);
        t.a.in_syncobj = in;
        CHECK(!twod_call(&t) && pushed_dependencies == in && pushed_dependency == want);
    }
}

/* A 2D job writes its operations' targets and reads their sources, whatever the request says. */
static void twod_usage(void)
{
    struct twod t;
    objs[4]._resv.last_usage = objs[5]._resv.last_usage = DMA_RESV_USAGE_KERNEL;
    twod_base(&t);
    t_copy_formats(&t);
    t.surfaces[1].format = t.surfaces[0].format;
    CHECK(!twod_call(&t) && objs[4]._resv.last_usage == DMA_RESV_USAGE_WRITE &&
          objs[5]._resv.last_usage == DMA_RESV_USAGE_READ);
}

/* A request listing a BO twice is refused at the reservation lock, SUBMIT and SUBMIT_2D. */
static void twice_at_lock(void)
{
    struct sub s;
    struct twod t;
    unsigned already = mock_lock_already;
    sub_base(&s);
    s_bo_twice_apart(&s);
    CHECK(sub_call(&s) == -EINVAL && mock_lock_already == already + 1);
    twod_base(&t);
    t_bo_twice(&t);
    CHECK(twod_call(&t) == -EINVAL && mock_lock_already == already + 2);
}

/* SUBMIT accounts its four phases (here each one clock read after the last) and the BOs
 * it listed; SUBMIT_2D its call. Each records its job's push under the next serial. */
static void accounting(void)
{
    struct sub s;
    struct twod t;
    u32 serial;
    sub_base(&s);
    s_zls_fits(&s);
    CHECK(s.a.bo_count > 1 && !sub_call(&s) && !accounted_2d && accounted_bos == s.a.bo_count);
    for (unsigned i = 0; i < POULSBACK_SUBMIT_PHASES; i++)
        CHECK(accounted_ns[i] == MOCK_CLOCK_STEP);
    CHECK(transition_kind == POULSBACK_TRANSITION_SUBMIT3D && transition_aux == MOCK_FILE_ID &&
          transition_job);
    serial = transition_job;
    twod_base(&t);
    CHECK(!twod_call(&t) && accounted_2d);
    CHECK(transition_kind == POULSBACK_TRANSITION_SUBMIT2D && transition_job == serial + 1U);
}

int main(void)
{
    struct ledger start;
    gpu = poulsback_sgx535;
    setup();
    start = ledger();
    many_bos_writes();
    code_window_writes();
    depth_at_the_top();
    zsync();
    resv_waits();
    explicit_dependency();
    twod_usage();
    mk_pack();
    accounting();
    twice_at_lock();
    sgx545_registers();
    sgx545_planes();
    space_links();
    for (unsigned i = 0; i < ARRAY_SIZE(srows); i++) {
        struct sub s;
        int ret;
        sub_base(&s);
        srows[i].edit(&s);
        ret = sub_call(&s);
        if (ret != srows[i].want)
            fprintf(stderr, "SUBMIT %s: %d, want %d\n", srows[i].name, ret, srows[i].want);
        CHECK(ret == srows[i].want);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(trows); i++) {
        struct twod t;
        int ret;
        twod_base(&t);
        trows[i].edit(&t);
        ret = twod_call(&t);
        if (ret != trows[i].want)
            fprintf(stderr, "SUBMIT_2D %s: %d, want %d\n", trows[i].name, ret, trows[i].want);
        CHECK(ret == trows[i].want);
    }
    planes();
    mask_scratch();
    raster_only();
    faults();
    srand(1);
    fuzz(20000);
    CHECK(same(start, ledger()));
    printf("submit: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
