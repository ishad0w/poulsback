// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A file's execution contexts (kernel/engine/poulsback_context.c) on CPU
 * stand-ins (context-mocks/, vm-mocks/): a submission holds the context it
 * looked up, so CONTEXT_DESTROY (or the file's close) during the submission
 * leaves its entities and push lock usable until the submission drops it, and
 * the last user puts the scene reference. A pushed job holds the entities:
 * CONTEXT_DESTROY or the close right after a push destroys them only at the
 * last job's release (free_job), and the memory and the module reference go
 * one RCU grace later. Failed creates unwind. The queue counts cover every
 * context of the file. CPU evidence only; arm/push ordering under the lock and
 * the scheduler's passes are not modelled here. */
#include "../../kernel/engine/poulsback_context.c"

#include <stdio.h>

static unsigned checks, failures;
static struct dma_fence *finish_during_allocation;
static void snapshot_allocation_completion(void)
{
    dma_fence_set_error(finish_during_allocation, -EIO);
    dma_fence_signal(finish_during_allocation);
}
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "context check %u line %d: %s\n", checks, __LINE__, #x);               \
        }                                                                                          \
    } while (0)

static struct drm_device dev;
static struct drm_file file;
static struct poulsback_exec_file *exec;
static struct drm_gpu_scheduler sched3d, sched2d;
static unsigned scenes_live;

struct poulsback_exec_file *poulsback_file_exec(struct drm_file *f)
{
    (void)f;
    return exec;
}
void poulsback_file_note_client(struct drm_file *f)
{
    (void)f;
}

struct poulsback_vm *poulsback_file_vm(struct drm_file *f)
{
    (void)f;
    return (struct poulsback_vm *)&dev; /* a token: the scene stand-in ignores it */
}
struct poulsback_engine *poulsback_engine_get(struct drm_device *d)
{
    (void)d;
    return (struct poulsback_engine *)&sched3d;
}
struct drm_gpu_scheduler *poulsback_engine_scheduler(struct poulsback_engine *engine, bool twod)
{
    (void)engine;
    return twod ? &sched2d : &sched3d;
}
void poulsback_engine_link_vm(struct poulsback_engine *engine, struct poulsback_vm *vm)
{
    (void)engine, (void)vm;
}
static int scene_error;
/* Set: the next build first lets another 3D submission on the context publish
 * its scene, which it keeps in scene_race_won. */
static u32 scene_race_handle;
static struct poulsback_scene *scene_race_won;
static const struct poulsback_gpu gpu = {.programs = (const void *)&dev}; /* a token */
const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *d)
{
    CHECK(d == &dev);
    return &gpu;
}
struct poulsback_scene *poulsback_scene_create(struct poulsback_vm *vm,
                                               const struct poulsback_gpu_programs *programs)
{
    struct poulsback_scene *scene;
    if (scene_race_handle) {
        struct poulsback_exec_ctx *other;
        struct drm_sched_entity *entity;
        u32 handle = scene_race_handle;
        scene_race_handle = 0;
        CHECK(!poulsback_exec_context(&dev, &file, handle, &other, &entity, &scene_race_won));
        poulsback_exec_ctx_put(other);
    }
    scene = scene_error ? NULL : kzalloc(sizeof(*scene), GFP_KERNEL);
    (void)vm;
    CHECK(programs == gpu.programs);
    if (!scene)
        return ERR_PTR(scene_error ? scene_error : -ENOMEM);
    kref_init(&scene->ref);
    scenes_live++;
    return scene;
}
static void scene_free(struct kref *ref)
{
    kfree(container_of(ref, struct poulsback_scene, ref));
    scenes_live--;
}
void poulsback_scene_put(struct poulsback_scene *scene)
{
    if (scene)
        kref_put(&scene->ref, scene_free);
}
/* Each user end's scene put and the entities alive at it. */
static unsigned scene_context_puts, entities_at_scene_put;
void poulsback_scene_put_context(struct poulsback_scene *scene)
{
    scene_context_puts++;
    entities_at_scene_put = mock_entities_live;
    poulsback_scene_put(scene);
}

static int create(u32 *handle)
{
    struct poulsback_context_create args = {POULSBACK_EXEC_ABI, 0, 0, {0}};
    int ret = poulsback_context_create_ioctl(&dev, &args, &file);
    *handle = args.handle;
    return ret;
}
static int destroy(u32 handle)
{
    struct poulsback_context_destroy args = {POULSBACK_EXEC_ABI, handle, {0}};
    return poulsback_context_destroy_ioctl(&dev, &args, &file);
}

/* CONTEXT_STATUS (docs/internals/kernel/execution.md#context-status). */
static struct poulsback_context_status status_of(u32 handle)
{
    struct poulsback_context_status s = {.abi = POULSBACK_EXEC_ABI, .context = handle};
    CHECK(!poulsback_context_status_ioctl(&dev, &s, &file));
    return s;
}
static bool status_is(u32 handle, u64 done_3d, u64 done_2d, int error)
{
    const struct poulsback_context_status s = status_of(handle);
    return s.done_3d == done_3d && s.done_2d == done_2d && s.error == error;
}
struct status_job {
    struct poulsback_job *job;
    struct dma_fence *fence;
};
static void status_push(struct poulsback_exec_ctx *ctx, struct status_job *j, bool twod)
{
    *j = (struct status_job){.job = kzalloc(sizeof(*j->job), GFP_KERNEL),
                             .fence = kzalloc(sizeof(*j->fence), GFP_KERNEL)};
    if (!j->job || !j->fence)
        abort();
    j->fence->refs = 1;
    j->fence->lock = &j->fence->lock_storage;
    spin_lock_init(j->fence->lock);
    j->job->twod = twod;
    poulsback_exec_ctx_lock(ctx);
    poulsback_exec_ctx_job_get(j->job, ctx);
    poulsback_exec_ctx_track(j->job, j->fence);
    poulsback_exec_ctx_unlock(ctx);
}
static void status_end(struct status_job *j, int error)
{
    if (error)
        dma_fence_set_error(j->fence, error);
    dma_fence_signal(j->fence);
    poulsback_exec_ctx_job_put(j->job);
    kfree(j->job);
    dma_fence_put(j->fence);
}
static void context_status(void)
{
    struct poulsback_context_status bad[5] = {{.abi = POULSBACK_EXEC_ABI + 1},
                                              {.error = 1},
                                              {.reserved = 1},
                                              {.done_3d = 1},
                                              {.done_2d = 1}};
    struct status_job j[5], other;
    struct poulsback_exec_ctx *ctx, *ctx2, *ctx3;
    struct drm_sched_entity *entity;
    u32 h = 0, h2 = 0, h3 = 0, i;

    exec = poulsback_exec_file_create();
    CHECK(!create(&h) && !create(&h2) && !create(&h3));
    CHECK(status_is(h, 0, 0, 0));
    for (i = 0; i < ARRAY_SIZE(bad); i++) {
        bad[i].context = h;
        bad[i].abi = i ? POULSBACK_EXEC_ABI : bad[i].abi;
        CHECK(poulsback_context_status_ioctl(&dev, &bad[i], &file) == -EINVAL);
    }
    bad[0] = (struct poulsback_context_status){.abi = POULSBACK_EXEC_ABI, .context = 999};
    CHECK(poulsback_context_status_ioctl(&dev, &bad[0], &file) == -ENOENT);
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
    CHECK(!poulsback_exec_context(&dev, &file, h2, &ctx2, &entity, NULL));
    CHECK(!poulsback_exec_context(&dev, &file, h3, &ctx3, &entity, NULL));

    /* The number stops at the oldest running job of its kind, whatever ended after it. */
    status_push(ctx, &j[0], false);
    status_push(ctx, &j[1], true);
    status_push(ctx, &j[2], false);
    status_push(ctx, &j[3], false);
    status_push(ctx, &j[4], true);
    CHECK(status_is(h, 0, 0, 0));
    status_end(&j[0], 0);
    CHECK(status_is(h, 1, 0, 0));
    status_end(&j[3], 0);
    CHECK(status_is(h, 1, 0, 0));
    status_end(&j[1], 0);
    CHECK(status_is(h, 1, 1, 0));
    status_end(&j[2], 0);
    CHECK(status_is(h, 3, 1, 0));
    status_end(&j[4], 0);
    CHECK(status_is(h, 3, 2, 0));

    /* Signalled, and its callback has not run: counted, with its error. */
    status_push(ctx, &j[0], false);
    status_push(ctx, &j[1], false);
    mock_fence_mark(j[0].fence);
    CHECK(status_is(h, 4, 2, 0));
    dma_fence_set_error(j[1].fence, -EIO);
    CHECK(status_is(h, 4, 2, 0));
    mock_fence_mark(j[1].fence);
    CHECK(status_is(h, 5, 2, -EIO) && !ctx->snapshot_error);
    status_end(&j[0], 0);
    status_end(&j[1], -EIO);

    /* The error shows at once, past an older job that still runs. */
    status_push(ctx3, &j[0], false);
    status_push(ctx3, &j[1], false);
    dma_fence_set_error(j[1].fence, -EIO);
    mock_fence_mark(j[1].fence);
    CHECK(status_is(h3, 0, 0, -EIO) && !ctx3->snapshot_error);
    status_end(&j[1], -EIO);
    CHECK(status_is(h3, 0, 0, -EIO));
    /* the older one fails late: running until its own fence says so */
    status_end(&j[0], -EIO);
    CHECK(status_is(h3, 2, 0, -EIO));

    /* The first error stays, over later good jobs and another error; the other context has none. */
    status_push(ctx, &j[0], false);
    status_push(ctx, &j[1], true);
    status_push(ctx2, &other, false);
    status_end(&j[0], 0);
    status_end(&j[1], -ECANCELED);
    status_end(&other, 0);
    CHECK(status_is(h, 6, 3, -EIO) && status_is(h, 6, 3, -EIO));
    CHECK(status_is(h2, 1, 0, 0));

    /* A loss ends the jobs out of order: the error shows with the first number that passes one. */
    for (i = 0; i < 3; i++)
        status_push(ctx2, &j[i], false);
    status_end(&j[2], -EIO);
    CHECK(status_is(h2, 1, 0, -EIO));
    status_end(&j[0], -EIO);
    CHECK(status_is(h2, 2, 0, -EIO));
    status_end(&j[1], -EIO);
    CHECK(status_is(h2, 4, 0, -EIO));

    poulsback_exec_ctx_put(ctx);
    poulsback_exec_ctx_put(ctx2);
    poulsback_exec_ctx_put(ctx3);
    CHECK(!destroy(h) && !destroy(h2) && !destroy(h3));
    poulsback_exec_file_destroy(exec);
    exec = NULL;
    mock_rcu_grace();
    CHECK(mock_entities_live == 0 && mock_module.refs == 0);
}

int main(void)
{
    struct poulsback_exec_ctx *ctx, *ctx2;
    struct poulsback_job job3d = {0}, job2d = {0}; /* their context holds only */
    struct drm_sched_entity *entity, *entity2;
    struct poulsback_scene *scene;
    unsigned puts_before;
    u32 h = 0, h2 = 0, i;

    exec = poulsback_exec_file_create();
    CHECK(exec != NULL);

    /* A destroy between a 3D submission's lookup and its push: the context,
     * its entities and its lock stay until the submission drops its hold. */
    CHECK(!create(&h) && h == 1 && mock_entities_live == 2);
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene));
    CHECK(entity == &ctx->entity && scene && scenes_live == 1);
    CHECK(!destroy(h));
    CHECK(mock_entities_live == 2 && entity->live);
    CHECK(poulsback_exec_context(&dev, &file, h, &ctx2, &entity2, NULL) == -ENOENT);
    CHECK(destroy(h) == -ENOENT);
    poulsback_exec_ctx_lock(ctx);
    poulsback_exec_ctx_unlock(ctx);
    poulsback_exec_ctx_put(ctx);
    CHECK(mock_entities_live == 0 && scenes_live == 1); /* the job's scene reference */
    poulsback_scene_put(scene);
    CHECK(scenes_live == 0);

    /* A failed scene build returns its errno, holds nothing and leaves the
     * context without a scene: the next 3D submission builds it. */
    CHECK(!create(&h));
    scene_error = -ENOSPC;
    CHECK(poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene) == -ENOSPC);
    scene_error = 0;
    CHECK(scenes_live == 0 && mock_entities_live == 2);
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene) && scenes_live == 1);
    poulsback_exec_ctx_put(ctx);
    CHECK(!destroy(h) && mock_entities_live == 0 && scenes_live == 1);
    poulsback_scene_put(scene);
    CHECK(scenes_live == 0);

    /* Two first 3D submissions race: the scene published first is the
     * context's and both get it; the other build is put. */
    CHECK(!create(&h));
    scene_race_handle = h;
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene));
    CHECK(!scene_race_handle && scene == scene_race_won && ctx->scene == scene);
    CHECK(scenes_live == 1 && kref_read(&scene->ref) == 3); /* context and both submissions */
    poulsback_scene_put(scene_race_won);
    poulsback_scene_put(scene);
    poulsback_exec_ctx_put(ctx);
    CHECK(!destroy(h) && mock_entities_live == 0 && scenes_live == 0);

    /* Refused arguments: errno and nothing created or destroyed. */
    {
        struct poulsback_context_create bad[8] = {
            {POULSBACK_EXEC_ABI + 1, 0, 0, {0}},
            {POULSBACK_EXEC_ABI, 1, 0, {0}},
            {POULSBACK_EXEC_ABI, 0, 1, {0}},
        };
        struct poulsback_context_destroy gone[3] = {
            {POULSBACK_EXEC_ABI + 1, 0, {0}},
            {POULSBACK_EXEC_ABI, 0, {1, 0}},
            {POULSBACK_EXEC_ABI, 0, {0, 1}},
        };
        for (i = 3; i < 8; i++) {
            bad[i].abi = POULSBACK_EXEC_ABI;
            bad[i].reserved[i - 3] = 1;
        }
        for (i = 0; i < 8; i++)
            CHECK(poulsback_context_create_ioctl(&dev, &bad[i], &file) == -EINVAL &&
                  mock_entities_live == 0);
        CHECK(!create(&h));
        for (i = 0; i < 3; i++) {
            gone[i].handle = h;
            CHECK(poulsback_context_destroy_ioctl(&dev, &gone[i], &file) == -EINVAL &&
                  mock_entities_live == 2);
        }
        CHECK(!destroy(h) && mock_entities_live == 0);
    }

    /* Without a holder, CONTEXT_DESTROY destroys at once. */
    CHECK(!create(&h) && mock_entities_live == 2);
    CHECK(!destroy(h) && mock_entities_live == 0);

    /* A 3D and a 2D submission hold it: the last of them destroys it. */
    CHECK(!create(&h));
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene));
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx2, &entity2, NULL));
    CHECK(ctx == ctx2 && entity2 == &ctx->entity2d && entity != entity2);
    CHECK(!destroy(h));
    poulsback_exec_ctx_put(ctx2);
    CHECK(mock_entities_live == 2);
    poulsback_exec_ctx_put(ctx);
    CHECK(mock_entities_live == 0);
    poulsback_scene_put(scene);
    CHECK(scenes_live == 0);

    /* The metrics' waiting jobs of a file: each queue's, over its contexts. */
    {
        u32 queued3d, queued2d;
        CHECK(!create(&h) && !create(&h2));
        CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
        CHECK(!poulsback_exec_context(&dev, &file, h2, &ctx2, &entity2, NULL));
        ctx->entity.job_queue = 3;
        ctx2->entity.job_queue = 1;
        ctx2->entity2d.job_queue = 5;
        poulsback_exec_file_queued(exec, &queued3d, &queued2d);
        CHECK(queued3d == 4 && queued2d == 5);
        poulsback_exec_ctx_put(ctx);
        poulsback_exec_ctx_put(ctx2);
        CHECK(!destroy(h2));
        poulsback_exec_file_queued(exec, &queued3d, &queued2d);
        CHECK(queued3d == 3 && queued2d == 0);
        CHECK(!destroy(h) && mock_entities_live == 0);
    }

    /* Entity initialisation failures unwind; the table's limit too. */
    mock_entity_fail_in = 1;
    CHECK(create(&h) == -ENOMEM && mock_entities_live == 0);
    mock_entity_fail_in = 2;
    CHECK(create(&h) == -ENOMEM && mock_entities_live == 0);
    for (i = 0; i < FILE_CONTEXTS; i++)
        CHECK(!create(&h));
    CHECK(create(&h) == -ENOSPC && mock_entities_live == 2 * FILE_CONTEXTS);
    for (i = 1; i <= FILE_CONTEXTS; i++)
        CHECK(!destroy(i));
    CHECK(mock_entities_live == 0);

    /* The file closes while a submission holds a context: the table's
     * references go, the held context stays until the submission drops it. */
    CHECK(!create(&h) && !create(&h));
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
    poulsback_exec_file_destroy(exec);
    exec = NULL;
    CHECK(mock_entities_live == 2 && entity->live);
    poulsback_exec_ctx_put(ctx);
    CHECK(mock_entities_live == 0);

    /* Every context so far is gone; one grace returns the module. */
    CHECK(mock_module.refs > 0);
    mock_rcu_grace();
    CHECK(mock_module.refs == 0);

    /* KSCHED-UAF: CONTEXT_DESTROY right after a 3D and a 2D push. The users'
     * end puts the scene at once; the entities stay until the last job's
     * release, the memory and the module reference until the grace after. */
    exec = poulsback_exec_file_create();
    CHECK(!create(&h) && mock_module.refs == 1);
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, &scene));
    poulsback_exec_ctx_job_get(&job3d, ctx); /* job_push, under the push lock */
    poulsback_exec_ctx_put(ctx);             /* the SUBMIT returns */
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx2, &entity2, NULL));
    poulsback_exec_ctx_job_get(&job2d, ctx2);
    poulsback_exec_ctx_put(ctx2);
    puts_before = scene_context_puts;
    CHECK(!destroy(h));
    CHECK(scene_context_puts == puts_before + 1 && entities_at_scene_put == 2);
    CHECK(scenes_live == 1); /* the 3D job's own reference */
    CHECK(mock_entities_live == 2 && entity->live && entity2->live);
    poulsback_scene_put(scene); /* the 3D job's release: its scene, then its context */
    poulsback_exec_ctx_job_put(&job3d);
    CHECK(scenes_live == 0 && mock_entities_live == 2 && entity2->live);
    poulsback_exec_ctx_job_put(&job2d); /* the last free_job */
    CHECK(mock_entities_live == 0 && mock_module.refs == 1);
    mock_rcu_grace();
    CHECK(mock_module.refs == 0);

    /* A job released before the destroy leaves it to the table's reference. */
    CHECK(!create(&h));
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
    poulsback_exec_ctx_job_get(&job2d, ctx);
    poulsback_exec_ctx_put(ctx);
    poulsback_exec_ctx_job_put(&job2d);
    CHECK(mock_entities_live == 2);
    CHECK(!destroy(h) && mock_entities_live == 0);
    mock_rcu_grace();
    CHECK(mock_module.refs == 0);

    /* The close right after a push: the other context goes at once, the
     * pushed one at its job's release; a create past the table's limit
     * returns its module reference too. */
    CHECK(!create(&h) && !create(&h2) && mock_module.refs == 2);
    CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
    poulsback_exec_ctx_job_get(&job2d, ctx);
    poulsback_exec_ctx_put(ctx);
    poulsback_exec_file_destroy(exec);
    exec = NULL;
    CHECK(mock_entities_live == 2 && entity->live);
    poulsback_exec_ctx_job_put(&job2d);
    CHECK(mock_entities_live == 0);
    mock_rcu_grace();
    CHECK(mock_module.refs == 0);
    exec = poulsback_exec_file_create();
    for (i = 0; i < FILE_CONTEXTS; i++)
        CHECK(!create(&h));
    CHECK(create(&h) == -ENOSPC && mock_module.refs == FILE_CONTEXTS + 1);
    mock_rcu_grace();
    CHECK(mock_module.refs == FILE_CONTEXTS);
    poulsback_exec_file_destroy(exec);
    exec = NULL;
    mock_rcu_grace();
    CHECK(mock_entities_live == 0 && mock_module.refs == 0);

    /* A snapshot covers both independently queued engines, retains an already
     * completed error, and does not replace the syncobj on invalid input. */
    {
        struct poulsback_job a = {0}, b = {0}, c = {0}, d = {0};
        struct poulsback_context_fence request = {
            .abi = POULSBACK_EXEC_ABI,
            .out_syncobj = 1,
        };
        struct dma_fence *fa = kzalloc(sizeof(*fa), GFP_KERNEL);
        struct dma_fence *fb = kzalloc(sizeof(*fb), GFP_KERNEL);
        struct dma_fence *fc = kzalloc(sizeof(*fc), GFP_KERNEL);
        struct dma_fence *fd = kzalloc(sizeof(*fd), GFP_KERNEL);
        struct dma_fence *first;
        CHECK(fa && fb && fc && fd);
        fa->refs = fb->refs = fc->refs = fd->refs = 1;
        fa->lock = &fa->lock_storage;
        fb->lock = &fb->lock_storage;
        fc->lock = &fc->lock_storage;
        fd->lock = &fd->lock_storage;
        spin_lock_init(fa->lock);
        spin_lock_init(fb->lock);
        spin_lock_init(fc->lock);
        spin_lock_init(fd->lock);
        exec = poulsback_exec_file_create();
        CHECK(!create(&h));
        request.context = h;
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_fence_status(mock_syncobj.fence) == 1);
        first = mock_syncobj.fence;
        request.flags = 1;
        CHECK(poulsback_context_fence_ioctl(&dev, &request, &file) == -EINVAL);
        CHECK(mock_syncobj.fence == first);
        request.flags = 0;
        request.context = 999;
        CHECK(poulsback_context_fence_ioctl(&dev, &request, &file) == -ENOENT);
        CHECK(mock_syncobj.fence == first);
        request.context = h;
        request.out_syncobj = 2;
        CHECK(poulsback_context_fence_ioctl(&dev, &request, &file) == -ENOENT);
        CHECK(mock_syncobj.fence == first);
        request.out_syncobj = 1;
        CHECK(!poulsback_exec_context(&dev, &file, h, &ctx, &entity, NULL));
        poulsback_exec_ctx_lock(ctx);
        poulsback_exec_ctx_job_get(&d, ctx);
        poulsback_exec_ctx_track(&d, fd);
        poulsback_exec_ctx_unlock(ctx);
        finish_during_allocation = fd;
        mock_snapshot_alloc_hook = snapshot_allocation_completion;
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_fence_status(mock_syncobj.fence) == -EIO);
        poulsback_exec_ctx_job_put(&d);
        poulsback_exec_ctx_lock(ctx);
        poulsback_exec_ctx_job_get(&a, ctx);
        poulsback_exec_ctx_track(&a, fa);
        poulsback_exec_ctx_job_get(&b, ctx);
        poulsback_exec_ctx_track(&b, fb);
        poulsback_exec_ctx_unlock(ctx);
        first = mock_syncobj.fence;
        mock_snapshot_alloc_fail = true;
        CHECK(poulsback_context_fence_ioctl(&dev, &request, &file) == -ENOMEM);
        CHECK(mock_syncobj.fence == first && ctx->snapshot_count == 2);
        mock_snapshot_alloc_fail = false;
        mock_array_alloc_fail = true;
        CHECK(poulsback_context_fence_ioctl(&dev, &request, &file) == -ENOMEM);
        CHECK(mock_syncobj.fence == first && ctx->snapshot_count == 2);
        mock_array_alloc_fail = false;
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_syncobj.fence->array && mock_syncobj.fence->enabled);
        CHECK(mock_fence_status(mock_syncobj.fence) == 0);
        dma_fence_set_error(fa, -EIO);
        dma_fence_signal(fa);
        CHECK(mock_fence_status(mock_syncobj.fence) == 0);
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_syncobj.fence->array && mock_syncobj.fence->enabled);
        CHECK(mock_fence_status(mock_syncobj.fence) == 0);
        dma_fence_signal(fb);
        CHECK(mock_fence_status(mock_syncobj.fence) == -EIO);
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_fence_status(mock_syncobj.fence) == -EIO);
        poulsback_exec_ctx_lock(ctx);
        poulsback_exec_ctx_job_get(&c, ctx);
        poulsback_exec_ctx_track(&c, fc);
        poulsback_exec_ctx_unlock(ctx);
        CHECK(!poulsback_context_fence_ioctl(&dev, &request, &file));
        CHECK(mock_fence_status(mock_syncobj.fence) == 0);
        dma_fence_set_error(fc, -ECANCELED);
        dma_fence_signal(fc);
        poulsback_exec_ctx_job_put(&c);
        CHECK(test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fc->flags) && fc->error == -ECANCELED);
        CHECK(mock_fence_status(mock_syncobj.fence) < 0);
        poulsback_exec_ctx_job_put(&a);
        poulsback_exec_ctx_job_put(&b);
        poulsback_exec_ctx_put(ctx);
        CHECK(!destroy(h));
        poulsback_exec_file_destroy(exec);
        exec = NULL;
        dma_fence_put(fa);
        dma_fence_put(fb);
        dma_fence_put(fc);
        dma_fence_put(fd);
        dma_fence_put(mock_syncobj.fence);
        mock_syncobj.fence = NULL;
        mock_rcu_grace();
        CHECK(mock_entities_live == 0 && mock_module.refs == 0);
    }
    context_status();
    printf("context: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
