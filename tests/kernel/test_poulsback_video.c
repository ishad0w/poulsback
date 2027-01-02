// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* MSVDX ownership and the reload interlock (kernel/video/poulsback_video.c over
 * the real poulsback_msvdx_hw.c) on CPU stand-ins ([video-mocks](video-mocks/video_kernel_mocks.h)
 * over vm-mocks), against a register model whose to-host ring the suite fills
 * with the firmware's replies:
 * - A matching CMD_FAILED fails the job's fences but leaves its BOs,
 *   space and state page owned; free_job drops none of them. A reload, a
 *   power-off suspend or an unload's unmap releases them; a HOLD keeps them.
 * - An MMU fault, or our firmware's DMA-site HW_PANIC, pending when a
 *   reload is admitted enters HOLD and the reload writes nothing past the
 *   interrupt mask (no writer stop, reset or upload).
 * - An unload with MSVDX held reports the owner retained and
 *   poulsback_video_held says so; an ordinary unload releases.
 * - VIDEO_INFO reports CAP_RETAINED while a failed job's
 *   buffers are owned, and reset_gen, which the release by a reload or a
 *   suspend increments with CAP_RETAINED cleared; a HOLD keeps both.
 * - The route's opening services an event raised between the unit's interrupt
 *   enable and the open, which latches no edge: a pending fault is the HOLD
 *   with its dump before any job is fed; a pending MTX bit is acknowledged, so
 *   a fault after the next job is fed interrupts (the model latches only a
 *   rising output on an open route). With the debug mask's dmesg category the
 *   opening names the pending status.
 * - A CMD_FAILED whose retain enters HOLD leaves the replies
 *   behind it unread.
 * - An MMU fault of a fed job on a mapped page resets before the next job
 *   (the fault's DMA-site HW_PANIC too); a repeat within VIDEO_FAULT_REARM_JOBS
 *   completions, an unmapped page, a fault with no job fed and a failed writer
 *   stop at the reset are HOLD.
 * - A CMD_FAILED with INTERRUPT_STATUS bit 26 alone and the
 *   CTRL_E_DECODE HW_PANIC behind it, on an MPEG-2 picture, resets and feeds
 *   the whole picture again once, its fences unsignalled until that ends:
 *   success, or -EIO on a second failure. Other statuses, panics and
 *   codecs, a storm of consecutive resubmits and a HW_PANIC that never comes
 *   keep the plain failure path; nothing of it enters HOLD.
 * - A file closed while the scheduler runs its last job keeps its entity's
 *   memory until that job's free_job (drm_sched_main completes entity_idle
 *   after run_job returns).
 * - A file's queued jobs hold at most VIDEO_FILE_QUEUE_BYTES of copies: a
 *   submit past it waits until an earlier job's release, returns
 *   -ERESTARTSYS on a signal and -EIO on a HOLD, uncharged; a file with
 *   nothing queued always queues one job.
 * - SUBMIT, from a client's arguments, through the real validator, to a queued
 *   job: the unit runs the kernel's copy of the commands and the page of the
 *   job's (file, context). Every refusal, and a failure of each allocation and
 *   call on the way, returns its errno and leaves what was held before.
 * - A system sleep, hibernation's second suspend included, leaves the unit off
 *   and its resume boots it once; a failed platform restore or boot is HOLD,
 *   and the suspend of a held unit refuses and leaves it alone.
 * - An unmap invalidates the MMU of a unit that runs a job of that space.
 * - debugfs and the metrics name each count; on Oak Trail the clock-gating
 *   note reads the display controller only under its power. */
#include "video-mocks/video_kernel_mocks.h"

/* The driver's allocations: the Nth from now fails (0: none), heap_live counts
 * its kzalloc against its kfree, and the one a case watches is freed once kfree
 * takes it. */
static unsigned alloc_fail_in;
static int heap_live;
static const void *kfree_watch;
static bool watched_freed;
static bool alloc_fails(void)
{
    return alloc_fail_in && !--alloc_fail_in;
}
static void *watch_kzalloc(size_t size, unsigned gfp)
{
    if (alloc_fails())
        return NULL;
    heap_live++;
    return kzalloc(size, gfp);
}
static void watch_kfree(const void *p)
{
    if (p && p == kfree_watch)
        watched_freed = true;
    heap_live -= p != NULL;
    kfree(p);
}
#define kzalloc watch_kzalloc
#define kfree watch_kfree
#define kvcalloc(n, size, gfp) (alloc_fails() ? NULL : kvcalloc(n, size, gfp))
#define kvmalloc(size, gfp) (alloc_fails() ? NULL : kvmalloc(size, gfp))
#define kvmalloc_array(n, size, gfp) (alloc_fails() ? NULL : kvmalloc_array(n, size, gfp))
#define alloc_page(gfp) (alloc_fails() ? NULL : alloc_page(gfp))

/* Logged error sites (both macros are the bare errno outside the kernel). */
static unsigned errsite_hits;
#include "../../kernel/debug/poulsback_errsite.h"
#undef POULSBACK_ERRSITE
#define POULSBACK_ERRSITE(err) (errsite_hits++, (err))

#include "../../kernel/video/poulsback_msvdx_hw.c"
#include "../../kernel/video/poulsback_video.c"
#include "msvdx_cmd.h"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "video check %u line %d: %s\n", checks, __LINE__, #x);                 \
        }                                                                                          \
    } while (0)

/* The register model: plain storage, except MSVDX_CONTROL's soft reset, which
 * completes at once, MMU_MEM_REQ, which shows no read in flight,
 * INTERRUPT_CLEAR, which clears the status bits it names, and the comms words,
 * which lie in VEC local RAM: with the VEC clocks off a read of one is lost and
 * counted. Every write and the route/drain events (mock_order) go to one log in
 * order. */
static u32 regs[sizeof(mock_mmio_window) / 4];
#define REG(offset) regs[(offset) / 4U]
#define MAX_LOG 65536
static struct {
    u32 offset, value;
} log_[MAX_LOG];
static unsigned writes;

static void mock_order(u32 event)
{
    if (writes < MAX_LOG) {
        log_[writes].offset = event;
        log_[writes].value = 0;
    }
    writes++;
}

static unsigned unclocked_reads;
static bool dmac_stuck; /* channel 0's enable reads back set: a failed writer stop */
static bool mmu_stuck;  /* the MMU's request bits stay set: a failed invalidate */
/* The GONE_IN-th read from now on (0: none), and every later one, gives all ones: nothing answers.
 * What still touches the unit then, and whether its interrupt was masked after that. */
static unsigned gone_in, gone_touches;
static bool unit_gone, gone_masked;
static u32 mock_mmio_read(u32 offset)
{
    if (unit_gone)
        gone_touches++;
    if (gone_in && !--gone_in)
        unit_gone = true;
    if (unit_gone)
        return U32_MAX;
    if (offset == MSVDX_MMU_MEM_REQ)
        return 0;
    if (dmac_stuck && offset == MSVDX_DMAC_COUNT_CH0)
        return REG(offset) | MSVDX_DMAC_COUNT_EN;
    if (mmu_stuck && offset == MSVDX_MMU_CONTROL0)
        return REG(offset) | MSVDX_MMU_CTRL0_FLUSH_INVALDC;
    if (offset >= 0x2000U && REG(MSVDX_MAN_CLK_ENABLE) != MSVDX_CLK_ALL) {
        unclocked_reads++;
        return 0;
    }
    return REG(offset);
}

static bool fault_before_mtx_clear; /* an MMU fault rises just before the next MTX clear */
static void mock_mmio_write(u32 offset, u32 value)
{
    gone_touches += unit_gone;
    gone_masked |= unit_gone && offset == MSVDX_HOST_INTERRUPT_ENABLE;
    if (writes < MAX_LOG) {
        log_[writes].offset = offset;
        log_[writes].value = value;
    }
    writes++;
    if (offset == MSVDX_CONTROL)
        value &= ~MSVDX_CONTROL_SOFT_RESET;
    if (offset == MSVDX_INTERRUPT_CLEAR) {
        if (fault_before_mtx_clear && value == MSVDX_IRQ_MTX) {
            fault_before_mtx_clear = false;
            REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
        }
        REG(MSVDX_INTERRUPT_STATUS) &= ~value;
        return;
    }
    REG(offset) = value;
}

/* Writes since W at OFFSET (with VALUE, unless any). */
static unsigned writes_of(unsigned w, u32 offset, bool any, u32 value)
{
    unsigned i, n = 0;
    for (i = w; i < writes && i < MAX_LOG; i++)
        if (log_[i].offset == offset && (any || log_[i].value == value))
            n++;
    return n;
}
static unsigned first_of(unsigned w, u32 offset)
{
    unsigned i;
    for (i = w; i < writes && i < MAX_LOG; i++)
        if (log_[i].offset == offset)
            return i;
    return ~0U;
}

/* The firmware: boot writes the signature. */
static unsigned boots;
static int boot_error; /* the upload's, on a unit already reset */
int poulsback_msvdx_fw_upload(struct drm_device *dev, struct poulsback_msvdx_hw *hw)
{
    (void)dev;
    (void)hw;
    if (boot_error)
        return boot_error;
    boots++;
    REG(MSVDX_COMMS_SIGNATURE) = MSVDX_FW_SIGNATURE;
    REG(MSVDX_COMMS_TO_HOST_RD) = 0;
    REG(MSVDX_COMMS_TO_HOST_WRT) = 0;
    REG(MSVDX_COMMS_TO_MTX_RD) = 0;
    REG(MSVDX_COMMS_TO_MTX_WRT) = 0;
    return 0;
}

/* Address spaces: references counted; a hold adds one for good. */
struct poulsback_vm {
    int refs, holds;
};
struct poulsback_vm *poulsback_vm_get(struct poulsback_vm *vm)
{
    vm->refs++;
    return vm;
}
void poulsback_vm_put(struct poulsback_vm *vm)
{
    if (vm)
        vm->refs--;
}
void poulsback_vm_hold(struct poulsback_vm *vm)
{
    vm->holds++;
}
/* Each job space maps one page, at JOB_VA (its first BO); prepare_job copies
 * that PDE into the directory it binds. */
#define JOB_VA 0x60000000U
#define JOB_PDE 0x0abcd001U
#define JOB_PTE 0x0dcba001U
void poulsback_vm_peek(struct poulsback_vm *vm, u64 va, u32 *pde, u32 *pte)
{
    (void)vm;
    *pde = va >> 22 == JOB_VA >> 22 ? JOB_PDE : 0;
    *pte = va >> 12 == JOB_VA >> 12 ? JOB_PTE : 0;
}

/* MMU_STATUS of a fault: the first command page, which the bound directory's
 * private table maps (seen as mmu=0x4a280001), or a
 * page no directory maps (seen as mmu=0x60208001). */
static const u32 fault_mapped = POULSBACK_VM_MSVDX_CMD_VA | 1U;
static const u32 fault_unmapped = 0x60208001U;
static const u32 fault_job_page = JOB_VA | 1U;

/* GEM: each job reference a BO holds is counted; release drops one. */
static unsigned bo_releases;
void poulsback_bo_release(struct drm_gem_object *obj, struct poulsback_vm *vm)
{
    if (mock_raw_depth)
        abort(); /* never under irq_lock */
    (void)vm;
    obj->refs--;
    bo_releases++;
}
static void bo_init(struct drm_gem_object *obj, int refs)
{
    *obj = (struct drm_gem_object){.resv = &obj->_resv, .refs = refs};
}
/* A file in its own space, its BOs (handle I + 1) and the submit it makes. */
struct client {
    struct drm_file file;
    struct poulsback_vm vm;
    struct {
        struct drm_gem_object obj;
        u64 va, size;
    } bo[4];
    u8 cmd[3 * PAGE_SIZE]; /* BO 1's bytes */
    struct poulsback_video_submit args;
    struct poulsback_video_bo list[5];
};
int poulsback_bo_resolve(struct drm_file *file, u32 handle, struct drm_gem_object **obj, u64 *va,
                         u64 *size)
{
    struct client *c = container_of(file, struct client, file);

    if (!handle || handle > ARRAY_SIZE(c->bo))
        return -ENOENT;
    *obj = &c->bo[handle - 1].obj;
    *va = c->bo[handle - 1].va;
    *size = c->bo[handle - 1].size;
    (*obj)->refs++;
    return 0;
}
/* Each read's length is recorded; one of a BO without bytes fails. */
static unsigned bo_reads;
static size_t bo_read_len;
int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len)
{
    bo_reads++;
    bo_read_len = len;
    if (!obj->bytes)
        return -EIO;
    memcpy(dst, obj->bytes + offset, len);
    return 0;
}
/* The device's core; a case gives another. */
static const struct poulsback_gpu sgx535_gpu = {.layout = &poulsback_vm_sgx535, .twod = true};
static const struct poulsback_gpu *mock_gpu = &sgx535_gpu;
const struct poulsback_gpu *poulsback_sgx_gpu(struct drm_device *dev)
{
    (void)dev;
    return mock_gpu;
}
/* A file's address space (none unless a case sets one) and its video state. */
static struct poulsback_vm *file_vm;
struct poulsback_vm *poulsback_file_vm(struct drm_file *file)
{
    (void)file;
    return file_vm;
}
struct poulsback_video_file *poulsback_file_video(struct drm_file *file)
{
    return file ? file->driver_priv : NULL;
}
void poulsback_file_set_video(struct drm_file *file, struct poulsback_video_file *vf)
{
    file->driver_priv = vf;
}

static struct device mock_device;
static struct drm_device drm = {.dev = &mock_device};

/* A powered, READY unit with our firmware booted. */
static struct poulsback_video *bring_up(void)
{
    struct poulsback_video *v;

    memset(regs, 0, sizeof(regs));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    REG(MSVDX_CORE_REV) = 0x00010009U;
    if (mock_dev_priv.ops->msvdx->ram_banks)
        REG(MSVDX_MTX_RAM_BANK) = 0x0A0C0504U;
    v = video_ensure_init(&drm, false, false);
    CHECK(!IS_ERR(v) && v->state == VIDEO_READY && v->hw.fw_ready && mock_route_open);
    CHECK(mock_sched_bound(&v->sched) == 1);
    return v;
}

/* What ends a hold: the unit's own memory goes, which no unload frees, and the next bring_up makes
 * another unit. Without it the suite would keep some 180 units, 5 MB each. */
static void reboot(void)
{
    struct poulsback_video *v = video;

    if (!v)
        return;
    hw_free_rendec(&v->hw);
    v->pd_vm = NULL; /* a job's of the case that ended */
    video_free_device(v);
    video = NULL;
}

/* A one-envelope job over two BOs in its own space, with a state page. */
struct test_job {
    struct poulsback_video_job *job;
    struct poulsback_vm vm;
    struct drm_gem_object bos[2];
    struct page *state;
    struct drm_sched_fence s_fence;
};

static void make_job(struct test_job *t, u64 file_id)
{
    struct poulsback_video_job *job = kzalloc(sizeof(*job), GFP_KERNEL);
    unsigned i;

    memset(&t->vm, 0, sizeof(t->vm));
    memset(&t->s_fence, 0, sizeof(t->s_fence));
    t->s_fence.finished.refs = 1; /* the job's */
    t->vm.refs = 1;               /* the file's */
    job->vm = poulsback_vm_get(&t->vm);
    job->bos = kvcalloc(2, sizeof(*job->bos), GFP_KERNEL);
    job->bo_info = kvcalloc(2, sizeof(*job->bo_info), GFP_KERNEL);
    job->bo_info[0].gpu_va = JOB_VA;
    job->bo_info[0].size = PAGE_SIZE;
    for (i = 0; i < 2; i++) {
        bo_init(&t->bos[i], 1);
        job->bos[i] = &t->bos[i];
    }
    job->bo_count = 2;
    t->state = alloc_page(GFP_KERNEL | __GFP_DMA32 | __GFP_ZERO);
    get_page(t->state); /* the file's slot keeps one too */
    job->state_page = t->state;
    job->spare = kzalloc(sizeof(*job->spare), GFP_KERNEL);
    job->msgs = kvmalloc(MSVDX_RENDER_BYTES, GFP_KERNEL);
    job->msg_count = 1;
    /* A RENDER envelope's header (its size, ID and control bytes). */
    put_unaligned_le32(MSVDX_RENDER_BYTES | MSVDX_RENDER_ID << 8 | 20U << 16, job->msgs);
    job->cmd_buf = kvmalloc(64, GFP_KERNEL);
    job->cmd_len = 64;
    job->file_id = file_id;
    job->codec = MSVDX_VALIDATE_CODEC_MPEG2;
    job->base.s_fence = &t->s_fence;
    t->job = job;
}

/* The owner of everything the job took: its BOs, its space and the page. */
static bool job_resources_owned(const struct test_job *t)
{
    return t->bos[0].refs == 1 && t->bos[1].refs == 1 && t->vm.refs >= 2 &&
           *mock_page_ref(t->state) == 2;
}
/* Released: the BOs and the page; the space keeps only the file's reference
 * and, while MSVDX's directory still names it, the unit's (pd_vm). */
static bool job_resources_released(const struct test_job *t)
{
    const struct poulsback_video *v = rcu_dereference(video);
    int unit = v && v->pd_vm == &t->vm;
    return t->bos[0].refs == 0 && t->bos[1].refs == 0 && t->vm.refs <= 1 + unit &&
           *mock_page_ref(t->state) == 1;
}

static void run(struct test_job *t)
{
    struct dma_fence *done = video_run_job(&t->job->base);
    CHECK(!IS_ERR(done));
    if (IS_ERR(done))
        fprintf(stderr, "run_job %d, last error: %s", PTR_ERR(done), mock_drm_last_error);
    if (!IS_ERR(done))
        dma_fence_put(done);
}

/* One reply in the to-host ring, then the MTX interrupt (raised, or only latched). */
static void reply(struct poulsback_video *v, u32 id, u32 word, u32 status, bool interrupt)
{
    u32 wr = REG(MSVDX_COMMS_TO_HOST_WRT), i;
    const u32 words[3] = {12U | id << 8, word, status};

    for (i = 0; i < 3; i++) {
        REG(MSVDX_TO_HOST_RING + wr * 4U) = words[i];
        wr = (wr + 1U) % MSVDX_TO_HOST_WORDS;
    }
    REG(MSVDX_COMMS_TO_HOST_WRT) = wr;
    REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MTX;
    if (interrupt)
        poulsback_video_irq(&drm);
}

/* Our firmware's HW_PANIC word for an expired DMA wait on channel 0 (fw model test). */
static const u32 panic_dma = (MSVDX_PANIC_SITE_DMA << 12 | 0x050cU) << 8 | 7U;

static void fail_job(struct poulsback_video *v, struct test_job *t)
{
    reply(v, MSVDX_FAILED_ID, t->job->fence_val, 0, true);
}

static void drop_job(struct test_job *t)
{
    video_free_job(&t->job->base);
    t->job = NULL;
}

/* JOB runs in V's scheduler: on its pending list, with its callback on the done fence. */
static void sched_begin(struct poulsback_video *v, struct test_job *t)
{
    t->job->base.sched = &v->sched;
    list_add_tail(&t->job->base.list, &v->sched.pending_list);
    atomic_inc(mock_sched_running(&v->sched));
    t->job->base.parent = t->job->done;
    mock_cb_job = &t->job->base;
}

/* JOB's timeout: whatever it finds, the job goes back to the scheduler, for free_job. */
static void time_out(struct poulsback_video *v, struct poulsback_video_job *job)
{
    job->base.sched = &v->sched;
    mock_sched_timedout(&v->sched, &job->base);
    CHECK(v->sched.pending_list.next == &job->base.list);
    list_del_init(&job->base.list);
}

static bool unit_unload(void)
{
    return poulsback_video_unload(&drm);
}

/* (a), (b): CMD_FAILED keeps the job's resources past free_job; the next job's
 * reload releases them, after its reset. */
static void test_failed_job_owned_until_reload(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned w, reset;

    make_job(&a, 1);
    run(&a);
    CHECK(v->active_job == a.job);
    fail_job(v, &a);
    CHECK(!v->active_job && v->needs_reset && v->state == VIDEO_READY);
    CHECK(a.s_fence.finished.error == -EIO && a.job->done->signaled && a.job->done->error == -EIO);
    drop_job(&a);
    CHECK(job_resources_owned(&a));

    make_job(&b, 1);
    w = writes;
    run(&b);
    reset = first_of(w, MSVDX_CONTROL);
    CHECK(reset != ~0U && boots && v->reset_count == 1);
    CHECK(job_resources_released(&a));
    CHECK(v->active_job == b.job && v->state == VIDEO_READY);
    /* A COMPLETED with another fence (a late or repeated reply) ends nothing. */
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val + 1U, 0, true);
    CHECK(v->active_job == b.job && !b.job->done->signaled && v->state == VIDEO_READY);
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
    CHECK(!v->active_job && b.job->done->signaled && !b.job->done->error);
    drop_job(&b);
    CHECK(job_resources_released(&b));
    CHECK(unit_unload());
}

/* (b): a power-off suspend releases them; so does an unload's unmap. */
static void test_failed_job_released_by_suspend_and_unload(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    CHECK(job_resources_owned(&a));
    CHECK(poulsback_video_sleep_prepare(&drm) == 0 && !v->hw.power_on);
    CHECK(job_resources_released(&a));
    poulsback_video_sleep_complete(&drm);
    CHECK(v->state == VIDEO_READY && v->hw.fw_ready);

    make_job(&b, 2);
    run(&b);
    fail_job(v, &b);
    drop_job(&b);
    CHECK(job_resources_owned(&b));
    CHECK(unit_unload()); /* released: the owner and everything it held */
    CHECK(job_resources_released(&b));
    CHECK(!poulsback_video_held(&drm));
}

/* (c): a HOLD after the CMD_FAILED keeps them for good: no reload, suspend or
 * unload releases them, and the unload reports the owner retained. */
static void test_hold_keeps_failed_job(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned w;

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
    poulsback_video_irq(&drm);
    CHECK(v->state == VIDEO_WEDGED && poulsback_video_held(&drm));
    CHECK(job_resources_owned(&a));
    /* The space the directory names is held, the unit's interrupt off. */
    CHECK(a.vm.holds == 1 && !REG(MSVDX_HOST_INTERRUPT_ENABLE));

    make_job(&b, 1);
    w = writes;
    CHECK(IS_ERR(video_run_job(&b.job->base)));
    CHECK(writes == w); /* a held unit takes no write */
    drop_job(&b);
    CHECK(poulsback_video_sleep_prepare(&drm) != 0);
    CHECK(!unit_unload()); /* the caller stops its shared teardown */
    CHECK(job_resources_owned(&a) && poulsback_video_held(&drm));
    CHECK(rcu_dereference(video) == v);
}

/* (d): the reload's admission. A fault, or a DMA-site HW_PANIC, latched while
 * the route was live is serviced with the route closed: HOLD, and nothing past
 * the interrupt mask is written. CASE 0: MMU fault; 1: DMA-site panic after a
 * CMD_FAILED already popped; 2 (control): a decode-error panic there admits. */
static void admission_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned w, mask, route, drain, boots_before;

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    CHECK(v->needs_reset && v->last_failed);
    if (which == 0)
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
    else
        reply(v, MSVDX_PANIC_ID, which == 1 ? panic_dma : MSVDX_PANIC_REASON_DECODE, 0, false);

    make_job(&b, 1);
    w = writes;
    boots_before = boots;
    if (which == 2) {
        run(&b);
        CHECK(v->state == VIDEO_READY && boots == boots_before + 1);
        CHECK(writes_of(w, MSVDX_CONTROL, false, MSVDX_CONTROL_SW_RESET_ALL) == 1);
        CHECK(job_resources_released(&a));
        /* The old firmware's panic, serviced in the admission, is
         * superseded by this reset; the job is fed to the new firmware. */
        CHECK(v->active_job == b.job && !v->needs_reset);
        if (v->active_job)
            reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
        CHECK(b.job->done && b.job->done->signaled && !b.job->done->error);
        drop_job(&b);
        CHECK(unit_unload());
        return;
    }
    CHECK(IS_ERR(video_run_job(&b.job->base)));
    CHECK(v->state == VIDEO_WEDGED);
    mask = first_of(w, MSVDX_HOST_INTERRUPT_ENABLE);
    route = first_of(w, MOCK_ORDER_ROUTE_OFF);
    drain = first_of(w, MOCK_ORDER_SYNC_IRQ);
    CHECK(mask != ~0U && log_[mask].value == 0);
    CHECK(drain != ~0U && mask < route && route < drain && !mock_route_open);
    /* Nothing of the reload: no writer stop, soft reset, MMU set-up or upload. */
    CHECK(writes_of(w, MSVDX_CONTROL, false, MSVDX_CONTROL_SW_RESET_ALL) == 0);
    CHECK(writes_of(w, MSVDX_MMU_CONTROL0, false, 0) == 0);
    CHECK(writes_of(w, MSVDX_MTX_ENABLE, true, 0) == 0);
    CHECK(boots == boots_before && REG(MSVDX_HOST_INTERRUPT_ENABLE) == 0);
    CHECK(job_resources_owned(&a));
    drop_job(&b);
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* VIDEO_INFO's caps, and its reset_gen in *GEN. */
static u32 info_caps(u32 *gen)
{
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};
    CHECK(poulsback_video_info_ioctl(&drm, &info, NULL) == 0);
    CHECK(info.caps & POULSBACK_VIDEO_CAP_RESET_GEN);
    CHECK((info.caps & POULSBACK_VIDEO_CAP_SUBMIT_LIMITS) &&
          info.max_msgs == POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE &&
          info.max_cmd_bytes == POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE);
    *gen = info.reset_gen;
    return info.caps;
}

/* A chip without a decoder record: refused before the unit or its power is touched. */
static void test_no_decoder(void)
{
    static const struct psb_ops none;
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};

    mock_dev_priv.ops = &none;
    CHECK(poulsback_video_info_ioctl(&drm, &info, NULL) == -ENODEV);
    CHECK(!video && !mock_power_ons);
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

static const struct psb_ops mock_cedarview_ops = {.msvdx = &poulsback_msvdx_cedarview};

/* A chip whose msvdx_power refuses, as Cedarview's behind an open port: each request gets the
 * error before the unit is touched and logs no error site of ours, nothing stays, and a unit that
 * has power then starts. */
static void test_decoder_without_power(void)
{
    const unsigned w = writes, ons = mock_power_ons, offs = mock_power_offs, logged = errsite_hits;
    struct poulsback_video_info info;

    mock_dev_priv.ops = &mock_cedarview_ops;
    mock_dev_priv.vdc_reg = &mock_dev_priv;
    mock_power_on_ret = -ENODEV;
    gone_in = 1; /* any read of the unit shows */
    for (unsigned i = 1; i <= 2; i++) {
        info = (struct poulsback_video_info){.abi = POULSBACK_VIDEO_ABI};
        CHECK(poulsback_video_info_ioctl(&drm, &info, NULL) == -ENODEV);
        CHECK(!video && !mock_route_open && mock_power_ons == ons + i);
        CHECK(writes == w && gone_in == 1 && mock_power_offs == offs && errsite_hits == logged);
    }
    gone_in = 0;
    mock_power_on_ret = 0;
    bring_up();
    CHECK(unit_unload());
    mock_dev_priv.vdc_reg = NULL;
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

/* CAP_RETAINED from the CMD_FAILED until the release; reset_gen moves
 * exactly when a reload or a suspend releases, and never in HOLD. Input
 * reset_gen must be zero (the field was reserved). */
static void test_info_reset_gen(void)
{
    struct poulsback_video *v = bring_up();
    struct poulsback_video_info bad = {.abi = POULSBACK_VIDEO_ABI, .reset_gen = 1};
    struct test_job a, b, c;
    u32 g0, g, caps;

    CHECK(!(info_caps(&g0) & POULSBACK_VIDEO_CAP_STRIDE_1280));
    CHECK(poulsback_video_info_ioctl(&drm, &bad, NULL) == -EINVAL);
    caps = info_caps(&g0);
    CHECK((caps & POULSBACK_VIDEO_CAP_FW_READY) && !(caps & POULSBACK_VIDEO_CAP_RETAINED));

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    caps = info_caps(&g);
    CHECK((caps & POULSBACK_VIDEO_CAP_FW_READY) && (caps & POULSBACK_VIDEO_CAP_RETAINED) &&
          g == g0); /* the fence failed with the unit ready: not yet writable */

    make_job(&b, 1);
    run(&b);
    CHECK(job_resources_released(&a));
    caps = info_caps(&g);
    CHECK(!(caps & POULSBACK_VIDEO_CAP_RETAINED) && g == g0 + 1);
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
    drop_job(&b);
    caps = info_caps(&g);
    CHECK(!(caps & POULSBACK_VIDEO_CAP_RETAINED) && g == g0 + 1); /* a success moves nothing */

    make_job(&c, 2);
    run(&c);
    fail_job(v, &c);
    drop_job(&c);
    CHECK((info_caps(&g) & POULSBACK_VIDEO_CAP_RETAINED) && g == g0 + 1);
    CHECK(poulsback_video_sleep_prepare(&drm) == 0 && job_resources_released(&c));
    caps = info_caps(&g);
    CHECK(!(caps & POULSBACK_VIDEO_CAP_RETAINED) && g == g0 + 2);
    poulsback_video_sleep_complete(&drm);
    CHECK(unit_unload());

    /* The late HOLD: the fence failed while the unit read ready and retained;
     * the next job's reload admission meets a DMA-site panic: HOLD, the
     * buffers stay owned and reset_gen never moves again. */
    v = bring_up();
    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    caps = info_caps(&g0);
    CHECK((caps & POULSBACK_VIDEO_CAP_FW_READY) && (caps & POULSBACK_VIDEO_CAP_RETAINED));
    reply(v, MSVDX_PANIC_ID, panic_dma, 0, false);
    make_job(&b, 1);
    CHECK(IS_ERR(video_run_job(&b.job->base)));
    drop_job(&b);
    caps = info_caps(&g);
    CHECK((caps & POULSBACK_VIDEO_CAP_WEDGED) && (caps & POULSBACK_VIDEO_CAP_RETAINED) &&
          !(caps & POULSBACK_VIDEO_CAP_FW_READY) && g == g0);
    CHECK(poulsback_video_sleep_prepare(&drm) != 0);
    CHECK(!unit_unload());
    caps = info_caps(&g);
    CHECK((caps & POULSBACK_VIDEO_CAP_RETAINED) && g == g0 && job_resources_owned(&a));
}

/* Job preparation after a HOLD. An MMU fault serviced at
 * run_job's Kth lock acquisition (an IRQ in flight just before it), on a page
 * the job does not map, enters
 * HOLD; from then on nothing the bound directory names is flushed to memory
 * (its directory, its RENDEC table with the state PTE, its command pages, the
 * shared RENDEC pages), the unit takes no write past the HOLD's own, and the
 * directory bases still name the bound set. */
static unsigned hold_at, lock_count, hold_at_flush, flush_count, hold_writes, late_flushes;
static bool hold_done;
static u8 hold_bound;
static struct poulsback_msvdx_hw *watched;

static void hold_now(void)
{
    hold_done = true;
    hold_bound = watched->bound;
    REG(MSVDX_MMU_STATUS) = fault_unmapped; /* HOLD even with a job fed */
    REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
    poulsback_video_irq(&drm);
    hold_writes = writes;
}

static void hold_hook(void)
{
    if (!hold_done && hold_at && ++lock_count == hold_at)
        hold_now();
}

static void count_hook(void)
{
    lock_count++;
}

static bool in_page(const struct page *pg, const void *a)
{
    const char *base = pg->data;
    return (const char *)a >= base && (const char *)a < base + PAGE_SIZE;
}

static void late_flush_hook(void *a)
{
    const struct poulsback_msvdx_hw *hw = watched;
    unsigned i;
    bool hit;

    if (!hw)
        return;
    if (!hold_done) {
        if (++flush_count == hold_at_flush)
            hold_now(); /* the IRQ right after this flush */
        return;
    }
    hit = in_page(hw->pd_set[hold_bound], a) || in_page(hw->pt_set[hold_bound], a);
    for (i = 0; !hit && i < MSVDX_SHADOW_CMD_PAGES; i++)
        hit = in_page(hw->cmd_set[hold_bound][i], a);
    for (i = 0; !hit && i < MSVDX_RENDEC_TOTAL_PAGES; i++)
        hit = in_page(hw->rendec_pages[i], a);
    late_flushes += hit;
}

/* A job's run with the HOLD at lock acquisition K, or right after cache
 * flush F (0: none); the number of acquisitions it made (flush_count: its
 * flushes). */
static unsigned run_held(struct poulsback_video *v, struct test_job *t, unsigned k, unsigned f)
{
    struct dma_fence *done;

    watched = &v->hw;
    hold_at = k;
    hold_at_flush = f;
    hold_done = false;
    lock_count = 0;
    flush_count = 0;
    late_flushes = 0;
    mock_before_raw_lock = k || f ? hold_hook : count_hook;
    mock_flush_hook = late_flush_hook;
    done = video_run_job(&t->job->base);
    mock_before_raw_lock = NULL;
    mock_flush_hook = NULL;
    if (!IS_ERR(done))
        dma_fence_put(done);
    return lock_count;
}
static unsigned run_held_at(struct poulsback_video *v, struct test_job *t, unsigned k)
{
    return run_held(v, t, k, 0);
}

static void check_held_prep(struct poulsback_video *v, unsigned k)
{
    u32 bound = v->hw.pd_phys_set[hold_bound];
    CHECK(hold_done && v->state == VIDEO_WEDGED);
    CHECK(writes == hold_writes); /* nothing past the HOLD's mask */
    CHECK(late_flushes == 0);
    CHECK(v->hw.bound == hold_bound && v->hw.msvdx_pd_phys == bound);
    CHECK(REG(MSVDX_MMU_DIR_LIST_BASE0) == bound && REG(MSVDX_MMU_DIR_LIST_BASE3) == bound);
    if (late_flushes || writes != hold_writes)
        fprintf(stderr, "held prep at lock %u: %u late flushes, %u late writes\n", k, late_flushes,
                writes - hold_writes);
}

static void test_prep_after_hold(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned n, m, nf, mf, k, w, i;
    unsigned picks[9];
    u32 *pt, want;

    /* READY: a change of file wipes RENDEC and programs its registers once;
     * the prepared set is bound (all four bases) and becomes the bound one;
     * the next job of that file is prepared in the other set, no RENDEC. */
    make_job(&a, 1);
    w = writes;
    CHECK(v->hw.bound == 0);
    n = run_held_at(v, &a, 0);
    CHECK(v->active_job == a.job && v->hw.bound == 1 &&
          v->hw.msvdx_pd_phys == v->hw.pd_phys_set[1]);
    CHECK(REG(MSVDX_MMU_DIR_LIST_BASE0) == v->hw.pd_phys_set[1] &&
          REG(MSVDX_MMU_DIR_LIST_BASE2) == v->hw.pd_phys_set[1]);
    CHECK(writes_of(w, MSVDX_RENDEC_BASE_ADDR0, false, POULSBACK_VM_MSVDX_RENDEC_A_VA) == 1);
    CHECK(first_of(w, MSVDX_RENDEC_CONTROL0) < first_of(w, MSVDX_MMU_DIR_LIST_BASE0));
    pt = page_address(v->hw.pt_set[1]);
    CHECK(!poulsback_vm_pte(page_to_phys(a.state), 0, &want) && pt[MSVDX_STATE_PT_INDEX] == want);
    CHECK(((u32 *)page_address(v->hw.pd_set[1]))[v->hw.rendec_pde_index] ==
          v->hw.rendec_pde_set[1]);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    drop_job(&a);
    make_job(&b, 1);
    w = writes;
    m = run_held_at(v, &b, 0);
    CHECK(v->active_job == b.job && v->hw.bound == 0 &&
          REG(MSVDX_MMU_DIR_LIST_BASE0) == v->hw.pd_phys_set[0]);
    CHECK(writes_of(w, MSVDX_RENDEC_BASE_ADDR0, true, 0) == 0);
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
    drop_job(&b);
    CHECK(unit_unload());

    /* The first job of a file (the RENDEC wipe's per-page gates and its
     * register gate, then the final admission). */
    picks[0] = 1, picks[1] = 2, picks[2] = 3, picks[3] = 4, picks[4] = n / 2;
    picks[5] = n - 3, picks[6] = n - 2, picks[7] = n - 1, picks[8] = n;
    for (i = 0; i < 9; i++) {
        reboot();
        v = bring_up();
        make_job(&a, 1);
        run_held_at(v, &a, picks[i]);
        check_held_prep(v, picks[i]);
        drop_job(&a);
    }
    /* A HOLD between flushes (an IRQ anywhere in the preparation), in the
     * first job of a file and in the next one of that file. */
    make_job(&a, 1);
    reboot();
    v = bring_up();
    run_held(v, &a, 0, 0);
    nf = flush_count;
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    drop_job(&a);
    make_job(&b, 1);
    run_held(v, &b, 0, 0);
    mf = flush_count;
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
    drop_job(&b);
    CHECK(unit_unload());
    CHECK(nf > MSVDX_RENDEC_TOTAL_PAGES && mf >= 2);
    picks[0] = 1, picks[1] = 2, picks[2] = nf / 2, picks[3] = MSVDX_RENDEC_TOTAL_PAGES;
    picks[4] = MSVDX_RENDEC_TOTAL_PAGES + 1, picks[5] = nf - 2, picks[6] = nf - 1;
    for (i = 0; i < 7; i++) {
        reboot();
        v = bring_up();
        make_job(&a, 1);
        run_held(v, &a, 0, picks[i]);
        check_held_prep(v, picks[i]);
        drop_job(&a);
    }
    for (k = 1; k < mf; k++) {
        reboot();
        v = bring_up();
        make_job(&a, 1);
        run(&a);
        reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
        drop_job(&a);
        make_job(&b, 1);
        run_held(v, &b, 0, k);
        check_held_prep(v, k);
        drop_job(&b);
    }
    /* The next job of the same file (no RENDEC: only the unbound set). */
    for (k = 1; k <= m; k++) {
        reboot();
        v = bring_up();
        make_job(&a, 1);
        run(&a);
        reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
        drop_job(&a);
        make_job(&b, 1);
        run_held_at(v, &b, k);
        check_held_prep(v, k);
        drop_job(&b);
    }
}

/* MMIO writes since W (the route and drain events left out). */
static unsigned mmio_writes_since(unsigned w)
{
    unsigned i, n = 0;
    for (i = w; i < writes && i < MAX_LOG; i++)
        n += log_[i].offset < MOCK_ORDER_ROUTE_OFF;
    return n;
}

/* A fault the IRQ services while system sleep's prepare
 * drains the route (the handler in flight) enters HOLD; the suspend then
 * refuses: no writer stop, reset, clock or power-off write follows the HOLD's
 * mask, the island stays on and the failed job's buffers stay owned. */
static void fault_in_drain(void)
{
    mock_sync_irq_hook = NULL;
    hold_bound = 0;
    REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
    poulsback_video_irq(&drm);
    hold_writes = writes;
}

static void test_sleep_after_drain_hold(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    unsigned offs = mock_power_offs;

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    CHECK(job_resources_owned(&a));
    mock_sync_irq_hook = fault_in_drain;
    CHECK(poulsback_video_sleep_prepare(&drm) != 0);
    mock_sync_irq_hook = NULL;
    CHECK(v->state == VIDEO_WEDGED && v->hw.power_on && mock_power_offs == offs);
    CHECK(mmio_writes_since(hold_writes) == 0);
    CHECK(job_resources_owned(&a) && poulsback_video_held(&drm));
}

/* A HOLD the IRQ enters after reload's unlocked check, at
 * the mask's lock: the reload writes nothing past the HOLD's own mask. */
static void test_reload_mask_after_hold(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;

    make_job(&a, 1);
    run(&a);
    fail_job(v, &a);
    drop_job(&a);
    CHECK(v->needs_reset && v->state == VIDEO_READY);
    make_job(&b, 1);
    /* run_job's first lock, then the reload's mask */
    run_held_at(v, &b, 2);
    CHECK(hold_done && v->state == VIDEO_WEDGED);
    CHECK(writes == hold_writes);
    CHECK(job_resources_owned(&a));
    drop_job(&b);
}

/* The unit's output is INTERRUPT_STATUS & HOST_INTERRUPT_ENABLE; the display
 * controller latches it only on a rising output with the route open, and the
 * handler then runs (gma_irq_handler). An event raised with the output already
 * high, or with the route closed, latches nothing. */
static void msvdx_event(u32 bits)
{
    u32 enable = REG(MSVDX_HOST_INTERRUPT_ENABLE);
    bool was = REG(MSVDX_INTERRUPT_STATUS) & enable;

    REG(MSVDX_INTERRUPT_STATUS) |= bits;
    if (!was && (REG(MSVDX_INTERRUPT_STATUS) & enable) && mock_route_open)
        poulsback_video_irq(&drm);
}

/* Raised after the reload's interrupt enable, before its route opens. */
static u32 route_raise;
static void raise_before_route(void)
{
    CHECK(REG(MSVDX_HOST_INTERRUPT_ENABLE) == MSVDX_IRQ_ENABLE_MASK && !mock_route_open);
    msvdx_event(route_raise);
}

/* A unit with a failed job (its CMD_FAILED needs a reset) and the next job. */
static struct poulsback_video *failed_then_next(struct test_job *a, struct test_job *b)
{
    struct poulsback_video *v;

    mock_route_open = false; /* a fresh device's route is closed */
    v = bring_up();
    make_job(a, 1);
    run(a);
    fail_job(v, a);
    drop_job(a);
    CHECK(v->needs_reset && v->state == VIDEO_READY);
    make_job(b, 1);
    return v;
}

/* CASE 0: an MMU fault pending at the reopen after a CMD_FAILED's reset is the
 * HOLD (-EIO, its fault dump) and the next job is not fed. 1: an MTX bit raised
 * in the window is acknowledged, so a fault after the job is fed latches and is
 * the HOLD at once (without the service the output stays high: no interrupt,
 * the job would wait for its timeout). 2: the first boot's route. */
static void route_open_case(int which)
{
    struct poulsback_video *v;
    struct test_job a, b;
    struct dma_fence *done;
    unsigned w, route, clear;

    route_raise = which == 0 ? MSVDX_IRQ_MMU_FAULT : MSVDX_IRQ_MTX;
    if (which == 2) {
        mock_route_open = false;
        mock_route_on_hook = raise_before_route;
        v = bring_up();
        mock_route_on_hook = NULL;
        CHECK(v->state == VIDEO_READY && !REG(MSVDX_INTERRUPT_STATUS));
        CHECK(unit_unload());
        return;
    }
    v = failed_then_next(&a, &b);
    w = writes;
    mock_route_on_hook = raise_before_route;
    done = video_run_job(&b.job->base);
    mock_route_on_hook = NULL;
    if (which == 0) {
        CHECK(IS_ERR(done));
        if (!IS_ERR(done)) {
            dma_fence_put(done);
            return; /* fed: the unit and its job stay as they are */
        }
        route = first_of(w, MOCK_ORDER_ROUTE_ON);
        clear = first_of(route, MSVDX_INTERRUPT_CLEAR);
        CHECK(route != ~0U && clear != ~0U && log_[clear].value == MSVDX_IRQ_MMU_FAULT);
        CHECK(v->state == VIDEO_WEDGED && v->error == -EIO && v->reset_count == 1);
        CHECK(!REG(MSVDX_COMMS_TO_MTX_WRT)); /* the reload's ring, unfed */
        CHECK(job_resources_owned(&a));
        drop_job(&b);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    CHECK(!IS_ERR(done));
    if (IS_ERR(done))
        return;
    dma_fence_put(done);
    CHECK(v->state == VIDEO_READY && v->active_job == b.job);
    CHECK(!(REG(MSVDX_INTERRUPT_STATUS) & MSVDX_IRQ_MTX));
    CHECK(job_resources_released(&a));
    /* The first command fetch faults (seen on the Dell): it interrupts
     * and, a mapped page, ends the job for a reset. */
    REG(MSVDX_MMU_STATUS) = fault_mapped;
    msvdx_event(0x100U); /* the fault bit of irq=0x00004100 */
    CHECK(v->state == VIDEO_READY && v->needs_reset && v->fault_reset && !v->active_job);
    CHECK(b.job->done->signaled && b.job->done->error == -EIO);
    drop_job(&b);
    CHECK(unit_unload());
}

/* The route's opening names the status it found pending, only
 * with the debug mask's dmesg category; with the mask off nothing. */
static void test_route_open_line(void)
{
    struct poulsback_video *v;
    struct test_job a, b;
    struct dma_fence *done;
    unsigned mask;

    for (mask = 0; mask < 2; mask++) {
        mock_debug_mask = mask ? POULSBACK_DEBUG_DMESG : 0;
        reboot();
        v = failed_then_next(&a, &b);
        route_raise = MSVDX_IRQ_MTX;
        mock_drm_line[0] = 0;
        mock_route_on_hook = raise_before_route;
        done = video_run_job(&b.job->base);
        mock_route_on_hook = NULL;
        CHECK(!IS_ERR(done) && v->active_job == b.job);
        CHECK(!strstr(mock_drm_line, "MSVDX route open") == !mask);
        if (mask)
            CHECK(strstr(mock_drm_line, "pending status 0x00004000") != NULL);
        if (!IS_ERR(done))
            dma_fence_put(done);
        reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
        drop_job(&b);
        CHECK(unit_unload());
    }
    mock_debug_mask = 0;
}

/* A CMD_FAILED whose retain enters HOLD (a failed job's buffers
 * still owned) stops the service: the reply queued behind it stays in the
 * to-host ring, unread, as the HOLD's evidence. */
static void test_failed_retain_stops_service(void)
{
    static struct poulsback_vm stale_vm = {.refs = 1};
    struct poulsback_video *v = bring_up();
    struct test_job a;

    make_job(&a, 1);
    run(&a);
    v->ret_vm = &stale_vm;
    reply(v, MSVDX_FAILED_ID, a.job->fence_val, 0, false);
    reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, 0, false);
    poulsback_video_irq(&drm);
    CHECK(v->state == VIDEO_WEDGED && a.job->done->error == -EIO);
    CHECK(REG(MSVDX_COMMS_TO_HOST_RD) == 3U && REG(MSVDX_COMMS_TO_HOST_WRT) == 6U);
    drop_job(&a);
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* The EMGD and Intel GPL psb_msvdx.c fault path: an MMU fault of a fed
 * job pauses the MMU, clears only the fault bits and fails the job with -EIO,
 * its buffers owned until the next job's reset releases them; that job runs.
 * CASE 0: the fault alone. 1: the firmware's CMD_FAILED and DMA-site HW_PANIC
 * follow (the paused MMU stops its channel): still a reset. 2: a second fault
 * before VIDEO_FAULT_REARM_JOBS completions is HOLD; after them it resets.
 * 3: the reset's writer stop fails: HOLD, nothing released. 4: an unmapped
 * page is HOLD. 5: a page of the job's own space resets. 6: the
 * bound directory's word for that page differs from the space's: HOLD.
 * 7: one requester's fault bit, then another's before the reset (the
 * same event), then the first's again: HOLD. 8: the retain fails (a
 * failed job's buffers still owned): HOLD, no reset reported. */
static void fault_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    static struct poulsback_vm stale_vm = {.refs = 1};
    unsigned w, i;
    u32 *bound_pd;

    make_job(&a, 1);
    run(&a);
    w = writes;
    REG(MSVDX_MMU_STATUS) = fault_mapped;
    if (which == 4)
        REG(MSVDX_MMU_STATUS) = fault_unmapped;
    if (which == 5 || which == 6)
        REG(MSVDX_MMU_STATUS) = fault_job_page;
    if (which == 6) {
        bound_pd = page_address(v->hw.pd_set[v->hw.bound]);
        CHECK(bound_pd[JOB_VA >> 22] == JOB_PDE);
        bound_pd[JOB_VA >> 22] = JOB_PDE + 0x1000U; /* valid, another table */
    }
    if (which == 8)
        v->ret_vm = &stale_vm;
    mock_drm_errors = 0;
    REG(MSVDX_INTERRUPT_STATUS) |= (which == 7 ? 0x100U : MSVDX_IRQ_MMU_FAULT) | MSVDX_IRQ_MTX;
    poulsback_video_irq(&drm);
    CHECK(a.job->done->signaled && a.job->done->error == -EIO && !v->active_job);
    if (which == 4 || which == 6 || which == 8) {
        CHECK(v->state == VIDEO_WEDGED && v->error == -EIO);
        CHECK(!strstr(mock_drm_last_error, "ended the job"));
        drop_job(&a);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    if (which == 7) {
        CHECK(v->state == VIDEO_READY && v->fault_bits == 0x100U);
        w = writes;
        REG(MSVDX_INTERRUPT_STATUS) |= 0x200U;
        poulsback_video_irq(&drm);
        CHECK(v->state == VIDEO_READY && v->fault_bits == 0x300U && v->needs_reset);
        CHECK(strstr(mock_drm_last_error, "after the job's fault") != NULL);
        REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
        poulsback_video_irq(&drm);
        CHECK(v->state == VIDEO_WEDGED && job_resources_owned(&a));
        drop_job(&a);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    CHECK(v->state == VIDEO_READY && v->needs_reset && v->failed_count == 1);
    /* Pause, then the fault bits alone; the MTX bit is serviced too. */
    CHECK(writes_of(w, MSVDX_MMU_CONTROL0, false, MSVDX_MMU_CTRL0_PAUSE) == 1);
    CHECK(writes_of(w, MSVDX_INTERRUPT_CLEAR, false, MSVDX_IRQ_MMU_FAULT) == 1);
    CHECK(!REG(MSVDX_INTERRUPT_STATUS));
    if (which == 1) {
        fail_job(v, &a);
        reply(v, MSVDX_PANIC_ID, panic_dma, 0, true);
        CHECK(v->state == VIDEO_READY && v->needs_reset);
    }
    drop_job(&a);
    CHECK(job_resources_owned(&a));

    make_job(&b, 1);
    dmac_stuck = which == 3;
    if (which == 3) {
        CHECK(IS_ERR(video_run_job(&b.job->base)));
        dmac_stuck = false;
        CHECK(v->state == VIDEO_WEDGED && job_resources_owned(&a));
        drop_job(&b);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    run(&b);
    CHECK(v->reset_count == 1 && !v->fault_reset && v->active_job == b.job);
    CHECK(writes_of(w, MSVDX_MMU_CONTROL0, false, 0) >= 1); /* the reload's unpause */
    CHECK(job_resources_released(&a));
    if (which == 2) {
        /* A repeat before the window has passed: HOLD with the job held. */
        REG(MSVDX_MMU_STATUS) = fault_mapped;
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
        poulsback_video_irq(&drm);
        CHECK(v->state == VIDEO_WEDGED && b.job->done->error == -EIO);
        drop_job(&b);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        reboot();
        /* After VIDEO_FAULT_REARM_JOBS completions a fault resets again. */
        v = bring_up();
        v->fault_rearm = VIDEO_FAULT_REARM_JOBS;
        for (i = 0; i <= VIDEO_FAULT_REARM_JOBS; i++) {
            make_job(&b, 1);
            run(&b);
            if (i == VIDEO_FAULT_REARM_JOBS)
                break;
            /* The firmware took the envelope (the model's MTX reads nothing). */
            REG(MSVDX_COMMS_TO_MTX_RD) = REG(MSVDX_COMMS_TO_MTX_WRT);
            reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
            drop_job(&b);
        }
        CHECK(!v->fault_rearm);
        REG(MSVDX_MMU_STATUS) = fault_mapped;
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
        poulsback_video_irq(&drm);
        CHECK(v->state == VIDEO_READY && v->needs_reset && b.job->done->error == -EIO);
        drop_job(&b);
        CHECK(unit_unload());
        return;
    }
    reply(v, MSVDX_COMPLETED_ID, b.job->fence_val, 0, true);
    CHECK(!v->active_job && b.job->done->signaled && !b.job->done->error);
    CHECK(v->fault_rearm == VIDEO_FAULT_REARM_JOBS - 1);
    drop_job(&b);
    CHECK(job_resources_released(&b));
    CHECK(unit_unload());
}

/* Our firmware's bit-26 pair, a CMD_FAILED then its HW_PANIC; one MTX
 * interrupt for both (TOGETHER) or one each. */
static const u32 bit26 = MSVDX_IRQ_MTX_COMMAND_TIMEOUT;
static void bit26_pair(struct poulsback_video *v, struct test_job *t, u32 panic_word, u32 status,
                       bool together)
{
    reply(v, MSVDX_FAILED_ID, t->job->fence_val, status, !together);
    reply(v, MSVDX_PANIC_ID, panic_word, status, true);
}

/* The firmware took every envelope fed (the model's MTX reads nothing). */
static void mtx_took_all(struct poulsback_video *v)
{
    REG(MSVDX_COMMS_TO_MTX_RD) = REG(MSVDX_COMMS_TO_MTX_WRT);
}

static void complete(struct poulsback_video *v, struct test_job *t)
{
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, t->job->fence_val, 0, true);
}

/* A bit-26 failure is resubmitted: no fence moves and no HOLD until the
 * resubmit, which resets and feeds the whole picture with a new hardware fence;
 * its completion is the job's success. TOGETHER: both replies in one service
 * (the logged runs' order: the panic three words behind, host=36/39). */
static void test_retry_bit26_succeeds(bool together)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned boots_before, w;
    u32 old_fence;

    make_job(&a, 1);
    run(&a);
    old_fence = a.job->fence_val;
    mtx_took_all(v);
    mock_drm_errors = 0;
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, together);
    /* The panic popped with no active job: a reset, not HOLD (the trap). */
    CHECK(v->state == VIDEO_READY && !v->active_job && v->retry_job == a.job);
    CHECK(!a.job->done->signaled && !a.s_fence.finished.error);
    CHECK(v->retry_work.pending && v->needs_reset && v->resubmit.count == 1);
    CHECK(v->failed_count == 0 && a.job->retries == 1 && a.job->retry_queued);
    CHECK(strstr(mock_drm_last_error, "reset and resubmit the picture") != NULL);
    CHECK(job_resources_owned(&a));

    boots_before = boots;
    w = writes;
    CHECK(flush_work(&v->retry_work));
    CHECK(boots == boots_before + 1 && v->reset_count == 1 && !v->needs_reset);
    CHECK(writes_of(w, MSVDX_CONTROL, false, MSVDX_CONTROL_SW_RESET_ALL) == 1);
    CHECK(v->active_job == a.job && !v->retry_job && v->state == VIDEO_READY);
    CHECK(a.job->fence_val != old_fence && a.job->msg_cursor == a.job->msg_count);
    CHECK(get_unaligned_le32(a.job->msgs + 16U) == a.job->fence_val);
    CHECK(REG(MSVDX_COMMS_TO_MTX_WRT) == MSVDX_RENDER_BYTES / 4U);
    CHECK(!a.job->done->signaled && a.job->refed_ns > a.job->failed_ns);

    complete(v, &a);
    CHECK(!v->active_job && a.job->done->signaled && !a.job->done->error);
    /* The cost, CMD_FAILED to the replay's end, in the counters and one line. */
    CHECK(v->resubmit.us_max > 0 && v->resubmit.us_sum == v->resubmit.us_max);
    CHECK(strstr(mock_drm_line, "MSVDX resubmit: picture") != NULL &&
          strstr(mock_drm_line, "completed in") != NULL);
    CHECK(!a.s_fence.finished.error);
    CHECK(v->completed_count == 1 && v->failed_count == 0 && v->resubmit.ok == 1);
    CHECK(v->resubmit.failed == 0 && v->resubmit.run == 1);
    drop_job(&a);
    CHECK(job_resources_released(&a));

    /* The next job takes no reset; a clean first-try completion ends the run. */
    make_job(&b, 1);
    run(&b);
    CHECK(v->reset_count == 1 && v->active_job == b.job);
    complete(v, &b);
    CHECK(v->resubmit.run == 0 && v->completed_count == 2);
    drop_job(&b);
    CHECK(v->state == VIDEO_READY && mock_drm_errors == 1); /* the panic line alone */
    CHECK(unit_unload());
}

/* A picture of N envelopes as the command decoder writes them: only the last asks for a reply. */
static void make_long_job(struct test_job *t, u32 n)
{
    make_job(t, 1);
    kvfree(t->job->msgs);
    t->job->msgs = kvmalloc((size_t)n * MSVDX_RENDER_BYTES, GFP_KERNEL);
    memset(t->job->msgs, 0, (size_t)n * MSVDX_RENDER_BYTES);
    for (u32 i = 0; i < n; i++) {
        u8 *m = t->job->msgs + (size_t)i * MSVDX_RENDER_BYTES;

        put_unaligned_le32(MSVDX_RENDER_BYTES | MSVDX_RENDER_ID << 8 | 20U << 16, m);
        put_unaligned_le32(i + 1U < n ? MSVDX_RENDER_FLAG_NO_RESPONSE : MSVDX_RENDER_FLAG_HOST_INT,
                           m + 28U);
    }
    t->job->msg_count = n;
}

/* A 20-envelope picture: 16 envelopes stay queued, so the next burst is in the
 * ring before the firmware ends the current one. Every 8th envelope but the last
 * asks for an interim reply (HOST_INT, NO_RESPONSE clear); the interim
 * replies feed and never complete the job; the last envelope's reply does. */
static void test_feed_window(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    const u32 n = 20, window = 16U;
    u32 i;

    make_long_job(&a, n);
    run(&a);
    CHECK(a.job->msg_cursor == window && a.job->irq_pending == window / 8U);
    /* The 8th and the 16th ask for an interim reply. */
    for (i = 0; i < n; i++)
        CHECK(get_unaligned_le32(a.job->msgs + (size_t)i * MSVDX_RENDER_BYTES + 28U) ==
              (i == 7U || i == 15U || i + 1U == n ? MSVDX_RENDER_FLAG_HOST_INT
                                                  : MSVDX_RENDER_FLAG_NO_RESPONSE));
    /* The eighth one in the ring asks for the interim reply. */
    CHECK(REG(MSVDX_TO_MTX_RING + 4U * (7U * 8U + 7U)) == MSVDX_RENDER_FLAG_HOST_INT);
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    CHECK(v->active_job == a.job && !a.job->done->signaled);
    CHECK(a.job->acked == 8U && a.job->msg_cursor == n);
    CHECK(a.job->irq_pending == 1U);
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    CHECK(v->active_job == a.job && !a.job->done->signaled);
    CHECK(a.job->acked == 16U && a.job->msg_cursor == n && a.job->irq_pending == 0U);
    complete(v, &a);
    CHECK(!v->active_job && a.job->done->signaled && !a.job->done->error);
    CHECK(v->completed_count == 1 && v->state == VIDEO_READY);
    drop_job(&a);
    CHECK(job_resources_released(&a));
    CHECK(unit_unload());
}

/* The flags of the envelopes FROM to END of a picture that begins the ring, as the unit reads
 * them: every 8th and the last of the 20 ask for a reply. */
static void check_ring_flags(u32 from, u32 end)
{
    for (u32 i = from; i < end; i++)
        CHECK(REG(MSVDX_TO_MTX_RING +
                  4U * ((i * MSVDX_RENDER_BYTES / 4U + 7U) % MSVDX_TO_MTX_WORDS)) ==
              (i == 7U || i == 15U || i == 19U ? MSVDX_RENDER_FLAG_HOST_INT
                                               : MSVDX_RENDER_FLAG_NO_RESPONSE));
}

/* The 20-envelope picture fails by bit 26 after its first interim reply. Its resubmit starts from
 * nothing: the same flags, both interim replies to come, none of them counted yet. */
static void test_retry_feed_window(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    u32 old_fence;

    make_long_job(&a, 20);
    run(&a);
    old_fence = a.job->fence_val;
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, old_fence, 0, true);
    CHECK(a.job->acked == 8U && a.job->irq_pending == 1U && a.job->msg_cursor == 20U);
    mtx_took_all(v);
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(v->retry_job == a.job && !a.job->done->signaled);

    memset(&REG(MSVDX_TO_MTX_RING), 0, MSVDX_TO_MTX_WORDS * 4U);
    CHECK(flush_work(&v->retry_work));
    CHECK(v->active_job == a.job && a.job->fence_val != old_fence);
    CHECK(a.job->msg_cursor == 16U && a.job->irq_pending == 2U && a.job->acked == 0U);
    check_ring_flags(0, 16);
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    CHECK(v->active_job == a.job && !a.job->done->signaled);
    CHECK(a.job->msg_cursor == 20U && a.job->irq_pending == 1U && a.job->acked == 8U);
    check_ring_flags(16, 20);
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, true);
    CHECK(v->active_job == a.job && !a.job->done->signaled && !v->completed_count);
    complete(v, &a);
    CHECK(!v->active_job && a.job->done->signaled && !a.job->done->error);
    CHECK(!a.s_fence.finished.error && v->completed_count == 1 && v->failed_count == 0);
    CHECK(v->resubmit.count == 1 && v->resubmit.ok == 1 && v->state == VIDEO_READY);
    drop_job(&a);
    CHECK(job_resources_released(&a));
    CHECK(unit_unload());
}

/* The submit limits at their edges. Up to MAX_MSGS_LARGE render
 * messages, msg_bytes exactly msg_count of them (a count whose byte size wraps
 * a u32 is refused by the count bound), and a command BO up to the validator's
 * 512 KiB: a larger one is refused before it is read. A job whose shadow fills
 * all MSVDX_SHADOW_CMD_PAGES writes the last command page; the state PTE after
 * it still maps the job's state page. */
static void test_submit_limits(void)
{
    const u32 max = POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE;
    struct poulsback_video_bo ubo = {.handle = 1};
    struct poulsback_video_submit a = {
        .abi = POULSBACK_VIDEO_ABI,
        .cmd_bo_handle = 1,
        .bos = (u64)(uintptr_t)&ubo,
        .bo_count = 1,
        .msg_count = max,
        .msg_bytes = max * MSVDX_RENDER_BYTES,
    };
    struct drm_gem_object cmd_obj = {.refs = 1};
    struct poulsback_video *v;
    struct test_job t;
    struct page *last_page;
    const u8 *last;
    u32 *pt, want, i;
    unsigned reads;

    CHECK(video_submit_args_valid(&a));
    a.msg_bytes -= MSVDX_RENDER_BYTES;
    CHECK(!video_submit_args_valid(&a));
    a.msg_bytes += 2U * MSVDX_RENDER_BYTES;
    CHECK(!video_submit_args_valid(&a));
    a.msg_count = max + 1U;
    CHECK(!video_submit_args_valid(&a));
    CHECK(poulsback_video_submit_ioctl(&drm, &a, NULL) == -EINVAL);
    a.msg_count = (1U << 27) + 1U; /* x 32 wraps to 32 */
    a.msg_bytes = MSVDX_RENDER_BYTES;
    CHECK(!video_submit_args_valid(&a));
    a.msg_count = 1;
    CHECK(video_submit_args_valid(&a));
    a.msg_bytes = 0;
    CHECK(!video_submit_args_valid(&a));
    a.msg_bytes = MSVDX_RENDER_BYTES;

    v = bring_up();
    make_job(&t, 1);
    reads = bo_reads;
    CHECK(video_validate_and_repack(v, t.job, &cmd_obj, 0x61000000U,
                                    MSVDX_VALIDATE_MAX_CMD_BYTES + PAGE_SIZE, &a) == -EINVAL);
    CHECK(bo_reads == reads);
    CHECK(video_validate_and_repack(v, t.job, &cmd_obj, 0x61000000U, MSVDX_VALIDATE_MAX_CMD_BYTES,
                                    &a) == -EIO);
    CHECK(bo_reads == reads + 1U && bo_read_len == MSVDX_VALIDATE_MAX_CMD_BYTES);
    CHECK(POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE == MSVDX_VALIDATE_MAX_CMD_BYTES);

    /* Page I of the command holds I + 1; the job runs from the unbound set. */
    kvfree(t.job->cmd_buf);
    t.job->cmd_buf = kvmalloc(MSVDX_SHADOW_CMD_BYTES, GFP_KERNEL);
    for (i = 0; i < MSVDX_SHADOW_CMD_PAGES; i++)
        memset(t.job->cmd_buf + (size_t)i * PAGE_SIZE, (int)(i + 1U), PAGE_SIZE);
    t.job->cmd_len = MSVDX_SHADOW_CMD_BYTES;
    run(&t);
    CHECK(v->active_job == t.job && v->hw.bound == 1);
    last_page = v->hw.cmd_set[1][MSVDX_SHADOW_CMD_PAGES - 1U];
    last = page_address(last_page);
    CHECK(!memcmp(last, t.job->cmd_buf + MSVDX_SHADOW_CMD_BYTES - PAGE_SIZE, PAGE_SIZE));
    pt = page_address(v->hw.pt_set[1]);
    CHECK(!poulsback_vm_pte(page_to_phys(last_page), 0, &want) &&
          pt[MSVDX_STATE_PT_INDEX - 1U] == want);
    CHECK(!poulsback_vm_pte(page_to_phys(t.state), 0, &want) && pt[MSVDX_STATE_PT_INDEX] == want);
    complete(v, &t);
    CHECK(!v->active_job && t.job->done->signaled && !t.job->done->error);
    drop_job(&t);
    CHECK(job_resources_released(&t));
    CHECK(unit_unload());
}

/* Bit 26 on a picture-start job (FIRST_SLICE) of H.264, VC-1 or MPEG-4: resubmitted like
 * MPEG-2, its state page put back as it was at the first launch (the failed attempt saved over
 * it), and the lines name the codec. A split picture's later part keeps the plain failure path
 * (retry_refused_case 2 and 3: no FIRST_SLICE). */
static void test_retry_bit26_codecs(void)
{
    static const u32 codecs[] = {MSVDX_VALIDATE_CODEC_H264, MSVDX_VALIDATE_CODEC_VC1,
                                 MSVDX_VALIDATE_CODEC_MPEG4};
    static const char *const names[] = {"codec=h264", "codec=vc1", "codec=mpeg4"};
    unsigned k;

    for (k = 0; k < 3; k++) {
        struct poulsback_video *v = bring_up();
        struct test_job a;
        u8 *page;

        make_job(&a, 1);
        a.job->codec = codecs[k];
        a.job->picture_start = true;
        page = page_address(a.state);
        memset(page, 0x11, PAGE_SIZE);
        run(&a);
        mtx_took_all(v);
        /* The failed attempt's saves. */
        memset(page, 0x5a, 0x440);
        mock_drm_errors = 0;
        bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
        CHECK(v->retry_job == a.job && !a.job->done->signaled && v->resubmit.count == 1);
        CHECK(strstr(mock_drm_last_error, "reset and resubmit the picture") != NULL &&
              strstr(mock_drm_last_error, names[k]) != NULL);
        CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
        CHECK(page[0] == 0x11 && page[0x43f] == 0x11 && page[0x440] == 0x11);
        complete(v, &a);
        CHECK(a.job->done->signaled && !a.job->done->error && v->resubmit.ok == 1);
        CHECK(strstr(mock_drm_line, "MSVDX resubmit: picture") != NULL &&
              strstr(mock_drm_line, names[k]) != NULL);
        drop_job(&a);
        CHECK(unit_unload());
    }
}

/* A VC-1 picture that fails with a word of MSVDX_IRQ_VC1_PASSING is resubmitted once. CASE 0 to
 * 3: the resubmit decodes; 4: it fails the same way and the picture ends; 5: it ends with bit 26
 * and goes once more. Refused at once: 6 and 7 another bit in the word; 8 a later part of a
 * picture; 9 and 10 another codec. 11: refused at a HW_PANIC that names a timeout; 12: at one of
 * another word. */
static void retry_vc1_case(int which)
{
    static const u32 words[] = {0x2,        0x4, 0x6, 0x1000, 0x4, 0x4, 0x20000000,
                                0x00700020, 0x4, 0x4, 0x4,    0x4, 0x4};
    const u32 status = words[which];
    struct poulsback_video *v = bring_up();
    struct test_job a;

    make_job(&a, 1);
    a.job->codec = which == 9    ? MSVDX_VALIDATE_CODEC_H264
                   : which == 10 ? MSVDX_VALIDATE_CODEC_MPEG4
                                 : MSVDX_VALIDATE_CODEC_VC1;
    a.job->picture_start = which != 8;
    run(&a);
    mtx_took_all(v);
    reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, true);
    if (which >= 6 && which <= 10)
        CHECK(!v->retry_job && a.job->done->signaled);
    else
        CHECK(v->retry_job == a.job && !a.job->done->signaled);
    reply(v, MSVDX_PANIC_ID, which == 11 ? MSVDX_PANIC_REASON_TIMEOUT : MSVDX_PANIC_REASON_DECODE,
          which == 12 ? 0x2 : status, true);
    if (which >= 6) {
        CHECK(v->state == VIDEO_READY && v->needs_reset && !v->retry_job);
        CHECK(!v->retry_work.pending && v->resubmit.count == 0 && a.job->done->error == -EIO);
    } else {
        CHECK(v->retry_work.pending && v->resubmit.count == 1 && v->resubmit.vc1_run == 1);
        CHECK(flush_work(&v->retry_work) && v->active_job == a.job && v->reset_count == 1);
        if (which == 4) {
            mtx_took_all(v);
            reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, true);
            CHECK(!v->retry_job && a.job->done->error == -EIO && v->resubmit.failed == 1);
            reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, status, true);
            CHECK(v->state == VIDEO_READY && v->resubmit.count == 1 && !v->retry_work.pending);
        } else {
            if (which == 5) {
                mtx_took_all(v);
                bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
                CHECK(v->retry_job == a.job && a.job->retries == 2 && v->resubmit.again == 1);
                CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
            }
            complete(v, &a);
            CHECK(a.job->done->signaled && !a.job->done->error && v->resubmit.ok == 1);
            CHECK(v->failed_count == 0);
        }
    }
    drop_job(&a);
    CHECK(unit_unload());
}

/* The words a VC-1 picture is not resubmitted for, each refused at its CMD_FAILED: none, bit 0
 * beside a passing bit, and bit 26 beside one. */
static void test_retry_vc1_words(void)
{
    static const u32 words[] = {0, 0x1, 0x5, 0x04000004};
    unsigned k;

    for (k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
        struct poulsback_video *v = bring_up();
        struct test_job a;

        make_job(&a, 1);
        a.job->codec = MSVDX_VALIDATE_CODEC_VC1;
        a.job->picture_start = true;
        run(&a);
        mtx_took_all(v);
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, words[k], true);
        CHECK(!v->retry_job && a.job->done->signaled && a.job->done->error == -EIO);
        reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, words[k], true);
        CHECK(v->state == VIDEO_READY && v->resubmit.count == 0 && !v->retry_work.pending);
        drop_job(&a);
        CHECK(unit_unload());
    }
}

/* Bit 26 first, a passing word at the second try: the VC-1 resubmit is for a picture that had
 * none, so this one fails. */
static void test_retry_bit26_then_vc1(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;

    make_job(&a, 1);
    a.job->codec = MSVDX_VALIDATE_CODEC_VC1;
    a.job->picture_start = true;
    run(&a);
    mtx_took_all(v);
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
    CHECK(v->resubmit.run == 1 && v->resubmit.vc1_run == 0);
    mtx_took_all(v);
    reply(v, MSVDX_FAILED_ID, a.job->fence_val, 0x4, true);
    CHECK(!v->retry_job && a.job->done->error == -EIO && v->resubmit.failed == 1);
    reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, 0x4, true);
    CHECK(v->state == VIDEO_READY && v->resubmit.count == 1);
    drop_job(&a);
    CHECK(unit_unload());
}

/* The two classes count their storms apart. FIRST_VC1: three VC-1 pictures in a row fail with 0x4,
 * a fourth is refused, and an MPEG-2 picture that bit 26 ends is still resubmitted. Else three
 * times bit 26, and the VC-1 picture is the one still resubmitted. A clean job clears both. */
static void retry_storm_apart_case(bool first_vc1)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    unsigned k;

    for (k = 0; k < 5; k++) {
        const bool vc1 = k < 4 ? first_vc1 : !first_vc1;
        const u32 status = vc1 ? 0x4 : bit26;

        make_job(&a, 1);
        a.job->codec = vc1 ? MSVDX_VALIDATE_CODEC_VC1 : MSVDX_VALIDATE_CODEC_MPEG2;
        a.job->picture_start = true;
        run(&a);
        mtx_took_all(v);
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, true);
        reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, status, true);
        if (k == 3) {
            CHECK(!v->retry_job && a.job->done->error == -EIO && v->resubmit.storms == 1);
        } else {
            CHECK(v->retry_job == a.job && flush_work(&v->retry_work) && v->active_job == a.job);
            complete(v, &a);
            CHECK(!a.job->done->error);
        }
        drop_job(&a);
    }
    CHECK(v->resubmit.storms == 1 && v->resubmit.ok == 4);
    CHECK(v->resubmit.vc1_run == (first_vc1 ? 3U : 1U) && v->resubmit.run == (first_vc1 ? 1U : 3U));
    make_job(&a, 1);
    run(&a);
    complete(v, &a);
    CHECK(v->resubmit.run == 0 && v->resubmit.vc1_run == 0);
    drop_job(&a);
    CHECK(unit_unload());
}

/* video_replay_every (developer, the replay probe): every Nth completed resubmittable job is
 * replayed once through the resubmit path, its state page put back; a split picture's later part
 * and a replayed job's own completion end normally. */
static void test_replay_every(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    u8 *page;

    video_replay_every = 1;
    make_job(&a, 1);
    a.job->codec = MSVDX_VALIDATE_CODEC_H264;
    a.job->picture_start = true;
    page = page_address(a.state);
    memset(page, 0x22, PAGE_SIZE);
    run(&a);
    memset(page, 0x5a, 0x440);
    complete(v, &a);
    CHECK(v->retry_job == a.job && !v->active_job && !a.job->done->signaled && v->replays == 1);
    CHECK(v->retry_work.pending && v->needs_reset && strstr(mock_drm_line, "codec=h264"));
    CHECK(flush_work(&v->retry_work) && v->active_job == a.job && v->reset_count == 1);
    CHECK(page[0] == 0x22 && page[0x43f] == 0x22);
    complete(v, &a);
    CHECK(!v->active_job && a.job->done->signaled && !a.job->done->error && v->resubmit.ok == 1);
    drop_job(&a);
    /* A split picture's later part (no FIRST_SLICE): not replayed. */
    make_job(&b, 1);
    b.job->codec = MSVDX_VALIDATE_CODEC_H264;
    run(&b);
    complete(v, &b);
    CHECK(!v->retry_job && b.job->done->signaled && !b.job->done->error && v->replays == 1);
    drop_job(&b);
    video_replay_every = 0;
    CHECK(unit_unload());
}

/* Not resubmitted, the plain failure path: CASE 0 bit 26 with another status bit; 1 a
 * decode error of its own (corrupt clip, 0x2); 2 bit 26 on an MPEG-4 job that
 * continues a picture (no FIRST_SLICE); 3 the same on H.264; 4 the HW_PANIC names a timeout, not CTRL_E_DECODE; 5 the
 * HW_PANIC's status differs. Cases 0-3 are refused at the CMD_FAILED, 4 and 5
 * at the HW_PANIC. */
static void retry_refused_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    u32 status = bit26, panic = MSVDX_PANIC_REASON_DECODE;

    make_job(&a, 1);
    if (which == 0)
        status = bit26 | 0x2U;
    if (which == 1)
        status = 0x2U;
    if (which == 2)
        a.job->codec = MSVDX_VALIDATE_CODEC_MPEG4;
    if (which == 3)
        a.job->codec = MSVDX_VALIDATE_CODEC_H264;
    if (which == 4)
        panic = MSVDX_PANIC_REASON_TIMEOUT;
    run(&a);
    if (which == 5) {
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, false);
        reply(v, MSVDX_PANIC_ID, panic, bit26 | 0x2U, true);
    } else if (which == 4) {
        bit26_pair(v, &a, panic, status, true);
    } else {
        /* Refused at the CMD_FAILED itself, which fails the fence there. */
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, true);
        CHECK(!v->retry_job && !v->active_job && a.job->done->error == -EIO);
        reply(v, MSVDX_PANIC_ID, panic, status, true);
    }
    CHECK(v->state == VIDEO_READY && !v->retry_job && !v->retry_work.pending);
    CHECK(v->needs_reset && v->resubmit.count == 0 && v->failed_count == 1);
    CHECK(a.job->done->signaled && a.job->done->error == -EIO && !a.job->retries);
    drop_job(&a);
    CHECK(job_resources_owned(&a));
    make_job(&b, 1);
    run(&b);
    CHECK(v->reset_count == 1 && job_resources_released(&a));
    complete(v, &b);
    drop_job(&b);
    CHECK(unit_unload());
}

/* VIDEO_RETRY_STORM_RUN consecutive jobs each resubmitted: the next bit-26
 * failure takes the plain failure path and counts a storm trip; a clean first-try
 * completion re-arms the resubmit. */
static void test_retry_storm_guard(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job t;
    unsigned i;

    for (i = 0; i < VIDEO_RETRY_STORM_RUN; i++) {
        make_job(&t, 1);
        run(&t);
        bit26_pair(v, &t, MSVDX_PANIC_REASON_DECODE, bit26, true);
        CHECK(v->retry_job == t.job && flush_work(&v->retry_work));
        complete(v, &t);
        CHECK(t.job->done->signaled && !t.job->done->error);
        drop_job(&t);
    }
    CHECK(v->resubmit.run == VIDEO_RETRY_STORM_RUN && v->resubmit.count == VIDEO_RETRY_STORM_RUN);
    make_job(&t, 1);
    run(&t);
    bit26_pair(v, &t, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(!v->retry_job && !v->retry_work.pending && v->resubmit.storms == 1);
    CHECK(t.job->done->error == -EIO && v->failed_count == 1 && v->state == VIDEO_READY);
    drop_job(&t);
    /* Re-armed by a clean job (it takes the owed reset first). */
    make_job(&t, 1);
    run(&t);
    complete(v, &t);
    drop_job(&t);
    CHECK(v->resubmit.run == 0);
    make_job(&t, 1);
    run(&t);
    bit26_pair(v, &t, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(v->retry_job == t.job && flush_work(&v->retry_work));
    complete(v, &t);
    CHECK(!t.job->done->error && v->resubmit.count == VIDEO_RETRY_STORM_RUN + 1);
    drop_job(&t);
    CHECK(v->state == VIDEO_READY && unit_unload());
}

/* The context tag stamped in each envelope (FW_VA_RENDER.context, low byte). */
static u8 stamped_tag(const struct test_job *t)
{
    return (u8)get_unaligned_le32(t->job->msgs + 12U);
}

/* One file and context ID, a codec change between jobs (VA reuses a freed
 * slot's ID): CASE 0 H.264 then MPEG-2, 1 MPEG-2 then H.264. The second job
 * gets a new tag, so the firmware loads the tables CONDITIONAL_SKIP would
 * skip; a third job of the same codec keeps it. */
static void codec_tag_case(int which)
{
    struct poulsback_video *v = bring_up();
    const u32 first = which ? MSVDX_VALIDATE_CODEC_MPEG2 : MSVDX_VALIDATE_CODEC_H264;
    const u32 second = which ? MSVDX_VALIDATE_CODEC_H264 : MSVDX_VALIDATE_CODEC_MPEG2;
    struct test_job a, b, c;
    unsigned reloads = v->switch_reloads;
    u8 tag;

    make_job(&a, 1);
    a.job->codec = first;
    run(&a);
    tag = stamped_tag(&a);
    complete(v, &a);
    drop_job(&a);
    make_job(&b, 1);
    b.job->codec = second;
    run(&b);
    CHECK(v->switch_reloads == reloads && stamped_tag(&b) != tag && stamped_tag(&b));
    tag = stamped_tag(&b);
    complete(v, &b);
    drop_job(&b);
    make_job(&c, 1);
    c.job->codec = second;
    run(&c);
    CHECK(stamped_tag(&c) == tag);
    complete(v, &c);
    drop_job(&c);
    CHECK(v->state == VIDEO_READY && unit_unload());
}

/* A resubmit's reset clears the RENDEC pages before the replay, as every
 * reset does. */
static void test_retry_rendec_wipe(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    u8 *canary = page_address(v->hw.rendec_pages[MSVDX_RENDEC_TOTAL_PAGES - 1]);
    unsigned w;

    make_job(&a, 1);
    run(&a);
    mtx_took_all(v);
    *canary = 0xA5;
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    w = writes;
    CHECK(flush_work(&v->retry_work) && v->active_job == a.job && v->reset_count == 1);
    CHECK(*canary == 0);
    CHECK(writes_of(w, MSVDX_RENDEC_CONTROL0, false, 1U) == 2U);
    complete(v, &a);
    CHECK(a.job->done->signaled && !a.job->done->error);
    drop_job(&a);
    CHECK(v->state == VIDEO_READY && unit_unload());
}

/* A fault whose interrupt never came (the first command fetch after a reset
 * faults on the mapped command page; the firmware's CMD_FAILED and HW_PANIC
 * wait unread). The job's timeout services the pending
 * status as the handler would: CASE 0 a fed job fails with -EIO and the next
 * job resets (no HOLD); 1 the same for a resubmit's replay; 2 nothing pending:
 * HOLD as before; 3 a pending fault on an unmapped page: the service's HOLD.
 * The timeout dump comes before the service; irq_missed counts it. */
static void missed_irq_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;

    make_job(&a, 1);
    run(&a);
    mock_drm_errors = 0;
    if (which == 1) {
        bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
        CHECK(flush_work(&v->retry_work) && v->active_job == a.job && v->reset_count == 1);
    }
    mock_drm_errors = 0;
    if (which != 2) {
        REG(MSVDX_MMU_STATUS) = which == 3 ? fault_unmapped : fault_mapped;
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, 0x100U, false);
        reply(v, MSVDX_PANIC_ID, panic_dma, 0x100U, false);
        REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
    }
    time_out(v, a.job);
    CHECK(a.job->done->signaled && a.job->done->error == -EIO);
    CHECK(v->irq_missed == (which == 2 ? 0U : 1U));
    CHECK(strstr(mock_drm_first_error, "MSVDX job timeout: irq=0x") != NULL);
    if (which >= 2) {
        CHECK(v->state == VIDEO_WEDGED && v->error == (which == 2 ? -ETIMEDOUT : -EIO));
        /* A later job times out on the lost unit. */
        make_job(&b, 1);
        time_out(v, b.job);
        drop_job(&b);
        drop_job(&a);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    CHECK(v->state == VIDEO_READY && v->needs_reset && !v->active_job && !v->retry_job);
    CHECK(strstr(mock_drm_last_error, "reset before the next job") != NULL);
    drop_job(&a);
    make_job(&b, 1);
    run(&b);
    CHECK(v->reset_count == (which == 1 ? 2U : 1U) && v->active_job == b.job);
    CHECK(job_resources_released(&a));
    complete(v, &b);
    CHECK(b.job->done->signaled && !b.job->done->error);
    drop_job(&b);
    CHECK(v->state == VIDEO_READY && unit_unload());
}

/* The fault a reset's first job hits with no interrupt: MMU_STATUS on a page
 * (mapped or not), the firmware's CMD_FAILED and HW_PANIC unread. */
static void missed_fault(struct poulsback_video *v, struct test_job *t, u32 page)
{
    REG(MSVDX_MMU_STATUS) = page;
    reply(v, MSVDX_FAILED_ID, t->job->fence_val, 0x100U, false);
    reply(v, MSVDX_PANIC_ID, panic_dma, 0x100U, false);
    REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
}

/* The post-reset watch: the job a reset preceded (here a resubmit's replay) is
 * polled every VIDEO_WATCH_MS until the unit's first reply. CASE
 * 0: its fault, CMD_FAILED and HW_PANIC pending with no interrupt are serviced
 *    by the watch: the picture fails, the next job resets (watched again), no
 *    HOLD; irq_missed counts it.
 * 1: the replay completes by its interrupt; the watch ends, and the unload
 *    cancels the item still queued.
 * 2: nothing pending: the watch polls again.
 * 3: a job no reset preceded is not watched.
 * 4: a reply that does not end the job (COMPLETED of another fence) ends the watch.
 * 5: nothing ever pending: VIDEO_WATCH_POLLS polls, then it stops.
 * 6: the watch services the fault; the interrupt that comes late finds nothing.
 * 7: the job timeout services the fault first; the watch then does nothing.
 * 8: the watch services the fault first; the job's late timeout is stale.
 * 9: a fault on an unmapped page found by the watch: HOLD, no re-arm. */
static void watch_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned polls = 0, w, errors, cancelled;

    make_job(&a, 1);
    run(&a);
    if (which == 3) {
        CHECK(!v->watch_work.work.pending);
        complete(v, &a);
        drop_job(&a);
        CHECK(unit_unload());
        return;
    }
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
    CHECK(v->watch_work.work.pending && v->watch_fence == a.job->fence_val);
    CHECK(v->watch_work.delay == msecs_to_jiffies(VIDEO_WATCH_MS));
    CHECK(v->watch_left == VIDEO_WATCH_POLLS && v->irq_missed == 0);
    switch (which) {
    case 1:
        complete(v, &a);
        CHECK(a.job->done->signaled && !a.job->done->error && v->watch_left == 0);
        CHECK(v->watch_work.work.pending && v->irq_missed == 0);
        drop_job(&a);
        cancelled = mock_delayed_cancelled;
        CHECK(unit_unload() && mock_delayed_cancelled == cancelled + 1);
        return;
    case 2:
        CHECK(flush_work(&v->watch_work.work) && v->watch_work.work.pending);
        CHECK(v->watch_left == VIDEO_WATCH_POLLS - 1U && v->active_job == a.job);
        break;
    case 4:
        reply(v, MSVDX_COMPLETED_ID, a.job->fence_val - 1U, 0, true);
        CHECK(v->active_job == a.job && v->watch_left == 0 && v->state == VIDEO_READY);
        CHECK(flush_work(&v->watch_work.work) && !v->watch_work.work.pending);
        break;
    case 5:
        while (v->watch_work.work.pending && polls < 2U * VIDEO_WATCH_POLLS) {
            CHECK(flush_work(&v->watch_work.work));
            polls++;
        }
        CHECK(polls == VIDEO_WATCH_POLLS && v->active_job == a.job && v->irq_missed == 0);
        break;
    case 0:
    case 6:
    case 8:
        missed_fault(v, &a, fault_mapped);
        CHECK(flush_work(&v->watch_work.work));
        CHECK(a.job->done->signaled && a.job->done->error == -EIO && v->irq_missed == 1);
        CHECK(v->state == VIDEO_READY && v->needs_reset && !v->active_job);
        CHECK(!v->watch_work.work.pending);
        w = writes;
        errors = mock_drm_errors;
        if (which == 6)
            poulsback_video_irq(&drm);
        if (which == 8)
            time_out(v, a.job);
        CHECK(v->state == VIDEO_READY && v->irq_missed == 1 && mock_drm_errors == errors);
        CHECK(which == 6 || writes == w);
        drop_job(&a);
        make_job(&b, 1);
        run(&b);
        CHECK(v->reset_count == 2 && v->active_job == b.job && v->watch_work.work.pending);
        complete(v, &b);
        CHECK(b.job->done->signaled && !b.job->done->error);
        CHECK(flush_work(&v->watch_work.work) && !v->watch_work.work.pending);
        drop_job(&b);
        CHECK(unit_unload());
        return;
    case 7:
        missed_fault(v, &a, fault_mapped);
        time_out(v, a.job);
        CHECK(a.job->done->signaled && a.job->done->error == -EIO && v->irq_missed == 1);
        w = writes;
        CHECK(flush_work(&v->watch_work.work) && !v->watch_work.work.pending);
        CHECK(writes == w && v->irq_missed == 1 && v->state == VIDEO_READY);
        drop_job(&a);
        CHECK(unit_unload());
        return;
    case 9:
        missed_fault(v, &a, fault_unmapped);
        CHECK(flush_work(&v->watch_work.work) && !v->watch_work.work.pending);
        CHECK(v->state == VIDEO_WEDGED && a.job->done->signaled && a.job->done->error == -EIO);
        drop_job(&a);
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    complete(v, &a);
    CHECK(a.job->done->signaled && !a.job->done->error);
    CHECK(!v->watch_work.work.pending ||
          (flush_work(&v->watch_work.work) && !v->watch_work.work.pending));
    drop_job(&a);
    CHECK(unit_unload());
}

/* A resubmitted picture that bit 26 ends again is resubmitted a second time
 * after VIDEO_RETRY_DELAY_US, past the storm guard (it counts jobs). CASE 0:
 * the second replay completes. 1: a third failure, past the last resubmit,
 * takes the plain failure path: -EIO, its buffers owned until the next job's reset.
 * 2: a HOLD during the pause keeps the picture held and feeds nothing.
 * 3: the job's timeout during the pause is stale; the replay goes ahead. */
static struct poulsback_video_job *pause_job;
static int pause_event;
static void during_retry_pause(void)
{
    struct poulsback_video *v = rcu_dereference(video);

    if (pause_event == 2) {
        REG(MSVDX_MMU_STATUS) = fault_mapped;
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
        poulsback_video_irq(&drm);
    } else if (pause_event == 3) {
        time_out(v, pause_job);
        CHECK(v->state == VIDEO_READY && v->retry_job == pause_job);
        CHECK(!pause_job->done->signaled);
    }
    pause_event = 0;
}

/* A stale timeout services nothing: A completed, B runs with a status pending
 * (a fault on a mapped page) that its interrupt will bring. A's timeout returns A to the scheduler and
 * leaves B, the status and the unit as they were. */
static void test_stale_timeout_no_service(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    unsigned w;

    make_job(&a, 1);
    run(&a);
    complete(v, &a);
    make_job(&b, 1);
    run(&b);
    REG(MSVDX_MMU_STATUS) = fault_mapped;
    REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
    w = writes;
    mock_drm_errors = 0;
    time_out(v, a.job);
    CHECK(v->state == VIDEO_READY && v->active_job == b.job && !b.job->done->signaled);
    CHECK(writes == w && mock_drm_errors == 0 && v->irq_missed == 0);
    drop_job(&a);
    REG(MSVDX_INTERRUPT_STATUS) &= ~0x100U;
    REG(MSVDX_MMU_STATUS) = 0;
    complete(v, &b);
    CHECK(b.job->done->signaled && !b.job->done->error);
    drop_job(&b);
    CHECK(v->state == VIDEO_READY && unit_unload());
}

/* A job's timeout already running (system_wq, outside video_lock) when
 * suspend's quiesce stops the scheduler. The timeout takes the hung job off
 * the pending list and wedges; the job's finished fence must still signal
 * (through its done fence's callback, or at the restart), or its syncobj and
 * reservation waiters block for good. The scheduler is unparked again after
 * the refused suspend. */
static void test_timeout_during_sleep_park(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job a;
    unsigned runs = mock_tdr_runs, parks = mock_sched_parks;

    make_job(&a, 1);
    run(&a);
    sched_begin(v, &a);
    mock_tdr_inflight = &v->sched;
    CHECK(poulsback_video_sleep_prepare(&drm) != 0);
    CHECK(mock_tdr_runs == runs + 1 && !mock_tdr_inflight);
    CHECK(v->state == VIDEO_WEDGED && a.job->done->signaled && a.job->done->error == -EIO);
    CHECK(a.s_fence.finished.signaled);
    CHECK(!v->quiesced && mock_sched_parks == parks + 1 && !mock_sched_parked(&v->sched));
}

/* A quiesce that parks the scheduler before it freed the last finished job, or while that job's
 * timeout still runs: parked, it frees nothing. The UNLOAD frees the job and releases the unit;
 * after a system sleep the unparked scheduler does. */
static void parked_job_case(bool unload, bool timeout)
{
    struct poulsback_video *v = bring_up();
    unsigned cleanups = mock_sched_cleanups;
    struct test_job a;

    make_job(&a, 1);
    run(&a);
    sched_begin(v, &a);
    complete(v, &a);
    CHECK(a.s_fence.finished.signaled && !list_empty(&v->sched.pending_list));
    mock_tdr_inflight = timeout ? &v->sched : NULL;
    if (!unload) {
        mock_sched_looks = &v->sched;
        CHECK(poulsback_video_sleep_prepare(&drm) == 0 && !mock_tdr_inflight);
        CHECK(mock_sched_parked(&v->sched) && mock_sched_cleanups == cleanups);
        poulsback_video_sleep_complete(&drm);
        CHECK(!mock_sched_parked(&v->sched) && list_empty(&v->sched.pending_list));
        CHECK(mock_sched_cleanups == cleanups + 1);
        mock_sched_looks = NULL;
    }
    CHECK(unit_unload() && !mock_tdr_inflight);
    CHECK(mock_sched_cleanups == cleanups + 1 && job_resources_released(&a));
}

/* A job that ends inside its own timeout: its completion waits with no interrupt, the timeout
 * services it, and the done fence wakes the scheduler while the job is off the pending list. The
 * job is freed when the timeout puts it back, without a later job's wake. QUEUED: the scheduler
 * begins the next job and looks again, all before the timeout puts the first one back (its
 * worker was preempted between the two); the next job then really hangs, the next timeout is its
 * own, and the wake after that one frees the job but keeps what the held unit may still use. */
static void timeout_ends_job_case(bool queued)
{
    struct poulsback_video *v = bring_up();
    unsigned cleanups = mock_sched_cleanups;
    struct test_job a, b;

    make_job(&a, 1);
    run(&a);
    sched_begin(v, &a);
    mock_sched_looks = &v->sched;
    if (queued) {
        make_job(&b, 1);
        b.job->base.sched = &v->sched;
        mock_sched_queued = &b.job->base;
    }
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, false);
    mock_tdr_inflight = &v->sched;
    mock_tdr_run();
    CHECK(v->state == VIDEO_READY && v->irq_missed == 1 && v->completed_count == 1);
    CHECK(a.s_fence.finished.signaled && !a.s_fence.finished.error);
    CHECK(mock_sched_cleanups == cleanups + 1 && job_resources_released(&a));
    if (!queued) {
        CHECK(list_empty(&v->sched.pending_list) && !poulsback_sched_running(&v->sched));
        mock_sched_looks = NULL;
        CHECK(unit_unload());
        return;
    }
    CHECK(!mock_sched_queued && v->sched.pending_list.next == &b.job->base.list);
    run(&b);
    b.job->base.parent = b.job->done;
    mock_cb_job = &b.job->base;
    mock_tdr_inflight = &v->sched;
    mock_tdr_run();
    mock_sched_looks = NULL;
    CHECK(v->state == VIDEO_WEDGED && v->error == -ETIMEDOUT);
    CHECK(b.job->done->signaled && b.job->done->error == -EIO && b.s_fence.finished.signaled);
    CHECK(mock_sched_cleanups == cleanups + 2 && list_empty(&v->sched.pending_list));
    CHECK(b.job->held && job_resources_owned(&b));
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

static void retry_twice_case(int which)
{
    struct poulsback_video *v = bring_up();
    struct test_job a, b;
    u64 t0, first;
    unsigned w;

    make_job(&a, 1);
    run(&a);
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    t0 = mock_now_ns;
    CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
    first = mock_now_ns - t0;
    v->resubmit.run = VIDEO_RETRY_STORM_RUN; /* the picture's own run */
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(v->retry_job == a.job && a.job->retries == 2 && v->retry_work.pending);
    CHECK(!a.job->done->signaled && v->failed_count == 0 && v->resubmit.storms == 0);
    CHECK(v->resubmit.count == 2 && v->resubmit.again == 1);
    if (which >= 2) {
        pause_job = a.job;
        pause_event = which;
        mock_on_sleep = during_retry_pause;
    }
    t0 = mock_now_ns;
    w = writes;
    CHECK(flush_work(&v->retry_work));
    mock_on_sleep = NULL;
    CHECK(mock_now_ns - t0 >= (which == 2 ? 0 : first) + VIDEO_RETRY_DELAY_US * 1000U);
    if (which == 2) {
        CHECK(v->state == VIDEO_WEDGED && !v->retry_job && !v->active_job && a.job->held);
        CHECK(a.job->done->signaled && a.job->done->error == -EIO);
        /* No reset and no feed for a held unit. */
        CHECK(writes_of(w, MSVDX_CONTROL, true, 0U) == 0U && v->reset_count == 1);
        drop_job(&a);
        CHECK(job_resources_owned(&a));
        CHECK(!unit_unload() && poulsback_video_held(&drm));
        return;
    }
    CHECK(v->active_job == a.job && v->reset_count == 2);
    if (which != 1) {
        complete(v, &a);
        CHECK(a.job->done->signaled && !a.job->done->error && v->resubmit.ok == 1);
        CHECK(strstr(mock_drm_line, "completed in") && strstr(mock_drm_line, "attempt 3"));
        drop_job(&a);
        CHECK(v->state == VIDEO_READY && unit_unload());
        return;
    }
    bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, bit26, true);
    CHECK(!v->retry_job && !v->retry_work.pending && a.job->done->error == -EIO);
    CHECK(v->state == VIDEO_READY && v->needs_reset);
    CHECK(a.s_fence.finished.error == -EIO);
    CHECK(v->resubmit.failed == 1 && v->resubmit.count == 2 && v->failed_count == 1);
    CHECK(strstr(mock_drm_last_error, "reset before the next job") != NULL);
    drop_job(&a);
    CHECK(job_resources_owned(&a));
    make_job(&b, 1);
    run(&b);
    CHECK(v->reset_count == 3 && job_resources_released(&a));
    complete(v, &b);
    drop_job(&b);
    CHECK(unit_unload());
}

/* The picture a quiesce waits for completes while it sleeps. */
static struct test_job *sleeping_job;
static void complete_while_sleeping(void)
{
    struct poulsback_video *v = rcu_dereference(video);

    if (v->active_job == sleeping_job->job)
        complete(v, sleeping_job);
}

/* Around the resubmit: CASE 0 the HW_PANIC never comes, and the job's timeout
 * takes the plain failure path (no HOLD); 1 a timeout while the resubmit is pending is
 * stale; 2 a DMA-site panic behind the CMD_FAILED is HOLD, which keeps the
 * picture (held, -EIO) and leaves the resubmit nothing; 3 an MMU fault before
 * the resubmit runs: the same HOLD. 4 the quiesce of a system sleep runs the
 * pending resubmit before it waits (the picture fed, its completion awaited). VC1: the same for a
 * VC-1 picture that failed with 0x4. */
static void retry_edge_case(int which, bool vc1)
{
    const u32 status = vc1 ? 0x4 : bit26;
    struct poulsback_video *v = bring_up();
    struct test_job a;
    unsigned w;

    make_job(&a, 1);
    if (vc1) {
        a.job->codec = MSVDX_VALIDATE_CODEC_VC1;
        a.job->picture_start = true;
    }
    run(&a);
    if (which == 0) {
        reply(v, MSVDX_FAILED_ID, a.job->fence_val, status, true);
        CHECK(v->retry_job == a.job && !a.job->done->signaled);
        time_out(v, a.job);
        CHECK(v->state == VIDEO_READY && !v->retry_job && v->needs_reset);
        CHECK(a.job->done->signaled && a.job->done->error == -EIO && v->failed_count == 1);
        drop_job(&a);
        CHECK(job_resources_owned(&a) && unit_unload());
        return;
    }
    if (which == 2) {
        bit26_pair(v, &a, panic_dma, status, true);
    } else {
        bit26_pair(v, &a, MSVDX_PANIC_REASON_DECODE, status, true);
        CHECK(v->retry_job == a.job && v->retry_work.pending);
    }
    if (which == 1) {
        time_out(v, a.job);
        CHECK(v->state == VIDEO_READY && v->retry_job == a.job && !a.job->done->signaled);
        CHECK(flush_work(&v->retry_work) && v->active_job == a.job);
        complete(v, &a);
        CHECK(a.job->done->signaled && !a.job->done->error);
        drop_job(&a);
        CHECK(unit_unload());
        return;
    }
    if (which == 4) {
        sleeping_job = &a;
        mock_on_sleep = complete_while_sleeping;
        CHECK(poulsback_video_sleep_prepare(&drm) == 0 && v->state == VIDEO_READY);
        mock_on_sleep = NULL;
        CHECK(!v->retry_job && !v->active_job && !v->hw.power_on);
        CHECK(a.job->done->signaled && !a.job->done->error && v->resubmit.ok == 1);
        poulsback_video_sleep_complete(&drm);
        drop_job(&a);
        CHECK(job_resources_released(&a) && unit_unload());
        return;
    }
    if (which == 3) {
        REG(MSVDX_MMU_STATUS) = fault_mapped;
        REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
        poulsback_video_irq(&drm);
    }
    CHECK(v->state == VIDEO_WEDGED && !v->retry_job && a.job->held);
    CHECK(a.job->done->signaled && a.job->done->error == -EIO);
    w = writes;
    if (v->retry_work.pending)
        CHECK(flush_work(&v->retry_work));
    CHECK(writes == w && !v->active_job); /* nothing fed to a held unit */
    drop_job(&a);
    CHECK(job_resources_owned(&a));
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* A stream whose every picture fails (CMD_FAILED, then a decode
 * panic: reset before the next job) prints each recoverable line at most a burst
 * per interval, its first occurrence included; a HOLD after them still prints
 * its panic and the HOLD line. */
static void test_corrupt_stream_log(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job t;
    unsigned i;

    mock_ratelimit_reset(3);
    mock_drm_errors = 0;
    for (i = 0; i < 20; i++) {
        make_job(&t, 1);
        run(&t);
        fail_job(v, &t);
        reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, 0, true);
        CHECK(v->state == VIDEO_READY && v->needs_reset && !v->active_job);
        drop_job(&t);
    }
    CHECK(v->reset_count == 19);
    CHECK(strstr(mock_drm_first_error, "after CMD_FAILED; reset before the next job") != NULL);
    CHECK(mock_drm_errors == 3 && mock_ratelimit_suppressed >= 17);
    make_job(&t, 1);
    run(&t);
    reply(v, MSVDX_PANIC_ID, panic_dma, 0, true);
    CHECK(v->state == VIDEO_WEDGED && mock_drm_errors == 5);
    CHECK(strstr(mock_drm_last_error, "entered HOLD") != NULL);
    drop_job(&t);
    CHECK(!unit_unload() && poulsback_video_held(&drm));
    mock_ratelimit_reset(UINT_MAX);
}

/* The client closes its file while drm_sched_main runs the file's last
 * job (popped, so the entity's queue is empty and the close's flush and fini
 * return at once). The entity's memory stays until the job's free_job, a later
 * pass of drm_sched_main than the run_job that completes entity_idle. */
static void test_close_during_run(void)
{
    struct poulsback_video *v = bring_up();
    struct poulsback_vm space = {.refs = 1};
    struct drm_file file = {0};
    struct poulsback_video_file *vf;
    struct test_job t;

    int modules = mock_module_refs;

    file_vm = &space;
    vf = video_file_get(v, &file);
    CHECK(!IS_ERR(vf) && poulsback_file_video(&file) == vf);
    /* The state pins the module and is counted on V until its RCU free. */
    CHECK(mock_module_refs == modules + 1 && atomic_read(&v->file_states) == 1);
    make_job(&t, vf->file_id);
    mock_wait_hook = NULL;
    CHECK(video_file_charge(v, vf, t.job) == 0); /* the submit's admission */
    CHECK(video_push_job(vf, t.job, &file, 0, 0) == 0);
    kfree_watch = vf;
    watched_freed = false;
    run(&t);
    poulsback_video_file_close(&file);
    CHECK(!poulsback_file_video(&file));
    CHECK(!watched_freed); /* complete(&entity->entity_idle) still to come */
    reply(v, MSVDX_COMPLETED_ID, t.job->fence_val, 0, true);
    CHECK(!v->active_job && t.job->done->signaled && !t.job->done->error);
    CHECK(!watched_freed);
    drop_job(&t);
    CHECK(watched_freed && job_resources_released(&t));
    CHECK(mock_module_refs == modules && atomic_read(&v->file_states) == 0);
    kfree_watch = NULL;
    file_vm = NULL;
    CHECK(unit_unload());
}

/* A closed file's state still alive at unload (a killed client's job not yet
 * released) keeps V: nothing frees the scheduler under that job. */
static void test_unload_keeps_closed_state(void)
{
    struct poulsback_video *v = bring_up();
    struct poulsback_vm space = {.refs = 1};
    struct drm_file file = {0};
    struct poulsback_video_file *vf;
    struct test_job t;

    file_vm = &space;
    vf = video_file_get(v, &file);
    make_job(&t, vf->file_id);
    mock_wait_hook = NULL;
    CHECK(video_file_charge(v, vf, t.job) == 0);
    CHECK(video_push_job(vf, t.job, &file, 0, 0) == 0);
    poulsback_video_file_close(&file);
    CHECK(list_empty(&v->files) && atomic_read(&v->file_states) == 1);
    CHECK(!unit_unload() && strstr(mock_drm_last_error, "states=1"));
    file_vm = NULL;
}

/* The per-file bound on what queued jobs hold. */
static struct poulsback_video *bound_v;
static struct test_job *bound_done;
static long wait_signal(void)
{
    return -ERESTARTSYS;
}
static long wait_release(void)
{
    run(bound_done);
    reply(bound_v, MSVDX_COMPLETED_ID, bound_done->job->fence_val, 0, true);
    drop_job(bound_done);
    return 0;
}
static long wait_hold(void)
{
    video_wedge(bound_v, -EIO);
    return 0;
}

static void test_file_queue_bound(void)
{
    struct poulsback_video *v = bring_up();
    struct poulsback_vm space = {.refs = 1};
    struct drm_file file = {0};
    struct poulsback_video_file *vf;
    struct test_job a, b, c, d;
    unsigned wakeups;

    file_vm = &space;
    bound_v = v;
    vf = video_file_get(v, &file);
    make_job(&a, vf->file_id);
    a.job->cmd_len = 3U << 20; /* the charge only reads the length */
    mock_wait_hook = NULL;     /* an empty queue never waits */
    CHECK(video_file_charge(v, vf, a.job) == 0 && a.job->file == vf);
    CHECK(vf->queued == a.job->charge && a.job->charge > (3U << 20));
    a.job->cmd_len = 64; /* what the unit is fed */
    CHECK(video_push_job(vf, a.job, &file, 0, 0) == 0);

    make_job(&b, vf->file_id);
    b.job->cmd_len = 2U << 20;
    mock_wait_hook = wait_signal;
    CHECK(video_file_charge(v, vf, b.job) == -ERESTARTSYS);
    CHECK(!b.job->file && vf->queued == a.job->charge);

    bound_done = &a;
    mock_wait_hook = wait_release;
    wakeups = mock_wakeups;
    CHECK(video_file_charge(v, vf, b.job) == 0 && b.job->file == vf);
    CHECK(mock_wakeups == wakeups + 1 && vf->queued == b.job->charge);

    make_job(&c, vf->file_id); /* fits beside b: no wait */
    mock_wait_hook = NULL;
    CHECK(video_file_charge(v, vf, c.job) == 0 && vf->queued == b.job->charge + c.job->charge);

    make_job(&d, vf->file_id);
    d.job->cmd_len = 3U << 20;
    mock_wait_hook = wait_hold;
    CHECK(video_file_charge(v, vf, d.job) == -EIO && !d.job->file);
    mock_wait_hook = NULL;

    video_job_release(b.job);
    video_job_release(c.job);
    video_job_release(d.job);
    CHECK(vf->queued == 0);
    kfree_watch = vf;
    watched_freed = false;
    poulsback_video_file_close(&file);
    CHECK(watched_freed);
    kfree_watch = NULL;
    file_vm = NULL;
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* SUBMIT from the client's arguments. Its picture is one MPEG-2 slice of 64x64: BO 1 holds the
 * command stream, its descriptors and its message, one page each, 2 the bitstream, 3 is the target
 * surface, 4 a BO the picture does not name. */
#define BITSTREAM_VA 0x61000000U
#define SURFACE_VA 0x62000000U
#define SPARE_VA 0x63000000U

static bool rendec_words(struct msvdx_cmd_writer *w, u32 reg, const u32 *words, u32 n)
{
    bool ok = msvdx_cmd_rendec_chunk_begin(w, reg);

    while (n--)
        ok = ok && msvdx_cmd_rendec_put(w, *words++);
    return ok && msvdx_cmd_rendec_chunk_end(w);
}

/* The picture's rows: 512 bytes, or 1280, which only some chips decode. */
static bool rows_1280;

static void build_picture(u8 *cmd)
{
    const struct msvdx_cmd_layout layout = {cmd, JOB_VA, PAGE_SIZE, PAGE_SIZE, 8, 2 * PAGE_SIZE, 1};
    const u32 entropy = 0x0bU, size = 63U << 12 | 63U, luma = SURFACE_VA;
    const u32 chroma = SURFACE_VA + (rows_1280 ? 1280U : 512U) * 64U;
    /* OPERATING_MODE: the rows, MPEG-2 */
    const u32 mode = (rows_1280 ? 2U : 4U) << 24 | 1U << 20 | 3U << 16 | 1U << 13 | 1U << 12;
    const u32 frame[] = {size, size, mode, luma, chroma, luma, luma}, range_map[] = {luma, chroma};
    const u32 geometry[] = {3, 3, 0, 0, 0x13, 1};
    struct msvdx_cmd_writer w;
    u32 refs[32], i;

    for (i = 0; i < ARRAY_SIZE(refs); i++)
        refs[i] = i & 1 ? chroma : luma;
    CHECK(msvdx_cmd_init(&w, &layout) && msvdx_cmd_begin_slice_raw(&w));
    CHECK(msvdx_cmd_bitstream_begin(&w, BITSTREAM_VA, 128, 0, 0));
    /* The geometry of a 64x64 frame picture, its one slice from row 0. */
    CHECK(msvdx_cmd_reg_begin(&w, 0) && msvdx_cmd_reg_put(&w, 0x0480080cU, entropy) &&
          msvdx_cmd_reg_put(&w, 0x04800e0cU, 3U << 1) &&
          msvdx_cmd_reg_put(&w, 0x04800e10U, 0x0001ffffU) &&
          msvdx_cmd_reg_put(&w, 0x04800e14U, 1U << 16) && msvdx_cmd_reg_end(&w));
    CHECK(msvdx_cmd_rendec_begin(&w) && rendec_words(&w, 0x0810, &entropy, 1) &&
          rendec_words(&w, 0x0e50, geometry, ARRAY_SIZE(geometry)) &&
          rendec_words(&w, 0x1000, frame, ARRAY_SIZE(frame)) &&
          rendec_words(&w, 0x1028, range_map, ARRAY_SIZE(range_map)) &&
          rendec_words(&w, 0x1100, refs, ARRAY_SIZE(refs)) && msvdx_cmd_rendec_end(&w));
    CHECK(msvdx_cmd_end_slice(&w, 1, mode, 0, 0x0303, 0) &&
          msvdx_cmd_finalize_picture(&w, true) == 1);
}

static void client_open(struct client *c)
{
    static const struct {
        u32 va, size, flags;
    } bos[] = {
        {JOB_VA, 3 * PAGE_SIZE, 0},
        {BITSTREAM_VA, PAGE_SIZE, 0},
        {SURFACE_VA, 1280 * 96, POULSBACK_VIDEO_BO_WRITE},
        {SPARE_VA, PAGE_SIZE, 0},
    };
    unsigned i;

    memset(c, 0, sizeof(*c));
    c->vm.refs = 1;
    file_vm = &c->vm;
    for (i = 0; i < ARRAY_SIZE(bos); i++) {
        bo_init(&c->bo[i].obj, 0);
        c->bo[i].va = bos[i].va;
        c->bo[i].size = bos[i].size;
        c->list[i] = (struct poulsback_video_bo){i + 1, bos[i].flags};
    }
    c->list[i] = c->list[i - 1]; /* past bo_count: BO 4 again */
    c->bo[0].obj.bytes = c->cmd;
    build_picture(c->cmd);
    c->args = (struct poulsback_video_submit){
        .abi = POULSBACK_VIDEO_ABI,
        .cmd_bo_handle = 1,
        .msg_offset = 2 * PAGE_SIZE,
        .msg_count = 1,
        .msg_bytes = MSVDX_RENDER_BYTES,
        .bo_count = ARRAY_SIZE(bos),
        .bos = (uintptr_t)c->list,
    };
}

static int submit(struct client *c)
{
    struct poulsback_video_submit args = c->args;

    return poulsback_video_submit_ioctl(&drm, &args, &c->file);
}

/* The job the last accepted submit queued. */
static struct test_job queued_job(void)
{
    return (struct test_job){.job =
                                 container_of(mock_sched_pushed, struct poulsback_video_job, base)};
}

/* The running queued job's completion and its free_job. */
static void end_queued(struct poulsback_video *v, struct test_job *t)
{
    CHECK(v->active_job == t->job);
    sched_begin(v, t);
    complete(v, t);
    CHECK(t->job->base.s_fence->finished.signaled && !t->job->base.s_fence->finished.error);
    list_del_init(&t->job->base.list);
    drop_job(t);
}

/* What a submit may hold only until it is refused or its job is released. */
struct ledger {
    int heap, space, bos, syncobjs, in_fence, file_states, modules;
    unsigned kv, pages, finished, entered, locked, charge;
};
static struct ledger ledger(const struct client *c)
{
    const struct poulsback_video_file *vf = c->file.driver_priv;
    const struct poulsback_video *v = rcu_dereference(video);

    return (struct ledger){
        .heap = heap_live,
        .space = c->vm.refs - (v && v->pd_vm == &c->vm),
        .bos = c->bo[0].obj.refs + c->bo[1].obj.refs + c->bo[2].obj.refs + c->bo[3].obj.refs,
        .syncobjs = mock_syncobjs[0].refs + mock_syncobjs[1].refs,
        .in_fence = mock_syncobjs[0].fence ? mock_syncobjs[0].fence->refs : 0,
        .file_states = v ? atomic_read(&v->file_states) : 0,
        .modules = mock_module_refs,
        .kv = mock_kv_live,
        .pages = mock_pages_live,
        .finished = mock_finished_live,
        .entered = mock_dev_entered,
        .locked = mock_resv_locked,
        .charge = vf ? vf->queued : 0,
    };
}
static bool same(struct ledger a, struct ledger b)
{
    return !memcmp(&a, &b, sizeof(a));
}

/* C's submit is refused with ERR, queues nothing and leaves what was held before. */
static void refused(struct client *c, int err, const char *what)
{
    const struct drm_sched_job *pushed = mock_sched_pushed;
    struct ledger before = ledger(c);
    int ret = submit(c);
    bool ok = ret == err && mock_sched_pushed == pushed && same(before, ledger(c));

    CHECK(ok);
    if (!ok)
        fprintf(stderr, "refused submit, %s: %d\n", what, ret);
}

/* A legal submit: each BO is referenced and synchronized as listed, the in-syncobj's fence is
 * waited for and the out-syncobj holds the job's end. The client rewrites its command BO after the
 * ioctl and closes its file: the unit is fed the kernel's copy, from the kernel's addresses. The
 * job's release gives back the rest. */
static void test_submit_accepted(void)
{
    struct poulsback_video *v = bring_up();
    static struct client c;
    static u8 copy[PAGE_SIZE];
    struct dma_fence in = {.refs = 1}, *out;
    struct ledger before;
    struct msvdx_message m;
    struct test_job t;
    u8 fed[MSVDX_RENDER_BYTES];
    unsigned i;

    client_open(&c);
    mock_syncobjs[0].fence = &in;
    before = ledger(&c);
    c.args.in_syncobj = 1;
    c.args.out_syncobj = 2;
    CHECK(submit(&c) == 0);
    t = queued_job();
    out = mock_syncobjs[1].fence;
    CHECK(out == &t.job->base.s_fence->finished && !out->signaled);
    CHECK(t.job->base.dependencies.dep == &in);
    for (i = 0; i < ARRAY_SIZE(c.bo); i++) {
        const struct drm_gem_object *obj = &c.bo[i].obj;

        CHECK(obj->refs == 1 && obj->resv->fence == out && !obj->resv->locked);
        CHECK(obj->resv->usage == (i == 2 ? DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ));
    }
    CHECK(poulsback_file_video(&c.file)->queued == t.job->charge && t.job->charge);

    CHECK(t.job->cmd_len <= PAGE_SIZE);
    memcpy(copy, t.job->cmd_buf, t.job->cmd_len);
    memset(c.cmd, 0xff, sizeof(c.cmd));
    run(&t);
    poulsback_video_file_close(&c.file);
    CHECK(!memcmp(page_address(v->hw.cmd_set[v->hw.bound][0]), copy, sizeof(copy)));
    for (i = 0; i < MSVDX_RENDER_BYTES; i += 4)
        put_unaligned_le32(REG(MSVDX_TO_MTX_RING + i), fed + i);
    CHECK(msvdx_message_decode(fed, sizeof(fed), MSVDX_HOST_TO_MTX, &m) == MSVDX_OK &&
          m.message_id == MSVDX_RENDER_ID);
    CHECK(m.payload.render.lldma_address - POULSBACK_VM_MSVDX_CMD_VA < t.job->cmd_len);
    CHECK(m.payload.render.fence_value == t.job->fence_val &&
          m.payload.render.mmu_ptd == v->hw.msvdx_pd_phys);

    end_queued(v, &t);
    CHECK(out->signaled && !out->error); /* the syncobj keeps it past the job */
    dma_fence_put(out);
    mock_syncobjs[1].fence = NULL;
    CHECK(same(before, ledger(&c)));
    mock_syncobjs[0].fence = NULL;
    file_vm = NULL;
    CHECK(unit_unload());
}

/* One word of a legal submit changed. */
static void test_submit_refused(void)
{
#define WORD(field) offsetof(struct client, field)
    static const struct {
        const char *name;
        size_t word;
        u32 value;
        int err;
    } rows[] = {
        {"ABI", WORD(args.abi), POULSBACK_VIDEO_ABI + 1, -EINVAL},
        {"flags", WORD(args.flags), 1, -EINVAL},
        {"reserved word", WORD(args.reserved[3]), 1, -EINVAL},
        {"context past 8 bits", WORD(args.context_id), 0x100, -EINVAL},
        {"no command BO", WORD(args.cmd_bo_handle), 0, -EINVAL},
        {"command BO not listed", WORD(args.cmd_bo_handle), 5, -EINVAL},
        {"no BO list", WORD(args.bos), 0, -EINVAL},
        {"unmapped BO list", WORD(args.bos), 16, -EFAULT},
        {"no BO", WORD(args.bo_count), 0, -EINVAL},
        {"too many BOs", WORD(args.bo_count), POULSBACK_VIDEO_SUBMIT_MAX_BOS + 1, -EINVAL},
        {"BO listed twice", WORD(args.bo_count), 5, -EINVAL},
        {"unknown BO", WORD(list[3].handle), 5, -ENOENT},
        {"unknown BO flag", WORD(list[3].flags), 2, -EINVAL},
        {"BO of another class", WORD(bo[3].va), 0x34000000U, -EINVAL},
        {"BO past its class", WORD(bo[3].size), 0x70000000U, -EINVAL},
        {"BO above 4 GiB", WORD(bo[3].va) + 4, 1, -EINVAL},
        {"target listed for reading", WORD(list[2].flags), 0, -EINVAL},
        {"target smaller than the picture", WORD(bo[2].size), PAGE_SIZE, -EINVAL},
        {"message misaligned", WORD(args.msg_offset), 2 * PAGE_SIZE + 2, -EINVAL},
        {"message past the command BO", WORD(args.msg_offset), 3 * PAGE_SIZE, -EINVAL},
        {"message offset wraps", WORD(args.msg_offset), 0xfffffffcU, -EINVAL},
        {"no message there", WORD(args.msg_offset), 0, -EINVAL},
        {"unknown in-syncobj", WORD(args.in_syncobj), 3, -ENOENT},
        {"in-syncobj without a fence", WORD(args.in_syncobj), 1, -EINVAL},
        {"unknown out-syncobj", WORD(args.out_syncobj), 3, -ENOENT},
        {"unreadable command BO", WORD(bo[0].obj.bytes), 0, -EIO},
    };
#undef WORD
    struct poulsback_video *v = bring_up();
    static struct client legal, c;
    struct test_job t;
    unsigned i, w;

    /* The file has its video state and its context's page already. */
    client_open(&c);
    CHECK(submit(&c) == 0);
    t = queued_job();
    drop_job(&t);
    legal = c;
    w = writes;
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        memcpy((char *)&c + rows[i].word, &rows[i].value, sizeof(rows[i].value));
        if (rows[i].word == offsetof(struct client, args.bos))
            c.args.bos = rows[i].value; /* a 64-bit host's pointer has a high word too */
        else if (rows[i].word == offsetof(struct client, bo[0].obj.bytes))
            c.bo[0].obj.bytes = NULL;
        refused(&c, rows[i].err, rows[i].name);
        c = legal;
    }
    CHECK(writes == w && v->state == VIDEO_READY); /* none reached the unit */
    CHECK(submit(&c) == 0);
    t = queued_job();
    drop_job(&t);
    poulsback_video_file_close(&c.file);
    file_vm = NULL;
    CHECK(unit_unload());
}

/* The one fence in one BO's reservation that a picture waits for: a reader's on the picture's
 * target, a writer's on every BO, neither once signalled or of the file's own entity. */
static void test_submit_waits(void)
{
    static struct client c;
    unsigned i;

    bring_up();
    client_open(&c);
    for (i = 0; i < 8 * ARRAY_SIZE(c.bo); i++) {
        const bool own = i & 1U, signaled = i & 2U, reads = i & 4U;
        struct dma_fence held = {.refs = 1, .signaled = signaled};
        struct dma_resv *resv = c.bo[i / 8].obj.resv;
        struct test_job t;

        if (own) /* the first submit made the file's state */
            held.context = poulsback_file_video(&c.file)->entity.fence_context + 1U;
        resv->held = &held;
        resv->held_usage = reads ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
        CHECK(submit(&c) == 0);
        t = queued_job();
        CHECK(t.job->base.dependencies.dep ==
              (own || signaled || (reads && i / 8 != 2) ? NULL : &held));
        drop_job(&t);
        CHECK(held.refs == 1);
        resv->held = NULL;
    }
    poulsback_video_file_close(&c.file);
    file_vm = NULL;
    CHECK(unit_unload());
}

/* Where a listed BO may lie, by core: the images' range only without a 2D core, up to its last page
 * and not over the guard. A picture decoded there is mapped in the unit's directory. */
static void test_submit_ranges(void)
{
    static const struct poulsback_gpu sgx545_gpu = {.layout = &poulsback_vm_sgx545};
    static const struct {
        u64 va, size;
        bool sgx535, sgx545;
    } rows[] = {
        {SPARE_VA, PAGE_SIZE, true, true},
        {0xcfffe000U, PAGE_SIZE, true, true},
        {0xcfffe000U, 2 * PAGE_SIZE, false, false}, /* the general class's guard */
        {0xd0000000U, PAGE_SIZE, false, false},     /* the 2D scratch page */
        {0xd0001000U, PAGE_SIZE, false, false},     /* SGX535's images */
        {0x50000000U, PAGE_SIZE, false, false},     /* its depth buffers */
        {0xeffff000U, 2 * PAGE_SIZE, false, false},
        {0xf0000000U, PAGE_SIZE, false, true},
        {0xffffe000U, PAGE_SIZE, false, true},
        {0xffffe000U, 2 * PAGE_SIZE, false, false}, /* the last page stays unmapped */
        {0xfffff000U, PAGE_SIZE, false, false},
        {0xf0000000U, 0xffffffffU, false, false},
        {0x1f0000000U, PAGE_SIZE, false, false},
    };
    struct poulsback_video *v = bring_up();
    static struct client c;
    struct test_job t;
    unsigned i, core;

    for (core = 0; core < 2; core++) {
        mock_gpu = core ? &sgx545_gpu : &sgx535_gpu;
        for (i = 0; i < ARRAY_SIZE(rows); i++) {
            client_open(&c);
            /* The file has its video state and its context's page already. */
            CHECK(submit(&c) == 0);
            t = queued_job();
            drop_job(&t);
            c.bo[3].va = rows[i].va;
            c.bo[3].size = rows[i].size;
            if (core ? rows[i].sgx545 : rows[i].sgx535) {
                CHECK(submit(&c) == 0);
                t = queued_job();
                drop_job(&t);
            } else {
                refused(&c, -EINVAL, "range");
            }
            poulsback_video_file_close(&c.file);
        }
    }
    mock_gpu = &sgx535_gpu;
    CHECK(v->state == VIDEO_READY);
    file_vm = NULL;
    CHECK(unit_unload());
}

/* Each allocation of a file's first submit, then each call from the scheduler's job to the last
 * BO's dependencies, fails once: the errno, no charge, and nothing left at the file's close. */
static void submit_fault_case(unsigned *fail_in, int err)
{
    static struct client c;
    struct dma_fence in = {.refs = 1}, held = {.refs = 1};
    unsigned n;

    bring_up();
    mock_syncobjs[0].fence = &in;
    for (n = 1;; n++) {
        const struct poulsback_video_file *vf;
        struct ledger before;
        struct test_job t;
        bool done;
        int ret;

        client_open(&c);
        c.bo[3].obj.resv->held = &held; /* a writer's */
        c.args.in_syncobj = 1;
        c.args.out_syncobj = 2;
        before = ledger(&c);
        *fail_in = n;
        ret = submit(&c);
        done = *fail_in; /* past the last one */
        *fail_in = 0;
        CHECK(ret == (done ? 0 : err));
        if (!ret) {
            t = queued_job();
            drop_job(&t);
            dma_fence_put(mock_syncobjs[1].fence);
            mock_syncobjs[1].fence = NULL;
        }
        vf = poulsback_file_video(&c.file);
        CHECK(!vf || !vf->queued);
        poulsback_video_file_close(&c.file);
        CHECK(same(before, ledger(&c)) && held.refs == 1);
        if (done || ret != err)
            break;
    }
    CHECK(n > 8);
    mock_syncobjs[0].fence = NULL;
    file_vm = NULL;
    CHECK(unit_unload());
}

/* The first load fails after the unit's reset: HOLD at once, no route opened, and the next use boots
 * nothing. */
static void test_first_load_fails(void)
{
    struct poulsback_video *v;
    unsigned w, booted = boots;

    memset(regs, 0, sizeof(regs));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    mock_route_open = false;
    boot_error = -ETIMEDOUT;
    v = video_ensure_init(&drm, false, false);
    boot_error = 0;
    CHECK(!IS_ERR(v) && v->state == VIDEO_WEDGED && !v->hw.fw_ready && !mock_route_open);
    w = writes;
    CHECK(video_ensure_init(&drm, false, false) == v && v->state == VIDEO_WEDGED);
    CHECK(writes == w && boots == booted && poulsback_video_held(&drm));
    CHECK(!unit_unload());
}

/* A unit that is gone from the Nth read of its first load (0), a resume (1) or a suspend (2) on: HOLD,
 * which does not even mask its interrupt, and nothing touches it afterwards: no interrupt, sleep,
 * resume, use or unload. */
static void test_unit_gone(int which)
{
    unsigned n;

    for (n = 1; n < 200; n++) {
        struct poulsback_video *v;
        bool reached;
        int ret = 0;

        reboot();
        memset(regs, 0, sizeof(regs));
        REG(MSVDX_CORE_ID) = 0x0303807fU;
        v = which ? bring_up() : NULL;
        if (which == 1)
            CHECK(!poulsback_video_sleep_prepare(&drm) && !poulsback_video_sleep_suspend(&drm));
        gone_masked = false;
        gone_in = which ? n : n + 2U; /* the probe's two reads refuse without a HOLD */
        if (which == 0)
            v = video_ensure_init(&drm, false, false);
        else if (which == 1)
            ret = poulsback_video_sleep_resume(&drm, 0);
        else
            ret = poulsback_video_sleep_prepare(&drm);
        reached = unit_gone;
        gone_in = 0;
        if (reached && v->hw.gone) {
            CHECK(v->state == VIDEO_WEDGED && !v->hw.fw_ready && (!which || ret) && !gone_masked);
            gone_touches = 0;
            poulsback_video_irq(&drm);
            CHECK(poulsback_video_sleep_prepare(&drm) && poulsback_video_sleep_suspend(&drm));
            (void)poulsback_video_sleep_resume(&drm, 0);
            poulsback_video_sleep_complete(&drm);
            CHECK(video_ensure_init(&drm, false, false) == v && !unit_unload());
            CHECK(!gone_touches);
        }
        unit_gone = false;
        if (!reached)
            break;
    }
    CHECK(n > 20 && n < 200);
    reboot();
}

/* What a legal submit is refused for: a removed device, a unit that does not answer
 * (the next submit probes again), a signal or a HOLD while the file's queue is full, a
 * file without a space, and the HOLD from then on, for a new file too. */
static void test_submit_unavailable(void)
{
    static struct client c, other;
    struct poulsback_video_file *vf;
    struct test_job t;
    u32 more;

    memset(regs, 0, sizeof(regs));
    client_open(&c);
    mock_unplugged = true;
    refused(&c, -ENODEV, "removed device");
    mock_unplugged = false;
    refused(&c, -EIO, "unit without a core ID");
    CHECK(!rcu_dereference(video));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    CHECK(submit(&c) == 0);
    t = queued_job();
    vf = t.job->file;
    rcu_dereference(video)->hw.fw_ready = false;
    refused(&c, -EIO, "firmware not ready");
    rcu_dereference(video)->hw.fw_ready = true;

    more = VIDEO_FILE_QUEUE_BYTES - vf->queued;
    vf->queued += more; /* as of more queued jobs */
    mock_wait_hook = wait_signal;
    refused(&c, -ERESTARTSYS, "signal at a full queue");
    client_open(&other);
    file_vm = NULL;
    refused(&other, -ENODEV, "file without a space");

    file_vm = &c.vm;
    bound_v = rcu_dereference(video);
    mock_wait_hook = wait_hold;
    CHECK(submit(&c) == -EIO && poulsback_video_held(&drm));
    mock_wait_hook = NULL;
    CHECK(vf->queued == VIDEO_FILE_QUEUE_BYTES);
    vf->queued -= more;
    refused(&c, -EIO, "HOLD");
    file_vm = &other.vm;
    refused(&other, -EIO, "HOLD, new file");
    CHECK(!poulsback_file_video(&other.file));

    /* The job queued before the HOLD never reaches the unit. */
    CHECK(IS_ERR(video_run_job(&t.job->base)));
    drop_job(&t);
    CHECK(!c.bo[0].obj.refs && !vf->queued);
    poulsback_video_file_close(&c.file);
    file_vm = NULL;
    CHECK(!unit_unload());
}

/* The codec state page the unit's directory maps: zeroed for a new (file, context), the same with
 * its content for a later job of it, never another context's or file's. */
static u8 *run_state_page(struct poulsback_video *v, struct client *c, u32 context)
{
    struct test_job t;
    u8 *state;
    u32 pte;

    file_vm = &c->vm;
    c->args.context_id = context;
    CHECK(submit(c) == 0);
    t = queued_job();
    state = page_address(t.job->state_page);
    CHECK(!poulsback_vm_pte(page_to_phys(t.job->state_page), 0, &pte));
    run(&t);
    end_queued(v, &t);
    CHECK(((u32 *)page_address(v->hw.pt_set[v->hw.bound]))[MSVDX_STATE_PT_INDEX] == pte);
    return state;
}

static void test_submit_state_page(void)
{
    struct poulsback_video *v = bring_up();
    static struct client a, b;
    unsigned pages = mock_pages_live;
    u8 *page, *next;

    client_open(&a);
    client_open(&b);
    page = run_state_page(v, &a, 255);
    CHECK(!memchr_inv(page, 0, PAGE_SIZE));
    memset(page, 0x5a, PAGE_SIZE); /* the firmware's save */
    next = run_state_page(v, &a, 0);
    CHECK(next != page && !memchr_inv(next, 0, PAGE_SIZE));
    next = run_state_page(v, &b, 255);
    CHECK(next != page && !memchr_inv(next, 0, PAGE_SIZE));
    CHECK(run_state_page(v, &a, 255) == page && !memchr_inv(page, 0x5a, PAGE_SIZE));
    poulsback_video_file_close(&a.file);
    poulsback_video_file_close(&b.file);
    CHECK(mock_pages_live == pages);
    file_vm = NULL;
    CHECK(unit_unload());
}

/* C's next submit through the unit: the context tag it was stamped with, its file's number in ID. */
static u8 run_submit(struct poulsback_video *v, struct client *c, u64 *id)
{
    struct test_job t;
    u8 tag;

    file_vm = &c->vm;
    CHECK(submit(c) == 0);
    t = queued_job();
    *id = t.job->file_id;
    run(&t);
    tag = stamped_tag(&t);
    end_queued(v, &t);
    return tag;
}

/* Two open files decode with the same context ID. A file's next job goes on with the unit's state;
 * the other file's first job gets zeroed RENDEC pages and a new tag. The RENDEC's registers are
 * programmed once more, on a chip with rendec_at_load only by a load. */
static void change_of_file_case(const struct psb_ops *ops)
{
    const unsigned programmed = ops->msvdx->rendec_at_load ? 0 : 1;
    struct poulsback_video *v;
    static struct client a, b;
    u8 *first, *last;
    u64 id_a, id;
    unsigned w;
    u8 tag;

    mock_dev_priv.ops = ops;
    mock_dev_priv.vdc_reg = &mock_dev_priv;
    w = writes;
    v = bring_up();
    first = page_address(v->hw.rendec_pages[0]);
    last = page_address(v->hw.rendec_pages[MSVDX_RENDEC_TOTAL_PAGES - 1]);
    client_open(&a);
    client_open(&b);
    tag = run_submit(v, &a, &id_a);
    CHECK(writes_of(w, MSVDX_RENDEC_CONTROL0, false, 1U) == 1U + programmed);
    *first = *last = 0xa5;
    w = writes;
    CHECK(run_submit(v, &a, &id) == tag && id == id_a);
    CHECK(*first == 0xa5 && *last == 0xa5);
    CHECK(writes_of(w, MSVDX_RENDEC_CONTROL0, false, 1U) == 0);
    w = writes;
    CHECK(run_submit(v, &b, &id) != tag);
    CHECK(id != id_a);
    CHECK(!*first && !*last);
    CHECK(writes_of(w, MSVDX_RENDEC_BASE_ADDR0, true, 0) == programmed);
    CHECK(writes_of(w, MSVDX_RENDEC_CONTROL0, false, 1U) == programmed);
    poulsback_video_file_close(&a.file);
    poulsback_video_file_close(&b.file);
    file_vm = NULL;
    CHECK(unit_unload());
    mock_dev_priv.vdc_reg = NULL;
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

/* An unmap in the space of the job that runs invalidates the unit's translations, in another space
 * or with no job nothing; one that does not finish is HOLD, and a held unit takes no write. */
static void test_vm_unmapped(void)
{
    struct poulsback_video *v = bring_up();
    struct poulsback_vm other = {.refs = 1};
    struct test_job a;
    unsigned w = writes;

    make_job(&a, 1);
    CHECK(poulsback_video_vm_unmapped(&a.vm) == 0 && writes == w);
    run(&a);
    w = writes;
    CHECK(poulsback_video_vm_unmapped(&other) == 0 && writes == w);
    CHECK(poulsback_video_vm_unmapped(&a.vm) == 0);
    CHECK(writes_of(w, MSVDX_MMU_CONTROL0, false, MSVDX_MMU_CTRL0_FLUSH_INVALDC) == 1);
    CHECK(!REG(MSVDX_MMU_CONTROL0) && v->active_job == a.job && !a.job->done->signaled);
    mmu_stuck = true;
    CHECK(poulsback_video_vm_unmapped(&a.vm) == -EIO);
    mmu_stuck = false;
    CHECK(v->state == VIDEO_WEDGED && a.job->done->signaled && a.job->done->error == -EIO);
    w = writes;
    CHECK(poulsback_video_vm_unmapped(&a.vm) == 0 && writes == w);
    drop_job(&a);
    CHECK(job_resources_owned(&a) && !unit_unload());
}

/* A reply that latched no interrupt while the route was closed for a system sleep is serviced when
 * the display's handler opens it, on this device only. */
static void test_route_opened_after_resume(void)
{
    struct poulsback_video *v;
    struct drm_device other = {.dev = &mock_device};
    struct test_job a;

    poulsback_video_route_opened(&drm); /* no decoder yet */
    v = bring_up();
    make_job(&a, 1);
    run(&a);
    mtx_took_all(v);
    reply(v, MSVDX_COMPLETED_ID, a.job->fence_val, 0, false);
    poulsback_video_route_opened(&other);
    CHECK(v->active_job == a.job && !a.job->done->signaled);
    poulsback_video_route_opened(&drm);
    CHECK(!v->active_job && a.job->done->signaled && !a.job->done->error);
    drop_job(&a);
    CHECK(unit_unload());
}

/* Hibernation: prepare, the image's freeze and thaw, the power-off and its resume, complete. The
 * unit is off after each suspend and booted once by each resume; the scheduler stays parked until
 * complete, which boots nothing again, and the next job runs on wiped RENDEC pages. */
static void test_sleep_cycle(void)
{
    struct poulsback_video *v = bring_up();
    unsigned i, w, offs = mock_power_offs, booted = boots;
    struct test_job a;

    CHECK(poulsback_video_sleep_prepare(&drm) == 0);
    for (i = 1; i <= 2; i++) {
        CHECK(poulsback_video_sleep_suspend(&drm) == 0);
        CHECK(!v->hw.power_on && mock_power_offs == offs + i && !mock_route_open);
        CHECK(poulsback_video_sleep_resume(&drm, 0) == 0);
        CHECK(v->hw.power_on && v->hw.fw_ready && boots == booted + i && mock_route_open);
        CHECK(mock_sched_parked(&v->sched));
    }
    w = writes;
    poulsback_video_sleep_complete(&drm);
    CHECK(!mock_sched_parked(&v->sched) && writes == w && v->state == VIDEO_READY);
    make_job(&a, 1);
    run(&a);
    CHECK(writes_of(w, MSVDX_RENDEC_BASE_ADDR0, false, POULSBACK_VM_MSVDX_RENDEC_A_VA) == 1);
    complete(v, &a);
    CHECK(a.job->done->signaled && !a.job->done->error);
    drop_job(&a);
    CHECK(unit_unload());
}

/* CASE 0: the platform's restore failed: HOLD, the unit left off and untouched. 1: the resume's
 * boot fails: its error and HOLD. 2: a fault between the thaw and the power-off: HOLD, and the
 * suspend refuses with the unit on. 3: the resume gets no power, as behind Cedarview's open port:
 * its error and HOLD, the unit untouched. Complete then unparks the scheduler and retries no boot. */
static void sleep_failure_case(int which)
{
    struct poulsback_video *v = bring_up();
    unsigned w, offs, booted, logged;

    CHECK(poulsback_video_sleep_prepare(&drm) == 0 && poulsback_video_sleep_suspend(&drm) == 0);
    offs = mock_power_offs;
    w = writes;
    if (which == 0) {
        CHECK(poulsback_video_sleep_resume(&drm, -ENODEV) == -ENODEV);
        CHECK(writes == w && !v->hw.power_on);
    } else if (which == 1) {
        boot_error = -ETIMEDOUT;
        CHECK(poulsback_video_sleep_resume(&drm, 0) == -ETIMEDOUT);
        boot_error = 0;
    } else if (which == 3) {
        mock_power_on_ret = -ENODEV;
        gone_in = 1; /* any read of the unit shows */
        logged = errsite_hits;
        CHECK(poulsback_video_sleep_resume(&drm, 0) == -ENODEV && errsite_hits == logged);
        CHECK(!mmio_writes_since(w) && gone_in == 1 && !v->hw.power_on && !mock_route_open);
        gone_in = 0;
        mock_power_on_ret = 0;
    } else {
        CHECK(poulsback_video_sleep_resume(&drm, 0) == 0);
        msvdx_event(MSVDX_IRQ_MMU_FAULT);
        w = writes;
        CHECK(poulsback_video_sleep_suspend(&drm) == -EBUSY);
        CHECK(writes == w && v->hw.power_on);
    }
    CHECK(poulsback_video_held(&drm) && mock_power_offs == offs);
    w = writes;
    booted = boots;
    poulsback_video_sleep_complete(&drm);
    CHECK(!mock_sched_parked(&v->sched) && writes == w && boots == booted);
    CHECK(!unit_unload());
}

/* A CMD_FAILED with a watchdog's compare match in its status logs what the engine waits on; the
 * job then fails like any other. */
static void test_watchdog_line(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job t[2];
    unsigned i;

    for (i = 0; i < 2; i++) {
        make_job(&t[i], 1);
        run(&t[i]);
        REG(MSVDX_DMAC_COUNT_CH0 + 2 * MSVDX_DMAC_CHANNEL_SPAN) = 0x1234;
        REG(MSVDX_FE_WDTIMER) = 820;
        reply(v, MSVDX_FAILED_ID, t[i].job->fence_val, i ? MSVDX_IRQ_FE_WDT_CM0 : 0, true);
        CHECK(!strstr(mock_drm_line, "MSVDX watchdog") == !i);
        CHECK(v->state == VIDEO_READY && v->needs_reset && t[i].job->done->error == -EIO);
        drop_job(&t[i]);
    }
    CHECK(strstr(mock_drm_line, "/00001234/") && strstr(mock_drm_line, "fe=820 "));
    CHECK(unit_unload());
}

/* A failed picture's line has the unit's own words. Nothing is read behind the first all ones,
 * and the MTX's word only with every clock on. */
static void test_failed_line(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job t;
    char want[96];
    u32 words[4];
    unsigned i;

    make_job(&t, 1);
    run(&t);
    REG(MSVDX_MMU_STATUS) = 0x5678;
    REG(MSVDX_MTX_ENABLE) = 0x5;
    fail_job(v, &t);
    snprintf(want, sizeof(want), " clk=0x%08x mmu=0x00005678 mreq=0x00000000 en=0x00000005",
             MSVDX_CLK_ALL);
    CHECK(strstr(mock_drm_line, "MSVDX CMD_FAILED fence=0x") && strstr(mock_drm_line, want));
    drop_job(&t);

    REG(MSVDX_MAN_CLK_ENABLE) = MSVDX_CLK_MINIMAL;
    video_read_unit_words(&v->hw, words);
    CHECK(words[0] == MSVDX_CLK_MINIMAL && words[1] == 0x5678 && !words[2] && words[3] == U32_MAX);
    REG(MSVDX_MAN_CLK_ENABLE) = MSVDX_CLK_ALL;
    /* The unit is gone at the first word, at the second, at the third, at the last. */
    for (i = 1; i <= 4; i++) {
        gone_in = i;
        gone_touches = 0;
        video_read_unit_words(&v->hw, words);
        CHECK(unit_gone && !gone_touches && words[i - 1U] == U32_MAX && words[3] == U32_MAX);
        CHECK(i == 1 || words[0] == MSVDX_CLK_ALL);
        unit_gone = false;
    }
    gone_in = 0;
    CHECK(unit_unload());
}

/* Every message of a picture fails: the first has the full line, those behind it are said once for
 * each interrupt, with their number and the bits of all their statuses. A fence that failed no
 * picture has a line of its own, behind the number. While a picture is on the unit, the failure of
 * another one is HOLD. */
static void test_further_failures_line(void)
{
    static const u32 stray = 0x4711;
    struct poulsback_video *v = bring_up();
    struct test_job t, b;
    char want[96];
    unsigned i, lines;

    /* None failed yet: fence 0 is no picture's. */
    reply(v, MSVDX_FAILED_ID, 0, 0, true);
    CHECK(strstr(mock_drm_line, "MSVDX CMD_FAILED fence=0x00000000 irq=0x00000000\n"));

    make_long_job(&t, 9);
    run(&t);
    lines = mock_warn_lines;
    for (i = 0; i < 9; i++)
        reply(v, MSVDX_FAILED_ID, t.job->fence_val, i == 3 ? 0x4000 : i == 5 ? 0x20 : 0, i == 8);
    snprintf(want, sizeof(want), "MSVDX CMD_FAILED fence=0x%08x irq=0x00004020, 8 more of this",
             t.job->fence_val);
    CHECK(mock_warn_lines == lines + 2 && strstr(mock_drm_line, want));
    CHECK(v->failed_count == 1 && t.job->done->error == -EIO && v->state == VIDEO_READY);

    /* In a later interrupt the count starts anew; without one there is no line. */
    reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0x1, true);
    CHECK(mock_warn_lines == lines + 3 && strstr(mock_drm_line, "irq=0x00000001, 1 more of this"));
    reply(v, MSVDX_COMPLETED_ID, t.job->fence_val, 0, true);
    CHECK(mock_warn_lines == lines + 3);

    reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0x2, false);
    reply(v, MSVDX_FAILED_ID, stray, 0, false);
    reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0x4, true);
    CHECK(mock_warn_lines == lines + 6 && strstr(mock_drm_line, "irq=0x00000004, 1 more of this"));
    /* The HW_PANIC behind them asks for a reset; a second one is HOLD, which keeps the number. */
    for (i = 0; i < 2; i++) {
        reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0, false);
        reply(v, MSVDX_PANIC_ID, MSVDX_PANIC_REASON_DECODE, 0, true);
        CHECK(mock_warn_lines == lines + 7 + i && strstr(mock_drm_line, ", 1 more of this"));
        CHECK(v->state == (i ? VIDEO_WEDGED : VIDEO_READY));
    }
    drop_job(&t);
    CHECK(!unit_unload());
    reboot();

    v = bring_up();
    make_job(&t, 1);
    run(&t);
    fail_job(v, &t);
    make_job(&b, 1);
    run(&b);
    lines = mock_warn_lines;
    reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0, true);
    CHECK(v->state == VIDEO_WEDGED && mock_warn_lines == lines + 1);
    CHECK(!strstr(mock_drm_line, "more of this"));
    drop_job(&t);
    drop_job(&b);
    CHECK(!unit_unload());
    reboot();

    /* A broken ring behind them is HOLD, and keeps the number, too. */
    v = bring_up();
    make_job(&t, 1);
    run(&t);
    fail_job(v, &t);
    lines = mock_warn_lines;
    reply(v, MSVDX_FAILED_ID, t.job->fence_val, 0, false);
    reply(v, 0, 0, 0, true);
    CHECK(v->state == VIDEO_WEDGED && mock_warn_lines == lines + 1);
    CHECK(strstr(mock_drm_line, ", 1 more of this"));
    drop_job(&t);
    CHECK(!unit_unload());
    reboot();
}

/* The lines of a timeout, an MMU fault and a HOLD name the picture; a HOLD without one says so.
 * FAULT: an MMU fault, not a timeout. WAITING: the picture is between its CMD_FAILED and the
 * HW_PANIC, no job is active, and the timeout finds a fault no interrupt told. */
static void test_lines_name_the_picture(void)
{
    struct poulsback_video *v;
    struct test_job t;
    char want[48];
    unsigned i;

    for (i = 0; i < 4; i++) {
        const bool fault = i & 1, waiting = i & 2;

        v = bring_up();
        make_job(&t, 1);
        t.job->codec = MSVDX_VALIDATE_CODEC_MPEG2;
        run(&t);
        snprintf(want, sizeof(want), "fence=0x%08x codec=mpeg2", t.job->fence_val);
        if (waiting) {
            reply(v, MSVDX_FAILED_ID, t.job->fence_val, bit26, true);
            CHECK(!v->active_job && v->retry_job == t.job && !t.job->retry_queued);
        }
        mock_drm_errors = 0;
        if (fault || waiting) {
            REG(MSVDX_MMU_STATUS) = fault_unmapped;
            REG(MSVDX_INTERRUPT_STATUS) |= MSVDX_IRQ_MMU_FAULT;
        }
        if (fault)
            poulsback_video_irq(&drm);
        else
            time_out(v, t.job);
        CHECK(strstr(mock_drm_first_error, fault ? "MSVDX MMU fault" : "MSVDX job timeout: irq=") &&
              strstr(mock_drm_first_error, want));
        CHECK(strstr(mock_drm_last_error, "entered HOLD") && strstr(mock_drm_last_error, want));
        drop_job(&t);
        CHECK(!unit_unload());
        reboot();
    }
    v = bring_up();
    video_wedge(v, -EIO);
    CHECK(strstr(mock_drm_last_error, "(fence=0x00000000 codec=none)"));
    CHECK(!unit_unload());
    reboot();
}

static const char *metrics_text(void)
{
    static struct seq_file m;

    memset(&m, 0, sizeof(m));
    poulsback_video_metrics(&m);
    return m.buf;
}
static const char *debugfs_text(void)
{
    static struct seq_file m;
    struct inode inode = {.i_private = &drm};
    struct file file;

    memset(&m, 0, sizeof(m));
    CHECK(mock_debugfs_fops->open(&inode, &file) == 0 && file.show(&m, NULL) == 0);
    return m.buf;
}

/* The metrics and the debugfs file name each count by the same key. The firmware's scratch word is
 * shown only while the firmware runs. */
static void test_counts_text(void)
{
    struct dentry root;
    struct drm_minor primary = {0};
    struct drm_device dev = {.dev = &mock_device, .primary = &primary};
    struct poulsback_video *v;
    char line[64];
    unsigned i;

    poulsback_video_debugfs_init(&dev);
    CHECK(!mock_debugfs_name); /* no debugfs */
    primary.debugfs_root = &root;
    poulsback_video_debugfs_init(&dev);
    CHECK(mock_debugfs_name && !strcmp(mock_debugfs_name, "poulsback_video"));
    CHECK(!strcmp(metrics_text(), "video.state down\n"));
    CHECK(!strcmp(debugfs_text(), "state: uninitialized\n"));

    v = bring_up();
    {
        const struct {
            const char *key;
            u32 *count;
        } rows[] = {
            {"completed", &v->completed_count},
            {"failed", &v->failed_count},
            {"resets", &v->reset_count},
            {"switch_reloads", &v->switch_reloads},
            {"s3_reread_recovered", &v->hw.s3.recovered},
            {"s3_drain_reread_recovered", &v->hw.s3_drain_recovered},
            {"s3_unreadable_reset", &v->hw.s3_unreadable_resets},
            {"irq_missed", &v->irq_missed},
            {"retries", &v->resubmit.count},
            {"retry_ok", &v->resubmit.ok},
            {"retry_failed", &v->resubmit.failed},
            {"retry_storms", &v->resubmit.storms},
            {"retry_us_max", &v->resubmit.us_max},
            {"retry_again", &v->resubmit.again},
        };

        v->busy_ns = 5000000000ULL;
        v->resubmit.us_sum = 6000000000ULL;
        for (i = 0; i < ARRAY_SIZE(rows); i++)
            *rows[i].count = 100 + i;
        for (i = 0; i < ARRAY_SIZE(rows); i++) {
            snprintf(line, sizeof(line), "video.%s %u\n", rows[i].key, 100 + i);
            CHECK(strstr(metrics_text(), line));
            snprintf(line, sizeof(line), "\n%s: %u\n", rows[i].key, 100 + i);
            CHECK(strstr(debugfs_text(), line));
        }
    }
    CHECK(strstr(metrics_text(), "video.state ready\n") &&
          strstr(metrics_text(), "video.busy_ns 5000000000\n") &&
          strstr(metrics_text(), "video.retry_us_sum 6000000000\n"));
    v->fw_scratch = 7; /* as the last reply took it */
    CHECK(strstr(debugfs_text(), "state: ready\n") && strstr(debugfs_text(), "\nfw_scratch: 7\n") &&
          strstr(debugfs_text(), "\nretry_us_sum: 6000000000\n"));
    CHECK(poulsback_video_sleep_prepare(&drm) == 0);
    CHECK(strstr(debugfs_text(), "\nfw_ready: 0\n") && strstr(debugfs_text(), "\nfw_scratch: -\n"));
    poulsback_video_sleep_complete(&drm);
    video_wedge(v, -EIO);
    CHECK(strstr(metrics_text(), "video.state wedged\n"));
    CHECK(!unit_unload());
}

/* VIDEO_INFO's boot of an Oak Trail decoder, with the debug mask's dmesg category, notes the
 * clock-gating register, or that it cannot be read: the gate shut, the display's island off, all
 * ones, or a board whose PUnit ports were refused at load. The model aborts on a read without the display's power. */
static void oaktrail_note_case(int which)
{
    char want[64] = "unavailable";
    u32 gen;

    memset(regs, 0, sizeof(regs));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    mock_dev_priv.ops = &mock_oaktrail_ops;
    mock_debug_mask = POULSBACK_DEBUG_DMESG;
    mock_dev_priv.vdc_reg = &mock_dev_priv;
    mock_dev_priv.ospm_base = which == 4 ? 0 : 0x1000;
    mock_dev_priv.apm_base = which == 4 ? 0 : 0x2000;
    mock_vdc_clockgating = which == 3 ? U32_MAX : 0x00f00000U;
    mock_display_off = which == 1;
    mock_pm_sss = which == 2 ? PSB_PWRGT_DISPLAY_MASK : 0;
    CHECK((info_caps(&gen) & (POULSBACK_VIDEO_CAP_FW_READY | POULSBACK_VIDEO_CAP_STRIDE_1280)) ==
          (POULSBACK_VIDEO_CAP_FW_READY | POULSBACK_VIDEO_CAP_STRIDE_1280));
    if (which == 0)
        snprintf(want, sizeof(want), "0x%08x", 0x00f00000U | MSVDX_VDC_CLOCKGATING_DISABLE);
    CHECK(strstr(mock_drm_line, "MSVDX Oak Trail VDC clock gating") && strstr(mock_drm_line, want));
    CHECK(!mock_display_users && !mock_power_users);
    mock_display_off = false;
    mock_pm_sss = 0;
    CHECK(unit_unload());
    mock_dev_priv.vdc_reg = NULL;
    mock_dev_priv.ospm_base = 0;
    mock_dev_priv.apm_base = 0;
    mock_debug_mask = 0;
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

/* HW-TNC-011: Tunnel Creek without power ports: the decoder boots, INFO offers no 1280 stride and a
 * job's timeout still reports the display controller's words. Oak Trail's note stays Oak Trail's. */
static void test_tunnel_creek(void)
{
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};
    u32 cg = 0, lp = 0;

    memset(regs, 0, sizeof(regs));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    mock_dev_priv.ops = &mock_tunnel_creek_ops;
    mock_debug_mask = POULSBACK_DEBUG_DMESG;
    mock_dev_priv.vdc_reg = &mock_dev_priv;
    CHECK(!mock_dev_priv.ospm_base && !mock_dev_priv.apm_base);
    mock_vdc_clockgating = 0;
    CHECK(poulsback_video_info_ioctl(&drm, &info, NULL) == 0);
    CHECK((info.caps & POULSBACK_VIDEO_CAP_FW_READY) &&
          !(info.caps & POULSBACK_VIDEO_CAP_STRIDE_1280));
    CHECK(info.stride_mask == (POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 |
                               POULSBACK_VIDEO_STRIDE_2048 | POULSBACK_VIDEO_STRIDE_4096));
    CHECK(video_vdc_readable(rcu_dereference(video)));
    CHECK(video_read_vdc_clocks(rcu_dereference(video), &cg, &lp));
    CHECK(cg == MSVDX_VDC_CLOCKGATING_DISABLE);
    CHECK(!strstr(mock_drm_line, "Oak Trail"));
    mock_debug_mask = 0;
    CHECK(!mock_display_users && !mock_power_users);
    CHECK(unit_unload());
    mock_dev_priv.vdc_reg = NULL;
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

/* The debugfs file shows the scratch word the last reply took and touches no register: an idle unit
 * has the VEC clocks off, and a reload that runs meanwhile owns them. */
static void test_debugfs_without_mmio(void)
{
    struct poulsback_video *v = bring_up();
    struct video_stats_snap snap;
    struct seq_file m = {0};
    struct test_job t;
    unsigned before;

    make_job(&t, 1);
    run(&t);
    REG(MSVDX_COMMS_SCRATCH) = 59U;
    REG(MSVDX_COMMS_TO_MTX_RD) = REG(MSVDX_COMMS_TO_MTX_WRT);
    REG(MSVDX_COMMS_FW_STATUS) = MSVDX_FW_STATUS_HW_IDLE;
    reply(v, MSVDX_COMPLETED_ID, t.job->fence_val, 0, true);
    drop_job(&t);
    CHECK(REG(MSVDX_MAN_CLK_ENABLE) == MSVDX_CLK_MINIMAL);

    unclocked_reads = 0;
    before = writes;
    CHECK(!video_show(&m, NULL));
    CHECK(!unclocked_reads && writes == before);
    video_snapshot_stats(v, &snap);
    CHECK(snap.fw_ready && snap.fw_scratch == 59U);
    CHECK(!video_reload_hw(v, NULL, false));
    video_snapshot_stats(v, &snap);
    CHECK(snap.fw_ready && snap.fw_scratch == 0U);
    CHECK(unit_unload());
}

/* A fault that rises while a reply's MTX bit is still set raises no edge of its own, so the same
 * service must see it: the MMU is paused and the job fails now, not at its 2 s timeout. */
static void test_fault_during_reply(void)
{
    struct poulsback_video *v = bring_up();
    struct test_job t;

    make_job(&t, 1);
    run(&t);
    REG(MSVDX_MMU_STATUS) = fault_mapped;
    fault_before_mtx_clear = true;
    reply(v, MSVDX_COMPLETED_ID, t.job->fence_val + 1U, 0, true);
    CHECK(!fault_before_mtx_clear);
    CHECK(!(REG(MSVDX_INTERRUPT_STATUS) & MSVDX_IRQ_ENABLE_MASK));
    CHECK(REG(MSVDX_MMU_CONTROL0) == MSVDX_MMU_CTRL0_PAUSE);
    CHECK(!v->active_job && t.job->done->signaled && t.job->done->error == -EIO);
    CHECK(v->state == VIDEO_READY && v->needs_reset);
    drop_job(&t);
    CHECK(unit_unload());
}

static bool powered_in_request;
static void note_power_flag(void)
{
    powered_in_request = rcu_dereference_protected(video, true)->hw.power_on;
}

/* A power-off whose request fails leaves the island in an unknown state: the unit enters HOLD
 * without another register access. */
static void test_power_off_failure(void)
{
    struct poulsback_video *v = bring_up();
    unsigned i;

    i = writes;
    mock_power_off_ret = -ETIMEDOUT;
    mock_power_off_hook = note_power_flag;
    powered_in_request = true;
    CHECK(poulsback_video_sleep_prepare(&drm) == -ETIMEDOUT);
    CHECK(!powered_in_request);
    mock_power_off_hook = NULL;
    mock_power_off_ret = 0;
    CHECK(v->state == VIDEO_WEDGED && !v->hw.power_on);
    /* The last write is the clock stop before the request. */
    CHECK(writes > i && log_[writes - 1U].offset == MSVDX_MAN_CLK_ENABLE &&
          log_[writes - 1U].value == 0U);
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* A fault with no job on an idle unit is a HOLD whose log reads the rings with the clocks on. */
static void test_idle_fault_clocks(void)
{
    struct poulsback_video *v = bring_up();

    CHECK(REG(MSVDX_MAN_CLK_ENABLE) == MSVDX_CLK_MINIMAL);
    unclocked_reads = 0;
    REG(MSVDX_INTERRUPT_STATUS) |= 0x100U;
    poulsback_video_irq(&drm);
    CHECK(!unclocked_reads && v->state == VIDEO_WEDGED);
    CHECK(!unit_unload() && poulsback_video_held(&drm));
}

/* What a chip's record says, seen from outside: the registers' place in BAR0, VIDEO_INFO's strides
 * and what a submit takes, and the display's power held around a firmware boot only
 * where the display controller gates the decoder's clocks, and around a reload only where the gate
 * depends on power islands. */
static void chip_record_case(const struct psb_ops *ops, u64 mmio_phys, size_t mmio_size,
                             u32 strides, bool gated)
{
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};
    static struct client c;
    struct test_job a, b;
    unsigned gets = mock_display_gets;

    memset(regs, 0, sizeof(regs));
    REG(MSVDX_CORE_ID) = 0x0303807fU;
    mock_dev_priv.ops = ops;
    mock_dev_priv.vdc_phys_start = 0xfd600000U;
    mock_dev_priv.vdc_reg = &mock_dev_priv;
    mock_dev_priv.ospm_base = ops == &mock_oaktrail_ops ? 0x1000 : 0;
    mock_dev_priv.apm_base = ops == &mock_oaktrail_ops ? 0x2000 : 0;
    CHECK(poulsback_video_info_ioctl(&drm, &info, NULL) == 0);
    CHECK(mock_ioremap_phys == mmio_phys && mock_ioremap_size == mmio_size);
    CHECK(info.stride_mask == strides);
    CHECK(!(info.caps & POULSBACK_VIDEO_CAP_STRIDE_1280) ==
          !(strides & POULSBACK_VIDEO_STRIDE_1280));
    CHECK(mock_display_gets == gets + gated);

    make_job(&a, 1);
    run(&a);
    fail_job(video, &a);
    drop_job(&a);
    gets = mock_display_gets;
    make_job(&b, 1);
    run(&b);
    CHECK(video->reset_count == 1 && mock_display_gets == gets + (ops == &mock_oaktrail_ops));
    complete(video, &b);
    drop_job(&b);

    client_open(&c);
    CHECK(submit(&c) == 0);
    a = queued_job();
    drop_job(&a);
    rows_1280 = true;
    build_picture(c.cmd);
    rows_1280 = false;
    if (strides & POULSBACK_VIDEO_STRIDE_1280) {
        CHECK(submit(&c) == 0);
        a = queued_job();
        drop_job(&a);
    } else {
        refused(&c, -EINVAL, "1280-byte rows");
    }
    poulsback_video_file_close(&c.file);
    file_vm = NULL;
    CHECK(!mock_display_users && !mock_power_users && unit_unload());
    mock_dev_priv.vdc_phys_start = 0;
    mock_dev_priv.vdc_reg = NULL;
    mock_dev_priv.ospm_base = 0;
    mock_dev_priv.apm_base = 0;
    mock_dev_priv.ops = &mock_poulsbo_ops;
}

int main(void)
{
    /* Each held unit stays registered (as until reboot): start each case on a
     * fresh device pointer by forgetting the held one. */
    test_no_decoder();
    test_decoder_without_power();
    chip_record_case(&mock_poulsbo_ops, 0xfd650000U, 0x8000U, 0xfU, false);
    chip_record_case(&mock_oaktrail_ops, 0xfd690000U, 0x10000U, 0x1fU, true);
    chip_record_case(&mock_tunnel_creek_ops, 0xfd690000U, 0x10000U, 0xfU, true);
    test_failed_job_owned_until_reload();
    test_failed_job_released_by_suspend_and_unload();
    test_hold_keeps_failed_job();
    reboot();
    admission_case(0);
    reboot();
    admission_case(1);
    reboot();
    admission_case(2);
    reboot();
    test_info_reset_gen();
    reboot();
    test_debugfs_without_mmio();
    reboot();
    test_fault_during_reply();
    reboot();
    test_power_off_failure();
    reboot();
    test_idle_fault_clocks();
    reboot();
    test_prep_after_hold();
    reboot();
    test_sleep_after_drain_hold();
    reboot();
    test_reload_mask_after_hold();
    reboot();
    route_open_case(0);
    reboot();
    route_open_case(1);
    reboot();
    route_open_case(2);
    test_route_open_line();
    reboot();
    test_failed_retain_stops_service();
    for (int i = 0; i < 9; i++) {
        reboot();
        fault_case(i);
    }
    reboot();
    test_feed_window();
    reboot();
    test_retry_feed_window();
    reboot();
    test_submit_limits();
    reboot();
    test_retry_bit26_succeeds(true);
    reboot();
    test_retry_bit26_succeeds(false);
    test_retry_bit26_codecs();
    for (int i = 0; i <= 12; i++)
        retry_vc1_case(i);
    test_replay_every();
    for (int i = 0; i < 6; i++) {
        reboot();
        retry_refused_case(i);
    }
    reboot();
    for (int i = 0; i < 4; i++) {
        reboot();
        missed_irq_case(i);
    }
    for (int i = 0; i < 10; i++) {
        reboot();
        watch_case(i);
    }
    reboot();
    test_stale_timeout_no_service();
    reboot();
    test_timeout_during_sleep_park();
    for (int i = 0; i < 4; i++) {
        reboot();
        parked_job_case(i & 1, i & 2);
    }
    for (int i = 0; i < 2; i++) {
        reboot();
        timeout_ends_job_case(i);
    }
    reboot();
    for (int i = 0; i < 2; i++) {
        reboot();
        codec_tag_case(i);
    }
    reboot();
    test_retry_rendec_wipe();
    for (int i = 0; i < 4; i++) {
        reboot();
        retry_twice_case(i);
    }
    reboot();
    test_retry_storm_guard();
    test_retry_vc1_words();
    test_retry_bit26_then_vc1();
    retry_storm_apart_case(true);
    retry_storm_apart_case(false);
    for (int i = 0; i < 10; i++) {
        reboot();
        retry_edge_case(i % 5, i >= 5);
    }
    reboot();
    test_corrupt_stream_log();
    reboot();
    test_close_during_run();
    reboot();
    test_file_queue_bound();
    reboot();
    test_unload_keeps_closed_state();
    reboot();
    test_submit_accepted();
    test_submit_waits();
    test_submit_refused();
    test_submit_ranges();
    submit_fault_case(&alloc_fail_in, -ENOMEM);
    submit_fault_case(&mock_step_fail_in, -EINTR);
    test_first_load_fails();
    test_unit_gone(0);
    test_unit_gone(1);
    test_unit_gone(2);
    reboot();
    test_submit_unavailable();
    reboot();
    test_submit_state_page();
    change_of_file_case(&mock_poulsbo_ops);
    change_of_file_case(&mock_cedarview_ops);
    test_vm_unmapped();
    reboot();
    test_route_opened_after_resume();
    test_sleep_cycle();
    for (int i = 0; i < 4; i++) {
        sleep_failure_case(i);
        reboot();
    }
    test_watchdog_line();
    test_failed_line();
    test_further_failures_line();
    test_lines_name_the_picture();
    test_counts_text();
    reboot();
    for (int i = 0; i < 5; i++)
        oaktrail_note_case(i);
    test_tunnel_creek();
    printf("video: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
