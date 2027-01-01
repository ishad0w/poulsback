// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The engine with the SGX545's profile, on the engine suite's register model: bring-up with linked
 * free lists, 3D and raster-only jobs from their start to the fence, another file's reload, an
 * interrupt at every look at the events, a page fault without an event, an event without an
 * interrupt, scenes rendered in parts, also after a stop of the vertex unit alone, out of memory
 * without that, the reset, system sleep and unload; the losses, a raster that works on, scenes in
 * parts, missed events and system sleep with the microkernel, too. Every register the engine touches,
 * debugfs included, must be one of the SGX545's. CPU evidence only: the model says what the core
 * answers. */
#define main engine_suite
#include "test_poulsback_engine.c"
#undef main

/* The SGX545's registers as far as they are known, in pairs: from, to. */
static const u16 known[][2] = {
    {0x000, 0x008}, {0x01c, 0x020}, {0x080, 0x080}, {0x110, 0x118}, {0x12c, 0x140}, {0x148, 0x148},
    {0x200, 0x224}, {0x230, 0x24c}, {0x274, 0x274}, {0x2a0, 0x2a8}, {0x2b0, 0x2b4}, {0x2d0, 0x2d4},
    {0x304, 0x30c}, {0x324, 0x324}, {0x364, 0x374}, {0x400, 0x42c}, {0x438, 0x448}, {0x480, 0x494},
    {0x4b8, 0x4bc}, {0x4c4, 0x4c8}, {0x4dc, 0x4dc}, {0x4e8, 0x4e8}, {0x50c, 0x50c}, {0x520, 0x520},
    {0x600, 0x604}, {0x618, 0x64c}, {0x658, 0x65c}, {0x660, 0x668}, {0x674, 0x674}, {0x680, 0x684},
    {0x694, 0x69c}, {0x700, 0x700}, {0x70c, 0x710}, {0x71c, 0x71c}, {0x724, 0x730}, {0x734, 0x734},
    {0x73c, 0x740}, {0x74c, 0x74c}, {0x800, 0x804}, {0x810, 0x818}, {0xa00, 0xa48}, {0xa58, 0xa80},
    {0xaa0, 0xaa8}, {0xaac, 0xaac}, {0xab8, 0xabc}, {0xac4, 0xac8}, {0xad0, 0xad4}, {0xae0, 0xae0},
    {0xb0c, 0xb20}, {0xb30, 0xb30}, {0xb80, 0xb98}, {0xc00, 0xc08}, {0xc38, 0xc7c}, {0xc84, 0xc84},
    {0xc90, 0xc90}, {0xca0, 0xca0}, {0xca8, 0xca8}, {0xcac, 0xcb0}};

static void only_known(void)
{
    for (unsigned i = 0; i < mmio_n; i++) {
        unsigned k = 0;
        while (k < ARRAY_SIZE(known) &&
               (mmio_log[i].offset < known[k][0] || mmio_log[i].offset > known[k][1]))
            k++;
        if (k == ARRAY_SIZE(known))
            fprintf(stderr, "register %03x\n", mmio_log[i].offset);
        CHECK(k < ARRAY_SIZE(known));
    }
}

static bool flush_faults; /* the flush of the tail pointers */
static bool list_stuck;   /* the TA's list never loads */
static bool
    clear_tells; /* the clear of the TA's state raises the event that a TA waits for, not that of its caches */
static bool caches_late;     /* the invalidate before a raster's start takes long */
static bool rastering;       /* a raster was started, and no TA since */
static unsigned busy_reads;  /* the raster's clock is on for so many looks */
static unsigned routed_busy; /* the directories were changed under a raster that worked on */
/* The TA's limit of the global list, as its list's last load took it, and whether a TA that went on
 * has stopped for it. */
static u32 global_limit;
static bool global_stop;

/* What this core raises at a write that the SGX535 does not. Bit 10 of the second group comes with the
 * start-up, and the fault register's bit 19 stands at rest. */
static void sgx545_events(u32 offset, u32 value)
{
    REG(REG_BIF_INT_STAT) |= 0x00080000U;
    if (offset == REG_TE_TPCCONTROL && (value & TPC_FLUSH) && flush_faults)
        REG(REG_BIF_INT_STAT) |= 0x4U;
    if (offset == 0x684 && list_stuck)
        REG(0x118) &= ~1U;
    if (offset == 0x684)
        global_limit = REG(0x628) & 0xffffU;
    if (offset == 0x200 || offset == 0x69c)
        global_stop = offset == 0x69c && value == 1U && !(REG(REG_DMS_CTRL) & 1U) &&
                      REG(REG_DPM_GLOBAL_STATUS) >> 16 >= global_limit;
    if (offset == 0x428 || offset == 0x200)
        rastering = offset == 0x428;
    if (offset == REG_BIF_BANK0)
        routed_busy += rastering && busy_reads;
    if (offset == 0xad0)
        REG(0x138) |= 0x26U;
    else if (offset == 0xad4 && !caches_late)
        REG(0x138) |= 0x4aU;
    else if ((offset == 0x24c && (value & 1U) && !clear_tells) ||
             (offset == 0x694 && value == 2U && clear_tells))
        REG(REG_EVENT_STATUS2) |= 0x1000U;
    else if (offset == 0x804)
        REG(REG_EVENT_STATUS2) |= 0x0400U;
    else if (offset == REG_SOFT_RESET && (value & 1U))
        REG(REG_BIF_CTRL) |= 0xff00U; /* the requesters' way around the page tables */
    else if (offset == REG_SOFT_RESET && value)
        CHECK(!(REG(REG_BIF_CTRL) & 0xff00U));
}

/* An interrupt just before each look at the events, as another thread takes it: what a program waits
 * for must still be there after it. */
static bool storm, late_fault;
static unsigned storms;
static u32 late_pages;  /* what DPM_PAGE_STATUS shows once that clock is off; 0: no change */
static u32 clocks_on;   /* beside the DPM's, which never stops */
static bool lost_flush; /* a look of the timer finds a fault while the flush is waited for */
static bool lost_load;  /* and while the load of the TA's list is */
static u32 early_stop;  /* an out of memory raised during that load, before the TA goes on */
static void event(u32 status1);
static void interrupt_first(u32 offset)
{
    if (!engine_irq_depth &&
        ((lost_flush && offset == REG_EVENT_STATUS && (REG(offset) & EV_TPC_FLUSH)) ||
         (lost_load && offset == REG_EVENT_STATUS2 && (REG(offset) & 1U)))) {
        lost_flush = lost_load = false;
        REG(REG_BIF_INT_STAT) |= 0x4U;
        CHECK(engine_sched_timeout(&engine->sched));
    }
    if (early_stop && offset == REG_EVENT_STATUS2 && !engine_irq_depth && (REG(offset) & 1U)) {
        const u32 bits = early_stop;
        early_stop = 0;
        event(bits);
    }
    if (offset == 0x008) {
        REG(0x008) = 0x20U | clocks_on | (busy_reads && busy_reads--);
        if (late_fault && busy_reads == 1)
            REG(REG_BIF_INT_STAT) = 0x00090004U;
        if (late_pages && !busy_reads) {
            REG(REG_DPM_PAGE_STATUS) = late_pages & 0xffff0000U;
            late_pages = 0;
        }
    }
    if (!storm || engine_irq_depth || (offset != REG_EVENT_STATUS && offset != REG_EVENT_STATUS2))
        return;
    storm = false;
    storms++;
    CHECK(engine_interrupt(REG(REG_EVENT_STATUS), REG(REG_EVENT_STATUS2)));
    storm = true;
}

static void event(u32 status1)
{
    if (engine->mk.ready) {
        raise(status1);
        return;
    }
    CHECK(!(status1 & ~REG(REG_HOST_ENABLE)));
    REG(REG_EVENT_STATUS) |= status1;
    if (status1 & EV_TA_FINISHED)
        use_ta_kicked = 0;
    CHECK(engine_interrupt(status1, REG(REG_EVENT_STATUS2)));
}

static void play(void)
{
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
}

static void start(struct poulsback_engine *e, const struct poulsback_job *job)
{
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    CHECK(e->ta_job == job && mmio_log[last_write()].offset == 0x200);
}

/* Reaps the one job that ended; true when it ended well. */
static bool ended_well(struct poulsback_engine *e, const struct poulsback_job *job)
{
    const bool good = job->done && dma_fence_is_signaled(job->done) && !job->done->error;
    CHECK(engine_sched_done(&e->sched) == 1);
    return good;
}

static bool works(struct poulsback_engine *e, struct file_parts *f)
{
    const struct poulsback_job *job = job3d(f, 1);
    const unsigned marks = errsites;
    start(e, job);
    play();
    CHECK(errsites == marks);
    return ended_well(e, job);
}

/* Puts every register that a client sets in PHASE, through the core's table, in front of the job's
 * program LIST, as SUBMIT does: how many. */
static u32 client_registers(enum poulsback_reg_phase phase, struct sgx535_engine121_action *list,
                            u32 count)
{
    static const u32 values[] = {0,          0x80,  0xa2, 0x100000, 0x358637bd, 0xf0000,
                                 0x01400000, 0x300, 1,    4}; /* one of them is right */
    const struct poulsback_reg_table *table = &engine->gpu->registers[phase];
    struct sgx535_engine121_action own[POULSBACK_REG_RASTER_SLOTS];
    u32 seen = 0, n = 0, offset, value, i;

    for (offset = 0; offset < 0x1000; offset += 4)
        for (i = 0; i <= ARRAY_SIZE(values); i++) {
            const bool va = i == ARRAY_SIZE(values);
            const struct poulsback_reg_request r = {
                .offset = offset, .value = va ? 0 : values[i], .has_va = va, .va = 0x34000000};

            if (poulsback_reg_resolve(table, &r, &seen, &value))
                continue;
            own[n++] = (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, offset, value, 0};
            break;
        }
    CHECK(poulsback_reg_complete(table, seen));
    memmove(list + n, list, count * sizeof(*list));
    memcpy(list, own, n * sizeof(*list));
    return n;
}

/* Those COUNT writes stand in the log from FROM on, before the START, and no program changes them. */
static void client_wrote(unsigned from, const struct sgx535_engine121_action *own, u32 count,
                         u32 start_offset)
{
    const int kick = find_write((int)from, start_offset, 1);

    for (u32 i = 0; i < count; i++) {
        const int at = find_write((int)from, own[i].offset, own[i].value);
        CHECK(at >= 0 && at < kick && writes_to(from, own[i].offset) == 1);
    }
}

static void test_core_jobs(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e;
    struct poulsback_job *a, *b;
    struct file_parts f, g;
    u32 ta_client;
    int at;

    mk = false;
    e = boot();
    CHECK(e && !e->mk.ready && table_links(e));
    CHECK(e->sched.timeout == ENGINE_FAULT_LOOK_MS && e->sched2d.timeout == ENGINE_JOB_TIMEOUT_MS);
    if (!e)
        return;
    CHECK(REG(REG_HOST_ENABLE) == 0x0204300fU && !REG(REG_HOST_ENABLE2) &&
          writes_to(0, 0xa74) == 1 && REG(0xa74) == 0x57e08200U && !writes_to(0, 0x6a8));
    CHECK(find_write(0, 0x664, 5) >= 0 &&
          find_write(0, REG_HOST_CLEAR2, 0x400U) > find_write(0, 0x680, 1) &&
          !REG(REG_EVENT_STATUS2));
    /* every code bank: a window of its own, or closed */
    for (at = 0xa0c; at <= 0xa48; at += 4)
        CHECK(writes_to(0, at) == 1 && !REG(at) == (at > 0xa18 && (at < 0xa34 || at > 0xa40)));
    open_file(e, &f);
    open_file(e, &g);
    a = job3d(&f, 1);
    b = job3d(&f, 1);
    ta_client = client_registers(POULSBACK_REG_TA, a->ta, a->ta_count);
    a->ta_count += ta_client;
    a->raster_client = client_registers(POULSBACK_REG_RASTER, a->raster, a->raster_count);
    a->raster_count += a->raster_client;
    /* one at a time: the second one waits in the scheduler */
    CHECK(engine_sched_run(&e->sched) == 1 && !engine_sched_run(&e->sched));
    from = mmio_n;
    engine_run_work(NULL);
    CHECK(e->ta_job == a && !a->dpm && find_write((int)from, 0x630, 0) >= 0 &&
          mmio_log[last_write()].offset == 0x200);
    client_wrote(from, a->ta, ta_client, 0x200);
    from = mmio_n;
    event(EV_TA_FINISHED);
    at = find_write((int)from, 0x224, TPC_FLUSH);
    CHECK(at >= 0 && at == last_write());
    engine_run_work(NULL);
    at = find_write(at, REG_HOST_CLEAR, EV_TPC_FLUSH);
    CHECK(at > 0 && find_write(at, 0x404, 0) > at && find_write(at, 0x428, 1) == last_write() &&
          !writes_to(from, REG_SOFT_RESET));
    client_wrote(from, a->raster, a->raster_client, 0x428);
    /* the state stays for the raster, which gives the pages back by it */
    CHECK(!writes_to(from, 0x694) && !writes_to(from, 0x698) && !writes_to(from, 0x24c));
    CHECK(e->raster_job == a && !e->ta_job);
    event(EV_PIXELBE_END);
    CHECK(e->raster_job == a); /* its pages are still to come back */
    event(EV_DPM_3D_MEM_FREE);
    CHECK(ended_well(e, a));
    CHECK(engine_sched_run(&e->sched) == 1);
    from = mmio_n;
    engine_run_work(NULL);
    /* the first memory context again; the lists as they are */
    CHECK(e->ta_job == b && !b->dpm && find_write((int)from, 0x630, 0) >= 0 &&
          !writes_to(from, 0x684));
    play();
    CHECK(ended_well(e, b));
    /* another file: its own links, then both lists */
    from = mmio_n;
    CHECK(works(e, &g) && e->links_made == 2 && table_links(e) &&
          find_write((int)from, 0x684, 1) >= 0 && find_write((int)from, 0x680, 1) >= 0);
    /* a raster-only job: a box of tiles, no table of regions, no memory to give back */
    a = job_ro(&g);
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 1 && !engine_run_work(NULL));
    CHECK(e->raster_job == a && find_write((int)from, 0x404, 3) >= 0 &&
          find_write((int)from, 0x410, 1U << 16 | 3U) >= 0 && !writes_to(from, 0x408));
    event(EV_PIXELBE_END);
    CHECK(ended_well(e, a));
    /* and one that names the order of its tiles, which the kernel's own word keeps */
    a = job_ro(&g);
    a->raster[a->raster_client++] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, REG_ISP_RENDER, 0x33, 0};
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 1 && !engine_run_work(NULL));
    CHECK(e->raster_job == a && find_write((int)from, REG_ISP_RENDER, 0x33) >= 0 &&
          find_write((int)from, REG_ISP_RENDER, 3) < 0);
    event(EV_PIXELBE_END);
    CHECK(ended_well(e, a));
    /* the next one names none and has the kernel's order again */
    a = job_ro(&g);
    from = mmio_n;
    CHECK(engine_sched_run(&e->sched) == 1 && !engine_run_work(NULL));
    CHECK(e->raster_job == a && find_write((int)from, REG_ISP_RENDER, 3) >= 0 &&
          find_write((int)from, REG_ISP_RENDER, 0x33) < 0);
    event(EV_PIXELBE_END);
    CHECK(ended_well(e, a));
    CHECK(strstr(show(e), "\nmk_protect_faults 0\nfaults 0 irqs_missed 0\n"));
    /* the last job leaves nothing that keeps sleep or unload */
    CHECK(e->state == ENGINE_READY && !REG(REG_EVENT_STATUS2));
    close_file(&f);
    close_file(&g);
    gem_rcu_grace();
    /* the power-down ends with both clock words, the common one first */
    from = mmio_n;
    unload_clean(pages, heap);
    at = find_write((int)from, REG_HOST_ENABLE2, 0);
    CHECK(at > 0 && find_write(at, 0x000, 0) == last_write() - 1 &&
          find_write(at, 0x004, 0) == last_write());
}

/* A recovery without the BIF's pause; FAULTS requests are left to drain, of the last requester. */
static void recovered(struct poulsback_engine *e, unsigned from, int cause, unsigned faults)
{
    int reset;
    reset_faults = faults;
    reset_drained = 0;
    reset_fault_stat = 0x00098000U;
    CHECK(e->state == ENGINE_RECOVERING && e->recover_cause == cause);
    memset(page_address(e->dpm[1][0]), 0, PAGE_SIZE);
    engine_run_work(NULL);
    CHECK(e->state == ENGINE_READY && !e->error && e->recoveries == 1 && table_links(e));
    reset = find_write((int)from, REG_SOFT_RESET, 0x3fU);
    CHECK(reset > 0 && writes_to(from, REG_SOFT_RESET) == 3 + 2 * faults &&
          find_write(reset, REG_SOFT_RESET, 0x3eU) > reset && !reset_faults &&
          reset_drained == faults && e->recover_drain == faults &&
          find_write((int)from, REG_HOST_ENABLE, 0) < reset &&
          find_write(reset, 0x684, 1) > reset &&
          REG(REG_HOST_ENABLE) == (mk ? 0x0200700eU : 0x0204300fU));
    CHECK(find_write((int)from, REG_BIF_CTRL, BIF_CTRL_PAUSE) < 0);
    /* the clocks' status, not the second clock word */
    CHECK(strstr(show(e), "recovery regs ") && strstr(show_text, " 008=") &&
          !strstr(show_text, " 004="));
}

/* The interrupts of a scene's end and start take away nothing that its programs wait for. */
static void test_core_interrupted(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct file_parts f, g;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    storms = 0;
    storm = true;
    CHECK(works(e, &f) && works(e, &f) && works(e, &g));
    storm = false;
    CHECK(storms > 10 && e->state == ENGINE_READY && e->links_made == 2);
    close_file(&f);
    close_file(&g);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The scheduler's timer over MS of JOB, until the job is lost: how often it came. */
static unsigned looks(struct poulsback_engine *e, const struct poulsback_job *job, u32 ms)
{
    unsigned n;

    for (n = 0; n < ms / ENGINE_FAULT_LOOK_MS && !job->held; n++) {
        engine_clock_ns += ENGINE_FAULT_LOOK_MS * NSEC_PER_MSEC;
        CHECK(engine_sched_timeout(&e->sched) == &job->base);
    }
    return n;
}

enum loss {
    FAULT_FIRST_LOOK,
    FAULT_LATER_LOOK,
    FAULT_AT_START,
    FAULT_ENDED,    /* the job's last event comes all the same */
    FAULT_SETTLING, /* between that event and the raster's last work */
    FAULT_RASTER_ONLY,
    SILENCE,
    NO_MEMORY,
    NO_MEMORY_ZLS,
    LOSSES
};

/* The core's own registers in the hang dump, in its order. */
static const u16 hang_regs[] = {0xb80, 0xb84, 0xb0c, 0xb18, 0xb88, 0xb94, 0xb10,
                                0xb1c, 0xb8c, 0xb98, 0xb14, 0xb20, 0x308, 0x30c,
                                0x438, 0x444, 0x448, 0x2a0, 0x2a4, 0x304};

/* A loss with a value of its own in each of them: the dump shows all, after the common ones. */
static void time_out_with_marks(struct poulsback_engine *e, const struct poulsback_job *job)
{
    u32 before[ARRAY_SIZE(hang_regs)];
    char want[ARRAY_SIZE(hang_regs) * 13 + 2];
    size_t n = 0;

    for (unsigned i = 0; i < ARRAY_SIZE(hang_regs); i++) {
        before[i] = REG(hang_regs[i]);
        REG(hang_regs[i]) = 0x5a000000U | hang_regs[i];
        n += (size_t)snprintf(want + n, sizeof(want) - n, " %03x=5a000%03x", hang_regs[i],
                              hang_regs[i]);
    }
    want[n++] = '\n';
    want[n] = 0;
    /* not before its 2 s are over */
    CHECK(looks(e, job, 5000) == 1);
    for (unsigned i = 0; i < ARRAY_SIZE(hang_regs); i++)
        REG(hang_regs[i]) = before[i];
    CHECK(strstr(hang(), want) > strstr(show_text, "\nregs c78="));
}

static void test_core_loss(enum loss loss)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    const bool fault = loss < SILENCE;
    unsigned from = 0;
    int cause = fault ? -EFAULT : loss == SILENCE ? -ETIMEDOUT : -ENOSPC;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    err_log[0] = 0;
    if (loss == FAULT_AT_START) {
        /* the core stops at the clear of the TA's state: its event never comes */
        a = job3d(&f, 1);
        REG(REG_BIF_INT_STAT) = 0x00090004U;
        REG(REG_BIF_FAULT) = 0x4803f080U;
        state_op_stuck = 2;
        mk_mock_abort_command = mk; /* its poll ends, and the task gives up */
        CHECK(engine_sched_run(&e->sched) == 1);
        CHECK(engine_run_work(e->wq) == !mk); /* the microkernel takes a start at once */
        state_op_stuck = 0;
        mk_mock_abort_command = false;
    } else if (loss == FAULT_RASTER_ONLY) {
        a = job_ro(&f);
        CHECK(engine_sched_run(&e->sched) == 1);
        engine_run_work(NULL);
        CHECK(e->raster_job == a);
        from = mmio_n;
        REG(REG_BIF_INT_STAT) = 0x00090004U;
        REG(REG_BIF_FAULT) = 0x4803f080U;
        event(EV_PIXELBE_END);
    } else {
        a = job3d(&f, 1);
        start(e, a);
        if (loss == FAULT_LATER_LOOK)
            CHECK(looks(e, a, 700) == 7 && e->state == ENGINE_READY);
        if (loss == SILENCE)
            CHECK(looks(e, a, 1900) == 19 && e->state == ENGINE_READY && !e->irqs_missed);
        from = mmio_n;
        REG(REG_DPM_PAGE_STATUS) = 8188U << 16;
        if (loss == FAULT_SETTLING) {
            late_fault = true;
            busy_reads = 5;
            REG(REG_BIF_FAULT) = 0x4803f080U;
        } else if (fault) {
            REG(REG_BIF_INT_STAT) = 0x00090004U;
            REG(REG_BIF_FAULT) = 0x4803f080U;
            /* an event beside the fault does not hide it */
            if (loss == FAULT_FIRST_LOOK)
                REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
        }
        if (loss == FAULT_ENDED || loss == FAULT_SETTLING)
            play();
        else if (cause == -ENOSPC)
            event(loss == NO_MEMORY_ZLS ? EV_OOM_ZLS : EV_OOM_MT);
        else if (loss == SILENCE)
            time_out_with_marks(e, a);
        else
            CHECK(looks(e, a, 5000) == 1);
    }
    CHECK(a->held && a->done->error == -EIO && e->faults == fault && !e->irqs_missed);
    if (fault)
        CHECK(strstr(err_log, "BIF fault 00090004 at 4803f080 (unknown cause), ") &&
              e->fault_addr == 0x4803f080U && strstr(hang(), " error -14 ") &&
              strstr(show_text, "\nfault 00090004 at 4803f080\nfault_cause unknown cause\n") &&
              !strstr(err_log, "is behind error -110") ==
                  (loss >= FAULT_ENDED && loss <= FAULT_RASTER_ONLY));
    late_fault = false;
    if (cause == -ENOSPC)
        CHECK(strstr(err_log, "more than 32752 KiB of parameter memory: lost (8188 of 8192 pages"));
    CHECK(engine_hangs.record[engine_hangs.losses > 1U].error == cause);
    recovered(e, from, cause, fault ? 2 : 0);
    done_both(e);
    CHECK(works(e, &g));
    CHECK(strstr(show(e), fault ? "\nfaults 1 irqs_missed 0\n" : "\nfaults 0 irqs_missed 0\n"));
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

/* A job whose scene may be rendered in parts, with a depth plane or with colour alone. */
#define PART_BACKGROUND 0x08012340U
#define PART_CONTINUATION 0x08045670U
static struct poulsback_job *job_parts(struct file_parts *f, bool depth)
{
    const struct sgx535_engine121_action client[] = {
        {SGX535_ENGINE121_WRITE, 0x480, depth ? 0x138U : 0, 0},
        {SGX535_ENGINE121_WRITE, 0x484, 0x1000000U, 0},
        {SGX535_ENGINE121_WRITE, 0x488, 0x2000000U, 0},
        {SGX535_ENGINE121_WRITE, 0x414, 0x000f0000U, 0},
        {SGX535_ENGINE121_WRITE, 0x4c4, PART_BACKGROUND, 0},
    };
    struct poulsback_job *job = job3d(f, 1);

    memmove(job->raster + ARRAY_SIZE(client), job->raster,
            job->raster_count * sizeof(*job->raster));
    memcpy(job->raster, client, sizeof(client));
    job->raster_client = ARRAY_SIZE(client);
    job->raster_count += ARRAY_SIZE(client);
    job->planes = depth ? SGX535_SPM_DEPTH : 0;
    job->continuation = PART_CONTINUATION;
    job->splits = true;
    job->state_table = poulsback_scene_state_table(job->scene);
    return job;
}

/* The last write but for the acknowledgement of the microkernel's answer to a segment. */
static int last_step(void)
{
    const int clear2 = last_write(), clear = write_before(clear2);

    if (mk && clear >= 0 && mmio_log[clear2].offset == REG_HOST_CLEAR2 &&
        mmio_log[clear].offset == REG_HOST_CLEAR && mmio_log[clear].value == EV_SW_EVENT)
        return write_before(clear);
    return clear2;
}

/* The last stop before a part, and which units ask then (0x734): the TE, thus a split at once. */
static u32 stop_event = EV_OOM_MT, stop_asks = 1;

/* The TA stops with PAGES in use and is ended; what follows up to the render's start. */
static unsigned part_begins(struct poulsback_engine *e, const struct poulsback_job *job, u32 pages)
{
    const u32 abort[][2] = {{0x134, stop_event}, {0x24c, 1}, {0x69c, 4}};
    const u32 render[][2] = {
        {0x630, 2}, {0x62c, job->state_table},
        {0x694, 1}, {0x694, 2},
        {0x630, 3}, {0x674, job->state_table},
        {0x694, 4}, {0x630, 2},
        {0x658, 1}, {0x428, 1},
    };
    const unsigned from = mmio_n, runs = e->mk.spm_runs;
    int at;

    REG(REG_DPM_PAGE_STATUS) = pages << 16;
    REG(REG_DPM_REQUESTING) = stop_asks;
    event(stop_event);
    engine_run_work(NULL);
    CHECK((at = writes_in_order((int)from, abort, ARRAY_SIZE(abort))) > 0 && e->spm &&
          (REG(REG_DMS_CTRL) & 1U) && !writes_to(from, 0x428));
    event(EV_TA_TERMINATE);
    engine_run_work(NULL);
    CHECK(writes_in_order(at, render, ARRAY_SIZE(render)) == last_step());
    CHECK(mk ? e->mk.spm_runs > runs : !e->mk.spm_runs); /* who ran the steps */
    CHECK(REG(0x50c) == REG(0x408) && REG(0x63c) == 3 && (REG(0x414) & 0x100U) &&
          !writes_to(from, REG_SOFT_RESET) && !writes_to(from, 0x230));
    return from;
}

/* That render leaves PAGES in use, the last of which come back after its events. */
static void part_ends(u32 pages)
{
    late_pages = pages << 16 | 1U;
    busy_reads = 3;
    event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
}

static bool goes_on(unsigned from)
{
    return mmio_log[last_step()].offset == 0x69c && mmio_log[last_step()].value == 1 &&
           writes_to(from, 0x69c) == 2 && !REG(0x658) && !(REG(REG_DMS_CTRL) & 1U);
}

/* Parts that give everything back: the limit stays, and the job's own raster draws the last one. */
static void test_core_parts(bool depth)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    CHECK(REG(0x624) == 8188U && REG(0x628) == (8188U | 0x10000U) && REG(0x668) == 7932U);
    a = job_parts(&f, depth);
    a->nostore = !depth; /* no plane that it could miss */
    a->mask_cut = true;  /* kept in the planes, thus no scratch */
    start(e, a);
    for (u32 part = 0; part < 3; part++) {
        from = part_begins(e, a, 8188);
        CHECK(REG(0x480) == (!depth ? 0U
                             : part ? 0xcc13eU
                                    : 0xc413cU) &&
              REG(0x484) == (depth && part ? 0x2000000U : 0x1000000U) &&
              REG(0x4c4) == (part ? PART_CONTINUATION : PART_BACKGROUND));
        /* each fill and render has its 2 s */
        CHECK(looks(e, a, 1900) == 19 && e->state == ENGINE_READY);
        a->irqs_missed = ENGINE_IRQS_MISSED_MAX;
        if (mk) { /* a late answer costs the job neither its time nor one of its missed events */
            const u64 due = a->due_ns;
            REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
            (void)engine_sched_timeout(&e->sched);
            CHECK(e->state == ENGINE_READY && !a->held && a->due_ns == due &&
                  a->irqs_missed == ENGINE_IRQS_MISSED_MAX && e->irqs_missed == part + 1 &&
                  !(REG(REG_EVENT_STATUS) & EV_SW_EVENT));
        }
        part_ends(0);
        CHECK(!a->irqs_missed);
        CHECK(goes_on(from) && !writes_to(from, 0x624) && e->state == ENGINE_READY &&
              e->sched.resumed == ENGINE_FAULT_LOOK_MS);
    }
    from = mmio_n;
    play();
    CHECK(writes_to(from, 0x428) == 1 && !REG(0x658) && REG(0x50c) != REG(0x408) &&
          REG(0x480) == (depth ? 0xc13aU : 0U) && REG(0x4c4) == PART_CONTINUATION &&
          !writes_to(from, 0x694));
    CHECK(ended_well(e, a) && e->partials == 3 && !e->wholes && !e->te_steps && !e->zls_raised &&
          e->mask_partials == 3 && !e->mask_noscratch && !e->nostore_partials &&
          !REG(REG_EVENT_STATUS2)); /* nothing left that keeps sleep or unload */
    CHECK(works(e, &f));
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* A part that gives one page back: the limit goes up, the next part helps, and the scene's end is
 * drawn from the other context before the limit comes back. */
static void test_core_raise(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    const u32 up[][2] = {{0x624, 8190}, {0x628, 0x10000U | 8189U}, {0x684, 1}, {0x69c, 1}};
    const u32 down[][2] = {{0x428, 1},
                           {0x694, 2},
                           {0x24c, 1},
                           {0x224, 0x40000000U},
                           {0x134, EV_TPC_FLUSH},
                           {0x624, 8188},
                           {0x628, 0x10000U | 8188U},
                           {0x684, 1}};
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    from = part_begins(e, a, 8188);
    part_ends(8187);
    CHECK(goes_on(from) && a->split_little);
    from = mmio_n;
    REG(REG_DPM_PAGE_STATUS) = 8188U << 16;
    event(EV_OOM_GBL);
    engine_run_work(NULL);
    CHECK(writes_in_order((int)from, up, ARRAY_SIZE(up)) == last_write() && e->zls_raised &&
          !e->spm && !(REG(REG_DMS_CTRL) & 1U) && !writes_to(from, 0x694) &&
          (REG(0x218) & 0x500000U) == 0x500000U);
    from = part_begins(e, a, 8190);
    part_ends(8188);
    CHECK(goes_on(from) && !a->split_little && REG(0x624) == 8190U && e->zls_raised);
    /* the last part a scene may have, and it ends */
    a->partials = ENGINE_SPM_PARTS_MAX;
    from = mmio_n;
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(writes_to(from, 0x428) == 1 && !writes_to(from, 0x658) && !REG(0x658) &&
          REG(0x624) == 8190U && REG(0x4c4) == PART_CONTINUATION);
    part_ends(0);
    CHECK(writes_in_order((int)from, down, ARRAY_SIZE(down)) > 0 && writes_to(from, 0x428) == 1 &&
          !e->zls_raised && !(REG(REG_DMS_CTRL) & 1U));
    CHECK(ended_well(e, a) && e->partials == 2 && e->wholes == 1 && e->te_steps == 1 &&
          !REG(REG_EVENT_STATUS2));
    CHECK(works(e, &f) && e->links_made == 1);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

#define GLOBAL_PAGES 549U
/* The TA stops for stop_event with PAGES in use, and the vertex unit alone asks for one: the global
 * list's limit goes down to what the list holds, and the TA goes on until it stops for that list. */
static void turned(struct poulsback_engine *e, const struct poulsback_job *job, u32 pages)
{
    const u32 down[][2] = {
        {0x134, stop_event}, {0x628, 0x10000U | GLOBAL_PAGES}, {0x684, 1}, {0x69c, 1}};
    const unsigned from = mmio_n, globals = e->globals, steps = e->te_steps;
    const u32 zls = REG(0x624);

    REG(REG_DPM_PAGE_STATUS) = pages << 16;
    REG(REG_DPM_GLOBAL_STATUS) = GLOBAL_PAGES << 16 | (GLOBAL_PAGES + 1U);
    REG(REG_DPM_REQUESTING) = 2;
    global_stop = false;
    event(stop_event);
    engine_run_work(NULL);
    CHECK(writes_in_order((int)from, down, ARRAY_SIZE(down)) == last_write() && global_stop &&
          !writes_to(from, 0x24c) && !writes_to(from, 0x694) && writes_to(from, 0x69c) == 1);
    CHECK(REG(0x624) == zls && e->state == ENGINE_READY && !e->spm && e->ta_job == job &&
          e->globals == globals + 1 && e->te_steps == steps && e->spm_requesting == 2);
    CHECK(e->zls_raised); /* thus no job is chained to it or joins its raster */
}

/* The part that follows, at a second stop for EVENTS, at one of the vertex unit's with the TE asking, too:
 * the limit is LIMIT again before the TA is ended, and the TA has not gone on between. */
static unsigned turned_part(struct poulsback_engine *e, const struct poulsback_job *job, u32 pages,
                            u32 events, u32 limit)
{
    const u32 back[][2] = {{0x628, 0x10000U | limit}, {0x684, 1}, {0x24c, 1}, {0x69c, 4}};
    const bool raised = e->spm_steps;
    unsigned from;

    stop_event = events;
    stop_asks = events == EV_OOM_GBL ? 2 : 3;
    from = part_begins(e, job, pages);
    stop_event = EV_OOM_MT;
    stop_asks = 1;
    CHECK(writes_in_order((int)from, back, ARRAY_SIZE(back)) > 0 && writes_to(from, 0x628) == 1 &&
          writes_to(from, 0x69c) == 1 && !writes_to(from, 0x624) && e->zls_raised == raised &&
          e->spm_before == pages);
    for (unsigned i = from; i < mmio_n; i++)
        CHECK(!mmio_log[i].write || mmio_log[i].offset != REG_DMS_CTRL || (mmio_log[i].value & 1U));
    return from;
}

/* The global list runs out before each part where the vertex unit alone asks for a page, and the parts
 * are those of any other stop: twice in one scene; also where that unit is refused again at the second
 * stop, and where the first one is the global list's or both's. Where the TE asks, too, the part comes
 * at once. */
static void test_core_turned(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, true);
    start(e, a);
    CHECK(looks(e, a, 1900) == 19); /* the detour takes from the job's 2 s and gives it none */
    for (u32 part = 0; part < 2; part++) {
        const u64 due = a->due_ns;

        early_stop = EV_OOM_GBL; /* no news */
        turned(e, a, 8188);
        CHECK(!early_stop && a->due_ns == due && !a->split_little && !a->split_poor);
        from = turned_part(e, a, 8188, EV_OOM_GBL, 8188);
        part_ends(part ? 5000 : 0);
        CHECK(goes_on(from) && e->partials == part + 1 && a->split_poor == part &&
              !a->split_little);
    }
    turned(e, a, 8188);
    from = turned_part(e, a, 8188, EV_OOM_MT, 8188);
    part_ends(0);
    CHECK(goes_on(from) && e->globals == 3);
    for (u32 i = 0; i < 2; i++) {
        stop_event = i ? EV_OOM_GBL : EV_OOM_MT | EV_OOM_GBL;
        turned(e, a, 8188);
        from = turned_part(e, a, 8188, EV_OOM_GBL, 8188);
        part_ends(0);
        CHECK(goes_on(from));
    }
    for (u32 i = 0; i < 3; i++) {
        stop_event = i == 1 ? EV_OOM_GBL : EV_OOM_MT;
        stop_asks = i == 2 ? 3 : 1;
        from = part_begins(e, a, 8188);
        part_ends(0);
        CHECK(goes_on(from) && !writes_to(from, 0x628));
    }
    stop_event = EV_OOM_MT;
    stop_asks = 1;
    CHECK(e->globals == 5 && strstr(show(e), " te_steps 0 ") && strstr(show_text, " globals 5 ") &&
          strstr(show_text, " requesting 00000003 "));
    from = mmio_n;
    play();
    CHECK(ended_well(e, a) && e->partials == 8 && !e->wholes && !writes_to(from, 0x628) &&
          !REG(REG_EVENT_STATUS2));
    CHECK(works(e, &f));
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The TA ends with the global list's limit down, after PARTS parts: the limit comes back before the
 * job's raster, after the flush of its end, and the next scene and a sleep find it at its base. */
static void test_core_turned_end(u32 parts)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    const u32 end[][2] = {{REG_TE_TPCCONTROL, TPC_FLUSH},
                          {0x134, EV_TPC_FLUSH},
                          {0x628, 0x10000U | 8188U},
                          {0x684, 1},
                          {0x428, 1}};
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    for (u32 part = 0; part < parts; part++) {
        turned(e, a, 8188);
        turned_part(e, a, 8188, EV_OOM_GBL, 8188);
        part_ends(0);
    }
    turned(e, a, 8188);
    from = mmio_n;
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(writes_in_order((int)from, end, ARRAY_SIZE(end)) > 0 && writes_to(from, 0x428) == 1 &&
          !e->zls_raised && global_limit == 8188U && REG(0x624) == 8188U &&
          !(REG(REG_DMS_CTRL) & 1U));
    event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(ended_well(e, a) && e->partials == parts && !e->wholes && !e->te_steps);
    from = mmio_n;
    CHECK(works(e, &f) && !writes_to(from, 0x624) && !writes_to(from, 0x628));
    CHECK(!poulsback_engine_sleep_prepare(dev) && !poulsback_engine_sleep_suspend(dev) && e->off);
    CHECK(!psb_sgx_power(dev, false) && !psb_sgx_power(dev, true));
    CHECK(!poulsback_engine_sleep_resume(dev, 0) && global_limit == 8188U);
    poulsback_engine_sleep_complete(dev);
    CHECK(works(e, &f));
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* With the limit up: the raise comes first, as no part follows it; then the global list's limit goes
 * back to the raised one, and both to their base at the end of a scene that is drawn whole. */
static void test_core_turned_raised(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    const u32 down[][2] = {{0x428, 1}, {0x624, 8188}, {0x628, 0x10000U | 8188U}, {0x684, 1}};
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    turned(e, a, 8188);
    turned_part(e, a, 8188, EV_OOM_GBL, 8188);
    part_ends(8187);
    CHECK(a->split_little);
    REG(REG_DPM_PAGE_STATUS) = 8188U << 16;
    REG(REG_DPM_REQUESTING) = 2;
    event(EV_OOM_MT);
    engine_run_work(NULL);
    CHECK(e->te_steps == 1 && e->globals == 1 && REG(0x624) == 8190U && global_limit == 8189U);
    turned(e, a, 8190);
    from = turned_part(e, a, 8190, EV_OOM_GBL, 8189);
    part_ends(0);
    CHECK(goes_on(from) && e->zls_raised && REG(0x624) == 8190U && global_limit == 8189U);
    turned(e, a, 8190);
    from = mmio_n;
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->spm_whole);
    part_ends(0);
    CHECK(writes_in_order((int)from, down, ARRAY_SIZE(down)) > 0 && !e->zls_raised &&
          global_limit == 8188U);
    CHECK(ended_well(e, a) && e->wholes == 1 && e->partials == 2 && works(e, &f));
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* A loss while the global list's limit is down, by a fault or as the TA never stops again: nothing puts
 * the limit back but the recovery, and the next scene has all of it. */
static void test_core_turned_lost(bool fault)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    unsigned from;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    a = job_parts(&f, false);
    start(e, a);
    CHECK(looks(e, a, 1900) == 19);
    turned(e, a, 8188);
    from = mmio_n;
    err_log[0] = 0;
    if (fault)
        REG(REG_BIF_INT_STAT) = 0x00090004U;
    CHECK(looks(e, a, 5000) == 1 && a->held && a->done->error == -EIO && !writes_to(from, 0x628));
    CHECK(fault || strstr(err_log, "split-snapshot "));
    recovered(e, from, fault ? -EFAULT : -ETIMEDOUT, 0);
    CHECK(global_limit == 8188U && REG(0x624) == 8188U && !e->zls_raised);
    done_both(e);
    a = job_parts(&g, false);
    start(e, a);
    turned(e, a, 8188);
    turned_part(e, a, 8188, EV_OOM_GBL, 8188);
    part_ends(0);
    play();
    CHECK(ended_well(e, a) && works(e, &g));
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

/* The load of the list that takes a limit does not end well: the one that brings the global list's limit
 * down, the one at the second stop, or the one after the TA's end. STUCK, it never ends: a HOLD; else a
 * fault is found while it is waited for: a loss with recovery. After either no TA goes on, none is
 * ended, and no raster starts. */
enum turn_load { LOAD_DOWN, LOAD_BACK, LOAD_END, LOADS };
static void test_core_turn_load(enum turn_load load, bool stuck)
{
    struct poulsback_engine *e = boot();
    unsigned from, writes = lost_writes;
    struct file_parts f, g;
    struct poulsback_job *a;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    a = job_parts(&f, false);
    start(e, a);
    if (load != LOAD_DOWN)
        turned(e, a, 8188);
    REG(REG_DPM_PAGE_STATUS) = 8188U << 16;
    REG(REG_DPM_REQUESTING) = 2;
    list_stuck = stuck;
    lost_load = !stuck;
    from = mmio_n;
    event(load == LOAD_END ? EV_TA_FINISHED : EV_OOM_MT);
    engine_run_work(e->wq);
    CHECK(!lost_load && a->held && a->done->error == -EIO && lost_writes == writes &&
          writes_to(from, 0x628) == 1 && writes_to(from, 0x684) == 1 && !writes_to(from, 0x69c) &&
          !writes_to(from, 0x24c) && !writes_to(from, 0x428));
    list_stuck = false;
    if (stuck) {
        CHECK(e->state == ENGINE_WEDGED && e->error == -ETIMEDOUT);
        done_both(e);
    } else {
        recovered(e, from, -EFAULT, 0);
        CHECK(global_limit == 8188U && REG(0x624) == 8188U && !e->zls_raised);
        done_both(e);
        CHECK(works(e, &g));
    }
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

static void test_core_turns(void)
{
    test_core_turned();
    test_core_turned_end(0);
    test_core_turned_end(1);
    test_core_turned_raised();
    test_core_turned_lost(false);
    test_core_turned_lost(true);
    for (enum turn_load load = 0; load < LOADS; load++) {
        test_core_turn_load(load, false);
        test_core_turn_load(load, true);
    }
}

/* A scene that does not get on ends in a recovery: with the limit up, after a second part that gave
 * too little back; after too many parts that left more than half of the pages in use; or, as its command
 * stream links back into itself, after more parts than any scene has. */
static void test_core_stands(u32 left, unsigned most)
{
    const bool endless = most > ENGINE_SPM_PARTS_MAX;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    unsigned from = 0, parts = 0;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    err_log[0] = 0;
    a = job_parts(&f, false);
    start(e, a);
    while (e->state == ENGINE_READY && parts < 2000) {
        mmio_n = 0;
        if (most == 2 && parts == 1) {
            event(EV_OOM_MT);
            engine_run_work(NULL);
        }
        from = part_begins(e, a, 8188);
        parts++;
        REG(REG_DPM_PAGE_STATUS) = left << 16;
        event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        CHECK(engine_run_work(e->wq) == 1);
    }
    CHECK(parts == most && a->held && a->done->error == -EIO &&
          strstr(err_log, endless ? "goes on after 1024 partial renders: lost"
                                  : "more than 32752 KiB of parameter memory: lost"));
    recovered(e, from, endless ? -ETIMEDOUT : -ENOSPC, 0);
    done_both(e);
    CHECK(works(e, &g));
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

/* A fault in a render of a split scene, before its end or while it settles, memory that ran out for good
 * while the TA is stopped, and an out of memory of either unit after the TA's end: each is a loss with
 * its cause, and never a HOLD. */
enum part_loss {
    PART_FAULT,
    PART_FAULT_SETTLING,
    PART_WHOLE_FAULT,
    PART_FLUSH_FAULT, /* after the whole scene's render */
    PART_LAST_FAULT,  /* in the job's own raster, after a part */
    PART_ZLS,
    PART_MEMORY,
    PART_MEMORY_GLOBAL,
    PART_LOSSES
};
static void test_core_part_lost(enum part_loss loss)
{
    const bool memory = loss == PART_MEMORY || loss == PART_MEMORY_GLOBAL;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    unsigned from;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    a = job_parts(&f, false);
    start(e, a);
    from = mmio_n;
    if (loss == PART_ZLS) {
        REG(REG_DPM_PAGE_STATUS) = 8188U << 16;
        REG(REG_DPM_REQUESTING) = 1;
        event(EV_OOM_MT);
        engine_run_work(NULL);
        CHECK(e->spm == SPM_ABORTING);
        event(EV_OOM_ZLS);
    } else {
        from = part_begins(e, a, 8188);
        if (loss == PART_WHOLE_FAULT || loss == PART_FLUSH_FAULT) {
            part_ends(8187);
            event(EV_OOM_MT);
            engine_run_work(NULL);
            CHECK(e->zls_raised);
            event(EV_TA_FINISHED);
            engine_run_work(NULL);
        }
        if (loss == PART_LAST_FAULT) {
            part_ends(0);
            event(EV_TA_FINISHED);
            engine_run_work(NULL);
        }
        CHECK(e->spm == (loss == PART_LAST_FAULT ? SPM_NONE : SPM_RENDER) &&
              e->spm_whole == (loss == PART_WHOLE_FAULT || loss == PART_FLUSH_FAULT));
        flush_faults = loss == PART_FLUSH_FAULT;
        err_log[0] = 0;
        if (loss == PART_FAULT_SETTLING) {
            late_fault = true;
            busy_reads = 5;
        } else if (!flush_faults && !memory) {
            REG(REG_BIF_INT_STAT) = 0x00090004U;
        }
        event(loss == PART_MEMORY          ? EV_OOM_MT
              : loss == PART_MEMORY_GLOBAL ? EV_OOM_GBL
                                           : EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
        CHECK(!memory || strstr(err_log, "of a split scene ran out of memory after its end: lost"));
        if (flush_faults)
            CHECK(!a->held && engine_run_work(e->wq) == 1);
        late_fault = flush_faults = false;
    }
    CHECK(a->held && a->done->error == -EIO && e->faults == (loss != PART_ZLS && !memory));
    recovered(e, from, loss == PART_ZLS ? -ENOSPC : memory ? -EPROTO : -EFAULT, 0);
    done_both(e);
    CHECK(works(e, &g));
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

/* The TA's end during a part's render, or an event of that render that comes twice, is a HOLD, although
 * the recovery is on. */
static void test_core_part_held(u32 bits)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    part_begins(e, a, 8188);
    if (bits == EV_PIXELBE_END)
        event(bits);
    CHECK(gpu_recovery && e->state == ENGINE_READY && e->spm == SPM_RENDER);
    event(bits);
    CHECK(e->state == ENGINE_WEDGED && e->error == -EPROTO && a->held && !e->recoveries);
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* The limit that does not come back after a scene's end is a HOLD: LOST, as a fault's loss comes during
 * the flush before it, after which nothing more is written; else as the list never loads. */
static void test_core_lower_lost(bool lost)
{
    struct poulsback_engine *e;
    struct poulsback_job *a;
    struct file_parts f;
    unsigned writes;

    gpu_recovery = false;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    part_begins(e, a, 8188);
    part_ends(8187);
    event(EV_OOM_MT);
    engine_run_work(NULL);
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    CHECK(e->zls_raised && e->spm_whole);
    list_stuck = !lost;
    if (lost) {
        tpc_flush_reads = 1;
        lost_flush = true;
    }
    writes = lost_writes;
    event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    engine_run_work(NULL);
    CHECK(!lost_flush && a->held && e->state == ENGINE_WEDGED && lost_writes == writes &&
          e->error == (lost ? -EFAULT : -ETIMEDOUT) && e->zls_raised);
    list_stuck = false;
    gpu_recovery = true;
    done_both(e);
    close_file(&f);
    reboot(NULL);
}

/* The end of a job waits a little for a raster that works on after its events, and while it does
 * the next raster is raster_work's to start. A fault after that finds the job ended: the next one is
 * lost for it. */
static void test_core_raster_busy(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *next;
    struct file_parts f;
    unsigned from;
    u32 later;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    err_log[0] = 0;
    busy_reads = 3;
    routed_busy = 0;
    rastering = false;
    CHECK(works(e, &f) && !busy_reads && !routed_busy && !strstr(err_log, "works on"));
    busy_reads = 1000;
    /* the end's 101 looks, and the start's one */
    CHECK(works(e, &f) && busy_reads <= 1000 - 101 && busy_reads >= 1000 - 102 &&
          strstr(err_log, "works on after its end") &&
          strstr(show(e), "\nraster_late count 2 max_us 100\n"));
    busy_reads = 1;
    later = e->rasters_later[ENGINE_RASTER_BUSY];
    next = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->start_raster == next &&
          e->rasters_later[ENGINE_RASTER_BUSY] == later + 1 && engine_run_work(NULL) == 1 &&
          e->raster_job == next);
    event(EV_PIXELBE_END);
    CHECK(ended_well(e, next));
    REG(REG_BIF_INT_STAT) = 0x00090004U;
    next = job3d(&f, 1);
    start(e, next);
    from = mmio_n;
    play();
    CHECK(next->held && next->done->error == -EIO && e->faults == 1);
    recovered(e, from, -EFAULT, 0);
    CHECK(engine_sched_done(&e->sched) == 1);
    close_file(&f);
    reboot(NULL);
}

/* The TA's end, then the raster's, raised no interrupt: the job's timeout serves each, 2 s after the
 * last one. None of the time before the job is in the engine counts. */
static void test_core_missed(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    start(e, a);
    err_log[0] = 0;
    use_ta_kicked = 0;
    REG(REG_EVENT_STATUS) |= EV_TA_FINISHED;
    a->waking = true;
    CHECK(looks(e, a, 5000) == 50);
    a->waking = false;
    CHECK(looks(e, a, 1900) == 19 && !e->irqs_missed && !err_log[0]);
    CHECK(looks(e, a, 100) == 1 && e->state == ENGINE_READY &&
          e->sched.pending_list.next == &a->base.list && e->irqs_missed == 1);
    CHECK(strstr(err_log, "event 00002000 raised no interrupt"));
    engine_run_work(NULL);
    CHECK(e->raster_job == a);
    REG(REG_EVENT_STATUS) |= EV_DONE;
    CHECK(looks(e, a, 1900) == 19 && e->irqs_missed == 1);
    CHECK(looks(e, a, 100) == 1 && e->state == ENGINE_READY && e->irqs_missed == 2 &&
          ended_well(e, a));
    CHECK(strstr(show(e), "\nfaults 0 irqs_missed 2\n"));
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The part with the most events: the limit goes up between two out of memory, that of the global list
 * down before a third, and the raster's end and its pages come apart. None raises an interrupt. */
static void test_core_missed_part(void)
{
    static const u32 events[] = {EV_OOM_MT,       EV_OOM_MT,      EV_OOM_GBL,
                                 EV_TA_TERMINATE, EV_PIXELBE_END, EV_DPM_3D_MEM_FREE};
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    a = job_parts(&f, false);
    start(e, a);
    part_begins(e, a, 8188);
    part_ends(8187);
    REG(REG_DPM_REQUESTING) = 2;
    for (unsigned i = 0; i < ARRAY_SIZE(events); i++) {
        REG(REG_EVENT_STATUS) |= events[i];
        CHECK(looks(e, a, 2000) == 20 && e->state == ENGINE_READY && e->irqs_missed == i + 1);
        REG(REG_DPM_PAGE_STATUS) = i < 4 ? 8190U << 16 : 0;
        engine_run_work(NULL);
    }
    CHECK(e->te_steps == 1 && e->globals == 1 && e->partials == 2 && e->ta_job == a &&
          !a->irqs_missed);
    REG(REG_DPM_PAGE_STATUS) = 0;
    event(EV_TA_FINISHED);
    engine_run_work(NULL);
    part_ends(0);
    CHECK(ended_well(e, a) && e->wholes == 1);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The oldest job's timer during a drain: one more event of the job stands each time its 2 s are over. */
static u64 late_at;
static void late_events(void)
{
    if (engine_clock_ns < late_at)
        return;
    late_at += ENGINE_FAULT_LOOK_MS * NSEC_PER_MSEC;
    use_ta_kicked = 0;
    REG(REG_EVENT_STATUS) |= engine->ta_job                                ? EV_TA_FINISHED
                             : engine->raster_job->events & EV_PIXELBE_END ? EV_DPM_3D_MEM_FREE
                                                                           : EV_PIXELBE_END;
    CHECK(engine_sched_timeout(&engine->sched));
    engine_run_work(NULL);
    drain_callbacks(&engine->sched);
    if (!engine->ta_job && !engine->raster_job)
        engine_sleep_hook = NULL;
}

/* No interrupt comes at all. A sleep waits for a job whose three events its timeouts serve, 6 s in
 * all; a job that asks for more than ENGINE_IRQS_MISSED_MAX is lost. */
static void test_core_no_interrupts(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f, g;
    unsigned from, i;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    open_file(e, &g);
    a = job3d(&f, 1);
    start(e, a);
    from = engine_clock_ns / NSEC_PER_MSEC;
    late_at = engine_clock_ns + ENGINE_FAULT_LOOK_MS * NSEC_PER_MSEC;
    engine_sleep_hook = late_events;
    e->sched.resumed = 0;
    CHECK(!poulsback_engine_sleep_prepare(dev) && e->state == ENGINE_READY && !e->held &&
          e->irqs_missed == 3 && !engine_sleep_hook && e->sched.resumed == ENGINE_FAULT_LOOK_MS);
    from = engine_clock_ns / NSEC_PER_MSEC - from;
    CHECK(from >= 6000 && from < 6500);
    poulsback_engine_sleep_complete(dev);
    a = job3d(&f, 1);
    start(e, a);
    from = mmio_n;
    for (i = 0; i <= ENGINE_IRQS_MISSED_MAX; i++) {
        CHECK(e->state == ENGINE_READY && !a->held);
        REG(REG_EVENT_STATUS) |= EV_PIXELBE_END; /* no raster runs */
        CHECK(looks(e, a, 2000) == 20);
    }
    CHECK(a->held && e->irqs_missed == 3 + ENGINE_IRQS_MISSED_MAX);
    recovered(e, from, -ETIMEDOUT, 0);
    done_both(e);
    CHECK(works(e, &g));
    close_file(&f);
    close_file(&g);
    reboot(NULL);
}

static void test_core_sleep(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, writes;
    struct poulsback_engine *e = boot();
    struct file_parts f;

    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    CHECK(works(e, &f));
    /* a task in the last pipe's slots keeps the power on */
    REG(0xb84) = 0xaaaaaaabU;
    CHECK(!poulsback_engine_sleep_prepare(dev) && poulsback_engine_sleep_suspend(dev) == -EBUSY &&
          !e->off);
    poulsback_engine_sleep_complete(dev);
    REG(0xb84) = USE_DM_SLOTS_IDLE;
    /* and so does any unit's clock, here the USE's, with nothing written */
    clocks_on = 0x800U;
    CHECK(!poulsback_engine_sleep_prepare(dev));
    writes = mmio_writes;
    CHECK(poulsback_engine_sleep_suspend(dev) == -EBUSY && !e->off && mmio_writes == writes);
    poulsback_engine_sleep_complete(dev);
    clocks_on = 0;
    CHECK(!poulsback_engine_sleep_prepare(dev) && !poulsback_engine_sleep_suspend(dev) && e->off);
    memset(page_address(e->dpm[1][0]), 0, PAGE_SIZE);
    CHECK(!psb_sgx_power(dev, false) && !psb_sgx_power(dev, true));
    CHECK(!poulsback_engine_sleep_resume(dev, 0) && !e->off && table_links(e));
    poulsback_engine_sleep_complete(dev);
    CHECK(works(e, &f) && e->mk.ready == mk);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The timer's first look after a wake comes as early as any; a loss while the core is off reads none
 * of its registers. */
static void test_core_off(void)
{
    struct poulsback_engine *e;
    struct poulsback_job *a;
    struct file_parts f;

    engine_sgx_island = true;
    gpu_idle_off_ms = 1000;
    e = boot();
    CHECK(e != NULL);
    if (!e)
        return;
    open_file(e, &f);
    CHECK(works(e, &f) && engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off);
    /* a look at a job that waits for the wake reads nothing, whatever a dead bus would answer */
    a = job3d(&f, 1);
    CHECK(!e->mk.ready);
    REG(REG_EVENT_STATUS) = ~0U;
    a->waking = true;
    mmio_n = 0;
    list_add(&a->base.list, &e->sched.pending_list); /* as while run_job waits */
    CHECK(engine_sched_timeout(&e->sched) == &a->base);
    CHECK(e->sched.pending_list.next == &a->base.list);
    list_del(&a->base.list);
    CHECK(!mmio_n && !e->irqs_missed && e->off && e->state == ENGINE_READY && !a->held);
    a->waking = false;
    REG(REG_EVENT_STATUS) = 0;
    e->sched.resumed = 0;
    CHECK(engine_sched_run(&e->sched) == 1);
    engine_run_work(NULL);
    play();
    CHECK(ended_well(e, a) && e->mk.ready == mk);
    CHECK(works(e, &f) && !e->off && e->sched.resumed == ENGINE_FAULT_LOOK_MS);
    CHECK(engine_fire(&e->qos_relax) && engine_fire(&e->power_work) && e->off);
    mmio_n = 0;
    engine_wedge(e, -EIO);
    CHECK(e->state == ENGINE_WEDGED && !mmio_n && strstr(hang(), " off 1\n"));
    engine_sgx_island = false;
    gpu_idle_off_ms = -1;
    close_file(&f);
    reboot(NULL);
    model_off = false;
}

/* Scenes and raster-only jobs that the microkernel counts, one behind the other and by two files;
 * then a scene whose software event raises no interrupt. */
static void test_core_counted(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    const struct poulsback_mk_scratch_page *scratch;
    struct poulsback_job *a;
    struct file_parts f, g;

    CHECK(e && e->mk.ready);
    if (!e)
        return;
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    open_file(e, &g);
    for (u32 i = 0; i < 3; i++) {
        CHECK(works(e, i == 1 ? &g : &f) && scratch->ta3d_jobs == i + 1 &&
              scratch->r3d_done_seq == 2 * i + 1);
        a = job_ro(i == 1 ? &g : &f);
        CHECK(engine_sched_run(&e->sched) == 1);
        engine_run_work(NULL);
        CHECK(e->raster_job == a && scratch->r3d_events == POULSBACK_MK_R3D_FREE);
        event(EV_PIXELBE_END);
        CHECK(ended_well(e, a) && scratch->r3d_done_seq == 2 * i + 2 && !scratch->r3d_events);
    }
    CHECK(e->links_made == 3); /* at each turn: these registers do not follow a list */
    /* The microkernel's event raised no interrupt. The next look at the job, long before its 2 s are
     * over, ends it, and acknowledges the event: standing, it would hold back every later one and
     * refuse sleep. */
    a = job3d(&f, 1);
    start(e, a);
    mk_mock_r3d_quiet = true;
    play();
    mk_mock_r3d_quiet = false;
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    /* not in the raster's slot before its end is taken */
    CHECK(e->ta_job == a && !e->raster_job && !dma_fence_is_signaled(a->done));
    CHECK(looks(e, a, ENGINE_FAULT_LOOK_MS) == 1 && e->state == ENGINE_READY);
    CHECK(!(REG(REG_EVENT_STATUS) & EV_SW_EVENT) && e->irqs_missed == 1 && ended_well(e, a) &&
          works(e, &g));
    close_file(&f);
    close_file(&g);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The interrupt a look has overtaken: its handler gets the lock while the look sleeps. */
static void handler_comes(void)
{
    engine_sleep_hook = NULL;
    CHECK(engine_interrupt(EV_SW_EVENT, REG(REG_EVENT_STATUS2)));
}

/* A look that finds the microkernel's event before the event's handler leaves it to the handler: no
 * missed interrupt, no message. */
static void test_core_look_before_handler(void)
{
    unsigned pages = mock_pages_live, heap = heap_live;
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    u32 irqs;

    CHECK(e && e->mk.ready);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    start(e, a);
    mk_mock_r3d_quiet = true;
    play();
    mk_mock_r3d_quiet = false;
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    irqs = e->irqs;
    err_log[0] = 0;
    engine_sleep_hook = handler_comes;
    CHECK(looks(e, a, ENGINE_FAULT_LOOK_MS) == 1 && !engine_sleep_hook);
    CHECK(e->irqs == irqs + 1 && !e->irqs_missed && !err_log[0]);
    CHECK(!(REG(REG_EVENT_STATUS) & EV_SW_EVENT) && ended_well(e, a) && works(e, &f));
    engine_sleep_hook = NULL;
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* A look serves the microkernel's event and the host starts the next raster under the lock. The look
 * that ends a raster starts none, as one 3D job runs at a time: run_job does, at once, or raster_work
 * while a USE task runs. A look that finds the event while a raster's program still has steps to go
 * only acknowledges it. */
static void test_core_look_and_start(void)
{
    unsigned pages = mock_pages_live, heap = heap_live, from;
    struct poulsback_engine *e = boot();
    const struct poulsback_mk_scratch_page *scratch;
    struct poulsback_job *a, *b;
    struct file_parts f;

    CHECK(e && e->mk.ready);
    if (!e)
        return;
    scratch = page_address(e->mk.pages[6]);
    open_file(e, &f);
    a = job_ro(&f);
    CHECK(engine_sched_run(&e->sched) == 1 && e->raster_job == a && e->rasters_now == 1 &&
          !engine_queued(NULL) && scratch->r3d_events == POULSBACK_MK_R3D_FREE);
    b = job_ro(&f);
    for (u32 i = 0; i < 2; i++) {
        mk_mock_r3d_quiet = true;
        event(EV_PIXELBE_END);
        mk_mock_r3d_quiet = false;
        REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
        CHECK(!engine_sched_run(&e->sched) && e->raster_job == a);
        from = mmio_n;
        CHECK(looks(e, a, ENGINE_FAULT_LOOK_MS) == 1 && e->irqs_missed == i + 1 &&
              !(REG(REG_EVENT_STATUS) & EV_SW_EVENT) && !e->raster_job && !e->start_raster &&
              !engine_queued(NULL) && !writes_to(from, 0x428) && !scratch->r3d_events);
        CHECK(ended_well(e, a));
        if (!i) {
            usse_busy_reads = 2;
            CHECK(engine_sched_run(&e->sched) == 1 && e->start_raster == b && !usse_busy_reads &&
                  e->rasters_later[ENGINE_RASTER_MK] == 1 && !scratch->r3d_events);
            CHECK(engine_run_work(NULL) == 1 && e->raster_job == b &&
                  scratch->r3d_events == POULSBACK_MK_R3D_FREE && writes_to(from, 0x428) == 1);
            a = b;
            b = job_ro(&f);
        }
    }
    from = mmio_n;
    caches_late = true;
    REG(0x138) = 0;
    CHECK(engine_sched_run(&e->sched) == 1 && e->raster_job == b && e->raster_next &&
          e->rasters_now == 2 && e->rasters_rest == 1);
    REG(REG_EVENT_STATUS) |= EV_SW_EVENT;
    CHECK(looks(e, b, ENGINE_FAULT_LOOK_MS) == 1 && e->irqs_missed == 3 &&
          !(REG(REG_EVENT_STATUS) & EV_SW_EVENT) && e->raster_job == b && e->raster_next &&
          !dma_fence_is_signaled(b->done) && !writes_to(from, 0x428) &&
          scratch->r3d_events == POULSBACK_MK_R3D_FREE);
    caches_late = false;
    REG(0x138) |= 0x4aU;
    CHECK(engine_run_work(NULL) == 1 && !e->raster_next && writes_to(from, 0x428) == 1 &&
          writes_to(from, 0xad4) == 1);
    event(EV_PIXELBE_END);
    CHECK(!b->irqs_missed && ended_well(e, b) && e->state == ENGINE_READY);
    close_file(&f);
    gem_rcu_grace();
    unload_clean(pages, heap);
}

/* The microkernel started the raster and the job stays in the TA's slot: an out-of-memory event that
 * comes late takes nothing from it, and a fault names it as rasterising. No program for a board
 * forces that event at that moment: this test alone shows both. */
static void test_core_handed_off(void)
{
    struct poulsback_engine *e = boot();
    struct poulsback_job *a;
    struct file_parts f;
    unsigned from;

    CHECK(e && e->mk.ready);
    if (!e)
        return;
    open_file(e, &f);
    a = job3d(&f, 1);
    start(e, a);
    event(EV_TA_FINISHED);
    CHECK(e->ta_job == a && poulsback_mk_ta_handed_off(&e->mk));
    CHECK(engine_interrupt(EV_OOM_GBL, 0));
    CHECK(e->state == ENGINE_READY && !a->ta_oom && e->mk.ta3d_active && !e->held);
    event(EV_PIXELBE_END | EV_DPM_3D_MEM_FREE);
    CHECK(ended_well(e, a));
    a = job3d(&f, 1);
    start(e, a);
    event(EV_TA_FINISHED);
    from = mmio_n;
    err_log[0] = 0;
    REG(REG_BIF_INT_STAT) = 0x00090004U;
    REG(REG_BIF_FAULT) = 0x4803f080U;
    CHECK(engine_sched_timeout(&e->sched) == &a->base);
    CHECK(a->held && strstr(err_log, "3D job in its raster pass, slot 0") &&
          !strstr(err_log, "in its TA pass") && strstr(hang(), "\njob raster serial "));
    recovered(e, from, -EFAULT, 2);
    CHECK(engine_sched_done(&e->sched) == 1);
    close_file(&f);
    reboot(NULL);
}

/* The microkernel drives the jobs: the host's part of a job's end is the same. */
static void test_core_microkernel(void)
{
    mk_kick_hook = mk_mock_kick;
    mk = true;
    for (enum loss loss = 0; loss < LOSSES; loss++)
        test_core_loss(loss);
    test_core_raster_busy();
    test_core_counted();
    test_core_look_before_handler();
    test_core_look_and_start();
    test_core_handed_off();
    test_core_parts(false);
    test_core_parts(true);
    test_core_raise();
    test_core_turns();
    for (enum part_loss loss = 0; loss < PART_LOSSES; loss++)
        test_core_part_lost(loss);
    test_core_stands(8188, 2);
    test_core_stands(ENGINE_DPM_PAGES / 2U + 1U, 33);
    test_core_stands(ENGINE_DPM_PAGES / 2U, 1025);
    test_core_part_held(EV_TA_FINISHED);
    test_core_part_held(EV_PIXELBE_END);
    test_core_lower_lost(false);
    test_core_lower_lost(true);
    test_core_missed_part();
    test_core_interrupted();
    test_core_sleep();
    test_core_off();
    CHECK(mk);
    mk = false;
    mk_kick_hook = NULL;
}

int main(void)
{
    chip_ops.gpu = &poulsback_sgx545;
    model_core = sgx545_events;
    model_read = interrupt_first;
    mmio_log_hook = only_known;
    engine_sgx_power_hook = sgx_power;
    reset_model = gpu_recovery = true;
    test_core_jobs();
    test_core_interrupted();
    for (enum loss loss = 0; loss < LOSSES; loss++)
        test_core_loss(loss);
    test_core_parts(false);
    test_core_parts(true);
    test_core_raise();
    test_core_turns();
    clear_tells = true;
    test_core_parts(false);
    test_core_raise();
    clear_tells = false;
    test_core_stands(8188, 2);
    test_core_stands(ENGINE_DPM_PAGES / 2U + 1U, 33);
    test_core_stands(ENGINE_DPM_PAGES / 2U, 1025);
    for (enum part_loss loss = 0; loss < PART_LOSSES; loss++)
        test_core_part_lost(loss);
    test_core_part_held(EV_TA_FINISHED);
    test_core_part_held(EV_PIXELBE_END);
    test_core_lower_lost(false);
    test_core_lower_lost(true);
    test_core_raster_busy();
    test_core_missed();
    test_core_missed_part();
    test_core_no_interrupts();
    test_core_sleep();
    test_core_microkernel();
    test_core_off();
    only_known();
    printf("engine-sgx545: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
