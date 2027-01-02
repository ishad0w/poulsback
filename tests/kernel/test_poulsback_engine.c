// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The execution engine (kernel/engine/poulsback_engine.c) through its job
 * lifecycle, with the real address space and scene buffer
 * (kernel/memory/poulsback_vm.c, kernel/engine/poulsback_scene.c), overlap
 * rules, teardown library and engine121/SPM programs, on CPU stand-ins
 * (engine-mocks/ over gem-mocks/ and vm-mocks/). The suite plays the SGX: a
 * register model logs every MMIO access in order, answers the probe's
 * readbacks and completes the programs' event barriers; the suite raises
 * the TA, raster and 2D events through the engine's IRQ route and runs the
 * scheduler's calls and the queued work itself. Covered: bring-up and its
 * refusals (HOLD), a 3D job and a second one's TA beside its raster, scenes
 * that run out of parameter memory (TE steps, partial renders, the
 * whole-scene render), 2D jobs fed through the slave port, a job timeout's
 * HOLD, a file's close with jobs queued and running, the hardware fence's RCU
 * free and its module reference, unload's teardown, the idle power-down and
 * its CPU hotplug hold.
 * CPU evidence only. */
#include "engine_kernel_mocks.h"

/* Every kzalloc/kfree of the engine, VM and scene code, counted. */
static unsigned heap_live;
static void *heap_zalloc(size_t size, unsigned gfp)
{
    void *p = kzalloc(size, gfp);
    heap_live += p != NULL;
    return p;
}
static void heap_free(const void *p)
{
    heap_live -= p != NULL;
    kfree(p);
}
#define kzalloc(size, gfp) heap_zalloc(size, gfp)
#define kmalloc(size, gfp) heap_zalloc(size, gfp)
#define kfree(p) heap_free(p)

/* The engine's error lines, counted as before and kept as text until a test clears err_log. */
static char err_log[4096];
__attribute__((format(printf, 1, 2))) static void log_err(const char *format, ...)
{
    size_t used = strlen(err_log);
    va_list args;
    va_start(args, format);
    vsnprintf(err_log + used, sizeof(err_log) - used, format, args);
    va_end(args);
    gem_drm_errs++;
}
#undef drm_err
#define drm_err(dev, ...) ((void)(dev), log_err(__VA_ARGS__))
#define drm_err_ratelimited drm_err

#include "../../kernel/engine/poulsback_gpu.c"
/* The driver logs an error's origin where the mark is evaluated: a job that goes well meets none. */
#include "../../kernel/debug/poulsback_errsite.h"
#undef POULSBACK_ERRSITE
static unsigned errsites;
#define POULSBACK_ERRSITE(err) (errsites++, (err))
#include "../../kernel/engine/poulsback_engine.c"
#include "../../kernel/engine/poulsback_mk.c"
#include "../../kernel/memory/poulsback_vm.c"
#include "../../kernel/engine/poulsback_scene.c"

/* The 2D scheduler lets JOBS run at once, or has a fixed bound. */
static bool twod_bound(const struct poulsback_engine *e, u32 jobs)
{
    return MOCK_SCHED_WQ || mock_sched_bound(&e->sched2d) == jobs;
}

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "engine check %u line %d: %s\n", checks, __LINE__, #x);                \
        }                                                                                          \
    } while (0)

/* The microkernel layout restated word by word, apart from poulsback_mk_layout_init: valid
 * pages, two PDEs, three code and the data PTEs, everything else zero. */
static int poulsback_mk_layout_valid(const poulsback_mk_u32 dir[1024],
                                     const poulsback_mk_u32 pt_code[1024],
                                     const poulsback_mk_u32 pt_data[1024],
                                     const poulsback_mk_u64 phys[POULSBACK_MK_PAGES])
{
    unsigned int i;

    if (!poulsback_mk_phys_ok(phys))
        return 0;
    for (i = 0; i < 1024U; i++) {
        poulsback_mk_u32 d = i == 0x380U   ? ((poulsback_mk_u32)phys[1] | POULSBACK_MK_PDE)
                             : i == 0x381U ? ((poulsback_mk_u32)phys[2] | POULSBACK_MK_PDE)
                                           : 0U;
        poulsback_mk_u32 c =
            i == 0U   ? ((poulsback_mk_u32)phys[3] | POULSBACK_MK_PTE_CODE)
            : i == 1U ? ((poulsback_mk_u32)phys[POULSBACK_MK_USE2_PAGE] | POULSBACK_MK_PTE_CODE)
            : i == POULSBACK_MK_PDS_PTE ? ((poulsback_mk_u32)phys[4] | POULSBACK_MK_PTE_CODE)
                                        : 0U;
        poulsback_mk_u32 t = 0U;

        if (i < 2U)
            t = (poulsback_mk_u32)phys[5U + i] | POULSBACK_MK_PTE_DATA;
        else if (i >= 4U && i < 4U + POULSBACK_MK_BUF_SLOTS)
            t = (poulsback_mk_u32)phys[POULSBACK_MK_TWOD_PAGE_BASE + (i - 4U)] |
                POULSBACK_MK_PTE_DATA;
        else if (i >= 8U && i < 8U + POULSBACK_MK_BUF_SLOTS)
            t = (poulsback_mk_u32)phys[POULSBACK_MK_ACT_PAGE_BASE + (i - 8U)] |
                POULSBACK_MK_PTE_DATA;
        if (dir[i] != d || pt_code[i] != c || pt_data[i] != t)
            return 0;
    }
    return 1;
}

/* The other files' parts: run metrics, the scene budget and a job's release
 * (poulsback_submit.c's order) with its BO holds counted. */
bool sgx535_metrics_active, sgx535_engine_active;
/* The engine's transition records (poulsback_metrics.c's ring), in order. */
struct transition {
    u32 kind, job, aux;
};
#define TRANSITIONS_MAX 4096
static struct transition transition_log[TRANSITIONS_MAX];
static unsigned transitions_n;
void poulsback_transition_note(u32 kind, u32 job, u32 aux)
{
    if (transitions_n < TRANSITIONS_MAX)
        transition_log[transitions_n++] = (struct transition){kind, job, aux};
}
/* Records of KIND for JOB (any job: ~0U) from FROM on, with AUX (any: ~0U). */
static unsigned transitions_of(unsigned from, u32 kind, u32 job, u32 aux)
{
    unsigned n = 0;
    for (unsigned i = from; i < transitions_n; i++)
        n += transition_log[i].kind == kind && (job == ~0U || transition_log[i].job == job) &&
             (aux == ~0U || transition_log[i].aux == aux);
    return n;
}
/* The index of the first record of KIND for JOB from FROM on, or -1. */
static int transition_at(unsigned from, u32 kind, u32 job)
{
    for (unsigned i = from; i < transitions_n; i++)
        if (transition_log[i].kind == kind && transition_log[i].job == job)
            return (int)i;
    return -1;
}
void poulsback_file_metrics(struct seq_file *m, struct drm_device *d)
{
    (void)d;
    seq_puts(m, "client.none\n");
}
static u64 scene_bytes;
int poulsback_bo_charge(u64 bytes)
{
    scene_bytes += bytes;
    return 0;
}
void poulsback_bo_uncharge(u64 bytes)
{
    scene_bytes -= bytes;
}
void poulsback_bo_scene_jobs_only(u64 bytes, bool only)
{
    (void)bytes, (void)only;
}
static u64 held_bytes;
u64 poulsback_bo_held_bytes(void)
{
    return held_bytes;
}
static u32 fb_counts[5]; /* created, destroyed, retire_queued, freed, held */
void poulsback_framebuffer_counts(u32 out[5])
{
    memcpy(out, fb_counts, sizeof(fb_counts));
}
static int bo_holds;
static unsigned query_writes, jobs_released;
void poulsback_bo_write_u32(struct drm_gem_object *obj, u64 offset, u32 value)
{
    (void)obj, (void)offset, (void)value;
    query_writes++;
}
void poulsback_bo_freeze(void)
{
    poulsback_vm_freeze();
}
/* The job whose release records whether its fence had signalled: a check
 * after the free cannot read the job. */
static unsigned jobs_retained;
void poulsback_job_retain(struct poulsback_job *job)
{
    (void)job;
    jobs_retained++;
}
static struct poulsback_job *release_watch;
static bool release_watch_signaled;
static void (*release_hook)(void); /* another CPU during the next release, once */
void poulsback_job_release(struct poulsback_job *job)
{
    void (*hook)(void) = release_hook;
    release_hook = NULL;
    if (hook)
        hook();
    if (job == release_watch) {
        release_watch_signaled = job->done && dma_fence_is_signaled(job->done);
        release_watch = NULL;
    }
    bo_holds -= (int)job->bo_count;
    jobs_released++;
    kvfree(job->words);
    kvfree(job->bos);
    poulsback_scene_put(job->scene);
    poulsback_vm_put(job->vm);
    dma_fence_put(job->done);
    kfree(job->spare);
    kfree(job);
}

/* The register model: probe's values, the program barriers' events from
 * their kicks, acks that clear them, the 2D core's count and busy bit. */
#define REG(off) model[(off) / 4]
#define ENGINE_STATUS2_BIF_FAULT 0x10U
#define SOFT_RESET_ALL_BUT_BIF 0x7eU /* the SGX535's */
static u32 model[ENGINE_MMIO_BYTES / 4];
struct mmio {
    u32 offset, value;
    bool write;
};
#define MMIO_LOG 100000
static struct mmio mmio_log[MMIO_LOG];
/* Beside each entry: the clock before it, and whether debugfs asked. */
static u64 mmio_at[MMIO_LOG];
static bool mmio_debugfs[MMIO_LOG], debugfs_reads;
static unsigned mmio_n, mmio_writes, twod_port_words, twod_busy_reads, tpc_flush_reads,
    usse_busy_reads;
/* test_action_waits: a register no model touches, its bit late by that many reads. */
#define ACTION_REG 0x7f00U
static unsigned action_late_reads;
static bool invaldc_stuck;
/* A BIF fault's HOLD lands from the other hardware thread at the next TPC/USSE read. */
static bool hold_at_tpc_read, hold_at_usse_read, hold_at_host_enable_mk, hold_at_dpm_free_read;
static unsigned host_enable_fault_at; /* mmio_log index after that fault's read */
static unsigned hold_writes_at;
/* The CSM flush (0x24c = 4) writes this word, as the OTPM's flush would. */
static u32 *csm_at, csm_value;
/* A BIF fault's HOLD at the Nth DPM state operation hold_state_op (0x694:
 * STORE 1, CLEAR 2, LOAD 4) from the host thread, outside the IRQ lock: at the
 * first event read after its kick (early: its ack and the rest are refused) or at
 * the read that sees its event acked (late: the operation completed before the
 * loss). */
static u32 hold_state_op;
static unsigned hold_state_nth;
static bool hold_state_late, hold_state_armed;
/* The DPM state operation (0x694) whose event does not come; 0: none. */
static u32 state_op_stuck;
/* A word of the stored DPM state as each LOAD (0x694 = 4) takes it. */
static const u32 *state_word;
static u32 state_loads[2];
static unsigned state_loads_n;
/* A BIF fault at the Nth next read of hold_read_reg (under the IRQ lock it
 * lands at the unlock); host writes made outside the IRQ lock while the engine is not
 * READY (the HOLD's own acks are written under it). */
static u32 hold_read_reg;
static unsigned hold_read_nth, lost_writes;
/* A BIF fault at the Nth next SOCIF read; slave-port words written while
 * the engine is not READY. */
static unsigned hold_at_socif_read, twod_port_lost;

/* The graphics island cut (test_idle_power): no MMIO reaches the SGX. */
static bool model_off;
static void mmio_note(u32 offset, u32 value, bool write)
{
    CHECK(!model_off);
    if (mmio_n == MMIO_LOG)
        abort();
    mmio_at[mmio_n] = engine_clock_ns;
    mmio_debugfs[mmio_n] = debugfs_reads;
    mmio_log[mmio_n++] = (struct mmio){offset, value, write};
    mmio_writes += write;
}
/* The core reset's model (recovery suites): CLEAR_FAULT and the BIF's own reset clear
 * a fault; while every requester is on the reset directory (BASE0) with the cores out
 * of reset, RESET_FAULTS more faults come, one per reset cycle. */
static bool reset_model;
static unsigned reset_faults, reset_drained;
static u32 reset_fault_addr, reset_fault_stat = 0x4020U;
static struct psb_ops chip_ops;
static bool all_but_bif_reset(u32 reset)
{
    return reset == (chip_ops.gpu->soft_reset & ~1U);
}
static bool reset_on_pd(void)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    return reset_model && e && e->reset_pd && REG(REG_BIF_BASE0) == (u32)page_to_phys(e->reset_pd);
}
/* The reset directory maps ADDR to the dummy page: its PDE names the reset table, whose
 * PTE names the dummy page (what a faulting request needs to complete). */
static bool reset_maps(u32 addr)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    const u32 *pd, *pt;
    u32 pde, pte;
    if (!e || !e->reset_pd || poulsback_vm_pde(page_to_phys(e->reset_pt), &pde) ||
        poulsback_vm_pte(page_to_phys(e->reset_page), 0, &pte))
        return false;
    pd = page_address(e->reset_pd);
    pt = page_address(e->reset_pt);
    return pd[poulsback_vm_pde_index(addr)] == pde && pt[poulsback_vm_pte_index(addr)] == pte;
}
static void model_bif_hold(void)
{
    REG(REG_BIF_INT_STAT) = 0x80U;
    REG(REG_BIF_FAULT) = 0x3f000000U;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    hold_writes_at = mmio_writes;
}
static u32 state_op_bit(u32 op)
{
    return op == 1 ? 0x10U : op == 4 ? 0x20U : 0x40U;
}
/* The other hardware thread at a register's read, before its value is taken. */
static void (*model_read)(u32 offset);
static u32 engine_model_read(u32 offset)
{
    u32 v;
    if (model_read)
        model_read(offset);
    v = REG(offset);
    if (offset == REG_BIF_INT_STAT && reset_faults && reset_on_pd() &&
        all_but_bif_reset(REG(REG_SOFT_RESET))) {
        v = reset_fault_stat;
        REG(REG_BIF_FAULT) = reset_fault_addr = 0x40000000U + reset_faults * 0x1000U;
    }
    if (offset == REG_EVENT_STATUS && hold_state_armed &&
        (!hold_state_late || !(v & state_op_bit(hold_state_op)))) {
        hold_state_armed = false;
        model_bif_hold();
    }
    if (hold_read_nth && offset == hold_read_reg && !--hold_read_nth)
        model_bif_hold();
    if (offset == REG_TWOD_SOCIF && hold_at_socif_read && !--hold_at_socif_read)
        model_bif_hold(); /* under the feed's IRQ lock: delivered at its unlock */
    if (offset == REG_BIF_CTRL && invaldc_stuck)
        v |= 8U;
    if (offset == REG_TWOD_BLIT_STATUS && (v & TWOD_BUSY) && twod_busy_reads && !--twod_busy_reads)
        REG(offset) &= ~TWOD_BUSY;
    /* The TPC flush's event and the USSE slots late by that many reads. */
    if (offset == REG_EVENT_STATUS && (v & EV_TPC_FLUSH) && tpc_flush_reads) {
        tpc_flush_reads--;
        v &= ~EV_TPC_FLUSH;
        if (hold_at_tpc_read) {
            hold_at_tpc_read = false;
            REG(REG_BIF_INT_STAT) = 0x80U;
            REG(REG_BIF_FAULT) = 0x3f000000U;
            CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
        }
    }
    /* A BIF fault right after engine_program's HOST_ENABLE_MK: the IRQ runs at its unlock,
     * before the MK's re-arm. */
    if (offset == REG_HOST_ENABLE && v == ENGINE_HOST_ENABLE_MK && hold_at_host_enable_mk) {
        hold_at_host_enable_mk = false;
        REG(REG_BIF_INT_STAT) = 0x4U;
        REG(REG_BIF_FAULT) = 0x3f000000U;
        CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
        host_enable_fault_at = mmio_n + 1U;
    }
    /* A BIF fault while a DPM pause polls the TA free list (oom_work's ZLS update). */
    if (offset == REG_DPM_FREE_STATUS1 && hold_at_dpm_free_read) {
        hold_at_dpm_free_read = false;
        REG(REG_BIF_INT_STAT) = 0x80U;
        REG(REG_BIF_FAULT) = 0x3f000000U;
        CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
        hold_writes_at = mmio_writes;
    }
    if (offset == ACTION_REG && action_late_reads) {
        action_late_reads--;
        v = 0;
    }
    if (offset == REG_USE0_DM_SLOT && usse_busy_reads) {
        usse_busy_reads--;
        v = ~USE_DM_SLOTS_IDLE;
        if (hold_at_usse_read) {
            hold_at_usse_read = false;
            REG(REG_BIF_INT_STAT) = 0x80U;
            REG(REG_BIF_FAULT) = 0x3f000000U;
            CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
            hold_writes_at = mmio_writes;
        }
    }
    mmio_note(offset, v, false);
    return v;
}
/* The USE cache at its worst: from an invalidate on it holds all shader code as it was then,
 * whatever is written later at the same addresses. So a pass the host kicks needs an invalidate
 * later than its job's SUBMIT, before which the client wrote the code. And an invalidate needs the
 * vertex tasks idle: none while a TA the host kicked runs, unless DMS_CTRL stops the PDS (a split's
 * renders follow the TA's abort). use_clock orders SUBMITs and invalidates; the kick of a TA names
 * its job. The kicks of a split scene (e->spm), its partial renders among them, are not checked
 * against the SUBMIT. */
static unsigned use_clock, use_inv_at, use_submitted_at[256];
static u32 use_ta_kicked;
static void use_cache_write(u32 offset)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    const struct poulsback_job *ta = e ? e->ta_job : NULL, *job;
    if (offset == REG_USE_CACHE) {
        CHECK(!ta || ta->serial != use_ta_kicked || e->ta_ending || e->spm ||
              (REG(REG_DMS_CTRL) & DMS_DISABLE_VERTEX_PIXEL_EVENT) ==
                  DMS_DISABLE_VERTEX_PIXEL_EVENT);
        use_inv_at = ++use_clock;
    }
    job = !e || e->spm ? NULL : offset == 0x200 ? ta : offset == 0x428 ? e->raster_job : NULL;
    CHECK(!job || use_inv_at > use_submitted_at[job->serial % ARRAY_SIZE(use_submitted_at)]);
    if (offset == 0x200 && ta && !e->mk.ta3d_active)
        use_ta_kicked = ta->serial;
}
static void (*mk_kick_hook)(void);
/* What another core than the SGX535 raises at a write besides. */
static void (*model_core)(u32 offset, u32 value);
/* The MK ring's write_idx when REG_USE_CACHE was last written (~0: no MK ring). */
static u32 use_inv_write_idx;
static void dpm_model_write(u32 offset, u32 value);
static void engine_model_write(u32 offset, u32 value)
{
    static const struct {
        u32 kick, status, bits;
    } events[] = {
        {0x680, 0x118, 0x2},  {0x684, 0x118, 0x1},  {0x6a8, 0x12c, 0x400000}, {0x698, 0x12c, 0x200},
        {0xad0, 0x138, 0x22}, {0xad4, 0x138, 0x44}, {0xae0, 0x138, 0x1},
    };
    mmio_note(offset, value, true);
    use_cache_write(offset);
    {
        const struct poulsback_engine *e = READ_ONCE(engine);
        lost_writes += e && e->state != ENGINE_READY && !engine_irq_depth;
    }
    if (offset == REG_USE_CACHE) {
        const struct poulsback_engine *e = READ_ONCE(engine);
        const struct poulsback_mk_ctrl_page *ctrl =
            e && e->mk.pages[5] ? page_address(e->mk.pages[5]) : NULL;
        use_inv_write_idx = ctrl ? ctrl->ring.write_idx : ~0U;
    }
    REG(offset) = value;
    if (reset_model && offset == REG_BIF_CTRL && (value & BIF_CTRL_CLEAR_FAULT))
        REG(REG_BIF_INT_STAT) = 0;
    if (reset_model && offset == REG_SOFT_RESET && (value & 1U)) {
        REG(REG_BIF_INT_STAT) = 0;
        REG(REG_BIF_FAULT) = 0;
    }
    /* The units leave reset with the BIF running: the faulting request completes only
     * through a mapping of its address. */
    if (reset_model && offset == REG_SOFT_RESET && all_but_bif_reset(value) && reset_faults &&
        reset_on_pd() && reset_fault_addr && reset_maps(reset_fault_addr)) {
        reset_faults--;
        reset_drained++;
        reset_fault_addr = 0;
    }
    /* DPM state op: STORE 1, CLEAR 2, LOAD 4 and their events */
    if (offset == 0x694 && value != state_op_stuck)
        REG(0x12c) |= state_op_bit(value);
    if (offset == 0x694 && value == 4 && state_word && state_loads_n < ARRAY_SIZE(state_loads))
        state_loads[state_loads_n++] = *state_word;
    if (offset == 0x24c && value == 4) { /* CSM_FLUSH: the entries, then OTPM_FLUSHED */
        if (csm_at)
            *csm_at = csm_value;
        REG(0x12c) |= 0x80000U;
    } else if (offset == 0x24c) { /* the OTPM invalidate: OTPM_INVALIDATED */
        REG(0x12c) |= 0x100000U;
    }
    for (u32 i = 0; i < ARRAY_SIZE(events); i++)
        if (offset == events[i].kick)
            REG(events[i].status) |= events[i].bits;
    dpm_model_write(offset, value);
    if (model_core)
        model_core(offset, value);
    if (offset == 0x114)
        REG(0x118) &= ~value;
    if (offset == REG_HOST_CLEAR)
        REG(REG_EVENT_STATUS) &= ~value;
    if (offset == 0x140)
        REG(0x138) &= ~value;
    if (offset == REG_TE_TPCCONTROL)
        REG(REG_EVENT_STATUS) |=
            (value & 0x80000000U ? 0x800U : 0) | (value & TPC_FLUSH ? EV_TPC_FLUSH : 0);
    if (offset == 0x804 && (value & 0x10000000U))
        REG(REG_EVENT_STATUS) |= 0x04000000U;
    if (offset >= REG_TWOD_SLAVE_PORT && offset < REG_TWOD_SLAVE_PORT + 4 * TWOD_BURST) {
        const struct poulsback_engine *e = READ_ONCE(engine);
        twod_port_words++;
        twod_port_lost += e && e->state != ENGINE_READY;
    }
    if (offset == POULSBACK_MK_REG_EVENT_KICK && value == 1U && mk_kick_hook)
        mk_kick_hook();
    if (offset == 0x694 && hold_state_nth && value == hold_state_op && !--hold_state_nth)
        hold_state_armed = true;
}

#define sgx535 poulsback_sgx535
static struct psb_ops chip_ops = {&sgx535};

/* Called with the log of each boot as the next one drops it (test_poulsback_engine_record.c). */
static void (*mmio_log_hook)(void);

/* As left by probe (engine_program's check), with the USSE idle. */
static void use_model_idle(void)
{
    for (const u32 *r = chip_ops.gpu->use_pixel; *r; r++)
        REG(*r) = USE_SERV_EMPTY;
    for (const u32 *r = chip_ops.gpu->use_slots; *r; r++)
        REG(*r) = USE_DM_SLOTS_IDLE;
}

static void model_reset(void)
{
    if (mmio_log_hook)
        mmio_log_hook();
    memset(model, 0, sizeof(model));
    mmio_n = mmio_writes = twod_port_words = twod_busy_reads = tpc_flush_reads = usse_busy_reads =
        0;
    invaldc_stuck = hold_at_tpc_read = hold_at_usse_read = hold_at_dpm_free_read = false;
    hold_writes_at = 0;
    REG(chip_ops.gpu->reg_core_id) = chip_ops.gpu->core_id;
    REG(chip_ops.gpu->reg_core_revision) = chip_ops.gpu->core_revision;
    REG(REG_EVENT_STATUS) = 1U << 31;
    REG(REG_3D_REQ_BASE) = POULSBACK_VM_PARAM_VA;
    REG(REG_TWOD_REQ_BASE) = POULSBACK_VM_TWOD_REQ_BASE;
    REG(REG_TWOD_SOCIF) = TWOD_SOCIF_EMPTY;
    REG(REG_TWOD_BLIT_STATUS) = 0x00fffffeU; /* the count wraps during a job */
    use_model_idle();
}

/* The log's first write of VALUE to OFFSET from FROM, or -1. */
static int find_write(int from, u32 offset, u32 value)
{
    for (int i = from < 0 ? (int)mmio_n : from; i < (int)mmio_n; i++)
        if (mmio_log[i].write && mmio_log[i].offset == offset && mmio_log[i].value == value)
            return i;
    return -1;
}
static unsigned writes_to(unsigned from, u32 offset)
{
    unsigned n = 0;
    for (unsigned i = from; i < mmio_n; i++)
        n += mmio_log[i].write && mmio_log[i].offset == offset;
    return n;
}
/* The write before entry I of the log (mmio_n: the last write), or -1. */
static int write_before(int i)
{
    while (--i >= 0 && !mmio_log[i].write)
        ;
    return i;
}
#define last_write() write_before((int)mmio_n)

/* The device, gma500's private around it, and an open file's parts. */
static struct drm_psb_private psb = {.ops = &chip_ops};
/* poulsback_sgx.c's identity check, over the register model. */
bool poulsback_sgx_known(struct drm_device *d)
{
    return readl(psb.sgx_reg + chip_ops.gpu->reg_core_id) == chip_ops.gpu->core_id &&
           readl(psb.sgx_reg + chip_ops.gpu->reg_core_revision) == chip_ops.gpu->core_revision;
}
static struct drm_minor minor;
static struct dentry debugfs_root;
static struct device pci;
static struct drm_device *const dev = &psb.dev;
struct file_parts {
    struct poulsback_vm *vm;
    struct poulsback_scene *scene;
    struct drm_sched_entity entity, entity2d;
    u32 arrays;
};
static struct drm_gem_object objs[4];
static struct drm_file job_file;

/* The DPM's free list as the core follows it, for the tests that set dpm_model: from a requester's
 * directory slot through the page tables to the links, with what the BIF keeps of them until INVALDC.
 * Every scene takes two pages from the list's start and gives them back at its end. */
#define DPM_SLOT_TA (REG(REG_BIF_BANK0) >> 4 & 15U)
#define DPM_SLOT_3D (REG(REG_BIF_BANK0) >> 12 & 15U)
static bool dpm_model;
static bool dpm_wrong_load; /* the next load of a list ends with another in the registers */
static struct file_parts *dpm_files[4];
static u32 *dpm_kept[16][POULSBACK_VM_LINK_PAGES];

static u32 *dpm_page(u32 word)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    const u32 phys = word & ~4095U;
    if (phys == page_to_phys(e->directory))
        return page_address(e->directory);
    if (phys == page_to_phys(e->tables[ENGINE_LINK_TABLE]))
        return page_address(e->tables[ENGINE_LINK_TABLE]);
    for (u32 i = 0; i < POULSBACK_VM_LINK_PAGES; i++)
        if (phys == page_to_phys(e->dpm[1][i]))
            return page_address(e->dpm[1][i]);
    for (u32 f = 0; f < ARRAY_SIZE(dpm_files); f++) {
        const struct poulsback_vm *vm = dpm_files[f] ? dpm_files[f]->vm : NULL;
        if (vm && phys == page_to_phys(vm->directory))
            return page_address(vm->directory);
        for (u32 i = 0; vm && i < POULSBACK_VM_LINK_PAGES; i++)
            if (phys == page_to_phys(vm->links->pages[i]))
                return page_address(vm->links->pages[i]);
    }
    return NULL;
}

static u32 *dpm_word(u32 slot, u32 page)
{
    const u32 base = slot == 15U ? REG(REG_BIF_BASE15)
                     : slot      ? REG(REG_BIF_BASE1)
                                 : REG(REG_BIF_BASE0);
    u32 **kept = &dpm_kept[slot][page / 1024U];
    static u32 nowhere;
    if (page >= ENGINE_DPM_PAGES) {
        CHECK(false);
        return &nowhere;
    }
    if (!*kept) {
        const u32 *dir = dpm_page(base);
        const u32 *table = dir ? dpm_page(dir[POULSBACK_VM_TABLE_VA >> 22]) : NULL;
        *kept = table ? dpm_page(table[page / 1024U]) : NULL;
        CHECK(*kept != NULL);
        if (!*kept)
            return &nowhere;
    }
    return *kept + page % 1024U;
}

/* The tail-before the 3D view's load last carried, as the model saw it (REG_DPM_3D_ALLOC >> 16): the
 * TA and 3D views load from one register each, and only the TA's alloc is otherwise modelled. */
static u32 dpm_3d_prev;
static void dpm_model_write(u32 offset, u32 value)
{
    if (!dpm_model)
        return;
    if (offset == REG_BIF_CTRL && (value & 8U)) {
        memset(dpm_kept, 0, sizeof(dpm_kept));
    } else if (offset == REG_DPM_TASK_TA_FREE) {
        const u32 pages = REG(REG_DPM_CONTEXT_PAGES);
        REG(REG_DPM_FREE_STATUS1) = REG(REG_DPM_TA_FREE_LIST) + dpm_wrong_load;
        REG(REG_DPM_FREE_STATUS2) = REG(REG_DPM_TA_ALLOC) >> 16;
        REG(REG_DPM_PAGE_STATUS) = pages << 16;
        REG(REG_DPM_GLOBAL_STATUS) = pages & 0xffff0000U;
        dpm_wrong_load = false;
    } else if (offset == REG_DPM_TASK_3D_FREE) {
        dpm_3d_prev = REG(REG_DPM_3D_ALLOC) >> 16;
    } else if (offset == 0x6a8) {
        for (u32 page = 0; page < ENGINE_DPM_PAGES; page++)
            *dpm_word(DPM_SLOT_TA, page) = (page - 1U) << 16 | ((page + 1U) & 0xffffU);
    }
}

/* Whether SLOT leads to F's links. */
static bool dpm_reaches(const struct file_parts *f, u32 slot)
{
    const u32 *at = dpm_word(slot, 0);
    return at == page_address(f->vm->links->pages[0]);
}

/* A page of F's scene goes behind the last one, through SLOT. */
static void dpm_page_back(const struct file_parts *f, u32 slot)
{
    const u32 list = REG(REG_DPM_FREE_STATUS1), head = list & 0xffffU, tail = list >> 16;
    const u32 next = *dpm_word(slot, head) & 0xffffU;
    u32 *last = dpm_word(slot, tail);
    CHECK(dpm_reaches(f, slot) && next < ENGINE_DPM_PAGES && next != head);
    *last = (*last & 0xffff0000U) | head;
    *dpm_word(slot, head) = tail << 16 | 0xffffU;
    REG(REG_DPM_FREE_STATUS1) = head << 16 | next;
    REG(REG_DPM_FREE_STATUS2) = tail;
}

static void dpm_model_events(const struct poulsback_engine *e, u32 status1)
{
    const struct poulsback_job *job = e ? e->raster_job : NULL;
    if (e && !job && e->mk.ta3d_active) /* the microkernel started the raster itself */
        job = e->ta_job;
    if (!dpm_model || !job || e->state != ENGINE_READY)
        return;
    for (u32 f = 0; f < ARRAY_SIZE(dpm_files); f++) {
        if (!dpm_files[f])
            continue;
        if (job->raster_only && (status1 & EV_PIXELBE_END) && job->vm == dpm_files[f]->vm) {
            /* a store wherever its directory leads */
            if (job->vm != e->links_vm)
                for (u32 page = 0; page < ENGINE_DPM_PAGES; page++)
                    *dpm_word(DPM_SLOT_3D, page) = 0xdeadbeefU;
        } else if (!job->raster_only && (status1 & EV_DPM_3D_MEM_FREE) &&
                   job->vm == dpm_files[f]->vm) {
            /* by either requester */
            dpm_page_back(dpm_files[f], DPM_SLOT_TA);
            dpm_page_back(dpm_files[f], DPM_SLOT_3D);
        }
    }
}

static struct poulsback_engine *boot(void)
{
    struct poulsback_engine *e;
    model_reset();
    /* Mock pages take ascending physical addresses; with none live a boot
     * starts again low, so the suite's many boots stay below 4 GiB (DMA32).
     * Pages a HOLD kept are never touched again: near 4 GiB (0xf0000 pages
     * above the mock's 256 MiB base) the serial starts low as well, and a new
     * page may share a kept page's address, which no check compares. */
    if (!mock_pages_live || mock_page_serial > 0xe0000U)
        mock_page_serial = 0;
    psb.sgx_reg = engine_mmio;
    psb.gtt.gatt_pages = 0x8000;
    psb.gtt.stolen_size = 8U << 20;
    psb.dev.primary = &minor;
    psb.dev.dev = &pci;
    minor.debugfs_root = &debugfs_root;
    e = poulsback_engine_get(dev);
    return IS_ERR(e) ? NULL : e;
}

/* The scheduler queues that still hold a job after an unload kept the engine. The workqueue
 * scheduler is stopped there, not finished: a job of it may still wait in an entity. */
static unsigned kept_jobs(struct poulsback_engine *e)
{
    unsigned left = engine_fini_left;
#if MOCK_SCHED_WQ
    CHECK(left == 0 && mock_sched_parked(&e->sched) && mock_sched_parked(&e->sched2d) &&
          !e->sched.work_tdr.armed && !e->sched2d.work_tdr.armed);
    left = !list_empty(&e->sched.queue) + !list_empty(&e->sched.pending_list) +
           !list_empty(&e->sched2d.queue) + !list_empty(&e->sched2d.pending_list);
#endif
    engine_fini_left = 0;
    return left;
}

/* After a HOLD the boot ends: what the lost engine and the frozen VM layer
 * kept goes with it, and the pinned module with the machine. */
static void reboot(struct poulsback_engine *kept)
{
    if (engine) {
        kept = engine;
        poulsback_engine_unload(dev);
        CHECK(!engine && engine_fini_left == 0);
    }
    if (kept) {
#if MOCK_SCHED_WQ
        mock_sched_end(&kept->sched);
        destroy_workqueue(kept->sched.submit_wq);
        mock_sched_end(&kept->sched2d);
        destroy_workqueue(kept->sched2d.submit_wq);
#endif
        engine_free_memory(kept);
        kfree(kept);
    }
    vm_frozen = false;
    vm_kept_maps.counter = vm_kept_pages.counter = vm_kept_spaces.counter = 0;
    gem_module.refs = 0;
    engine_claim_error = 0;
}

static void open_file(struct poulsback_engine *e, struct file_parts *f)
{
    memset(f, 0, sizeof(*f));
    f->vm = poulsback_vm_create(e->gpu);
    CHECK(f->vm != NULL);
    poulsback_engine_link_vm(e, f->vm);
    CHECK(!poulsback_vm_links_alloc(f->vm));
    for (u32 i = 0; i < ARRAY_SIZE(dpm_files); i++)
        if (!dpm_files[i]) {
            dpm_files[i] = f;
            break;
        }
    f->scene = poulsback_scene_create(f->vm, e->gpu->programs);
    CHECK(!IS_ERR(f->scene));
    f->entity.sched = poulsback_engine_scheduler(e, false);
    f->entity2d.sched = poulsback_engine_scheduler(e, true);
}

static void close_file(struct file_parts *f)
{
    engine_sched_kill(&f->entity);
    engine_sched_kill(&f->entity2d);
    poulsback_scene_put_context(f->scene);
    for (u32 i = 0; i < ARRAY_SIZE(dpm_files); i++)
        if (dpm_files[i] == f)
            dpm_files[i] = NULL;
    poulsback_vm_put(f->vm);
}

static struct poulsback_job *job_common(struct file_parts *f, size_t bytes, u32 bos,
                                        struct drm_sched_entity *entity)
{
    struct poulsback_job *job = kzalloc(bytes, GFP_KERNEL);
    if (!job)
        abort();
    job->spare = kzalloc(sizeof(*job->spare), GFP_KERNEL);
    job->vm = poulsback_vm_get(f->vm);
    job->bos = kvcalloc(bos, sizeof(*job->bos), GFP_KERNEL);
    for (u32 i = 0; i < bos; i++)
        job->bos[i] = &objs[i];
    job->bo_count = bos;
    bo_holds += (int)bos;
    job->submit_ns = ktime_get_ns();
    /* SUBMIT's key, in push order. */
    {
        static u32 serials;
        job->serial = ++serials;
        use_submitted_at[job->serial % ARRAY_SIZE(use_submitted_at)] = ++use_clock;
    }
    poulsback_sched_job_init(&job->base, entity, &job_file);
    drm_sched_job_arm(&job->base);
    drm_sched_entity_push_job(&job->base);
    return job;
}

/* JOB's programs as the microkernel's quads, as SUBMIT packs them: again after a change to them or
 * to the query. */
static void pack(struct poulsback_job *job)
{
    const struct poulsback_gpu *gpu = engine->gpu;
    struct poulsback_mk_packer p;
    job->mk_quads = (struct poulsback_mk_quad *)(job->programs + POULSBACK_JOB_TA_ACTIONS +
                                                 POULSBACK_JOB_RASTER_ACTIONS);
    poulsback_mk_packer_init(&p, job->mk_quads, POULSBACK_MK_JOB_MAX_QUADS);
    CHECK(!poulsback_mk_packer_ta_finish(&p, gpu->microkernel, job->ta, job->ta_count));
    job->mk_ta_quads = p.count;
    CHECK(!poulsback_mk_packer_r3d_begin(&p, gpu->raster_begin.list, gpu->raster_begin.count,
                                         job->query_mask, &job->mk_dpm_word_idx));
    CHECK(!poulsback_mk_packer_r3d_finish(&p, gpu->microkernel, job->raster, job->raster_count));
    job->mk_r3d_quads = p.count - job->mk_ta_quads;
}

/* A job of WIDTH x HEIGHT on the file's scene with the kernel's TA and raster programs. */
static struct poulsback_job *job3d_size(struct file_parts *f, u32 bos, u32 width, u32 height)
{
    struct sgx535_engine121_raster tail = {0};
    struct sgx535_engine121_scene sizes;
    struct poulsback_job *job;
    size_t built = 0;
    struct sgx535_engine121_scene_binding binding = {
        .storage = 1,
        .gpu_va_bytes = f->scene->node.start,
        .allocation_bytes = f->scene->node.size,
        .width = width,
        .height = height,
        .region_array = f->arrays++ & 1,
        .layout_width = POULSBACK_SUBMIT_MAX_SIZE,
        .layout_height = POULSBACK_SUBMIT_MAX_SIZE,
    };
    job = job_common(f,
                     sizeof(*job) +
                         (POULSBACK_JOB_TA_ACTIONS + POULSBACK_JOB_RASTER_ACTIONS) *
                             sizeof(job->programs[0]) +
                         POULSBACK_MK_JOB_MAX_QUADS * sizeof(struct poulsback_mk_quad),
                     bos, &f->entity);
    kref_get(&f->scene->ref);
    job->scene = f->scene;
    job->region_array = binding.region_array;
    job->binding = binding;
    job->ta = job->programs;
    job->raster = job->programs + POULSBACK_JOB_TA_ACTIONS;
    CHECK(!engine->gpu->programs->ta(&binding, job->ta, POULSBACK_JOB_TA_ACTIONS, &built));
    job->ta_count = (u32)built;
    CHECK(!sgx535_engine121_regions(engine->gpu->programs->scene, &binding, &tail));
    job->raster_count = (u32)engine->gpu->programs->raster(&tail, job->raster);
    CHECK(!engine->gpu->programs->scene(width, height, &sizes));
    job->clear_start = sizes.clear_page_start;
    job->clear_count = sizes.clear_page_count;
    if (mk)
        pack(job);
    return job;
}

static struct poulsback_job *job3d(struct file_parts *f, u32 bos)
{
    return job3d_size(f, bos, 64, 64);
}

/* COUNT words of EXPECTED commands. */
static struct poulsback_job *job2d(struct file_parts *f, u32 count, u32 expected)
{
    struct poulsback_job *job = job_common(f, sizeof(*job), 1, &f->entity2d);
    job->twod = true;
    job->words = kvcalloc(count ? count : 1, sizeof(u32), GFP_KERNEL);
    for (u32 i = 0; i < count; i++)
        job->words[i] = 0xc0de0000U + i;
    job->count = count;
    job->expected = expected;
    return job;
}

static void mk_mock_ta_finished_event(struct poulsback_engine *e);
static void mk_mock_r3d_event(struct poulsback_engine *e, u32 ir1_bits);
static void mk_mock_twod_complete_event(struct poulsback_engine *e);

/* The SGX raises STATUS1's events: those EVENT_PDS_ENABLE routes start the
 * microkernel (its mock), the rest reach the engine through the route. A ready
 * engine must have enabled them there: the SGX raises no others. */
static void raise(u32 status1)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    u32 mk_owned = e && e->mk.ready ? status1 & REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) : 0;
    dpm_model_events(e, status1);
    REG(REG_EVENT_STATUS) |= status1;
    if (status1 & EV_TA_FINISHED)
        use_ta_kicked = 0;
    if (mk_owned & EV_TA_FINISHED)
        mk_mock_ta_finished_event(e);
    if (mk_owned & EV_DONE)
        mk_mock_r3d_event(e, (mk_owned & EV_PIXELBE_END ? 0x10U : 0U) |
                                 (mk_owned & EV_DPM_3D_MEM_FREE ? 0x400000U : 0U));
    if (mk_owned & EV_TWOD_COMPLETE)
        mk_mock_twod_complete_event(e);
    if (status1 & ~mk_owned) {
        CHECK(!e || e->state != ENGINE_READY || !(status1 & ~mk_owned & ~REG(REG_HOST_ENABLE)));
        CHECK(engine_interrupt(status1 & ~mk_owned, 0));
    }
}

/* The SGX completes the 3D job in its TA pass: TA end, its raster, the end. */
static void play_3d(void)
{
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
}

static void run_both(struct poulsback_engine *e)
{
    engine_sched_run(&e->sched);
    engine_sched_run(&e->sched2d);
}
static void done_both(struct poulsback_engine *e)
{
    engine_sched_done(&e->sched);
    engine_sched_done(&e->sched2d);
}

/* The engine's debugfs file into the one seq_file. */
static int read_debugfs(void)
{
    int ret;
    debugfs_reads = true;
    ret = engine_seq_show(&engine_seq, NULL);
    debugfs_reads = false;
    return ret;
}
static char show_text[sizeof(((struct seq_file *)0)->buf)];
static const char *show(struct poulsback_engine *e)
{
    struct inode inode = {.i_private = e};
    struct file file = {0};
    struct seq_file *m;
    CHECK(engine_fops.open(&inode, &file) == 0);
    m = file.private_data;
    CHECK(m == &engine_seq && m->private == e && engine_seq_show == engine_show);
    CHECK(read_debugfs() == 0);
    memcpy(show_text, m->buf, sizeof(show_text));
    return show_text;
}
static const char *metrics(void)
{
    static struct seq_file m;
    memset(&m, 0, sizeof(m));
    poulsback_engine_metrics(&m);
    memcpy(show_text, m.buf, sizeof(show_text));
    return show_text;
}

/* debugfs poulsback/hang; the read copies under the engine lock, once, touches no register and
 * gives its copy back. */
static const char *hang(void)
{
    static struct seq_file m;
    unsigned accesses = mmio_n, heap = heap_live, locks = engine_irq_locks;
    memset(&m, 0, sizeof(m));
    CHECK(!poulsback_engine_hang_show(&m, NULL) && mmio_n == accesses && heap_live == heap &&
          !engine_irq_depth && engine_irq_locks == locks + 1);
    memcpy(show_text, m.buf, sizeof(show_text));
    return show_text;
}

/* Unload of an idle engine: everything the boot took is back. */
static void unload_clean(unsigned pages, unsigned heap)
{
    unsigned releases = engine_releases;
    poulsback_engine_unload(dev);
    CHECK(!engine && engine_releases == releases + 1 && !engine_irq_handler);
    CHECK(mock_pages_live == pages && heap_live == heap && gem_module.refs == 0);
    CHECK(engine_wqs_live == 0 && !engine_queued(NULL) && engine_fini_left == 0);
}

static void test_bringup(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, claims = engine_claims, n;
    struct poulsback_engine *e = boot();
    int first, base15, bank0, tareq, inval, clear, pb, dpm, en2, en;
    u32 *dir;
    CHECK(e && e->state == ENGINE_READY && !e->error && e->programmed && e->routed);
    if (!e)
        return;
    CHECK(engine_claims == claims + 1 && engine_irq_handler == engine_irq && engine_irq_dev == dev);
    CHECK(!poulsback_engine_mk_enabled(e));
    CHECK(engine_debugfs_fops == &engine_fops && engine_debugfs_data == e);
    /* the engine's directory and tables below 4 GiB (BIF_BASE15 and PDEs take 32 bits) */
    CHECK(e->directory->gfp & __GFP_DMA32);
    for (n = 0; n < ARRAY_SIZE(e->tables); n++)
        CHECK(e->tables[n] && (e->tables[n]->gfp & __GFP_DMA32));
    /* The probe's state is read before the first write. */
    for (first = 0; first < (int)mmio_n && !mmio_log[first].write; first++)
        ;
    CHECK(first >= 2 && mmio_log[0].offset == sgx535.reg_core_id &&
          mmio_log[1].offset == sgx535.reg_core_revision);
    /* Code banks, bootstrap, the kernel directory and idle routing with an
     * INVALDC, the DPM program, then the host enables last. */
    base15 = find_write(0, REG_BIF_BASE15, (u32)page_to_phys(e->directory));
    bank0 = find_write(base15, REG_BIF_BANK0, ENGINE_BANK0_IDLE);
    tareq = find_write(bank0, REG_TA_REQ_BASE, POULSBACK_VM_PARAM_VA);
    inval = find_write(tareq, REG_BIF_CTRL, 8);
    clear = find_write(inval, REG_BIF_CTRL, 0);
    pb = find_write(clear, 0x664, 5);
    dpm = find_write(clear, 0x600, POULSBACK_VM_TABLE_VA);
    en2 = find_write(dpm, REG_HOST_ENABLE2, ENGINE_HOST_ENABLE2);
    en = find_write(en2, REG_HOST_ENABLE, ENGINE_HOST_ENABLE);
    CHECK(find_write(0, REG_PDS_EXEC_BASE, POULSBACK_VM_PDS_EXEC_BASE) <
          find_write(0, 0xca0, 0xc07c));
    /* Banks 0 to 2, which nothing uses, at address 0: no file maps it. */
    for (n = 0; n < 3; n++)
        CHECK(find_write(0, 0xa0c + 4 * n, 0) <
                  find_write(0, REG_PDS_EXEC_BASE, POULSBACK_VM_PDS_EXEC_BASE) &&
              REG(0xa0c + 4 * n) == 0 && writes_to(0, 0xa0c + 4 * n) == 1);
    CHECK(find_write(0, 0xca0, 0xc07c) < base15 && base15 > first);
    CHECK(bank0 > base15 && tareq > bank0 && inval == tareq + 2 && clear == inval + 1);
    CHECK(dpm > clear && en2 > dpm && en == en2 + 1 && en == last_write());
    /* The pool sharing bits once, before the DPM program's TA and 3D load tasks. */
    CHECK(pb > clear && pb < dpm && pb < find_write(clear, 0x618, POULSBACK_VM_TABLE_VA) &&
          writes_to(0, 0x664) == 1 && find_write(0, 0x684, 1) > pb && find_write(0, 0x680, 1) > pb);
    CHECK(REG(REG_EVENT_STATUS) == 1U << 31 && !REG(0x118) && !REG(0x138));
    /* Both DPM areas, their tables and the kernel directory that maps them. */
    /* The parameter area is 8192 pages; the table area 256 KiB, 64 pages:
     * 8 + 1 tables, the last one's PTEs past the area invalid. */
    CHECK(ENGINE_TABLE_PAGES == 64 && ENGINE_DEVICE_TABLES == 9);
    CHECK(mock_pages_live == pages + ENGINE_DPM_PAGES + ENGINE_TABLE_PAGES + ENGINE_DEVICE_TABLES +
                                 1 + POULSBACK_MK_PAGES);
    {
        poulsback_mk_u64 mk_phys[POULSBACK_MK_PAGES];
        for (n = 0; n < POULSBACK_MK_PAGES; n++) {
            CHECK(e->mk.pages[n] && (e->mk.pages[n]->gfp & __GFP_DMA32));
            mk_phys[n] = e->mk.pages[n] ? page_to_phys(e->mk.pages[n]) : 0;
        }
        CHECK(poulsback_mk_layout_valid(page_address(e->mk.pages[0]), page_address(e->mk.pages[1]),
                                        page_address(e->mk.pages[2]), mk_phys));
    }
    dir = page_address(e->directory);
    CHECK(e->table_pde[0] && dir[e->table_index[0]] == e->table_pde[0] &&
          dir[e->table_index[ENGINE_DEVICE_TABLES - 1]] == e->table_pde[ENGINE_DEVICE_TABLES - 1]);
    CHECK(e->table_index[8] == poulsback_vm_pde_index(POULSBACK_VM_TABLE_VA));
    {
        const u32 *last = page_address(e->tables[8]);
        CHECK(last[0] && last[64 - 1] && !last[64] && !last[1023]);
    }
    CHECK(e->cpu_qos.added && e->cpu_qos.value == PM_QOS_DEFAULT_VALUE && !e->qos_held);
    CHECK(mock_sched_bound(&e->sched) == POULSBACK_OVERLAP_JOBS_3D && twod_bound(e, 1) &&
          e->sched.timeout == ENGINE_JOB_TIMEOUT_MS && e->fence_context);
    /* A second user finds it up: no second bring-up. */
    n = mmio_n;
    CHECK(poulsback_engine_get(dev) == e && mmio_n == n && engine_claims == claims + 1);
    CHECK(
        strstr(show(e), "state ready error 0 ") &&
        strstr(
            show_text,
            "lost held 0 kept_maps 0 kept_bytes 0 kept_spaces 0 held_bytes 0 fb_held 0 fb_pending 0\n") &&
        strstr(show_text, "core_id 01130000 revision 00010201"));
    CHECK(strstr(metrics(), "gpu.state ready\n") &&
          strstr(show_text, "gtt.aperture_pages 32768\n"));
    unload_clean(pages, heap);
    CHECK(strstr(metrics(), "gpu.state none\n"));
}

/* A claim the SGX source refuses touches nothing; a bring-up that fails is a
 * loss (HOLD): no write after the failure, -EIO from then on, pinned. */
static void test_bringup_refused(void)
{
    unsigned pages = mock_pages_live, errs = gem_drm_errs, n;
    struct poulsback_engine *e;
    engine_claim_error = -EBUSY;
    model_reset();
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EBUSY) && !engine && mmio_n == 0);
    CHECK(mock_pages_live == pages && gem_module.refs == 0 && !poulsback_vm_frozen());
    engine_claim_error = 0;

    /* Another core: refused on the probe's readback, before any write. */
    model_reset();
    REG(sgx535.reg_core_id) = 0x01120000U;
    e = poulsback_engine_get(dev);
    CHECK(e == ERR_PTR(-EIO) && engine && engine->state == ENGINE_WEDGED &&
          engine->error == -ENODEV && mmio_writes == 0);
    CHECK(poulsback_vm_frozen() && gem_module.refs == 1 && gem_drm_errs == errs + 1);
    n = mmio_n;
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO) && mmio_n == n);
    CHECK(strstr(show(engine), "state wedged error -19 "));
    /* Unload keeps the lost engine: no power-down write, every page kept. */
    pages = mock_pages_live;
    e = engine;
    poulsback_engine_unload(dev);
    CHECK(!engine && mmio_writes == 0 && mock_pages_live == pages && gem_module.refs == 1);
    reboot(e);

    /* An INVALDC whose readback keeps bit 3: nothing after it is written. */
    pages = mock_pages_live;
    model_reset();
    invaldc_stuck = true;
    e = poulsback_engine_get(dev);
    CHECK(e == ERR_PTR(-EIO) && engine && engine->error == -EIO);
    CHECK(find_write(0, REG_BIF_CTRL, 8) == last_write() - 1 &&
          find_write(0, 0x600, POULSBACK_VM_TABLE_VA) < 0 && !REG(REG_HOST_ENABLE) &&
          !engine_irq_handler);
    reboot(NULL);
    CHECK(mock_pages_live == pages);
}

/* A host allocation that bring-up's memory half refuses (the directory, a DPM
 * page, a table, a work queue, either scheduler) wrote no register: it fails
 * cleanly like the MK-page refusal, giving back what it took and the claim,
 * with no HOLD, and the next claim brings the engine up. */
static void test_bringup_alloc_refused(void)
{
    static const unsigned page_fails[] = {1, 2, ENGINE_DPM_PAGES + 2, ENGINE_DPM_PAGES + 4};
    unsigned pages = mock_pages_live, heap = heap_live, releases;
    struct poulsback_engine *e;
    for (unsigned step = 0; step < ARRAY_SIZE(page_fails) + 3; step++) {
        model_reset();
        releases = engine_releases;
        if (step < ARRAY_SIZE(page_fails))
            mock_page_fail_in = POULSBACK_MK_PAGES + page_fails[step];
        else if (step == ARRAY_SIZE(page_fails))
            engine_wq_fail = true;
        else
            engine_sched_fail = step - ARRAY_SIZE(page_fails);
        CHECK(poulsback_engine_get(dev) == ERR_PTR(-ENOMEM));
        mock_page_fail_in = 0;
        engine_wq_fail = false;
        engine_sched_fail = 0;
        CHECK(!engine && mmio_n == 0 && engine_releases == releases + 1);
        CHECK(mock_pages_live == pages && heap_live == heap && gem_module.refs == 0 &&
              !poulsback_vm_frozen() && !engine_irq_handler);
        CHECK(engine_wqs_live == 0 && engine_qos_live == 0);
    }
    e = boot();
    CHECK(e && e->state == ENGINE_READY);
    if (e)
        unload_clean(pages, heap);
}

/* Two 3D jobs of one file: A's TA, then A's raster with B's TA beside it
 * (the other DPM context, the 3D's USSE idle around B's program), each
 * fence at its raster's end, each job's holds released at free_job, the
 * hardware fences freed after a grace period. */
static void test_job_3d(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, signals, from, first;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b;
    struct dma_fence *fa, *fb;
    struct file_parts f;
    u32 sa, sb;
    u8 *root;
    CHECK(e != NULL);
    if (!e)
        return;
    sgx535_metrics_active = true;
    sgx535_engine_active = true;
    first = transitions_n;
    open_file(e, &f);
    a = job3d(&f, 2);
    b = job3d(&f, 1);
    sa = a->serial;
    sb = b->serial;
    root = page_address(f.scene->pages[a->clear_start]);
    memset(root, 0xa5, PAGE_SIZE);
    CHECK(bo_holds == 3 && engine_sched_run(&e->sched) == 2);
    fa = a->done;
    fb = b->done;
    CHECK(fa && fb && a->base.parent == fa && !a->spare && fa->ops == &engine_fence_ops);
    CHECK(fa->context == e->fence_context && fa->seqno == 1 && fb->seqno == 2);
    CHECK(atomic_read(&e->fences) == 2 && gem_module.refs == 2 && e->qos_held &&
          e->cpu_qos.value == ENGINE_CPU_LATENCY_US);
    CHECK(e->start_ta == a && e->wait3d[0] == b && engine_queued(e->wq) == 1);
    CHECK(strstr(metrics(), "gpu.queue.3d_wait 1\ngpu.queue.ta 1\n") &&
          strstr(show_text, "gpu.queue.hw_3d 2\n"));

    /* A's TA: the scene root cleared, its directory in slot 0, its program
     * with the USE cache invalidate before the kick. */
    from = mmio_n;
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == a && !e->start_ta);
    CHECK(root[0] == 0 && root[PAGE_SIZE - 1] == 0);
    CHECK(find_write((int)from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) >= 0);
    CHECK(find_write((int)from, REG_DPM_CONTEXT_ID, DPM_CONTEXT_ALLOC_LS(a->dpm)) >= 0);
    CHECK(REG(REG_BIF_BANK0) == 0xf0f0fU &&
          find_write((int)from, REG_USE_CACHE, 1) == write_before(last_write()));
    CHECK(mmio_log[last_write()].offset == 0x200 && mmio_log[last_write()].value == 1);
    CHECK(!dma_fence_is_signaled(fa) && engine_sched_done(&e->sched) == 0);

    /* A's TA finishes: the interrupt writes the TPC flush and leaves its wait
     * and the TA's end to ta_end_work, which acks it and starts A's raster; then B's TA. */
    from = mmio_n;
    REG(REG_DPM_PAGE_STATUS) = 37U << 16;
    tpc_flush_reads = 3;
    raise(EV_TA_FINISHED);
    CHECK(find_write((int)from, REG_TE_TPCCONTROL, TPC_FLUSH) >= 0 &&
          find_write((int)from, REG_HOST_CLEAR, EV_TPC_FLUSH) < 0 && tpc_flush_reads == 3);
    CHECK(e->ta_job == a && e->ta_ending == a && !e->start_raster && engine_queued(e->wq) == 1);
    usse_busy_reads = 2;
    CHECK(engine_run_work(NULL) == 2 && e->raster_job == a && e->ta_job == b && !e->ta_ending);
    /* the flush acked before A's raster starts (its ISP reset) */
    CHECK(find_write((int)from, REG_HOST_CLEAR, EV_TPC_FLUSH) <
              find_write((int)from, REG_SOFT_RESET, 0x20) &&
          e->ta_pages == 37);
    CHECK(!tpc_flush_reads && e->tpc_wait.count == 1 && e->tpc_wait.late == 1 &&
          !e->tpc_wait.slept && e->usse_wait.late == 1 && !e->usse_wait.slept);
    CHECK(find_write((int)from, 0x080, 0x20) >= 0 && find_write((int)from, 0x428, 1) >= 0);
    CHECK(b->dpm == !a->dpm && e->ta_in_raster == 1 && writes_to(from, REG_DMS_CTRL) == 2);
    CHECK(find_write((int)from, REG_DMS_CTRL, 0x05188200U | DMS_DISABLE_VERTEX_PIXEL_EVENT) >= 0 &&
          REG(REG_DMS_CTRL) == 0x05188200U && mmio_log[last_write()].offset == 0x200);

    /* A's raster ends over two interrupts; only then its fence. */
    signals = engine_fence_signals;
    raise(EV_PIXELBE_END);
    CHECK(!dma_fence_is_signaled(fa) && e->raster_job == a);
    raise(EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(fa) && !fa->error && !dma_fence_is_signaled(fb));
    CHECK(engine_fence_signals == signals + 1 && e->jobs == 1 && !e->raster_job && e->ta_job == b);
    CHECK(engine_sched_done(&e->sched) == 1 && jobs_released == 1 && bo_holds == 1);
    CHECK(gem_rcu_pending != NULL);
    CHECK(atomic_read(&e->fences) == 1 && gem_module.refs == 2);

    /* B: TA end, raster, done; then the engine is idle. */
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(fb) && e->jobs == 2 && REG(REG_BIF_BANK0) == ENGINE_BANK0_IDLE);
    CHECK(engine_sched_done(&e->sched) == 1 && jobs_released == 2 && bo_holds == 0);
    CHECK(atomic_read(mock_sched_running(&e->sched)) == 0 && engine_sched_fences_live == 0);
    CHECK(atomic_read(&e->fences) == 0 && gem_module.refs == 2);
    gem_rcu_grace();
    CHECK(gem_module.refs == 0 && engine_fence_resignals == 0 && e->irqs == 5);
    {
        static const u64 phases[POULSBACK_SUBMIT_PHASES] = {2000, 6000, 3000, 9000};
        poulsback_engine_account_submit(e, phases, 4);
        poulsback_engine_account_submit(e, phases, 7);
    }
    CHECK(strstr(show(e), "submit_us_per_job begin 2 resolve 6 build 3 push 9 bos_per_job 5\n"));
    CHECK(strstr(show(e), "jobs 2 oom_resumes 0 zls_raised 0 ta_pages 37 max 37\n") &&
          strstr(show_text, "overlap twod_in_raster 0 ta_beside_3d 1 ") &&
          strstr(show_text, "polls tpc_flush count 2 late 1 max_ns 4000 usse_drain count 1 slept 0"
                            " max_ns 3000 dpm_load count 0 slept 0 max_ns 0\n"));
    CHECK(strstr(metrics(), "gpu.jobs_3d 2\n") && strstr(show_text, "gpu.fence_3d.count 2\n") &&
          strstr(show_text, "gpu.queue.hw_3d 0\n") && e->metrics.ta_busy_ns > 0);
    {
        /* the 3D core's union: disjoint, overlapping, contained and never-started jobs */
        struct poulsback_engine_metrics t = {0};
        engine_metrics_core3d(&t, 100, 200);
        engine_metrics_core3d(&t, 300, 400);
        CHECK(t.core3d_busy_ns == 200);
        engine_metrics_core3d(&t, 350, 500);
        CHECK(t.core3d_busy_ns == 300 && t.core3d_end_ns == 500);
        engine_metrics_core3d(&t, 420, 480);
        engine_metrics_core3d(&t, 0, 900);
        CHECK(t.core3d_busy_ns == 300 && t.core3d_end_ns == 500);
    }
    /* the engine's own: both jobs' TA start to done, no overlap counted twice */
    CHECK(e->metrics.core3d_busy_ns >= e->metrics.raster_busy_ns &&
          e->metrics.core3d_busy_ns <= e->metrics.fence3d.sum_ns &&
          strstr(show_text, "gpu.3d_core_busy_ns "));
    /* The CPU latency limit goes once the engine stays idle. */
    CHECK(e->qos_held && engine_fire(&e->qos_relax) && !e->qos_held &&
          e->cpu_qos.value == PM_QOS_DEFAULT_VALUE);
    /* The transition records: each job's run, host TA start and end, raster
     * start and end, in that order, and every interrupt. */
    for (unsigned i = 0; i < 2; i++) {
        u32 s = i ? sb : sa;
        int run = transition_at(first, POULSBACK_TRANSITION_RUN, s),
            ta = transition_at(first, POULSBACK_TRANSITION_TA_START, s),
            ta_end = transition_at(first, POULSBACK_TRANSITION_TA_END, s),
            raster = transition_at(first, POULSBACK_TRANSITION_RASTER_START, s),
            end = transition_at(first, POULSBACK_TRANSITION_RASTER_END, s);
        CHECK(run >= 0 && run < ta && ta < ta_end && ta_end < raster && raster < end);
        CHECK(transitions_of(first, POULSBACK_TRANSITION_TA_START, s, POULSBACK_TRANSITION_HOST) ==
                  1 &&
              transitions_of(first, POULSBACK_TRANSITION_TA_END, s, POULSBACK_TRANSITION_HOST) ==
                  1 &&
              transitions_of(first, POULSBACK_TRANSITION_RASTER_END, s, 0) == 1);
    }
    CHECK(transitions_of(first, POULSBACK_TRANSITION_IRQ, ~0U, ~0U) == 5 &&
          transitions_n == first + 15);
    sgx535_engine_active = false;
    sgx535_metrics_active = false;
    close_file(&f);
    CHECK(scene_bytes == 0);
    unload_clean(pages, heap);
}

/* B's TA beside A's raster finds the 3D's USSE still busy when the
 * drain's 100 ms end (a legal pixel task that long). No HOLD: DMS goes back to
 * the value read, nothing of B's TA program, USE cache invalidate or kick runs
 * beside the raster, and B's TA starts alone at A's raster end (its directory
 * written, no drain). */
static void test_ta_drain_deferred(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b;
    struct dma_fence *fa, *fb;
    struct file_parts f;
    int from;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 2);
    b = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 2);
    fa = a->done;
    fb = b->done;
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == a);
    REG(REG_DPM_PAGE_STATUS) = 37U << 16;
    raise(EV_TA_FINISHED);
    from = (int)mmio_n;
    /* the slots never idle within the wait */
    usse_busy_reads = ~0U;
    engine_run_work(NULL);
    usse_busy_reads = 0;
    CHECK(e->state == ENGINE_READY);
    if (e->state != ENGINE_READY) {
        /* the base tree's HOLD: as test_timeout_hold's end */
        (void)engine_sched_done(&e->sched);
        close_file(&f);
        poulsback_engine_unload(dev);
        reboot(e);
        return;
    }
    CHECK(e->raster_job == a && !e->ta_job && e->wait3d[0] == b &&
          strstr(show(e), " ta_deferred 1"));
    CHECK(REG(REG_DMS_CTRL) == 0x05188200U && writes_to((unsigned)from, REG_DMS_CTRL) == 2);
    /* nothing of B's TA after the drain's DMS disable (A's raster started before it) */
    from = find_write(from, REG_DMS_CTRL, 0x05188200U | DMS_DISABLE_VERTEX_PIXEL_EVENT);
    CHECK(from >= 0 && find_write(from, REG_USE_CACHE, 1) < 0 && find_write(from, 0x200, 1) < 0);
    CHECK(find_write(from, REG_DPM_CONTEXT_ID,
                     DPM_CONTEXT_ALLOC_LS(a->dpm) | DPM_CONTEXT_DALLOC(a->dpm)) > from);
    CHECK(e->usse_wait.late == 1 && e->usse_wait.slept == 1 &&
          e->usse_wait.max_ns >= ENGINE_WAIT_NS);
    CHECK(!dma_fence_is_signaled(fb));

    /* A's raster ends: B's TA starts alone, in A's DPM context's other half. */
    from = (int)mmio_n;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(fa) && !fa->error);
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == b && !e->wait3d[0]);
    /* the restart clears the root it may have started (B's first start skipped
     * it), counted as other, not as an out-of-memory abort */
    CHECK(e->root_clears[ENGINE_ROOT_OOM_ABORT] == 0 && e->root_clears[ENGINE_ROOT_OTHER] == 1);
    CHECK(find_write(from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) >= 0 &&
          writes_to((unsigned)from, REG_DMS_CTRL) == 0 &&
          find_write(from, REG_USE_CACHE, 1) == write_before(last_write()));
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(fb) && !fb->error && e->jobs == 2);
    CHECK(strstr(show(e), " ta_deferred 1"));
    CHECK(engine_sched_done(&e->sched) == 2);
    gem_rcu_grace();
    close_file(&f);
    unload_clean(pages, heap);
}

/* One 3D job of F, from its submission to its fence, alone on the engine. */
static void run_3d_alone(struct poulsback_engine *e, struct file_parts *f)
{
    struct poulsback_job *j = job3d(f, 1);
    const unsigned marks = errsites;
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play_3d();
    CHECK(dma_fence_is_signaled(j->done) && !j->done->error && engine_sched_done(&e->sched) >= 1);
    CHECK(errsites == marks);
}

/* F's list as the DPM would follow it: from the registers while it is loaded, else as it was kept. */
static bool dpm_whole(const struct poulsback_engine *e, const struct file_parts *f)
{
    struct poulsback_vm_links l = *poulsback_vm_links(f->vm);
    if (e->links_vm == f->vm) {
        l.list = REG(REG_DPM_FREE_STATUS1);
        l.previous = REG(REG_DPM_FREE_STATUS2) & 0xffffU;
    }
    return engine_links_whole(&l);
}

static struct poulsback_job *job_ro(struct file_parts *f);

/* A raster-only job of F, alone on the 3D core. */
static void run_ro_alone(struct poulsback_engine *e, struct file_parts *f)
{
    struct poulsback_job *j = job_ro(f);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->raster_job == j);
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(j->done) && !j->done->error && engine_sched_done(&e->sched) == 1);
}

/* The page table's entries of the links reach memory at each turn. */
static unsigned links_flushed;
static void links_flush(void *address)
{
    links_flushed += address == page_address(engine->tables[ENGINE_LINK_TABLE]);
}

/* A link that the DPM's last store brings only while the engine waits. */
static u32 *late_link, late_value;
static void store_late_link(void)
{
    if (late_link)
        *late_link = late_value;
    late_link = NULL;
}

/* Each space's free list, over the DPM's model: made anew once, then loaded as its last scene left it,
 * and out of the reach of another space's job. */
static void test_links(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, live;
    struct poulsback_engine *e;
    struct file_parts a, b, c;
    struct poulsback_job *j, *twod;
    int from, at;
    u32 made;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    from = (int)mmio_n;
    run_3d_alone(e, &a);
    at = find_write(from, 0x6a8, 1);
    CHECK(e->links_vm == a.vm && e->links_made == 1 && at > find_write(from, REG_BIF_CTRL, 8) &&
          at > find_write(from, 0x664, 5) && find_write(at, 0x200, 1) > at);
    from = (int)mmio_n;
    run_3d_alone(e, &a);
    CHECK(!writes_to((unsigned)from, REG_DPM_TASK_TA_FREE) && e->links_made == 1);
    run_3d_alone(e, &b);
    CHECK(e->links_vm == b.vm && e->links_made == 2 && !e->links_switched);

    /* A's list again, as its two scenes left it, after INVALDC and before the TA; nothing made */
    from = (int)mmio_n;
    run_3d_alone(e, &a);
    at = find_write(from, REG_DPM_TA_FREE_LIST, 3U << 16 | 4U);
    CHECK(e->links_switched == 1 && e->links_made == 2 && find_write(from, 0x6a8, 1) < 0 &&
          at > find_write(from, REG_BIF_CTRL, 8) && find_write(at, REG_DPM_TASK_TA_FREE, 1) > at &&
          find_write(at, REG_DPM_TASK_3D_FREE, 1) > at &&
          find_write(at, 0x200, 1) > find_write(at, REG_DPM_TASK_3D_FREE, 1));

    CHECK(engine_mte_pt(e, 3000) == (u32 *)page_address(a.vm->links->pages[2]) + 952);

    /* B's raster-only job writes wherever it can; A's list is only shown again */
    mock_flush_hook = links_flush;
    links_flushed = 0;
    run_ro_alone(e, &b);
    CHECK(!e->links_shown && links_flushed == 1 && dpm_whole(e, &a) && dpm_whole(e, &b));
    from = (int)mmio_n;
    run_3d_alone(e, &a);
    CHECK(links_flushed == 2);
    mock_flush_hook = NULL;
    CHECK(e->links_reshown == 1 && e->links_switched == 1 && e->links_made == 2 &&
          !writes_to((unsigned)from, REG_DPM_TASK_TA_FREE) && dpm_whole(e, &a));
    /* one of A's own hides nothing, and one of A's shows what B's hid */
    run_ro_alone(e, &a);
    CHECK(e->links_shown);
    run_ro_alone(e, &b);
    run_ro_alone(e, &a);
    CHECK(e->links_shown);
    run_3d_alone(e, &a);
    /* hidden, and then a change of space */
    run_ro_alone(e, &b);
    run_3d_alone(e, &b);
    run_3d_alone(e, &a);
    CHECK(e->links_switched == 3 && e->links_made == 2 && dpm_whole(e, &a) && dpm_whole(e, &b));

    /* B's raster-only job waits for the end of A's scene, which goes on beside B's 2D job */
    j = job3d(&a, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->ta_job == j);
    (void)job_ro(&b);
    (void)engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == j && !e->raster_job && e->links_shown);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == j && e->links_shown);
    twod = job2d(&b, 4, 1);
    engine_sched_run(&e->sched2d);
    engine_run_work(NULL);
    CHECK(e->job2d == twod && REG(REG_BIF_BASE1) == poulsback_vm_directory(b.vm) && e->links_shown);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    /* ... and starts beside it: the 2D job follows no link */
    CHECK(e->job2d == twod && e->raster_job && e->raster_job->raster_only && !e->links_shown);
    raise(EV_PIXELBE_END);
    /* A's next TA waits for the 2D job, so nothing runs when its list is shown */
    (void)job3d(&a, 1);
    (void)engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(!e->ta_job && !e->links_shown);
    REG(REG_TWOD_BLIT_STATUS) = twod->start + 1;
    raise(EV_TWOD_COMPLETE);
    engine_run_work(NULL);
    CHECK(e->ta_job && e->links_shown && e->links_vm == a.vm);
    play_3d();
    done_both(e);
    CHECK(dpm_whole(e, &a) && dpm_whole(e, &b) && e->links_made == 2);

    /* pages that did not come back, and a load that ends with another list: made anew, no loss */
    REG(REG_DPM_PAGE_STATUS) = 5U << 16;
    run_3d_alone(e, &b);
    CHECK(e->links_taken == 1 && e->links_made == 2);
    REG(REG_DPM_GLOBAL_STATUS) = 5U << 16;
    from = (int)mmio_n;
    e->zls_raised = true;
    run_3d_alone(e, &a);
    /* the program that makes a list has the limit, too */
    CHECK(e->links_taken == 2 && e->links_made == 3 && !e->zls_raised &&
          writes_to((unsigned)from, REG_DPM_ZLS_THRESHOLD) == 1);
    REG(REG_DPM_GLOBAL_STATUS) = 5U << 16;
    run_3d_alone(e, &b);
    CHECK(e->links_taken == 3 && e->links_made == 4 && e->state == ENGINE_READY);
    run_3d_alone(e, &a);
    dpm_wrong_load = true;
    run_3d_alone(e, &b);
    CHECK(e->links_taken == 3 && e->links_made == 6 && e->state == ENGINE_READY &&
          dpm_whole(e, &b));
    /* the last link reaches memory during the wait; it never does, on either side of the end */
    CHECK(!e->links_late && !e->links_broken);
    made = e->links_made;
    late_link = dpm_word(DPM_SLOT_TA, REG(REG_DPM_FREE_STATUS1) >> 16);
    late_value = *late_link;
    *late_link = 0xffffffffU;
    engine_sleep_hook = store_late_link;
    run_3d_alone(e, &a);
    engine_sleep_hook = NULL;
    CHECK(e->links_late == 1 && !e->links_broken && !late_link);
    run_3d_alone(e, &b);
    CHECK(e->links_made == made && dpm_whole(e, &b));
    *dpm_word(DPM_SLOT_TA, REG(REG_DPM_FREE_STATUS2) & 0xffffU) ^= 1U;
    run_3d_alone(e, &a);
    CHECK(e->links_late == 1 && e->links_broken == 1);
    run_3d_alone(e, &b);
    CHECK(e->links_made == made + 1 && dpm_whole(e, &b));
    e->links_made = made;
    e->links_broken = 0;
#if POULSBACK_SELFCHECK
    /* a link lost while the list was loaded, at a change of space and at the turn back */
    CHECK(!e->links_broken);
    *dpm_word(DPM_SLOT_TA, 3000) = 0;
    run_3d_alone(e, &a);
    CHECK(e->links_broken == 1);
    run_3d_alone(e, &b);
    CHECK(e->links_made == 7 && dpm_whole(e, &b));
    run_ro_alone(e, &a);
    *((u32 *)page_address(b.vm->links->pages[2]) + 9) ^= 1U << 16; /* the way back alone */
    run_3d_alone(e, &b);
    CHECK(e->links_broken == 2 && e->links_made == 8 && dpm_whole(e, &b));
#endif
    CHECK(strstr(show(e), "\ndpm_lists switched "));

    /* a space that goes while its list is loaded, and one that never had a TA */
    open_file(e, &c);
    run_ro_alone(e, &c);
    CHECK(!e->links_shown);
    close_file(&b);
    gem_rcu_grace();
    live = mock_pages_live;
    run_3d_alone(e, &a);
    gem_rcu_grace();
    CHECK(mock_pages_live + POULSBACK_VM_LINK_PAGES < live && e->links_vm == a.vm);
    close_file(&c);
    close_file(&a);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* The turn to a space whose whole list is still loaded: the entries are shown (the link table reaches
 * memory) before the INVALDC, so a job after the invalidate never translates through the space that ran
 * before; the TA and 3D free-list loads each carry the list's own tail-before, not 0; and the
 * kept-whole flag is cleared with the load, so a later loss or power-down finds nothing falsely whole. */
static int links_shown_at;
static void links_turn_flush(void *address)
{
    if (links_shown_at < 0 && address == page_address(engine->tables[ENGINE_LINK_TABLE]))
        links_shown_at = (int)mmio_n;
}
static void test_links_turn_guard(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e;
    struct file_parts a, b;
    u32 prev;
    int from, inval;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    run_3d_alone(e, &a);
    run_3d_alone(e, &b);
    prev = poulsback_vm_links(a.vm)->previous;
    CHECK(e->links_vm == b.vm && poulsback_vm_links(a.vm)->whole);

    links_shown_at = -1;
    dpm_3d_prev = 0xffffU;
    mock_flush_hook = links_turn_flush;
    from = (int)mmio_n;
    CHECK(engine_links_take(e, a.vm) == 0);
    mock_flush_hook = NULL;

    inval = find_write(from, REG_BIF_CTRL, 8);
    CHECK(e->links_switched == 1 && inval >= 0);
    CHECK(links_shown_at >= 0 && links_shown_at <= inval);
    CHECK(prev != 0 && find_write(from, REG_DPM_TA_ALLOC, prev << 16) > inval);
    CHECK(find_write(from, REG_DPM_3D_ALLOC, prev << 16) > inval && dpm_3d_prev == prev);
    CHECK(!poulsback_vm_links(a.vm)->whole);

    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* A list built anew (engine_links_make): this core reads the made link pages from memory, so every one
 * of the space's link pages must reach memory before the DPM loads from them. Force the made path (the
 * kept list not whole) and watch each page flush. */
static void *made_pages[POULSBACK_VM_LINK_PAGES];
static unsigned made_flushed;
static void links_made_flush(void *address)
{
    u32 i;
    for (i = 0; i < POULSBACK_VM_LINK_PAGES; i++)
        if (address == made_pages[i])
            made_flushed |= 1U << i;
}
static void test_links_made_guard(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, made;
    struct poulsback_engine *e;
    struct file_parts a, b;
    u32 i;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    run_3d_alone(e, &b);
    made = e->links_made;
    for (i = 0; i < POULSBACK_VM_LINK_PAGES; i++)
        made_pages[i] = page_address(poulsback_vm_links(a.vm)->pages[i]);
    poulsback_vm_links(a.vm)->whole =
        false; /* so the turn makes A's list anew, not switches to it */

    made_flushed = 0;
    mock_flush_hook = links_made_flush;
    CHECK(engine_links_take(e, a.vm) == 0);
    mock_flush_hook = NULL;

    CHECK(e->links_made == made + 1 && e->links_vm == a.vm);
    CHECK(made_flushed == (1U << POULSBACK_VM_LINK_PAGES) - 1U);

    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* A raster-only job of another space, with a space's whole list loaded: the engine turns the entries to
 * its own pages (the link table reaches memory) before the raster-only INVALDC, so the job never
 * translates through the loaded list. */
static void test_links_raster_turn_guard(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e;
    struct poulsback_job *rb;
    struct file_parts a, b;
    int from, inval;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &b);
    run_3d_alone(e, &a);
    CHECK(e->links_vm == a.vm && e->links_shown);

    /* Rule 1 leaves a raster-only that would turn the links to raster_work; it is raster_work that
     * shows the entries (the link table reaches memory) and then INVALDCs. */
    rb = job_ro(&b);
    CHECK(engine_sched_run(&e->sched) == 1);
    links_shown_at = -1;
    mock_flush_hook = links_turn_flush;
    from = (int)mmio_n;
    engine_run_work(NULL);
    mock_flush_hook = NULL;

    inval = find_write(from, REG_BIF_CTRL, 8);
    CHECK(e->raster_job == rb && !e->links_shown && inval >= 0);
    CHECK(links_shown_at >= 0 && links_shown_at <= inval);
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(rb->done) && !rb->done->error && engine_sched_done(&e->sched) == 1);

    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* Rule 1: a raster-only job that would turn the links (show a set other than the one that stands now)
 * is left to raster_work, not kicked in the event; one whose entries already stand right is kicked in
 * the event. The DPM may not have stored its last link to the space that just ended by its memory-free
 * event, and a turn in the event could drop that store; raster_work runs after the event. */
static void test_links_raster_defer(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, now0, turn0;
    struct poulsback_engine *e;
    struct poulsback_job *ahead, *rb;
    struct file_parts a, b;
    int from;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    /* build each space's raster-only region table, so the deferral below is the turn, not the table */
    run_3d_alone(e, &a);
    run_ro_alone(e, &a);
    run_3d_alone(e, &b);
    run_ro_alone(e, &b);
    run_3d_alone(e, &a);
    CHECK(e->links_vm == a.vm && e->links_shown);

    /* same space, entries already right: kicked in the event (rasters_now, no turn deferral) */
    now0 = e->rasters_now;
    turn0 = e->rasters_later[ENGINE_RASTER_TURN];
    ahead = job_ro(&a);
    from = (int)mmio_n;
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->raster_job == ahead && writes_to((unsigned)from, 0x428) == 1 &&
          e->rasters_now == now0 + 1 && e->rasters_later[ENGINE_RASTER_TURN] == turn0);

    /* another space while a's entries stand: left to raster_work, not kicked in the event */
    now0 = e->rasters_now;
    rb = job_ro(&b);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ready3d[0] == rb);
    from = (int)mmio_n;
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(ahead->done) && engine_sched_done(&e->sched) == 1 &&
          !e->ready3d[0]);
    CHECK(e->start_raster == rb && e->raster_job != rb && writes_to((unsigned)from, 0x428) == 0 &&
          e->rasters_later[ENGINE_RASTER_TURN] == turn0 + 1 && e->rasters_now == now0 &&
          engine_queued(e->wq) == 1);

    /* raster_work then turns the links and kicks it, and it completes */
    from = (int)mmio_n;
    engine_run_work(NULL);
    CHECK(e->raster_job == rb && writes_to((unsigned)from, 0x428) == 1);
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(rb->done) && !rb->done->error && engine_sched_done(&e->sched) == 1);

    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* A TA behind its own space's raster-only job, with another space's list loaded: it neither joins that
 * job nor is armed for the microkernel, but starts alone, on its own list. */
static void test_links_wait(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e;
    struct poulsback_job *ro, *j;
    struct file_parts a, b;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &b); /* so that the root of its scene keeps no chain off */
    run_3d_alone(e, &a);
    ro = job_ro(&b);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    j = job3d(&b, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro && !e->ta_job && e->wait3d[0] == j && !j->chain_id &&
          e->links_vm == a.vm);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->ta_job == j && e->links_vm == b.vm && e->links_shown && !e->ta_in_raster);
    play_3d();
    CHECK(dma_fence_is_signaled(j->done) && !j->done->error && dpm_whole(e, &a) &&
          dpm_whole(e, &b));
    done_both(e);
    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* A wake makes the list of the space that ran last; the others keep theirs. A loss takes the list that
 * was loaded with its space, and the engine's own takes its place. */
static struct poulsback_engine *recover_boot(void);
static void recover_done(void);
static void test_links_restart(void)
{
    struct poulsback_engine *e;
    struct file_parts a, b, c;
    struct poulsback_job *j;

    dpm_model = engine_sgx_island = true;
    e = recover_boot();
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &a);
    open_file(e, &b);
    open_file(e, &c);
    run_3d_alone(e, &b);
    run_3d_alone(e, &a);
    run_ro_alone(e, &b);
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work) && e->off && !e->links_shown);
    run_3d_alone(e, &a);
    CHECK(e->links_vm == a.vm && e->links_made == 2 && !e->links_reshown && dpm_whole(e, &a));
    run_3d_alone(e, &b);
    CHECK(e->links_switched == 1 && e->links_made == 2);
    run_3d_alone(e, &c);
    run_3d_alone(e, &a);
    CHECK(e->links_switched == 2 && e->links_made == 3);

    /* A's scene hangs; B's list is as it was, C's raster-only job reaches neither */
    j = job3d(&a, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->ta_job == j && engine_sched_timeout(&e->sched) == &j->base);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1 && poulsback_vm_held(a.vm) &&
          !e->links_vm && !e->links_shown);
    done_both(e);
    run_ro_alone(e, &c);
    run_3d_alone(e, &b);
    CHECK(e->links_switched == 3 && e->links_made == 3 && dpm_whole(e, &b));

    /* C's raster-only job hangs with B's list loaded: B goes on with its own, made at the restart */
    j = job_ro(&c);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->raster_job == j && engine_sched_timeout(&e->sched) == &j->base);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 2 && e->links_vm == b.vm && e->links_shown);
    done_both(e);
    run_3d_alone(e, &b);
    CHECK(e->links_made == 3 && !e->links_taken && !e->links_broken && dpm_whole(e, &b));

    /* a space that only the decoder's loss holds goes on; its list was not kept over the wake */
    poulsback_vm_hold(b.vm);
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work) && e->off);
    run_3d_alone(e, &b);
    CHECK(e->links_vm == b.vm && e->links_made == 4 && dpm_whole(e, &b));
    close_file(&a);
    close_file(&b);
    close_file(&c);
out:
    recover_done();
    engine_sgx_island = false;
    bo_holds = 0; /* the failed jobs' */
    dpm_model = false;
}

/* A core lost between two spaces' TAs: its end-of-list registers and the list it had loaded read 0,
 * so the note of the space that ran reads a falsely whole, empty list. The -EIO take must leave that
 * space's list not known whole, or its next load would trust the lost list instead of making one. */
static void test_links_lost_note(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, n;
    struct poulsback_vm_links *lb;
    struct poulsback_engine *e;
    struct file_parts a, b;
    enum engine_state was;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    run_3d_alone(e, &b);
    CHECK(e->links_vm == b.vm);
    lb = poulsback_vm_links(b.vm);

    REG(REG_DPM_FREE_STATUS1) = REG(REG_DPM_FREE_STATUS2) = 0;
    REG(REG_DPM_PAGE_STATUS) = REG(REG_DPM_GLOBAL_STATUS) = 0;
    for (n = 0; n < POULSBACK_VM_LINK_PAGES; n++)
        memset(page_address(lb->pages[n]), 0, PAGE_SIZE);
    lb->whole = true;
    was = e->state;
    e->state = ENGINE_WEDGED;
    CHECK(engine_links_take(e, a.vm) == -EIO && !lb->whole);
    e->state = was;

    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* A core whose free lists follow links and whose loads end one by one: the table before the first
 * load, and a space's own at its first TA. */
static bool table_links(struct poulsback_engine *e)
{
    const u32 *first = page_address(engine_links_page(e, 0));
    const u32 *last = page_address(engine_links_page(e, ENGINE_TABLE_LIVE_PAGES - 1));
    const u32 *behind = page_address(e->dpm[1][ENGINE_TABLE_LIVE_PAGES]);

    return first[0] == 0xffff0001U && first[1] == 0x00000002U && first[1023] == 0x03fe0400U &&
           last[0] == 0x1bff1c01U && last[1022] == 0x1ffd1fffU && last[1023] == 0x1ffeffffU &&
           !behind[0] && !behind[1023];
}

static void test_linked_lists(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_gpu gpu = sgx535;
    struct poulsback_engine *e;
    struct file_parts f;
    int ta, wait;

    gpu.dpm.links = gpu.dpm.load_waits = true;
    chip_ops.gpu = &gpu;
    e = boot();
    CHECK(e != NULL);
    if (e) {
        CHECK(table_links(e));
        ta = find_write(0, 0x684, 1);
        wait = find_write(ta, 0x114, 1);
        CHECK(find_write(0, 0x664, 5) >= 0 && ta > 0 && wait > ta &&
              find_write(wait, 0x680, 1) > wait && find_write(wait, 0x114, 2) > wait &&
              find_write(0, 0x6a8, 1) < 0);
        open_file(e, &f);
        CHECK(!engine_links_take(e, f.vm) && table_links(e));
        close_file(&f);
        unload_clean(pages, heap);
    }
    chip_ops.gpu = &sgx535;
}

/* 2D jobs: slot 1 at the file's directory, the words through the slave port
 * in bursts, the fence at the completion event once BLIT_STATUS counted the
 * plan and the core is idle (waited out when still busy); a job with every
 * operation clipped away completes at run_job. */
static void test_job_2d(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from, first = transitions_n;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b, *c;
    struct dma_fence *fa, *fb;
    struct file_parts f;
    u32 sa, sc;
    CHECK(e != NULL);
    if (!e)
        return;
    sgx535_engine_active = true;
    open_file(e, &f);
    a = job2d(&f, 0x70, 3);
    sa = a->serial;
    CHECK(engine_sched_run(&e->sched2d) == 1 && e->start2d == a && engine_queued(e->wq2d) == 1);
    fa = a->done;
    CHECK(fa->context == e->fence_context + 1 && fa->seqno == 1);
    from = mmio_n;
    CHECK(engine_run_work(e->wq2d) == 1 && e->job2d == a && a->fed == 0x70);
    CHECK(find_write((int)from, REG_BIF_BASE1, poulsback_vm_directory(f.vm)) >= 0 &&
          REG(REG_BIF_BANK0) == 0x1ff1fU && e->sched2d.resumed == ENGINE_JOB_TIMEOUT_MS);
    CHECK(twod_port_words == 0x70 && e->twod_words == 0x70 &&
          find_write((int)from, REG_TWOD_SLAVE_PORT, 0xc0de0000U) >= 0 &&
          find_write((int)from, REG_TWOD_SLAVE_PORT + 4 * 0x0f, 0xc0de0000U + 0x6f) >= 0 &&
          a->start == 0x00fffffeU);
    /* A command done, two to go: no fence. */
    REG(REG_TWOD_BLIT_STATUS) = 0x00ffffffU;
    raise(EV_TWOD_COMPLETE);
    CHECK(!dma_fence_is_signaled(fa) && e->job2d == a && !engine_queued(NULL));
    REG(REG_TWOD_BLIT_STATUS) = 0x00000001U; /* wrapped: 3 since the start */
    raise(EV_TWOD_COMPLETE);
    CHECK(dma_fence_is_signaled(fa) && !fa->error && e->twod_jobs == 1 && !e->job2d &&
          e->twod_irqs == 2 && REG(REG_BIF_BANK0) == ENGINE_BANK0_IDLE);
    CHECK(engine_sched_done(&e->sched2d) == 1 && bo_holds == 0);

    /* Counted but still busy: the work waits it out. */
    b = job2d(&f, 4, 1);
    engine_sched_run(&e->sched2d);
    fb = b->done;
    engine_run_work(NULL);
    REG(REG_TWOD_BLIT_STATUS) = (b->start + 1) | TWOD_BUSY;
    twod_busy_reads = 3;
    raise(EV_TWOD_COMPLETE);
    CHECK(!dma_fence_is_signaled(fb) && engine_queued(e->wq2d) == 1);
    CHECK(engine_run_work(NULL) == 1 && dma_fence_is_signaled(fb) && e->twod_busy_waits == 1 &&
          engine_sleeps > 0);

    /* Clipped away: signalled at once, nothing started. */
    c = job2d(&f, 0, 0);
    sc = c->serial;
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched2d) == 0); /* one credit: b still pending */
    engine_sched_done(&e->sched2d);
    CHECK(engine_sched_run(&e->sched2d) == 1 && dma_fence_is_signaled(c->done) &&
          !engine_queued(NULL) && mmio_n == from);
    CHECK(c->done->seqno == 3 && e->twod_jobs == 2);
    CHECK(engine_sched_done(&e->sched2d) == 1 && bo_holds == 0 && atomic_read(&e->fences) == 0);
    gem_rcu_grace();
    CHECK(gem_module.refs == 0 && strstr(show(e), "twod jobs 2 submits 0 words 116 irqs 3 "));
    /* The transition records: a host-fed job's start before its words, its end at
     * its fence; a clipped job runs and neither starts nor ends. */
    CHECK(transitions_of(first, POULSBACK_TRANSITION_TWOD_START, sa, POULSBACK_TRANSITION_HOST) ==
              1 &&
          transition_at(first, POULSBACK_TRANSITION_RUN, sa) <
              transition_at(first, POULSBACK_TRANSITION_TWOD_START, sa) &&
          transition_at(first, POULSBACK_TRANSITION_TWOD_START, sa) <
              transition_at(first, POULSBACK_TRANSITION_TWOD_END, sa));
    CHECK(transitions_of(first, POULSBACK_TRANSITION_TWOD_START, ~0U, ~0U) == 2 &&
          transitions_of(first, POULSBACK_TRANSITION_TWOD_END, ~0U, ~0U) == 2 &&
          transitions_of(first, POULSBACK_TRANSITION_RUN, sc, 0) == 1 &&
          transition_at(first, POULSBACK_TRANSITION_TWOD_END, sc) < 0);
    sgx535_engine_active = false;
    close_file(&f);
    unload_clean(pages, heap);
}

/* A 2D start that finds the core in an unknown state (slave port not
 * empty) wedges with no register written: no directory, BANK0 or INVALDC. */
static void test_job_2d_unknown_start(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    unsigned from, writes;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job2d(&f, 0x70, 3);
    CHECK(engine_sched_run(&e->sched2d) == 1 && e->start2d == a);
    REG(REG_TWOD_SOCIF) = 0;
    from = mmio_n;
    writes = mmio_writes;
    CHECK(engine_run_work(e->wq2d) == 1 && e->state == ENGINE_WEDGED && a->held && !e->job2d);
    CHECK(mmio_writes == writes &&
          find_write((int)from, REG_BIF_BASE1, poulsback_vm_directory(f.vm)) < 0);
    CHECK(dma_fence_is_signaled(a->done) && a->done->error == -EIO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A hardware fence's release drops the engine's count at once; its memory
 * and module reference go in the RCU callback, after a grace period, and
 * unload's rcu_barrier runs a pending one before the teardown. */
static void test_fence_lifetime(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, queued, live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct dma_fence *held;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    play_3d();
    held = dma_fence_get(a->done); /* a sync_file outlives the job */
    queued = gem_rcu_queued;
    CHECK(engine_sched_done(&e->sched) == 1 && gem_rcu_queued == queued);
    CHECK(atomic_read(&e->fences) == 1 && gem_module.refs == 1 && kref_read(&held->refcount) == 1);
    live = heap_live;
    dma_fence_put(held);
    CHECK(atomic_read(&e->fences) == 0 && gem_rcu_queued == queued + 1 && gem_rcu_pending);
    CHECK(gem_module.refs == 1 && heap_live == live); /* freed only after the grace */
    gem_rcu_grace();
    CHECK(gem_module.refs == 0 && heap_live == live - 1 && !gem_rcu_pending);

    /* The last put just before unload: rcu_barrier runs its free first. */
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    play_3d();
    CHECK(a->done->seqno == 2 && engine_sched_done(&e->sched) == 1);
    CHECK(gem_rcu_pending && gem_module.refs == 1);
    close_file(&f);
    unload_clean(pages, heap);
    CHECK(!gem_rcu_pending);
}

/* A file closed with a job on the GPU and others queued: its contexts'
 * entities kill the queued ones (-ESRCH, released at once, never run, no
 * fence); a BO unmapped while the running job's address space is on the GPU
 * gets an INVALDC (another file's does not); the running job keeps the
 * address space and scene past the close and releases them at its free.
 * A job whose finished fence carries an error is refused at run_job. */
/* mk=1: a TA the MK started stays the MK's until its first out of memory hands the TA end
 * back to the host (EVENT_PDS_ENABLE without TA_FINISHED); every SPM state below follows
 * that hand-back, so a scenario that sets one up by hand takes it first. mk=0: nothing. */
static void ta_to_host(struct poulsback_engine *e)
{
    unsigned long irq;
    if (!mk || !e->mk.ta3d_active)
        return;
    irq = sgx535_engine_irq_lock();
    engine_mk_abort_ta3d_locked(e);
    sgx535_engine_irq_unlock(irq);
}

/* A partial render of the TA job has ended with no page left in use, as engine_spm_irq_locked sees
 * its last event. */
static void spm_to_end(struct poulsback_engine *e)
{
    unsigned long irq = sgx535_engine_irq_lock();
    e->spm_pages = 0;
    engine_spm_set_locked(e, SPM_END);
    sgx535_engine_irq_unlock(irq);
}

static void test_kill(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, released, from, sched_fences;
    struct poulsback_engine *e = boot();
    struct page *bo_pages[2];
    struct drm_mm_node node = {0}, other_node = {0};
    struct poulsback_vm *other;
    struct poulsback_job *a, *d;
    struct dma_fence *fa;
    struct file_parts f;
    int fences, holds = bo_holds; /* a HOLD before keeps its jobs' holds and scenes */
    u64 scenes = scene_bytes;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    bo_pages[0] = alloc_page(POULSBACK_VM_GFP);
    bo_pages[1] = alloc_page(POULSBACK_VM_GFP);
    CHECK(!poulsback_vm_map(f.vm, POULSBACK_VM_GENERAL, PAGE_SIZE, bo_pages, 2, false, &node));
    other = poulsback_vm_create(e->gpu);
    CHECK(other && !poulsback_vm_map(other, POULSBACK_VM_GENERAL, PAGE_SIZE, bo_pages, 1, false,
                                     &other_node));
    a = job3d(&f, 2);
    CHECK(engine_sched_run(&e->sched) == 1 && (mk || engine_run_work(NULL) == 1) && e->ta_job == a);
    fa = a->done;
    job3d(&f, 1);
    job2d(&f, 8, 1);
    fences = atomic_read(&e->fences);
    released = jobs_released;
    sched_fences = engine_sched_fences_live;
    CHECK(engine_sched_kill(&f.entity) == 1 && engine_sched_kill(&f.entity2d) == 1);
    CHECK(jobs_released == released + 2 && bo_holds - holds == 2 &&
          atomic_read(&e->fences) == fences);
    CHECK(engine_sched_fences_live == sched_fences - 2 && gem_module.refs == 1 &&
          e->seqno[0] == 1 && e->seqno[1] == 0 && list_empty(&e->sched.queue));

    /* The BO's last handle: its unmap invalidates the BIF while A runs. */
    from = mmio_n;
    CHECK(poulsback_vm_unmap(f.vm, &node) && e->state == ENGINE_READY);
    CHECK(find_write((int)from, REG_BIF_CTRL, 8) >= 0 && writes_to(from, REG_BIF_CTRL) == 2);
    from = mmio_n;
    CHECK(poulsback_vm_unmap(other, &other_node) && writes_to(from, REG_BIF_CTRL) == 0);
    poulsback_vm_put(other);
    __free_page(bo_pages[0]);
    __free_page(bo_pages[1]);
    poulsback_scene_put_context(f.scene);
    poulsback_vm_put(f.vm);
    /* A's, its scene's and the loaded free list's */
    CHECK(kref_read(&a->vm->ref) == 3 && kref_read(&a->scene->ref) == 1);

    /* A completes after the close and lets the address space go. */
    play_3d();
    CHECK(dma_fence_is_signaled(fa) && !fa->error);
    from = mmio_n;
    CHECK(engine_sched_done(&e->sched) == 1 && jobs_released == released + 3 &&
          bo_holds - holds == 0);
    CHECK(writes_to(from, REG_BIF_CTRL) == 0 && scene_bytes == scenes); /* nothing on the GPU */
    gem_rcu_grace();
    CHECK(gem_module.refs == 0 && atomic_read(&e->fences) == 0);
    CHECK(engine_teardown_state(e).slots == 0 && list_empty(&e->sched.pending_list));

    /* Refused at run_job: no hardware fence, no module reference. */
    open_file(e, &f);
    d = job3d(&f, 1);
    dma_fence_set_error(&d->base.s_fence->finished, -ECANCELED);
    CHECK(engine_sched_run(&e->sched) == 1 && !d->done && d->spare && gem_module.refs == 0);
    CHECK(e->seqno[0] == 1 && engine_sched_done(&e->sched) == 1 && bo_holds - holds == 0);
    close_file(&f);
    unload_clean(pages, heap);
}

/* Unload of an idle engine: rcu_barrier, both schedulers parked, the idle
 * readbacks, EMGD's eight power-down writes in order and a readback, then
 * every page, queue, request, route and the claim go. */
static void test_unload(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from, parks, infos, i;
    static const u32 idle_reads[] = {REG_EVENT_STATUS, REG_EVENT_STATUS2, REG_TWOD_BLIT_STATUS,
                                     REG_BIF_INT_STAT, REG_USE0_DM_SLOT,  REG_USE1_DM_SLOT};
    struct poulsback_engine *e = boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    play_3d();
    engine_sched_done(&e->sched);
    close_file(&f);
    CHECK(engine_qos_live == 1 && engine_wqs_live == (MOCK_SCHED_WQ ? 4 : 2));
    parks = engine_parks;
    infos = engine_drm_infos;
    from = mmio_n;
    poulsback_engine_unload(dev);
    CHECK(mmio_n == from + 15);
    CHECK(engine_parks == parks + 2 && engine_drm_infos == infos + 1);
    for (i = 0; i < ARRAY_SIZE(idle_reads); i++)
        CHECK(!mmio_log[from + i].write && mmio_log[from + i].offset == idle_reads[i]);
    for (i = 0; i < POULSBACK_TEARDOWN_POWER_DOWN_WRITES; i++)
        CHECK(mmio_log[from + 6 + i].write &&
              mmio_log[from + 6 + i].offset == poulsback_teardown_power_down[i].offset &&
              mmio_log[from + 6 + i].value == poulsback_teardown_power_down[i].value);
    CHECK(!mmio_log[from + 14].write && mmio_log[from + 14].offset == REG_HOST_ENABLE);
    CHECK(!engine && engine_qos_live == 0 && !engine_irq_handler && engine_wqs_live == 0);
    CHECK(mock_pages_live == pages && heap_live == heap && gem_module.refs == 0);
    /* Nothing to unload: nothing written. */
    from = mmio_n;
    poulsback_engine_unload(dev);
    CHECK(mmio_n == from);
}

/* A job's timeout: spurious ones (a signalled fence, a 2D job waiting behind
 * a TA) go back to the pending list; a real one stops the engine (HOLD): no
 * write, retry or release; every job in a slot completes with -EIO and keeps
 * its holds through free_job; later jobs and users get -EIO; the module is
 * pinned and unload keeps the engine. */
/* The wedge holds jobs in age order: per fence context the done fences signal with
 * ascending seqnos, so no waiter sees a later job lost before an earlier one. A in raster,
 * B's TA beside it, C waiting; two 2D jobs waiting. */
static u64 wedge_ctx;
static u64 wedge_seq[2][8];
static unsigned wedge_n[2];
static void wedge_order_hook(struct dma_fence *f)
{
    u64 c = f->context - wedge_ctx;
    if (c < 2 && wedge_n[c] < 8)
        wedge_seq[c][wedge_n[c]++] = f->seqno;
}

/* E's loss under the fence-order hook: N3D 3D and N2D 2D fences signal, each
 * context's in submission order. */
static void wedge_order_check(struct poulsback_engine *e, unsigned n3d, unsigned n2d)
{
    unsigned i, k;
    wedge_ctx = e->fence_context;
    wedge_n[0] = wedge_n[1] = 0;
    mock_fence_signal_hook = wedge_order_hook;
    engine_wedge(e, -EIO);
    mock_fence_signal_hook = NULL;
    CHECK(e->state == ENGINE_WEDGED && wedge_n[0] == n3d && wedge_n[1] == n2d);
    for (k = 0; k < 2; k++)
        for (i = 1; i < wedge_n[k]; i++)
            CHECK(wedge_seq[k][i - 1] < wedge_seq[k][i]);
}

/* The loss holds the 3D slots oldest first - a raster, then the jobs ready
 * to raster, the waiting TAs; and a raster between slots (popped from ready's
 * head) before the rest of ready. */
static void test_wedge_fence_order(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b, *c, *d, *r0, *r1, *w;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 2);
    b = job3d(&f, 1);
    c = job3d(&f, 1);
    d = job3d(&f, 1);
    engine_sched_run(&e->sched);
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == a);
    REG(REG_DPM_PAGE_STATUS) = 37U << 16;
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ta_job == b);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ready3d[0] == b && !e->ta_job && e->wait3d[0] == c &&
          e->wait3d[1] == d);
    wedge_order_check(e, 4, 0);
    CHECK(a->held && b->held && c->held && d->held);
    (void)engine_sched_done(&e->sched);
    close_file(&f);
    poulsback_engine_unload(dev);
    reboot(e);

    /* A's raster ends with two raster-only jobs ready: R0 between slots, R1 ready. */
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    r0 = job_ro(&f);
    r1 = job_ro(&f);
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 3);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ready3d[0] == r0 && e->ready3d[1] == r1 && e->wait3d[0] == w);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(a->done) && e->start_raster == r0 && e->ready3d[0] == r1 &&
          (e->start_ta == w || e->wait3d[0] == w));
    wedge_order_check(e, 3, 0);
    CHECK(r0->held && r1->held && w->held);
    (void)engine_sched_done(&e->sched);
    close_file(&f);
    poulsback_engine_unload(dev);
    reboot(e);
}

/* engine_start_lost_locked: an occupied slot is not overwritten (its job is held, one
 * WARN), and a job held already is not counted twice. */
static void test_start_lost_slot(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b, *slot = NULL;
    struct file_parts f;
    unsigned long irq;
    unsigned warns;
    u32 held;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 2);
    b = job3d(&f, 1);
    engine_sched_run(&e->sched);
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == a && e->wait3d[0] == b && b->done);
    e->wait3d[0] = NULL; /* B as if popped for its start */
    warns = (unsigned)mock_warnings;
    held = e->held;
    irq = sgx535_engine_irq_lock();
    engine_start_lost_locked(e, b, &e->ta_job, -EIO);
    sgx535_engine_irq_unlock(irq);
    CHECK(e->state == ENGINE_WEDGED && a->held && b->held && e->held == held + 2 &&
          (unsigned)mock_warnings == warns + 1 && !e->ta_job);
    irq = sgx535_engine_irq_lock();
    engine_start_lost_locked(e, b, &slot, -EIO);
    sgx535_engine_irq_unlock(irq);
    CHECK(e->held == held + 2 && !slot);
    (void)engine_sched_done(&e->sched);
    close_file(&f);
    poulsback_engine_unload(dev);
    reboot(e);
}

/* The split snapshot drops stale CPU lines before it reads the region headers the GPU
 * wrote: one flush of the words it reads, at their address. A later timeout's replaces it whole:
 * a header base outside the scene leaves none of the earlier header words. */
static void *spm_flush_at;
static void spm_flush_hook(void *address)
{
    spm_flush_at = address;
}

/* A job that completes as its timeout is handled leaves the snapshot of the last loss alone, and a
 * snapshot replaced while debugfs prints is printed whole: both hooks run as the lock is taken. */
static struct poulsback_engine *spm_hook_engine;
static void spm_job_completes(void)
{
    dma_fence_signal(spm_hook_engine->ta_job->done);
}
static void spm_snap_replaced(void)
{
    unsigned i;
    for (i = 0; i < ARRAY_SIZE(spm_hook_engine->spm_snap); i++)
        spm_hook_engine->spm_snap[i] = 0x33U;
}

static void test_spm_snapshot_flush(void)
{
    static struct seq_file seq;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    unsigned long irq;
    const char *at;
    unsigned n = 0;
    u32 *want;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == a && a->scene);
    e->spm_steps = 1;
    REG(engine_spm_snap_regs[3]) = (u32)a->scene->node.start + 64U;
    REG(engine_spm_snap_regs[0]) = 0x11U;
    want = (u32 *)kmap_local_page(a->scene->pages[0]) + 16;
    want[0] = 0x5eedU;
    kunmap_local(want);
    spm_flush_at = NULL;
    mock_flush_hook = spm_flush_hook;
    irq = sgx535_engine_irq_lock();
    CHECK(engine_spm_snapshot_locked(e));
    sgx535_engine_irq_unlock(irq);
    mock_flush_hook = NULL;
    CHECK(e->spm_snapped && spm_flush_at == (void *)want);
    CHECK(e->spm_snap[0] == 0x11U && e->spm_snap[ENGINE_SPM_SNAP_REGS] == 0x5eedU);
    REG(engine_spm_snap_regs[0]) = 0x22U;
    REG(engine_spm_snap_regs[3]) = 0;
    irq = sgx535_engine_irq_lock();
    CHECK(engine_spm_snapshot_locked(e));
    sgx535_engine_irq_unlock(irq);
    CHECK(e->spm_snap[0] == 0x22U && !e->spm_snap[ENGINE_SPM_SNAP_REGS]);
    spm_hook_engine = e;
    memset(&seq, 0, sizeof(seq));
    mock_irq_lock_hook = spm_snap_replaced;
    mock_irq_lock_hook_at = 1;
    engine_spm_show(&seq, e);
    CHECK(!mock_irq_lock_hook);
    mock_irq_lock_hook = NULL;
    for (at = seq.buf; (at = strstr(at, " 00000033")); at++)
        n++;
    CHECK(n == ARRAY_SIZE(e->spm_snap));
    REG(engine_spm_snap_regs[0]) = 0x44U;
    err_log[0] = 0;
    mock_irq_lock_hook = spm_job_completes;
    mock_irq_lock_hook_at = 1;
    CHECK(!engine_spm_timeout(e, a) && !mock_irq_lock_hook && e->state == ENGINE_READY);
    CHECK(e->spm_snap[0] == 0x33U && !strstr(err_log, "split-snapshot"));
    e->spm_steps = 0;
    engine_wedge(e, -EIO);
    (void)engine_sched_done(&e->sched);
    close_file(&f);
    poulsback_engine_unload(dev);
    reboot(e);
}

static void test_timeout_hold(void)
{
    unsigned writes, errs, released, pages;
    struct poulsback_engine *e = boot();
    struct poulsback_job *z, *a, *b, *c, *d;
    struct file_parts f;
    int holds, mods;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    z = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    play_3d();
    CHECK(engine_sched_timeout(&e->sched) == &z->base && e->state == ENGINE_READY &&
          e->sched.pending_list.next == &z->base.list);
    CHECK(engine_sched_done(&e->sched) == 1);
    gem_rcu_grace();
    a = job3d(&f, 2);
    b = job3d(&f, 1);
    c = job2d(&f, 8, 1);
    run_both(e);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && e->wait3d[0] == b && e->wait2d[0] == c && !e->job2d);
    CHECK(engine_sched_timeout(&e->sched2d) == &c->base && e->state == ENGINE_READY &&
          e->sched2d.pending_list.next == &c->base.list);

    writes = mmio_writes;
    errs = gem_drm_errs;
    mods = gem_module.refs;
    holds = bo_holds;
    CHECK(engine_sched_timeout(&e->sched) == &a->base);
    CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && e->held == 3);
    CHECK(mmio_writes == writes && gem_drm_errs == errs + 1 && gem_module.refs == mods + 1);
    CHECK(poulsback_vm_frozen() && !e->ta_job && !e->wait3d[0] && !e->wait2d[0]);
    CHECK(a->held && b->held && c->held && e->sched.pending_list.next == &b->base.list &&
          b->base.list.next == &e->sched.pending_list);
    CHECK(dma_fence_is_signaled(a->done) && a->done->error == -EIO && b->done->error == -EIO &&
          c->done->error == -EIO && a->base.s_fence->finished.error == -EIO &&
          c->base.s_fence->finished.error == -EIO);
    /* A late TA end finds no job: its ack only. */
    raise(EV_TA_FINISHED);
    CHECK(mmio_writes == writes + 2 && !e->ready3d[0] && !engine_queued(NULL));
    /* free_job keeps a held job's buffers, scene and address space. */
    released = jobs_released;
    done_both(e);
    CHECK(jobs_released == released && bo_holds == holds && atomic_read(&e->fences) == 3);
    /* Later jobs and users: -EIO. */
    d = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && !d->done && d->base.s_fence->finished.error == -EIO);
    CHECK(engine_sched_done(&e->sched) == 1 && jobs_released == released + 1);
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO));
    close_file(&f);
    /* Unload keeps it: no write, no page freed, still pinned. */
    writes = mmio_writes;
    pages = mock_pages_live;
    poulsback_engine_unload(dev);
    CHECK(!engine && mmio_writes == writes && mock_pages_live == pages);
    CHECK(gem_module.refs == mods + 1 && mods == 3 && engine_fini_left == 0);
    held_bytes = 3 * PAGE_SIZE;
    /* 3 destroyed: 1 freed, 1 held, 1 retiring; then a free read after its destroy (no snapshot) */
    memcpy(fb_counts, (u32[5]){4, 3, 2, 1, 1}, sizeof(fb_counts));
    CHECK(strstr(show(e), "state wedged error -110 ") && strstr(show_text, "lost held 3 ") &&
          strstr(show_text, " held_bytes 12288 fb_held 1 fb_pending 1\n"));
    memcpy(fb_counts, (u32[5]){4, 1, 0, 2, 0}, sizeof(fb_counts));
    CHECK(strstr(show(e), " fb_held 0 fb_pending -1\n"));
    held_bytes = 0;
    memset(fb_counts, 0, sizeof(fb_counts));
    reboot(e);
}

/* The job completes while its timeout is handled (an interrupt just before the second
 * look at the job). Its outcome is known: it goes back
 * to the scheduler's pending list for cleanup, and the engine stays ready. */
static void complete_raster_now(void)
{
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
}
static void test_timeout_completed(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *z;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    z = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    /* the raster runs (the host's, or the MK job's Phase 2) */
    CHECK((e->raster_job == z || (mk && e->ta_job == z)) && !dma_fence_is_signaled(z->done));
    /* lock 1: the timeout's MK completion pass; lock 2: the snapshot */
    mock_irq_lock_hook = complete_raster_now;
    mock_irq_lock_hook_at = 2;
    CHECK(engine_sched_timeout(&e->sched) == &z->base && !mock_irq_lock_hook);
    CHECK(e->state == ENGINE_READY && !e->error && !z->held && e->held == 0 &&
          dma_fence_is_signaled(z->done) && !z->done->error &&
          e->sched.pending_list.next == &z->base.list);
    CHECK(engine_sched_done(&e->sched) == 1);
    close_file(&f);
    unload_clean(pages, heap);
}

/* Unload while a job never completes: the drain waits two timeouts and
 * 100 ms (on the fake clock), then wedges; the engine is kept. */
/* A BIF fault inside the MK's VA window (EDM protect refusing a requester) is
 * counted and shown before the usual wedge; one at the window's end is not. */
static void test_mk_protect_fault(void)
{
    struct poulsback_engine *e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    REG(REG_BIF_INT_STAT) = 0x4U;
    REG(REG_BIF_FAULT) = POULSBACK_MK_SCRATCH_VA;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    CHECK(e->state == ENGINE_WEDGED && e->mk_protect_faults == 1);
    CHECK(strstr(show(e), "\nmk_protect_faults 1\n"));
    REG(REG_BIF_FAULT) = POULSBACK_MK_USE_VA + 0x800000U;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    CHECK(e->mk_protect_faults == 1);
    /* a page-walk fault (PF_N_RW) inside the window is not a protection refusal */
    REG(REG_BIF_INT_STAT) = 0x4004U;
    REG(REG_BIF_FAULT) = POULSBACK_MK_SCRATCH_VA + 0x2000U;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    CHECK(e->mk_protect_faults == 1);
    reboot(e);
}

static void test_unload_stuck(void)
{
    unsigned writes, pages;
    struct poulsback_engine *e = boot();
    struct file_parts f;
    u64 start;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    writes = mmio_writes;
    pages = mock_pages_live;
    start = engine_clock_ns;
    poulsback_engine_unload(dev);
    CHECK(!engine && e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && e->held == 1);
    CHECK(engine_clock_ns - start >= (u64)ENGINE_QUIESCE_MS * NSEC_PER_MSEC);
    CHECK(mmio_writes == writes && mock_pages_live == pages && gem_module.refs == 2);
    CHECK(kept_jobs(e) == 1); /* the held job: the scheduler had not freed it */
    reboot(e);
}

/* Unload's idle readout refuses (an event pending, a busy USSE slot):
 * the SGX's idle state is unknown, so the engine is kept and so is its claim
 * (sgx535_epoch_close then refuses, and gma500's teardown and the shutdown's
 * bus-master clear leave the SGX alone). Nothing is written after the readout
 * and no page is freed. */
static void test_unload_refused(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned writes, pages, releases;
        struct poulsback_engine *e = boot();
        CHECK(e != NULL);
        if (!e)
            return;
        if (pass)
            REG(REG_USE0_DM_SLOT) = 0xaaaaaaabU;
        else
            REG(REG_EVENT_STATUS) = EV_TA_FINISHED;
        writes = mmio_writes;
        pages = mock_pages_live;
        releases = engine_releases;
        poulsback_engine_unload(dev);
        CHECK(!engine && e->state == ENGINE_READY && !e->off);
        CHECK(mmio_writes == writes && mock_pages_live == pages && engine_releases == releases);
        REG(REG_USE0_DM_SLOT) = USE_DM_SLOTS_IDLE;
        REG(REG_EVENT_STATUS) = 0;
        reboot(e);
    }
}

/* A TA out of memory with no raster to free pages: the job resumes once into
 * the reserve (ZLS N - 4, a free-list reload, RESTART) and completes; the
 * next TA alone puts ZLS back to N - 477. A second out of memory of a job
 * that cannot split stops the engine (HOLD). */
static void test_oom(void)
{
    unsigned from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    from = mmio_n;
    raise(EV_OOM_MT);
    CHECK(a->oom_resumed && engine_queued(e->wq) == 1 && engine_run_work(NULL) == 1);
    CHECK(e->zls_raised && e->oom_resumes == 1 && e->state == ENGINE_READY);
    CHECK(find_write((int)from, 0x624, ENGINE_ZLS_RESERVE) >= 0 &&
          find_write((int)from, 0x684, 1) >= 0 && find_write((int)from, 0x69c, 1) == last_write() &&
          REG(REG_DMS_CTRL) == 0x05188200U);
    play_3d();
    CHECK(dma_fence_is_signaled(a->done) && engine_sched_done(&e->sched) == 1);
    b = job3d(&f, 1);
    engine_sched_run(&e->sched);
    from = mmio_n;
    engine_run_work(NULL);
    CHECK(!e->zls_raised && find_write((int)from, 0x624, ENGINE_ZLS_BASE) >= 0);
    raise(EV_OOM_MT);
    engine_run_work(NULL);
    CHECK(b->oom_resumed && e->oom_resumes == 2);
    raise(EV_OOM_GBL);
    CHECK(e->state == ENGINE_WEDGED && e->error == -ENOSPC && b->held && b->done->error == -EIO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A TA does not start beside a raster while ZLS sits in the reserve. A resumes
 * into the reserve alone; at A's TA end B (no textures, planes and a continuation) waits
 * for A's raster, then starts alone with ZLS back at the base, so its out of memory with
 * the TE denied takes one TE step instead of a HOLD on the step's ZLS compare. */
static void test_oom_reserve_beside(void)
{
    unsigned from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    raise(EV_OOM_MT);
    engine_run_work(NULL);
    CHECK(a->oom_resumed && e->zls_raised && REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_RESERVE);
    b = job3d(&f, 1);
    b->planes = 1;
    b->splits = true;
    b->continuation = 1;
    CHECK(!b->ta_samples && b->region_array != a->region_array);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && e->wait3d[0] == b);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && !e->ta_job && e->wait3d[0] == b && e->zls_raised);
    from = mmio_n;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(dma_fence_is_signaled(a->done) && e->ta_job == b && !e->zls_raised &&
          find_write((int)from, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE) >= 0);
    /* B runs out of memory with the TE denied: one TE step from the base */
    REG(REG_DPM_REQUESTING) = 1;
    raise(EV_OOM_MT);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->spm_steps == 1 &&
          REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE + 1U);
    REG(REG_DPM_REQUESTING) = 0;
    raise(EV_TA_DPM_FAULT);
    CHECK(e->state == ENGINE_WEDGED && b->held);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A TE step refuses (HOLD by its caller) when ZLS is not where the steps left it,
 * writing nothing; at the step ceiling the TE is not stepped: the abort renders. */
static void test_te_step_refusals(void)
{
    unsigned from, steps;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a);
    ta_to_host(e);
    e->spm = SPM_SETTLE;
    e->spm_requesting = 1;
    REG(REG_DPM_ZLS_THRESHOLD) = ENGINE_ZLS_BASE + 1U;
    from = mmio_writes;
    CHECK(engine_spm_te_step(e, a) == -EPROTO && mmio_writes == from && e->spm_steps == 0 &&
          e->te_steps == 0 && e->spm == SPM_SETTLE);
    e->spm_steps = steps = ENGINE_ZLS_TE_STEPS;
    REG(REG_DPM_ZLS_THRESHOLD) = ENGINE_ZLS_BASE + steps;
    REG(REG_DPM_REQUESTING) = 1;
    from = mmio_n;
    CHECK(engine_spm_abort(e, a) == 0 && e->te_steps == 0 && e->spm_steps == steps &&
          e->spm == SPM_ABORTING &&
          find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_ABORTALL) >= 0 &&
          writes_to(from, REG_DPM_ZLS_THRESHOLD) == 0);
    REG(REG_DPM_REQUESTING) = 0;
    engine_wedge(e, -EPROTO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A TE step (the TE alone denied) raises ZLS by one and RESTARTs with the vertex
 * data master left paused, as in EMGD's TE step; its 10 ms expiring with an out of memory
 * pending abort nothing; with none, the idle abort writes ABORTALL; expiring
 * again while that abort runs writes nothing. Ends in a BIF hold. */
static void test_te_step_pause(void)
{
    unsigned from;
    int abort_at;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && !(REG(REG_DMS_CTRL) & REG_DMS_VERTEX));
    ta_to_host(e);
    REG(REG_DPM_ZLS_THRESHOLD) = ENGINE_ZLS_BASE;
    e->spm = SPM_SETTLE;
    e->spm_requesting = 1;
    from = mmio_n;
    CHECK(engine_spm_te_step(e, a) == 0);
    CHECK(e->spm == SPM_NONE && e->spm_steps == 1 && e->te_steps == 1 && e->zls_raised);
    CHECK(find_write((int)from, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE + 1U) >= 0 &&
          find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) == last_write());
    CHECK((REG(REG_DMS_CTRL) & REG_DMS_VERTEX) && writes_to(from, REG_DMS_CTRL) == 1);
    CHECK(e->idle_work.armed && e->idles == 0);
    REG(REG_EVENT_STATUS) |= EV_OOM_MT;
    from = mmio_n;
    CHECK(engine_fire(&e->idle_work));
    CHECK(e->spm == SPM_NONE && e->idles == 0 && writes_to(from, REG_DPM_OUTOFMEM) == 0);
    REG(REG_EVENT_STATUS) &= ~EV_OOM_MT;
    mod_delayed_work(e->wq, &e->idle_work, msecs_to_jiffies(ENGINE_IDLE_ABORT_MS));
    from = mmio_n;
    CHECK(engine_fire(&e->idle_work));
    abort_at = find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_ABORTALL);
    /* mk=1: the render's events go to the host (EVENT_PDS_ENABLE 0) after the ABORTALL */
    CHECK(e->spm == SPM_ABORTING && e->spm_idle && e->idles == 1 && abort_at >= 0 &&
          (mk ? find_write(abort_at, POULSBACK_MK_REG_EVENT_PDS_ENABLE, 0U) > abort_at
              : abort_at == last_write()));
    mod_delayed_work(e->wq, &e->idle_work, msecs_to_jiffies(ENGINE_IDLE_ABORT_MS));
    from = mmio_n;
    CHECK(engine_fire(&e->idle_work) && e->idles == 1 && writes_to(from, REG_DPM_OUTOFMEM) == 0);
    REG(REG_BIF_INT_STAT) = 0x80U;
    REG(REG_BIF_FAULT) = 0x3f000000U;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    CHECK(e->state == ENGINE_WEDGED && a->held && e->mk_protect_faults == 0);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* The TA finishes while the deferred search is pending (ZLS 0 after an idle abort's
 * render, no out of memory since): the search is dropped and ZLS restored from
 * 0 with the vertex master on before the TA's ordinary end, so the next scene
 * starts at the base; the job then completes. */
static void test_find_end(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from, records;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    ta_to_host(e);
    e->mte_find = true;
    e->zls_saved = ENGINE_ZLS_BASE;
    REG(REG_DPM_ZLS_THRESHOLD) = 0;
    from = mmio_n;
    records = transitions_n;
    sgx535_engine_active = true;
    raise(EV_TA_FINISHED);
    CHECK(e->spm == SPM_TA_END && e->ta_job == a && writes_to(from, REG_DPM_ZLS_THRESHOLD) == 0);
    engine_run_work(NULL);
    sgx535_engine_active = false;
    CHECK(transitions_of(records, POULSBACK_TRANSITION_TA_END, ~0U, ~0U) == 1);
    CHECK(e->spm == SPM_NONE && !e->mte_find && e->ta_job == NULL && e->finds == 0);
    CHECK(REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE && !(REG(REG_DMS_CTRL) & REG_DMS_VERTEX));
    CHECK(find_write((int)from, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE) <
          find_write((int)from, REG_TE_TPCCONTROL, TPC_FLUSH));
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(a->done) && engine_sched_done(&e->sched) == 1);
    close_file(&f);
    unload_clean(pages, heap);
}

static int first_read(unsigned from, u32 offset)
{
    for (unsigned i = from; i < mmio_n; i++)
        if (!mmio_log[i].write && mmio_log[i].offset == offset)
            return (int)i;
    return -1;
}
static int last_write_to(unsigned from, u32 offset)
{
    int at = -1;
    for (unsigned i = from; i < mmio_n; i++)
        if (mmio_log[i].write && mmio_log[i].offset == offset)
            at = (int)i;
    return at;
}

/* The deferred search with the MTE's page in the free list (10 -> 11 -> 12, page 11)
 * and region 3 holding page 20: as EMGD's reissue, the counts are read before the unlink and
 * the list goes into the TA's view (0x664 = 5 before its task), then the same list, prev
 * and counts into the 3D's (0x604, 0x64c, 0x660, 0x680, its done bit 1 acked with 2),
 * before the state load; the ZLS restore then reloads the TA's view from its live registers
 * before RESTART. Pass 1: the page is already the region's (20): nothing
 * moves and the 3D's view is not loaded. */
static void test_find_reissue(void)
{
    for (int pass = 0; pass < 2; pass++) {
        unsigned pages = mock_pages_live, heap = heap_live, from;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        u32 *table, list = 10U | 12U << 16;
        int t, t3, load;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        a->state_table = poulsback_scene_state_table(a->scene);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        table = engine_mte_table(a);
        CHECK(e->ta_job == a && table != NULL);
        if (!table)
            return;
        ta_to_host(e);
        *engine_mte_pt(e, 10) = 0xffff000bU;
        *engine_mte_pt(e, 11) = 10U << 16 | 12U;
        *engine_mte_pt(e, 12) = 11U << 16 | 0xffffU;
        *engine_mte_pt(e, 20) = 0xffffffffU;
        table[6] = 1U << 16 | 20U;
        table[7] = 0x00070000U | 20U;
        REG(REG_DPM_FREE_STATUS1) = list;
        REG(REG_DPM_FREE_STATUS2) = 11;
        REG(REG_DPM_PAGE_STATUS) = 5U << 16 | 5U;
        REG(REG_DPM_GLOBAL_STATUS) = 2U << 16 | 2U;
        csm_at = &table[ENGINE_CSM_OFFSET / 4U + 3U];
        csm_value = 0x04000000U | (pass ? 20U : 11U) << 10;
        e->mte_find = true;
        e->zls_saved = ENGINE_ZLS_BASE;
        REG(REG_DPM_ZLS_THRESHOLD) = 0;
        e->spm = SPM_SETTLE;
        from = mmio_n;
        CHECK(engine_spm_find(e, a) == 0);
        csm_at = NULL;
        CHECK(e->spm == SPM_NONE && !e->mte_find && e->finds == 1 &&
              e->reissues == (pass ? 0U : 1U));
        CHECK(REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE &&
              !(REG(REG_DMS_CTRL) & REG_DMS_VERTEX));
        CHECK(last_write() >= 0 && mmio_log[last_write()].offset == REG_DPM_OUTOFMEM &&
              mmio_log[last_write()].value == DPM_OOM_RESTART);
        if (pass) {
            CHECK(writes_to(from, 0x604) == 0 && writes_to(from, 0x680) == 0);
            CHECK(table[6] == (1U << 16 | 20U) && *engine_mte_pt(e, 11) == (10U << 16 | 12U));
        } else {
            t = find_write((int)from, REG_DPM_TA_FREE_LIST, list);
            load = last_write_to(from, 0x694);
            CHECK(first_read(from, REG_DPM_PAGE_STATUS) >= 0 &&
                  first_read(from, REG_DPM_PAGE_STATUS) < t);
            CHECK(find_write((int)from, REG_DPM_TA_ALLOC, 10U << 16) > t &&
                  find_write((int)from, REG_DPM_CONTEXT_PAGES, 0x00020006U) > t &&
                  find_write((int)from, REG_DPM_TASK_TA_FREE, 1) > t);
            /* the pool sharing bits (5: TA and 3D one pool, no host pool) last before the load
             * task, as EMGD's TA pool load; the live reload after the state load does not write
             * them */
            CHECK(find_write(t, 0x664, 5) > find_write(t, REG_DPM_CONTEXT_PAGES, 0x00020006U) &&
                  find_write(t, 0x664, 5) < find_write(t, REG_DPM_TASK_TA_FREE, 1));
            /* As EMGD's 3D pool load: the 3D's view after the TA's, the same words, before the state load */
            t3 = find_write(find_write(t, REG_DPM_TASK_TA_FREE, 1), 0x604, list);
            CHECK(t3 > 0 && find_write(t3, 0x64c, 10U << 16) > t3 &&
                  find_write(t3, 0x660, 0x00020006U) > t3 && find_write(t3, 0x664, 5) > t3 &&
                  find_write(t3, 0x680, 1) > find_write(t3, 0x664, 5) &&
                  find_write(t3, REG_HOST_CLEAR2, 2) > t3 && writes_to(from, 0x664) == 2 &&
                  writes_to(from, 0x680) == 1);
            CHECK(load > find_write(t3, REG_HOST_CLEAR2, 2) &&
                  load > find_write((int)from, REG_DPM_TASK_TA_FREE, 1) &&
                  find_write((int)from, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE) > load &&
                  last_write_to(from, REG_DPM_TASK_TA_FREE) >
                      find_write((int)from, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE));
            /* after the state load the only free-list load is the ZLS restore's live one */
            CHECK(find_write(load, REG_DPM_TASK_TA_FREE, 1) >
                  find_write(load, REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE));
            /* each TA free-list load acks DPM_TA_FREE_LOAD (bit 0) alone, as EMGD's
             * free-list reload */
            CHECK(find_write(t, REG_HOST_CLEAR2, 1) > find_write(t, REG_DPM_TASK_TA_FREE, 1) &&
                  find_write(t, REG_HOST_CLEAR2, 1) < t3 &&
                  find_write(load, REG_HOST_CLEAR2, 1) >
                      find_write(load, REG_DPM_TASK_TA_FREE, 1) &&
                  find_write((int)from, REG_HOST_CLEAR2, 0x81U) < 0);
            CHECK(*engine_mte_pt(e, 10) == 0xffff000cU && *engine_mte_pt(e, 12) == 0x000affffU &&
                  *engine_mte_pt(e, 20) == 0xffff000bU && *engine_mte_pt(e, 11) == 0x0014ffffU);
            CHECK(table[6] == 0x00020014U && table[7] == 0x0007000bU);
        }
        raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        CHECK(dma_fence_is_signaled(a->done) && engine_sched_done(&e->sched) == 1);
        close_file(&f);
        unload_clean(pages, heap);
    }
}

/* The writes W ({register, value}) in this order from FROM on, others allowed between them: the
 * log's index of the last, or -1. */
static int writes_in_order(int from, const u32 (*w)[2], size_t n)
{
    for (size_t i = 0; i < n; i++)
        from = find_write(i && from >= 0 ? from + 1 : from, w[i][0], w[i][1]);
    return from;
}

/* A job whose scene can split (docs/internals/kernel/engine.md#split-scenes): D24S8 planes it loads
 * from one place and stores to another, its background, a continuation, and a query of counters 0
 * and 2. */
#define REG_PARTIAL_RENDER 0x658U
#define SPLIT_LOAD 0x02000000U
#define SPLIT_STORE 0x03000000U
#define SPLIT_BACKGROUND 0x08012340U
#define SPLIT_CONTINUATION 0x08045670U
static struct poulsback_job *job_split(struct file_parts *f, u32 bos)
{
    static const struct sgx535_engine121_action client[] = {
        {SGX535_ENGINE121_WRITE, 0x480, 0x004513d0U, 0},
        {SGX535_ENGINE121_WRITE, 0x484, SPLIT_LOAD, 0},
        {SGX535_ENGINE121_WRITE, 0x488, SPLIT_STORE, 0},
        {SGX535_ENGINE121_WRITE, 0x48c, SPLIT_LOAD, 0},
        {SGX535_ENGINE121_WRITE, 0x490, SPLIT_STORE, 0},
        {SGX535_ENGINE121_WRITE, 0x414, 0x000f0000U, 0},
        {SGX535_ENGINE121_WRITE, 0x4c4, SPLIT_BACKGROUND, 0},
    };
    struct poulsback_job *job = job3d(f, bos);
    memmove(job->raster + ARRAY_SIZE(client), job->raster,
            job->raster_count * sizeof(*job->raster));
    memcpy(job->raster, client, sizeof(client));
    job->raster_client = ARRAY_SIZE(client);
    job->raster_count += ARRAY_SIZE(client);
    job->planes = SGX535_SPM_DEPTH | SGX535_SPM_STENCIL;
    job->continuation = SPLIT_CONTINUATION;
    job->splits = true;
    job->state_table = poulsback_scene_state_table(job->scene);
    job->query_mask = 5U;
    if (mk)
        pack(job);
    return job;
}

/* The TA runs out of memory with DENIED's requesters refused (1 the TE, 2 the MTE). */
static void split_oom(struct poulsback_engine *e, u32 denied)
{
    REG(REG_DPM_REQUESTING) = denied;
    raise(EV_OOM_MT);
    engine_run_work(NULL);
}

/* A split's render ends with its pages freed. */
static void split_render_end(void)
{
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
}

/* The DPM state operations from FROM on, a byte each in order: the operation (1 STORE, 2 CLEAR,
 * 4 LOAD), then the context it works on (0x630 LS). */
static u64 state_ops(unsigned from)
{
    u64 ops = 0;
    u32 ls = 0;
    for (unsigned i = 0; i < mmio_n; i++) {
        if (mmio_log[i].write && mmio_log[i].offset == REG_DPM_CONTEXT_ID)
            ls = mmio_log[i].value & 1U;
        else if (i >= from && mmio_log[i].write && mmio_log[i].offset == 0x694)
            ops = ops << 8 | mmio_log[i].value << 4 | ls;
    }
    return ops;
}

/* A render of JOB's scene from the DPM context that is not C, the TA's, from FROM on: the TA's
 * state goes through the scene's table (OPS) and the kick follows with no ISP reset; empty tiles
 * are processed. The scene's first render (FIRST) clears the query's counters and loads the job's
 * planes and background, a later one what the render before stored and the continuation. With a
 * draw-mask scratch the renders of the scene hand the planes on through it, and the last one stores
 * to the job's own. */
static void check_split_render(unsigned from, const struct poulsback_job *job, u32 c, bool first,
                               u64 ops)
{
    const u32 id = c ? 5U : 2U; /* the TA's ALLOC and LS on c, the render's DALLOC on the other */
    const u32 handoff[][2] = {
        {REG_DPM_CONTEXT_ID, id},
        {REG_DPM_STATE_TABLE, job->state_table},
        {0x694, 1},
        {0x694, 4},
        {REG_DPM_CONTEXT_ID, id},
        {REG_BIF_CTRL, 8},
        {0x428, 1},
    };
    const int kick = writes_in_order((int)from, handoff, ARRAY_SIZE(handoff));
    const u32 between = job->mask ? job->mask_depth : SPLIT_STORE;
    const u32 stencil = job->mask ? job->mask_stencil | 1U << 31 : SPLIT_STORE;
    CHECK(kick > last_write_to(from, 0x694) && writes_to(from, 0x428) == 1 &&
          writes_to(from, REG_SOFT_RESET) == 0 && state_ops(from) == ops);
    CHECK(writes_to(from, REG_ISP_VISTEST_CTRL) == first &&
          (!first || find_write((int)from, REG_ISP_VISTEST_CTRL, job->query_mask) < kick));
    CHECK(REG(0x484) == (first ? SPLIT_LOAD : between) &&
          REG(0x488) == (REG(REG_PARTIAL_RENDER) ? between : SPLIT_STORE) &&
          REG(0x48c) == (first ? SPLIT_LOAD : stencil) &&
          REG(0x490) == (REG(REG_PARTIAL_RENDER) ? stencil : SPLIT_STORE) &&
          REG(0x4c4) == (first ? SPLIT_BACKGROUND : SPLIT_CONTINUATION) && (REG(0x414) & 0x100U));
}

/* The whole-scene route (docs/internals/kernel/engine.md#whole-scene-route), with the TA in either
 * DPM context: a TA that finishes after TE steps has ZLS back at its base and every data master on,
 * then its scene rendered from the other context without PARTIAL_RENDER; at that render's end the
 * state, control and OTPM clears, the TPC flush and the job's one fence, with no raster of its own.
 * Until then the job keeps the TA and the next job waits. That one starts anew: ZLS at the base and
 * its own raster at its TA's end, and (c 1, both requesters denied in the scene before) a plain
 * handoff at its own split, with no search after the render. */
static void test_split_whole(void)
{
    static const u32 start[][2] = {
        {REG_DPM_ZLS_THRESHOLD, ENGINE_ZLS_BASE},
        {REG_DPM_TASK_TA_FREE, 1},
        {REG_DMS_CTRL, 0x05188200U},
        {0x694, 1},
    };
    static const u32 end[][2] = {
        {0x694, 2},
        {0x698, 2},
        {0x24c, 1},
        {REG_TE_TPCCONTROL, TPC_FLUSH},
        {REG_HOST_CLEAR, EV_TPC_FLUSH},
        {0x200, 1},
    };
    for (u32 c = 0; c < 2; c++) {
        unsigned pages = mock_pages_live, heap = heap_live, from, signals, queries, released,
                 records;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a, *b;
        struct dma_fence *fa;
        u32 serial;
        struct file_parts f;
        const int holds = bo_holds;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        if (c) { /* a job before it had context 0 */
            job3d(&f, 1);
            engine_sched_run(&e->sched);
            engine_run_work(NULL);
            play_3d();
            CHECK(engine_sched_done(&e->sched) == 1);
        }
        a = job_split(&f, 2);
        b = job_split(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 2);
        engine_run_work(NULL);
        CHECK(e->ta_job == a && a->dpm == c && e->wait3d[0] == b);
        fa = a->done;
        split_oom(e, 1);
        split_oom(e, c ? 3 : 1);
        CHECK(REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE + 2U &&
              (REG(REG_DMS_CTRL) & REG_DMS_VERTEX) && e->idle_work.armed);
        signals = engine_fence_signals;
        queries = query_writes;
        released = jobs_released;
        serial = a->serial;
        records = transitions_n;
        sgx535_engine_active = true;

        from = mmio_n;
        raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        CHECK(writes_in_order((int)from, start, ARRAY_SIZE(start)) >= 0 && !e->idle_work.armed);
        check_split_render(from, a, c, true, c ? 0x112140U : 0x102041U);
        CHECK(writes_to(from, REG_PARTIAL_RENDER) == 0 && writes_to(from, REG_DPM_OUTOFMEM) == 0 &&
              writes_to(from, REG_TE_TPCCONTROL) == 0);
        raise(EV_PIXELBE_END);
        CHECK(!engine_queued(e->wq));
        raise(EV_DPM_3D_MEM_FREE);
        CHECK(e->ta_job == a && e->wait3d[0] == b && !dma_fence_is_signaled(fa) &&
              query_writes == queries);

        from = mmio_n;
        engine_run_work(NULL);
        CHECK(writes_in_order((int)from, end, ARRAY_SIZE(end)) >= 0);
        CHECK(writes_to(from, 0x428) == 0 && writes_to(from, REG_SOFT_RESET) == 0 &&
              writes_to(from, REG_DPM_OUTOFMEM) == 0);
        CHECK(dma_fence_is_signaled(fa) && !fa->error && engine_fence_signals == signals + 1 &&
              query_writes == queries + 2);
        CHECK(strstr(show(e), c ? " te_steps 2 both 1 moves 0 wholes 1 "
                                : " te_steps 2 both 0 moves 0 wholes 1 ") &&
              e->partials == 0);
        /* its TA's end recorded as any other, at the interrupt */
        CHECK(transitions_of(records, POULSBACK_TRANSITION_TA_END, ~0U, ~0U) == 1 &&
              transitions_of(records, POULSBACK_TRANSITION_TA_END, serial,
                             POULSBACK_TRANSITION_HOST) == 1 &&
              transition_at(records, POULSBACK_TRANSITION_TA_END, serial) == (int)records + 1 &&
              transitions_of(records, POULSBACK_TRANSITION_RASTER_START, serial, ~0U) == 0 &&
              transitions_of(records, POULSBACK_TRANSITION_RASTER_END, serial, 0) == 1);
        sgx535_engine_active = false;
        /* the next job's TA in the other context (DALLOC on this one's, as after a raster of its
         * own), from the base ZLS */
        CHECK(e->ta_job == b && (REG(REG_DPM_CONTEXT_ID) & 7U) == (c ? 2U : 5U) &&
              REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE);
        if (c) {
            split_oom(e, 2);
            from = mmio_n;
            raise(EV_TA_TERMINATE);
            engine_run_work(NULL);
            check_split_render(from, b, 0, true, 0x102041U);
            split_render_end();
            CHECK(REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE);
        }
        from = mmio_n;
        play_3d();
        CHECK(writes_to(from, 0x428) == 1 && writes_to(from, 0x694) == 0 && e->wholes == 1);
        CHECK(e->state == ENGINE_READY && dma_fence_is_signaled(b->done) && !b->done->error);
        CHECK(engine_sched_done(&e->sched) == 2 && jobs_released == released + 2 &&
              bo_holds == holds);
        close_file(&f);
        unload_clean(pages, heap);
    }
}

/* Partial renders (docs/internals/kernel/engine.md#partial-render-abort): the MTE denied, ABORTALL,
 * and at TA_TERMINATE a render from the other context with PARTIAL_RENDER left set; its end clears
 * the control and RESTARTs the TA, gives the job another 2 s and signals nothing. The scene then
 * ends in its own raster (pass 0) or, after a TE step, in the whole-scene render (pass 1, with a
 * draw-mask scratch): either reloads the planes, uses the continuation and carries the job's one
 * fence. The microkernel, where there is one, runs every program but the job's own raster. */
static void test_split_partial(void)
{
    static const u32 abort_all[][2] = {{0x24c, 1}, {REG_DPM_OUTOFMEM, DPM_OOM_ABORTALL}};
    static const u32 restart[][2] = {
        {0x698, 2},
        {REG_PARTIAL_RENDER, 0},
        {REG_DPM_OUTOFMEM, DPM_OOM_RESTART},
    };
    static const u32 final[][2] = {
        {REG_TE_TPCCONTROL, TPC_FLUSH},
        {REG_HOST_CLEAR, EV_TPC_FLUSH},
        {REG_SOFT_RESET, 0x20},
        {REG_PARTIAL_RENDER, 0},
        {0x428, 1},
    };
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned pages = mock_pages_live, heap = heap_live, from, signals, queries;
        u32 runs;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job_split(&f, 1);
        if (pass) {
            a->mask = true;
            a->mask_depth = 0x04000000U;
            a->mask_stencil = 0x04100000U;
        }
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        CHECK(e->ta_job == a);
        signals = engine_fence_signals;
        queries = query_writes;
        for (u32 render = 0; render < 2; render++) {
            from = mmio_n;
            runs = e->mk.spm_runs;
            split_oom(e, 2);
            CHECK(!mk || e->mk.spm_runs > runs);
            runs = e->mk.spm_runs;
            CHECK(writes_in_order((int)from, abort_all, ARRAY_SIZE(abort_all)) >= 0 &&
                  (REG(REG_DMS_CTRL) & REG_DMS_VERTEX) && writes_to(from, 0x694) == 0);
            from = mmio_n;
            raise(EV_TA_TERMINATE);
            engine_run_work(NULL);
            check_split_render(from, a, 0, !render, 0x102041U);
            CHECK(!mk || e->mk.spm_runs > runs);
            runs = e->mk.spm_runs;
            CHECK(find_write((int)from, REG_PARTIAL_RENDER, 1) < find_write((int)from, 0x694, 1) &&
                  REG(REG_PARTIAL_RENDER) == 1);
            REG(REG_DPM_PAGE_STATUS) = (ENGINE_ZLS_BASE - 1U) << 16;
            e->sched.resumed = 0;
            from = mmio_n;
            split_render_end();
            CHECK(!mk || e->mk.spm_runs > runs);
            CHECK(writes_in_order((int)from, restart, ARRAY_SIZE(restart)) >= 0 &&
                  !(REG(REG_DMS_CTRL) & REG_DMS_VERTEX) && writes_to(from, 0x428) == 0);
            CHECK(e->ta_job == a && a->partials == render + 1U && e->state == ENGINE_READY &&
                  e->sched.resumed == ENGINE_JOB_TIMEOUT_MS && engine_fence_signals == signals);
        }
        if (pass)
            split_oom(e, 1);
        from = mmio_n;
        runs = e->mk.spm_runs;
        raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        CHECK((e->mk.spm_runs > runs) == (mk && pass));
        if (pass) {
            check_split_render(from, a, 0, false, 0x102041U);
            CHECK(writes_to(from, REG_PARTIAL_RENDER) == 0);
        } else {
            CHECK(writes_in_order((int)from, final, ARRAY_SIZE(final)) >= 0 &&
                  writes_to(from, 0x694) == 0 && writes_to(from, REG_ISP_VISTEST_CTRL) == 0);
            CHECK(REG(0x484) == SPLIT_STORE && REG(0x4c4) == SPLIT_CONTINUATION);
        }
        CHECK(engine_fence_signals == signals && query_writes == queries);
        split_render_end();
        CHECK(dma_fence_is_signaled(a->done) && !a->done->error &&
              engine_fence_signals == signals + 1 && query_writes == queries + 2);
        CHECK(e->partials == 2 && e->wholes == pass && engine_sched_done(&e->sched) == 1);
        close_file(&f);
        unload_clean(pages, heap);
    }
}

/* A's scene that starts after B's raster-only job hid its links, and is split: it has them from its
 * TA's start to its end, also with another job of B waiting. */
static void test_links_split(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e;
    struct poulsback_job *j, *ro;
    struct file_parts a, b;

    dpm_model = true;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    run_ro_alone(e, &b);
    CHECK(!e->links_shown);
    j = job_split(&a, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == j && e->links_shown && e->links_reshown == 1);
    ro = job_ro(&b);
    (void)engine_sched_run(&e->sched);
    split_oom(e, 2);
    raise(EV_TA_TERMINATE);
    engine_run_work(NULL);
    CHECK(e->spm == SPM_RENDER && e->links_shown && e->raster_job != ro);
    split_render_end();
    CHECK(e->ta_job == j && j->partials == 1 && e->links_shown && e->raster_job != ro);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == j && e->links_shown);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(dma_fence_is_signaled(j->done) && !j->done->error && e->raster_job == ro &&
          !e->links_shown);
    raise(EV_PIXELBE_END);
    done_both(e);
    run_3d_alone(e, &a);
    CHECK(e->links_reshown == 2 && e->links_made == 1 && !e->links_taken && !e->links_broken &&
          dpm_whole(e, &a));
    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
    dpm_model = false;
}

/* The MTE's last page across a partial render (docs/internals/kernel/engine.md#te-steps and
 * #idle-abort-route). Both requesters denied and the page the tail of a region: the render's
 * context loads the region without it, the TA's gets it alone, and nothing is searched later, an
 * idle TA included. In no region, or with the TE alone denied and the TA then idle: the plain
 * handoff, and the render's end leaves ZLS at 0, so that the next out of memory runs the search and
 * restores ZLS. The scene's next partial render starts afresh: the plain handoff, ZLS kept. */
static void test_split_mte_page(void)
{
    enum { MOVED, MOVED_IDLE, HIDDEN, IDLE, PASSES };
    for (unsigned pass = 0; pass < PASSES; pass++) {
        const bool moved = pass <= MOVED_IDLE;
        unsigned pages = mock_pages_live, heap = heap_live, from;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        u32 *table;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job_split(&f, 1);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        table = engine_mte_table(a);
        CHECK(e->ta_job == a && table != NULL);
        if (!table)
            return;
        /* the TA's state as the DPM stores it: region 5 holds pages 41 and 40 */
        table[10] = 2U << 16 | 41U;
        table[11] = 40U;
        *engine_mte_pt(e, 41) = 0xffff0000U | 40U;
        *engine_mte_pt(e, 40) = 41U << 16 | 0xffffU;
        REG(REG_DPM_FREE_STATUS1) = pass == HIDDEN ? 50U : 40U;
        split_oom(e, pass == IDLE ? 1 : 3);
        CHECK(e->spm_steps == 1 && REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE + 1U);
        if (pass == IDLE || pass == MOVED_IDLE)
            CHECK(engine_fire(&e->idle_work));
        else
            split_oom(e, 2);
        state_word = &table[10];
        state_loads_n = 0;
        from = mmio_n;
        raise(EV_TA_TERMINATE);
        engine_run_work(NULL);
        state_word = NULL;
        check_split_render(from, a, 0, true, moved ? 0x101041201040ULL : 0x102041U);
        CHECK(REG(REG_PARTIAL_RENDER) == 1);
        if (moved)
            CHECK(state_loads_n == 2 && state_loads[0] == (1U << 16 | 41U) &&
                  state_loads[1] == (1U << 16 | 40U) && table[11] == 40U &&
                  *engine_mte_pt(e, 40) == 0xffffffffU && *engine_mte_pt(e, 41) == 0xffffffffU);
        else
            CHECK(state_loads_n == 1 && state_loads[0] == (2U << 16 | 41U));

        split_render_end();
        CHECK(e->ta_job == a && REG(REG_DPM_OUTOFMEM) == DPM_OOM_RESTART &&
              REG(REG_DPM_ZLS_THRESHOLD) == (moved ? ENGINE_ZLS_BASE : 0U));
        if (!moved) {
            from = mmio_n;
            split_oom(e, 2);
            CHECK(find_write((int)from, 0x24c, 4) >= 0 &&
                  find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) >= 0 &&
                  writes_to(from, REG_DPM_OUTOFMEM) == 1 &&
                  REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE);
        }
        split_oom(e, 2);
        from = mmio_n;
        raise(EV_TA_TERMINATE);
        engine_run_work(NULL);
        check_split_render(from, a, 0, false, 0x102041U);
        split_render_end();
        CHECK(REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE);
        play_3d();
        CHECK(dma_fence_is_signaled(a->done) && !a->done->error && e->state == ENGINE_READY);
        CHECK(e->boths == (pass != IDLE) && e->moves == moved &&
              e->idles == (pass == IDLE || pass == MOVED_IDLE) && e->finds == !moved &&
              e->partials == 2);
        CHECK(engine_sched_done(&e->sched) == 1);
        close_file(&f);
        unload_clean(pages, heap);
    }
}

/* Each loss on the whole-scene route, with the recovery off, is a HOLD: no register is written
 * after it, the fences of the scene's job and of the one that waits end in -EIO and nothing of
 * either is released. */
static void test_split_whole_loss(void)
{
    enum {
        ZLS_MOVED,   /* ZLS is not where the steps left it */
        STORE_FAULT, /* a BIF fault in the handoff */
        STORE_STUCK, /* the handoff's state store does not end (the MK bounds its own waits) */
        TIMEOUT,     /* the render does not end */
        OOM,         /* an out of memory during the render */
        TA_FINISHED, /* a second TA end during it */
        EVENT_TWICE, /* one of its end's events twice */
        CLEAR_FAULT, /* a BIF fault in the state clear after it */
        CLEAR_STUCK, /* that clear does not end */
        FLUSH_FAULT, /* a BIF fault while the TPC flush runs */
        LOSSES
    };
    static const int errors[LOSSES] = {-EPROTO, -EFAULT, -ETIMEDOUT, -ETIMEDOUT, -EPROTO,
                                       -EPROTO, -EPROTO, -EFAULT,    -ETIMEDOUT, -EFAULT};
    for (unsigned loss = 0; loss < LOSSES; loss++) {
        unsigned from, lost, released, signals;
        struct poulsback_engine *e;
        struct poulsback_job *a, *b;
        struct file_parts f;
        int holds;
        if (mk && (loss == STORE_STUCK || loss == CLEAR_STUCK))
            continue;
        e = boot();
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job_split(&f, 2);
        b = job3d(&f, 1);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        split_oom(e, 1);
        CHECK(e->ta_job == a && e->wait3d[0] == b && e->spm_steps == 1);
        holds = bo_holds;
        released = jobs_released;
        lost = lost_writes;
        signals = engine_fence_signals;
        err_log[0] = 0;
        if (loss == ZLS_MOVED)
            REG(REG_DPM_ZLS_THRESHOLD) = ENGINE_ZLS_BASE;
        hold_state_op = loss == STORE_FAULT ? 1 : 2;
        hold_state_nth = loss == STORE_FAULT;
        state_op_stuck = loss == STORE_STUCK ? 1 : 0;
        from = mmio_n;
        raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        CHECK(writes_to(from, 0x428) == (loss > STORE_STUCK));
        state_op_stuck = loss == CLEAR_STUCK ? 2 : 0;
        from = mmio_n;
        hold_state_nth = loss == CLEAR_FAULT;
        if (loss == TIMEOUT)
            CHECK(engine_sched_timeout(&e->sched) == &a->base &&
                  strstr(err_log, "split-snapshot "));
        else if (loss == OOM)
            raise(EV_OOM_MT);
        else if (loss == TA_FINISHED)
            raise(EV_TA_FINISHED);
        else if (loss == EVENT_TWICE)
            raise(EV_PIXELBE_END), raise(EV_PIXELBE_END);
        else if (loss > EVENT_TWICE)
            raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        tpc_flush_reads = loss == FLUSH_FAULT;
        hold_at_tpc_read = loss == FLUSH_FAULT;
        engine_run_work(NULL);
        state_op_stuck = 0;
        CHECK(!hold_state_nth && !hold_state_armed && !hold_at_tpc_read);
        CHECK(e->state == ENGINE_WEDGED && e->error == errors[loss] && lost_writes == lost);
        CHECK(writes_to(from, 0x428) == 0 && writes_to(from, REG_DPM_OUTOFMEM) == 0 &&
              writes_to(from, REG_TE_TPCCONTROL) == (loss == FLUSH_FAULT) &&
              find_write((int)from, REG_HOST_CLEAR, EV_TPC_FLUSH) < 0);
        CHECK(a->held && b->held && a->done->error == -EIO && b->done->error == -EIO &&
              engine_fence_signals == signals + 2);
        done_both(e);
        CHECK(jobs_released == released && bo_holds == holds && poulsback_vm_frozen());
        hold_state_op = 0;
        close_file(&f);
        reboot(NULL);
    }
}

/* A partial render that leaves the TA's pages at the ZLS base is a HOLD, with no RESTART. */
static void test_split_no_progress(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    unsigned from;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_split(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    split_oom(e, 2);
    raise(EV_TA_TERMINATE);
    engine_run_work(NULL);
    REG(REG_DPM_PAGE_STATUS) = ENGINE_ZLS_BASE << 16;
    from = mmio_n;
    split_render_end();
    CHECK(e->state == ENGINE_WEDGED && a->held && a->done->error == -EIO &&
          writes_to(from, REG_DPM_OUTOFMEM) == 0);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* Debug spm only: the handoff's print reads the stored state's non-empty regions
 * and each one's tail page (its last non-zero words); off, nothing. */
static void test_spm_tails(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, infos;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    u32 *table, *page;
    bool found;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    a->state_table = poulsback_scene_state_table(a->scene);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    table = engine_mte_table(a);
    CHECK(e->ta_job == a && table != NULL);
    if (!table)
        return;
    table[6] = 2U << 16 | 30U;
    table[7] = 31U;
    page = page_address(e->dpm[0][31]);
    page[100] = 0x11111111U;
    page[101] = 0xc0000000U;
    infos = engine_drm_infos;
    engine_spm_tails(e, a, false, false);
    CHECK(engine_drm_infos == infos);
    mock_debug_mask = SGX535_DEBUG_SPM;
    engine_spm_tails(e, a, false, false);
    CHECK(engine_drm_infos == infos + 2);
    /* Both denied, page 40 alone in region 5: the move prints the render's state
     * (region 5 empty, region 3 alone) before the TA's state puts page 40 back. */
    table[10] = 1U << 16 | 40U;
    table[11] = 40U;
    *engine_mte_pt(e, 40) = 0xffffffffU;
    e->mte_page = 40;
    e->mte_rgn = 5;
    infos = engine_drm_infos;
    CHECK(engine_mte_move(e, a, &found) == 0 && found);
    CHECK(engine_drm_infos == infos + 2 && table[10] == (1U << 16 | 40U) && table[11] == 40U);
    mock_debug_mask = 0;
    e->mte_page = e->mte_rgn = SGX535_SPM_NO_PAGE;
    page[100] = page[101] = 0;
    table[6] = table[7] = table[10] = table[11] = 0;
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(a->done) && engine_sched_done(&e->sched) == 1);
    close_file(&f);
    unload_clean(pages, heap);
}

/* The partial render's DPM state helpers write no register once the
 * engine is lost. A HOLD at a state operation's kick (its remaining actions refused)
 * or after its completion (before the restore) leaves the move's and the handoff's
 * context-selector restore and PARTIAL_CONTEXT clear unwritten. Control, first in
 * each boot: the same helper on the READY engine restores the selector and clears
 * PARTIAL_CONTEXT last. (One boot per HOLD: the suite's mock pages stay below 4 GiB.) */
static void test_spm_state_after_hold(void)
{
    static const struct {
        bool none;
        u32 op;
        unsigned nth;
        bool late;
    } passes[] = {
        {false, 4, 1, false}, /* the render's load refused: no selector restore */
        {false, 4, 1, true},  /* the render's load done, then the HOLD: no selector restore */
        {false, 4, 2, true},  /* the TA's load done, then the HOLD: no PARTIAL_CONTEXT clear */
        {true, 2, 1, false},  /* the clear refused: no PARTIAL_CONTEXT clear */
        {true, 4, 1, true},   /* the load done, then the HOLD: no selector restore */
    };
    for (unsigned pass = 0; pass < ARRAY_SIZE(passes); pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        u32 *table, id;
        bool found = false;
        int ret, at;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        a->state_table = poulsback_scene_state_table(a->scene);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        table = engine_mte_table(a);
        CHECK(e->ta_job == a && table != NULL);
        if (!table)
            return;
        for (int hold = 0; hold < 2; hold++) {
            /* as test_spm_tails: page 40 alone in region 5 */
            table[10] = 1U << 16 | 40U;
            table[11] = 40U;
            *engine_mte_pt(e, 40) = 0xffffffffU;
            e->mte_page = 40;
            e->mte_rgn = 5;
            id = REG(REG_DPM_CONTEXT_ID);
            REG(REG_DPM_PARTIAL_CONTEXT) = passes[pass].none ? 1U : 0U;
            if (hold) {
                hold_state_op = passes[pass].op;
                hold_state_nth = passes[pass].nth;
                hold_state_late = passes[pass].late;
            }
            at = (int)mmio_n;
            ret = passes[pass].none ? engine_mte_none(e) : engine_mte_move(e, a, &found);
            if (hold)
                break;
            CHECK(ret == 0 && e->state == ENGINE_READY && (passes[pass].none || found));
            at = find_write(at, REG_DPM_CONTEXT_ID, id ^ 1U);
            CHECK(REG(REG_DPM_CONTEXT_ID) == id && REG(REG_DPM_PARTIAL_CONTEXT) == 0 && at >= 0 &&
                  find_write(at, REG_DPM_CONTEXT_ID, id) > at);
            CHECK(last_write() >= 0 && mmio_log[last_write()].offset == REG_DPM_PARTIAL_CONTEXT &&
                  mmio_log[last_write()].value == 0);
        }
        /* the HOLD's interrupt writes its acks; the helper writes nothing after them */
        CHECK(ret != 0 && e->state == ENGINE_WEDGED && a->held);
        CHECK(!hold_state_nth && !hold_state_armed && mmio_writes == hold_writes_at);
        hold_state_op = 0;
        hold_state_late = false;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* test_find_reissue's split: the TA's job host-fed, the CSM's first entry page
 * CSM_PAGE (11: off region 3's list, reissued; 20: already its tail), at the deferred search. */
static u32 *reissue_setup(struct poulsback_engine *e, struct file_parts *f,
                          struct poulsback_job **job, u32 csm_page)
{
    struct poulsback_job *a = job3d(f, 1);
    u32 *table;
    *job = a;
    a->state_table = poulsback_scene_state_table(a->scene);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    table = engine_mte_table(a);
    CHECK(e->ta_job == a && table != NULL);
    if (!table)
        return NULL;
    ta_to_host(e);
    *engine_mte_pt(e, 10) = 0xffff000bU;
    *engine_mte_pt(e, 11) = 10U << 16 | 12U;
    *engine_mte_pt(e, 12) = 11U << 16 | 0xffffU;
    *engine_mte_pt(e, 20) = 0xffffffffU;
    table[6] = 1U << 16 | 20U;
    table[7] = 0x00070000U | 20U;
    REG(REG_DPM_FREE_STATUS1) = 10U | 12U << 16;
    REG(REG_DPM_FREE_STATUS2) = 11;
    REG(REG_DPM_PAGE_STATUS) = 5U << 16 | 5U;
    REG(REG_DPM_GLOBAL_STATUS) = 2U << 16 | 2U;
    csm_at = &table[ENGINE_CSM_OFFSET / 4U + 3U];
    csm_value = 0x04000000U | csm_page << 10;
    e->mte_find = true;
    e->zls_saved = ENGINE_ZLS_BASE;
    REG(REG_DPM_ZLS_THRESHOLD) = 0;
    e->spm = SPM_SETTLE;
    return table;
}

/* The reissue (deferred search): its state load done, then a HOLD: the context
 * selector is not restored (test_find_reissue is the READY control). */
static void test_reissue_after_hold(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    if (!reissue_setup(e, &f, &a, 11))
        return;
    hold_state_op = 4;
    hold_state_nth = 1;
    hold_state_late = true;
    CHECK(engine_spm_find(e, a) != 0);
    csm_at = NULL;
    CHECK(e->state == ENGINE_WEDGED && a->held && e->reissues == 0);
    CHECK(!hold_state_nth && !hold_state_armed && mmio_writes == hold_writes_at);
    hold_state_op = 0;
    hold_state_late = false;
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A HOLD just before the DPM writes that precede a
 * helper's STORE (find: selector and state table; the move: PARTIAL_CONTEXT and
 * state table; the reissue: PARTIAL_CONTEXT, LS = ALLOC, state table), and after
 * the reissue's STORE when the page is already in its region (its early selector
 * restore): nothing is written after the HOLD's acks. */
static void test_dpm_setup_after_hold(void)
{
    for (int pass = 0; pass < 4; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a = NULL;
        struct file_parts f;
        u32 *table;
        bool found;
        int ret;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        if (pass < 2) {
            a = job3d(&f, 1);
            a->state_table = poulsback_scene_state_table(a->scene);
            engine_sched_run(&e->sched);
            engine_run_work(NULL);
            table = engine_mte_table(a);
        } else {
            table = reissue_setup(e, &f, &a, pass == 2 ? 11U : 20U);
        }
        CHECK(table != NULL);
        if (!table)
            return;
        if (pass == 0) {
            REG(REG_DPM_CONTEXT_ID) = 0; /* LS = ALLOC */
            hold_read_reg = REG_DPM_CONTEXT_ID;
            hold_read_nth = 1;
            ret = engine_mte_find(e, a);
        } else if (pass == 1) {
            table[10] = 1U << 16 | 40U;
            table[11] = 40U;
            *engine_mte_pt(e, 40) = 0xffffffffU;
            e->mte_page = 40;
            e->mte_rgn = 5;
            CHECK(REG(REG_DPM_TA_TABLE_BASE) == POULSBACK_VM_TABLE_VA);
            hold_read_reg = REG_DPM_TA_TABLE_BASE;
            hold_read_nth = 1;
            ret = engine_mte_move(e, a, &found);
        } else if (pass == 2) {
            hold_read_reg = REG_DPM_CONTEXT_ID; /* the reissue's first read */
            hold_read_nth = 1;
            ret = engine_spm_find(e, a);
        } else {
            hold_state_op = 1; /* its STORE done: the page found in region 3 */
            hold_state_nth = 1;
            hold_state_late = true;
            ret = engine_spm_find(e, a);
        }
        csm_at = NULL;
        CHECK(ret != 0 && e->state == ENGINE_WEDGED && a->held && e->reissues == 0);
        CHECK(!hold_read_nth && !hold_state_nth && !hold_state_armed &&
              mmio_writes == hold_writes_at);
        hold_state_op = 0;
        hold_state_late = false;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* A BIF fault raised while the feed holds the IRQ lock for its room
 * read lands at that lock's release. The burst admitted under the lock is
 * written and counted before the HOLD; no word reaches the slave port after it,
 * and the held job is not fed further. test_job_2d is the READY control. */
static void test_job_2d_burst_hold(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job2d(&f, 0x70, 3);
    CHECK(engine_sched_run(&e->sched2d) == 1 && e->start2d == a);
    twod_port_lost = 0;
    hold_at_socif_read = 2; /* the start's empty check, then the first burst's room */
    engine_run_work(e->wq2d);
    CHECK(!hold_at_socif_read && e->state == ENGINE_WEDGED && a->held && !e->job2d);
    CHECK(twod_port_lost == 0 && twod_port_words == TWOD_BURST && a->fed == TWOD_BURST &&
          e->twod_words == TWOD_BURST);
    CHECK(dma_fence_is_signaled(a->done) && a->done->error == -EIO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* engine_poll on the suite's clock (each clock read 1 us): a wait the first read
 * ends; one the spin ends, with no sleep; one past the spin, which sleeps; one
 * that never ends, false at its bound; a bound within the spin never sleeps. */
static unsigned poll_reads, poll_ready_at;
static bool poll_done(const struct poulsback_engine *e, u32 arg)
{
    (void)e;
    (void)arg;
    return ++poll_reads >= poll_ready_at;
}
static void test_engine_poll(void)
{
    static struct poulsback_engine e;
    unsigned sleeps = engine_sleeps;
    u64 start;
    poll_reads = 0;
    poll_ready_at = 1;
    CHECK(engine_poll(&e, &e.dpm_wait, poll_done, 0, ENGINE_WAIT_US) && e.dpm_wait.count == 1 &&
          !e.dpm_wait.late && engine_sleeps == sleeps);
    poll_reads = 0;
    poll_ready_at = 100;
    CHECK(engine_poll(&e, &e.dpm_wait, poll_done, 0, ENGINE_WAIT_US) && e.dpm_wait.late == 1 &&
          !e.dpm_wait.slept && engine_sleeps == sleeps &&
          e.dpm_wait.max_ns < ENGINE_SPIN_US * 1000);
    poll_reads = 0;
    poll_ready_at = ENGINE_SPIN_US + 50;
    CHECK(engine_poll(&e, &e.dpm_wait, poll_done, 0, ENGINE_WAIT_US) && e.dpm_wait.slept == 1 &&
          engine_sleeps > sleeps);
    poll_reads = 0;
    poll_ready_at = ~0U;
    start = engine_clock_ns;
    CHECK(!engine_poll(&e, &e.dpm_wait, poll_done, 0, ENGINE_WAIT_US) && e.dpm_wait.count == 4 &&
          e.dpm_wait.slept == 2 && engine_clock_ns - start >= (u64)ENGINE_WAIT_US * 1000);
    sleeps = engine_sleeps;
    CHECK(!engine_poll(&e, &e.tpc_wait, poll_done, 0, ENGINE_TPC_FLUSH_US) &&
          e.tpc_wait.late == 1 && !e.tpc_wait.slept && engine_sleeps == sleeps);
}

/* An action wait with a spin (the TA list's): a bit that arrives within
 * ENGINE_ACTION_SPIN_READS reads costs no clock read and no sleep; on the fallback's
 * first read, no sleep either; one read later it sleeps once; one that never arrives
 * times out after ENGINE_WAIT_US with -ETIMEDOUT. Every other list's wait sleeps
 * after a first-read miss, and engine_ta_program's list spins. */
/* A fence names its driver and timeline "poulsback"; SUBMIT's CPU time (by phase, with its
 * BO count) adds to its engine's 3D account and SUBMIT_2D's to the 2D one, which the debugfs
 * file divides per submit. */
static void test_names_and_accounting(void)
{
    static struct poulsback_engine e;
    static const u64 first[POULSBACK_SUBMIT_PHASES] = {1000, 2000, 500, 1500},
                     second[POULSBACK_SUBMIT_PHASES] = {3000, 4000, 1500, 2500};
    CHECK(!strcmp(engine_fence_ops.get_driver_name(NULL), "poulsback"));
    CHECK(!strcmp(engine_fence_ops.get_timeline_name(NULL), "poulsback"));
    poulsback_engine_account_submit(&e, first, 3);
    poulsback_engine_account_submit(&e, second, 6);
    poulsback_engine_account_submit_2d(&e, 11000);
    CHECK(e.submits == 2 && e.submit_ns == 16000 && e.submit_bos == 9);
    CHECK(e.submit_phase_ns[POULSBACK_SUBMIT_BEGIN] == 4000 &&
          e.submit_phase_ns[POULSBACK_SUBMIT_RESOLVE] == 6000 &&
          e.submit_phase_ns[POULSBACK_SUBMIT_BUILD] == 2000 &&
          e.submit_phase_ns[POULSBACK_SUBMIT_PUSH] == 4000);
    CHECK(e.twod_submits == 1 && e.twod_submit_ns == 11000);
    /* Means stay right past 2^32 / 1000 submits (a u32 divisor would wrap, or reach 0). */
    CHECK(engine_avg(5000000ULL * 150000U, 5000000, 1000) == 150 &&
          engine_avg(5000000ULL * 40U, 5000000, 1) == 40);
    CHECK(engine_avg((1ULL << 29) * 7000U, 1U << 29, 1000) == 7 && engine_avg(7, 0, 1) == 0);
}

/* The debugfs means of 3D and 2D jobs and wakes too: at 2^29 events 1000 times the
 * count is 0 in u32, which divided by zero; past 2^32 / 1000 it wrapped. */
static void test_show_means(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    e->jobs = e->twod_jobs = e->power_wakes = 1U << 29;
    e->run_ns = e->raster_ns = e->twod_ns = e->wake_ns = (1ULL << 29) * 7000U;
    e->twod_submits = 5000000;
    e->twod_submit_ns = 5000000ULL * 150000U;
    CHECK(strstr(show(e), "cpu_us_per_job submit 0 run 7 raster 7 (submits 0)\n") &&
          strstr(show(e),
                 "submits 5000000 words 0 irqs 0 busy_waits 0 cpu_us_per_job submit 150 run 7\n") &&
          strstr(show(e), "wake_us avg 7 "));
    e->jobs = e->twod_jobs = e->power_wakes = e->twod_submits = 0;
    e->run_ns = e->raster_ns = e->twod_ns = e->wake_ns = e->twod_submit_ns = 0;
    /* Each 3D job waiting for its raster counts (two slots stand in for queued jobs). */
    {
        struct poulsback_job *const placeholder = (struct poulsback_job *)e;
        e->ready3d[0] = e->ready3d[1] = placeholder;
        CHECK(strstr(metrics(), "gpu.queue.3d_ready 2\n"));
        e->ready3d[0] = e->ready3d[1] = NULL;
    }
    unload_clean(pages, heap);
}
static void test_action_waits(void)
{
    static const struct sgx535_engine121_action wait = {SGX535_ENGINE121_WAIT_SET, ACTION_REG, 0x10,
                                                        0x10};
    unsigned sleeps, logged = mmio_n;
    u64 clock;
    REG(ACTION_REG) = 0x10;
    action_late_reads = ENGINE_ACTION_SPIN_READS - 1;
    sleeps = engine_sleeps;
    clock = engine_clock_ns;
    CHECK(!engine_actions_spin(engine_mmio, &wait, 1, ENGINE_ACTION_SPIN_READS) &&
          !action_late_reads && engine_sleeps == sleeps && engine_clock_ns == clock);
    action_late_reads = ENGINE_ACTION_SPIN_READS;
    CHECK(!engine_actions_spin(engine_mmio, &wait, 1, ENGINE_ACTION_SPIN_READS) &&
          engine_sleeps == sleeps);
    action_late_reads = ENGINE_ACTION_SPIN_READS + 1;
    CHECK(!engine_actions_spin(engine_mmio, &wait, 1, ENGINE_ACTION_SPIN_READS) &&
          engine_sleeps == sleeps + 1);
    REG(ACTION_REG) = 0;
    clock = engine_clock_ns;
    CHECK(engine_actions_spin(engine_mmio, &wait, 1, ENGINE_ACTION_SPIN_READS) == -ETIMEDOUT &&
          engine_clock_ns - clock >= (u64)ENGINE_WAIT_US * 1000);
    /* Outside the TA list a wait sleeps after a first-read miss. */
    REG(ACTION_REG) = 0x10;
    action_late_reads = 1;
    sleeps = engine_sleeps;
    CHECK(!engine_actions(engine_mmio, &wait, 1) && engine_sleeps == sleeps + 1);
    action_late_reads = 0;
    sleeps = engine_sleeps;
    CHECK(!engine_actions(engine_mmio, &wait, 1) && engine_sleeps == sleeps);
    /* With no spin a clear wait still reads first: a set bit never passes it. */
    {
        static const struct sgx535_engine121_action clear = {SGX535_ENGINE121_WAIT_CLEAR,
                                                             ACTION_REG, 0, 0x10};
        CHECK(engine_actions(engine_mmio, &clear, 1) == -ETIMEDOUT);
        REG(ACTION_REG) = 0;
        CHECK(!engine_actions(engine_mmio, &clear, 1));
    }
    /* engine_ta_program's list spins: its wait late by a few reads costs no sleep. */
    {
        static struct sgx535_engine121_action ta[2] = {
            {SGX535_ENGINE121_WAIT_SET, ACTION_REG, 0x10, 0x10},
            {SGX535_ENGINE121_WRITE, ACTION_REG + 4, 1, 0},
        };
        static struct poulsback_engine e;
        static struct poulsback_job job;
        e.regs = engine_mmio;
        e.state = ENGINE_READY; /* its writes are ready-checked */
        job.ta = ta;
        job.ta_count = 2;
        REG(ACTION_REG) = 0x10;
        action_late_reads = 3;
        sleeps = engine_sleeps;
        CHECK(!engine_ta_program(&e, &job, false) && !action_late_reads &&
              engine_sleeps == sleeps && REG(ACTION_REG + 4) == 1);
    }
    mmio_n = logged; /* the reads above */
}

/* A HOLD that lands while oom_work or ta_end_work is queued: the work writes
 * nothing to the GPU, neither the TA end's ZLS restore, an out of memory's
 * reserve resume, nor the TPC flush's ack; nor when it lands while ta_end_work
 * waits for the flush (pass 3); nor anything (DMS, ZLS, the DPM reload, its
 * ack, RESTART) when it lands while the work's ZLS update polls (pass 4). */
static void test_oom_work_after_hold(void)
{
    for (int pass = 0; pass < 5; pass++) {
        unsigned writes;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        if (pass != 1 && pass != 4)
            ta_to_host(e);
        if (pass == 0) {
            e->mte_find = true;
            e->zls_saved = ENGINE_ZLS_BASE;
            raise(EV_TA_FINISHED);
            CHECK(e->spm == SPM_TA_END);
        } else if (pass == 1 || pass == 4) {
            raise(EV_OOM_MT);
            CHECK(a->oom_resumed && e->spm == SPM_NONE);
        } else {
            raise(EV_TA_FINISHED);
            CHECK(e->ta_ending == a && e->spm == SPM_NONE);
        }
        CHECK(engine_queued(e->wq) == 1);
        if (pass == 4) {
            unsigned from = mmio_n;
            hold_at_dpm_free_read = true;
            CHECK(engine_run_work(NULL) == 1 && e->state == ENGINE_WEDGED && a->held);
            /* the HOLD's interrupt writes its acks; the work writes nothing after them */
            CHECK(!hold_at_dpm_free_read && mmio_writes == hold_writes_at &&
                  find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) < 0);
        } else if (pass == 3) {
            /* the HOLD's interrupt writes its two acks; the work writes nothing */
            unsigned from = mmio_n;
            writes = mmio_writes;
            tpc_flush_reads = 2;
            hold_at_tpc_read = true;
            CHECK(engine_run_work(NULL) == 1 && e->state == ENGINE_WEDGED && a->held);
            CHECK(!hold_at_tpc_read && e->tpc_wait.count == 1 && mmio_writes == writes + 2 &&
                  find_write((int)from, REG_HOST_CLEAR, EV_TPC_FLUSH) < 0);
        } else {
            REG(REG_BIF_INT_STAT) = 0x80U;
            REG(REG_BIF_FAULT) = 0x3f000000U;
            CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
            CHECK(e->state == ENGINE_WEDGED && a->held);
            writes = mmio_writes;
            CHECK(engine_run_work(NULL) == 1 && mmio_writes == writes);
            CHECK(!e->tpc_wait.count);
        }
        /* pass 4: the HOLD came after the work's READY check */
        CHECK(pass == 4 || (e->oom_resumes == 0 && !e->zls_raised));
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* Unknown outcomes the IRQ sees stop the engine (HOLD) with no further
 * write: a BIF fault (its status and address recorded), a fatal TA event,
 * and a 2D count past the job's plan. */
static void test_irq_hold(void)
{
    unsigned writes;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    REG(REG_BIF_INT_STAT) = 0x4U;
    REG(REG_BIF_FAULT) = 0x12345000U;
    writes = mmio_writes;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    CHECK(e->state == ENGINE_WEDGED && e->error == -EFAULT && a->held && e->fault_stat == 4 &&
          e->fault_addr == 0x12345000U && mmio_writes == writes + 2);
    done_both(e);
    close_file(&f);
    reboot(NULL);

    e = boot();
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    raise(EV_TA_TERMINATE);
    CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && a->held);
    done_both(e);
    close_file(&f);
    reboot(NULL);

    e = boot();
    open_file(e, &f);
    a = job2d(&f, 4, 2);
    engine_sched_run(&e->sched2d);
    engine_run_work(NULL);
    REG(REG_TWOD_BLIT_STATUS) = (a->start + 3) & TWOD_COUNT;
    raise(EV_TWOD_COMPLETE);
    if (mk) {
        /* mk=1: the MK completes an MK-fed 2D job on its exact count only; past it, the
         * job's timeout stops the engine (HOLD). */
        CHECK(e->state == ENGINE_READY && !dma_fence_is_signaled(a->done));
        CHECK(engine_sched_timeout(&e->sched2d) == &a->base);
        CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && a->held && !e->job2d);
    } else {
        CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && a->held && !e->job2d);
    }
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* Idle power-down (docs/internals/kernel/engine.md): an island chip's default cuts
 * the SGX after the latency request goes and the delay ends, behind EMGD's
 * power-down writes; debugfs reads no register while it is off; the next
 * job powers it, programs it as bring-up did and runs; an event still pending
 * keeps it on; 0 never powers it down; unload from the off state wakes it for
 * the teardown; a failed wake is a HOLD. */
static unsigned sgx_offs, sgx_ons;
static int sgx_on_error;
static bool sgx_on_bad_core; /* powered, but engine_program refuses the core */
static int sgx_power(bool on)
{
    if (!on) {
        /* the host enables and the clocks went first */
        CHECK(REG(REG_HOST_ENABLE) == 0 && REG(REG_HOST_ENABLE2) == 0 && REG(0) == 0);
        sgx_offs++;
        model_off = true;
        return 0;
    }
    sgx_ons++;
    if (sgx_on_error)
        return sgx_on_error;
    model_off = false;
    /* power-on reset values, then the probe state psb_sgx_power restores */
    memset(model, 0, sizeof(model));
    REG(chip_ops.gpu->reg_core_id) = chip_ops.gpu->core_id;
    REG(chip_ops.gpu->reg_core_revision) = chip_ops.gpu->core_revision;
    REG(REG_EVENT_STATUS) = 1U << 31;
    REG(REG_3D_REQ_BASE) = POULSBACK_VM_PARAM_VA;
    REG(REG_TWOD_REQ_BASE) = POULSBACK_VM_TWOD_REQ_BASE;
    REG(REG_TWOD_SOCIF) = TWOD_SOCIF_EMPTY;
    use_model_idle();
    if (sgx_on_bad_core)
        REG(sgx535.reg_core_id) = 0;
    return 0;
}

static void idle_3d(struct poulsback_engine *e, struct file_parts *f)
{
    struct poulsback_job *job = job3d(f, 1);
    /* mk=1: run_job wakes the island and starts the TA itself (no start_ta slot). */
    CHECK(engine_sched_run(&e->sched) == 1 && (mk ? e->ta_job == job : e->start_ta == job));
    engine_run_work(NULL);
    play_3d();
    CHECK(dma_fence_is_signaled(job->done) && !job->done->error);
    CHECK(engine_sched_done(&e->sched) == 1);
    CHECK(e->qos_held && engine_fire(&e->qos_relax) && !e->qos_held);
}

static void test_idle_power(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from, n;
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    sgx_offs = sgx_ons = 0;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    /* the latency request went at 100 ms; the power-down follows at 1 s */
    CHECK(e->power_work.armed && e->power_work.delay == msecs_to_jiffies(900) && !e->off);
    from = mmio_n;
    CHECK(engine_fire(&e->power_work) && e->off && e->power_downs == 1 && sgx_offs == 1);
    for (n = 0; n < POULSBACK_TEARDOWN_POWER_DOWN_WRITES; n++)
        CHECK(find_write((int)from, poulsback_teardown_power_down[n].offset,
                         poulsback_teardown_power_down[n].value) >= 0);
    from = mmio_n;
    CHECK(strstr(show(e), "power off 1 downs 1 wakes 0 kept_on 0 ") &&
          strstr(show_text, "last_event ") && strstr(show_text, " fault 00000000 at 00000000\n") &&
          !strstr(show_text, "overlap ") && !strstr(show_text, "bank0 "));
    CHECK(mmio_n == from);
    /* A second power-down finds it off: nothing. */
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work) && sgx_offs == 1);

    /* The next job wakes it: island, then bring-up's program (directory, enables). */
    from = mmio_n;
    idle_3d(e, &f);
    CHECK(sgx_ons == 1 && !e->off && e->power_wakes == 1 && e->state == ENGINE_READY);
    CHECK(find_write((int)from, REG_BIF_BASE15, (u32)page_to_phys(e->directory)) >= 0 &&
          find_write((int)from, REG_HOST_ENABLE, mk ? ENGINE_HOST_ENABLE_MK : ENGINE_HOST_ENABLE) >=
              0 &&
          find_write((int)from, REG_DPM_CONTEXT_PB_BASE, 5) >= 0);
    CHECK(strstr(show(e), "power off 0 downs 1 wakes 1 ") && strstr(show_text, "bank0 "));

    /* A job between its slots (start_work took it from start_ta, ta_job not yet set) is in
     * no slot but counted by its scheduler: it keeps the SGX on. A stale timer goes with
     * the next job. mk=1 starts the TA in run_job: no such gap. */
    if (!mk) {
        struct poulsback_job *gap = job3d(&f, 1);
        mod_delayed_work(system_percpu_wq, &e->power_work, 0);
        CHECK(engine_sched_run(&e->sched) == 1 && e->start_ta == gap && !e->power_work.armed);
        e->start_ta = NULL;
        mod_delayed_work(system_percpu_wq, &e->power_work, 0);
        CHECK(engine_fire(&e->power_work) && !e->off && sgx_offs == 1);
        e->start_ta = gap;
        engine_run_work(NULL);
        play_3d();
        CHECK(dma_fence_is_signaled(gap->done) && engine_sched_done(&e->sched) == 1);
        CHECK(e->qos_held && engine_fire(&e->qos_relax));
    }

    /* An event still pending keeps it on. */
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    CHECK(engine_fire(&e->power_work) && !e->off && e->power_refusals == 1 && sgx_offs == 1);
    REG(REG_EVENT_STATUS) &= ~EV_TA_FINISHED;

    /* 0: never powered down (most performance). */
    gpu_idle_off_ms = 0;
    idle_3d(e, &f);
    CHECK(!e->power_work.armed);
    /* No island (Poulsbo): the parameter does nothing until measured there, and a positive
     * value says so once per value at the next idle; 0 and -1 say nothing. */
    engine_sgx_island = false;
    gpu_idle_off_ms = 1000;
    n = engine_drm_infos;
    idle_3d(e, &f);
    CHECK(!e->power_work.armed && engine_drm_infos == n + 1);
    idle_3d(e, &f);
    CHECK(engine_drm_infos == n + 1);
    gpu_idle_off_ms = 500;
    idle_3d(e, &f);
    CHECK(engine_drm_infos == n + 2);
    gpu_idle_off_ms = 0;
    idle_3d(e, &f);
    gpu_idle_off_ms = -1;
    idle_3d(e, &f);
    CHECK(engine_drm_infos == n + 2 && !e->power_work.armed);
    /* With an island the delay works: nothing said. */
    engine_sgx_island = true;
    gpu_idle_off_ms = 2000;
    idle_3d(e, &f);
    CHECK(engine_drm_infos == n + 2 && e->power_work.armed);
    gpu_idle_off_ms = -1;

    /* Off again, then unload: woken for quiesce and the teardown writes. */
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off && sgx_offs == 2);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
    CHECK(sgx_ons == 2 && !model_off);

    /* A wake that fails: HOLD, the job held, the SGX not read. */
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    sgx_on_error = -ETIMEDOUT;
    job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->state == ENGINE_WEDGED && e->held == 1);
    CHECK(e->off && strstr(show(e), "state wedged ") && !strstr(show_text, "bank0 "));
    sgx_on_error = 0;
    close_file(&f);
    /* unload keeps the lost engine without an access (model_off stays set); the held job
     * stays queued */
    from = mmio_n;
    n = engine_releases;
    poulsback_engine_unload(dev);
    /* The claim stays, so gma500's teardown leaves the SGX alone (HOLD). */
    CHECK(!engine && kept_jobs(e) == 1 && mmio_n == from && engine_releases == n);
    model_off = false;
    reboot(e);

    /* Unload's wake powers the SGX but its programming fails: HOLD, and
     * the claim stays as after a failed power-on. */
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    close_file(&f);
    gem_rcu_grace();
    sgx_on_bad_core = true;
    n = engine_releases;
    poulsback_engine_unload(dev);
    sgx_on_bad_core = false;
    CHECK(!engine && !e->off && e->state == ENGINE_WEDGED && engine_releases == n);
    engine_fini_left = 0;
    reboot(e);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

/* A load-time gpu_idle_off_ms where no island exists is named at engine start. */
static void test_idle_off_note(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, n, base;
    struct poulsback_engine *e;
    engine_sgx_island = false;
    n = engine_drm_infos;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    base = engine_drm_infos - n; /* what a start says anyway */
    unload_clean(pages, heap);
    gpu_idle_off_ms = 1000;
    n = engine_drm_infos;
    e = boot();
    CHECK(e != NULL && engine_drm_infos - n == base + 1 && e->idle_off_noted == 1000);
    if (e)
        unload_clean(pages, heap);
    gpu_idle_off_ms = -1;
}

/* The CPU hotplug hold (Oak Trail): while a CPU is offline, the idle power-down
 * waits and an engine that is off has its island on; the last CPU back cuts it
 * again. Two CPUs go down and return in either order; a startup for a CPU
 * never counted changes nothing; suspend to RAM passes by, hibernation does
 * not; system sleep hands the island it kept to the hold; failures wedge
 * (HOLD); a CPU offline at registration counts; a failed registration keeps
 * the island on for the boot. */
static void test_cpu_hold(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, ons, offs, order, infos;
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    sgx_offs = sgx_ons = 0;
    engine_island_ons = engine_island_offs = 0;
    e = boot();
    CHECK(e != NULL && engine_hp_states == 1 && engine_hp_teardown && engine_hp_startup);
    if (!e || !engine_hp_teardown)
        return;
    open_file(e, &f);
    /* Registration ran no callback; a startup for a CPU never offline changes nothing. */
    CHECK(engine_hp_startup(3) == 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          !engine_island_ons && !engine_island_offs && !e->qos_relax.armed && !engine_cpus_locks);

    /* Engine on: a CPU down powers nothing, but the idle power-down waits for it, and says
     * so once. */
    idle_3d(e, &f);
    CHECK(engine_hp_teardown(1) == 0 && !engine_island_ons);
    infos = engine_drm_infos;
    CHECK(engine_fire(&e->power_work) && !e->off && sgx_offs == 0 && engine_drm_infos == infos + 1);
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work) && engine_drm_infos == infos + 1);
    /* Back: the power-down is armed again and runs; the resume is said. */
    CHECK(engine_hp_startup(1) == 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          e->qos_relax.armed && !engine_island_offs && engine_drm_infos == infos + 2);
    CHECK(engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off && sgx_offs == 1);

    /* Engine off: the first CPU down powers the island, the last back cuts it, either order. */
    for (order = 0; order < 2; order++) {
        ons = engine_island_ons;
        offs = engine_island_offs;
        CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1);
        CHECK(engine_hp_teardown(2) == 0 && engine_island_ons == ons + 1);
        CHECK(engine_hp_startup(order ? 1 : 2) == 0 && engine_island_offs == offs);
        CHECK(engine_hp_startup(order ? 2 : 1) == 0 && engine_island_offs == offs + 1 &&
              bitmap_empty(engine_cpus_down, NR_CPUS) && e->off && sgx_ons == 0);
    }
    /* An engine already off: the hold never decided anything, so nothing was said. */
    CHECK(engine_drm_infos == infos + 2);

    /* A job while a CPU is away wakes the engine; the island is then the engine's: the last
     * CPU back leaves it on and arms the power-down again. */
    ons = engine_island_ons;
    offs = engine_island_offs;
    CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1);
    idle_3d(e, &f);
    CHECK(!e->off && sgx_ons == 1);
    CHECK(engine_fire(&e->power_work) && !e->off && sgx_offs == 1);
    CHECK(engine_hp_startup(1) == 0 && engine_island_offs == offs && !e->off);
    CHECK(engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off && sgx_offs == 2);

    /* Suspend to RAM passes by; hibernation's offline holds the island. */
    ons = engine_island_ons;
    offs = engine_island_offs;
    cpuhp_tasks_frozen = true;
    pm_suspend_target_state = PM_SUSPEND_MEM;
    CHECK(engine_hp_teardown(1) == 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          engine_island_ons == ons);
    CHECK(engine_hp_startup(1) == 0 && engine_island_offs == offs);
    pm_suspend_target_state = PM_SUSPEND_ON;
    CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1);
    CHECK(engine_hp_startup(1) == 0 && engine_island_offs == offs + 1);
    cpuhp_tasks_frozen = false;

    /* SMT off, then system sleep with the engine on: the engine powers down, the sleep entry
     * keeps the island on (poulsback_sleep.c) and hands it over; resume programs the engine on that
     * island, and the CPU back later leaves it on and arms the power-down. */
    idle_3d(e, &f);
    CHECK(!e->off && sgx_ons == 2);
    CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1);
    order = sgx_offs;
    CHECK(!poulsback_engine_sleep_prepare(dev) && !poulsback_engine_sleep_suspend(dev) && e->off &&
          sgx_offs == order);
    poulsback_engine_sleep_island(dev);
    /* The platform restores the probe state on the island it kept. */
    CHECK(engine_hp_island && sgx_power(true) == 0);
    CHECK(!poulsback_engine_sleep_resume(dev, 0) && !e->off);
    poulsback_engine_sleep_complete(dev);
    CHECK(engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && !e->off);
    CHECK(engine_hp_startup(1) == 0 && engine_island_offs == offs + 1 && !engine_hp_island &&
          e->qos_relax.armed);
    CHECK(engine_fire(&e->qos_relax));

    /* A CPU back while the idle power work is closed (unload) arms nothing. */
    e->power_closed = true;
    CHECK(engine_hp_teardown(1) == 0 && engine_hp_startup(1) == 0 && !e->qos_relax.armed);
    e->power_closed = false;
    close_file(&f);
    gem_rcu_grace();
    /* Unload while a CPU is away and the hold owns the island of an engine that is off: unload
     * wakes the engine on it, then ends the hold. */
    CHECK(engine_fire(&e->power_work) && e->off);
    ons = engine_island_ons;
    order = sgx_ons;
    CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1 && engine_hp_island &&
          !bitmap_empty(engine_cpus_down, NR_CPUS));
    unload_clean(pages, heap);
    CHECK(sgx_ons == order + 1);
    CHECK(engine_hp_states == 0 && !engine_hp_teardown && !engine_hp &&
          bitmap_empty(engine_cpus_down, NR_CPUS) && !engine_hp_island);

    /* A CPU already offline at registration (nosmt parks the sibling) counts: the power-down
     * waits until it comes up. */
    engine_cpus_online[0] = 0x1;
    e = boot();
    CHECK(e != NULL && !bitmap_empty(engine_cpus_down, NR_CPUS) && engine_hp_seeded);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    infos = engine_drm_infos;
    CHECK(engine_fire(&e->power_work) && !e->off && engine_drm_infos == infos + 1);
    CHECK(engine_hp_startup(1) == 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          engine_drm_infos == infos + 2 && !engine_hp_seeded && !engine_hp_noted);
    offs = sgx_offs;
    CHECK(engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off &&
          sgx_offs == offs + 1);
    engine_cpus_online[0] = 0x3;

    /* The island cannot be powered for a CPU going down: the offline is refused (the CPU
     * stays, its bit clear) and the engine is lost (HOLD). */
    engine_island_error = -EIO;
    CHECK(engine_hp_teardown(1) < 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          e->state == ENGINE_WEDGED);
    engine_island_error = 0;
    /* A wedged engine is left as it is: no island step for a CPU going or coming. */
    ons = engine_island_ons;
    offs = engine_island_offs;
    CHECK(engine_hp_teardown(1) == 0 && engine_hp_startup(1) == 0 && engine_island_ons == ons &&
          engine_island_offs == offs);
    close_file(&f);
    gem_rcu_grace();
    poulsback_engine_unload(dev);
    CHECK(!engine && !engine_hp_teardown);
    engine_fini_left = 0;
    model_off = false;
    reboot(e);

    /* The last CPU back cannot cut the island: HOLD, the CPU is still up (startup returns 0). */
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    ons = engine_island_ons;
    CHECK(engine_hp_teardown(1) == 0 && engine_island_ons == ons + 1);
    engine_island_error = -EIO;
    CHECK(engine_hp_startup(1) == 0 && bitmap_empty(engine_cpus_down, NR_CPUS) &&
          e->state == ENGINE_WEDGED);
    engine_island_error = 0;
    close_file(&f);
    gem_rcu_grace();
    poulsback_engine_unload(dev);
    CHECK(!engine);
    engine_fini_left = 0;
    model_off = false;
    reboot(e);

    /* A failed registration: no hold, so no idle power-down for the boot. (The lost engines
     * above keep what HOLD keeps; the count starts again.) */
    pages = mock_pages_live;
    heap = heap_live;
    engine_hp_setup_error = -ENOSPC;
    e = boot();
    CHECK(e != NULL && engine_hp_states == 0 && !engine_hp_teardown);
    engine_hp_setup_error = 0;
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && !e->off);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

/* The PDS control register (0xabc) has one writer, the engine121 bootstrap, with 0x4c (attribute
 * chunk start 12, DOUT timeout off; EMGD's capture). Bring-up and an idle wake
 * each write it exactly once; under mk=1 the MK programming writes it no more. */
static void test_pds_one_writer(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    sgx_offs = sgx_ons = 0;
    e = boot();
    CHECK(e != NULL);
    if (e) {
        CHECK(e->state == ENGINE_READY && e->mk.ready == mk);
        CHECK(writes_to(0, REG_PDS) == 1 && find_write(0, REG_PDS, 0x4cU) >= 0 &&
              REG(REG_PDS) == 0x4cU);
        open_file(e, &f);
        idle_3d(e, &f);
        CHECK(engine_fire(&e->power_work) && e->off && sgx_offs == 1);
        from = mmio_n;
        idle_3d(e, &f);
        CHECK(!e->off && e->power_wakes == 1 && e->state == ENGINE_READY && e->mk.ready == mk);
        CHECK(writes_to(from, REG_PDS) == 1 && find_write((int)from, REG_PDS, 0x4cU) >= 0 &&
              REG(REG_PDS) == 0x4cU);
        close_file(&f);
        gem_rcu_grace();
        unload_clean(pages, heap);
    }
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

/* The scene root's CPU clear before a TA (engine_root_reason_locked): one
 * root job started with COUNT clear pages (0: job3d's), and its ordinary end. */
static struct poulsback_job *root_start(struct poulsback_engine *e, struct file_parts *f, u32 count)
{
    struct poulsback_job *job = job3d(f, 1);
    if (count)
        job->clear_count = count;
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    /* mk=1: the MK runs the TA, whose end is its hand-off (engine_mk_promote_ta_locked) */
    CHECK(e->ta_job == job && f->scene->root == POULSBACK_SCENE_ROOT_TA && e->mk.ta3d_active == mk);
    return job;
}
static void root_finish(struct poulsback_engine *e, struct poulsback_job *job)
{
    play_3d();
    CHECK(dma_fence_is_signaled(job->done) && !job->done->error);
    CHECK(engine_sched_done(&e->sched) == 1);
}
static bool root_counts(const struct poulsback_engine *e, u32 skips, u32 first, u32 partial,
                        u32 oom, u32 recovery, u32 other, u32 violations)
{
    return e->root_skips == skips && e->root_clears[ENGINE_ROOT_FIRST_USE] == first &&
           e->root_clears[ENGINE_ROOT_PARTIAL] == partial &&
           e->root_clears[ENGINE_ROOT_OOM_ABORT] == oom &&
           e->root_clears[ENGINE_ROOT_RECOVERY] == recovery &&
           e->root_clears[ENGINE_ROOT_OTHER] == other && e->root_violations == violations;
}

/* First use clears; an ordinary TA end lets the next TA skip; an out of memory
 * (into the reserve, and beside a raster: deferred to its end), a split (the deferred
 * search ending at the TA's end), a partial render (engine_spm_end), a TA that
 * never ended, a root larger than the area the last ordinary TA left zero and
 * an engine program (the idle power-down's wake) each make the next TA clear; the selfcheck finds a word in
 * a skipped root, counts it, logs once and clears it; a loss advances the epoch. */
static void test_root_clear(void)
{
    struct poulsback_engine *e;
    struct poulsback_job *job, *a;
    struct file_parts f;
    unsigned warns;
    u32 *root, *root1, epoch;
    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    root = page_address(f.scene->pages[0]);
    root1 = page_address(f.scene->pages[1]);
    CHECK(f.scene->root == POULSBACK_SCENE_ROOT_NEW);

    /* first use: cleared, whatever the pages held */
    memset(root, 0xa5, PAGE_SIZE);
    job = root_start(e, &f, 0);
    CHECK(job->clear_start == 0 && job->clear_count == 1 && !root[0] && !root[PAGE_SIZE / 4 - 1]);
    CHECK(root_counts(e, 0, 1, 0, 0, 0, 0, 0));
    root_finish(e, job);
    CHECK(f.scene->root == POULSBACK_SCENE_ROOT_ZERO && f.scene->root_pages == 1 &&
          f.scene->root_epoch == e->root_epoch);

    /* ordinary repeat: skipped (the selfcheck reads the zero page) */
    job = root_start(e, &f, 0);
    CHECK(root_counts(e, 1, 1, 0, 0, 0, 0, 0));
    root_finish(e, job);

    /* selfcheck: a word in a skipped root counts, logs once and is cleared */
    warns = engine_drm_warns;
    root[100] = 0x1234U;
    job = root_start(e, &f, 0);
    CHECK(!root[100] && root_counts(e, 2, 1, 0, 0, 0, 0, 1) && engine_drm_warns == warns + 1);
    CHECK(e->state == ENGINE_READY);
    root_finish(e, job);
    root[PAGE_SIZE / 4 - 1] = 1;
    job = root_start(e, &f, 0);
    CHECK(!root[PAGE_SIZE / 4 - 1] && root_counts(e, 3, 1, 0, 0, 0, 0, 2) &&
          engine_drm_warns == warns + 1);
    root_finish(e, job);

    /* out of memory (a resume into the reserve): the next TA clears */
    job = root_start(e, &f, 0);
    CHECK(root_counts(e, 4, 1, 0, 0, 0, 0, 2));
    raise(EV_OOM_MT);
    engine_run_work(NULL);
    CHECK(job->ta_oom && job->oom_resumed && e->oom_resumes == 1);
    root_finish(e, job);
    CHECK(f.scene->root == POULSBACK_SCENE_ROOT_OOM);
    root[7] = 7;
    job = root_start(e, &f, 0);
    CHECK(!root[7] && root_counts(e, 4, 1, 0, 1, 0, 0, 2));
    root_finish(e, job);

    /* a split (the deferred search at the TA's end, test_find_end): the next TA clears */
    job = root_start(e, &f, 0);
    ta_to_host(e);
    e->mte_find = true;
    e->zls_saved = ENGINE_ZLS_BASE;
    REG(REG_DPM_ZLS_THRESHOLD) = 0;
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(job->ta_split && !e->ta_job && f.scene->root == POULSBACK_SCENE_ROOT_PARTIAL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(job->done) && engine_sched_done(&e->sched) == 1);
    root[9] = 9;
    job = root_start(e, &f, 0);
    CHECK(!root[9] && root_counts(e, 5, 1, 1, 1, 0, 0, 2));
    root_finish(e, job);

    /* a root larger than the area the last ordinary TA left zero: cleared; a
     * smaller one then skips, and leaves only its own root zero */
    root1[0] = 0x11U;
    job = root_start(e, &f, 2);
    CHECK(!root1[0] && root_counts(e, 5, 1, 1, 1, 0, 1, 2));
    root_finish(e, job);
    CHECK(f.scene->root_pages == 2);
    job = root_start(e, &f, 0);
    CHECK(root_counts(e, 6, 1, 1, 1, 0, 1, 2));
    root_finish(e, job);
    CHECK(f.scene->root_pages == 1);
    job = root_start(e, &f, 2);
    CHECK(root_counts(e, 6, 1, 1, 1, 0, 2, 2));
    root_finish(e, job);

    /* an engine program (the wake after an idle power-down): the next TA clears */
    CHECK(e->qos_held && engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off);
    epoch = e->root_epoch;
    job = root_start(e, &f, 0);
    CHECK(e->power_wakes == 1 && e->root_epoch == epoch + 1 && root_counts(e, 6, 1, 1, 1, 1, 2, 2));
    root_finish(e, job);
    CHECK(f.scene->root_epoch == e->root_epoch);
    CHECK(strstr(show(e), "root skips 6 clears first_use 1 partial 1 oom_abort 1 recovery 1 "
                          "other 2 violations 2\n"));

    /* a split whose partial render ended (engine_spm_end counts it on the job) before the TA goes
     * on to its ordinary end: the next TA clears */
    job = root_start(e, &f, 0);
    /* route F's inputs: the state table and a stored plane */
    job->state_table = poulsback_scene_state_table(job->scene);
    job->planes = 1;
    /* a job that cut its draw mask without the scratch, and whose own ZLSCTL stores
     * nothing: counted on the partials line */
    job->mask_cut = true;
    job->nostore = true;
    ta_to_host(e);
    spm_to_end(e);
    CHECK(engine_spm_end(e, job) == 0 && job->partials == 1 && job->ta_split &&
          e->spm == SPM_NONE && e->state == ENGINE_READY);
    CHECK(e->mask_partials == 1 && e->mask_noscratch == 1 && e->nostore_partials == 1 &&
          strstr(show(e), " mask_partials 1 mask_noscratch 1 nostore_partials 1\n"));
    /* its next partial render, of a job whose ZLSCTL stores: not a nostore partial */
    job->nostore = false;
    spm_to_end(e);
    CHECK(engine_spm_end(e, job) == 0 && job->partials == 2 && e->nostore_partials == 1 &&
          strstr(show(e), " mask_partials 2 mask_noscratch 2 nostore_partials 1\n"));
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(f.scene->root == POULSBACK_SCENE_ROOT_PARTIAL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(job->done) && !job->done->error &&
          engine_sched_done(&e->sched) == 1);
    root[11] = 11;
    job = root_start(e, &f, 0);
    CHECK(!root[11] && root_counts(e, 7, 1, 2, 1, 1, 2, 2));
    root_finish(e, job);

    /* an out of memory beside a raster: deferred to the raster's end, then the
     * next TA clears */
    a = job3d(&f, 1);
    job = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 2);
    engine_run_work(NULL);
    ta_to_host(e);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ta_job == job && root_counts(e, 9, 1, 2, 1, 1, 2, 2));
    ta_to_host(e);
    raise(EV_OOM_MT);
    CHECK(e->oom_deferred && job->ta_oom && !job->oom_resumed);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(!e->oom_deferred && dma_fence_is_signaled(a->done));
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(f.scene->root == POULSBACK_SCENE_ROOT_OOM);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(job->done) && engine_sched_done(&e->sched) == 2);
    root[13] = 13;
    job = root_start(e, &f, 0);
    CHECK(!root[13] && root_counts(e, 9, 1, 2, 2, 1, 2, 2));
    root_finish(e, job);

    /* a TA that never ended ordinarily (the state its start leaves): cleared as
     * an abort; then a loss advances the epoch with that TA held */
    f.scene->root = POULSBACK_SCENE_ROOT_TA;
    job = root_start(e, &f, 0);
    CHECK(root_counts(e, 9, 1, 2, 3, 1, 2, 2));
    epoch = e->root_epoch;
    engine_wedge(e, POULSBACK_ERRSITE(-EIO));
    CHECK(e->root_epoch == epoch + 1 && job->held && f.scene->root == POULSBACK_SCENE_ROOT_TA);
    done_both(e);
    close_file(&f);
    reboot(NULL);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

static void test_mk_layout(void)
{
    u32 dir[1024] = {0}, pt_code[1024] = {0}, pt_data[1024] = {0};
    poulsback_mk_u64 phys[POULSBACK_MK_PAGES];
    unsigned int i, nd = 0, nc = 0, nt = 0;

    for (i = 0; i < POULSBACK_MK_PAGES; i++)
        phys[i] = (poulsback_mk_u64)(i + 1U) * 0x1000ULL;
    CHECK(!poulsback_mk_layout_init(dir, pt_code, pt_data, phys));
    for (i = 0; i < 1024; i++) {
        nd += dir[i] != 0;
        nc += pt_code[i] != 0;
        nt += pt_data[i] != 0;
    }
    CHECK(nd == 2 && nc == 3 && nt == 2U + 2U * POULSBACK_MK_BUF_SLOTS);
    CHECK(poulsback_mk_layout_valid(dir, pt_code, pt_data, phys));
    CHECK(dir[0x380] == 0x2001 && dir[0x381] == 0x3001);
    CHECK(pt_code[0] == 0x4009 && pt_code[1] == 0x10009 && pt_code[8] == 0x5009);
    /* data pages carry EDM protect (bit 4), code pages do not */
    CHECK(pt_data[0] == 0x6019 && pt_data[1] == 0x7019 && pt_data[2] == 0 && pt_data[3] == 0);
    CHECK(pt_data[4] == 0x8019 && pt_data[7] == 0xb019 && pt_data[8] == 0xc019 &&
          pt_data[11] == 0xf019);
    pt_data[0] = 0x6009;
    CHECK(!poulsback_mk_layout_valid(dir, pt_code, pt_data, phys));
    pt_data[0] = 0x6019;
    pt_code[0] = 0x4019;
    CHECK(!poulsback_mk_layout_valid(dir, pt_code, pt_data, phys));
    pt_code[0] = 0x4009;
    pt_data[2] = 1;
    CHECK(!poulsback_mk_layout_valid(dir, pt_code, pt_data, phys));
    pt_data[2] = 0;
    phys[POULSBACK_MK_PAGES - 1] = phys[2];
    CHECK(poulsback_mk_layout_init(dir, pt_code, pt_data, phys));
    phys[POULSBACK_MK_PAGES - 1] = 0x100000000ULL;
    CHECK(poulsback_mk_layout_init(dir, pt_code, pt_data, phys));
    phys[POULSBACK_MK_PAGES - 1] = 0x9001;
    CHECK(poulsback_mk_layout_init(dir, pt_code, pt_data, phys));
}

static void mk_mock_run_quads(const struct poulsback_mk_quad *quads, u32 count)
{
    for (u32 i = 0; i < count && i < POULSBACK_MK_ACT_MAX; i++) {
        u32 w0 = quads[i].w0, w1 = quads[i].w1, w2 = quads[i].w2, w3 = quads[i].w3;
        if (!(w0 & POULSBACK_MK_PKT_EXT_BIT)) {
            /* a bare write would invalidate the code under the task that makes it */
            CHECK(w0 << 2 != REG_USE_CACHE && w2 << 2 != REG_USE_CACHE);
            engine_model_write(w0 << 2, w1);
            if (!(w2 & POULSBACK_MK_PKT_EXT_BIT))
                engine_model_write(w2 << 2, w3);
        } else {
            u32 off = (w0 & 0x3fffU) << 2;
            u32 op = (w0 >> 16) & 7U;
            if (op == POULSBACK_MK_PKT_OP_READ)
                (void)engine_model_read(off);
            else if (op == POULSBACK_MK_PKT_OP_WAIT_EQ)
                CHECK((engine_model_read(off) & w1) == w2);
            else if (op == POULSBACK_MK_PKT_OP_SET_BITS)
                engine_model_write(off, engine_model_read(off) | w1);
            else if (op == POULSBACK_MK_PKT_OP_CLEAR_BITS)
                engine_model_write(off, engine_model_read(off) & w1);
            else if (op == POULSBACK_MK_PKT_OP_USE_INV) {
                engine_model_write(REG_USE_CACHE, 1U);
                (void)engine_model_read(REG_USE_CACHE);
            }
        }
    }
}

/* Phase 2 (COUNT quads) loads the DPM context of its own TA: one write of WANT. */
static void mk_mock_check_dpm(const struct poulsback_mk_quad *quads, u32 count, u32 want)
{
    unsigned loads = 0;
    for (u32 i = 0; i < count; i++) {
        const u32 *w = &quads[i].w0;
        for (u32 at = 0; at < 4U && !(w[0] & POULSBACK_MK_PKT_EXT_BIT); at += 2U) {
            if (w[at] != REG_DPM_CONTEXT_ID >> 2)
                continue;
            loads++;
            CHECK(w[at + 1U] == want);
        }
    }
    CHECK(loads == 1U);
}

/* The DPM context of a chained command's job: it waits, or its start is pending (a late command). */
static u32 mk_mock_chain_dpm(const struct poulsback_engine *e, u32 flags)
{
    for (u32 i = 0; i <= ARRAY_SIZE(e->wait3d); i++) {
        const struct poulsback_job *job = i < ARRAY_SIZE(e->wait3d) ? e->wait3d[i] : e->start_ta;
        if (job && job->chain_id && (job->chain_id & 0xffffU) == flags >> 16)
            return DPM_CONTEXT_ALLOC_LS(job->dpm) | DPM_CONTEXT_DALLOC(job->dpm);
    }
    CHECK(!"a chained command of no waiting job");
    return ~0U;
}

static void mk_mock_launch_pending(struct poulsback_engine *e, bool from_r3d)
{
    struct poulsback_mk_ctrl_page *ctrl = page_address(e->mk.pages[5]);
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 rel = scratch->ta_pending_va - POULSBACK_MK_ACT_BUF_VA;
    u32 slot = (rel >> 12) & POULSBACK_MK_BUF_MASK;
    u32 off_idx = (rel & 0xfffU) / (u32)sizeof(struct poulsback_mk_quad);
    const struct poulsback_mk_quad *quads =
        page_address(e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]);
    u32 n = scratch->ta_pending_count;

    scratch->ta_pending_count = 0U;
    scratch->pipe_wait_r3d_seq = 0U;
    scratch->pipe_ta_ready = 0U;
    mk_mock_run_quads(&quads[off_idx], n);
    scratch->ta3d_jobs++;
    if (!from_r3d && scratch->ta3d_jobs == ctrl->ta_notify_seq) {
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
    }
}

static void mk_mock_ta_finished_event(struct poulsback_engine *e)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 pds_en = REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE);

    if (scratch->act_abort)
        return;
    scratch->last_ir0 = 0U;
    scratch->last_ir1 = 0x200U;
    scratch->ta_irqs++;
    if (!scratch->ta_pending_count)
        return;
    if (!(pds_en & EV_TA_FINISHED)) {
        scratch->ta_pending_count = 0U;
        scratch->pipe_wait_r3d_seq = 0U;
        scratch->pipe_ta_ready = 0U;
        return;
    }
    if (scratch->pipe_wait_r3d_seq && scratch->r3d_done_seq != scratch->pipe_wait_r3d_seq) {
        engine_model_write(REG_HOST_CLEAR, EV_TA_FINISHED);
        scratch->pipe_ta_ready = 1U;
        return;
    }
    mk_mock_launch_pending(e, false);
}

/* The MK's job chain (resident-main.use "Job chain"): chain_result, counters and the
 * Phase 1 start in the MK's order. */
static void mk_mock_chain_result(struct poulsback_mk_scratch_page *scratch, u32 flags, u32 bit)
{
    scratch->chain_result[(flags >> 16) & 3U] = flags | bit;
}

static const struct poulsback_mk_quad *mk_mock_chain_quads(struct poulsback_engine *e, u32 va)
{
    u32 rel = va - POULSBACK_MK_ACT_BUF_VA;
    const struct poulsback_mk_quad *quads = page_address(
        e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + ((rel >> 12) & POULSBACK_MK_BUF_MASK)]);
    return &quads[(rel & 0xfffU) / (u32)sizeof(struct poulsback_mk_quad)];
}

/* LATE: a command decided at once (mode 2), else at a 3D completion (mode 5) that
 * publishes SEQ. Returns whether the candidate started. */
static bool mk_mock_chain_check(struct poulsback_engine *e, u32 va, u32 counts, u32 flags,
                                bool late, u32 seq)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 dm0 = engine_model_read(REG_USE0_DM_SLOT) ^ 0xaaaaaaaaU;
    u32 dm1 = engine_model_read(REG_USE1_DM_SLOT) ^ 0xaaaaaaaaU;
    u32 pix = engine_model_read(REG_USE0_SERV_PIXEL) & engine_model_read(REG_USE1_SERV_PIXEL);

    if (engine_model_read(POULSBACK_MK_REG_EVENT_PDS_ENABLE) != POULSBACK_MK_PDS_ENABLE_BASE ||
        scratch->twod_active) {
        scratch->chain_decl_state++;
    } else if ((dm0 & ~3U) || dm1 || !(pix & 0x10000U)) {
        scratch->chain_decl_busy++;
    } else {
        mk_mock_chain_result(scratch, flags, POULSBACK_MK_CHAIN_STARTED);
        scratch->chain_run_flags = flags;
        scratch->chain_started++;
        scratch->ta_pending_count = counts >> 16;
        scratch->ta_pending_va = va + (counts & 0xffffU) * (u32)sizeof(struct poulsback_mk_quad);
        scratch->pipe_wait_r3d_seq = 0U;
        scratch->pipe_ta_ready = 0U;
        if (!late) {
            scratch->chain_q_head++;
            scratch->r3d_done_seq = seq;
        } else {
            scratch->chain_late++;
        }
        mk_mock_run_quads(mk_mock_chain_quads(e, va), counts & 0xffffU);
        return true;
    }
    if (late) {
        mk_mock_chain_result(scratch, flags, POULSBACK_MK_CHAIN_DROPPED);
        scratch->chain_dropped++;
    }
    while (scratch->chain_q_head != scratch->chain_q_tail) {
        mk_mock_chain_result(scratch, scratch->chain_q[(scratch->chain_q_head & 3U) * 4U + 3U],
                             POULSBACK_MK_CHAIN_DROPPED);
        scratch->chain_dropped++;
        scratch->chain_q_head++;
    }
    return false;
}

/* At a 3D completion that publishes SEQ: drop the cancelled head entries, then decide
 * the head if it waits for SEQ. */
static bool mk_mock_chain_at_r3d(struct poulsback_engine *e, u32 seq)
{
    struct poulsback_mk_ctrl_page *ctrl = page_address(e->mk.pages[5]);
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);

    while (scratch->chain_q_head != scratch->chain_q_tail) {
        const u32 *q = &scratch->chain_q[(scratch->chain_q_head & 3U) * 4U];
        if (((q[3] >> 4) & 0xffU) != ctrl->chain_gen) {
            scratch->chain_q_head++;
            mk_mock_chain_result(scratch, q[3], POULSBACK_MK_CHAIN_DROPPED);
            scratch->chain_decl_cancel++;
            continue;
        }
        if (q[2] != seq)
            return false;
        return mk_mock_chain_check(e, q[0], q[1], q[3], false, seq);
    }
    return false;
}

/* Host vs MK at each chained start the mock MK makes at a 3D completion. A test
 * that expects the engine to wedge there sets mk_mock_chain_hold_ok; otherwise
 * the engine stays READY. Seen by the IRQ pass (settled there, which clears
 * the job's chain_id): the host runs that TA and holds no 2D job beside it.
 * Quiet (1b, no SW_EVENT): the host has not seen the completion yet: no 2D
 * job, a TA job only the MK's own (the one that completed), and its head
 * waiter is the started id. A mismatch is
 * a HOLD seen on the Dell and the Q550. Skipped states: a declared HOLD;
 * late starts (decided by a command, checked at settle by the tests). */
static bool mk_mock_chain_hold_ok;
static void mk_mock_chain_invariant(struct poulsback_engine *e, bool quiet)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    struct poulsback_job *head = e->start_ta ? e->start_ta : e->wait3d[0];
    u32 id = (scratch->chain_run_flags >> 16) & 3U;

    if (e->state != ENGINE_READY) {
        CHECK(mk_mock_chain_hold_ok);
        return;
    }
    if (quiet)
        CHECK((!e->ta_job || e->mk.ta3d_active) && !e->job2d && !e->ov.run2d && head &&
              head->chain_id && (head->chain_id & 3U) == id);
    else
        CHECK(e->ov.ta && e->ta_job && !e->ta_job->chain_id && !e->job2d && !e->ov.run2d);
}

static bool mk_mock_r3d_quiet;
static void mk_mock_r3d_event(struct poulsback_engine *e, u32 ir1_bits)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 started = scratch->chain_started;
    /* r3d_events holds IR1's bits, in the SGX545's image those of EVENT_STATUS */
    const u32 free = e->mk.image->r3d_free;
    const u32 pixel = free == EV_DPM_3D_MEM_FREE ? EV_PIXELBE_END : 0x10U;

    CHECK((REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) & EV_DONE) == EV_DONE);
    CHECK((REG(REG_HOST_ENABLE) & EV_DONE) == 0U);
    if (scratch->act_abort)
        return;
    scratch->last_ir0 = 0U;
    scratch->last_ir1 = ir1_bits;
    if (ir1_bits & 0x10U)
        engine_model_write(REG_HOST_CLEAR, EV_PIXELBE_END);
    if (ir1_bits & 0x400000U)
        engine_model_write(REG_HOST_CLEAR, EV_DPM_3D_MEM_FREE);
    scratch->r3d_irqs++;
    scratch->r3d_events |= (ir1_bits & 0x10U ? pixel : 0U) | (ir1_bits & 0x400000U ? free : 0U);
    if (scratch->r3d_events == (pixel | free)) {
        scratch->r3d_events = 0U;
        if (!mk_mock_chain_at_r3d(e, scratch->r3d_done_seq + 1U)) {
            scratch->r3d_done_seq++;
            if (scratch->pipe_ta_ready && scratch->ta_pending_count &&
                (REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) & EV_TA_FINISHED))
                mk_mock_launch_pending(e, true);
        }
        if (mk_mock_r3d_quiet) {
            if (scratch->chain_started != started)
                mk_mock_chain_invariant(e, true);
            return;
        }
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
        if (scratch->chain_started != started)
            mk_mock_chain_invariant(e, false);
    }
}

static void mk_mock_twod_launch(struct poulsback_engine *e, u32 slot, u32 count, u32 ops)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    const u32 *buf = page_address(e->mk.pages[POULSBACK_MK_TWOD_PAGE_BASE + slot]);
    u32 start = engine_model_read(REG_TWOD_BLIT_STATUS);

    scratch->twod_target = (start + ops) & TWOD_COUNT;
    scratch->twod_active = 1U;
    for (u32 i = 0; i < count && i < POULSBACK_MK_TWOD_MAX_WORDS; i++)
        engine_model_write(REG_TWOD_SLAVE_PORT, buf[i]);
    scratch->twod_jobs++;
}

static void mk_mock_twod_complete_event(struct poulsback_engine *e)
{
    struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 status;

    CHECK((REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) & EV_TWOD_COMPLETE) != 0U);
    CHECK((REG(REG_HOST_ENABLE) & EV_TWOD_COMPLETE) == 0U);
    if (scratch->act_abort)
        return;
    scratch->last_ir0 = 0x4000U;
    scratch->last_ir1 = 0U;
    engine_model_write(REG_HOST_CLEAR, EV_TWOD_COMPLETE);
    scratch->twod_irqs++;
    if (!scratch->twod_active)
        return;
    status = engine_model_read(REG_TWOD_BLIT_STATUS);
    if ((status & TWOD_COUNT) != scratch->twod_target)
        return;
    if (status & TWOD_BUSY) {
        scratch->twod_busy_waits++;
        for (u32 n = 0; n < 0x40000U && (status & TWOD_BUSY); n++)
            status = engine_model_read(REG_TWOD_BLIT_STATUS);
        if (status & TWOD_BUSY) {
            scratch->act_abort = 0xdead0001U;
            return;
        }
    }
    engine_model_write(REG_HOST_CLEAR, EV_TWOD_COMPLETE);
    scratch->twod_done_seq++;
    if (scratch->twod_q_head != scratch->twod_q_tail) {
        u32 idx = (scratch->twod_q_head & 3U) * 4U;
        u32 slot = (scratch->twod_q[idx] - POULSBACK_MK_TWOD_BUF_VA) >> 12;
        u32 count = scratch->twod_q[idx + 1U];
        u32 ops = scratch->twod_q[idx + 2U];
        scratch->twod_q_head++;
        mk_mock_twod_launch(e, slot, count, ops);
    } else {
        scratch->twod_active = 0U;
    }
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
}

static bool mk_mock_stall, mk_mock_kick_quiet;
/* A poll of the next EXEC_ACTIONS or EXEC_TA3D times out. The mock leaves 0xa58 alone: its event functions check
 * that their event is routed. */
static bool mk_mock_abort_command;
static void mk_mock_kick(void)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_mk_scratch_page *scratch;
    bool need_irq = false;

    if (!e || !e->mk.pages[5] || !e->mk.pages[6] || mk_mock_stall)
        return;
    ctrl = page_address(e->mk.pages[5]);
    scratch = page_address(e->mk.pages[6]);
    if (!ctrl->init_done) {
        REG(POULSBACK_MK_REG_EVENT_OTHER_PDS_EXEC) = ctrl->sa_init[4];
        REG(POULSBACK_MK_REG_EVENT_OTHER_PDS_DATA) = e->mk.image->pds_chunks;
        ctrl->init_done = 1U;
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
        return;
    }
    scratch->kicks_served++;
    if (scratch->act_abort)
        return;
    scratch->last_ir0 = 0U;
    scratch->last_ir1 = 0x100U;
    while (ctrl->ring.read_idx != ctrl->ring.write_idx) {
        const struct poulsback_mk_slot *s =
            &ctrl->slots[ctrl->ring.read_idx & POULSBACK_MK_RING_MASK];
        u32 slot = (s->flags >> POULSBACK_MK_FLAG_SLOT_SHIFT) & POULSBACK_MK_BUF_MASK;
        if (s->flags & POULSBACK_MK_FLAG_IRQ)
            need_irq = true;
        if (mk_mock_abort_command && (s->opcode == POULSBACK_MK_CMD_EXEC_ACTIONS ||
                                      s->opcode == POULSBACK_MK_CMD_EXEC_TA3D)) {
            scratch->act_abort = 0xdead0001U;
            ctrl->ring.read_idx++;
            need_irq = true;
            break;
        }
        if (s->opcode == POULSBACK_MK_CMD_NOP) {
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_CORE_ID) {
            scratch->core_id = REG(e->gpu->reg_core_id);
            scratch->core_rev = REG(e->gpu->reg_core_revision);
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_PING) {
            scratch->ping_out0 = s->arg0 ^ 0x5a5a0000U;
            scratch->ping_out1 = s->arg1;
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_TWOD_STREAM &&
                   e->mk.pages[POULSBACK_MK_TWOD_PAGE_BASE + slot]) {
            if (scratch->twod_active) {
                u32 idx = (scratch->twod_q_tail & 3U) * 4U;
                scratch->twod_q[idx] = POULSBACK_MK_TWOD_BUF_VA + (slot << 12);
                scratch->twod_q[idx + 1U] = s->arg1;
                scratch->twod_q[idx + 2U] = s->arg0;
                scratch->twod_q[idx + 3U] = 0U;
                scratch->twod_q_tail++;
            } else {
                mk_mock_twod_launch(e, slot, s->arg1, s->arg0);
            }
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_EXEC_ACTIONS &&
                   e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]) {
            mk_mock_run_quads(page_address(e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]),
                              s->arg1);
            scratch->ta3d_jobs++;
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_EXEC_TA3D &&
                   e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]) {
            scratch->ta_pending_count = s->arg1;
            scratch->ta_pending_va = POULSBACK_MK_ACT_BUF_VA + (slot << 12) +
                                     s->arg0 * (u32)sizeof(struct poulsback_mk_quad);
            scratch->pipe_wait_r3d_seq = 0U;
            scratch->pipe_ta_ready = 0U;
            mk_mock_check_dpm(mk_mock_chain_quads(e, scratch->ta_pending_va), s->arg1,
                              e->mk.ta3d_dpm_id);
            mk_mock_run_quads(page_address(e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]),
                              s->arg0);
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_ARM_NEXT_3D &&
                   e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]) {
            scratch->ta_pending_count = s->arg0;
            scratch->ta_pending_va =
                POULSBACK_MK_ACT_BUF_VA + (slot << 12) + (u32)sizeof(struct poulsback_mk_quad);
            scratch->pipe_wait_r3d_seq = s->arg1;
            scratch->pipe_ta_ready = 0U;
            mk_mock_check_dpm(mk_mock_chain_quads(e, scratch->ta_pending_va), s->arg0,
                              e->mk.ta3d_dpm_id);
            mk_mock_run_quads(page_address(e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]), 1U);
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_CHAIN_TA3D &&
                   e->mk.pages[POULSBACK_MK_ACT_PAGE_BASE + slot]) {
            u32 va = POULSBACK_MK_ACT_BUF_VA | (s->flags & 0x3000U);
            if (((s->flags >> 4) & 0xffU) == ctrl->chain_gen)
                mk_mock_check_dpm(mk_mock_chain_quads(e, va) + (s->arg0 & 0xffffU), s->arg0 >> 16,
                                  mk_mock_chain_dpm(e, s->flags));
            if (((s->flags >> 4) & 0xffU) != ctrl->chain_gen) {
                mk_mock_chain_result(scratch, s->flags, POULSBACK_MK_CHAIN_DROPPED);
                scratch->chain_decl_cancel++;
                need_irq = true;
            } else if (scratch->r3d_done_seq + 1U != s->arg1 &&
                       scratch->r3d_done_seq + 2U != s->arg1) {
                (void)mk_mock_chain_check(e, va, s->arg0, s->flags, true, 0U);
                need_irq = true;
            } else {
                u32 *q = &scratch->chain_q[(scratch->chain_q_tail & 3U) * 4U];
                q[0] = va;
                q[1] = s->arg0;
                q[2] = s->arg1;
                q[3] = s->flags;
                scratch->chain_q_tail++;
            }
            scratch->completed_cmds++;
        } else if (s->opcode == POULSBACK_MK_CMD_HWR_SAMPLE) {
            scratch->hwr_ta_sig = engine_model_read(0x0724U);
            scratch->hwr_3d_sig =
                engine_model_read(REG_USE0_SERV_PIXEL) ^ engine_model_read(REG_USE1_SERV_PIXEL);
            scratch->hwr_2d_sig = engine_model_read(REG_TWOD_BLIT_STATUS);
            scratch->hwr_samples++;
            scratch->completed_cmds++;
        } else {
            scratch->unknown_cmds++;
        }
        scratch->last_seq = s->arg0;
        ctrl->ring.read_idx++;
    }
    if (need_irq && !mk_mock_kick_quiet) {
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
    }
}

/* One shot: the engine wedges at the next flush of a slot of this MK ring, which a
 * kick does after mk_ring_begin_locked and before its IRQ-locked ready check. */
static struct poulsback_mk_ctrl_page *kick_wedge_ring;
static void kick_wedge_at_slot_flush(void *address)
{
    struct poulsback_mk_ctrl_page *ctrl = kick_wedge_ring;
    const u8 *at = address;
    if (!ctrl || at < (const u8 *)ctrl->slots ||
        at >= (const u8 *)(ctrl->slots + POULSBACK_MK_RING_SLOTS))
        return;
    kick_wedge_ring = NULL;
    engine_wedge(engine, -EIO);
    hold_writes_at = mmio_writes;
}

/* An MK-fed 2D job from arrival (waking an idle island) to its fence. */
static void mk_twod_job(struct poulsback_engine *e, struct file_parts *f)
{
    struct poulsback_job *j = job2d(f, 16, 2);
    const struct poulsback_mk_scratch_page *scratch;
    CHECK(engine_sched_run(&e->sched2d) == 1 && e->mk.twod_active);
    scratch = page_address(e->mk.pages[6]);
    REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
    mk_mock_twod_complete_event(e);
    CHECK(dma_fence_is_signaled(j->done) && !j->done->error);
    CHECK(engine_sched_done(&e->sched2d) == 1);
}

static void test_mk_resident(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e;
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_mk_scratch_page *scratch;
    u32 *dir;
    struct inode ino;
    struct file fil;

    mk = true;
    mk_mock_stall = false;
    mk_kick_hook = mk_mock_kick;
    e = boot();
    CHECK(e != NULL);
    if (!e) {
        mk = false;
        mk_kick_hook = NULL;
        return;
    }
    CHECK(e->mk.ready && e->mk.kicker == 1U && e->mk.sw_irqs == 1U);
    CHECK(POULSBACK_MK_KICKER_OFF == 0x110U);
    CHECK(REG(REG_PDS) == 0x4cU); /* the bootstrap's word; the MK programming leaves it */
    CHECK(REG(POULSBACK_MK_REG_USE_CODE_BASE15) == POULSBACK_MK_USE_CODE_BASE15_VAL);
    CHECK(REG(POULSBACK_MK_REG_EVENT_KICKER) == POULSBACK_MK_KICKER_VA);
    CHECK(REG(POULSBACK_MK_REG_EVENT_OTHER_PDS_EXEC) == POULSBACK_MK_PDS_EVENT_VA);
    CHECK(REG(POULSBACK_MK_REG_EVENT_OTHER_PDS_DATA) == POULSBACK_MK_PDS_DATA_CHUNKS);
    CHECK(REG(REG_HOST_ENABLE) == ENGINE_HOST_ENABLE_MK);
    CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE);
    CHECK((REG(REG_HOST_ENABLE) & REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE)) == 0U);
    dir = page_address(e->directory);
    CHECK(dir[0x380] == ((u32)page_to_phys(e->mk.pages[1]) | 1U));
    CHECK(dir[0x381] == ((u32)page_to_phys(e->mk.pages[2]) | 1U));
    ctrl = page_address(e->mk.pages[5]);
    scratch = page_address(e->mk.pages[6]);
    CHECK(ctrl->init_done == 1U);

    /* The microkernel's debugfs file is read-only: counters, no command endpoint. */
    CHECK(mk_debugfs_fops && mk_debugfs_fops->open && !mk_debugfs_fops->write);
    ino.i_private = mk_debugfs_data;
    CHECK(mk_debugfs_fops->open(&ino, &fil) == 0);
    CHECK(read_debugfs() == 0 && strstr(engine_seq.buf, "mk enabled 1 ready 1") &&
          !strstr(engine_seq.buf, "lat_ns"));
    /* SUBMIT packs a job's programs for it (test_bringup: not without it) */
    CHECK(poulsback_engine_mk_enabled(e));

    /* Direct 2D dispatch, coalesced 3D SW_EVENT IRQ, zero-IRQ overlap promotion,
     * ta_notify_seq waiter doorbell, and disjoint SPM handoff. */
    {
        struct file_parts f;
        struct poulsback_job *j2;
        u32 before_words = twod_port_words;
        open_file(e, &f);
        /* Direct MK 2D dispatch + event-driven MK EV_TWOD_COMPLETE (0 host 2D IRQs). */
        j2 = job2d(&f, 16, 2);
        CHECK(engine_sched_run(&e->sched2d) == 1);
        CHECK(engine_queued(e->wq2d) == 0);
        CHECK(scratch->twod_jobs == 1U && twod_port_words == before_words + 16U && j2->fed == 16U);
        /* A 2D worker queued for an earlier host-fed job runs now: the MK owns this
         * job, so the worker reads no 2D register and completes nothing, even with
         * the count complete and the core idle. */
        {
            unsigned from = mmio_n;
            REG(REG_TWOD_BLIT_STATUS) = (j2->start + 2U) & TWOD_COUNT;
            queue_work(e->wq2d, &e->twod_work);
            CHECK(engine_run_work(e->wq2d) == 1);
            CHECK(mmio_n == from && e->job2d == j2 && e->mk.twod_active &&
                  !dma_fence_is_signaled(j2->done) && e->state == ENGINE_READY);
        }
        REG(REG_TWOD_BLIT_STATUS) = (j2->start + 1U) & TWOD_COUNT;
        mk_mock_twod_complete_event(e);
        CHECK(!dma_fence_is_signaled(j2->done) && scratch->twod_done_seq == 0U &&
              e->twod_irqs == 0U);
        REG(REG_TWOD_BLIT_STATUS) = (j2->start + 2U) & TWOD_COUNT;
        mk_mock_twod_complete_event(e);
        CHECK(dma_fence_is_signaled(j2->done) && scratch->twod_done_seq == 1U &&
              e->twod_irqs == 0U);
        CHECK(engine_sched_done(&e->sched2d) == 1);

        /* Direct MK 3D dispatch + coalesced PIXELBE_END & DPM_3D_MEM_FREE -> 1 SW_EVENT IRQ. */
        {
            struct poulsback_job *j3 = job3d(&f, 1);
            u32 sw_before = e->mk.sw_irqs;
            CHECK(engine_sched_run(&e->sched) == 1);
            CHECK(engine_queued(e->wq) == 0);
            CHECK(scratch->ta3d_jobs == 0U && scratch->ta_pending_count > 0U && e->mk.ta3d_active);
            CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_TA3D);
            CHECK(REG(REG_HOST_ENABLE) == (ENGINE_HOST_ENABLE_MK & ~EV_TA_FINISHED));
            CHECK((REG(REG_HOST_ENABLE) & REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE)) == 0U);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            CHECK(scratch->ta_irqs == 1U && scratch->ta3d_jobs == 1U &&
                  scratch->ta_pending_count == 0U && scratch->last_ir1 == 0x200U &&
                  scratch->act_abort == 0U && e->mk.sw_irqs == sw_before);
            CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE);
            CHECK(REG(REG_HOST_ENABLE) == ENGINE_HOST_ENABLE_MK);
            /* First half of EV_DONE: PIXELBE_END alone -> 0 Linux IRQs, fence still unsignaled. */
            mk_mock_r3d_event(e, 0x10U);
            CHECK(scratch->r3d_events == 0x10U && scratch->r3d_done_seq == 0U &&
                  scratch->r3d_irqs == 1U && e->mk.sw_irqs == sw_before &&
                  !dma_fence_is_signaled(j3->done));
            /* Second half: DPM_3D_MEM_FREE -> 1 coalesced SW_EVENT IRQ completes j3. */
            mk_mock_r3d_event(e, 0x400000U);
            CHECK(scratch->r3d_events == 0U && scratch->r3d_done_seq == 1U &&
                  scratch->r3d_irqs == 2U && e->mk.sw_irqs == sw_before + 1U);
            CHECK(!e->mk.ta3d_active && dma_fence_is_signaled(j3->done));
            {
                /* The hand-off was seen only at the completion: the raster's time is not in
                 * 3d_busy_ns, but the 3D core's union holds the job from its TA start to done. */
                const struct poulsback_engine_metrics was = e->metrics;
                const u64 whole = ktime_to_ns(j3->done->timestamp) - j3->ta_start_ns;
                CHECK(j3->ta_start_ns && whole > 0);
                sgx535_metrics_active = true;
                CHECK(engine_sched_done(&e->sched) == 1);
                sgx535_metrics_active = false;
                CHECK(e->metrics.core3d_busy_ns - was.core3d_busy_ns == whole &&
                      e->metrics.raster_busy_ns - was.raster_busy_ns < whole);
            }
        }

        /* Zero-IRQ overlap promotion: 2D Present arrives after TA handoff -> runs beside 3D. */
        {
            struct poulsback_job *j3 = job3d(&f, 1), *j2_ov;
            u32 ov_before = e->overlapped;
            CHECK(engine_sched_run(&e->sched) == 1);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            j2_ov = job2d(&f, 8, 1);
            CHECK(engine_sched_run(&e->sched2d) == 1);
            CHECK(!e->mk.ta3d_active && e->raster_job == j3 && e->job2d == j2_ov &&
                  e->overlapped == ov_before + 1U);
            REG(REG_TWOD_BLIT_STATUS) = (j2_ov->start + 1U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(j2_ov->done) && engine_sched_done(&e->sched2d) == 1);
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3->done) && engine_sched_done(&e->sched) == 1);
        }

        /* ta_notify_seq waiter doorbell: 2D arrives BEFORE TA finishes -> MK emits SW_EVENT. */
        {
            struct poulsback_job *j3 = job3d(&f, 1), *j2_wait;
            u32 sw_before = e->mk.sw_irqs, ov_before = e->overlapped;
            CHECK(engine_sched_run(&e->sched) == 1);
            j2_wait = job2d(&f, 8, 1);
            CHECK(engine_sched_run(&e->sched2d) == 1);
            CHECK(e->wait2d[0] == j2_wait && ctrl->ta_notify_seq == e->mk.ta3d_expect);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            CHECK(e->mk.sw_irqs == sw_before + 1U && !e->mk.ta3d_active && e->raster_job == j3 &&
                  e->start2d == j2_wait);
            CHECK(engine_run_work(e->wq2d) == 1 && e->job2d == j2_wait &&
                  e->overlapped == ov_before + 1U);
            REG(REG_TWOD_BLIT_STATUS) = (j2_wait->start + 1U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(j2_wait->done) && engine_sched_done(&e->sched2d) == 1);
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3->done) && engine_sched_done(&e->sched) == 1);
        }

        /* A TA beside the MK's raster of a job with a query is the host's, not the pipe's: that
         * raster still completes by the MK, the TA's end and its raster's start are the host's. */
        {
            struct poulsback_job *j3a = job3d(&f, 1), *j3b;
            u32 ta_ov_before = e->ta_in_raster;
            j3a->region_array = 0;
            CHECK(engine_sched_run(&e->sched) == 1);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            j3b = job3d(&f, 1);
            j3b->region_array = 1;
            j3a->query_mask = 1U;
            CHECK(engine_sched_run(&e->sched) == 1);
            CHECK(!e->mk.ta3d_active && e->raster_job == j3a && e->start_ta == j3b);
            CHECK(engine_run_work(e->wq) == 1 && e->ta_job == j3b && !e->mk.ta3d_active &&
                  e->ta_in_raster == ta_ov_before + 1U);
            j3a->query_mask = 0U;
            /* Complete j3a raster while j3b TA runs, then complete j3b via coalesced MK 3D. */
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3a->done));
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            CHECK(engine_interrupt(EV_TA_FINISHED, 0));
            CHECK(engine_run_work(e->wq) == 1); /* ta_end_work, which starts the raster */
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3b->done) && engine_sched_done(&e->sched) == 2);
        }

        /* Disjoint SPM handoff: entering SPM moves EV_DONE to host, leaving restores MK. */
        {
            unsigned long irq = sgx535_engine_irq_lock();
            engine_spm_set_locked(e, SPM_SETTLE);
            CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == 0U &&
                  REG(REG_HOST_ENABLE) == (ENGINE_HOST_ENABLE | EV_SW_EVENT));
            engine_spm_set_locked(e, SPM_NONE);
            CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE &&
                  REG(REG_HOST_ENABLE) == ENGINE_HOST_ENABLE_MK);
            sgx535_engine_irq_unlock(irq);
        }

        /* In-GPU SPM set/clear bits + HWR progress signature sampling. */
        {
            static const struct sgx535_engine121_action spm_seg[2] = {
                {SGX535_SPM_SET_BITS, 0x0620U, 0x00000010U, 0U},
                {SGX535_SPM_CLEAR_BITS, 0x0620U, 0x00000004U, 0U},
            };
            REG(0x0620U) = 0x00000005U;
            CHECK(poulsback_mk_exec_spm_segment(&e->mk, e->state == ENGINE_READY, spm_seg, 2U) ==
                  0);
            CHECK(REG(0x0620U) == 0x00000011U && e->mk.spm_runs == 1U);
        }
        /* Pipelined TA(N+1) -> 3D(N+1) continuation beside running 3D(N):
         * both Order 2 (TA finishes first -> deferred to r3d_both_done -> 1 coalesced SW_EVENT)
         * and Order 3 (3D finishes first -> TA launches 3D(N+1) directly with 0 IRQ). */
        {
            struct poulsback_job *j3a = job3d(&f, 1), *j3b;
            const struct sgx535_engine121_action *kick = &j3a->ta[j3a->ta_count - 1U];
            u32 sw_before, ta_before, w = ctrl->ring.write_idx;
            unsigned n = mmio_n;
            int u, k;
            j3a->region_array = 0;
            use_inv_write_idx = 0xdeadbeefU;
            CHECK(engine_sched_run(&e->sched) == 1);
            /* The pre-TA USE cache invalidate is the MK's (after the publish), once, with
             * its readback, then only the TA_FINISHED arm before the TA kick; the host
             * writes no USE cache register while the MK may run. */
            u = find_write((int)n, REG_USE_CACHE, 1U);
            k = last_write_to(n, kick->offset);
            CHECK(writes_to(n, REG_USE_CACHE) == 1 && use_inv_write_idx == w + 1U &&
                  ctrl->ring.write_idx == w + 1U && u >= 0 && k == u + 3 &&
                  !mmio_log[u + 1].write && mmio_log[u + 1].offset == REG_USE_CACHE &&
                  mmio_log[u + 2].write &&
                  mmio_log[u + 2].offset == POULSBACK_MK_REG_EVENT_PDS_ENABLE &&
                  mmio_log[k].value == kick->value);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            j3b = job3d(&f, 1);
            j3b->region_array = 1;
            CHECK(engine_sched_run(&e->sched) == 1);
            CHECK(engine_run_work(e->wq) == 1 && e->raster_job == j3a && e->ta_job == j3b &&
                  e->mk.ta3d_active && scratch->pipe_wait_r3d_seq == e->mk.r3d_seen_seq + 1U);
            /* Order 2: TA(j3b) finishes while 3D(j3a) runs -> 0 IRQs, pipe_ta_ready = 1. */
            sw_before = e->mk.sw_irqs;
            ta_before = scratch->ta3d_jobs;
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            CHECK(scratch->pipe_ta_ready == 1U && scratch->ta3d_jobs == ta_before &&
                  e->mk.sw_irqs == sw_before);
            /* 3D(j3a) completes -> MK chains 3D(j3b) immediately + 1 coalesced SW_EVENT! */
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(e->mk.sw_irqs == sw_before + 1U && dma_fence_is_signaled(j3a->done) &&
                  e->raster_job == j3b && !e->ta_job && !e->mk.ta3d_active &&
                  scratch->ta3d_jobs == ta_before + 1U && scratch->pipe_ta_ready == 0U);
            /* Order 3: start j3c beside j3b, let 3D(j3b) finish FIRST, then TA(j3c) kicks 3D(j3c)! */
            {
                struct poulsback_job *j3c = job3d(&f, 1);
                j3c->region_array = 0;
                CHECK(engine_sched_run(&e->sched) == 1);
                CHECK(engine_run_work(e->wq) == 1 && e->raster_job == j3b && e->ta_job == j3c &&
                      e->mk.ta3d_active);
                /* 3D(j3b) completes while TA(j3c) still runs -> j3b finishes, j3c stays in ta_job. */
                mk_mock_r3d_event(e, 0x400010U);
                CHECK(dma_fence_is_signaled(j3b->done) && !e->raster_job && e->ta_job == j3c &&
                      e->mk.ta3d_active);
                /* TA(j3c) finishes -> sees r3d_done_seq == pipe_wait_r3d_seq -> launches 3D(j3c) with 0 IRQ! */
                sw_before = e->mk.sw_irqs;
                ta_before = scratch->ta3d_jobs;
                REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
                mk_mock_ta_finished_event(e);
                CHECK(scratch->ta3d_jobs == ta_before + 1U && e->mk.sw_irqs == sw_before);
                mk_mock_r3d_event(e, 0x400010U);
                CHECK(dma_fence_is_signaled(j3c->done) && engine_sched_done(&e->sched) == 3);
            }
        }

        /* OOM cancel race — raced TA_FINISHED after cancel clears pending and skips 3D. */
        {
            struct poulsback_job *j3 = job3d(&f, 1);
            u32 ta3d_before = scratch->ta3d_jobs;
            u32 canceled_before = e->mk.act_canceled;
            CHECK(engine_sched_run(&e->sched) == 1);
            CHECK(e->mk.ta3d_active && e->mk.ta3d_kicked && scratch->ta_pending_count > 0U);
            /* OOM arrives: host cancels MK TA->3D (clears bit 13 in EVENT_PDS_ENABLE). */
            CHECK(engine_interrupt(EV_OOM_MT, 0));
            CHECK(!e->mk.ta3d_active && !e->mk.ta3d_kicked &&
                  e->mk.act_canceled == canceled_before + 1U);
            CHECK((REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) & EV_TA_FINISHED) == 0U);
            /* Raced TA_FINISHED already latched in Event PDS must self-clear pending and NOT run 3D. */
            mk_mock_ta_finished_event(e);
            CHECK(scratch->ta_pending_count == 0U && scratch->ta3d_jobs == ta3d_before);
            /* Complete the resumed TA + host raster cleanly. */
            CHECK(engine_run_work(e->wq) == 1); /* oom_work reserve resume */
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            CHECK(engine_interrupt(EV_TA_FINISHED, 0));
            CHECK(engine_run_work(e->wq) == 1); /* ta_end_work, which starts the raster */
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3->done) && engine_sched_done(&e->sched) == 1);
        }

        /* 4-deep back-to-back MK 2D chaining, TWOD_BUSY poll, and oversized fallback. */
        {
            struct poulsback_job *q[4], *big;
            u32 base_cnt = REG(REG_TWOD_BLIT_STATUS) & TWOD_COUNT;
            u32 done_before = scratch->twod_done_seq, jobs_before = scratch->twod_jobs;
            u32 busy_before = scratch->twod_busy_waits, qs[4];
            unsigned first = transitions_n;
            sgx535_engine_active = true;
            for (u32 i = 0; i < 4U; i++) {
                q[i] = job2d(&f, 8, i == 1U ? 2U : 1U);
                qs[i] = q[i]->serial;
            }
            CHECK(engine_sched_run(&e->sched2d) == 4);
            CHECK(engine_queued(e->wq2d) == 0 && e->job2d == q[0] && e->chain2d[0] == q[1] &&
                  e->chain2d[1] == q[2] && e->chain2d[2] == q[3] && scratch->twod_active == 1U &&
                  scratch->twod_jobs == jobs_before + 1U &&
                  scratch->twod_q_tail - scratch->twod_q_head == 3U);
            /* Complete q[0] with TWOD_BUSY poll -> MK chains q[1] directly inside GPU. */
            REG(REG_TWOD_BLIT_STATUS) = ((base_cnt + 1U) & TWOD_COUNT) | TWOD_BUSY;
            twod_busy_reads = 2;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(q[0]->done) && !dma_fence_is_signaled(q[1]->done) &&
                  e->job2d == q[1] && scratch->twod_busy_waits == busy_before + 1U &&
                  scratch->twod_done_seq == done_before + 1U &&
                  scratch->twod_jobs == jobs_before + 2U && REG(REG_BIF_BANK0) == 0x1ff1fU);
            /* q[1] has 2 ops: first op produces 0 SW_EVENT; second chains q[2]. */
            REG(REG_TWOD_BLIT_STATUS) = (base_cnt + 2U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(!dma_fence_is_signaled(q[1]->done) && e->job2d == q[1]);
            REG(REG_TWOD_BLIT_STATUS) = (base_cnt + 3U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(q[1]->done) && e->job2d == q[2] &&
                  scratch->twod_jobs == jobs_before + 3U);
            /* Complete q[2] -> chains q[3]; complete q[3] -> drains cleanly to IDLE. */
            REG(REG_TWOD_BLIT_STATUS) = (base_cnt + 4U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(q[2]->done) && e->job2d == q[3] &&
                  scratch->twod_jobs == jobs_before + 4U);
            REG(REG_TWOD_BLIT_STATUS) = (base_cnt + 5U) & TWOD_COUNT;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(q[3]->done) && !e->job2d && !e->mk.twod_active &&
                  scratch->twod_active == 0U && REG(REG_BIF_BANK0) == ENGINE_BANK0_IDLE &&
                  engine_sched_done(&e->sched2d) == 4 && e->twod_irqs == 0U);
            /* The transition records: the first fed by the MK from the ring, the
             * others started by it at the completion before, each after that end. */
            CHECK(transitions_of(first, POULSBACK_TRANSITION_TWOD_START, qs[0],
                                 POULSBACK_TRANSITION_MK) == 1);
            for (u32 i = 1; i < 4U; i++)
                CHECK(transitions_of(first, POULSBACK_TRANSITION_TWOD_START, qs[i],
                                     POULSBACK_TRANSITION_MK_CHAIN) == 1 &&
                      transition_at(first, POULSBACK_TRANSITION_TWOD_END, qs[i - 1U]) <
                          transition_at(first, POULSBACK_TRANSITION_TWOD_START, qs[i]));
            CHECK(transitions_of(first, POULSBACK_TRANSITION_TWOD_END, ~0U, ~0U) == 4);
            sgx535_engine_active = false;
            /* Oversized 2D job (> 1024 words) uses host fallback then restores MK ownership. */
            big = job2d(&f, POULSBACK_MK_TWOD_MAX_WORDS + 4U, 1);
            CHECK(engine_sched_run(&e->sched2d) == 1 && engine_run_work(e->wq2d) == 1);
            CHECK(e->mk.twod_host_fallback && !e->mk.twod_active &&
                  REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == EV_DONE &&
                  REG(REG_HOST_ENABLE) == (ENGINE_HOST_ENABLE_MK | EV_TWOD_COMPLETE));
            REG(REG_TWOD_BLIT_STATUS) = (big->start + 1U) & TWOD_COUNT;
            CHECK(engine_interrupt(EV_TWOD_COMPLETE, 0));
            CHECK(dma_fence_is_signaled(big->done) && !e->mk.twod_host_fallback &&
                  REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE &&
                  REG(REG_HOST_ENABLE) == ENGINE_HOST_ENABLE_MK &&
                  engine_sched_done(&e->sched2d) == 1);
        }

        /* 4-slot 2D and 3D payload backpressure returns -EBUSY on 5th in-flight job. */
        {
            static const u32 words[4] = {1U, 2U, 3U, 4U};
            struct poulsback_job *j3_bp = job3d(&f, 1);
            u32 i;
            mk_mock_stall = true;
            for (i = 0; i < POULSBACK_MK_BUF_SLOTS; i++)
                CHECK(poulsback_mk_enqueue_twod(&e->mk, true, words, 4U, 1U) == 0);
            CHECK(poulsback_mk_enqueue_twod(&e->mk, true, words, 4U, 1U) == -EBUSY);
            for (i = 0; i < POULSBACK_MK_BUF_SLOTS; i++)
                CHECK(poulsback_mk_enqueue_ta3d(&e->mk, true, j3_bp, 0U) == 0);
            CHECK(poulsback_mk_enqueue_ta3d(&e->mk, true, j3_bp, 0U) == -EBUSY);
            mk_mock_stall = false;
            /* Clean up queued test job and re-arm MK cleanly. */
            CHECK(poulsback_mk_rearm(&e->mk) == 0);
            CHECK(engine_sched_run(&e->sched) == 1);
            engine_run_work(e->wq);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j3_bp->done) && engine_sched_done(&e->sched) == 1);
        }

        /* Cold S3 / power-island re-arm flushes pages[0..2] + directory and resets state. */
        {
            unsigned flushes_before = mock_flushes;
            CHECK(poulsback_mk_rearm(&e->mk) == 0);
            CHECK(mock_flushes >= flushes_before + POULSBACK_MK_PAGES + 1U);
            CHECK(e->mk.ready && e->mk.kicker == 1U && ctrl->init_done == 1U &&
                  e->mk.twod_submitted == 0U && e->mk.act_submitted == 0U &&
                  e->mk.act_canceled == 0U && !e->mk.ta3d_kicked && e->mk.r3d_seen_seq == 0U &&
                  e->mk.twod_seen_seq == 0U && !e->mk.twod_active && !e->mk.twod_host_fallback &&
                  e->mk.ta3d_expect == 0U);
        }

        /* sched2d chains 4-deep for ready/same-context 2D jobs, but stays at 1 credit
         * when blocked on an unsignaled external (3D) dependency. */
        {
            struct poulsback_job pa = {0}, pb = {0}, pc = {0};
            struct dma_fence self_f = {0}, dep_f = {0}, other_f = {0};
            self_f.context = 10U;
            dep_f.context = 20U;
            other_f.context = 30U;
            poulsback_engine_twod_prepare_push(e, &pa, &self_f);
            CHECK(twod_bound(e, POULSBACK_MK_BUF_SLOTS) && !pa.push_blocked);
            pb.base.dependencies.dep = &dep_f;
            poulsback_engine_twod_prepare_push(e, &pb, &self_f);
            CHECK(twod_bound(e, 1) && pb.push_blocked && e->twod_blocked == 1);
            /* Another client's pure-2D push leaves the bound at 1 while pb
             * waits (a last-push-wins bound would lift it to POULSBACK_MK_BUF_SLOTS). */
            poulsback_engine_twod_prepare_push(e, &pc, &other_f);
            CHECK(twod_bound(e, 1) && !pc.push_blocked);
            /* pb's freed without running (its client killed): the bound lifts. */
            engine_twod_unblock(e, &pb);
            CHECK(twod_bound(e, POULSBACK_MK_BUF_SLOTS) && !pb.push_blocked &&
                  e->twod_blocked == 0);
            engine_twod_unblock(e, &pb);
            CHECK(e->twod_blocked == 0);
            dep_f.context = self_f.context;
            poulsback_engine_twod_prepare_push(e, &pb, &self_f);
            CHECK(twod_bound(e, POULSBACK_MK_BUF_SLOTS) && !pb.push_blocked);
            dep_f.context = 20U;
            dma_fence_signal(&dep_f);
            poulsback_engine_twod_prepare_push(e, &pb, &self_f);
            CHECK(twod_bound(e, POULSBACK_MK_BUF_SLOTS) && !pb.push_blocked);
        }

        /* Through the scheduler: a pushed 2D job blocked on another context's fence
         * gives its credit back when its entity's kill frees it (free_job), and another
         * when it runs (run_job). */
        {
            struct dma_fence dep_f = {0};
            struct poulsback_job *q;
            u32 released = jobs_released;
            dep_f.context = 20U;
            q = job2d(&f, 8, 1);
            q->base.dependencies.dep = &dep_f;
            poulsback_engine_twod_prepare_push(e, q, &q->base.s_fence->finished);
            CHECK(q->push_blocked && e->twod_blocked == 1 && twod_bound(e, 1));
            CHECK(engine_sched_kill(&f.entity2d) == 1 && jobs_released == released + 1);
            CHECK(e->twod_blocked == 0 && twod_bound(e, POULSBACK_MK_BUF_SLOTS));
            q = job2d(&f, 8, 1);
            q->base.dependencies.dep = &dep_f;
            poulsback_engine_twod_prepare_push(e, q, &q->base.s_fence->finished);
            CHECK(q->push_blocked && twod_bound(e, 1));
            dma_fence_signal(&dep_f);
            CHECK(engine_sched_run(&e->sched2d) == 1 && !q->push_blocked && e->twod_blocked == 0 &&
                  twod_bound(e, POULSBACK_MK_BUF_SLOTS));
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
            CHECK(dma_fence_is_signaled(q->done) && engine_sched_done(&e->sched2d) == 1);
        }

        /* Closure tests: 32-bit wraparound & ring full, 2D chain serialization,
         * and Oak Trail mk=1 idle power with a job's wake. */
        {
            CHECK(poulsback_mk_ring_full(0x3fU, 0xffffffffU));
            CHECK(!poulsback_mk_ring_full(0x3eU, 0xffffffffU));
            CHECK(poulsback_mk_buf_full(0x3U, 0xffffffffU));
            CHECK(!poulsback_mk_buf_full(0x2U, 0xffffffffU));

            /* 32-bit wraparound on ta3d_jobs/r3d_done_seq/twod_done_seq & expect_r3d_seq==0. */
            scratch->ta3d_jobs = 0xffffffffU;
            scratch->r3d_done_seq = 0xffffffffU;
            scratch->twod_done_seq = 0xffffffffU;
            e->mk.r3d_seen_seq = 0xffffffffU;
            e->mk.twod_seen_seq = 0xffffffffU;
            e->mk.ta3d_active = true;
            e->mk.ta3d_expect = 0U;
            CHECK(!poulsback_mk_ta_handed_off(&e->mk));
            CHECK(!poulsback_mk_request_ta_notify(&e->mk, 0U) && ctrl->ta_notify_seq == 0U);
            scratch->ta3d_jobs = 0U;
            CHECK(poulsback_mk_ta_handed_off(&e->mk));
            e->mk.ta3d_active = false;
            scratch->r3d_done_seq = 0U;
            scratch->twod_done_seq = 0U;
            CHECK(poulsback_mk_poll_r3d_done(&e->mk) && e->mk.r3d_seen_seq == 0U);
            CHECK(poulsback_mk_poll_twod_done(&e->mk) && e->mk.twod_seen_seq == 0U);
            CHECK(poulsback_mk_rearm(&e->mk) == 0);

            /* 2D chain serialization: while twod_chain_ready==false (c1 started by wq2d, not yet
             * fed), c2 must queue in wait2d[0] (not chain2d[0]); drain moves c2 in order, then c3
             * chains directly into chain2d[1]. Also verify expect_r3d_seq==0 fallback (-EINVAL)
             * on a packed job so the !expect_r3d_seq guard itself is exercised. */
            struct poulsback_job *j3_s = job3d(&f, 1);
            struct poulsback_job *c1, *c2, *c3;
            CHECK(poulsback_mk_enqueue_pipe_ta3d(&e->mk, true, j3_s, 0U, 0U) == -EINVAL);
            CHECK(engine_sched_run(&e->sched) == 1);
            c1 = job2d(&f, 4, 2);
            CHECK(engine_sched_run(&e->sched2d) == 1 && e->wait2d[0] == c1);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            CHECK(e->start2d == c1 && e->wait2d[0] == NULL);
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(engine_sched_done(&e->sched) == 1);
            /* First half of engine_twod_work: engine_start2d runs, twod_chain_ready stays false. */
            e->start2d = NULL;
            CHECK(engine_start2d(e, c1, true) == 0);
            CHECK(e->job2d == c1 && e->mk.twod_active && !e->mk.twod_chain_ready);
            c2 = job2d(&f, 4, 2);
            CHECK(engine_sched_run(&e->sched2d) == 1);
            CHECK(e->wait2d[0] == c2 && e->chain2d[0] == NULL);
            /* Second half of engine_twod_work: feed c1, drain c2 in FIFO order, arm chain_ready. */
            CHECK(engine_feed_twod_mk(e, c1, ktime_get_ns()));
            engine_twod_drain_waiters(e);
            (void)engine_run_work(e->wq2d);
            CHECK(e->wait2d[0] == NULL && e->chain2d[0] == c2 && e->mk.twod_chain_ready);
            c3 = job2d(&f, 4, 2);
            CHECK(engine_sched_run(&e->sched2d) == 1);
            CHECK(e->chain2d[1] == c3);
            for (unsigned step = 0; step < 3U; step++) {
                REG(REG_TWOD_BLIT_STATUS) =
                    (REG(REG_TWOD_BLIT_STATUS) & ~TWOD_COUNT) | scratch->twod_target;
                mk_mock_twod_complete_event(e);
            }
            CHECK(dma_fence_is_signaled(c1->done) && dma_fence_is_signaled(c2->done) &&
                  dma_fence_is_signaled(c3->done) && !e->job2d && !e->mk.twod_active &&
                  !e->mk.twod_chain_ready);
            CHECK(engine_sched_done(&e->sched2d) == 3);

            /* Oak Trail mk=1 idle power-down, a 2D job's wake and re-arm, idle off again. */
            engine_sgx_island = true;
            engine_sgx_power_hook = sgx_power;
            sgx_offs = sgx_ons = 0;
            mod_delayed_work(system_percpu_wq, &e->power_work, 0);
            CHECK(engine_fire(&e->power_work) && e->off && !e->mk.ready && e->power_downs == 1U &&
                  sgx_offs == 1);
            {
                struct poulsback_job pj = {0};
                struct dma_fence self_f = {0};
                poulsback_engine_twod_prepare_push(e, &pj, &self_f);
                CHECK(twod_bound(e, POULSBACK_MK_BUF_SLOTS));
            }
            mk_twod_job(e, &f);
            CHECK(!e->off && e->mk.ready && e->power_wakes == 1U && sgx_ons == 1);
            mod_delayed_work(system_percpu_wq, &e->power_work, 0);
            CHECK(engine_fire(&e->power_work) && e->off && !e->mk.ready && e->power_downs == 2U &&
                  sgx_offs == 2);
            mk_twod_job(e, &f);
            CHECK(!e->off && e->mk.ready && e->power_wakes == 2U && sgx_ons == 2);
            engine_sgx_island = false;
            engine_sgx_power_hook = NULL;
        }
        close_file(&f);
    }

    unload_clean(pages, heap);

    /* act_abort_timeout: SPM segment returns -ETIMEDOUT (not 0), and EV_SW_EVENT wedges cleanly
     * without writing any register beyond the two IRQ acks (strict HOLD). */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct poulsback_mk_scratch_page *ab_scratch = page_address(e->mk.pages[6]), counted;
        const struct poulsback_mk_ctrl_page *ab_ctrl = page_address(e->mk.pages[5]);
        struct sgx535_engine121_action act = {SGX535_ENGINE121_WRITE, REG_SOFT_RESET, 0U, 0U};
        unsigned writes_before;
        /* the segment's own poll times out: its command is retired, yet it failed */
        mk_mock_abort_command = mk_mock_kick_quiet = true;
        CHECK(poulsback_mk_exec_spm_segment(&e->mk, true, &act, 1U) == -ETIMEDOUT);
        mk_mock_abort_command = mk_mock_kick_quiet = false;
        CHECK(ab_scratch->act_abort == 0xdead0001U && e->mk.spm_runs == 0U &&
              ab_ctrl->ring.read_idx == ab_ctrl->ring.write_idx);
        /* the next one stays in the ring: its wait runs out */
        CHECK(poulsback_mk_exec_spm_segment(&e->mk, true, &act, 1U) == -ETIMEDOUT);
        CHECK(e->mk.spm_runs == 0U && ab_ctrl->ring.read_idx + 1U == ab_ctrl->ring.write_idx);
        /* no event acts either */
        writes_before = mmio_writes;
        counted = *ab_scratch;
        mk_mock_ta_finished_event(e);
        mk_mock_r3d_event(e, 0x400010U);
        mk_mock_twod_complete_event(e);
        CHECK(mmio_writes == writes_before && !memcmp(&counted, ab_scratch, sizeof(counted)));
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, 0));
        CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT &&
              mmio_writes == writes_before + 2U);
        poulsback_engine_unload(dev);
        reboot(e);
    }

    /* engine_start_ta & engine_ta_program HOLD invariants: BIF fault mid-setup while irq_lock is
     * dropped must write zero MMIO after HOLD on BOTH mk_pipe (pass 0) and host TA (pass 1), and
     * must disarm e->mk.ready so a stale-flag MK enqueue writes zero MMIO too. */
    for (unsigned pass = 0; pass < 2U; pass++) {
        e = boot();
        CHECK(e != NULL && e->mk.ready);
        if (e) {
            static const u32 words[4] = {1U, 2U, 3U, 4U};
            struct file_parts f;
            struct poulsback_job *j3a, *j3b;
            open_file(e, &f);
            j3a = job3d(&f, 1);
            j3a->region_array = 0;
            CHECK(engine_sched_run(&e->sched) == 1);
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            mk_mock_ta_finished_event(e);
            j3b = job3d(&f, 1);
            j3b->region_array = 1;
            if (pass)
                j3a->query_mask = 1U; /* no pipe behind a raster with a query */
            usse_busy_reads = 2;
            hold_at_usse_read = true;
            CHECK(engine_sched_run(&e->sched) == 1);
            CHECK(engine_run_work(e->wq) == 1);
            CHECK(!hold_at_usse_read && e->state == ENGINE_WEDGED && !e->mk.ready &&
                  mmio_writes == hold_writes_at);
            CHECK(poulsback_mk_enqueue_twod(&e->mk, true, words, 4U, 1U) == -ENODEV &&
                  mmio_writes == hold_writes_at);
            /* engine_spm_run HOLD invariant: wedged engine with !e->mk.ready must return -EIO
             * with zero MMIO (no host switch fallback). */
            e->spm_program.count = 1U;
            e->spm_program.actions[0] =
                (struct sgx535_engine121_action){SGX535_SPM_SET_BITS, 0x0620U, 0x10U, 0U};
            CHECK(engine_spm_run(e) == -EIO && mmio_writes == hold_writes_at);
            CHECK(engine_sched_done(&e->sched) == 2);
            close_file(&f);
            poulsback_engine_unload(dev);
            reboot(e);
        }
    }

    /* On the MK pipe: B's TA, a pipe candidate beside A's MK raster, finds the
     * 3D's USSE busy past the wait. No HOLD and no ARM_NEXT_3D: the MK TA3D armed for
     * it is aborted (TA_FINISHED back to the host), B first in the wait; B's TA
     * starts alone (EXEC_TA3D) at A's end and both jobs complete. */
    pages = mock_pages_live;
    heap = heap_live;
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct poulsback_mk_ctrl_page *dc = page_address(e->mk.pages[5]);
        struct poulsback_mk_scratch_page *ds = page_address(e->mk.pages[6]);
        struct file_parts f;
        struct poulsback_job *j3a, *j3b;
        struct dma_fence *fa, *fb;
        u32 w;
        open_file(e, &f);
        j3a = job3d(&f, 1);
        j3a->region_array = 0;
        CHECK(engine_sched_run(&e->sched) == 1);
        fa = j3a->done;
        REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        mk_mock_ta_finished_event(e);
        j3b = job3d(&f, 1);
        j3b->region_array = 1;
        w = dc->ring.write_idx;
        usse_busy_reads = ~0U;
        CHECK(engine_sched_run(&e->sched) == 1);
        fb = j3b->done;
        CHECK(engine_run_work(e->wq) == 1);
        usse_busy_reads = 0;
        CHECK(e->state == ENGINE_READY && e->raster_job == j3a && !e->ta_job &&
              e->wait3d[0] == j3b && strstr(show(e), " ta_deferred 1"));
        CHECK(dc->ring.write_idx == w && ds->ta_pending_count == 0U && !e->mk.ta3d_active);
        CHECK(REG(REG_HOST_ENABLE) == engine_host_enable_mask(e) &&
              (REG(REG_HOST_ENABLE) & EV_TA_FINISHED) &&
              REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE);
        CHECK(!dma_fence_is_signaled(fb));
        /* A's raster ends: B's TA starts alone on the MK. */
        mk_mock_r3d_event(e, 0x400010U);
        CHECK(dma_fence_is_signaled(fa) && !fa->error);
        engine_run_work(e->wq);
        CHECK(e->ta_job == j3b && !e->wait3d[0] && e->mk.ta3d_active && dc->ring.write_idx != w &&
              ds->ta_pending_count > 0U);
        REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        mk_mock_ta_finished_event(e);
        mk_mock_r3d_event(e, 0x400010U);
        CHECK(dma_fence_is_signaled(fb) && !fb->error && e->state == ENGINE_READY);
        CHECK(engine_sched_done(&e->sched) == 2);
        gem_rcu_grace();
        close_file(&f);
        unload_clean(pages, heap);
    }

    /* The loss's 2D order: two 2D jobs wait for an MK TA; at its end the first is between
     * slots, and the loss signals it before the ones still waiting. */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct file_parts f;
        struct poulsback_job *t, *x, *y, *z;
        open_file(e, &f);
        t = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == t && e->mk.ta3d_active);
        x = job2d(&f, 8, 1);
        y = job2d(&f, 8, 1);
        z = job2d(&f, 8, 1);
        CHECK(engine_sched_run(&e->sched2d) == 3);
        REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        mk_mock_ta_finished_event(e);
        CHECK(e->raster_job == t && !e->job2d && e->start2d == x && e->wait2d[0] == y &&
              e->wait2d[1] == z);
        wedge_order_check(e, 1, 3);
        CHECK(t->held && x->held && y->held && z->held);
        (void)engine_sched_done(&e->sched);
        (void)engine_sched_done(&e->sched2d);
        close_file(&f);
        poulsback_engine_unload(dev);
        reboot(e);
    }

    /* Kick-time HOLD: a wedge after mk_ring_begin_locked (at the slot flush, while run_job
     * chains a 2D job behind the running one) refuses the publish with -EIO and no write: no
     * write_idx, kicker or EVENT_KICK. Both jobs are held; free_job keeps them. */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct poulsback_mk_ctrl_page *kc = page_address(e->mk.pages[5]);
        struct file_parts f;
        struct poulsback_job *q0, *q1;
        u32 w, kicker, released;
        open_file(e, &f);
        q0 = job2d(&f, 8, 1);
        CHECK(engine_sched_run(&e->sched2d) == 1 && e->job2d == q0 && e->mk.twod_chain_ready);
        q1 = job2d(&f, 8, 1);
        w = kc->ring.write_idx;
        kicker = kc->kicker;
        kick_wedge_ring = kc;
        mock_flush_hook = kick_wedge_at_slot_flush;
        CHECK(engine_sched_run(&e->sched2d) == 1);
        mock_flush_hook = NULL;
        CHECK(!kick_wedge_ring && e->state == ENGINE_WEDGED && !e->mk.ready && q0->held &&
              q1->held && kc->ring.write_idx == w && kc->kicker == kicker &&
              mmio_writes == hold_writes_at);
        released = jobs_released;
        CHECK(engine_sched_done(&e->sched2d) == 2 && jobs_released == released);
        close_file(&f);
        poulsback_engine_unload(dev);
        reboot(e);
    }

    /* The same refusal for a standalone TA->3D: no write after the HOLD (the invalidate
     * is the MK's own, never a host write on the kick path), the job held. */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct poulsback_mk_ctrl_page *kc = page_address(e->mk.pages[5]);
        struct file_parts f;
        struct poulsback_job *t;
        u32 w, kicker, released;
        open_file(e, &f);
        t = job3d(&f, 1);
        w = kc->ring.write_idx;
        kicker = kc->kicker;
        kick_wedge_ring = kc;
        mock_flush_hook = kick_wedge_at_slot_flush;
        CHECK(engine_sched_run(&e->sched) == 1);
        mock_flush_hook = NULL;
        CHECK(!kick_wedge_ring && e->state == ENGINE_WEDGED && t->held && kc->ring.write_idx == w &&
              kc->kicker == kicker && mmio_writes == hold_writes_at);
        released = jobs_released;
        CHECK(engine_sched_done(&e->sched) == 1 && jobs_released == released);
        close_file(&f);
        poulsback_engine_unload(dev);
        reboot(e);
    }

    /* Engine-level 32-bit wrap: with r3d_seen_seq at 0xffffffff, engine_start_ta's pipe
     * expectation is 0, which enqueue_pipe_ta3d refuses; the TA falls back to the host kick
     * beside the MK raster (no ARM_NEXT_3D), and both jobs complete as the sequence wraps. */
    pages = mock_pages_live;
    heap = heap_live;
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct poulsback_mk_ctrl_page *wc = page_address(e->mk.pages[5]);
        struct poulsback_mk_scratch_page *ws = page_address(e->mk.pages[6]);
        const struct sgx535_engine121_action *kick;
        struct file_parts f;
        struct poulsback_job *j3a, *j3b;
        u32 act, w;
        unsigned n;
        open_file(e, &f);
        ws->r3d_done_seq = 0xffffffffU;
        e->mk.r3d_seen_seq = 0xffffffffU;
        j3a = job3d(&f, 1);
        j3a->region_array = 0;
        CHECK(engine_sched_run(&e->sched) == 1);
        REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        mk_mock_ta_finished_event(e);
        j3b = job3d(&f, 1);
        j3b->region_array = 1;
        kick = &j3b->ta[j3b->ta_count - 1U];
        act = e->mk.act_submitted;
        w = wc->ring.write_idx;
        n = mmio_n;
        CHECK(engine_sched_run(&e->sched) == 1);
        CHECK(engine_run_work(e->wq) == 1 && e->state == ENGINE_READY && e->raster_job == j3a &&
              e->ta_job == j3b && !e->mk.ta3d_active && e->mk.act_submitted == act &&
              wc->ring.write_idx == w && find_write((int)n, kick->offset, kick->value) >= 0 &&
              (REG(REG_HOST_ENABLE) & EV_TA_FINISHED));
        mk_mock_r3d_event(e, 0x400010U);
        CHECK(dma_fence_is_signaled(j3a->done) && !j3a->done->error && e->mk.r3d_seen_seq == 0U &&
              ws->r3d_done_seq == 0U);
        REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        CHECK(engine_interrupt(EV_TA_FINISHED, 0));
        CHECK(engine_run_work(e->wq) == 1);
        mk_mock_r3d_event(e, 0x400010U);
        CHECK(dma_fence_is_signaled(j3b->done) && !j3b->done->error && e->mk.r3d_seen_seq == 1U &&
              e->state == ENGINE_READY && engine_sched_done(&e->sched) == 2);
        close_file(&f);
        unload_clean(pages, heap);
    }

    /* An MK abort and a BIF fault in one interrupt: the fault is the cause and its
     * registers are recorded. */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        scratch = page_address(e->mk.pages[6]);
        scratch->act_abort = 0xdead0001U;
        REG(REG_BIF_INT_STAT) = 0x4U;
        REG(REG_BIF_FAULT) = 0x12345000U;
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(engine_interrupt(EV_SW_EVENT, ENGINE_STATUS2_BIF_FAULT));
        CHECK(e->state == ENGINE_WEDGED && e->error == -EFAULT && e->fault_stat == 4U &&
              e->fault_addr == 0x12345000U && !e->mk.ready);
        poulsback_engine_unload(dev);
        reboot(e);
    }

    /* A synchronous MK command that never retires fails with -ETIMEDOUT (its caller
     * wedges), and its unconsumed slot keeps the engine at unload. */
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (e) {
        struct sgx535_engine121_action act = {SGX535_ENGINE121_WRITE, REG_SOFT_RESET, 0U, 0U};
        unsigned stall_pages;
        mk_mock_stall = true;
        CHECK(poulsback_mk_exec_spm_segment(&e->mk, true, &act, 1U) == -ETIMEDOUT &&
              e->mk.spm_runs == 0U && poulsback_mk_ring_pending(&e->mk) == 1U);
        stall_pages = mock_pages_live;
        poulsback_engine_unload(dev);
        CHECK(!engine && mock_pages_live == stall_pages);
        reboot(e);
    }
    mk = false;
    mk_mock_stall = false;
    mk_kick_hook = NULL;
}

/* A BIF fault during the MK's init kick (the route is bound before it): the
 * engine wedges with the fault as its cause, once, and the init's end writes
 * nothing after the HOLD. */
static unsigned mk_fault_from;
static void mk_fault_at_init_kick(void)
{
    const struct poulsback_mk_ctrl_page *ctrl = page_address(engine->mk.pages[5]);
    if (!ctrl->init_done) {
        REG(REG_BIF_INT_STAT) = 0x4U;
        REG(REG_BIF_FAULT) = 0x3f000000U;
        CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
        mk_fault_from = mmio_n;
    }
    mk_mock_kick();
}

/* MK bring-up, wake and teardown failures under mk=1 (the shipped default). */
/* The job chain (CHAIN_TA3D). */
static struct poulsback_engine *chain_boot(void)
{
    struct poulsback_engine *e;
    mk = true;
    mk_mock_stall = false;
    mk_kick_hook = mk_mock_kick;
    e = boot();
    CHECK(e != NULL && e->mk.ready);
    return e;
}

static void chain_end(void)
{
    mk = false;
    mk_mock_stall = false;
    mk_kick_hook = NULL;
}

/* The TA of the MK's TA job ends (its Phase 2 starts the raster). */
static void chain_ta_end(struct poulsback_engine *e)
{
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    mk_mock_ta_finished_event(e);
}

/* The MK's side of the job: its TA ends (Phase 2 starts the raster), or the
 * raster ends. */
static bool chain_mk_ta_running(struct poulsback_engine *e)
{
    const struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    return e->ta_job && (!e->mk.ta3d_active || scratch->ta_pending_count);
}

/* Runs the jobs in the engine to their ends: N fences. */
static void chain_drain(struct poulsback_engine *e, unsigned n)
{
    const struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    unsigned done = 0;
    for (unsigned i = 0; i < 24 && done < n && e->state == ENGINE_READY; i++) {
        engine_run_work(NULL);
        if (chain_mk_ta_running(e))
            raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        if (e->raster_job || (e->ta_job && e->mk.ta3d_active && !scratch->ta_pending_count))
            raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        engine_run_work(NULL);
        if (scratch->twod_active) {
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
            engine_run_work(NULL);
        }
        done += engine_sched_done(&e->sched);
        (void)engine_sched_done(&e->sched2d);
    }
    CHECK(done == n && e->state == ENGINE_READY && !e->ta_job && !e->raster_job && !e->wait3d[0] &&
          !engine_chain_armed_locked(e));
}

static const char *chain_mk_show(struct poulsback_engine *e)
{
    struct inode ino = {.i_private = mk_debugfs_data};
    struct file fil = {0};
    (void)e;
    CHECK(mk_debugfs_fops->open(&ino, &fil) == 0);
    CHECK(read_debugfs() == 0);
    return engine_seq.buf;
}

/* JOB1 runs its MK TA, JOB2 waits armed behind it. */
static void chain_pair(struct poulsback_engine *e, struct file_parts *f, struct poulsback_job **j1,
                       struct poulsback_job **j2)
{
    u32 armed = e->mk.chain_armed;
    *j1 = job3d(f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    /* After an OOM resume the TA starts in start_work (ZLS back first). */
    if (e->start_ta == *j1)
        CHECK(engine_run_work(e->wq) == 1);
    CHECK(e->ta_job == *j1 && e->mk.ta3d_active);
    *j2 = job3d(f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->wait3d[0] == *j2 && (*j2)->chain_id &&
          e->mk.chain_armed == armed + 1U);
}

/* The same for a TA that the microkernel starts: it follows a job of its own space, whose start showed
 * the links, and a job of B behind the two waits for both. */
static void test_links_chain(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_job *j1, *j2, *ro;
    struct poulsback_engine *e;
    struct file_parts a, b;

    dpm_model = true;
    e = chain_boot();
    if (!e)
        goto out;
    open_file(e, &a);
    open_file(e, &b);
    run_3d_alone(e, &a);
    for (u32 round = 1; round <= 2; round++) {
        run_ro_alone(e, &b);
        CHECK(!e->links_shown);
        chain_pair(e, &a, &j1, &j2);
        CHECK(e->links_shown && e->links_reshown == round);
        ro = job_ro(&b);
        (void)engine_sched_run(&e->sched);
        raise(EV_TA_FINISHED);
        raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        CHECK(dma_fence_is_signaled(j1->done) && e->ta_job == j2 && e->links_shown &&
              e->raster_job != ro);
        chain_drain(e, 3);
        CHECK(!e->links_shown && e->links_vm == a.vm);
    }
    run_3d_alone(e, &a);
    CHECK(e->links_reshown == 3 && e->links_made == 1 && !e->links_switched && !e->links_taken &&
          !e->links_broken && dpm_whole(e, &a));
    close_file(&a);
    close_file(&b);
    gem_rcu_grace();
    unload_clean(pages, heap);
out:
    chain_end();
    dpm_model = false;
}

/* Arm sites, depth, the coalesced completion (BANK0 never idle), the chained
 * Phase 1's order, the host mask, power refusal and the counters. */
static void test_mk_chain_run(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, n;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3, *j4;
    const struct sgx535_engine121_action *kick;
    struct file_parts f;
    u32 sw, ta3d, serials[4];
    unsigned first = transitions_n;
    int u, k;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    ctrl = page_address(e->mk.pages[5]);
    sgx535_engine_active = true;
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    /* run_job arms up to the depth: id order, the completion each starts at. */
    j3 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && j2->chain_id == 1U && j3->chain_id == 2U &&
          j2->chain_wait == 1U && j3->chain_wait == 2U && e->mk.chain_armed == 2U &&
          scratch->chain_q_tail == 2U && scratch->chain_q_head == 0U && j2->dpm != j1->dpm &&
          j3->dpm == j1->dpm);
    /* The chain's depth: the fourth job waits in the engine, not armed. */
    j4 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->wait3d[2] == j4 && !j4->chain_id &&
          e->mk.chain_armed == 2U);
    serials[0] = j1->serial;
    serials[1] = j2->serial;
    serials[2] = j3->serial;
    serials[3] = j4->serial;
    /* The quiet hand-off doorbell; TA finished stays with the MK. */
    CHECK(ctrl->ta_notify_seq == e->mk.ta3d_expect - 1U &&
          !(REG(REG_HOST_ENABLE) & EV_TA_FINISHED));
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    n = mmio_n;
    CHECK(engine_interrupt(EV_SW_EVENT, 0));
    CHECK(find_write((int)n, REG_HOST_CLEAR, EV_TA_FINISHED) < 0);
    REG(REG_EVENT_STATUS) &= ~EV_TA_FINISHED;
    /* Armed jobs keep the SGX on. */
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work) && !e->off);
    /* TA(j1) ends: no IRQ (Phase 2 in the MK). */
    sw = e->mk.sw_irqs;
    ta3d = scratch->ta3d_jobs;
    chain_ta_end(e);
    CHECK(e->mk.sw_irqs == sw && scratch->ta3d_jobs == ta3d + 1U && e->ta_job == j1);
    /* 3D(j1) ends: the MK starts j2's Phase 1 (directory, DPM, HOST_ENABLE, the TA
     * program, USE_INV before the TA kick) and raises one SW_EVENT; the host
     * completes j1 and installs j2, BANK0 never idle. Own USE0 slot masked. */
    REG(REG_USE0_DM_SLOT) = 0xaaaaaaabU;
    kick = &j2->ta[j2->ta_count - 1U];
    n = mmio_n;
    mk_mock_r3d_event(e, 0x400010U);
    REG(REG_USE0_DM_SLOT) = USE_DM_SLOTS_IDLE;
    u = find_write((int)n, REG_USE_CACHE, 1U);
    k = last_write_to(n, kick->offset);
    CHECK(scratch->chain_started == 1U && scratch->chain_q_head == 1U &&
          scratch->r3d_done_seq == 1U && e->mk.sw_irqs == sw + 1U &&
          scratch->chain_result[1] ==
              (POULSBACK_MK_CHAIN_FLAGS(1U, 0U) | (scratch->chain_run_flags & 0x3000U) |
               POULSBACK_MK_CHAIN_STARTED));
    CHECK(find_write((int)n, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) >= 0 &&
          find_write((int)n, REG_DPM_CONTEXT_ID, j2->chain_dpm_id) >= 0 &&
          find_write((int)n, REG_HOST_ENABLE, ENGINE_HOST_ENABLE_MK & ~EV_TA_FINISHED) >= 0 &&
          u >= 0 && k > u && writes_to(n, REG_USE_CACHE) == 1U);
    CHECK(dma_fence_is_signaled(j1->done) && !j1->done->error && e->ta_job == j2 &&
          e->mk.ta3d_active && !j2->chain_id && e->wait3d[0] == j3 && e->wait3d[1] == j4 &&
          e->mk.r3d_seen_seq == 1U && find_write((int)n, REG_BIF_BANK0, ENGINE_BANK0_IDLE) < 0 &&
          REG(REG_BIF_BANK0) != ENGINE_BANK0_IDLE);
    /* j2 installed: start_work arms j4 behind j3. */
    CHECK(engine_sched_done(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(j4->chain_id == 3U && j4->chain_wait == 3U && e->mk.chain_armed == 3U);
    chain_drain(e, 3);
    CHECK(scratch->chain_started == 3U && !scratch->chain_decl_busy && !scratch->chain_decl_state &&
          !scratch->chain_decl_cancel && !scratch->chain_dropped && !scratch->act_abort &&
          e->mk.chain_retired == 3U && e->mk.act_canceled == 0U);
    CHECK(strstr(chain_mk_show(e), " chain_started 3 chain_late 0 chain_decl_busy 0 ") &&
          strstr(engine_seq.buf, " chain_armed 3 chain_cancels 0 ") &&
          strstr(engine_seq.buf, " chain_no_oom 0 ") &&
          strstr(engine_seq.buf, " chain_fence_late 0 chain_fence_late_max 0\n") &&
          strstr(engine_seq.buf, " chain_irq_skipped 0 "));
    /* The transition records: j1 starts from the ring, the others at a
     * completion after their arm (the r3d_done_seq each waits for); each TA
     * end is the MK's and every job's raster ends once. */
    CHECK(transitions_of(first, POULSBACK_TRANSITION_TA_START, serials[0],
                         POULSBACK_TRANSITION_MK) == 1);
    for (unsigned i = 1; i < 4; i++)
        CHECK(transitions_of(first, POULSBACK_TRANSITION_CHAIN_ARM, serials[i], i) == 1 &&
              transition_at(first, POULSBACK_TRANSITION_CHAIN_ARM, serials[i]) <
                  transition_at(first, POULSBACK_TRANSITION_TA_START, serials[i]) &&
              transitions_of(first, POULSBACK_TRANSITION_TA_START, serials[i], ~0U) == 1 &&
              transitions_of(first, POULSBACK_TRANSITION_TA_START, serials[i],
                             POULSBACK_TRANSITION_MK_CHAIN) == 1);
    for (unsigned i = 0; i < 4; i++)
        CHECK(transitions_of(first, POULSBACK_TRANSITION_TA_END, serials[i], ~0U) == 1 &&
              transitions_of(first, POULSBACK_TRANSITION_TA_END, serials[i],
                             POULSBACK_TRANSITION_HOST) == 0 &&
              transitions_of(first, POULSBACK_TRANSITION_RASTER_END, serials[i], 0) == 1 &&
              transition_at(first, POULSBACK_TRANSITION_TA_END, serials[i]) <
                  transition_at(first, POULSBACK_TRANSITION_RASTER_END, serials[i]));
    CHECK(transitions_of(first, POULSBACK_TRANSITION_RASTER_START, ~0U, ~0U) == 0);
    sgx535_engine_active = false;
    /* Idle again: the power-down goes ahead. */
    mod_delayed_work(system_percpu_wq, &e->power_work, 0);
    CHECK(engine_fire(&e->power_work));
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* Each refusal counts its reason; the job then starts as before. */
static void test_mk_chain_refusals(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = chain_boot();
    struct file_parts f, g;
    struct poulsback_job *j1, *j2;
    u32 no[POULSBACK_MK_CHAIN_NO_REASONS];

    if (!e) {
        chain_end();
        return;
    }
    open_file(e, &f);
    open_file(e, &g);
    for (int why = 0; why <= (int)POULSBACK_MK_CHAIN_NO_FULL; why++) {
        struct poulsback_scene *other = NULL;
        struct poulsback_job *c = NULL;
        memcpy(no, e->mk.chain_no, sizeof(no));
        j1 = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == j1);
        if (why == POULSBACK_MK_CHAIN_NO_SPLIT)
            j1->ta_split = true;
        if (why == POULSBACK_MK_CHAIN_NO_QUERY)
            j1->query_mask = 1U;
        if (why == POULSBACK_MK_CHAIN_NO_OOM)
            j1->oom_resumed = true;
        if (why == POULSBACK_MK_CHAIN_NO_FULL)
            e->mk.act_submitted += 3U;
        if (why == POULSBACK_MK_CHAIN_NO_VM) {
            j2 = job3d(&g, 1);
        } else if (why == POULSBACK_MK_CHAIN_NO_ROOT) {
            other = poulsback_scene_create(f.vm, e->gpu->programs);
            CHECK(!IS_ERR(other));
            kref_put(&f.scene->ref, NULL);
            j2 = job3d(&f, 1);
            kref_put(&j2->scene->ref, NULL);
            kref_get(&other->ref);
            j2->scene = other;
            kref_get(&f.scene->ref);
        } else {
            j2 = job3d(&f, 1);
        }
        if (why == POULSBACK_MK_CHAIN_NO_DEP)
            j2->chain_dep = true;
        if (why == POULSBACK_MK_CHAIN_NO_2D) {
            c = release_watch = job2d(&f, 16, 2);
            release_watch_signaled = false;
            CHECK(engine_sched_run(&e->sched2d) == 1 && (e->job2d == c || e->wait2d[0] == c));
        }
        CHECK(engine_sched_run(&e->sched) == 1);
        if (why == POULSBACK_MK_CHAIN_NO_FULL)
            e->mk.act_submitted -= 3U;
        CHECK(!j2->chain_id && e->wait3d[0] == j2 && e->mk.chain_no[why] == no[why] + 1U);
        for (int o = 0; o < (int)POULSBACK_MK_CHAIN_NO_REASONS; o++)
            CHECK(o == why || e->mk.chain_no[o] == no[o]);
        j1->ta_split = false;
        j1->query_mask = 0U;
        j1->oom_resumed = false;
        chain_drain(e, 2);
        CHECK(why != POULSBACK_MK_CHAIN_NO_2D || (!release_watch && release_watch_signaled));
        if (other)
            poulsback_scene_put_context(other);
    }
    CHECK(e->mk.chain_armed == 0U &&
          !((struct poulsback_mk_scratch_page *)page_address(e->mk.pages[6]))->chain_started);
    close_file(&g);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* The MK declines (USSE busy, its state): the candidate and the entries behind
 * it are dropped, their slots free again, and the jobs start as before. */
static void test_mk_chain_declines(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3;
    struct file_parts f;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    for (int state = 0; state < 2; state++) {
        u32 canceled = e->mk.act_canceled, dropped = scratch->chain_dropped;
        u32 started = scratch->chain_started, armed;
        chain_pair(e, &f, &j1, &j2);
        j3 = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1 && j3->chain_id);
        chain_ta_end(e);
        if (state)
            scratch->twod_active = 1U;
        else
            REG(REG_USE1_DM_SLOT) = 0xaaaaaaabU;
        mk_mock_r3d_event(e, 0x400010U);
        scratch->twod_active = 0U;
        REG(REG_USE1_DM_SLOT) = USE_DM_SLOTS_IDLE;
        CHECK(scratch->chain_decl_state == (u32)state && scratch->chain_decl_busy == 1U &&
              scratch->chain_dropped == dropped + 2U && scratch->chain_started == started &&
              scratch->chain_q_head == scratch->chain_q_tail);
        /* j1 done, j2 starts as before (its TA by start_work's EXEC_TA3D), which
         * then arms j3 behind it. */
        CHECK(dma_fence_is_signaled(j1->done) && !j2->chain_id && !j3->chain_id &&
              e->mk.act_canceled == canceled + 2U && e->mk.chain_retired == e->mk.chain_seq);
        armed = e->mk.chain_armed;
        CHECK(engine_run_work(e->wq) == 1 && e->ta_job == j2 && j3->chain_id &&
              e->mk.chain_armed == armed + 1U);
        chain_drain(e, 3);
        CHECK(scratch->chain_started == started + 1U);
    }
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* Out of memory in the TA before the chain (k) and in a chained TA (k + 1): the
 * entries behind are cancelled (generation), dropped by the MK at its ring
 * pass or its completion, and the jobs start as before. */
static void test_mk_chain_oom(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3;
    struct file_parts f;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    ctrl = page_address(e->mk.pages[5]);
    open_file(e, &f);
    /* OOM on k: j2's entry in the FIFO, j3's command not yet run by the MK. */
    chain_pair(e, &f, &j1, &j2);
    mk_mock_stall = true;
    j3 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && j3->chain_id == 2U && scratch->chain_q_tail == 1U);
    CHECK(engine_interrupt(EV_OOM_MT, 0));
    CHECK(!j2->chain_id && !j3->chain_id && e->mk.chain_cancels == 1U && ctrl->chain_gen == 1U &&
          !e->mk.ta3d_active && j1->ta_oom);
    mk_mock_stall = false;
    mk_mock_kick();
    CHECK(scratch->chain_decl_cancel == 1U && scratch->chain_q_tail == 1U &&
          (scratch->chain_result[2] & POULSBACK_MK_CHAIN_DROPPED));
    CHECK(engine_run_work(e->wq) == 1); /* oom_work: reserve, resume */
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    CHECK(engine_interrupt(EV_TA_FINISHED, 0));
    engine_run_work(NULL);
    /* j1's raster ends: the MK drops j2's cancelled entry at its completion. */
    mk_mock_r3d_event(e, 0x400010U);
    CHECK(dma_fence_is_signaled(j1->done) && scratch->chain_decl_cancel == 2U &&
          !scratch->chain_started && scratch->chain_q_head == scratch->chain_q_tail &&
          e->mk.chain_retired == e->mk.chain_seq && e->mk.act_canceled >= 2U);
    chain_drain(e, 3);
    /* j1 resumed into the reserve, so j2's TA waits for j1's raster and starts
     * alone with ZLS back at the base; j3 then chains behind it in the drain. */
    CHECK(scratch->chain_started == 1U && !e->zls_raised);
    /* OOM on k + 1: j2 chained and running its TA, j3 armed behind it. */
    chain_pair(e, &f, &j1, &j2);
    j3 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && j3->chain_id);
    chain_ta_end(e);
    mk_mock_r3d_event(e, 0x400010U);
    CHECK(e->ta_job == j2 && dma_fence_is_signaled(j1->done) && scratch->chain_started == 2U);
    engine_run_work(NULL);
    CHECK(engine_interrupt(EV_OOM_MT, 0));
    CHECK(j2->ta_oom && !j3->chain_id && e->mk.chain_cancels == 2U && !e->mk.ta3d_active);
    CHECK(engine_run_work(e->wq) == 1);
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    CHECK(engine_interrupt(EV_TA_FINISHED, 0));
    engine_run_work(NULL);
    mk_mock_r3d_event(e, 0x400010U);
    CHECK(dma_fence_is_signaled(j2->done) && !j2->done->error && scratch->chain_started == 2U &&
          scratch->chain_q_head == scratch->chain_q_tail);
    chain_drain(e, 3);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* The completion comes before the MK has run the command (undecided): start_work
 * waits for its decision, a late start (the MK decides at once); none within
 * 200 ms is HOLD. */
static void test_mk_chain_late(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3;
    struct file_parts f;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    /* 0 the late start, 1 its SW_EVENT lost and an OOM of its TA, 2 a fatal event
     * instead, 3 the late command declined, 4 no decision (HOLD). */
    for (int mode = 0; mode < 5; mode++) {
        u32 sw, late = scratch->chain_late, started = scratch->chain_started;
        u32 gpu = e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU];
        j1 = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1);
        if (e->start_ta == j1)
            CHECK(engine_run_work(e->wq) == 1);
        CHECK(e->ta_job == j1);
        mk_mock_stall = true;
        j2 = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1 && j2->chain_id && e->mk.chain_armed);
        chain_ta_end(e);
        mk_mock_r3d_event(e, 0x400010U);
        CHECK(dma_fence_is_signaled(j1->done) && e->start_ta == j2 && j2->chain_id && !e->ta_job &&
              scratch->r3d_done_seq == e->mk.r3d_seen_seq);
        /* The MK may start j2's TA at any time now, so an unmap of its space pulses
         * INVALDC once (8, then 0) although j2 sits in no slot the host started. */
        {
            unsigned from = mmio_n;
            CHECK(poulsback_engine_vm_unmapped(f.vm) == 0 && writes_to(from, REG_BIF_CTRL) == 2U &&
                  e->state == ENGINE_READY);
        }
        /* A job arriving now finds no single job on the GPU: counted. */
        j3 = job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1 && !j3->chain_id &&
              e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU] == gpu + 1U);
        if (mode == 4) {
            unsigned held = e->held;
            CHECK(engine_run_work(e->wq) == 1);
            CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && e->held == held + 2U &&
                  j2->held && j2->done->error == -EIO);
            mk_mock_stall = false;
            done_both(e);
            close_file(&f);
            reboot(e);
            chain_end();
            (void)pages;
            (void)heap;
            return;
        }
        mk_mock_stall = false;
        mk_mock_kick_quiet = mode == 1 || mode == 2;
        if (mode == 3)
            REG(REG_USE1_DM_SLOT) = 0xaaaaaaabU;
        sw = e->mk.sw_irqs;
        mk_mock_kick();
        mk_mock_kick_quiet = false;
        REG(REG_USE1_DM_SLOT) = USE_DM_SLOTS_IDLE;
        if (mode == 3) {
            /* Dropped: the interrupt clears its id; start_work starts it as before. */
            CHECK(scratch->chain_started == started && scratch->chain_late == late &&
                  e->mk.sw_irqs == sw + 1U && e->start_ta == j2 && !j2->chain_id);
            /* No longer chained: the host starts it and routes then, so no pulse now. */
            {
                unsigned from = mmio_n;
                CHECK(poulsback_engine_vm_unmapped(f.vm) == 0 &&
                      writes_to(from, REG_BIF_CTRL) == 0);
            }
            CHECK(engine_run_work(e->wq) == 1 && e->ta_job == j2);
            chain_drain(e, 3);
            continue;
        }
        CHECK(scratch->chain_late == late + 1U && scratch->chain_started == started + 1U &&
              scratch->r3d_done_seq == e->mk.r3d_seen_seq);
        if (mode == 2) {
            /* The TA's fatal event before start_work: the job is the TA job, held. */
            unsigned held = e->held;
            REG(REG_EVENT_STATUS) |= EV_TA_DPM_FAULT;
            CHECK(engine_interrupt(EV_TA_DPM_FAULT, 0));
            CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && j2->held &&
                  e->held == held + 2U);
            done_both(e);
            close_file(&f);
            reboot(e);
            e = chain_boot();
            if (!e) {
                chain_end();
                return;
            }
            scratch = page_address(e->mk.pages[6]);
            open_file(e, &f);
            continue;
        }
        if (mode == 1) {
            /* Its SW_EVENT lost, its TA runs out of memory before start_work: the
             * interrupt settles it first, the OOM is its. */
            CHECK(e->mk.sw_irqs == sw && e->start_ta == j2);
            REG(REG_EVENT_STATUS) |= EV_OOM_MT;
            CHECK(engine_interrupt(EV_OOM_MT, 0));
            REG(REG_EVENT_STATUS) &= ~EV_OOM_MT;
            CHECK(e->state == ENGINE_READY && !e->start_ta && e->ta_job == j2 && j2->ta_oom &&
                  !e->mk.ta3d_active);
            engine_run_work(NULL); /* oom_work: reserve, resume */
            REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
            CHECK(engine_interrupt(EV_TA_FINISHED, 0));
            engine_run_work(NULL);
            mk_mock_r3d_event(e, 0x400010U);
            CHECK(dma_fence_is_signaled(j2->done) && !j2->done->error);
            chain_drain(e, 3);
            continue;
        }
        /* The interrupt settled it: the TA job before start_work, which arms j3. */
        CHECK(e->mk.sw_irqs == sw + 1U && !e->start_ta && e->ta_job == j2 && e->mk.ta3d_active &&
              !j2->chain_id);
        CHECK(engine_run_work(e->wq) == 1 && j3->chain_id);
        chain_drain(e, 3);
    }
}

/* start_work takes the undecided chained j2 (its slot kept) and waits.
 * Before the wait's first check the interrupt settles j2 (a late start: the TA
 * job, start_ta cleared); from then on j2 may complete and be freed, so a
 * stand-in reuses its chain id for an undecided one. The wait ends on the id
 * start_work captured and on the slot, never on j2's fields: no timeout, no HOLD. */
static struct poulsback_job *late_job;
static u32 late_id;
static void late_settle_and_reuse(void)
{
    mk_mock_stall = false;
    mk_mock_kick();
    late_id = late_job->chain_id;
    late_job->chain_id = 0x7fff1235U;
}
static void test_mk_chain_late_retired(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, timeouts;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2;
    struct file_parts f;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    j1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    if (e->start_ta == j1)
        CHECK(engine_run_work(e->wq) == 1);
    CHECK(e->ta_job == j1);
    mk_mock_stall = true;
    j2 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && j2->chain_id && e->mk.chain_armed);
    chain_ta_end(e);
    mk_mock_r3d_event(e, 0x400010U);
    CHECK(dma_fence_is_signaled(j1->done) && e->start_ta == j2 && j2->chain_id && !e->ta_job);
    late_job = j2;
    timeouts = mock_wait_timeouts;
    mock_wait_hook = late_settle_and_reuse;
    CHECK(engine_run_work(e->wq) >= 1 && !mock_wait_hook);
    j2->chain_id = late_id;
    CHECK(mock_wait_timeouts == timeouts && e->state == ENGINE_READY && !e->start_ta &&
          e->ta_job == j2 && !j2->chain_id && scratch->chain_started >= 1U);
    chain_drain(e, 2);
    CHECK(e->state == ENGINE_READY);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* Four undecided entries (the MK holds its commands): the next arm is refused. */
static void test_mk_chain_full(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3;
    struct file_parts f;
    u32 full, canceled;
    unsigned long irq;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    j1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == j1);
    mk_mock_stall = true;
    j2 = job3d(&f, 1);
    j3 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 2 && j2->chain_id == 1U && j3->chain_id == 2U);
    /* j1's hand-off frees its action slot: four for the chain. */
    chain_ta_end(e);
    irq = sgx535_engine_irq_lock();
    engine_chain_cancel_locked(e);
    sgx535_engine_irq_unlock(irq);
    engine_chain_arm(e);
    CHECK(j2->chain_id == 3U && j3->chain_id == 4U && poulsback_mk_chain_full(&e->mk));
    full = e->mk.chain_no[POULSBACK_MK_CHAIN_NO_FULL];
    irq = sgx535_engine_irq_lock();
    engine_chain_cancel_locked(e);
    sgx535_engine_irq_unlock(irq);
    engine_chain_arm(e);
    CHECK(!j2->chain_id && e->mk.chain_no[POULSBACK_MK_CHAIN_NO_FULL] == full + 1U &&
          e->mk.chain_cancels == 2U);
    /* The MK drops all four (cancelled generations); their slots free again. */
    canceled = e->mk.act_canceled;
    mk_mock_stall = false;
    mk_mock_kick();
    CHECK(scratch->chain_decl_cancel == 4U && !scratch->chain_started);
    irq = sgx535_engine_irq_lock();
    poulsback_mk_chain_retire_locked(&e->mk);
    sgx535_engine_irq_unlock(irq);
    CHECK(e->mk.chain_retired == 4U && e->mk.act_canceled == canceled + 4U);
    chain_drain(e, 3);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* A chained job's abort (r22 = 5) and a timeout wedge with the chain armed hold
 * the armed and chained jobs; a lost SW_EVENT is completed by the timeout's
 * completion loop. */
static void test_mk_chain_hold(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2;
    struct file_parts f;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    /* The SW_EVENT of a chained start is lost: the timeout completes j1, installs j2. */
    chain_pair(e, &f, &j1, &j2);
    chain_ta_end(e);
    mk_mock_r3d_quiet = true;
    mk_mock_r3d_event(e, 0x400010U);
    mk_mock_r3d_quiet = false;
    CHECK(scratch->chain_started == 1U && !dma_fence_is_signaled(j1->done) && e->ta_job == j1);
    CHECK(engine_sched_timeout(&e->sched) == &j1->base && e->state == ENGINE_READY &&
          dma_fence_is_signaled(j1->done) && !j1->done->error && e->ta_job == j2 &&
          e->mk.ta3d_active);
    chain_drain(e, 2);
    close_file(&f);
    unload_clean(pages, heap);

    /* An abort in the chained Phase 1. */
    e = chain_boot();
    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    chain_ta_end(e);
    mk_mock_r3d_quiet = true;
    mk_mock_r3d_event(e, 0x400010U);
    mk_mock_r3d_quiet = false;
    scratch->act_abort = 0xdead0001U;
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    CHECK(engine_interrupt(EV_SW_EVENT, 0));
    CHECK(e->state == ENGINE_WEDGED && j1->held && j2->held && !e->mk.ready);
    done_both(e);
    close_file(&f);
    reboot(e);

    /* A timeout with j2 armed: both held. */
    e = chain_boot();
    if (!e) {
        chain_end();
        return;
    }
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    CHECK(engine_sched_timeout(&e->sched) == &j1->base);
    CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && j1->held && j2->held &&
          e->held == 2U && e->mk.chain_cancels == 1U);
    done_both(e);
    close_file(&f);
    reboot(e);
    chain_end();
}

/* j1's completion, where the MK started chained j2 but the overlap
 * admits no TA (a 2D job runs, forced here): chain settlement wedges inside the
 * completion's IRQ-lock section, and the completion writes no BANK0 or BIF_CTRL
 * (INVALDC) after it. The first wedge's chain cancellation is the only
 * one; a later loss report leaves chain_gen and the cancel count unchanged. */
static void test_mk_chain_not_admitted(void)
{
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2;
    struct file_parts f;
    unsigned from;
    u32 cancels, gen;

    if (!e) {
        chain_end();
        return;
    }
    ctrl = page_address(e->mk.pages[5]);
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    chain_ta_end(e);
    /* the host sees j1's hand-off: j1 rasters */
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    CHECK(engine_interrupt(EV_SW_EVENT, 0));
    CHECK(e->raster_job == j1 && e->wait3d[0] == j2 && j2->chain_id && e->state == ENGINE_READY);
    /* The MK starts j2 at j1's raster end; then the host sees the completion. */
    mk_mock_r3d_quiet = true;
    mk_mock_r3d_event(e, 0x400010U);
    mk_mock_r3d_quiet = false;
    e->ov.run2d = true;
    from = mmio_n;
    cancels = e->mk.chain_cancels;
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    CHECK(engine_interrupt(EV_SW_EVENT, 0));
    CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && j2->held);
    CHECK(writes_to(from, REG_BIF_BANK0) == 0 && writes_to(from, REG_BIF_CTRL) == 0);
    CHECK(e->mk.chain_cancels == cancels + 1U);
    gen = ctrl->chain_gen;
    engine_wedge(e, POULSBACK_ERRSITE(-ETIMEDOUT));
    CHECK(e->mk.chain_cancels == cancels + 1U && ctrl->chain_gen == gen && e->error == -EIO);
    e->ov.run2d = false;
    done_both(e);
    close_file(&f);
    reboot(e);
    chain_end();
}

/* A 2D job arriving with the chain armed waits (wait2d) until no job is armed;
 * one waiting refuses the next arm. */
static void test_mk_chain_2d(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *j2, *j3, *c, *z;
    struct file_parts f;
    u32 twod;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    twod = scratch->twod_jobs;
    c = job2d(&f, 16, 2);
    CHECK(engine_sched_run(&e->sched2d) == 1 && e->wait2d[0] == c && !e->job2d &&
          scratch->twod_jobs == twod);
    /* A job clipped away behind it (a free credit: run_job comes while c
     * waits) signals only after c, in its fence context's order. */
    z = job2d(&f, 0, 0);
    CHECK(engine_sched_run(&e->sched2d) == 1 && !dma_fence_is_signaled(z->done) &&
          e->wait2d[0] == c && !e->wait2d[1]);
    j3 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && !j3->chain_id &&
          e->mk.chain_no[POULSBACK_MK_CHAIN_NO_2D] == 1U);
    chain_ta_end(e);
    mk_mock_r3d_event(e, 0x400010U);
    engine_run_work(NULL);
    CHECK(e->ta_job == j2 && !j2->chain_id && scratch->chain_started == 1U);
    /* The 2D job waits for j2's hand-off: its doorbell is asked for at install,
     * so TA(j2)'s end raises SW_EVENT and the 2D job starts beside the raster. */
    {
        const struct poulsback_mk_ctrl_page *ctrl = page_address(e->mk.pages[5]);
        u32 sw = e->mk.sw_irqs;
        CHECK(e->wait2d[0] == c && ctrl->ta_notify_seq == e->mk.ta3d_expect);
        chain_ta_end(e);
        engine_run_work(NULL);
        CHECK(e->mk.sw_irqs == sw + 1U && e->raster_job == j2 && !e->wait2d[0] &&
              (e->job2d == c || dma_fence_is_signaled(c->done)));
    }
    for (int i = 0; i < 6 && !dma_fence_is_signaled(c->done); i++) {
        engine_run_work(NULL);
        if (scratch->twod_active) {
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
        } else if (chain_mk_ta_running(e)) {
            raise(EV_TA_FINISHED);
        } else if (e->raster_job || e->ta_job) {
            raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        }
    }
    CHECK(dma_fence_is_signaled(c->done) && !c->done->error && dma_fence_is_signaled(z->done) &&
          !z->done->error && engine_sched_done(&e->sched2d) == 2);
    chain_drain(e, 3);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* A HOLD seen on the Dell and the Q550: a 2D job the overlap
 * started beside raster k (run_job popped it, ARRIVE2D gave it the 2D slot)
 * is in no engine slot until engine_start2d sets job2d. A 3D job's run_job in
 * that window armed it behind k; the MK, with no 2D job yet, started it at
 * k's completion, where the overlap admits no TA beside the 2D job (a wedge
 * on the Dell; BANK0.TA at the 2D directory under the chained TA, a BIF fault
 * with no job, on the Q550). The arm must see the overlap's 2D state. */
static struct poulsback_engine *chain_window_e;
static struct file_parts *chain_window_f;
static struct poulsback_job *chain_window_j2;
static void chain_window_3d_thread(void)
{
    chain_window_j2 = job3d(chain_window_f, 1);
    CHECK(engine_sched_run(&chain_window_e->sched) == 1);
    /* k's raster ends before the 2D job reaches the MK */
    mk_mock_r3d_event(chain_window_e, 0x400010U);
}

static void test_mk_chain_2d_window(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *c;
    struct file_parts f;
    u32 no2d, started;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    j1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == j1);
    chain_ta_end(e); /* j1's raster runs */
    no2d = e->mk.chain_no[POULSBACK_MK_CHAIN_NO_2D];
    started = scratch->chain_started;
    chain_window_e = e;
    chain_window_f = &f;
    resume_timeout_hook = chain_window_3d_thread;
    c = job2d(&f, 16, 2);
    CHECK(engine_sched_run(&e->sched2d) == 1);
    resume_timeout_hook = NULL;
    CHECK(e->state == ENGINE_READY && !chain_window_j2->chain_id &&
          e->mk.chain_no[POULSBACK_MK_CHAIN_NO_2D] == no2d + 1U &&
          scratch->chain_started == started && dma_fence_is_signaled(j1->done));
    for (int i = 0; i < 6 && !dma_fence_is_signaled(c->done); i++) {
        engine_run_work(NULL);
        if (scratch->twod_active) {
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
        }
    }
    CHECK(dma_fence_is_signaled(c->done) && engine_sched_done(&e->sched2d) == 1);
    chain_drain(e, 2);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* A TA start_work took (start_ta cleared, ov.ta
 * set) is in no slot while engine_start_ta clears its root, until it sets
 * ta_job. A 3D job's run_job in that gap saw raster k as the only job and
 * armed behind it; the MK then started that TA beside the starting one. The
 * arm reads the overlap: two passes on the GPU, no chain (NO_GPU). The hook
 * is the root page flush of engine_clear_root, inside the gap. */
static struct poulsback_job *chain_gap_ta;
static void chain_gap_3d_thread(void *address)
{
    if (!chain_gap_ta || address != page_address(chain_gap_ta->scene->pages[0]))
        return;
    chain_gap_ta = NULL;
    chain_window_j2 = job3d(chain_window_f, 1);
    CHECK(engine_sched_run(&chain_window_e->sched) == 1 && !chain_window_j2->chain_id);
    mk_mock_r3d_event(chain_window_e, 0x400010U);
}

static void test_mk_chain_ta_gap(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_scene *other;
    struct poulsback_job *j1, *j2;
    struct file_parts f;
    u32 gpu, started;

    if (!e) {
        chain_end();
        return;
    }
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    j1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == j1);
    /* j2 on a scene of unknown root: refused (root), its TA the host's */
    other = poulsback_scene_create(f.vm, e->gpu->programs);
    CHECK(!IS_ERR(other));
    kref_put(&f.scene->ref, NULL);
    j2 = job3d(&f, 1);
    kref_put(&j2->scene->ref, NULL);
    kref_get(&other->ref);
    j2->scene = other;
    kref_get(&f.scene->ref);
    CHECK(engine_sched_run(&e->sched) == 1 && !j2->chain_id && e->wait3d[0] == j2);
    chain_ta_end(e); /* j1's raster runs, j2's TA is start_ta */
    CHECK(e->start_ta == j2 && j2->clear_count);
    gpu = e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU];
    started = scratch->chain_started;
    chain_window_e = e;
    chain_window_f = &f;
    chain_window_j2 = NULL;
    chain_gap_ta = j2;
    mock_flush_hook = chain_gap_3d_thread;
    engine_run_work(NULL);
    mock_flush_hook = NULL;
    /* j3 armed later, behind j2's own TA */
    CHECK(!chain_gap_ta && chain_window_j2 && e->state == ENGINE_READY &&
          e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU] == gpu + 1U &&
          scratch->chain_started == started && dma_fence_is_signaled(j1->done) && e->ta_job == j2);
    chain_drain(e, 3);
    close_file(&f);
    poulsback_scene_put_context(other);
    unload_clean(pages, heap);
    chain_end();
}

/* engine_mk_arm_ta3d_locked names the MK TA X
 * (ta_job, ta3d_active) and drops the lock before EXEC_TA3D is in the ring. A
 * 3D arm there went behind X; with that arm taking the last action slot, X's
 * enqueue failed (-EBUSY) and X ran as a host TA, whose completion the MK
 * never counts, so the armed job waited for it (settle -ETIMEDOUT). The arm
 * waits for ta3d_kicked; an abort cancels the chain. The hook runs just
 * before X's enqueue takes the MK lock. */
static struct poulsback_job *chain_busy_x;
static u32 chain_busy_fill;
static void chain_busy_fill_slots(struct poulsback_engine *e)
{
    const struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    u32 done = scratch->ta3d_jobs + e->mk.act_canceled;
    while (!poulsback_mk_buf_full(e->mk.act_submitted + 1U, done)) {
        e->mk.act_submitted++;
        chain_busy_fill++;
    }
}

static void chain_busy_unfill(struct poulsback_engine *e)
{
    e->mk.act_canceled += chain_busy_fill;
    chain_busy_fill = 0;
}

static bool chain_in_enqueue_window(const struct poulsback_engine *e, const struct mutex *m)
{
    return m == &e->mk.lock && !mock_in_irq && e->ta_job && e->mk.ta3d_active &&
           !READ_ONCE(e->mk.ta3d_kicked) && !e->raster_job;
}

static void chain_busy_3d_thread(struct mutex *m)
{
    struct poulsback_engine *e = chain_window_e;
    if (!chain_busy_x || e->ta_job != chain_busy_x || !chain_in_enqueue_window(e, m))
        return;
    chain_busy_x = NULL;
    chain_busy_fill_slots(e); /* one action slot left */
    chain_window_j2 = job3d(chain_window_f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && !chain_window_j2->chain_id);
}

static void test_mk_chain_enqueue_busy(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *x;
    struct file_parts f;
    u32 gpu;

    if (!e) {
        chain_end();
        return;
    }
    open_file(e, &f);
    chain_window_e = e;
    chain_window_f = &f;
    chain_window_j2 = NULL;
    gpu = e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU];
    x = chain_busy_x = job3d(&f, 1);
    mock_mutex_hook = chain_busy_3d_thread;
    CHECK(engine_sched_run(&e->sched) == 1);
    mock_mutex_hook = NULL;
    chain_busy_unfill(e);
    CHECK(!chain_busy_x && chain_window_j2 && e->state == ENGINE_READY && e->ta_job == x &&
          e->mk.ta3d_active && e->mk.chain_no[POULSBACK_MK_CHAIN_NO_GPU] == gpu + 1U);
    chain_drain(e, 2);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

/* Every order of seven steps over a small queue: raster k (its TA done), then
 * A k+1 arrives (and is armed), B a 2D job arrives (ARRIVE2D, start2d), C a
 * third 3D job arrives, D the 3D pass on the GPU completes, E the TA on the GPU
 * hands off (TA_FINISHED), W twice the workers run (start_work's
 * engine_start_ta, twod_work's start2d, raster_work): 2520 orders. Each runs
 * with no gap step, or with the next one or two steps that are not W pulled
 * into start2d's gap (ov.run2d, no job2d) or engine_start_ta's gap (ov.ta, no
 * ta_job or start_ta; its root clear) or an MK TA's enqueue window (named,
 * EXEC_TA3D not yet in the ring; one action slot left, so an arm there makes
 * the enqueue fail), and with k+1 or the third job on a scene of unknown root
 * (a host TA, so the start_ta gap occurs): 14 runs each. Checked: mk_mock_chain_invariant
 * at every chained start, and between steps the engine READY, the overlap
 * matching the slots (ov.ta = a TA job or start_ta, ov.raster = a raster or
 * start_raster) and no TA beside a 2D job; at the end every fence signalled.
 * Not checked: inside a gap (the slots lag the overlap there by design) and
 * the steps that do nothing in their state (D or E with no such pass). */
enum { SWEEP_STEPS = 7, SWEEP_W = 5 };
static struct {
    struct poulsback_engine *e;
    struct file_parts *f;
    struct poulsback_scene *other;
    struct poulsback_job *j3d[3];
    int order[SWEEP_STEPS], pos, gap, other_on;
    unsigned orders, gaps;
} sweep;

static struct poulsback_job *sweep_job(int which)
{
    struct poulsback_job *j = job3d(sweep.f, 1);
    if (which == sweep.other_on) {
        kref_put(&j->scene->ref, NULL);
        kref_get(&sweep.other->ref);
        j->scene = sweep.other;
    }
    return j;
}

static bool sweep_3d_on_gpu(void)
{
    struct poulsback_engine *e = sweep.e;
    const struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    return e->raster_job || (e->ta_job && e->mk.ta3d_active && !scratch->ta_pending_count);
}

static void sweep_step(int a)
{
    struct poulsback_engine *e = sweep.e;
    switch (a) {
    case 0:
    case 2:
        sweep.j3d[a ? 2 : 1] = sweep_job(a ? 2 : 1);
        (void)engine_sched_run(&e->sched);
        break;
    case 1:
        release_watch = job2d(sweep.f, 16, 2);
        (void)engine_sched_run(&e->sched2d);
        break;
    case 3:
        if (sweep_3d_on_gpu())
            raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        break;
    case 4:
        if (chain_mk_ta_running(e))
            raise(EV_TA_FINISHED);
        break;
    default:
        engine_run_work(NULL);
        break;
    }
}

/* The next one or two steps that are not W (gap modes 1, 2, 5: one; 3, 4, 6:
 * two), taken out of the order, run inside a gap. */
static void sweep_pull(void)
{
    int n = sweep.gap == 3 || sweep.gap == 4 || sweep.gap == 6 ? 2 : 1;
    for (int i = sweep.pos; i < SWEEP_STEPS && n; i++) {
        int a = sweep.order[i];
        if (a == SWEEP_W || a < 0)
            continue;
        sweep.order[i] = -1;
        sweep.gaps++;
        n--;
        sweep_step(a);
    }
}

static void sweep_gap2d(void)
{
    if (sweep.e->ov.run2d && !sweep.e->job2d)
        sweep_pull();
    else
        resume_timeout_hook = sweep_gap2d;
}

static void sweep_gap_ta(void *address)
{
    struct poulsback_engine *e = sweep.e;
    (void)address;
    if (mock_in_irq || !e->ov.ta || e->ta_job || e->start_ta)
        return;
    mock_flush_hook = NULL;
    sweep_pull();
}

static void sweep_gap_enqueue(struct mutex *m)
{
    if (!chain_in_enqueue_window(sweep.e, m))
        return;
    mock_mutex_hook = NULL;
    chain_busy_fill_slots(sweep.e);
    sweep_pull();
}

static void sweep_between(void)
{
    struct poulsback_engine *e = sweep.e;
    CHECK(e->state == ENGINE_READY && e->ov.ta == (e->ta_job || e->start_ta) &&
          e->ov.raster == (e->raster_job || e->start_raster) && !(e->ov.ta && e->ov.run2d) &&
          !(e->ta_job && e->job2d));
}

static void sweep_one(void)
{
    struct poulsback_engine *e = sweep.e;
    struct poulsback_job *k;
    unsigned done = 0;

    mmio_n = 0; /* the log holds one run */
    memset(sweep.j3d, 0, sizeof(sweep.j3d));
    release_watch_signaled = false;
    k = sweep.j3d[0] = job3d(sweep.f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == k);
    chain_ta_end(e); /* k's raster runs */
    resume_timeout_hook = sweep.gap == 1 || sweep.gap == 3 ? sweep_gap2d : NULL;
    mock_flush_hook = sweep.gap == 2 || sweep.gap == 4 ? sweep_gap_ta : NULL;
    mock_mutex_hook = sweep.gap >= 5 ? sweep_gap_enqueue : NULL;
    for (sweep.pos = 0; sweep.pos < SWEEP_STEPS; sweep.pos++) {
        int a = sweep.order[sweep.pos];
        if (a < 0)
            continue;
        sweep.order[sweep.pos] = -1;
        sweep_step(a);
        sweep_between();
        if (!mock_mutex_hook)
            chain_busy_unfill(e);
    }
    resume_timeout_hook = NULL;
    mock_flush_hook = NULL;
    mock_mutex_hook = NULL;
    chain_busy_unfill(e);
    for (int i = 0; i < 40 && e->state == ENGINE_READY && done < 3; i++) {
        (void)engine_sched_run(&e->sched);
        (void)engine_sched_run(&e->sched2d);
        engine_run_work(NULL);
        sweep_step(4);
        engine_run_work(NULL);
        sweep_step(3);
        engine_run_work(NULL);
        if (((struct poulsback_mk_scratch_page *)page_address(e->mk.pages[6]))->twod_active) {
            REG(REG_TWOD_BLIT_STATUS) =
                ((struct poulsback_mk_scratch_page *)page_address(e->mk.pages[6]))->twod_target;
            mk_mock_twod_complete_event(e);
            engine_run_work(NULL);
        }
        done += engine_sched_done(&e->sched);
        (void)engine_sched_done(&e->sched2d);
    }
    CHECK(done == 3 && e->state == ENGINE_READY && !release_watch && release_watch_signaled &&
          !e->ta_job && !e->raster_job && !e->wait3d[0] && !e->job2d &&
          !engine_chain_armed_locked(e));
}

static bool sweep_next_order(int *a)
{
    int i = SWEEP_STEPS - 2, j = SWEEP_STEPS - 1;
    while (i >= 0 && a[i] >= a[i + 1])
        i--;
    if (i < 0)
        return false;
    while (a[j] <= a[i])
        j--;
    int t = a[i];
    a[i] = a[j];
    a[j] = t;
    for (int l = i + 1, r = SWEEP_STEPS - 1; l < r; l++, r--) {
        t = a[l];
        a[l] = a[r];
        a[r] = t;
    }
    return true;
}

static void test_mk_chain_sweep(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = chain_boot();
    struct file_parts f;
    int base[SWEEP_STEPS] = {0, 1, 2, 3, 4, SWEEP_W, SWEEP_W};

    if (!e) {
        chain_end();
        return;
    }
    open_file(e, &f);
    sweep.e = e;
    sweep.f = &f;
    sweep.other = poulsback_scene_create(f.vm, e->gpu->programs);
    CHECK(!IS_ERR(sweep.other));
    sweep.orders = sweep.gaps = 0;
    do {
        for (sweep.other_on = 1; sweep.other_on <= 2; sweep.other_on++)
            for (sweep.gap = 0; sweep.gap < 7 && e->state == ENGINE_READY; sweep.gap++) {
                memcpy(sweep.order, base, sizeof(base));
                sweep_one();
                sweep.orders++;
            }
    } while (e->state == ENGINE_READY && sweep_next_order(base));
    printf("chain sweep: %u runs (%u gap steps)\n", sweep.orders, sweep.gaps);
    CHECK(sweep.orders == 2520U * 14U);
    close_file(&f);
    poulsback_scene_put_context(sweep.other);
    unload_clean(pages, heap);
    chain_end();
}

/* chain_dep: an unsignalled fence of another context. */
static void test_mk_chain_dep(void)
{
    struct poulsback_job job = {0};
    struct dma_fence self_f = {0}, dep_f = {0};
    self_f.context = 10U;
    dep_f.context = 20U;
    poulsback_engine_prepare_push3d(&job, &self_f);
    CHECK(!job.chain_dep);
    job.base.dependencies.dep = &dep_f;
    poulsback_engine_prepare_push3d(&job, &self_f);
    CHECK(job.chain_dep);
    dep_f.context = self_f.context;
    poulsback_engine_prepare_push3d(&job, &self_f);
    CHECK(!job.chain_dep);
    dep_f.context = 20U;
    dma_fence_signal(&dep_f);
    poulsback_engine_prepare_push3d(&job, &self_f);
    CHECK(!job.chain_dep);
}

static void test_mk_failures(void)
{
    unsigned errs, pages, heap;
    struct poulsback_engine *e;

    mk = true;
    mk_mock_stall = false;

    /* A fault during the init at bring-up. */
    mk_kick_hook = mk_fault_at_init_kick;
    errs = gem_drm_errs;
    CHECK(boot() == NULL);
    e = engine;
    CHECK(e && e->state == ENGINE_WEDGED && e->error == -EFAULT && e->fault_stat == 4U &&
          e->fault_addr == 0x3f000000U && !e->mk.ready && gem_module.refs == 1 &&
          poulsback_vm_frozen());
    CHECK(find_write((int)mk_fault_from, POULSBACK_MK_REG_EVENT_PDS_ENABLE,
                     POULSBACK_MK_PDS_ENABLE_BASE) < 0);
    /* the fault note (two lines) and one loss line */
    CHECK(gem_drm_errs == errs + 3);
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO));
    reboot(NULL);

    /* A fault between engine_program's HOST_ENABLE_MK and the re-arm: no MK write at all. */
    mk_kick_hook = mk_mock_kick;
    hold_at_host_enable_mk = true;
    CHECK(boot() == NULL);
    e = engine;
    CHECK(e && e->state == ENGINE_WEDGED && e->error == -EFAULT && !e->mk.ready &&
          !hold_at_host_enable_mk);
    if (e) {
        unsigned from = host_enable_fault_at;
        CHECK(writes_to(from, REG_USE_CACHE) == 0 &&
              writes_to(from, POULSBACK_MK_REG_EVENT_KICK) == 0 &&
              writes_to(from, POULSBACK_MK_REG_EVENT_PDS_ENABLE) == 0 &&
              writes_to(from, POULSBACK_MK_REG_USE_CODE_BASE15) == 0);
    }
    reboot(NULL);

    /* A fault during the init at an island wake. */
    mk_kick_hook = mk_mock_kick;
    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    e = boot();
    CHECK(e && e->mk.ready);
    if (e) {
        struct file_parts f;
        struct poulsback_job *j;
        mod_delayed_work(system_percpu_wq, &e->power_work, 0);
        CHECK(engine_fire(&e->power_work) && e->off && !e->mk.ready);
        mk_kick_hook = mk_fault_at_init_kick;
        open_file(e, &f);
        j = job2d(&f, 16, 2);
        CHECK(engine_sched_run(&e->sched2d) == 1 && j->held);
        /* one pin, one held hardware fence */
        CHECK(e->state == ENGINE_WEDGED && e->error == -EFAULT && !e->mk.ready &&
              gem_module.refs == 2);
        CHECK(find_write((int)mk_fault_from, POULSBACK_MK_REG_EVENT_PDS_ENABLE,
                         POULSBACK_MK_PDS_ENABLE_BASE) < 0);
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;

    /* The init never answers at bring-up: HOLD with its timeout. */
    mk_kick_hook = mk_mock_kick;
    mk_mock_stall = true;
    CHECK(boot() == NULL);
    CHECK(engine && engine->state == ENGINE_WEDGED && engine->error == -ETIMEDOUT &&
          !engine->mk.ready && gem_module.refs == 1 &&
          find_write(0, POULSBACK_MK_REG_EVENT_PDS_ENABLE, POULSBACK_MK_PDS_ENABLE_BASE) < 0);
    reboot(NULL);
    mk_mock_stall = false;

    /* The MK's pages refused (first, a middle one, the last): a clean failure before
     * any claim or register access, no HOLD; the next claim brings the engine up. */
    pages = mock_pages_live;
    heap = heap_live;
    for (unsigned fail = 1; fail <= POULSBACK_MK_PAGES; fail += POULSBACK_MK_PAGES / 2U) {
        model_reset();
        mock_page_fail_in = fail;
        CHECK(poulsback_engine_get(dev) == ERR_PTR(-ENOMEM));
        mock_page_fail_in = 0;
        CHECK(!engine && mmio_n == 0 && mock_pages_live == pages && heap_live == heap &&
              gem_module.refs == 0 && !poulsback_vm_frozen() && !engine_irq_handler);
    }
    e = boot();
    CHECK(e && e->state == ENGINE_READY && e->mk.ready);
    if (e)
        unload_clean(pages, heap);

    /* MK quiescence before its pages go: a busy USSE slot refuses the idle power-down
     * (counted, retried later), an MK command not yet consumed refuses unload, which
     * then keeps the engine and every page and writes nothing. */
    pages = mock_pages_live;
    heap = heap_live;
    e = boot();
    CHECK(e && e->mk.ready);
    if (e) {
        engine_sgx_island = true;
        engine_sgx_power_hook = sgx_power;
        REG(REG_USE1_DM_SLOT) = 0xaaaaaaabU;
        mod_delayed_work(system_percpu_wq, &e->power_work, 0);
        CHECK(engine_fire(&e->power_work) && !e->off && e->power_refusals == 1 && e->mk.ready);
        REG(REG_USE1_DM_SLOT) = USE_DM_SLOTS_IDLE;
        engine_sgx_island = false;
        engine_sgx_power_hook = NULL;
        unload_clean(pages, heap);
    }
    e = boot();
    CHECK(e && e->mk.ready);
    if (e) {
        struct poulsback_mk_ctrl_page *ctrl = page_address(e->mk.pages[5]);
        unsigned writes;
        ctrl->ring.write_idx++;
        writes = mmio_writes;
        pages = mock_pages_live;
        poulsback_engine_unload(dev);
        CHECK(!engine && mmio_writes == writes && mock_pages_live == pages && e->mk.pages[5]);
        reboot(e);
    }

    mk = false;
    mk_kick_hook = NULL;
}

/* A scenario under the shipped default (mk=1), its events routed as the
 * hardware routes them (raise). */
/* The scene records a complete raster-only table of tile box BOX. */
static bool scene_holds(const struct poulsback_scene *scene, u32 box)
{
    for (u32 i = 0; i < POULSBACK_SCENE_EMPTY_SLOTS; i++)
        if (scene->empty_slot[i].box == box)
            return true;
    return false;
}

/* A raster-only job as SUBMIT queues it: no TA and no raster program, which its start builds after
 * the client's writes. */
#define RO_CLIENT_REG 0x414U
#define RO_CLIENT 0x100U
static struct poulsback_job *job_ro(struct file_parts *f)
{
    struct poulsback_job *job = job3d(f, 1);
    job->raster_only = true;
    job->ta_count = job->raster_count = job->clear_count = 0;
    job->raster[0] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, RO_CLIENT_REG, RO_CLIENT, 0};
    job->raster_client = 1;
    return job;
}

/* The log from the client's first raster write after FROM is a raster-only raster's whole program,
 * reads of the polled registers left out: no 3D memory free, the region table at REGIONS, and the
 * USE cache invalidate only with no TA beside it. */
static void ro_program(unsigned from, u32 regions, bool beside_ta)
{
    const struct mmio program[] = {{RO_CLIENT_REG, RO_CLIENT, true},
                                   {0x65c, 0, true},
                                   {0x63c, 0, true},
                                   {0x658, 0, true},
                                   {0x408, regions, true},
                                   {0xad4, 1, true},
                                   {0x140, 0x44, true},
                                   {0xae0, 1, true},
                                   {0x140, 1, true},
                                   {0x804, 0x1000ffffU, true},
                                   {0x134, 0x04000000U, true},
                                   {0x43c, 1, true},
                                   {0xa08, 1, true},
                                   {0xa08, 1, false},
                                   {0x428, 1, true}};
    int at = find_write((int)from, RO_CLIENT_REG, RO_CLIENT);
    CHECK(at >= 0);
    for (unsigned i = 0; at >= 0 && i < ARRAY_SIZE(program); i++) {
        if (beside_ta && program[i].offset == 0xa08)
            continue;
        while ((unsigned)at < mmio_n && !mmio_log[at].write && mmio_log[at].offset != 0xa08)
            at++;
        CHECK((unsigned)at < mmio_n && mmio_log[at].offset == program[i].offset &&
              mmio_log[at].value == program[i].value && mmio_log[at].write == program[i].write);
        at++;
    }
}

/* Raster-only jobs (docs/internals/kernel/engine.md "Raster-only jobs"), with mk on
 * or off: one alone goes straight to its raster (its directory, no DPM context
 * write, DEALLOCATE 0, the empty array written, the MK told no free comes) and
 * ends at pixel end; a TA starts beside it; one behind that TA waits for its
 * end, then takes the ready slot behind the TA job's raster. */
static void test_raster_only(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *r1, *w, *r2;
    struct dma_fence *f1, *fw, *f2;
    struct file_parts f;
    const u32 *rgn;
    u32 dpm_next;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    run_3d_alone(e, &f); /* F's free list is loaded, so its TAs join */
    rgn = page_address(f.scene->pages[f.scene->empty_offset >> PAGE_SHIFT]);
    r1 = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_raster == r1 && !e->start_ta &&
          !e->wait3d[0]);
    f1 = r1->done;
    from = mmio_n;
    dpm_next = e->dpm_next;
    CHECK(engine_run_work(NULL) == 1 && e->raster_job == r1 && r1->dpm == !dpm_next);
    CHECK(find_write((int)from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) >= 0 &&
          writes_to(from, REG_DPM_CONTEXT_ID) == 0 && mmio_log[last_write()].offset == 0x428 &&
          REG(REG_BIF_BANK0) == 0xf0f0fU);
    ro_program(from, (u32)(f.scene->node.start + f.scene->empty_offset), false);
    /* 64 x 64: 4 x 4 tiles in rows, the last LASTREGION */
    CHECK(rgn[0] == 0x08000000u && rgn[3] == 0x08020000u && rgn[12] == 0x08000002u &&
          rgn[45] == 0x88060006u && scene_holds(f.scene, 4u | 4u << 16));
    if (mk)
        CHECK(((struct poulsback_mk_scratch_page *)page_address(e->mk.pages[6]))->r3d_events ==
              e->mk.image->r3d_free);

    /* A TA job joins the raster-only raster (the same directory) in a free
     * context; a raster-only job behind it waits for its TA's end. */
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_ta == w);
    from = mmio_n;
    CHECK(engine_run_work(NULL) == 1 && e->ta_job == w && w->dpm == dpm_next &&
          find_write((int)from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) < 0 &&
          e->ta_in_raster == 1 && mmio_log[last_write()].offset == 0x200);
    fw = w->done;
    r2 = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->wait3d[0] == r2 && !e->ready3d[0]);
    f2 = r2->done;

    /* R1 ends at pixel end alone. */
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(f1) && !e->raster_job && e->ta_job == w && e->wait3d[0] == r2);

    /* W's TA ends: its raster, and R2 into the ready slot behind it. */
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == w && e->ready3d[0] == r2 && !e->wait3d[0]);
    from = mmio_n;
    ((u32 *)rgn)[1] = 0xdeadbeefu; /* the same box: not written again */
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(fw) && e->raster_job == r2 && rgn[1] == 0xdeadbeefu &&
          writes_to(from, REG_DPM_CONTEXT_ID) == 0 && !engine_run_work(NULL));
    ((u32 *)rgn)[1] = 0;
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(f2) && !e->raster_job && REG(REG_BIF_BANK0) == ENGINE_BANK0_IDLE);
    CHECK(engine_sched_done(&e->sched) == 3 && e->jobs == 4 && e->raster_only_jobs == 2);
    CHECK(strstr(metrics(), "gpu.jobs_3d 4\ngpu.jobs_3d_raster_only 2\n"));
    close_file(&f);
    unload_clean(pages, heap);
}

/* Raster-only region tables per tile box. A mip chain (512 .. 32
 * pixels) on one context, three times: each raster's ISP_RGN_BASE names a
 * table holding its box's headers (EMPTY in rows, the last LASTREGION); the
 * first chain writes five distinct tables, the later chains store and flush
 * no table word and reuse them (the cost witness: scene flushes per raster). */
static const struct poulsback_scene *flush_scene;
static unsigned scene_flushes;
static void count_scene_flush(void *address)
{
    for (u32 i = 0; i < flush_scene->count; i++)
        scene_flushes += address == page_address(flush_scene->pages[i]);
}
static bool region_table_is(const struct poulsback_scene *s, u32 at, u32 tx, u32 ty)
{
    for (u32 t = 0; t < tx * ty; t++)
        for (u32 k = 0; k < 3; k++) {
            u32 off = at - (u32)s->node.start + (t * 3 + k) * 4;
            u32 w = ((const u32 *)page_address(
                s->pages[off >> PAGE_SHIFT]))[(off & (PAGE_SIZE - 1)) / 4];
            u32 want = k ? 0
                         : 0x08000000u | (t == tx * ty - 1 ? 0x80000000u : 0) |
                               2u * (t % tx) << 16 | 2u * (t / tx);
            if (w != want)
                return false;
        }
    return true;
}
static void test_raster_only_tables(void)
{
    static const u32 sizes[] = {512, 256, 128, 64, 32};
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct file_parts f;
    u32 base[5] = {0};
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    flush_scene = f.scene;
    for (unsigned chain = 0; chain < 3; chain++)
        for (unsigned i = 0; i < 5; i++) {
            struct poulsback_job *r = job_ro(&f);
            unsigned from;
            int at;
            r->binding.width = r->binding.height = sizes[i];
            scene_flushes = 0;
            mock_flush_hook = count_scene_flush;
            from = mmio_n;
            /* a table that is not there yet is raster_work's to write */
            CHECK(engine_sched_run(&e->sched) == 1 &&
                  (chain ? e->raster_job : e->start_raster) == r);
            CHECK(engine_run_work(NULL) == !chain && e->raster_job == r);
            mock_flush_hook = NULL;
            at = last_write_to(from, 0x408);
            CHECK(at >= 0 &&
                  region_table_is(f.scene, mmio_log[at].value, sizes[i] / 16, sizes[i] / 16));
            if (at >= 0 && chain)
                CHECK(!scene_flushes && mmio_log[at].value == base[i]);
            else if (at >= 0)
                CHECK(scene_flushes && (base[i] = mmio_log[at].value) != 0);
            raise(EV_PIXELBE_END);
            CHECK(dma_fence_is_signaled(r->done) && !e->raster_job &&
                  engine_sched_done(&e->sched) == 1);
        }
    for (unsigned i = 0; i < 5; i++)
        for (unsigned j = i + 1; j < 5; j++)
            CHECK(base[i] != base[j]);
    close_file(&f);
    unload_clean(pages, heap);
}

/* The raster queue (poulsback_overlap.h): ten raster-only jobs behind a TA job
 * wait for its TA's end, then queue behind its raster; a TA job W behind them
 * starts beside their rasters (no context held but A's, freed by A's raster),
 * counted beside raster-only, and rasters after them. An out of memory of W's
 * TA with only raster-only rasters ahead waits for them to drain (no restart at
 * their ends), then resumes into the reserve. */
/* A raster ends while the TA beside it waits for memory. Once its
 * fence signals, the scheduler may free the job on another CPU (a stand-in
 * reuses its raster_only); the deferred restart must not depend on it. */
static struct poulsback_job *signal_job;
static void reuse_after_signal(struct dma_fence *f)
{
    if (signal_job && f == signal_job->done) {
        signal_job->raster_only = true;
        signal_job = NULL;
    }
}
static void test_oom_deferred_signal(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *b;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    b = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 2);
    engine_run_work(NULL);
    ta_to_host(e);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ta_job == b);
    ta_to_host(e);
    raise(EV_OOM_MT);
    CHECK(e->oom_deferred && b->ta_oom && !b->oom_resumed);
    signal_job = a;
    mock_fence_signal_hook = reuse_after_signal;
    from = mmio_n;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    mock_fence_signal_hook = NULL;
    CHECK(!signal_job);
    a->raster_only = false;
    CHECK(dma_fence_is_signaled(a->done) && !e->oom_deferred &&
          find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) >= 0);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(b->done) && !b->done->error && e->state == ENGINE_READY &&
          engine_sched_done(&e->sched) == 2);
    close_file(&f);
    unload_clean(pages, heap);
}

static void test_raster_queue(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a, *w, *ro[10];
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && (e->start_ta == a || e->ta_job == a));
    engine_run_work(NULL);
    for (unsigned i = 0; i < 10; i++)
        ro[i] = job_ro(&f);
    w = job3d(&f, 1);
    /* eleven more 3D jobs reach the engine: more than the three TA-side credits */
    CHECK(engine_sched_run(&e->sched) == 11 && e->wait3d[10] == w && e->ta_job == a);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == a && e->ready3d[9] == ro[9] && e->wait3d[0] == w && !e->ta_job);
    /* A's raster ends: R1's raster (no TA runs yet: its directory and the ISP
     * reset), then W's TA beside the queued raster-only jobs */
    from = mmio_n;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(dma_fence_is_signaled(a->done) && e->raster_job == ro[0] && e->ta_job == w &&
          e->ready3d[8] == ro[9] && !e->wait3d[0] && e->ta_beside_ro == 1 && w->dpm != a->dpm &&
          !w->chain_id && !e->ro_beside_ta);
    CHECK(find_write((int)from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) >= 0 &&
          find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ISP_TSP) >= 0 &&
          find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ISP_TSP) <
              find_write((int)from, 0x428, 1) &&
          mmio_log[last_write()].offset == 0x200);
    /* R2 starts beside W's TA: no BASE0 rewrite, no ISP reset, no DPM context;
     * BANK0 and INVALDC as at every raster end */
    from = mmio_n;
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[1] && e->ro_beside_ta == 1);
    CHECK(find_write((int)from, REG_BIF_BASE0, poulsback_vm_directory(f.vm)) < 0 &&
          writes_to(from, REG_SOFT_RESET) == 0 && writes_to(from, REG_DPM_CONTEXT_ID) == 0 &&
          mmio_log[last_write()].offset == 0x428 && REG(REG_BIF_BANK0) == 0xf0f0fU);
    ro_program(from, (u32)(f.scene->node.start + f.scene->empty_offset), true);
    /* W runs out with raster-only rasters ahead: no restart at their ends */
    from = mmio_n;
    raise(EV_OOM_MT);
    CHECK(e->oom_drain && !e->oom_deferred && w->ta_oom && !w->oom_resumed);
    for (unsigned i = 1; i < 9; i++) {
        raise(EV_PIXELBE_END);
        engine_run_work(NULL);
        CHECK(e->raster_job == ro[i + 1] && e->oom_drain);
    }
    CHECK(find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) < 0);
    /* the last one drained the queue: W resumes into the reserve */
    raise(EV_PIXELBE_END);
    CHECK(!e->oom_drain && w->oom_resumed && !e->raster_job && !e->ready3d[0]);
    engine_run_work(NULL);
    CHECK(e->zls_raised && e->oom_resumes == 1 && e->state == ENGINE_READY);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == w);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    for (unsigned i = 0; i < 10; i++)
        CHECK(dma_fence_is_signaled(ro[i]->done));
    CHECK(dma_fence_is_signaled(w->done) && engine_sched_done(&e->sched) == 12 &&
          e->raster_only_jobs == 10 && e->jobs == 12);
    CHECK(strstr(metrics(),
                 "gpu.wait3d_max 12\ngpu.ta_beside_ro 1\ngpu.oom_drains 1\ngpu.ro_beside_ta 9\n"));
    close_file(&f);
    unload_clean(pages, heap);
}

/* The raster queue's other paths (poulsback_overlap.h), with mk on or off:
 * - a TA job behind a raster-only raster (queued by the host, or its Phase 2 waiting in the
 *   MK) keeps the next TA waiting, so its raster (DALLOC, the ISP reset) starts with no TA
 *   running; a TA that samples textures waits for every raster ahead;
 * - a TA out of memory beside a TA job's raster with raster-only jobs queued
 *   behind it restarts at that raster's end only; its second out of memory,
 *   with only raster-only rasters left, drains them, then resumes;
 * - a drain that ends in a split (planes and a continuation);
 * - an unmap invalidates for a queued raster-only job of its space;
 * - a fatal event holds every queued job. */
static void test_raster_queue_paths(void)
{
    unsigned from, restart;
    struct poulsback_engine *e = boot();
    struct poulsback_job *r1, *r2, *t1, *t2, *w, *ro[3];
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    run_3d_alone(e, &f); /* F's free list is loaded, so its TAs join */

    /* T1's TA beside R1; T1 queued behind R1; T2 waits although it may join */
    r1 = job_ro(&f);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    t1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->raster_job == r1 && e->ta_job == t1);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK((mk ? e->ta_job == t1 && e->mk.ta3d_active && !e->ready3d[0]
              : e->ready3d[0] == t1 && !e->ta_job) &&
          e->raster_job == r1);
    t2 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->wait3d[0] == t2 && !e->start_ta);
    /* R1 ends: T1's raster (its DALLOC and ISP reset, no TA running), then T2's TA */
    from = mmio_n;
    raise(EV_PIXELBE_END);
    CHECK(e->raster_job == t1 && !e->start_raster && e->start_ta == t2);
    engine_run_work(NULL);
    CHECK(e->raster_job == t1 && e->ta_job == t2 && !e->ro_beside_ta);
    CHECK(find_write((int)from, REG_DPM_CONTEXT_ID,
                     DPM_CONTEXT_DALLOC(t1->dpm) | DPM_CONTEXT_ALLOC_LS(t1->dpm)) >= 0 &&
          find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ISP_TSP) >= 0 &&
          find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ISP_TSP) <
              find_write((int)from, REG_DPM_CONTEXT_ID,
                         DPM_CONTEXT_DALLOC(t1->dpm) | DPM_CONTEXT_ALLOC_LS(t2->dpm)) &&
          mmio_log[last_write()].offset == 0x200);

    /* T2's TA runs out beside T1's raster with R2 and R3 queued behind it:
     * deferred to T1's end (not R2's or R3's) */
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(mk ? e->ta_job == t2 && e->mk.ta3d_active : e->ready3d[0] == t2);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(e->raster_job == t2 && !e->ta_job);
    r2 = job_ro(&f);
    ro[0] = job_ro(&f);
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 3);
    engine_run_work(NULL);
    CHECK(e->raster_job == t2 && e->ready3d[1] == ro[0] && e->ta_job == w);
    from = mmio_n;
    raise(EV_OOM_MT);
    CHECK(e->oom_deferred && !e->oom_drain && w->ta_oom);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE); /* T2's raster frees: the restart */
    restart = (unsigned)find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART);
    CHECK(find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) >= 0 && !e->oom_deferred &&
          e->start_raster == r2);
    engine_run_work(NULL);
    CHECK(e->raster_job == r2 && e->ro_beside_ta == 1 && e->rasters_later[ENGINE_RASTER_TA] == 1);
    /* a second out of memory, only raster-only rasters left: the drain; no
     * restart at R2's end */
    raise(EV_OOM_MT);
    CHECK(e->oom_drain == w && e->oom_drains == 1 && !w->oom_resumed);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[0] && e->oom_drain == w && e->ro_beside_ta == 2 &&
          find_write((int)restart + 1, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) < 0);
    raise(EV_PIXELBE_END);
    CHECK(!e->oom_drain && w->oom_resumed && !e->raster_job);
    engine_run_work(NULL);
    CHECK(e->oom_resumes == 1 && e->zls_raised && e->state == ENGINE_READY);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(w->done) && !w->done->error && !e->raster_job && !e->ta_job);

    /* A texture-sampling TA waits for every raster ahead, even raster-only ones */
    r1 = job_ro(&f);
    t1 = job3d(&f, 1);
    t1->ta_samples = true;
    CHECK(engine_sched_run(&e->sched) == 2);
    engine_run_work(NULL);
    CHECK(e->raster_job == r1 && e->wait3d[0] == t1 && !e->ta_job && !e->start_ta);
    raise(EV_PIXELBE_END);
    CHECK(e->start_ta == t1);
    engine_run_work(NULL);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(t1->done) && !e->raster_job && !e->ta_job);

    /* An unmap of a space with only a queued raster-only job invalidates. */
    open_file(e, &g);
    r1 = job_ro(&g);
    r2 = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 2);
    engine_run_work(NULL);
    CHECK(e->raster_job == r1 && e->ready3d[0] == r2);
    from = mmio_n;
    CHECK(poulsback_engine_vm_unmapped(f.vm) == 0 && writes_to(from, REG_BIF_CTRL) > 0);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(r2->done) && !e->raster_job);
    close_file(&g);
    /* G's raster-only job hid F's free list: F's next TA starts alone and shows it. */
    run_3d_alone(e, &f);

    /* A drain that ends in a split: W has planes and a continuation. */
    for (unsigned i = 0; i < 3; i++)
        ro[i] = job_ro(&f);
    w = job3d(&f, 1);
    w->planes = 1;
    w->splits = true;
    w->continuation = 1;
    CHECK(engine_sched_run(&e->sched) == 4);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[0] && e->ta_job == w);
    raise(EV_OOM_MT);
    CHECK(e->oom_drain == w && e->spm == SPM_NONE);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[2] && e->oom_drain == w);
    raise(EV_PIXELBE_END);
    CHECK(!e->oom_drain && e->spm == SPM_SETTLE && !w->oom_resumed && e->state == ENGINE_READY);
    /* ... and a fatal event during it holds W */
    raise(EV_TA_DPM_FAULT);
    CHECK(e->state == ENGINE_WEDGED && w->held && w->done->error == -EIO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A fatal event with several raster-only jobs queued holds each of them and
 * the TA beside them: their fences end -EIO and nothing stays in the queue. */
static void test_raster_queue_hold(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *ro[4], *w;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    run_3d_alone(e, &f); /* F's free list is loaded, so its TAs join */
    for (unsigned i = 0; i < 4; i++)
        ro[i] = job_ro(&f);
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 5);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[0] && e->ready3d[2] == ro[3] && e->ta_job == w);
    raise(EV_TA_DPM_FAULT);
    CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && e->held == 5 && !e->ready3d[0] &&
          !e->raster_job && !e->ta_job);
    for (unsigned i = 0; i < 4; i++)
        CHECK(ro[i]->held && ro[i]->done->error == -EIO);
    CHECK(w->held && w->done->error == -EIO);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* The job chain never arms a raster-only job: one behind an MK TA waits
 * unarmed (no refusal counted) and runs after it on the host's kick. */
static void test_mk_chain_raster_only(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, refused = 0;
    struct poulsback_engine *e = chain_boot();
    struct poulsback_job *j1, *r;
    struct file_parts f;
    if (!e) {
        chain_end();
        return;
    }
    open_file(e, &f);
    j1 = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == j1 && e->mk.ta3d_active);
    for (unsigned i = 0; i < POULSBACK_MK_CHAIN_NO_REASONS; i++)
        refused += e->mk.chain_no[i];
    r = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->wait3d[0] == r && !r->chain_id);
    for (unsigned i = 0; i < POULSBACK_MK_CHAIN_NO_REASONS; i++)
        refused -= e->mk.chain_no[i];
    CHECK(!refused);
    chain_drain(e, 2);
    CHECK(e->raster_only_jobs == 1 && e->jobs == 2);
    close_file(&f);
    unload_clean(pages, heap);
    chain_end();
}

static void with_mk(void (*scenario)(void))
{
    mk = true;
    mk_kick_hook = mk_mock_kick;
    scenario();
    mk = false;
    mk_kick_hook = NULL;
}

/* A split scene's own raster beside a 2D job that holds the microkernel (its feed waits for room at
 * the 2D port and serves no kick meanwhile, for longer than any wait of the host): the raster starts
 * all the same and both jobs end. The 2D job waited for the TA's end (pass 0) or arrived between
 * that and the raster's start (pass 1). In pass 2 the raster is first, while the 2D job is due but
 * not started: it could still get into the ring ahead, so the microkernel is not asked either. */
static void test_split_final_beside_2d(void)
{
    for (unsigned pass = 0; pass < 3; pass++) {
        unsigned pages = mock_pages_live, heap = heap_live, from, timeouts;
        u32 runs;
        struct poulsback_engine *e = boot();
        struct poulsback_mk_scratch_page *scratch;
        struct poulsback_job *a, *b;
        struct file_parts f;
        CHECK(e != NULL && e->mk.ready);
        if (!e)
            return;
        scratch = page_address(e->mk.pages[6]);
        open_file(e, &f);
        a = job_split(&f, 1);
        b = job2d(&f, POULSBACK_MK_TWOD_MAX_WORDS, 2);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        split_oom(e, 2);
        raise(EV_TA_TERMINATE);
        engine_run_work(NULL);
        REG(REG_DPM_PAGE_STATUS) = (ENGINE_ZLS_BASE - 1U) << 16;
        split_render_end();
        CHECK(e->ta_job == a && a->partials == 1 && e->state == ENGINE_READY);
        if (pass != 1)
            CHECK(engine_sched_run(&e->sched2d) == 1 && e->wait2d[0] == b);
        raise(EV_TA_FINISHED);
        CHECK(flush_work(&e->ta_end_work) && e->start_raster == a &&
              e->rasters_later[ENGINE_RASTER_SPLIT] == 1);
        if (pass == 1)
            CHECK(engine_sched_run(&e->sched2d) == 1);
        if (pass != 2) {
            engine_run_work(e->wq2d);
            CHECK(e->job2d == b && e->mk.twod_active && scratch->twod_jobs == 1U);
            mk_mock_stall = true;
        }
        runs = e->mk.spm_runs;
        timeouts = mock_wait_timeouts;
        from = mmio_n;
        CHECK(pass != 2 || (e->start2d == b && !e->job2d));
        engine_run_work(e->wq);
        CHECK(mock_wait_timeouts == timeouts && e->state == ENGINE_READY && e->raster_job == a &&
              runs && e->mk.spm_runs == runs);
        CHECK(writes_to(from, 0x428) == 1 && REG(REG_PARTIAL_RENDER) == 0 &&
              REG(0x484) == SPLIT_STORE && REG(0x4c4) == SPLIT_CONTINUATION);
        mk_mock_stall = false;
        if (pass == 2)
            engine_run_work(e->wq2d);

        split_render_end();
        CHECK(dma_fence_is_signaled(a->done) && !a->done->error && e->job2d == b);
        REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
        raise(EV_TWOD_COMPLETE);
        CHECK(dma_fence_is_signaled(b->done) && !b->done->error && !e->job2d);
        CHECK(engine_sched_done(&e->sched) == 1 && engine_sched_done(&e->sched2d) == 1);
        close_file(&f);
        unload_clean(pages, heap);
    }
}

/* A program's host write actions (SET_BITS, CLEAR_BITS, an
 * engine121 WRITE) are ready-checked under the IRQ lock. A BIF fault at a
 * CLEAR_BITS action's read, after the loop's READY check: the action completes
 * before the HOLD commits, and nothing is written outside the lock once the
 * engine is not READY; the next action is refused. Without the MK (control first:
 * values and order), and with it booted after the wedge's mk.ready clear was seen
 * ahead of its state write (the host fallback). */
static void spm_action_program(struct poulsback_engine *e)
{
    static const struct sgx535_engine121_action acts[] = {
        {SGX535_SPM_CLEAR_BITS, 0xc74, 0x200U, 0},
        {SGX535_ENGINE121_WRITE, ACTION_REG, 5U, 0},
        {SGX535_SPM_SET_BITS, 0xc74, 0x200U, 0},
    };
    memcpy(e->spm_program.actions, acts, sizeof(acts));
    e->spm_program.count = ARRAY_SIZE(acts);
    REG(0xc74) = 0x201U;
    REG(ACTION_REG) = 0;
}
static void test_spm_action_after_hold(void)
{
    for (int with = 0; with < 2; with++) {
        struct poulsback_engine *e;
        unsigned from, lost;
        int c, w;
        mk = with != 0;
        mk_kick_hook = with ? mk_mock_kick : NULL;
        e = boot();
        CHECK(e != NULL && e->mk.ready == mk);
        if (!e)
            break;
        if (!with) {
            spm_action_program(e);
            from = mmio_n;
            CHECK(engine_spm_run(e) == 0 && e->state == ENGINE_READY);
            c = find_write((int)from, 0xc74, 0x001U);
            w = find_write((int)from, ACTION_REG, 5U);
            CHECK(c >= 0 && w > c && find_write(w, 0xc74, 0x201U) > w &&
                  writes_to(from, 0xc74) == 2 && writes_to(from, ACTION_REG) == 1);
        } else {
            WRITE_ONCE(e->mk.ready, false);
        }
        spm_action_program(e);
        from = mmio_n;
        lost = lost_writes;
        hold_read_reg = 0xc74;
        hold_read_nth = 1;
        CHECK(engine_spm_run(e) != 0 && !hold_read_nth && e->state == ENGINE_WEDGED);
        CHECK(lost_writes == lost && writes_to(from, ACTION_REG) == 0 &&
              writes_to(from, 0xc74) <= 1);
        reboot(NULL);
    }
    mk = false;
    mk_kick_hook = NULL;
}

/* The TE step's requester switch before the find
 * (0xc74 bit 9 cleared, SPM 0x06e0) is ready-checked under the IRQ lock: a BIF
 * fault at its read writes nothing outside the lock after the HOLD, and the
 * find writes no selector. */
static void test_te_step_after_hold(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    unsigned from, lost;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    a->state_table = poulsback_scene_state_table(a->scene);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && engine_mte_table(a) != NULL);
    REG(REG_DPM_ZLS_THRESHOLD) = ENGINE_ZLS_BASE + e->spm_steps;
    REG(0xc74) = 0x200U;
    e->spm_requesting = 1;
    e->mte_both = true;
    e->mte_rgn = SGX535_SPM_NO_PAGE;
    from = mmio_n;
    lost = lost_writes;
    hold_read_reg = 0xc74;
    hold_read_nth = 1;
    CHECK(engine_spm_te_step(e, a) != 0 && !hold_read_nth);
    CHECK(e->state == ENGINE_WEDGED && a->held && lost_writes == lost &&
          writes_to(from, REG_DPM_CONTEXT_ID) == 0 && writes_to(from, 0x694) == 0);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* A HOLD between engine_spm_run's own READY check and
 * engine_spm_write's IRQ lock (the interrupt just before the WRITE's acquisition,
 * after the CLEAR's): engine_spm_write's in-lock check refuses the WRITE. mk=1 with
 * mk.ready preset false, as test_spm_action_after_hold. */
static void test_spm_write_after_hold(void)
{
    for (int with = 0; with < 2; with++) {
        struct poulsback_engine *e;
        unsigned from, lost;
        mk = with != 0;
        mk_kick_hook = with ? mk_mock_kick : NULL;
        e = boot();
        CHECK(e != NULL && e->mk.ready == mk);
        if (!e)
            break;
        if (with)
            WRITE_ONCE(e->mk.ready, false);
        spm_action_program(e);
        from = mmio_n;
        lost = lost_writes;
        mock_irq_lock_hook = model_bif_hold;
        mock_irq_lock_hook_at = 2;
        CHECK(engine_spm_run(e) != 0 && !mock_irq_lock_hook && e->state == ENGINE_WEDGED);
        CHECK(find_write((int)from, 0xc74, 0x001U) >= 0 && writes_to(from, 0xc74) == 1 &&
              writes_to(from, ACTION_REG) == 0 && mmio_writes == hold_writes_at &&
              lost_writes == lost);
        reboot(NULL);
    }
    mock_irq_lock_hook = NULL;
    mk = false;
    mk_kick_hook = NULL;
}

/* A BIF fault's HOLD (model_bif_hold) from another CPU just before an IRQ-lock
 * acquisition: the first at which hold_lock_when holds, hold_lock_skip
 * acquisitions later. A loss between a READY check and the next locked section. */
static bool (*hold_lock_when)(const struct poulsback_engine *e);
static unsigned hold_lock_skip;
static void hold_lock_hook(void)
{
    if (!hold_lock_when(engine) || hold_lock_skip) {
        if (hold_lock_when(engine))
            hold_lock_skip--;
        mock_irq_lock_hook = hold_lock_hook;
        mock_irq_lock_hook_at = 1;
        return;
    }
    model_bif_hold();
}
static bool hold_when_spm_render(const struct poulsback_engine *e)
{
    return e->spm == SPM_RENDER;
}
static struct poulsback_engine *recover_boot(void);
static void recover_done(void);
static bool hold_when_raster_job(const struct poulsback_engine *e)
{
    return e->raster_job != NULL;
}

/* engine_spm_kick's INVALDC (BIF_CTRL bit 3 set,
 * then cleared) and VISTEST write are ready-checked under the IRQ lock. Pass 0,
 * READY: INVALDC, then VISTEST = the query mask, before the render program's
 * writes. A HOLD after engine_spm_enter's section, at the INVALDC's acquisition
 * (pass 1) or at the VISTEST's (pass 2): nothing is written after the HOLD's acks. */
static void test_spm_kick_after_hold(void)
{
    for (unsigned pass = 0; pass < 3; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        unsigned from, lost;
        u32 base;
        int ret, set, clear, vis;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        a->state_table = poulsback_scene_state_table(a->scene);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        CHECK(e->ta_job == a && !a->partials);
        ta_to_host(e);
        a->query_mask = 1U;
        a->planes = 1; /* the render's ZLS planes (no dummy) */
        e->spm = SPM_HANDOFF;
        base = REG(REG_BIF_CTRL);
        from = mmio_n;
        lost = lost_writes;
        if (pass) {
            hold_lock_when = hold_when_spm_render;
            hold_lock_skip = pass - 1U;
            mock_irq_lock_hook = hold_lock_hook;
            mock_irq_lock_hook_at = 1;
        }
        ret = engine_spm_kick(e, a, SGX535_SPM_RENDER_PARTIAL, SPM_HANDOFF);
        set = find_write((int)from, REG_BIF_CTRL, base | 8U);
        clear = set < 0 ? -1 : find_write(set, REG_BIF_CTRL, base & ~0xcU);
        vis = find_write((int)from, REG_ISP_VISTEST_CTRL, 1U);
        if (!pass) {
            CHECK(ret == 0 && e->state == ENGINE_READY && e->spm == SPM_RENDER);
            CHECK(set >= 0 && clear > set && vis > clear && write_before(vis) == clear &&
                  writes_to(from, REG_BIF_CTRL) == 2 &&
                  writes_to(from, REG_ISP_VISTEST_CTRL) == 1 && last_write() > vis);
            model_bif_hold();
        } else {
            CHECK(ret != 0 && !mock_irq_lock_hook && e->spm == SPM_RENDER);
            CHECK(mmio_writes == hold_writes_at && lost_writes == lost &&
                  writes_to(from, REG_ISP_VISTEST_CTRL) == 0);
            CHECK(pass == 1 ? set < 0 : set >= 0 && clear > set);
        }
        mock_irq_lock_hook = NULL;
        CHECK(e->state == ENGINE_WEDGED && a->held);
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* JOB's raster waits for ACTION_REG, which answers after LATE reads: a TA job's before its kick, a
 * raster-only job's behind the client's writes. */
static void raster_waits(struct poulsback_job *job, u32 late)
{
    static const struct sgx535_engine121_action wait = {SGX535_ENGINE121_WAIT_SET, ACTION_REG, 0x10,
                                                        0x10};
    if (job->raster_only) {
        job->raster[job->raster_client++] = wait;
    } else {
        job->raster[job->raster_count] = job->raster[job->raster_count - 1];
        job->raster[job->raster_count++ - 1] = wait;
    }
    REG(ACTION_REG) = 0x10;
    action_late_reads = late;
}

/* A TA job's raster starts where its TA ends, in one IRQ-lock section: the SOFT_RESET pulse,
 * VISTEST = the query mask, then the raster in order, its kick (0x428) last (pass 0). With a wait
 * that outlasts the late reads (pass 1) raster_work runs the steps from that wait on, each once. A
 * HOLD before raster_work's section (2) or before the kick (3): nothing is written after the HOLD's
 * acks, and no kick. */
static void test_raster_start_after_hold(void)
{
    for (unsigned pass = 0; pass < 4; pass++) {
        unsigned pages = mock_pages_live, heap = heap_live;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        unsigned from, lost;
        int rst, vis, first;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        a->query_mask = 1U;
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        CHECK(e->ta_job == a && !a->partials && a->raster[0].kind == SGX535_ENGINE121_WRITE);
        if (pass)
            raster_waits(a, ENGINE_ACTION_SPIN_READS + 2);
        from = mmio_n;
        lost = lost_writes;
        raise(EV_TA_FINISHED);
        CHECK(flush_work(&e->ta_end_work) && e->raster_job == a && !e->start_raster &&
              engine_queued(e->wq) == !!pass && e->rasters_now == 1 && e->rasters_rest == !!pass &&
              writes_to(from, 0x428) == !pass);
        rst = find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ISP_TSP);
        vis = find_write((int)from, REG_ISP_VISTEST_CTRL, 1U);
        first = vis < 0 ? -1 : find_write(vis, a->raster[0].offset, a->raster[0].value);
        CHECK(rst >= 0 && find_write(rst, REG_SOFT_RESET, 0) == rst + 1 && vis > rst + 1 &&
              first == vis + 1);
        if (pass > 1) {
            hold_lock_when = hold_when_raster_job;
            hold_lock_skip = pass - 2U;
            mock_irq_lock_hook = hold_lock_hook;
            mock_irq_lock_hook_at = 1;
        }
        CHECK(engine_run_work(NULL) == !!pass && !e->raster_next && !mock_irq_lock_hook);
        if (pass <= 1) {
            CHECK(e->state == ENGINE_READY && find_write(first, 0x428, 1U) == last_write() &&
                  writes_to(from, 0x428) == 1 && writes_to(from, REG_SOFT_RESET) == 2 &&
                  writes_to(from, 0xad4) == 1);
            raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
            CHECK(dma_fence_is_signaled(a->done) && engine_sched_done(&e->sched) == 1);
        } else {
            CHECK(e->state == ENGINE_WEDGED && a->held && mmio_writes == hold_writes_at &&
                  lost_writes == lost && writes_to(from, 0x428) == 0);
            done_both(e);
        }
        action_late_reads = 0;
        close_file(&f);
        if (pass > 1)
            reboot(NULL);
        else
            unload_clean(pages, heap);
    }
}

/* A raster-only job queued behind the running raster-only one, whose end then lets it start: whether
 * it did so in the interrupt. */
static struct poulsback_job *ro_after(struct poulsback_engine *e, struct file_parts *f, u32 late,
                                      bool *now)
{
    struct poulsback_job *ahead = e->raster_job, *r = job_ro(f);
    unsigned from;
    if (late)
        raster_waits(r, late);
    CHECK(engine_sched_run(&e->sched) == 1 && e->ready3d[0] == r);
    from = mmio_n;
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(ahead->done) && engine_sched_done(&e->sched) == 1 &&
          !e->ready3d[0] && (e->raster_job == r) != (e->start_raster == r));
    *now = writes_to(from, 0x428) == 1;
    CHECK(engine_queued(e->wq) == !*now);
    return r;
}

/* Which rasters start in the interrupt, and which raster_work starts or ends: raster-only ones, and a
 * TA job's at the end. With the microkernel its last task must be over, seen in two looks at the USE
 * slots; without it nobody looks. However it starts, the raster is kicked once. */
static void test_raster_now(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_gpu unknown_slots;
    const struct poulsback_gpu *gpu;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_job *r, *w;
    struct file_parts f;
    bool now;
    CHECK(e != NULL);
    if (!e)
        return;
    gpu = e->gpu;
    scratch = mk ? page_address(e->mk.pages[6]) : NULL;
    open_file(e, &f);
    /* no region table yet; then, with one, in run_job */
    r = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_raster == r && engine_run_work(NULL) == 1 &&
          e->raster_job == r && e->rasters_later[ENGINE_RASTER_TABLE] == 1);
    raise(EV_PIXELBE_END);
    CHECK(engine_sched_done(&e->sched) == 1 && !e->raster_job);
    /* a scene, which loads the file's free list: without it no TA starts beside a raster */
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(engine_sched_done(&e->sched) == 1 && e->links_vm == f.vm && e->rasters_now == !mk);
    from = mmio_n;
    r = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->raster_job == r && !engine_queued(NULL) &&
          writes_to(from, 0x428) == 1 && e->rasters_now == 1U + !mk);

    ro_after(e, &f, 0, &now);
    CHECK(now && (!scratch || scratch->r3d_events == e->mk.image->r3d_free));
    usse_busy_reads = 1; /* gone at the second look */
    ro_after(e, &f, 0, &now);
    CHECK(now && usse_busy_reads == !mk);
    usse_busy_reads = 2;
    from = mmio_n;
    r = ro_after(e, &f, 0, &now);
    CHECK(now == !mk && usse_busy_reads == (mk ? 0 : 2) &&
          e->rasters_later[ENGINE_RASTER_MK] == mk);
    CHECK(now || (e->start_raster == r && !scratch->r3d_events));
    CHECK(engine_run_work(NULL) == mk && e->raster_job == r && writes_to(from, 0x428) == 1 &&
          (!scratch || scratch->r3d_events == e->mk.image->r3d_free));
    usse_busy_reads = 0;
    /* a core whose slot registers nobody named */
    unknown_slots = *gpu;
    unknown_slots.use_slots[0] = 0;
    e->gpu = &unknown_slots;
    r = ro_after(e, &f, 0, &now);
    e->gpu = gpu;
    CHECK(now == !mk && engine_run_work(NULL) == mk && e->raster_job == r);

    /* the late reads are the whole list's; past them raster_work goes on */
    ro_after(e, &f, ENGINE_ACTION_SPIN_READS, &now);
    CHECK(now && !e->rasters_rest && !action_late_reads);
    from = mmio_n;
    /* start_work, queued before that, finds a TA due: it starts behind the rest of the raster */
    queue_work(e->wq, &e->start_work);
    r = job_ro(&f);
    raster_waits(r, ENGINE_ACTION_SPIN_READS + 2);
    CHECK(engine_sched_run(&e->sched) == 1);
    raise(EV_PIXELBE_END);
    CHECK(e->raster_job == r && e->raster_next && e->rasters_rest == 1 && !writes_to(from, 0x428));
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_ta == w);
    engine_run_work(NULL);
    CHECK(!e->raster_next && e->raster_job == r && e->ta_job == w && writes_to(from, 0x428) == 1 &&
          writes_to(from, RO_CLIENT_REG) == 1 &&
          last_write_to(from, 0x428) < find_write((int)from, REG_DPM_CONTEXT_ID, e->dpm_id) &&
          mmio_log[last_write()].offset == 0x200);
    raise(EV_PIXELBE_END);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(w->done) && engine_sched_done(&e->sched) == 3 &&
          e->state == ENGINE_READY);

    /* a TA job's raster, the host's as its TA started beside a raster with a query, falls due in the
     * TA's end work, and raster_work comes after that */
    r = job_ro(&f);
    r->query_mask = 1;
    CHECK(engine_sched_run(&e->sched) == 1 && e->raster_job == r);
    w = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END);
    CHECK(e->ta_job == w && !e->raster_job);
    from = mmio_n;
    usse_busy_reads = 2;
    raise(EV_TA_FINISHED);
    CHECK(engine_run_work(NULL) == 1U + mk && usse_busy_reads == (mk ? 0 : 2) &&
          e->raster_job == w && writes_to(from, 0x428) == 1);
    usse_busy_reads = 0;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(w->done) && engine_sched_done(&e->sched) == 2);
    CHECK(strstr(show(e),
                 mk ? "\nrasters_now 6 rest 1 later ta 0 split 0 busy 0 table 1 mk 3 turn 0\n"
                    : "\nrasters_now 11 rest 1 later ta 0 split 0 busy 0 table 1 mk 0 turn 0\n"));
    close_file(&f);
    unload_clean(pages, heap);
}

/* The route's INVALDC fails in the event that lets a raster start: the loss empties every slot before
 * the start, which finds no job. A raster's end (pass 0) and a TA's (pass 1). */
static void test_raster_due_after_loss(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a, *b;
        struct file_parts f;
        unsigned from;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = pass ? job3d(&f, 1) : job_ro(&f);
        CHECK(engine_sched_run(&e->sched) == 1);
        engine_run_work(NULL);
        b = job_ro(&f);
        CHECK(engine_sched_run(&e->sched) == 1);
        from = mmio_n;
        if (pass)
            raise(EV_TA_FINISHED);
        invaldc_stuck = true;
        if (!pass)
            raise(EV_PIXELBE_END);
        engine_run_work(NULL);
        CHECK(e->state == ENGINE_WEDGED && !e->start_raster && !e->raster_job && b->held &&
              a->held == pass && !writes_to(from, 0x428));
        invaldc_stuck = false;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* A loss while raster_work still has the rest of a raster: the recovery drops it, no step of it
 * reaches the new core, and the next raster starts from its first step. */
static void test_raster_rest_recovered(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *r;
    struct file_parts f, g;
    unsigned from;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    r = job_ro(&f);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END);
    CHECK(engine_sched_done(&e->sched) == 1);
    r = job_ro(&f);
    raster_waits(r, ENGINE_ACTION_SPIN_READS + 2);
    CHECK(engine_sched_run(&e->sched) == 1 && e->raster_job == r && e->raster_next);
    from = mmio_n;
    model_bif_hold();
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && !e->raster_next && !e->raster_job && r->held &&
          !writes_to(from, 0x428) && !writes_to(from, 0xad4));
    done_both(e);
    action_late_reads = 0;
    from = mmio_n;
    r = job_ro(&g);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->raster_job == r && writes_to(from, 0x428) == 1 && writes_to(from, RO_CLIENT_REG) == 1);
    raise(EV_PIXELBE_END);
    CHECK(dma_fence_is_signaled(r->done) && !r->done->error);
    done_both(e);
    close_file(&g);
    close_file(&f);
    recover_done();
}

/* The IRQ-lock sections engine_actions_ready takes for A[0..N): one per run of
 * actions between waits. */
static unsigned action_runs(const struct sgx535_engine121_action *a, size_t n)
{
    unsigned runs = 0;
    for (size_t i = 0; i < n; i++) {
        bool wait =
            a[i].kind == SGX535_ENGINE121_WAIT_SET || a[i].kind == SGX535_ENGINE121_WAIT_CLEAR;
        bool prev = i && a[i - 1].kind != SGX535_ENGINE121_WAIT_SET &&
                    a[i - 1].kind != SGX535_ENGINE121_WAIT_CLEAR;
        runs += !wait && !prev;
    }
    return runs;
}
static struct poulsback_job *hold_ta_job;
static bool hold_when_ta_job(const struct poulsback_engine *e)
{
    return e->ta_job == hold_ta_job;
}

/* The host TA start after engine_start_ta's locked
 * READY check writes only while ready, under the IRQ lock. Alone: pass 0 READY (the
 * program, USE_CACHE, then the kick last); a HOLD after that check at the program's
 * first run (1), at the USE cache invalidate (2) or at the kick (3). Beside a raster
 * (B's TA, test_job_3d): pass 4 READY (DMS disabled, then restored before the kick);
 * a HOLD at the DMS disable (5) or at the USE_CACHE/DMS restore section (6). Every
 * HOLD: nothing written after the HOLD's acks, no kick. */
static void test_ta_start_after_hold(void)
{
    for (unsigned pass = 0; pass < 7; pass++) {
        unsigned from, lost, g;
        bool beside = pass >= 4;
        struct poulsback_engine *e = boot();
        struct poulsback_job *a, *b = NULL, *t;
        struct file_parts f;
        const struct sgx535_engine121_action *kick;
        int use, dis, rk;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        a = job3d(&f, 1);
        if (beside) {
            b = job3d(&f, 1);
            CHECK(engine_sched_run(&e->sched) == 2 && engine_run_work(NULL) == 1 && e->ta_job == a);
            REG(REG_DPM_PAGE_STATUS) = 37U << 16;
            tpc_flush_reads = 3;
            raise(EV_TA_FINISHED);
        } else {
            CHECK(engine_sched_run(&e->sched) == 1);
        }
        t = beside ? b : a;
        kick = &t->ta[t->ta_count - 1];
        g = action_runs(t->ta, t->ta_count - 1);
        if (pass != 0 && pass != 4) {
            hold_ta_job = t;
            hold_lock_when = hold_when_ta_job;
            /* alone: the program's runs, USE_CACHE, the kick; beside: the DMS
             * disable first */
            hold_lock_skip = pass == 1 || pass == 5 ? 0 : pass == 2 ? g : g + 1U;
            mock_irq_lock_hook = hold_lock_hook;
            mock_irq_lock_hook_at = 1;
        }
        from = mmio_n;
        lost = lost_writes;
        if (beside)
            usse_busy_reads = 2;
        engine_run_work(NULL);
        /* beside: B's start after A's raster kick (0x428) */
        rk = beside ? find_write((int)from, 0x428, 1U) : (int)from;
        CHECK(rk >= 0);
        use = find_write(rk, REG_USE_CACHE, 1U);
        dis = find_write(rk, REG_DMS_CTRL, 0x05188200U | DMS_DISABLE_VERTEX_PIXEL_EVENT);
        if (pass == 0 || pass == 4) {
            CHECK(e->state == ENGINE_READY && e->ta_job == t && use >= 0 &&
                  find_write(use, kick->offset, kick->value) == last_write());
            CHECK(!beside ||
                  (dis >= 0 && dis < use && find_write(use, REG_DMS_CTRL, 0x05188200U) > use &&
                   e->raster_job == a));
            model_bif_hold();
        } else {
            CHECK(!mock_irq_lock_hook && e->state == ENGINE_WEDGED && t->held);
            CHECK(mmio_writes == hold_writes_at && lost_writes == lost &&
                  find_write((int)from, kick->offset, kick->value) < 0);
            CHECK(pass == 3 ? use >= 0 : use < 0);
            CHECK(pass == 5 ? dis < 0 : !beside || dis >= 0);
            CHECK(pass != 1 || find_write((int)from, t->ta[0].offset, t->ta[0].value) < 0);
        }
        mock_irq_lock_hook = NULL;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* Memory words the GPU may read after a loss (HOLD): the words at
 * hold_snap_p as the HOLD commits (the bound handler wrapped), against what the
 * engine leaves after it. */
static u32 *hold_snap_p[4];
static u32 hold_snap_v[4];
static unsigned hold_snap_n;
static bool hold_snapped;
static void (*hold_snap_next)(struct drm_device *dev, u32 status1, u32 status2);
static void hold_snap_irq(struct drm_device *d, u32 status1, u32 status2)
{
    hold_snap_next(d, status1, status2);
    if (!hold_snapped && engine && engine->state == ENGINE_WEDGED) {
        hold_snapped = true;
        for (unsigned i = 0; i < hold_snap_n; i++)
            hold_snap_v[i] = *hold_snap_p[i];
    }
}
static void hold_snap_arm(void)
{
    hold_snapped = false;
    hold_snap_next = engine_irq_handler;
    engine_irq_handler = hold_snap_irq;
}
/* The HOLD committed and no word changed after it. */
static bool hold_snap_kept(void)
{
    bool kept = hold_snapped;
    if (engine_irq_handler == hold_snap_irq)
        engine_irq_handler = hold_snap_next;
    for (unsigned i = 0; i < hold_snap_n; i++)
        kept = kept && *hold_snap_p[i] == hold_snap_v[i];
    return kept;
}
/* Another CPU's BIF fault raised inside the next IRQ-lock section: the route
 * delivers it at that section's unlock. */
static void latch_bif_hold(void)
{
    REG(REG_BIF_INT_STAT) = 0x80U;
    REG(REG_BIF_FAULT) = 0x3f000000U;
    engine_irq_pending = true;
    engine_irq_pending2 |= ENGINE_STATUS2_BIF_FAULT;
}
/* A BIF fault's HOLD at the Nth flush of hold_flush_at (inside an IRQ-lock
 * section it lands at the unlock). */
static void *hold_flush_at;
static unsigned hold_flush_nth;
static void hold_flush_hook(void *address)
{
    if (address != hold_flush_at || --hold_flush_nth)
        return;
    mock_flush_hook = NULL;
    model_bif_hold();
}

/* A raster-only start writes the MK's completion seed in
 * raster_work's locked READY section and its live region array a page at a time,
 * each under the IRQ lock while ready. A BIF fault raised in that section (delivered
 * at its unlock, pass 1): the seed precedes the HOLD, no region word is stored after
 * it. A HOLD at the region's second page (pass 2): the first page stored, the others
 * not, the box not recorded. A HOLD after the last page (pass 3): the table stands. No ISP reset or
 * raster after any. */
static void test_raster_only_after_hold(void)
{
    for (unsigned pass = 1; pass < 4; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_mk_scratch_page *scratch;
        struct poulsback_job *r;
        struct file_parts f;
        u32 *rgn0, *rgn1, seed = 0;
        unsigned from;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        rgn0 = page_address(f.scene->pages[f.scene->empty_offset >> PAGE_SHIFT]);
        rgn1 = page_address(f.scene->pages[(f.scene->empty_offset >> PAGE_SHIFT) + 1]);
        rgn0[0] = rgn1[0] = 0xdeadbeefU;
        r = job_ro(&f);
        r->binding.width = r->binding.height = 512; /* 32 x 32 tiles: three pages */
        scratch = mk ? page_address(e->mk.pages[6]) : NULL;
        if (scratch)
            scratch->r3d_events = 0x5a5aU;
        CHECK(engine_sched_run(&e->sched) == 1 && e->start_raster == r);
        hold_snap_p[0] = rgn0;
        hold_snap_p[1] = rgn1;
        hold_snap_p[2] = scratch ? &scratch->r3d_events : &seed;
        hold_snap_n = 3;
        hold_snap_arm();
        /* raster_work's section is the next acquisition, the region pages' follow */
        mock_irq_lock_hook = pass == 1 ? latch_bif_hold : model_bif_hold;
        mock_irq_lock_hook_at = pass == 1 ? 1 : pass == 2 ? 3 : 5;
        from = mmio_n;
        engine_run_work(NULL);
        CHECK(hold_snap_kept() && !mock_irq_lock_hook && e->state == ENGINE_WEDGED && r->held);
        CHECK(writes_to(from, REG_SOFT_RESET) == 0 && writes_to(from, 0x428) == 0);
        CHECK((rgn1[0] == 0xdeadbeefU) == (pass < 3) &&
              scene_holds(f.scene, 32u | 32u << 16) == (pass == 3));
        CHECK(pass == 1 ? rgn0[0] == 0xdeadbeefU : rgn0[0] == 0x08000000u);
        CHECK(!scratch || scratch->r3d_events == e->mk.image->r3d_free);
        mock_irq_lock_hook = NULL;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* engine_start_ta clears its live scene root only while ready, each
 * page zeroed under the IRQ lock. A HOLD before the start's first check (pass 0):
 * no clear. A HOLD at the first page's flush (pass 1): the second page is not
 * zeroed. Neither routes nor writes the TA program. */
static void test_root_clear_after_hold(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a;
        struct file_parts f;
        u32 *root0, *root1;
        unsigned from;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        root0 = page_address(f.scene->pages[0]);
        root1 = page_address(f.scene->pages[1]);
        memset(root0, 0xa5, PAGE_SIZE);
        memset(root1, 0xa5, PAGE_SIZE);
        a = job3d(&f, 1);
        a->clear_count = 2;
        CHECK(engine_sched_run(&e->sched) == 1 && e->start_ta == a);
        if (pass == 0) {
            /* start_work's section, then the start's first check */
            mock_irq_lock_hook = model_bif_hold;
            mock_irq_lock_hook_at = 2;
        } else {
            hold_flush_at = root0;
            hold_flush_nth = 1;
            mock_flush_hook = hold_flush_hook;
        }
        from = mmio_n;
        engine_run_work(NULL);
        CHECK(!mock_irq_lock_hook && !mock_flush_hook && e->state == ENGINE_WEDGED && a->held);
        CHECK(writes_to(from, REG_BIF_BANK0) == 0 && writes_to(from, a->ta[0].offset) == 0);
        CHECK(root1[0] == 0xa5a5a5a5U && root1[PAGE_SIZE / 4 - 1] == 0xa5a5a5a5U);
        CHECK(pass == 0 ? root0[0] == 0xa5a5a5a5U : !root0[0] && !root0[PAGE_SIZE / 4 - 1]);
        mock_irq_lock_hook = NULL;
        mock_flush_hook = NULL;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* The TA hand-off doorbell word (ctrl->ta_notify_seq) is stored under the
 * IRQ lock while ready. run_job (pass 0): a 2D job waits behind the MK's TA; a BIF
 * fault raised in run_job's section lands at its unlock, after its request. The
 * TA start (pass 1): a 3D job waits when the MK's TA is armed; a fault raised in
 * the arm's section lands at its unlock, and the request finds the engine lost.
 * Either way no word is stored after the HOLD. */
static void test_ta_notify_after_hold(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        struct poulsback_mk_scratch_page *scratch;
        struct poulsback_mk_ctrl_page *ctrl;
        struct poulsback_engine *e = chain_boot();
        struct poulsback_job *a, *b, *x;
        struct file_parts f;
        if (!e)
            break;
        ctrl = page_address(e->mk.pages[5]);
        scratch = page_address(e->mk.pages[6]);
        open_file(e, &f);
        hold_snap_p[0] = &ctrl->ta_notify_seq;
        hold_snap_n = 1;
        if (!pass) {
            a = job3d(&f, 1);
            CHECK(engine_sched_run(&e->sched) == 1 && e->ta_job == a && e->mk.ta3d_active);
            ctrl->ta_notify_seq = 0xdeadU;
            x = job2d(&f, 16, 2);
            hold_snap_arm();
            mock_irq_lock_hook = latch_bif_hold;
            mock_irq_lock_hook_at = 1;
            CHECK(engine_sched_run(&e->sched2d) == 1);
            CHECK(hold_snap_kept() && x->held);
        } else {
            /* the 2D job runs; A and B wait for it */
            x = job2d(&f, 16, 2);
            CHECK(engine_sched_run(&e->sched2d) == 1 && scratch->twod_active);
            a = job3d(&f, 1);
            a->clear_count = 0;
            b = job3d(&f, 1);
            CHECK(engine_sched_run(&e->sched) == 2 && e->wait3d[0] == a && e->wait3d[1] == b);
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
            CHECK(e->start_ta == a && e->wait3d[0] == b);
            ctrl->ta_notify_seq = 0xdeadU;
            hold_snap_arm();
            /* start_work's section, the start's first check, its arm */
            mock_irq_lock_hook = latch_bif_hold;
            mock_irq_lock_hook_at = 3;
            engine_run_work(NULL);
            CHECK(hold_snap_kept() && a->held && b->held);
        }
        /* run_job's request precedes the HOLD in its section; the start's finds it lost */
        CHECK(!mock_irq_lock_hook && e->state == ENGINE_WEDGED &&
              ctrl->ta_notify_seq == (pass ? 0xdeadU : e->mk.ta3d_expect));
        mock_irq_lock_hook = NULL;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
    chain_end();
}

/* The split's DPM link and stored-state edit groups go under the IRQ
 * lock while ready. The move, a HOLD after its STORE at the region's read (pass
 * 0): the page, region head and tail words unchanged. The reissue, a HOLD at its
 * free-list read (pass 1): the prev and next links unchanged; a HOLD at its last
 * group (pass 2, landing at the group's unlock): that group whole before it, the
 * state load refused. test_find_reissue is the READY control. */
static void test_spm_links_after_hold(void)
{
    for (unsigned pass = 0; pass < 3; pass++) {
        struct poulsback_engine *e = boot();
        struct poulsback_job *a = NULL;
        struct file_parts f;
        u32 *table;
        bool found;
        int ret;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        if (!pass) {
            a = job3d(&f, 1);
            a->state_table = poulsback_scene_state_table(a->scene);
            engine_sched_run(&e->sched);
            engine_run_work(NULL);
            table = engine_mte_table(a);
        } else {
            table = reissue_setup(e, &f, &a, 11U);
        }
        CHECK(table != NULL);
        if (!table)
            return;
        if (!pass) {
            table[10] = 1U << 16 | 40U;
            table[11] = 40U;
            *engine_mte_pt(e, 40) = 0xffffffffU;
            e->mte_page = 40;
            e->mte_rgn = 5;
            hold_snap_p[0] = engine_mte_pt(e, 40);
            hold_snap_p[1] = &table[10];
            hold_snap_p[2] = &table[11];
            hold_snap_n = 3;
            hold_snap_arm();
            hold_flush_at = &table[10];
            hold_flush_nth = 1;
            mock_flush_hook = hold_flush_hook;
            ret = engine_mte_move(e, a, &found);
        } else {
            hold_snap_p[0] = engine_mte_pt(e, 10);
            hold_snap_p[1] = engine_mte_pt(e, 12);
            hold_snap_p[2] = &table[6];
            hold_snap_p[3] = &table[7];
            hold_snap_n = 4;
            hold_snap_arm();
            if (pass == 1) {
                hold_read_reg = REG_DPM_FREE_STATUS2;
                hold_read_nth = 1;
            } else {
                hold_flush_at = &table[6];
                hold_flush_nth = 2; /* its read, then the last group's */
                mock_flush_hook = hold_flush_hook;
            }
            ret = engine_spm_find(e, a);
        }
        csm_at = NULL;
        CHECK(ret != 0 && hold_snap_kept() && e->state == ENGINE_WEDGED && a->held);
        CHECK(!mock_flush_hook && !hold_read_nth && e->reissues == 0);
        CHECK(pass != 2 || (table[6] != (1U << 16 | 20U) && table[7] != (0x00070000U | 20U)));
        mock_flush_hook = NULL;
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

static struct poulsback_engine *park_race_engine;
static void park_race_dispatch(void)
{
    engine_park_hook = NULL;
    CHECK(engine_sched_run(&park_race_engine->sched) == 1);
}
static void park_race_finish(void)
{
    engine_sleep_hook = NULL;
    engine_run_work(park_race_engine->wq);
    play_3d();
    engine_sched_finish(
        container_of(park_race_engine->sched.pending_list.next, struct drm_sched_job, list));
}

/* Dispatch after the first sample, before the scheduler reaches parkme. */
static void test_sleep_park_race(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, sleeps = engine_sleeps;
    struct poulsback_engine *e = boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    job3d(&f, 0);
    park_race_engine = e;
    engine_park_hook = park_race_dispatch;
    engine_sleep_hook = park_race_finish;
    CHECK(!poulsback_engine_sleep_prepare(dev));
    CHECK(engine_sleeps > sleeps && !engine_sleep_hook && !e->ta_job && !e->start_ta);
    engine_sleep_hook = NULL;
    poulsback_engine_sleep_complete(dev);
    engine_sched_done(&e->sched);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

static void park_race_slotless(void)
{
    engine_park_hook = NULL;
    atomic_inc(mock_sched_running(&park_race_engine->sched));
}
static void park_race_slotless_done(void)
{
    engine_sleep_hook = NULL;
    CHECK(park_race_engine->sched.work_tdr.armed && park_race_engine->idle_work.armed);
    atomic_dec(mock_sched_running(&park_race_engine->sched));
}

/* A dispatched job can be counted before it reaches an engine slot. */
static void test_sleep_slotless_dispatch(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, sleeps = engine_sleeps;
    struct poulsback_engine *e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    park_race_engine = e;
    mod_delayed_work(system_percpu_wq, &e->sched.work_tdr, 100);
    mod_delayed_work(system_percpu_wq, &e->idle_work, 100);
    engine_park_hook = park_race_slotless;
    engine_sleep_hook = park_race_slotless_done;
    CHECK(!poulsback_engine_sleep_prepare(dev));
    CHECK(engine_sleeps > sleeps && !engine_sleep_hook && e->quiesced);
    engine_sleep_hook = NULL;
    poulsback_engine_sleep_complete(dev);
    unload_clean(pages, heap);
}

/* S3 with the resident MK: suspend disarms it before the deinit writes, the
 * platform restores the probe state and resume re-arms it cold. */
static struct poulsback_engine *sleep_mk_boot(void)
{
    struct poulsback_engine *e = boot();
    CHECK(e != NULL && e->mk.ready);
    if (!e)
        return NULL;
    CHECK(poulsback_engine_sleep_prepare(dev) == 0 && e->quiesced && e->mk.ready);
    CHECK(poulsback_engine_sleep_suspend(dev) == 0 && e->off && !e->mk.ready);
    CHECK(REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == 0 && REG(REG_HOST_ENABLE) == 0);
    /* S3 loses the SGX registers; the platform restores the probe state. */
    CHECK(sgx_power(true) == 0);
    return e;
}

static void test_system_sleep_mk(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, releases, infos;
    struct poulsback_mk_scratch_page *scratch;
    struct poulsback_mk_ctrl_page *ctrl;
    struct poulsback_engine *e;
    struct poulsback_job *j2;
    struct file_parts f;

    mk = true;
    mk_mock_stall = false;
    mk_kick_hook = mk_mock_kick;
    e = sleep_mk_boot();
    if (e) {
        ctrl = page_address(e->mk.pages[5]);
        scratch = page_address(e->mk.pages[6]);
        infos = engine_drm_infos;
        CHECK(poulsback_engine_sleep_resume(dev, 0) == 0 && !e->off);
        /* one line: the programming result and the MK re-arm time */
        CHECK(engine_drm_infos == infos + 1);
        CHECK(e->mk.ready && e->mk.kicker == 1U && ctrl->init_done == 1U);
        CHECK(REG(REG_HOST_ENABLE) == ENGINE_HOST_ENABLE_MK &&
              REG(POULSBACK_MK_REG_EVENT_PDS_ENABLE) == POULSBACK_MK_PDS_ENABLE_BASE);
        poulsback_engine_sleep_complete(dev);
        CHECK(!e->quiesced && !mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d));
        /* The ring restarts empty and the MK feeds and completes the first 2D job. */
        CHECK(ctrl->ring.write_idx == ctrl->ring.read_idx);
        open_file(e, &f);
        j2 = job2d(&f, 16, 2);
        CHECK(engine_sched_run(&e->sched2d) == 1 && j2->fed == 16U && e->mk.twod_active &&
              scratch->twod_jobs == 1U);
        REG(REG_TWOD_BLIT_STATUS) = (j2->start + 2U) & TWOD_COUNT;
        mk_mock_twod_complete_event(e);
        CHECK(dma_fence_is_signaled(j2->done) && scratch->twod_done_seq == 1U &&
              e->twod_irqs == 0U);
        CHECK(engine_sched_done(&e->sched2d) == 1);
        close_file(&f);
        gem_rcu_grace();
        unload_clean(pages, heap);
    }
    /* A USSE task or an MK command after prepare refuses the suspend in its
     * IRQ-lock section: nothing written, the MK kept, complete reopens. */
    e = boot();
    CHECK(e && e->mk.ready);
    if (e) {
        unsigned writes;
        ctrl = page_address(e->mk.pages[5]);
        CHECK(poulsback_engine_sleep_prepare(dev) == 0 && e->quiesced);
        REG(REG_USE0_DM_SLOT) = 0xaaaaaaabU;
        writes = mmio_writes;
        CHECK(poulsback_engine_sleep_suspend(dev) == -EBUSY);
        CHECK(mmio_writes == writes && !e->off && e->mk.ready && e->state == ENGINE_READY);
        REG(REG_USE0_DM_SLOT) = USE_DM_SLOTS_IDLE;
        ctrl->ring.write_idx++;
        CHECK(poulsback_engine_sleep_suspend(dev) == -EBUSY);
        CHECK(mmio_writes == writes && !e->off && e->mk.ready);
        ctrl->ring.write_idx--;
        poulsback_engine_sleep_complete(dev);
        CHECK(!e->quiesced && !e->power_closed && !mock_sched_parked(&e->sched));
        unload_clean(pages, heap);
    }
    /* A cold re-arm that never reports init is an unknown outcome (HOLD). */
    e = sleep_mk_boot();
    if (e) {
        releases = engine_releases;
        pages = mock_pages_live;
        mk_mock_stall = true;
        CHECK(poulsback_engine_sleep_resume(dev, 0) == -ETIMEDOUT);
        CHECK(e->state == ENGINE_WEDGED && e->off && !e->mk.ready);
        mk_mock_stall = false;
        poulsback_engine_sleep_complete(dev);
        CHECK(e->power_closed && !mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d));
        poulsback_engine_unload(dev);
        CHECK(!engine && engine_releases == releases && mock_pages_live == pages);
        engine_fini_left = 0;
        reboot(e);
    }
    mk = false;
    mk_kick_hook = NULL;
}

static void test_system_sleep(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    u32 skips, recovery;
    struct poulsback_engine *e;
    struct file_parts f;
    struct poulsback_job *late;

    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    mod_delayed_work(system_percpu_wq, &e->sched.work_tdr, 100);
    mod_delayed_work(system_percpu_wq, &e->sched2d.work_tdr, 100);
    CHECK(poulsback_engine_sleep_prepare(dev) == 0);
    CHECK(!e->sched.work_tdr.armed && !e->sched2d.work_tdr.armed);
    CHECK(e->power_closed && e->quiesced && !e->power_work.armed);
    CHECK(mock_sched_parked(&e->sched) && mock_sched_parked(&e->sched2d));
#if MOCK_SCHED_WQ
    /* A wake-up that read the scheduler before the park and queues only now runs nothing. */
    CHECK(!queue_work(e->sched.submit_wq, &e->sched.work_run_job) &&
          !queue_work(e->sched2d.submit_wq, &e->sched2d.work_run_job) &&
          !queue_work(e->sched.submit_wq, &e->sched.work_free_job) &&
          !queue_work(e->sched2d.submit_wq, &e->sched2d.work_free_job));
#endif
    CHECK(!engine_queued(e->wq) && !engine_queued(e->wq2d));
    /* A job pushed now (clipped away) waits, and runs after the park with no other push. */
    late = job2d(&f, 0, 0);
    CHECK(engine_sched_run(&e->sched2d) == 0);
    /* Cancellation must reopen both schedulers without reprogramming the GPU. */
    from = mmio_n;
    poulsback_engine_sleep_complete(dev);
    CHECK(!e->power_closed && !e->quiesced && e->state == ENGINE_READY);
    CHECK(!mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d) && mmio_n == from);
    CHECK(engine_sched_run(&e->sched2d) == 1 && dma_fence_is_signaled(late->done) &&
          engine_sched_done(&e->sched2d) == 1);
    /* no program: the next TA skips its root clear */
    skips = e->root_skips;
    idle_3d(e, &f);
    CHECK(e->root_skips == skips + 1);
    CHECK(poulsback_engine_sleep_prepare(dev) == 0);
    CHECK(poulsback_engine_sleep_suspend(dev) == 0 && e->off && !model_off);
    CHECK(psb_sgx_power(dev, false) == 0 && model_off);
    /* The platform restores the island before asking the engine to program it. */
    CHECK(psb_sgx_power(dev, true) == 0);
    CHECK(poulsback_engine_sleep_resume(dev, 0) == 0 && !e->off);
    CHECK(e->quiesced && e->power_closed);
    poulsback_engine_sleep_complete(dev);
    CHECK(!e->quiesced && !e->power_closed && e->state == ENGINE_READY);
    /* the resume programmed the engine: the next TA clears its root (recovery) */
    recovery = e->root_clears[ENGINE_ROOT_RECOVERY];
    skips = e->root_skips;
    idle_3d(e, &f);
    CHECK(e->root_clears[ENGINE_ROOT_RECOVERY] == recovery + 1 && e->root_skips == skips);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

static void test_system_sleep_restore_failed(bool program_error)
{
    struct poulsback_engine *e;
    unsigned from, pages, releases;

    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    CHECK(poulsback_engine_sleep_prepare(dev) == 0);
    CHECK(poulsback_engine_sleep_suspend(dev) == 0 && e->off && !model_off);
    CHECK(psb_sgx_power(dev, false) == 0 && model_off);
    if (program_error) {
        CHECK(psb_sgx_power(dev, true) == 0);
        invaldc_stuck = true; /* Fail the readback after restoring requester bases. */
    }
    from = mmio_n;
    pages = mock_pages_live;
    releases = engine_releases;
    int error = program_error ? 0 : -ETIMEDOUT;
    CHECK(poulsback_engine_sleep_resume(dev, error) == (program_error ? -EIO : error));
    CHECK(e->state == ENGINE_WEDGED && e->off && e->power_closed);
    CHECK((program_error ? mmio_n > from : mmio_n == from) && mock_pages_live == pages);
    from = mmio_n;
    model_off = true; /* A later callback must keep diagnostics and teardown off the BAR. */
    poulsback_engine_sleep_complete(dev);
    CHECK(e->power_closed && !e->quiesced);
    CHECK(!mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d));
    poulsback_engine_unload(dev);
    CHECK(!engine && engine_fini_left == 0 && engine_releases == releases);
    CHECK(mock_pages_live == pages && mmio_n == from);
    engine_fini_left = 0;
    model_off = false;
    reboot(e);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

static void test_system_sleep_idle_off(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e;
    struct file_parts f;

    engine_sgx_island = true;
    engine_sgx_power_hook = sgx_power;
    sgx_offs = sgx_ons = 0;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off && model_off);
    from = mmio_n;
    CHECK(!poulsback_engine_sleep_prepare(dev));
    CHECK(e->off && e->quiesced && e->power_closed && model_off);
    CHECK(sgx_ons == 0 && mmio_n == from);
    poulsback_engine_sleep_complete(dev);
    CHECK(e->off && !e->quiesced && !e->power_closed && model_off);
    CHECK(sgx_ons == 0 && mmio_n == from);

    CHECK(!poulsback_engine_sleep_prepare(dev));
    CHECK(!poulsback_engine_sleep_suspend(dev) && e->off && model_off);
    CHECK(sgx_ons == 0 && mmio_n == from);
    CHECK(!psb_sgx_power(dev, false) && model_off);
    CHECK(!psb_sgx_power(dev, true) && !model_off);
    CHECK(!poulsback_engine_sleep_resume(dev, 0) && !e->off);
    poulsback_engine_sleep_complete(dev);
    CHECK(!e->quiesced && !e->power_closed && sgx_ons == 1);
    idle_3d(e, &f);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
    engine_sgx_island = false;
    engine_sgx_power_hook = NULL;
}

static void test_system_sleep_restore_failed_program(void)
{
    test_system_sleep_restore_failed(true);
}

static void test_system_sleep_restore_failed_platform(void)
{
    test_system_sleep_restore_failed(false);
}

/* The SGX core reset (docs/internals/kernel/execution.md "Recovery"): a job timeout, a BIF fault
 * and an unsplittable second out of memory each end in a recovery instead of a HOLD. Every job the
 * loss found fails with -EIO; the address space of a job on the GPU is held (directory, tables
 * and pages kept, no later job of it runs); a file whose job only waited, and a file idle at the
 * loss, keep running; the engine is ready with no error and the module is not pinned. */
enum recover_cause { RECOVER_TIMEOUT, RECOVER_FAULT, RECOVER_OOM };
static void recover_case(enum recover_cause cause)
{
    struct poulsback_engine *e;
    struct file_parts f, g, h;
    struct poulsback_job *a, *b, *c, *d;
    unsigned retained;
    int mods;
    gpu_recovery = true;
    reset_model = true;
    engine_sgx_power_hook = sgx_power;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    open_file(e, &h);
    a = job3d(&f, 2);
    b = job3d(&h, 1);
    engine_sched_run(&e->sched);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && e->wait3d[0] == b);
    mods = gem_module.refs;
    switch (cause) {
    case RECOVER_TIMEOUT:
        CHECK(engine_sched_timeout(&e->sched) == &a->base);
        break;
    case RECOVER_FAULT:
        model_bif_hold();
        break;
    case RECOVER_OOM:
        raise(EV_OOM_MT);
        engine_run_work(NULL);
        CHECK(a->oom_resumed);
        raise(EV_OOM_GBL);
        break;
    }
    CHECK(a->held && !b->held && a->done->error == -EIO && b->done->error == -EIO &&
          a->base.s_fence->finished.error == -EIO && b->base.s_fence->finished.error == -EIO);
    CHECK(poulsback_vm_held(f.vm) && !poulsback_vm_held(h.vm) && !poulsback_vm_held(g.vm) &&
          !poulsback_vm_frozen());
    retained = jobs_retained;
    REG(0xa0c) = REG(0xa10) = REG(0xa14) = 0x800000; /* the unused code banks */
    engine_run_work(NULL);                           /* the recovery */
    CHECK(e->state == ENGINE_READY && !e->error && gem_module.refs == mods);
    CHECK(!REG(0xa0c) && !REG(0xa10) && !REG(0xa14));
    CHECK(strstr(show(e), "state ready error 0 ") != NULL);
    done_both(e);
    CHECK(jobs_retained >= retained + 1); /* the held job's BOs and scene, for good */
    /* the idle file and the waiting job's file run; the lost space's next job fails */
    c = job3d(&g, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play_3d();
    CHECK(c->done && dma_fence_is_signaled(c->done) && !c->done->error && !c->held);
    done_both(e);
    c = job3d(&h, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play_3d();
    CHECK(c->done && dma_fence_is_signaled(c->done) && !c->done->error && !c->held);
    done_both(e);
    d = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && d->base.s_fence->finished.error == -EIO);
    done_both(e);
    close_file(&h);
    close_file(&g);
    close_file(&f);
    reboot(NULL);
out:
    engine_sgx_power_hook = NULL;
    reset_model = false;
    gpu_recovery = false;
}

static void test_recover_timeout(void)
{
    recover_case(RECOVER_TIMEOUT);
}

static void test_recover_fault(void)
{
    recover_case(RECOVER_FAULT);
}

static void test_recover_oom(void)
{
    recover_case(RECOVER_OOM);
}

static struct poulsback_engine *recover_boot(void)
{
    gpu_recovery = true;
    reset_model = true;
    engine_sgx_power_hook = sgx_power;
    return boot();
}

static void recover_done(void)
{
    reboot(NULL);
    engine_sgx_power_hook = NULL;
    reset_model = false;
    reset_faults = reset_drained = reset_fault_addr = 0;
    gpu_recovery = false;
}

/* A command stream that links back into itself runs out of memory after each partial render, always
 * within the job's time: the job is lost after more of them than any scene has, and the GPU works on
 * for the others, whose scenes may be split as well. */
static void test_split_endless(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a, *b;
    struct file_parts f, g;
    unsigned parts = 0;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    a = job_split(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    while (e->state == ENGINE_READY && !a->held && parts < 2000) {
        mmio_n = 0;
        split_oom(e, 2);
        raise(EV_TA_TERMINATE);
        engine_run_work(NULL);
        REG(REG_DPM_PAGE_STATUS) = 0;
        raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        err_log[0] = 0;
        engine_run_work(e->wq);
        parts++;
    }
    CHECK(parts == ENGINE_SPM_PARTS_MAX + 1U && a->partials == ENGINE_SPM_PARTS_MAX && a->held &&
          a->done->error == -EIO && e->recover_cause == -ETIMEDOUT &&
          strstr(err_log, "goes on after 1024 partial renders: lost"));
    engine_run_work(NULL); /* the recovery */
    CHECK(e->state == ENGINE_READY && !e->error);
    done_both(e);
    b = job_split(&g, 1);
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    split_oom(e, 2);
    raise(EV_TA_TERMINATE);
    engine_run_work(NULL);
    REG(REG_DPM_PAGE_STATUS) = 0;
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(e->wq);
    CHECK(b->partials == 1);
    play_3d();
    CHECK(b->done && dma_fence_is_signaled(b->done) && !b->done->error && !b->held);
    done_both(e);
    close_file(&f);
    close_file(&g);
    recover_done();
}

/* The USE cache invalidates of raster-only rasters (docs/internals/kernel/engine.md "Raster-only
 * jobs"), over use_cache_write's model, with mk on or off. A raster that starts beside a TA makes
 * none: it was queued before the TA started, whose own start invalidated with the USSE idle. A job
 * with newer code (written later, or in a new buffer at a freed one's address) waits for the TA's
 * end or for the next TA's start, so an invalidate always comes between. */
static void test_raster_use_cache(void)
{
    unsigned from;
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *ro[4], *w, *t;
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    run_3d_alone(e, &f); /* F's free list is loaded, so its TAs join */

    /* R0 alone, W's TA beside it with R1 queued: one invalidate each, W's while DMS_CTRL
     * stops the PDS */
    ro[0] = job_ro(&f);
    ro[1] = job_ro(&f);
    w = job3d(&f, 1);
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 3);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[0] && e->ready3d[0] == ro[1] && e->ta_job == w &&
          writes_to(from, REG_USE_CACHE) == 2);
    /* new code, and a job that runs it, while W's TA runs: R1 starts without an invalidate, R2
     * does not start */
    ro[2] = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1);
    from = mmio_n;
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[1] && e->ta_job == w && e->wait3d[0] == ro[2] &&
          !writes_to(from, REG_USE_CACHE) && find_write((int)from, 0x428, 1) >= 0);
    /* out of memory: R1 is all there is to drain, and W resumes without an invalidate */
    raise(EV_OOM_MT);
    CHECK(e->oom_drain == w);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(!e->oom_drain && w->oom_resumed && e->ta_job == w && !e->raster_job &&
          !writes_to(from, REG_USE_CACHE));
    /* W's raster, then R2's: each with no TA running, each with its invalidate */
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->raster_job == w && writes_to(from, REG_USE_CACHE) == 1);
    ro[3] = job_ro(&f);
    t = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 2);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[2] && !e->ta_job && writes_to(from, REG_USE_CACHE) == 2);
    /* R2 ends: R3's raster; the reserve's ZLS keeps T waiting until nothing rasters */
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[3] && !e->ta_job && writes_to(from, REG_USE_CACHE) == 3);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->ta_job == t);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(t->done) && !e->raster_job && !e->ta_job);

    /* W's start is put back (the 3D's USSE does not drain): no invalidate reached it, and R1
     * then starts with no TA running, with its own */
    ro[0] = job_ro(&f);
    ro[1] = job_ro(&f);
    w = job3d(&f, 1);
    usse_busy_reads = ~0U;
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 3);
    engine_run_work(NULL);
    usse_busy_reads = 0;
    CHECK(e->ta_deferred == 1 && !e->ta_job && e->raster_job == ro[0] &&
          writes_to(from, REG_USE_CACHE) == 1);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[1] && !e->ta_job && writes_to(from, REG_USE_CACHE) == 2);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->ta_job == w);

    /* A loss, the core's reset, then another space's jobs: the first raster invalidates, the TA
     * too, the raster beside it does not. */
    model_bif_hold();
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    open_file(e, &g);
    ro[0] = job_ro(&g);
    ro[1] = job_ro(&g);
    w = job3d(&g, 1);
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 3);
    engine_run_work(NULL);
    CHECK(e->raster_job == ro[0] && writes_to(from, REG_USE_CACHE) >= 1);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END);
    engine_run_work(NULL);
    CHECK(e->ta_job == w);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(dma_fence_is_signaled(w->done) && !w->done->error);
    done_both(e);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* JOB of F on the GPU (its TA), then its timeout: the loss. */
static struct poulsback_job *recover_lose(struct poulsback_engine *e, struct file_parts *f)
{
    struct poulsback_job *job = job3d(f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(engine_sched_timeout(&e->sched) == &job->base);
    return job;
}

/* The waits of a reset, in the log from FROM on: a read of SOFT_RESET, then 10 us before the next
 * access. */
static unsigned reset_waits(unsigned from)
{
    unsigned n = 0;
    for (; from + 1U < mmio_n; from++)
        n += !mmio_log[from].write && mmio_log[from].offset == REG_SOFT_RESET &&
             mmio_at[from + 1U] - mmio_at[from] >= 10000U;
    return n;
}

/* The reset's order and its drain: the BIF paused and its pending fault cleared, every
 * unit into reset, every requester on the reset directory, all but the BIF out of reset;
 * two faults drained through the dummy page, each mapping gone after its cycle; the
 * program as at a wake. A drain past its bound ends in the HOLD: frozen, pinned, -EIO. */
static void test_recover_drain(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    int pause, reset, base0, release, mods;
    unsigned from;
    CHECK(e != NULL && e->reset_pd && e->reset_pt && e->reset_page);
    if (!e)
        goto out;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    reset_faults = 2;
    model_bif_hold();
    CHECK(e->state == ENGINE_RECOVERING && a->held && poulsback_vm_held(f.vm) &&
          engine_queued(system_dfl_wq) == 1 && e->recover_cause == -EFAULT);
    from = mmio_n;
    engine_run_work(NULL);
    pause = find_write((int)from, REG_BIF_CTRL, BIF_CTRL_PAUSE);
    reset = find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ALL);
    base0 = find_write((int)from, REG_BIF_BASE0, (u32)page_to_phys(e->reset_pd));
    release = find_write((int)from, REG_SOFT_RESET, SOFT_RESET_ALL_BUT_BIF);
    /* No event starts a PDS task through the reset (the PDS has no reset bit). */
    CHECK(find_write((int)from, POULSBACK_MK_REG_EVENT_PDS_ENABLE, 0) >= 0 &&
          find_write((int)from, POULSBACK_MK_REG_EVENT_PDS_ENABLE, 0) < pause);
    CHECK(pause >= 0 &&
          find_write(pause, REG_BIF_CTRL, BIF_CTRL_PAUSE | BIF_CTRL_CLEAR_FAULT) > pause);
    CHECK(reset > pause && base0 > reset && release > base0);
    /* Three for the pause and the pending fault, five up to the drain, four for each fault, one at
     * the end. */
    CHECK(reset_waits((unsigned)pause) == 3 + 5 + 2 * 4 + 1);
    CHECK(e->recover_pending == 1 && e->recover_drain == 2 && reset_faults == 0 &&
          reset_drained == 2 && e->recover_fault_stat[0] == 0x4020U &&
          e->recover_fault_addr[0] == 0x40002000U);
    CHECK(e->state == ENGINE_READY && !e->error && e->recoveries == 1 && e->retained == 1 &&
          e->held == 0 && !e->recover_ret);
    CHECK(find_write(release, REG_HOST_ENABLE, mk ? ENGINE_HOST_ENABLE_MK : ENGINE_HOST_ENABLE) >
          release);
    CHECK(((u32 *)page_address(e->reset_pd))[0x40000000U >> 22] == 0 &&
          ((u32 *)page_address(e->reset_pt))[2] == 0 && ((u32 *)page_address(e->reset_pt))[1] == 0);
    CHECK(strstr(show(e), "recovery enabled 1 recoveries 1 failures 0 ") != NULL &&
          strstr(show_text, "recovery drain 1 stat 00004020 addr 40001000\n") != NULL &&
          strstr(show_text, "recovery regs 12c=") != NULL && strstr(show_text, " 004=") != NULL);
    done_both(e);
    /* a drain that never ends: the HOLD */
    open_file(e, &g);
    mods = gem_module.refs;
    a = job3d(&g, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    reset_faults = 1000;
    model_bif_hold();
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_WEDGED && e->recover_failures == 1 && e->recover_ret == -ETIMEDOUT &&
          e->error == -ETIMEDOUT && e->recover_drain == ENGINE_RESET_DRAIN_MAX + 1);
    CHECK(poulsback_vm_frozen() && gem_module.refs == mods + 2 && a->held && e->held == 1);
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO) && poulsback_engine_lost(dev));
    done_both(e);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* ENGINE_RECOVER_STORM recoveries within the window; the next loss is a HOLD. On a fresh
 * boot, a loss after the window recovers again. */
static void test_recover_storm(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f[ENGINE_RECOVER_STORM + 2];
    u32 i;
    CHECK(e != NULL);
    if (!e)
        goto out;
    for (i = 0; i <= ENGINE_RECOVER_STORM; i++) {
        open_file(e, &f[i]);
        recover_lose(e, &f[i]);
        engine_run_work(NULL);
        done_both(e);
    }
    CHECK(e->recoveries == ENGINE_RECOVER_STORM && e->recover_storms == 1 &&
          e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT);
    for (i = 0; i <= ENGINE_RECOVER_STORM; i++)
        close_file(&f[i]);
    reboot(NULL);
    e = boot();
    CHECK(e != NULL);
    if (!e)
        goto out;
    for (i = 0; i <= ENGINE_RECOVER_STORM + 1; i++) {
        if (i == ENGINE_RECOVER_STORM)
            engine_clock_ns += (u64)ENGINE_RECOVER_WINDOW_MS * NSEC_PER_MSEC;
        open_file(e, &f[i]);
        recover_lose(e, &f[i]);
        engine_run_work(NULL);
        done_both(e);
    }
    CHECK(e->recoveries == ENGINE_RECOVER_STORM + 2 && !e->recover_storms &&
          e->state == ENGINE_READY);
    for (i = 0; i <= ENGINE_RECOVER_STORM + 1; i++)
        close_file(&f[i]);
out:
    recover_done();
}

/* Every slot whose job may have reached the GPU holds its space; a 2D job waiting for
 * its start and an unchained waiting 3D job do not (the MK knows neither). */
static void test_recover_retain_slots(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f[3];
    struct poulsback_job **slot[10], *fake[3] = {NULL, NULL, NULL};
    struct poulsback_vm *vms[ENGINE_GPU_JOBS];
    unsigned long irq;
    u32 i;
    CHECK(e != NULL);
    if (!e)
        goto out;
    slot[0] = &e->ta_job;
    slot[1] = &e->start_ta;
    slot[2] = &e->start_raster;
    slot[3] = &e->raster_job;
    slot[4] = &e->job2d;
    slot[5] = &e->start2d;
    slot[6] = &e->chain_inflight;
    slot[7] = &e->ready3d[POULSBACK_OVERLAP_JOBS_3D - 1U];
    slot[8] = &e->chain2d[POULSBACK_MK_BUF_SLOTS - 2U];
    slot[9] = &e->wait3d[0];
    for (i = 0; i < 3; i++) {
        open_file(e, &f[i]);
        fake[i] = kzalloc(sizeof(*fake[i]), GFP_KERNEL);
        CHECK(fake[i] != NULL);
        if (!fake[i])
            goto close;
        fake[i]->vm = f[i].vm;
    }
    irq = sgx535_engine_irq_lock();
    e->wait2d[0] = fake[1];
    e->wait3d[1] = fake[2]; /* unchained */
    CHECK(engine_gpu_spaces_locked(e, vms) == 0);
    for (i = 0; i < 10; i++) {
        fake[0]->chain_id = i == 9 ? 1U : 0U; /* a waiting 3D job counts once chained */
        *slot[i] = fake[0];
        CHECK(engine_gpu_spaces_locked(e, vms) == 1 && vms[0] == f[0].vm);
        *slot[i] = NULL;
    }
    fake[0]->chain_id = 0;
    e->raster_job = fake[0];
    e->job2d = fake[0]; /* one space, held once */
    engine_retain_locked(e);
    CHECK(poulsback_vm_held(f[0].vm) && e->recover_spaces == 1 && e->recover_vms[0] == f[0].vm);
    CHECK(!poulsback_vm_held(f[1].vm) && !poulsback_vm_held(f[2].vm));
    CHECK(engine_recover_held_locked(e, f[0].vm) && !engine_recover_held_locked(e, f[1].vm));
    CHECK(engine_gpu_spaces_locked(e, vms) == 0); /* held already */
    e->raster_job = NULL;
    e->job2d = NULL;
    e->wait2d[0] = NULL;
    e->wait3d[1] = NULL;
    sgx535_engine_irq_unlock(irq);
    CHECK(poulsback_engine_vm_lost(e, f[0].vm) && !poulsback_engine_vm_lost(e, f[1].vm));
close:
    for (i = 0; i < 3; i++) {
        kfree(fake[i]);
        close_file(&f[i]);
    }
    /* no loss: the idle engine unloads and frees itself (reboot frees a kept one) */
    poulsback_engine_unload(dev);
    CHECK(!engine);
out:
    recover_done();
}

/* A loss that would hold more spaces than a boot's recoveries may is the HOLD. */
static void test_recover_ceiling(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    e->recover_spaces = ENGINE_RECOVER_SPACES;
    recover_lose(e, &f);
    CHECK(e->state == ENGINE_WEDGED && e->recover_ceilings == 1 && !e->recoveries &&
          e->error == -ETIMEDOUT && poulsback_vm_frozen());
    CHECK(strstr(show(e), " spaces 16 ceilings 1\n") != NULL);
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* A quiesce at its limit puts a loss in HOLD before the queued recovery runs: the recovery does
 * nothing, without a warning, and wakes a job that waits for it (pass 1), which is refused. */
static void hold_instead(void)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    unsigned long irq = sgx535_engine_irq_lock();
    engine_hold_all_locked(e, -ETIMEDOUT);
    sgx535_engine_irq_unlock(irq);
}
static void test_recover_after_hold(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        struct poulsback_engine *e = recover_boot();
        struct poulsback_job *waits = NULL;
        struct file_parts f, g;
        unsigned warnings = mock_warnings;
        CHECK(e != NULL);
        if (!e)
            goto out;
        open_file(e, &f);
        open_file(e, &g);
        recover_lose(e, &f);
        CHECK(e->state == ENGINE_RECOVERING);
        if (pass) {
            waits = job3d(&g, 1);
            mock_wait_hook = hold_instead;
            engine_sched_run(&e->sched);
            CHECK(!mock_wait_hook && !engine_queued(system_dfl_wq) && !waits->done);
        } else {
            hold_instead();
        }
        engine_run_work(NULL);
        CHECK(e->state == ENGINE_WEDGED && !e->recoveries && mock_warnings == warnings);
        done_both(e);
        close_file(&g);
        close_file(&f);
    out:
        recover_done();
    }
}

/* A job of a held address space takes no slot and has no completion: its arrival cancelled the
 * idle work, which its refusal queues again. */
static void test_recover_refused_idles(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    job3d(&f, 1);
    engine_sched_timeout(&e->sched);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    CHECK(engine_fire(&e->qos_relax) && !e->qos_held && !e->qos_relax.armed);
    CHECK(engine_sched_run(&e->sched) == 1);
    CHECK(e->state == ENGINE_READY && e->qos_held && e->qos_relax.armed);
    CHECK(engine_fire(&e->qos_relax) && !e->qos_held);
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* The timeout of a job no slot put on the GPU (a 3D job waiting behind another file's
 * TA): the recovery fails it without its space, and cleanup frees it. */
static void test_recover_timeout_frees(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f, h;
    struct poulsback_job *a, *b;
    unsigned released;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &h);
    a = job3d(&f, 2);
    b = job3d(&h, 1);
    engine_sched_run(&e->sched);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == a && e->wait3d[0] == b);
    release_watch = b;
    released = jobs_released;
    list_del(&b->base.list); /* drm_sched_job_timedout takes it off the list */
    mock_sched_timedout(&e->sched, &b->base);
    CHECK(e->state == ENGINE_RECOVERING && a->held && !b->held && b->done->error == -EIO &&
          poulsback_vm_held(f.vm) && !poulsback_vm_held(h.vm));
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    CHECK(!release_watch && release_watch_signaled && jobs_released == released + 1);
    close_file(&f);
    close_file(&h);
out:
    recover_done();
}

/* A loss the interrupt reports while the reset and the program run turns the recovery
 * into the HOLD; one a work item or a timeout reports then is about the replaced core:
 * absorbed. */
static bool late_from_irq;
static int sgx_power_late_loss(bool on)
{
    int ret = sgx_power(on);
    struct poulsback_engine *e = READ_ONCE(engine);
    if (on && e && e->recover_resetting) {
        unsigned long irq = sgx535_engine_irq_lock();
        e->in_irq = late_from_irq;
        engine_wedge_locked(e, -EIO);
        e->in_irq = false;
        sgx535_engine_irq_unlock(irq);
    }
    return ret;
}
static void test_recover_late_loss(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    recover_lose(e, &f);
    late_from_irq = true;
    engine_sgx_power_hook = sgx_power_late_loss;
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_WEDGED && e->recover_late == -EIO && e->recover_ret == -EIO &&
          e->error == -EIO && e->recover_failures == 1 && !e->recoveries);
    CHECK(strstr(show(e), "state wedged error -5 ") != NULL);
    done_both(e);
    close_file(&f);
out:
    recover_done();
}
static void test_recover_late_software_loss(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    u32 absorbed;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    recover_lose(e, &f);
    absorbed = e->recover_absorbed;
    late_from_irq = false;
    engine_sgx_power_hook = sgx_power_late_loss;
    engine_run_work(NULL);
    engine_sgx_power_hook = NULL;
    CHECK(e->state == ENGINE_READY && !e->recover_late && !e->error && e->recoveries == 1 &&
          e->recover_absorbed == absorbed + 1);
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* A fault the interrupt reports once the program enabled the host's events again (the
 * recovery not yet ended) goes through engine_irq, which marks it as the interrupt's:
 * the HOLD, not an absorbed report. */
static void late_fault_armed(void)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    if (e && e->recover_resetting && e->recover_armed) {
        model_bif_hold();
        return;
    }
    mock_irq_lock_hook = late_fault_armed; /* the next acquisition */
    mock_irq_lock_hook_at = 1;
}
static void test_recover_late_irq_fault(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    recover_lose(e, &f);
    mock_irq_lock_hook = late_fault_armed;
    mock_irq_lock_hook_at = 1;
    engine_run_work(NULL);
    CHECK(!mock_irq_lock_hook);
    CHECK(e->state == ENGINE_WEDGED && e->recover_late == -EFAULT && e->recover_failures == 1 &&
          !e->recoveries && !e->in_irq);
    done_both(e);
    close_file(&f);
out:
    mock_irq_lock_hook = NULL;
    recover_done();
}

/* Before the program the reset holds every unit and no interrupt is delivered; a poll
 * of the event registers then (the display island cycle's poulsback_sgx_service while the
 * restore waits for the island lock on Oak Trail) finds the event bits cleared at the
 * reset's end, and a fault bit it reports anyway is not the new core's: the recovery
 * ends ready. */
static unsigned stale_polls;
static int sgx_power_stale_poll(bool on)
{
    const struct poulsback_engine *e = READ_ONCE(engine);
    if (on && e && e->recover_resetting) {
        CHECK(!e->recover_armed && !(REG(REG_EVENT_STATUS2) & ENGINE_STATUS2_BIF_FAULT) &&
              !REG(REG_EVENT_STATUS));
        CHECK(engine_interrupt(REG(REG_EVENT_STATUS), ENGINE_STATUS2_BIF_FAULT));
        CHECK(!e->recover_late && e->state == ENGINE_RECOVERING);
        stale_polls++;
    }
    return sgx_power(on);
}
static void test_recover_stale_poll(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    recover_lose(e, &f);
    /* a second fault latched after the interrupt acknowledged the first */
    REG(REG_EVENT_STATUS2) |= ENGINE_STATUS2_BIF_FAULT;
    stale_polls = 0;
    engine_sgx_power_hook = sgx_power_stale_poll;
    engine_run_work(NULL);
    CHECK(stale_polls == 1 && e->state == ENGINE_READY && e->recoveries == 1 && !e->recover_late &&
          !e->recover_failures && e->recover_armed);
    done_both(e);
    idle_3d(e, &g); /* an idle file runs on the new core */
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* While the SGX powers off (its idle power-down: off set, the island not cut yet) a
 * poll's events are not the core's: no loss, no register access; but a BIF fault is
 * still a loss report, recorded, and the HOLD (no recovery while off). */
static bool off_poll_fault;
static unsigned off_poll_writes;
static int off_poll_power(bool on)
{
    struct poulsback_engine *e = engine;
    if (!on && e && e->off) {
        unsigned writes = mmio_writes;
        CHECK(engine_interrupt(EV_FATAL | EV_SW_EVENT, 0));
        CHECK(e->state == ENGINE_READY && mmio_writes == writes);
        if (off_poll_fault) {
            REG(REG_BIF_INT_STAT) = 0x4020U;
            REG(REG_BIF_FAULT) = 0x40002000U;
            CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
        }
        off_poll_writes++;
    }
    return sgx_power(on);
}
static void test_off_poll_ignored(void)
{
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    off_poll_fault = false;
    off_poll_writes = 0;
    e = recover_boot();
    CHECK(e != NULL);
    if (!e)
        goto out;
    engine_sgx_power_hook = off_poll_power;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off && off_poll_writes == 1);
    CHECK(e->state == ENGINE_READY && !e->recoveries);
    idle_3d(e, &f);
    off_poll_fault = true;
    CHECK(engine_fire(&e->power_work) && off_poll_writes == 2);
    CHECK(e->state == ENGINE_WEDGED && e->error && !e->recoveries && e->fault_stat == 0x4020U &&
          e->fault_addr == 0x40002000U);
    close_file(&f);
out:
    recover_done();
    engine_sgx_island = false;
    model_off = false; /* the held engine kept the island off */
}

/* Only the reports named as recoverable recover: the same errors from any other site
 * (a software check that times out, faults or runs out of memory) are the HOLD. */
static void test_recover_named_causes(void)
{
    static const int errors[] = {-ETIMEDOUT, -EFAULT, -ENOSPC};
    for (u32 i = 0; i < ARRAY_SIZE(errors); i++) {
        struct poulsback_engine *e = recover_boot();
        struct poulsback_job *a;
        struct file_parts f;
        CHECK(e != NULL);
        if (!e)
            break;
        open_file(e, &f);
        a = job3d(&f, 1);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        engine_wedge(e, errors[i]);
        CHECK(e->state == ENGINE_WEDGED && e->error == errors[i] && a->held && !e->recoveries &&
              !engine_queued(system_dfl_wq) && poulsback_vm_frozen());
        done_both(e);
        close_file(&f);
        recover_done();
    }
}

/* A space a video HOLD holds (not a recovery) keeps running its SGX jobs after a
 * recovery: run_job fails only the spaces a recovery held. */
static void test_recover_video_held_runs(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *c;
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    recover_lose(e, &f);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    c = job3d(&g, 1); /* made before the decoder's HOLD, which refuses new BOs */
    poulsback_vm_hold(g.vm);
    CHECK(poulsback_vm_held(g.vm) && !engine_recover_held_locked(e, g.vm));
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play_3d();
    CHECK(c->done && dma_fence_is_signaled(c->done) && !c->done->error);
    done_both(e);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* Runs the recovery work now, as another CPU would; true when it blocked (its quiesce
 * waited), and then it is queued again to run once the waiter's cause ends. */
static bool recover_blocks(struct poulsback_engine *e)
{
    jmp_buf jmp;
    const unsigned depth = mock_work_depth, blocks = mock_blocks;
    if (!setjmp(jmp)) {
        mock_block_jmp = &jmp;
        engine_run_work(system_dfl_wq);
        mock_block_jmp = NULL;
        return false;
    }
    mock_work_depth = depth;
    queue_work(system_dfl_wq, &e->recover_work);
    return mock_blocks == blocks + 1;
}

/* A loss while run_job's tail (registers and MK words outside the lock, on an engine it
 * saw ready) runs: the recovery waits for the tail before its reset, and the tail's end wakes
 * it. */
static bool tail_blocked;
static unsigned tail_wakes;
static void tail_loss(void)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    if (!e || !e->tails) {
        mock_irq_lock_hook = tail_loss;
        mock_irq_lock_hook_at = 1;
        return;
    }
    model_bif_hold();
    CHECK(e->state == ENGINE_RECOVERING && e->tails == 1);
    tail_blocked = recover_blocks(e);
    tail_wakes = e->recover_wait.wakes;
}
static void test_recover_waits_tail(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    (void)job2d(&f, 16, 2);
    tail_blocked = false;
    mock_irq_lock_hook = tail_loss;
    mock_irq_lock_hook_at = 1;
    CHECK(engine_sched_run(&e->sched2d) == 1);
    mock_irq_lock_hook = NULL;
    CHECK(tail_blocked && !e->tails && e->state == ENGINE_RECOVERING);
    CHECK(e->recover_wait.wakes == tail_wakes + 1);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* A job's timeout while start_work holds it between slots (taken from start_ta, not yet
 * the TA): the recovery flushes the work item first, which fails the job; the timeout
 * put it back, so cleanup frees it, and the scheduler thread was woken for that. */
static bool slot_blocked;
static struct poulsback_job *slot_job;
static void between_slots_timeout(void)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    if (!e || mock_work_depth != 1 || mock_work_running[0] != &e->start_work || e->start_ta ||
        e->ta_job) {
        mock_irq_lock_hook = between_slots_timeout;
        mock_irq_lock_hook_at = 1;
        return;
    }
    list_del(&slot_job->base.list); /* drm_sched_job_timedout takes it off the list */
    mock_sched_timedout(&e->sched, &slot_job->base);
    CHECK(e->state == ENGINE_RECOVERING && !slot_job->held);
    slot_blocked = recover_blocks(e);
}
static void test_recover_between_slots(void)
{
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    unsigned released, wakes;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    slot_job = job3d(&f, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_ta == slot_job);
    release_watch = slot_job;
    released = jobs_released;
    wakes = engine_sched_wakes;
    slot_blocked = false;
    mock_irq_lock_hook = between_slots_timeout;
    mock_irq_lock_hook_at = 1;
    engine_run_work(e->wq);
    mock_irq_lock_hook = NULL;
    CHECK(slot_blocked && slot_job->done && slot_job->done->error == -EIO &&
          engine_sched_wakes == wakes + 1);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    CHECK(!release_watch && release_watch_signaled && jobs_released == released + 1);
    close_file(&f);
    /* no space held: the engine unloads and frees itself (reboot frees a kept one) */
    poulsback_engine_unload(dev);
    CHECK(!engine);
out:
    recover_done();
}

/* A job's timeout while run_job still waits for the SGX's wake (on Oak Trail a display
 * island cycle holds the island lock; drm_sched armed the timeout before run_job): the
 * job is not on the GPU, so the timeout puts it back without a loss (the island is off,
 * so no recovery could take one: a HOLD); the job then runs as usual. */
static struct poulsback_job *wake_job;
static bool wake_timed;
static int sgx_power_wake_timeout(bool on)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    unsigned wakes = engine_sched_wakes;
    if (on && e && wake_job && !wake_timed) {
        wake_timed = true;
        CHECK(wake_job->waking && e->off);
        /* the scheduler's timeout takes the oldest pending job: this one */
        CHECK(engine_sched_timeout(&e->sched) == &wake_job->base);
        CHECK(e->state == ENGINE_READY && !e->recoveries && !wake_job->held &&
              !list_empty(&wake_job->base.list) && engine_sched_wakes == wakes + 1);
    }
    return sgx_power(on);
}

static void test_recover_wake_timeout(void)
{
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    e = recover_boot();
    engine_sgx_power_hook = sgx_power_wake_timeout;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    wake_job = job3d(&f, 1);
    wake_timed = false;
    e->sched.resumed = 0;
    CHECK(engine_sched_run(&e->sched) == 1 && wake_timed && !e->off && !wake_job->waking);
    /* the timer starts over after the wake: the job's 2 s from its arrival */
    CHECK(e->sched.resumed == msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
    engine_run_work(NULL);
    play_3d();
    CHECK(e->state == ENGINE_READY && !e->recoveries && dma_fence_is_signaled(wake_job->done) &&
          !wake_job->done->error);
    CHECK(engine_sched_done(&e->sched) == 1);
    wake_job = NULL;
    /* the flag is cleared at arrival: a job hung on the GPU after a wake is still a loss
     * (the island is on: recovered) */
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    recover_lose(e, &f);
    CHECK(e->state == ENGINE_RECOVERING || e->recoveries == 1);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    done_both(e);
    close_file(&f);
out:
    recover_done();
    engine_sgx_island = false;
}

/* The same while another scheduler's job wakes the SGX and this one waits for power_lock:
 * the timeout puts it back, and the timer starts over after that wake as well. */
static void other_wake(struct mutex *m)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    if (!e || m != &e->power_lock || !wake_job || !READ_ONCE(wake_job->waking))
        return;
    mock_mutex_hook = NULL;
    mutex_lock(&e->power_lock);
    CHECK(e->off);
    engine_wake_locked(e);
    mutex_unlock(&e->power_lock);
    CHECK(engine_sched_timeout(&e->sched) == &wake_job->base);
    CHECK(e->state == ENGINE_READY && !e->recoveries && !wake_job->held &&
          !list_empty(&wake_job->base.list));
}

static void test_recover_wake_by_other(void)
{
    struct poulsback_engine *e;
    struct file_parts f;
    engine_sgx_island = true;
    e = recover_boot();
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    idle_3d(e, &f);
    CHECK(engine_fire(&e->power_work) && e->off);
    wake_job = job3d(&f, 1);
    e->sched.resumed = 0;
    mock_mutex_hook = other_wake;
    CHECK(engine_sched_run(&e->sched) == 1 && !mock_mutex_hook && !e->off && !wake_job->waking &&
          e->power_wakes == 1);
    CHECK(e->sched.resumed == msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
    engine_run_work(NULL);
    play_3d();
    CHECK(e->state == ENGINE_READY && !e->recoveries && dma_fence_is_signaled(wake_job->done) &&
          !wake_job->done->error);
    CHECK(engine_sched_done(&e->sched) == 1);
    wake_job = NULL;
    mock_mutex_hook = NULL;
    close_file(&f);
    /* no loss: the engine unloads and frees itself */
    poulsback_engine_unload(dev);
    CHECK(!engine);
out:
    recover_done();
    engine_sgx_island = false;
}

/* The same while run_job waits for a recovery in progress (on Oak Trail its restore may
 * wait behind a display island cycle): the timeout puts the job back with no second loss
 * and no snapshot, and the timer starts over once the recovery is done. */
static void recover_wait_timeout(void)
{
    struct poulsback_engine *e = READ_ONCE(engine);
    u32 absorbed = e->recover_absorbed;
    CHECK(e->state == ENGINE_RECOVERING && wake_job->waking);
    CHECK(engine_sched_timeout(&e->sched) == &wake_job->base);
    CHECK(e->state == ENGINE_RECOVERING && e->recover_absorbed == absorbed && !wake_job->held &&
          !list_empty(&wake_job->base.list));
    wake_timed = true;
}

static void test_recover_wait_timeout(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    model_bif_hold();
    CHECK(e->state == ENGINE_RECOVERING && a->held);
    done_both(e); /* the lost job's end: the next pending job is the timeout's */
    wake_job = job3d(&g, 1);
    wake_timed = false;
    e->sched.resumed = 0;
    mock_wait_hook = recover_wait_timeout;
    CHECK(engine_sched_run(&e->sched) == 1 && wake_timed && e->state == ENGINE_READY &&
          e->recoveries == 1 && !wake_job->waking);
    CHECK(e->sched.resumed == msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
    engine_run_work(NULL);
    play_3d();
    CHECK(dma_fence_is_signaled(wake_job->done) && !wake_job->done->error);
    done_both(e);
    wake_job = NULL;
    CHECK(e->state == ENGINE_READY && e->recoveries == 1);
    close_file(&g);
    close_file(&f);
out:
    mock_wait_hook = NULL;
    recover_done();
}

/* Losses the reset does not cover stay the HOLD: a fatal event (-EIO). */
static void test_recover_not_fatal(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a;
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    raise(EV_TA_TERMINATE);
    CHECK(e->state == ENGINE_WEDGED && e->error == -EIO && a->held && !e->recoveries &&
          !engine_queued(system_dfl_wq) && poulsback_vm_frozen());
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* A whole-scene render that does not end: recovered as any timeout, and nothing of that split is
 * left. Another file's next split ends its partial render with a RESTART and its scene with a
 * raster. */
static void test_recover_split_whole(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a, *b;
    struct file_parts f, g;
    unsigned from;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    a = job_split(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    split_oom(e, 1);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(engine_sched_timeout(&e->sched) == &a->base && e->state == ENGINE_RECOVERING);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && a->held && a->done->error == -EIO &&
          poulsback_vm_held(f.vm) && !poulsback_vm_held(g.vm));
    done_both(e);
    b = job_split(&g, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    CHECK(e->ta_job == b && REG(REG_DPM_ZLS_THRESHOLD) == ENGINE_ZLS_BASE);
    split_oom(e, 2);
    raise(EV_TA_TERMINATE);
    engine_run_work(NULL);
    from = mmio_n;
    split_render_end();
    CHECK(e->ta_job == b && find_write((int)from, REG_DPM_OUTOFMEM, DPM_OOM_RESTART) >= 0 &&
          !dma_fence_is_signaled(b->done));
    from = mmio_n;
    play_3d();
    CHECK(writes_to(from, 0x428) == 1 && dma_fence_is_signaled(b->done) && !b->done->error &&
          e->partials == 1 && e->wholes == 0);
    done_both(e);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* An event that does not fit during the render of a part, or of the WHOLE scene. Out of memory, of either
 * unit or both, is recovered with a line of its own, and another file's scene is drawn. The TA's end,
 * also with an out of memory beside it, and an event of the render that comes twice are a HOLD. */
static void test_recover_split_events(void)
{
    static const u32 events[] = {EV_OOM_MT,
                                 EV_OOM_GBL,
                                 EV_OOM_MT | EV_OOM_GBL,
                                 EV_TA_FINISHED,
                                 EV_TA_FINISHED | EV_OOM_MT,
                                 EV_PIXELBE_END};
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(events); i++) {
        const u32 bits = events[i / 2];
        const bool whole = i & 1, memory = !(bits & ~(EV_OOM_MT | EV_OOM_GBL));
        struct poulsback_engine *e = recover_boot();
        struct poulsback_job *a, *b;
        struct file_parts f, g;
        unsigned from;
        CHECK(e != NULL);
        if (!e)
            break;
        open_file(e, &f);
        open_file(e, &g);
        a = job_split(&f, 1);
        engine_sched_run(&e->sched);
        engine_run_work(NULL);
        if (whole) {
            split_oom(e, 1);
        } else { /* before the TA's end another out of memory is no news */
            REG(REG_DPM_REQUESTING) = 2;
            raise(EV_OOM_MT);
            raise(EV_OOM_GBL);
            CHECK(e->spm == SPM_SETTLE);
            engine_run_work(NULL);
            raise(EV_OOM_GBL);
            CHECK(e->spm == SPM_ABORTING);
        }
        raise(whole ? EV_TA_FINISHED : EV_TA_TERMINATE);
        engine_run_work(NULL);
        CHECK(e->spm == SPM_RENDER && e->spm_whole == whole);
        err_log[0] = 0;
        from = mmio_n;
        if (bits == EV_PIXELBE_END)
            raise(bits);
        CHECK(e->state == ENGINE_READY);
        raise(bits);
        CHECK(a->held && a->done->error == -EIO && writes_to(from, REG_DPM_OUTOFMEM) == 0 &&
              !strstr(err_log, "of a split scene ran out of memory after its end: lost") ==
                  !memory);
        if (memory) {
            CHECK(e->state == ENGINE_RECOVERING && e->recover_cause == -EPROTO);
            engine_run_work(NULL);
            CHECK(e->state == ENGINE_READY && !e->error && e->recoveries == 1 &&
                  poulsback_vm_held(f.vm) && !poulsback_vm_held(g.vm) && !poulsback_vm_frozen());
            done_both(e);
            b = job3d(&g, 1);
            engine_sched_run(&e->sched);
            engine_run_work(NULL);
            play_3d();
            CHECK(dma_fence_is_signaled(b->done) && !b->done->error);
        } else {
            CHECK(e->state == ENGINE_WEDGED && e->error == -EPROTO && !e->recoveries &&
                  !engine_queued(system_dfl_wq) && poulsback_vm_frozen());
        }
        done_both(e);
        close_file(&g);
        close_file(&f);
        recover_done();
    }
}

/* A job the scheduler runs during a recovery waits for it and runs on the engine it
 * leaves; after a recovery the engine sleeps and resumes (it holds no job). A fault's
 * loss: the job stays on the scheduler's pending list, whose credit it returns at its
 * end (a timed-out job is off that list, and the suite's scheduler returns credits only
 * from it; drm_sched returns them from the hardware fence's callback). */
static void test_recover_run_waits(void)
{
    struct poulsback_engine *e = recover_boot();
    struct poulsback_job *a, *c;
    struct file_parts f, g;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    a = job3d(&f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    model_bif_hold();
    CHECK(e->state == ENGINE_RECOVERING && a->held);
    c = job3d(&g, 1);
    CHECK(engine_sched_run(&e->sched) == 1 && e->state == ENGINE_READY && e->recoveries == 1);
    CHECK(c->done && !dma_fence_is_signaled(c->done) && !c->held);
    engine_run_work(NULL);
    play_3d();
    CHECK(dma_fence_is_signaled(c->done) && !c->done->error);
    done_both(e);
    CHECK(!poulsback_engine_lost(dev) && e->held == 0 && e->retained == 1);
    CHECK(poulsback_engine_sleep_prepare(dev) == 0);
    CHECK(poulsback_engine_sleep_suspend(dev) == 0 && e->off);
    CHECK(psb_sgx_power(dev, false) == 0 && psb_sgx_power(dev, true) == 0);
    CHECK(poulsback_engine_sleep_resume(dev, 0) == 0 && !e->off);
    poulsback_engine_sleep_complete(dev);
    CHECK(e->state == ENGINE_READY);
    idle_3d(e, &g);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

/* The GPU and the scheduler's timers over a drain, played at each of its sleeps. Each core ends its
 * jobs of drain_ms in order: a 3D job that long after the one before, a 2D job that long after its
 * start (0 ms: it hangs, and nothing after it on its core ends). Each scheduler's timeout takes the
 * oldest pending job 2 s after the last restart of its timer (never with drain_timeouts off). A
 * finished job's credit returns from its fence's callback; the parked threads free nothing. */
#define DRAIN_JOBS 8U
#define DRAIN_TWOD 0x10000U /* in drain_ms: a 2D job */
static u32 drain_ms[DRAIN_JOBS];
static unsigned drain_n, drain_at[2], drain_ended, drain_lost_n;
static u64 drain_next[2], drain_deadline[2], drain_lost_at;
static bool drain_timeouts;
static struct drm_sched_job *drain_lost_job;
static struct poulsback_job *drain_run2d;
/* The first job of the core (1: 2D) in drain_ms from AT on; drain_n: none. */
static unsigned drain_job(unsigned at, u32 core)
{
    while (at < drain_n && !!(drain_ms[at] & DRAIN_TWOD) != core)
        at++;
    return at;
}
static u64 drain_ns(u32 core)
{
    return drain_at[core] < drain_n ? (drain_ms[drain_at[core]] & ~DRAIN_TWOD) * NSEC_PER_MSEC : 0;
}
static void drain_callbacks(struct drm_gpu_scheduler *s)
{
    for (struct list_head *at = s->pending_list.next; at != &s->pending_list; at = at->next) {
        struct drm_sched_job *job = container_of(at, struct drm_sched_job, list);
        if (job->parent && dma_fence_is_signaled(job->parent) &&
            !dma_fence_is_signaled(&job->s_fence->finished))
            engine_sched_finish(job);
    }
}
/* The oldest job on its core ends. */
static void drain_end(struct poulsback_engine *e, bool twod)
{
    const struct poulsback_mk_scratch_page *scratch = page_address(e->mk.pages[6]);
    if (twod) {
        if (e->mk.twod_active) {
            REG(REG_TWOD_BLIT_STATUS) = scratch->twod_target;
            mk_mock_twod_complete_event(e);
        } else {
            REG(REG_TWOD_BLIT_STATUS) = (e->job2d->start + e->job2d->expected) & TWOD_COUNT;
            raise(EV_TWOD_COMPLETE);
        }
    } else {
        if (!e->raster_job && chain_mk_ta_running(e))
            raise(EV_TA_FINISHED);
        engine_run_work(NULL);
        CHECK(e->raster_job || (e->ta_job && e->mk.ta3d_active));
        raise(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    }
    engine_run_work(NULL);
    if (chain_mk_ta_running(e)) /* the next job's TA beside or after it */
        raise(EV_TA_FINISHED);
    engine_run_work(NULL);
}
static void drain_play(void)
{
    static bool playing;
    struct poulsback_engine *e = READ_ONCE(engine);
    struct drm_gpu_scheduler *scheds[2] = {&e->sched, &e->sched2d};
    if (playing)
        return; /* a sleep of what this plays */
    playing = true;
    if (e->job2d != drain_run2d) { /* the next one started */
        drain_run2d = e->job2d;
        drain_next[1] = engine_clock_ns + drain_ns(1);
    }
    for (u32 i = 2; i--;) {
        if (e->state != ENGINE_READY || !drain_ns(i) || engine_clock_ns < drain_next[i] ||
            (i && !e->job2d))
            continue;
        drain_end(e, i);
        drain_ended++;
        drain_at[i] = drain_job(drain_at[i] + 1, i);
        drain_next[i] += drain_ns(i);
    }
    for (u32 i = 0; i < 2; i++) {
        drain_callbacks(scheds[i]);
        if (scheds[i]->resumed) {
            drain_deadline[i] = engine_clock_ns + (u64)scheds[i]->resumed * NSEC_PER_MSEC;
            scheds[i]->resumed = 0;
        }
        if (drain_timeouts && engine_clock_ns >= drain_deadline[i] && e->state == ENGINE_READY) {
            struct drm_sched_job *job = engine_sched_timeout(scheds[i]);
            drain_deadline[i] = engine_clock_ns + ENGINE_JOB_TIMEOUT_MS * NSEC_PER_MSEC;
            if (e->state != ENGINE_READY) {
                drain_lost_n++;
                drain_lost_job = job;
                drain_lost_at = engine_clock_ns;
            }
        }
    }
    drain_callbacks(&e->sched);
    drain_callbacks(&e->sched2d);
    playing = false;
}
/* The jobs of MS in the engine, the first of them running from now. */
static u64 drain_start(struct poulsback_engine *e, struct file_parts *f, const u32 *ms, unsigned n,
                       struct poulsback_job **jobs)
{
    for (unsigned i = 0; i < n; i++) {
        bool twod = ms[i] & DRAIN_TWOD;
        jobs[i] = twod ? job2d(f, 8, 1) : job3d(f, 1);
        CHECK(engine_sched_run(twod ? &e->sched2d : &e->sched) == 1);
        engine_run_work(NULL);
        drain_ms[i] = ms[i];
    }
    if (chain_mk_ta_running(e))
        raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    e->sched.resumed = e->sched2d.resumed = 0;
    drain_n = n;
    drain_ended = drain_lost_n = 0;
    drain_lost_job = NULL;
    drain_timeouts = true;
    drain_run2d = e->job2d;
    for (u32 i = 0; i < 2; i++) {
        drain_at[i] = drain_job(0, i);
        drain_next[i] = engine_clock_ns + drain_ns(i);
        drain_deadline[i] = engine_clock_ns + ENGINE_JOB_TIMEOUT_MS * NSEC_PER_MSEC;
    }
    engine_sleep_hook = drain_play;
    return engine_clock_ns;
}
/* The boot of a lost engine ends. */
static void drain_abandon(struct poulsback_engine *e)
{
    if (engine)
        done_both(e);
    gem_rcu_grace();
    engine_fini_left = 0;
    reboot(e);
    engine_fini_left = 0;
}
#define DRAIN_WITHIN(ns, ms)                                                                       \
    ((ns) >= (ms) * NSEC_PER_MSEC && (ns) < ((ms) + 100ULL) * NSEC_PER_MSEC)

/* A queue of jobs that each end within their 2 s drains, however long it takes together (under the
 * sleep limit): nothing is lost, and the finished jobs are freed during the drain. The engine then
 * sleeps, resumes and runs a job. */
static void test_drain_slow(void)
{
    static const struct {
        u32 ms[DRAIN_JOBS];
        unsigned n, total;
        bool mk_only; /* one 2D credit without the MK */
    } queues[] = {
        {{1900, 1900}, 2, 3800, false}, /* under two timeouts */
        {{1100, 1100, 1100, 1100}, 4, 4400, false},
        {{1400, 1400, 1400}, 3, 4200, false},
        {{600, 600, 600, 600, 600, 600, 600, 600}, 8, 4800, false},
        {{1900, 1900, 1900, 1900}, 4, 7600, false},
        {{1900, 1900, 1900, DRAIN_TWOD | 1800}, 4, 5700, false},
        {{DRAIN_TWOD | 1900, DRAIN_TWOD | 1900, DRAIN_TWOD | 1900, DRAIN_TWOD | 1900},
         4,
         7600,
         true},
    };
    for (unsigned q = 0; q < ARRAY_SIZE(queues); q++) {
        unsigned pages = mock_pages_live, heap = heap_live, released = jobs_released;
        struct poulsback_job *jobs[DRAIN_JOBS];
        struct poulsback_engine *e;
        struct file_parts f;
        u64 start;
        int ret;
        if (queues[q].mk_only && !mk)
            continue;
        engine_sgx_power_hook = sgx_power;
        e = boot();
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        start = drain_start(e, &f, queues[q].ms, queues[q].n, jobs);
        ret = poulsback_engine_sleep_prepare(dev);
        engine_sleep_hook = NULL;
        CHECK(!ret && e->quiesced && e->state == ENGINE_READY && !e->error && !e->held);
        if (ret) {
            drain_abandon(e);
            continue;
        }
        CHECK(DRAIN_WITHIN(engine_clock_ns - start, queues[q].total) && drain_ended == drain_n &&
              !drain_lost_n);
        CHECK(jobs_released == released + drain_n && !e->sched.work_tdr.armed &&
              !e->sched2d.work_tdr.armed);
        CHECK(!poulsback_engine_sleep_suspend(dev) && !psb_sgx_power(dev, false) &&
              !psb_sgx_power(dev, true) && !poulsback_engine_sleep_resume(dev, 0));
        poulsback_engine_sleep_complete(dev);
        idle_3d(e, &f);
        close_file(&f);
        gem_rcu_grace();
        unload_clean(pages, heap);
    }
    engine_sgx_power_hook = NULL;
}

/* A job that hangs in the drain is lost 2 s after it became its scheduler's oldest, wherever it
 * stands in the queue, and to the timeout, not to the drain. A recovery is part of the drain: the
 * sleep goes on, and other files run after it. Without recovery the loss is a HOLD and the sleep is
 * refused, at the same time. */
static void test_drain_hung(void)
{
    static const struct {
        u32 ms[DRAIN_JOBS];
        unsigned n, hung, ended, at; /* the hung job, the jobs that end, the ms to its loss */
        bool mk_only;                /* one 2D credit without the MK */
    } queues[] = {
        {{0, 500, 500}, 3, 0, 0, 2000, false},
        {{500, 0}, 2, 1, 1, 2500, false},
        {{1000, 1500, 0, 500}, 4, 2, 2, 4500, false},
        {{1900, 1900, 1900, 0}, 4, 3, 3, 7700, false},
        {{1900, DRAIN_TWOD}, 2, 1, 1, 2000, false},
        {{DRAIN_TWOD | 500, DRAIN_TWOD}, 2, 1, 1, 2500, true},
    };
    for (unsigned q = 0; q < 2 * ARRAY_SIZE(queues); q++) {
        unsigned c = q / 2;
        struct poulsback_job *jobs[DRAIN_JOBS];
        struct poulsback_engine *e;
        struct file_parts f, g;
        u64 start;
        int ret;
        if (queues[c].mk_only && !mk)
            continue;
        e = recover_boot();
        CHECK(e != NULL);
        if (!e)
            return;
        gpu_recovery = !(q & 1);
        open_file(e, &f);
        open_file(e, &g);
        start = drain_start(e, &f, queues[c].ms, queues[c].n, jobs);
        ret = poulsback_engine_sleep_prepare(dev);
        engine_sleep_hook = NULL;
        CHECK(drain_lost_n == 1 && drain_lost_job == &jobs[queues[c].hung]->base &&
              drain_ended == queues[c].ended);
        CHECK(drain_lost_n && DRAIN_WITHIN(drain_lost_at - start, queues[c].at) &&
              DRAIN_WITHIN(engine_clock_ns - start, queues[c].at));
        if (gpu_recovery) {
            CHECK(!ret && e->quiesced && e->state == ENGINE_READY && e->recoveries == 1 &&
                  !e->held);
        } else {
            CHECK(ret == -EBUSY && e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT &&
                  !mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d));
        }
        if (!ret) {
            CHECK(!poulsback_engine_sleep_suspend(dev) && !psb_sgx_power(dev, false) &&
                  !psb_sgx_power(dev, true) && !poulsback_engine_sleep_resume(dev, 0));
            poulsback_engine_sleep_complete(dev);
            idle_3d(e, &g);
        }
        drain_abandon(e);
        recover_done();
    }
}

/* The timeout of the hung job on another CPU, as the drain takes the IRQ lock for its state. */
static unsigned drain_race_left;
static void drain_race_lose(void)
{
    CHECK(engine_sched_timeout(&engine->sched) != NULL && engine->state == ENGINE_RECOVERING &&
          engine_queued(system_dfl_wq) == 1);
    drain_callbacks(&engine->sched);
}
static void drain_race_arm(void)
{
    if (--drain_race_left)
        return;
    engine_park_hook = NULL;
    engine_sleep_hook = NULL;
    mock_irq_lock_hook = drain_race_lose;
    mock_irq_lock_hook_at = 1;
}
/* A loss just before the drain reads the state under the lock, at its first look (armed at the
 * second park) and at a later one (at a sleep): its recovery is waited for. One that ends ready
 * goes on; one that fails is the HOLD and ends the wait, as does every later look at it. */
static void test_drain_loss_race(void)
{
    enum { AT_FIRST, AT_LATER, RESET_FAILS, UNLOAD, RACES };
    for (unsigned c = 0; c < RACES; c++) {
        struct poulsback_engine *e = recover_boot();
        struct file_parts f, g;
        u32 held;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        open_file(e, &g);
        (void)job3d(&f, 1);
        CHECK(engine_sched_run(&e->sched) == 1);
        engine_run_work(NULL);
        if (c == RESET_FAILS)
            reset_faults = ~0U;
        drain_race_left = c == AT_LATER ? 3 : 2;
        if (c == AT_LATER)
            engine_sleep_hook = drain_race_arm;
        else
            engine_park_hook = drain_race_arm;
        if (c == UNLOAD) {
            /* it powers down but keeps the engine: the held job's fence lives */
            poulsback_engine_unload(dev);
            CHECK(!mock_irq_lock_hook && !engine && e->recoveries == 1 && e->quiesced &&
                  e->state == ENGINE_READY && atomic_read(&e->fences) == 1);
        } else if (c == RESET_FAILS) {
            CHECK(poulsback_engine_sleep_prepare(dev) == -EBUSY && !mock_irq_lock_hook);
            CHECK(e->state == ENGINE_WEDGED && e->recover_failures == 1 && !e->quiesced &&
                  !mock_sched_parked(&e->sched) && !mock_sched_parked(&e->sched2d));
            held = e->held;
            CHECK(engine_drain_state(e) == POULSBACK_TEARDOWN_LOST && e->held == held);
        } else {
            CHECK(!poulsback_engine_sleep_prepare(dev) && !mock_irq_lock_hook);
            CHECK(e->quiesced && e->state == ENGINE_READY && e->recoveries == 1 && !e->held);
            poulsback_engine_sleep_complete(dev);
            engine_run_work(NULL);
            if (e->state == ENGINE_READY)
                idle_3d(e, &g);
        }
        engine_park_hook = NULL;
        engine_sleep_hook = NULL;
        mock_irq_lock_hook = NULL;
        drain_abandon(e);
        recover_done();
    }
    /* An engine that is down is refused at once. */
    {
        unsigned pages = mock_pages_live, heap = heap_live;
        struct poulsback_engine *e = boot();
        CHECK(e != NULL);
        if (!e)
            return;
        e->state = ENGINE_DOWN;
        CHECK(engine_drain_state(e) == POULSBACK_TEARDOWN_LOST);
        e->state = ENGINE_READY;
        unload_clean(pages, heap);
    }
}

/* The timeout of a job that ends while its handler runs on another CPU: the handler took the job
 * off the list, so the drain sees no job left. The cancel after the loop waits for the handler,
 * which puts the finished job back, and the drain frees it. */
static struct drm_sched_job *drain_taken;
static void drain_take_and_end(void)
{
    struct poulsback_engine *e = engine;
    engine_sleep_hook = NULL;
    drain_taken = container_of(e->sched.pending_list.next, struct drm_sched_job, list);
    list_del(&drain_taken->list);
    drain_end(e, false);
    engine_sched_finish(drain_taken);
}
static void drain_put_back(void)
{
    mock_sched_timedout(&engine->sched, drain_taken);
}
static void test_drain_timeout_late(void)
{
    static const u32 ms[] = {1900};
    unsigned pages = mock_pages_live, heap = heap_live, released = jobs_released;
    struct poulsback_job *jobs[1];
    struct poulsback_engine *e = boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    (void)drain_start(e, &f, ms, 1, jobs);
    engine_sleep_hook = drain_take_and_end;
    cancel_sync_waited = &e->sched.work_tdr;
    cancel_sync_hook = drain_put_back;
    CHECK(!poulsback_engine_sleep_prepare(dev) && !cancel_sync_hook);
    CHECK(e->state == ENGINE_READY && e->quiesced && jobs_released == released + 1 &&
          list_empty(&e->sched.pending_list));
    engine_sleep_hook = NULL;
    cancel_sync_waited = NULL;
    cancel_sync_hook = NULL;
    poulsback_engine_sleep_complete(dev);
    done_both(e);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The finished job's timer comes due while the drain frees that job, before the next one's 2 s
 * start: it must not take the next one, which has just begun. */
static bool drain_due;
static void drain_timer_due(void)
{
    CHECK(!engine->sched.resumed); /* the next job's 2 s have not started */
    drain_due = true;
    if (engine->sched.work_tdr.armed) {
        engine->sched.work_tdr.armed = false;
        (void)engine_sched_timeout(&engine->sched);
    }
}
static void drain_play_due(void)
{
    unsigned ended = drain_ended;
    drain_play();
    if (!ended && drain_ended)
        release_hook = drain_timer_due;
}
static void test_drain_timer_due(void)
{
    static const u32 ms[] = {1900, 1000};
    struct poulsback_job *jobs[2];
    struct poulsback_engine *e = recover_boot();
    struct file_parts f;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    (void)drain_start(e, &f, ms, 2, jobs);
    engine_sleep_hook = drain_play_due;
    drain_due = false;
    mod_delayed_work(system_percpu_wq, &e->sched.work_tdr, msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
    CHECK(!poulsback_engine_sleep_prepare(dev) && drain_due);
    CHECK(e->state == ENGINE_READY && !e->recoveries && drain_ended == 2 && !drain_lost_n);
    engine_sleep_hook = NULL;
    release_hook = NULL;
    poulsback_engine_sleep_complete(dev);
    if (e->recoveries || e->state != ENGINE_READY) {
        drain_abandon(e);
    } else {
        close_file(&f);
        gem_rcu_grace();
        poulsback_engine_unload(dev);
        CHECK(!engine);
    }
    recover_done();
}

/* Jobs that stop ending with no timeout to judge them: the HOLD, two timeouts and 100 ms after the
 * last end, for a sleep and an unload alike. */
static void test_drain_stuck(void)
{
    static const u32 ms[] = {1000, 0};
    for (unsigned pass = 0; pass < 2; pass++) {
        struct poulsback_job *jobs[2];
        struct poulsback_engine *e = boot();
        struct file_parts f;
        u64 start;
        CHECK(e != NULL);
        if (!e)
            return;
        open_file(e, &f);
        start = drain_start(e, &f, ms, 2, jobs);
        drain_timeouts = false;
        if (pass)
            poulsback_engine_unload(dev);
        else
            CHECK(poulsback_engine_sleep_prepare(dev) == -EBUSY);
        engine_sleep_hook = NULL;
        CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT && e->held == 1 &&
              drain_ended == 1);
        CHECK(DRAIN_WITHIN(engine_clock_ns - start, 1000 + ENGINE_QUIESCE_MS));
        drain_abandon(e);
    }
}

/* A split scene has 2 s for each fill and render: its renders count as progress of the drain. */
static void drain_play_split(void)
{
    static const u32 render_ms = 1500;
    struct poulsback_engine *e = READ_ONCE(engine);
    if (drain_ended == 0 && e->partials < 3 && engine_clock_ns >= drain_next[0]) {
        e->partials++; /* engine_spm_end */
        drm_sched_resume_timeout(&e->sched, msecs_to_jiffies(ENGINE_JOB_TIMEOUT_MS));
        drain_next[0] += render_ms * NSEC_PER_MSEC;
        if (e->partials < 3)
            return;
    }
    if (e->partials == 3)
        drain_play();
}
static void test_drain_split(void)
{
    static const u32 ms[] = {1500};
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_job *jobs[1];
    struct poulsback_engine *e = boot();
    struct file_parts f;
    u64 start;
    int ret;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    start = drain_start(e, &f, ms, 1, jobs);
    engine_sleep_hook = drain_play_split;
    ret = poulsback_engine_sleep_prepare(dev);
    engine_sleep_hook = NULL;
    CHECK(!ret && e->state == ENGINE_READY && !drain_lost_n);
    CHECK(DRAIN_WITHIN(engine_clock_ns - start, 6000));
    if (ret) {
        drain_abandon(e);
        return;
    }
    poulsback_engine_sleep_complete(dev);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* A queue past the sleep limit refuses the sleep with nothing lost: the schedulers and the idle
 * power-down run again, the jobs end, a new one runs and the next sleep passes. A hung job the
 * refusal left behind is lost at its own 2 s. An unload waits for the same queue to its end and
 * frees everything. */
static void test_drain_limit(void)
{
    static const u32 ms[] = {1900, 1900, 1900, 1900, 1900, 1900};
    static const u32 hung[] = {1900, 1900, 1900, 1900, 1900, 0};
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_job *jobs[6];
    struct poulsback_engine *e = boot();
    struct file_parts f;
    u64 start;
    int ret;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    start = drain_start(e, &f, ms, 6, jobs);
    ret = poulsback_engine_sleep_prepare(dev);
    CHECK(ret == -EAGAIN && DRAIN_WITHIN(engine_clock_ns - start, ENGINE_SLEEP_DRAIN_MS));
    CHECK(e->state == ENGINE_READY && !e->error && !e->held && drain_ended == 5 && !drain_lost_n);
    CHECK(!e->quiesced && !e->power_closed && !mock_sched_parked(&e->sched) &&
          !mock_sched_parked(&e->sched2d));
    if (e->state != ENGINE_READY) {
        engine_sleep_hook = NULL;
        drain_abandon(e);
        return;
    }
    while (drain_ended < 6 && engine_clock_ns - start < 12000 * NSEC_PER_MSEC)
        msleep(1);
    engine_sleep_hook = NULL;
    CHECK(DRAIN_WITHIN(engine_clock_ns - start, 6 * 1900) && !drain_lost_n);
    done_both(e);
    idle_3d(e, &f);
    CHECK(!poulsback_engine_sleep_prepare(dev) && e->quiesced);
    poulsback_engine_sleep_complete(dev);
    idle_3d(e, &f);

    start = drain_start(e, &f, ms, 6, jobs);
    close_file(&f);
    poulsback_engine_unload(dev);
    engine_sleep_hook = NULL;
    CHECK(DRAIN_WITHIN(engine_clock_ns - start, 6 * 1900) && !engine && !drain_lost_n);
    gem_rcu_grace();
    CHECK(mock_pages_live == pages && heap_live == heap && gem_module.refs == 0 &&
          !engine_fini_left);

    e = recover_boot();
    CHECK(e != NULL);
    if (e) {
        open_file(e, &f);
        start = drain_start(e, &f, hung, 6, jobs);
        CHECK(poulsback_engine_sleep_prepare(dev) == -EAGAIN && e->state == ENGINE_READY &&
              !drain_lost_n);
        while (!drain_lost_n && engine_clock_ns - start < 13000 * NSEC_PER_MSEC)
            msleep(1);
        CHECK(drain_lost_job == &jobs[5]->base &&
              DRAIN_WITHIN(drain_lost_at - start, 5 * 1900 + ENGINE_JOB_TIMEOUT_MS));
        engine_sleep_hook = NULL;
        engine_run_work(NULL);
        CHECK(e->state == ENGINE_READY && e->recoveries == 1);
        done_both(e);
        close_file(&f);
    }
    recover_done();
}

/* A loss as a sleep is given up: the recovery ends ready, with the idle power-down open again. */
static void test_sleep_complete_recovering(void)
{
    struct poulsback_engine *e = recover_boot();
    CHECK(e != NULL);
    if (e) {
        CHECK(!poulsback_engine_sleep_prepare(dev) && e->power_closed);
        model_bif_hold();
        CHECK(e->state == ENGINE_RECOVERING);
        poulsback_engine_sleep_complete(dev);
        engine_run_work(NULL);
        CHECK(e->state == ENGINE_READY && !e->power_closed);
        /* nothing held: the idle engine unloads and frees itself */
        poulsback_engine_unload(dev);
        CHECK(!engine);
    }
    recover_done();
}

/* The hang dump: a new module's record is empty; each suite below starts from one. */
static struct poulsback_engine *hang_boot(bool recover)
{
    memset(&engine_hangs, 0, sizeof(engine_hangs));
    CHECK(!hang()[0]);
    return recover ? recover_boot() : boot();
}

/* A raster with a TA or a 2D job (TWOD) beside it on the GPU, and what the loss path reads set to
 * values the text can be checked for. The host's paths: the MK's hand-off keeps both 3D passes in
 * one slot. */
static void hang_load(struct poulsback_engine *e, struct file_parts *f,
                      struct poulsback_job *jobs[2], bool twod)
{
    open_file(e, f);
    jobs[0] = job3d(f, 1);
    jobs[1] = twod ? job2d(f, 8, 1) : job3d(f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    raise(EV_TA_FINISHED);
    engine_run_work(NULL);
    engine_sched_run(&e->sched2d);
    engine_run_work(NULL);
    CHECK(e->raster_job == jobs[0] && (twod ? e->job2d : e->ta_job) == jobs[1]);
    REG(REG_DPM_FREE_STATUS1) = 0x700700U;
    REG(REG_DPM_PAGE_STATUS) = 0x724724U;
    REG(REG_DPM_GLOBAL_STATUS) = 0x72c72cU;
    REG(0x21c) = 0x21c21cU;
    REG(REG_ISP_RGN_BASE) = 0x408408U;
}

/* Taking the record: one read of each listed register and no write, the engine and its jobs
 * unchanged, no read at all while the SGX is off. So the loss decides as without it. */
static void test_hang_note(void)
{
    struct poulsback_engine *e = hang_boot(false), *before;
    struct poulsback_job *jobs[2];
    struct poulsback_mk_scratch_page *scratch;
    struct file_parts f;
    unsigned at, writes;
    char line[160];
    CHECK(e != NULL);
    if (!e)
        return;
    hang_load(e, &f, jobs, false);
    scratch = page_address(e->mk.pages[6]);
    scratch->act_abort = 0xdead0001U;
    scratch->ta3d_jobs = 41;
    before = malloc(sizeof(*before));
    memcpy(before, e, sizeof(*before));
    at = mmio_n;
    writes = mmio_writes;
    engine_hang_note_locked(e, -ETIMEDOUT, ENGINE_HANG_HELD);
    CHECK(mmio_n == at + ARRAY_SIZE(engine_hang_regs) && mmio_writes == writes);
    for (u32 i = 0; i < ARRAY_SIZE(engine_hang_regs); i++)
        CHECK(mmio_log[at + i].offset == engine_hang_regs[i]);
    CHECK(!memcmp(before, e, sizeof(*before)));
    CHECK(strstr(hang(), "schema 1\nt_ns ") == show_text &&
          strstr(show_text, "\nlosses 1\nloss 1 ns ") &&
          strstr(show_text, " error -110 outcome held absorbed 0 off 0\n"));
    CHECK(strstr(show_text, "\nmk act_abort dead0001 ta3d_jobs 41\nregs c78=") &&
          strstr(show_text, " 21c=0021c21c 408=00408408 700=00700700 724=00724724 72c=0072c72c "));
    /* each job under its slot; an address, a fault line or flags only after a fault */
    snprintf(line, sizeof(line), "\njob ta serial %u kind 3d submit_ns %llu ta_start_ns %llu ",
             jobs[1]->serial, (unsigned long long)jobs[1]->submit_ns,
             (unsigned long long)jobs[1]->ta_start_ns);
    CHECK(strstr(show_text, line) != NULL);
    snprintf(line, sizeof(line), "\njob raster serial %u kind 3d ", jobs[0]->serial);
    CHECK(strstr(show_text, line) != NULL);
    CHECK(!strstr(show_text, "fault") && !strstr(show_text, "pte_flags") &&
          !strstr(show_text, "job ta_start") && !strstr(show_text, "job raster_"));
    /* off: the jobs and the MK's words, no register */
    e->off = true;
    at = mmio_n;
    engine_hang_note_locked(e, -EIO, ENGINE_HANG_HELD);
    e->off = false;
    CHECK(mmio_n == at && strstr(hang(), "\nloss 2 ns ") && strstr(show_text, " off 1\n") &&
          strstr(strstr(show_text, "\nloss 2 "), "\njob ta serial ") &&
          !strstr(strstr(show_text, "\nloss 2 "), "\nregs"));
    CHECK(!memcmp(before, e, sizeof(*before)));
    free(before);
    CHECK(engine_sched_timeout(&e->sched) == &jobs[0]->base && e->state == ENGINE_WEDGED);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* Every slot whose job may be on the GPU has its line, under its own name, a full engine's too; a
 * waiting 3D job only once it is chained. */
static void test_hang_slots(void)
{
    struct poulsback_engine *e = hang_boot(false);
    struct poulsback_job *fake;
    struct file_parts f;
    unsigned long irq;
    char line[64];
    u32 n = 0;
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    fake = kzalloc((ENGINE_HANG_JOBS + 1U) * sizeof(*fake), GFP_KERNEL);
    CHECK(fake != NULL);
    if (!fake)
        return;
    {
        struct poulsback_job **slot[ENGINE_HANG_JOBS + 1U] = {
            &e->ta_job,     &e->start_ta, &e->ready3d[0], &e->start_raster,
            &e->raster_job, &e->job2d,    &e->start2d,
        };
        const char *name[ENGINE_HANG_JOBS + 1U] = {
            "ta", "ta_start", "raster_ready", "raster_start", "raster", "twod", "twod_start",
        };
        n = 7;
        for (u32 i = 0; i < POULSBACK_MK_BUF_SLOTS - 1U; i++, n++) {
            slot[n] = &e->chain2d[i];
            name[n] = "twod_chained";
        }
        for (u32 i = 0; i < POULSBACK_OVERLAP_JOBS_3D; i++, n++) {
            slot[n] = &e->wait3d[i];
            name[n] = "ta_chained";
            fake[n].chain_id = 1;
        }
        CHECK(n == ENGINE_HANG_JOBS);
        irq = sgx535_engine_irq_lock();
        for (u32 i = 0; i < n; i++) {
            fake[i].vm = f.vm;
            fake[i].serial = 1000 + i;
            *slot[i] = &fake[i];
        }
        engine_hang_note_locked(e, -ETIMEDOUT, ENGINE_HANG_HELD);
        fake[n - 1].chain_id = 0;
        engine_hang_note_locked(e, -ETIMEDOUT, ENGINE_HANG_HELD);
        for (u32 i = 0; i < n; i++)
            *slot[i] = NULL;
        sgx535_engine_irq_unlock(irq);
        CHECK(engine_hangs.record[0].job_count == n && engine_hangs.record[1].job_count == n - 1);
        hang();
        for (u32 i = 0; i < n; i++) {
            const char *second = strstr(show_text, "\nloss 2 ");
            snprintf(line, sizeof(line), "\njob %s serial %u kind ", name[i], fake[i].serial);
            CHECK(strstr(show_text, line) != NULL && second &&
                  !!strstr(second, line) == (i != n - 1));
        }
    }
    kfree(fake);
    close_file(&f);
    poulsback_engine_unload(dev);
    CHECK(!engine);
}

/* The MK ended a 3D job and started the one chained behind it, whose fault comes before the host
 * saw the first end: the record names both. */
static void test_hang_chained(void)
{
    struct poulsback_engine *e;
    struct poulsback_job *j1, *j2;
    struct file_parts f;
    char line[64];
    memset(&engine_hangs, 0, sizeof(engine_hangs));
    e = chain_boot();
    open_file(e, &f);
    chain_pair(e, &f, &j1, &j2);
    model_bif_hold();
    CHECK(e->state == ENGINE_WEDGED && engine_hangs.losses == 1);
    snprintf(line, sizeof(line), "\njob ta serial %u kind 3d ", j1->serial);
    CHECK(strstr(hang(), line) != NULL);
    snprintf(line, sizeof(line), "\njob ta_chained serial %u kind 3d ", j2->serial);
    CHECK(strstr(show_text, line) && strstr(show_text, "\nfault 00000080 at 3f000000\n"));
    done_both(e);
    close_file(&f);
    reboot(NULL);
    chain_end();
}

/* The fault status in words, beside the numbers, in the log, the engine's debugfs file and the hang
 * dump: bit 14 set names a missing page, a requester without it a likely refusal; no fault, no
 * line. The words cost no register access. */
static void test_fault_cause(void)
{
    static const struct {
        u32 stat;
        const char *cause;
    } rows[] = {{0x4002U, "no valid page"},
                {0x4004U, "no valid page"},
                {0x4020U, "no valid page"},
                {0x4080U, "no valid page"},
                {0x4U, "the page likely refused the access"},
                {0x2000U, "the page likely refused the access"},
                {0U, "unknown cause"}};
    unsigned accesses = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        struct poulsback_engine *e = hang_boot(false);
        struct poulsback_job *jobs[2];
        struct file_parts f;
        char line[96];
        unsigned at;
        CHECK(e != NULL);
        if (!e)
            return;
        CHECK(!strstr(show(e), "fault_cause"));
        hang_load(e, &f, jobs, true);
        REG(REG_BIF_INT_STAT) = rows[i].stat;
        REG(REG_BIF_FAULT) = 0x12345000U;
        err_log[0] = 0;
        at = mmio_n;
        CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT) && e->error == -EFAULT);
        CHECK(!i || mmio_n - at == accesses);
        accesses = mmio_n - at;
        snprintf(line, sizeof(line), "BIF fault %08x at 12345000 (%s), ", rows[i].stat,
                 rows[i].cause);
        CHECK(strstr(err_log, line) != NULL);
        snprintf(line, sizeof(line), " fault %08x at 12345000\n%s%s%s", rows[i].stat,
                 rows[i].stat ? "fault_cause " : "", rows[i].stat ? rows[i].cause : "",
                 rows[i].stat ? "\n" : "mk_protect_faults ");
        CHECK(strstr(show(e), line) != NULL);
        snprintf(line, sizeof(line), "\nfault %08x at 12345000\nfault_cause %s\n", rows[i].stat,
                 rows[i].cause);
        CHECK(strstr(hang(), line) != NULL);
        done_both(e);
        close_file(&f);
        reboot(NULL);
    }
}

/* A page fault names its address, the job that ran and its page entries' flags, no page address;
 * reports after the HOLD count only. */
static void test_hang_fault(void)
{
    struct poulsback_engine *e = hang_boot(false);
    struct poulsback_job *jobs[2];
    struct engine_hangs kept;
    struct file_parts f;
    unsigned at;
    char line[96];
    u32 pde, pte;
    CHECK(e != NULL);
    if (!e)
        return;
    hang_load(e, &f, jobs, true);
    REG(REG_BIF_INT_STAT) = 0x80U;
    REG(REG_BIF_FAULT) = (u32)f.scene->node.start;
    poulsback_vm_peek(f.vm, f.scene->node.start, &pde, &pte);
    CHECK((pde & PAGE_MASK) && (pte & PAGE_MASK) && (pte & POULSBACK_VM_PTE_VALID));
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT) && e->state == ENGINE_WEDGED);
    snprintf(line, sizeof(line), "\nfault 00000080 at %08x\n", (u32)f.scene->node.start);
    CHECK(strstr(hang(), line) && strstr(show_text, " error -14 outcome held absorbed 0 "));
    snprintf(line, sizeof(line), "\njob twod serial %u kind 2d ", jobs[1]->serial);
    CHECK(strstr(show_text, line) && strstr(show_text, " words 8 fed 8 "));
    snprintf(line, sizeof(line), " pde_flags %03x pte_flags %03x\n", pde & 0xfffU, pte & 0xfffU);
    CHECK(strstr(show_text, line) != NULL);
    snprintf(line, sizeof(line), "%05x", pte >> PAGE_SHIFT);
    CHECK(!strstr(show_text, line));
    snprintf(line, sizeof(line), "%05x", pde >> PAGE_SHIFT);
    CHECK(!strstr(show_text, line));
    /* another fault and a work item's report: the record of the loss stays */
    kept = engine_hangs;
    REG(REG_BIF_FAULT) = 0x3f000000U;
    CHECK(engine_interrupt(0, ENGINE_STATUS2_BIF_FAULT));
    at = mmio_n;
    engine_wedge(e, -EIO);
    CHECK(mmio_n == at && engine_hangs.record[0].absorbed == 2);
    kept.record[0].absorbed = 2;
    CHECK(!memcmp(&kept, &engine_hangs, sizeof(kept)));
    done_both(e);
    close_file(&f);
    reboot(NULL);
    /* the record outlives the engine */
    CHECK(!engine && strstr(hang(), "\nlosses 1\n"));
}

/* Recoveries: "recovering" until the reset ends, then "recovered"; the first and the latest of
 * three losses stay; a report during a recovery counts and reads nothing. */
static void test_hang_recovered(void)
{
    struct poulsback_engine *e = hang_boot(true);
    struct file_parts f[3];
    u32 serial[3];
    unsigned at;
    char line[64];
    CHECK(e != NULL);
    if (!e)
        goto out;
    for (u32 i = 0; i < 3; i++) {
        open_file(e, &f[i]);
        serial[i] = recover_lose(e, &f[i])->serial;
        CHECK(e->state == ENGINE_RECOVERING && engine_hangs.losses == i + 1 &&
              engine_hang_latest_locked()->outcome == ENGINE_HANG_RECOVERING);
        CHECK(strstr(hang(), " error -110 outcome recovering absorbed 0 off 0\n"));
        if (i == 1) {
            at = mmio_n;
            engine_wedge(e, -EIO);
            CHECK(mmio_n == at && engine_hangs.losses == 2 && engine_hangs.record[1].absorbed == 1);
        }
        engine_run_work(NULL);
        CHECK(e->state == ENGINE_READY &&
              engine_hang_latest_locked()->outcome == ENGINE_HANG_RECOVERED);
        done_both(e);
    }
    CHECK(strstr(hang(), "\nlosses 3\nloss 1 ns ") && strstr(show_text, "\nloss 3 ns ") &&
          !strstr(show_text, "\nloss 2 ") && !strstr(show_text, "recovering"));
    for (u32 i = 0; i < 3; i++) {
        snprintf(line, sizeof(line), " serial %u kind 3d ", serial[i]);
        CHECK(!!strstr(show_text, line) == (i != 1));
        close_file(&f[i]);
    }
out:
    recover_done();
}

/* A recovery that fails: its loss becomes "held" with the reset's error, and nothing is read for
 * it. The late report that failed it is counted. */
static void test_hang_recovery_failed(void)
{
    struct poulsback_engine *e = hang_boot(true);
    struct engine_hang kept;
    struct file_parts f;
    unsigned at, reads = 0;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    recover_lose(e, &f);
    kept = engine_hangs.record[0];
    late_from_irq = true;
    engine_sgx_power_hook = sgx_power_late_loss;
    at = mmio_n;
    engine_run_work(NULL);
    for (unsigned i = at; i < mmio_n; i++)
        reads += !mmio_log[i].write && mmio_log[i].offset == 0x21c;
    CHECK(e->state == ENGINE_WEDGED && engine_hangs.losses == 1 && !reads);
    CHECK(strstr(hang(), " error -110 outcome held reset_error -5 absorbed 1 off 0\n"));
    kept.outcome = ENGINE_HANG_HELD;
    kept.reset_error = -EIO;
    kept.absorbed = 1;
    CHECK(!memcmp(&kept, &engine_hangs.record[0], sizeof(kept)));
    done_both(e);
    close_file(&f);
out:
    recover_done();
}

/* A loss after a recovery that goes straight to the HOLD is a record of its own, and the first one
 * keeps its outcome; a wake that fails finds the SGX off and reads nothing. */
static void test_hang_second_held(void)
{
    struct poulsback_engine *e = hang_boot(true);
    struct file_parts f;
    unsigned at;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    recover_lose(e, &f);
    engine_run_work(NULL);
    done_both(e);
    e->off = true;
    at = mmio_n;
    engine_wedge(e, -EIO);
    CHECK(mmio_n == at && e->state == ENGINE_WEDGED);
    CHECK(strstr(hang(), " error -110 outcome recovered absorbed 0 off 0\n") &&
          strstr(show_text, "\nloss 2 ns ") &&
          strstr(show_text, " error -5 outcome held absorbed 0 off 1\n"));
    close_file(&f);
out:
    recover_done();
}

/* The two HOLDs outside engine_wedge_locked: a drain that times out, with the job still in its
 * slot, and a bring-up that fails (recorded once when the interrupt lost the engine first). */
static void test_hang_drain(void)
{
    static const u32 ms[] = {0};
    struct poulsback_job *jobs[1];
    struct poulsback_engine *e = hang_boot(false);
    struct file_parts f;
    char line[32];
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    drain_start(e, &f, ms, 1, jobs);
    snprintf(line, sizeof(line), " serial %u kind 3d ", jobs[0]->serial);
    drain_timeouts = false;
    CHECK(poulsback_engine_sleep_prepare(dev) == -EBUSY);
    engine_sleep_hook = NULL;
    CHECK(engine_hangs.losses == 1 && strstr(hang(), " error -110 outcome held absorbed 0 ") &&
          strstr(show_text, line));
    drain_abandon(e);
}
static void test_hang_bringup(void)
{
    CHECK(!engine);
    memset(&engine_hangs, 0, sizeof(engine_hangs));
    model_reset();
    REG(sgx535.reg_core_id) = 0x01120000U;
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO) && mmio_writes == 0);
    CHECK(strstr(hang(), " error -19 outcome held absorbed 0 off 0\n") &&
          !strstr(show_text, "\njob"));
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO) && engine_hangs.losses == 1 &&
          !engine_hangs.record[0].absorbed);
    reboot(NULL);
    memset(&engine_hangs, 0, sizeof(engine_hangs));
    model_reset();
    hold_at_host_enable_mk = mk;
    invaldc_stuck = !mk;
    CHECK(poulsback_engine_get(dev) == ERR_PTR(-EIO) && !hold_at_host_enable_mk);
    CHECK(engine_hangs.losses == 1 && engine_hangs.record[0].error == (mk ? -EFAULT : -EIO));
    reboot(NULL);
}

/* No cost before a loss: the records stay empty over frames, none of the registers only a loss
 * reads is read, and after a recovery a frame makes the accesses it made before. */
static unsigned hang_frame(struct poulsback_engine *e, struct file_parts *f)
{
    unsigned at = mmio_n;
    struct poulsback_job *job = job3d(f, 1);
    engine_sched_run(&e->sched);
    engine_run_work(NULL);
    play_3d();
    engine_run_work(NULL);
    CHECK(dma_fence_is_signaled(job->done) && !job->done->error);
    done_both(e);
    for (unsigned i = at; i < mmio_n; i++)
        CHECK(mmio_log[i].write || (mmio_log[i].offset != 0x21c && mmio_log[i].offset != 0x72c));
    return mmio_n - at;
}
static void test_hang_steady(void)
{
    static const struct engine_hangs none;
    struct poulsback_engine *e = hang_boot(true);
    struct file_parts f, g;
    unsigned frame;
    CHECK(e != NULL);
    if (!e)
        goto out;
    open_file(e, &f);
    open_file(e, &g);
    hang_frame(e, &f);
    frame = hang_frame(e, &f);
    CHECK(hang_frame(e, &f) == frame && !memcmp(&none, &engine_hangs, sizeof(none)));
    recover_lose(e, &g);
    engine_run_work(NULL);
    done_both(e);
    hang_frame(e, &f);
    CHECK(engine_hangs.losses == 1 && hang_frame(e, &f) == frame);
    close_file(&g);
    close_file(&f);
out:
    recover_done();
}

int main(void)
{
    CHECK(mk == true && gpu_recovery == true);
    mk = false;
    /* Every suite but the recovery's plays the HOLD a failed recovery ends in. */
    gpu_recovery = false;
    test_mk_layout();
    test_mk_protect_fault();
    test_bringup();
    test_bringup_refused();
    test_bringup_alloc_refused();
    test_engine_poll();
    test_action_waits();
    test_names_and_accounting();
    test_show_means();
    test_job_3d();
    test_ta_drain_deferred();
    test_links();
    with_mk(test_links);
    test_links_turn_guard();
    test_links_made_guard();
    test_links_raster_turn_guard();
    test_links_raster_defer();
    test_links_wait();
    with_mk(test_links_wait);
    test_links_restart();
    with_mk(test_links_restart);
    test_links_lost_note();
    test_links_split();
    with_mk(test_links_split);
    test_links_chain();
    test_linked_lists();
    test_job_2d();
    test_job_2d_unknown_start();
    test_fence_lifetime();
    test_kill();
    test_unload();
    test_timeout_hold();
    test_timeout_completed();
    test_oom();
    test_oom_reserve_beside();
    test_te_step_pause();
    test_te_step_refusals();
    test_find_end();
    test_find_reissue();
    test_split_whole();
    test_split_partial();
    test_split_mte_page();
    test_split_whole_loss();
    test_split_no_progress();
    test_split_endless();
    test_spm_tails();
    test_spm_state_after_hold();
    test_reissue_after_hold();
    test_dpm_setup_after_hold();
    test_spm_action_after_hold();
    test_te_step_after_hold();
    test_spm_write_after_hold();
    test_spm_kick_after_hold();
    test_raster_start_after_hold();
    test_raster_now();
    with_mk(test_raster_now);
    test_raster_due_after_loss();
    test_raster_rest_recovered();
    with_mk(test_raster_rest_recovered);
    test_ta_start_after_hold();
    test_raster_only_after_hold();
    with_mk(test_raster_only_after_hold);
    test_root_clear_after_hold();
    test_ta_notify_after_hold();
    test_spm_links_after_hold();
    test_job_2d_burst_hold();
    test_oom_work_after_hold();
    test_irq_hold();
    test_unload_stuck();
    test_unload_refused();
    test_idle_power();
    test_idle_off_note();
    test_wedge_fence_order();
    test_start_lost_slot();
    test_spm_snapshot_flush();
    test_cpu_hold();
    test_root_clear();
    test_mk_resident();
    test_mk_failures();
    test_mk_chain_dep();
    test_mk_chain_run();
    test_mk_chain_refusals();
    test_mk_chain_declines();
    test_mk_chain_oom();
    test_mk_chain_late();
    test_mk_chain_late_retired();
    test_mk_chain_full();
    test_mk_chain_hold();
    test_mk_chain_not_admitted();
    test_mk_chain_2d();
    test_mk_chain_2d_window();
    test_mk_chain_ta_gap();
    test_mk_chain_enqueue_busy();
    test_mk_chain_sweep();
    test_raster_only();
    with_mk(test_raster_only);
    test_raster_only_tables();
    with_mk(test_raster_only_tables);
    test_raster_queue();
    with_mk(test_raster_queue);
    test_raster_queue_paths();
    with_mk(test_raster_queue_paths);
    test_oom_deferred_signal();
    with_mk(test_oom_deferred_signal);
    test_raster_queue_hold();
    with_mk(test_raster_queue_hold);
    test_raster_use_cache();
    with_mk(test_raster_use_cache);
    test_mk_chain_raster_only();
    with_mk(test_unload);
    with_mk(test_timeout_hold);
    with_mk(test_timeout_completed);
    with_mk(test_oom);
    with_mk(test_oom_reserve_beside);
    with_mk(test_spm_tails);
    with_mk(test_kill);
    with_mk(test_te_step_pause);
    with_mk(test_find_end);
    with_mk(test_find_reissue);
    with_mk(test_split_whole);
    with_mk(test_split_partial);
    with_mk(test_split_endless);
    with_mk(test_split_final_beside_2d);
    with_mk(test_split_mte_page);
    with_mk(test_split_whole_loss);
    with_mk(test_oom_work_after_hold);
    with_mk(test_irq_hold);
    with_mk(test_unload_stuck);
    with_mk(test_unload_refused);
    with_mk(test_idle_power);
    test_pds_one_writer();
    with_mk(test_pds_one_writer);
    with_mk(test_root_clear);
    test_sleep_park_race();
    test_sleep_slotless_dispatch();
    test_system_sleep();
    test_system_sleep_mk();
    test_system_sleep_idle_off();
    test_system_sleep_restore_failed(false);
    test_system_sleep_restore_failed(true);
    with_mk(test_sleep_park_race);
    with_mk(test_sleep_slotless_dispatch);
    with_mk(test_system_sleep);
    with_mk(test_system_sleep_idle_off);
    with_mk(test_system_sleep_restore_failed_program);
    with_mk(test_system_sleep_restore_failed_platform);
    test_recover_timeout();
    test_recover_fault();
    test_recover_oom();
    with_mk(test_recover_timeout);
    with_mk(test_recover_fault);
    with_mk(test_recover_oom);
    test_recover_drain();
    with_mk(test_recover_drain);
    test_recover_storm();
    test_recover_late_loss();
    with_mk(test_recover_late_loss);
    test_recover_late_software_loss();
    with_mk(test_recover_late_software_loss);
    test_recover_retain_slots();
    test_recover_ceiling();
    test_recover_after_hold();
    test_recover_refused_idles();
    test_recover_timeout_frees();
    with_mk(test_recover_timeout_frees);
    test_recover_late_irq_fault();
    with_mk(test_recover_late_irq_fault);
    test_recover_named_causes();
    test_recover_video_held_runs();
    with_mk(test_recover_video_held_runs);
    test_recover_waits_tail();
    test_recover_between_slots();
    test_recover_wake_timeout();
    test_recover_wake_by_other();
    test_recover_wait_timeout();
    test_recover_stale_poll();
    test_off_poll_ignored();
    test_recover_not_fatal();
    test_recover_split_whole();
    with_mk(test_recover_split_whole);
    test_recover_split_events();
    with_mk(test_recover_split_events);
    test_recover_run_waits();
    with_mk(test_recover_run_waits);
    test_drain_slow();
    with_mk(test_drain_slow);
    test_drain_hung();
    with_mk(test_drain_hung);
    test_drain_loss_race();
    with_mk(test_drain_loss_race);
    test_drain_timeout_late();
    with_mk(test_drain_timeout_late);
    test_drain_timer_due();
    with_mk(test_drain_timer_due);
    test_drain_stuck();
    with_mk(test_drain_stuck);
    test_drain_split();
    with_mk(test_drain_split);
    test_drain_limit();
    with_mk(test_drain_limit);
    test_sleep_complete_recovering();
    test_hang_note();
    test_hang_slots();
    test_hang_chained();
    test_hang_fault();
    test_fault_cause();
    test_hang_recovered();
    with_mk(test_hang_recovered);
    test_hang_recovery_failed();
    with_mk(test_hang_recovery_failed);
    test_hang_second_held();
    test_hang_drain();
    with_mk(test_hang_drain);
    test_hang_bringup();
    with_mk(test_hang_bringup);
    test_hang_steady();
    with_mk(test_hang_steady);
    printf("engine: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
