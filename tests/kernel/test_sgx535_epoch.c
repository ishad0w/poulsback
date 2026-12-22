// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX source epoch and the engine IRQ route on CPU stand-ins (epoch-mocks): bind and
 * close, the external writer boundary per task, the executor's once-per-boot claim,
 * losses that close admission, PM and quiesce refusals while claimed, and the IRQ
 * executor's binding, routing and fault capture. Every call leaves both locks free. */
#include <stdio.h>

#include "../../kernel/source/sgx535_source_epoch.c"
#include "../../kernel/integration/sgx535_engine_irq.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "epoch check %u line %d: %s\n", checks, __LINE__, #x);                 \
        }                                                                                          \
    } while (0)

/* The last diagnostic record: its kind, epoch, claim, error and reason. */
static struct {
    unsigned calls;
    u32 kind, state, reason;
    u64 epoch;
    s32 error;
} diag;
void sgx535_diag_record(u32 kind, u64 id, u64 epoch_, u64 serial, u32 state, s32 error, u32 reason,
                        u64 bytes)
{
    (void)id, (void)serial, (void)bytes;
    diag.calls++;
    diag.kind = kind;
    diag.epoch = epoch_;
    diag.state = state;
    diag.error = error;
    diag.reason = reason;
}

static struct drm_device dev, other;

/* A boot: nothing bound, epoch 1, no loss, no external writer. */
static void boot(void)
{
    bound = external_device = NULL;
    external_task = NULL;
    epoch = 1;
    lost = 0;
    closed = claimed = false;
    current = &mock_tasks[0];
    dev.refs = other.refs = 0;
    mock_warnings = 0;
    diag.calls = 0;
}
static struct sgx535_epoch_snapshot snap(void)
{
    struct sgx535_epoch_snapshot s = {0};
    sgx535_epoch_snapshot(&s);
    return s;
}
static bool locks_free(void)
{
    return !admission.held && !source_lock.held && !engine_irq_lock.held;
}

static void test_bind_and_close(void)
{
    struct sgx535_epoch_snapshot s;
    boot();
    sgx535_epoch_snapshot(NULL);
    s = snap();
    CHECK(s.epoch == 1 && !s.loss && !s.bound && !s.claimed);
    CHECK(sgx535_epoch_bind(NULL) == -EINVAL);
    CHECK(sgx535_epoch_bind(&dev) == 0 && dev.refs == 1);
    CHECK(diag.calls == 1 && diag.kind == SGX535_DIAG_EPOCH && !diag.error && diag.epoch == 1);
    CHECK(sgx535_epoch_bind(&other) == -EBUSY && other.refs == 0 && diag.error == -EBUSY);
    s = snap();
    CHECK(s.bound && s.epoch == 1 && locks_free());
    /* A device the epoch never bound has nothing to close. */
    CHECK(sgx535_epoch_close(NULL) == 0 && sgx535_epoch_close(&other) == 0);
    CHECK(snap().bound && snap().epoch == 1);
    CHECK(!sgx535_epoch_busy(&dev));
    /* Removal: the loss (epoch 2), then the unbind (epoch 3) and the reference back. */
    CHECK(sgx535_epoch_close(&dev) == 0 && dev.refs == 0 && !mock_warnings);
    s = snap();
    CHECK(!s.bound && s.loss == SGX535_EPOCH_REMOVE && s.epoch == 3 && locks_free());
    CHECK(diag.reason == SGX535_EPOCH_REMOVE && diag.epoch == 3 && !diag.error);
    /* The source stays closed for the boot. */
    CHECK(sgx535_epoch_bind(&dev) == 0 && sgx535_epoch_executor_claim(&dev) == -EBUSY);
    CHECK(diag.kind == SGX535_DIAG_LEASE && diag.error == -EBUSY);
}

static void test_pci_rediscovery(void)
{
    struct pci_bus bus = {0, 0}, other_bus = {0, 1}, other_domain = {1, 0};
    struct pci_dev old = {.bus = &bus, .devfn = 0x10};
    struct pci_dev rediscovered = {.bus = &bus, .devfn = 0x10};
    struct pci_dev different = {.bus = &other_bus, .devfn = 0x10};

    boot();
    dev.dev = &old.dev;
    CHECK(!sgx535_epoch_pci_bound(&rediscovered));
    CHECK(!sgx535_epoch_bind(&dev));
    sgx535_epoch_lost(&dev, SGX535_EPOCH_PM); /* display-only HOLD */
    CHECK(sgx535_epoch_pci_bound(&rediscovered) && dev.refs == 1);
    CHECK(!sgx535_epoch_pci_bound(&different));
    different.bus = &other_domain;
    CHECK(!sgx535_epoch_pci_bound(&different));
    different.bus = &bus;
    different.devfn++;
    CHECK(!sgx535_epoch_pci_bound(&different));
    CHECK(!sgx535_epoch_close(&dev) && !dev.refs);
    CHECK(!sgx535_epoch_pci_bound(&rediscovered)); /* clean unbind, loss retained */
    CHECK(locks_free());
}

static void test_unbind_refusals(void)
{
    boot();
    CHECK(epoch_unbind(NULL) == -EINVAL);
    CHECK(sgx535_epoch_bind(&dev) == 0);
    CHECK(epoch_unbind(&other) == -ENODEV && snap().bound);
    CHECK(sgx535_epoch_executor_claim(&dev) == 0);
    CHECK(epoch_unbind(&dev) == -EBUSY && snap().bound && dev.refs == 1 && locks_free());
}

static void test_external_writer(void)
{
    boot();
    CHECK(sgx535_epoch_external_begin(NULL) == -EINVAL);
    CHECK(!sgx535_epoch_external_active(NULL));
    /* Before the bind, ordinary initialization may write. */
    CHECK(sgx535_epoch_external_begin(&dev) == 0 && admission.held && !source_lock.held);
    CHECK(sgx535_epoch_external_active(&dev) && !sgx535_epoch_external_active(&other));
    /* The same task again is a deadlock it is told about, not one it enters. */
    CHECK(sgx535_epoch_external_begin(&dev) == -EDEADLK && admission.held);
    CHECK(sgx535_epoch_external_end(&other) == -EPERM && admission.held);
    current = &mock_tasks[1];
    CHECK(!sgx535_epoch_external_active(&dev) && sgx535_epoch_external_end(&dev) == -EPERM);
    current = &mock_tasks[0];
    CHECK(sgx535_epoch_external_end(&dev) == 0 && locks_free());
    CHECK(!sgx535_epoch_external_active(&dev) && sgx535_epoch_external_end(&dev) == -EPERM);
    /* Bound to one device, the other device's writer is refused and holds nothing. */
    CHECK(sgx535_epoch_bind(&dev) == 0);
    CHECK(sgx535_epoch_external_begin(&other) == -ENODEV && locks_free());
    CHECK(!sgx535_epoch_external_active(&other));
    CHECK(sgx535_epoch_external_begin(&dev) == 0 && sgx535_epoch_external_end(&dev) == 0);
}

static void test_claim_pm_and_quiesce(void)
{
    struct sgx535_epoch_snapshot s;
    boot();
    CHECK(sgx535_epoch_executor_claim(NULL) == -EINVAL);
    CHECK(sgx535_epoch_executor_claim(&dev) == -ENODEV);
    CHECK(sgx535_epoch_bind(&dev) == 0);
    CHECK(sgx535_epoch_executor_claim(&dev) == 0 && snap().claimed);
    CHECK(diag.kind == SGX535_DIAG_LEASE && diag.state == 1 && !diag.error);
    CHECK(sgx535_epoch_executor_claim(&dev) == -EBUSY && locks_free());
    /* Claimed: quiesce records its loss but is refused. */
    CHECK(sgx535_epoch_quiesce(NULL, SGX535_EPOCH_RESET) == -EINVAL);
    CHECK(sgx535_epoch_quiesce(&dev, 0) == -EINVAL);
    CHECK(sgx535_epoch_quiesce(&dev, SGX535_EPOCH_RESET) == -EBUSY);
    s = snap();
    CHECK(s.loss == SGX535_EPOCH_RESET && s.epoch == 2 && s.claimed && locks_free());
    /* A reset does not close the source: a removal does, and waits for the claim. */
    CHECK(!closed && sgx535_epoch_busy(&dev));
    CHECK(sgx535_epoch_close(&dev) == -EBUSY && closed && snap().bound && dev.refs == 1);
    sgx535_epoch_executor_release(&other);
    CHECK(snap().claimed);
    sgx535_epoch_executor_release(&dev);
    CHECK(!snap().claimed && diag.kind == SGX535_DIAG_LEASE && !diag.state);
    CHECK(sgx535_epoch_close(&dev) == 0 && !snap().bound && dev.refs == 0 && !mock_warnings);
    /* Idle and bound: quiesce passes, a PM loss (a failed system sleep's HOLD)
     * closes the source for the boot. */
    boot();
    CHECK(sgx535_epoch_bind(&dev) == 0 && sgx535_epoch_quiesce(&dev, SGX535_EPOCH_RESET) == 0);
    sgx535_epoch_lost(&dev, SGX535_EPOCH_PM);
    s = snap();
    CHECK(s.loss == (SGX535_EPOCH_RESET | SGX535_EPOCH_PM) && s.epoch == 3 && closed);
    CHECK(diag.reason == SGX535_EPOCH_PM && sgx535_epoch_executor_claim(&dev) == -EBUSY);
}

static void test_losses(void)
{
    boot();
    /* Before the bind nothing is published: a loss loses nothing and closes nothing. */
    sgx535_epoch_lost(&dev, SGX535_EPOCH_PM);
    CHECK(snap().epoch == 1 && !snap().loss && !closed);
    CHECK(diag.error == -ESTALE && diag.reason == SGX535_EPOCH_PM);
    CHECK(sgx535_epoch_bind(&dev) == 0);
    diag.calls = 0;
    sgx535_epoch_lost(NULL, SGX535_EPOCH_FAULT);
    sgx535_epoch_lost(&dev, 0);
    sgx535_epoch_lost(&other, SGX535_EPOCH_FAULT);
    CHECK(diag.calls == 1 && snap().epoch == 1 && !snap().loss);
    sgx535_epoch_lost(&dev, SGX535_EPOCH_FAULT);
    CHECK(snap().epoch == 2 && snap().loss == SGX535_EPOCH_FAULT && !closed);
    /* The epoch stops at its maximum; the loss bits still add. */
    epoch = U64_MAX;
    sgx535_epoch_lost(&dev, SGX535_EPOCH_RESET);
    CHECK(snap().epoch == U64_MAX && snap().loss == (SGX535_EPOCH_FAULT | SGX535_EPOCH_RESET));
    CHECK(sgx535_epoch_close(&dev) == 0 && snap().epoch == U64_MAX && locks_free());
}

/* A store group's guard decides under the lock that a loss
 * commits under, and keeps it for the group: an IRQ FAULT orders wholly before
 * (refused) or after (the group done). Typed stores need the exact epoch and
 * no loss; legacy stores (want 0) also run before the bind, and a teardown's
 * tolerates REMOVE alone. */
static bool store_ok(struct drm_device *d, u64 want, u32 tolerated)
{
    unsigned long flags = 0;
    bool ok = sgx535_epoch_store_begin(d, want, tolerated, &flags);
    if (ok) {
        CHECK(source_lock.held);
        sgx535_epoch_store_end(flags);
    }
    CHECK(locks_free());
    return ok;
}
static void test_store_gate(void)
{
    unsigned long flags;
    boot();
    CHECK(store_ok(&dev, 0, 0) && !store_ok(&dev, 1, 0) && !store_ok(NULL, 0, 0));
    CHECK(sgx535_epoch_bind(&dev) == 0);
    CHECK(store_ok(&dev, 1, 0) && store_ok(&dev, 0, 0));
    CHECK(!store_ok(&other, 0, 0) && !store_ok(&other, 1, 0) && !store_ok(&dev, 2, 0));
    /* The engine's IRQ commits a FAULT between two groups. */
    flags = sgx535_engine_irq_lock();
    sgx535_engine_irq_capture_locked(&dev, 1, 0);
    sgx535_engine_irq_unlock(flags);
    CHECK(snap().epoch == 2 && snap().loss == SGX535_EPOCH_FAULT);
    CHECK(!store_ok(&dev, 1, 0) && !store_ok(&dev, 2, 0) && !store_ok(&dev, 0, 0));
    CHECK(!store_ok(&dev, 0, SGX535_EPOCH_REMOVE));
    CHECK(sgx535_epoch_close(&dev) == 0 && !store_ok(&dev, 0, SGX535_EPOCH_REMOVE));
    /* REMOVE alone: a drained teardown's stores run, a new publication's not. */
    boot();
    CHECK(sgx535_epoch_bind(&dev) == 0);
    (void)sgx535_epoch_quiesce(&dev, SGX535_EPOCH_REMOVE);
    CHECK(store_ok(&dev, 0, SGX535_EPOCH_REMOVE) && !store_ok(&dev, 0, 0));
    CHECK(!store_ok(&dev, snap().epoch, 0) && !store_ok(&other, 0, SGX535_EPOCH_REMOVE));
    CHECK(sgx535_epoch_close(&dev) == 0 && store_ok(&dev, 0, SGX535_EPOCH_REMOVE));
    CHECK(!store_ok(&dev, 0, 0));
}

static struct {
    unsigned calls;
    struct drm_device *dev;
    u32 status1, status2;
} routed;
static void handler(struct drm_device *d, u32 status1, u32 status2)
{
    routed.calls++;
    routed.dev = d;
    routed.status1 = status1;
    routed.status2 = status2;
}

static void test_irq_route(void)
{
    unsigned long flags;
    boot();
    flags = sgx535_engine_irq_lock();
    CHECK(engine_irq_lock.held && flags == 0x200UL);
    CHECK(sgx535_engine_irq_bind_executor_locked(NULL, handler) == -EINVAL);
    CHECK(sgx535_engine_irq_bind_executor_locked(&dev, NULL) == -EINVAL);
    CHECK(!sgx535_engine_irq_route_locked(&dev, 1, 2) && !routed.calls);
    CHECK(sgx535_engine_irq_bind_executor_locked(&dev, handler) == 0);
    CHECK(sgx535_engine_irq_bind_executor_locked(&other, handler) == -EBUSY);
    CHECK(sgx535_engine_irq_route_locked(&dev, 0x11, 0x22));
    CHECK(routed.calls == 1 && routed.dev == &dev && routed.status1 == 0x11 &&
          routed.status2 == 0x22);
    CHECK(!sgx535_engine_irq_route_locked(&other, 1, 1) &&
          !sgx535_engine_irq_route_locked(NULL, 1, 1));
    sgx535_engine_irq_unbind_executor_locked(&other);
    CHECK(sgx535_engine_irq_route_locked(&dev, 0, 0) && routed.calls == 2);
    sgx535_engine_irq_unbind_executor_locked(&dev);
    CHECK(!sgx535_engine_irq_route_locked(&dev, 0, 0) && routed.calls == 2);
    sgx535_engine_irq_unlock(flags);
    CHECK(locks_free());
    /* An unrouted event: the aggregate bit alone is no loss; any other bit is a fault. */
    CHECK(sgx535_epoch_bind(&dev) == 0);
    flags = sgx535_engine_irq_lock();
    sgx535_engine_irq_capture_locked(&dev, 1U << 31, 0);
    CHECK(!snap().loss && snap().epoch == 1);
    sgx535_engine_irq_capture_locked(&dev, (1U << 31) | 1, 0);
    CHECK(snap().loss == SGX535_EPOCH_FAULT && snap().epoch == 2);
    sgx535_engine_irq_capture_locked(&dev, 0, 4);
    CHECK(snap().epoch == 3);
    sgx535_engine_irq_unlock(flags);
    CHECK(locks_free());
}

int main(void)
{
    test_bind_and_close();
    test_pci_rediscovery();
    test_unbind_refusals();
    test_external_writer();
    test_claim_pm_and_quiesce();
    test_losses();
    test_store_gate();
    test_irq_route();
    printf("epoch: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
