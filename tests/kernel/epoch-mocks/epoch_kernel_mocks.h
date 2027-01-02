// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `epoch` host suite's CPU stand-ins for the kernel calls of poulsback_source_epoch.c and
 * poulsback_engine_irq.c. Locks record their holder: taking a held lock or releasing a free one
 * aborts the suite. `current` is the task the test selects. */
#ifndef EPOCH_KERNEL_MOCKS_H
#define EPOCH_KERNEL_MOCKS_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef int32_t s32;
#define U64_MAX UINT64_MAX
#define READ_ONCE(x) (x)

static inline void mock_take(bool *held)
{
    if (*held)
        abort();
    *held = true;
}
static inline void mock_give(bool *held)
{
    if (!*held)
        abort();
    *held = false;
}
typedef struct {
    bool held;
} spinlock_t;
#define DEFINE_SPINLOCK(x) spinlock_t x = {false}
#define spin_lock_irqsave(l, f) ((f) = 0x200UL, mock_take(&(l)->held))
#define spin_unlock_irqrestore(l, f) ((void)(f), mock_give(&(l)->held))
struct mutex {
    bool held;
};
#define DEFINE_MUTEX(x) struct mutex x = {false}
#define mutex_lock(m) mock_take(&(m)->held)
#define mutex_unlock(m) mock_give(&(m)->held)

struct task_struct {
    int id;
};
static struct task_struct mock_tasks[2];
static struct task_struct *current = &mock_tasks[0];

struct pci_bus {
    unsigned int domain, number;
};
struct device {
    int unused;
};
struct pci_dev {
    struct device dev;
    struct pci_bus *bus;
    unsigned int devfn;
};
#define to_pci_dev(p) ((struct pci_dev *)(p))
#define pci_domain_nr(bus) ((bus)->domain)
/* DRM retains its PCI parent as long as the epoch holds the DRM device. */
struct drm_device {
    int refs;
    struct device *dev;
};
static inline void drm_dev_get(struct drm_device *dev)
{
    dev->refs++;
}
static inline void drm_dev_put(struct drm_device *dev)
{
    dev->refs--;
}
static int mock_warnings;
static inline bool mock_warn_on(bool warn)
{
    mock_warnings += warn;
    return warn;
}
#define WARN_ON(x) mock_warn_on(!!(x))
#endif
