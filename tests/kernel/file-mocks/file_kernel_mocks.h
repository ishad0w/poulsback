// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `file` host suite's CPU stand-ins for the kernel calls of poulsback_file.c: a DRM
 * device with its file list, files with a pid, allocation that can fail on request, and
 * tasks found by pid. */
#ifndef FILE_KERNEL_MOCKS_H
#define FILE_KERNEL_MOCKS_H
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef int32_t s32;
typedef uint32_t __u32;
typedef int pid_t;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define GFP_KERNEL 0
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))

static int mock_warnings;
static inline bool mock_warn_on(bool warn)
{
    mock_warnings += warn;
    return warn;
}
#define WARN_ON(x) mock_warn_on(!!(x))
#define pr_debug(...) ((void)0)

/* kzalloc fails when mock_alloc_fail is set; every allocation is counted until freed. */
static bool mock_alloc_fail;
static int mock_allocs;
static inline void *kzalloc(size_t size, int gfp)
{
    (void)gfp;
    if (mock_alloc_fail)
        return NULL;
    mock_allocs++;
    return calloc(1, size);
}
static inline void kfree(const void *p)
{
    if (p)
        mock_allocs--;
    free((void *)p);
}

typedef struct {
    int counter;
} atomic_t;
static inline int atomic_inc_return(atomic_t *a)
{
    return ++a->counter;
}

struct list_head {
    struct list_head *next, *prev;
};
static inline void list_add_tail(struct list_head *entry, struct list_head *head)
{
    entry->prev = head->prev;
    entry->next = head;
    head->prev->next = entry;
    head->prev = entry;
}
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))

struct mutex {
    bool held;
};
static inline void mutex_lock(struct mutex *m)
{
    if (m->held)
        abort();
    m->held = true;
}
static inline void mutex_unlock(struct mutex *m)
{
    if (!m->held)
        abort();
    m->held = false;
}
static inline void mutex_init(struct mutex *m)
{
    m->held = false;
}
static inline void mutex_destroy(struct mutex *m)
{
    if (m->held)
        abort();
}
static int mock_rcu_depth;
#define rcu_read_lock() (mock_rcu_depth++)
#define rcu_read_unlock() (mock_rcu_depth--)

/* A pid is its number; the one task (the current one, tgid 4321) is found by its number. */
struct pid {
    pid_t nr;
};
#define TASK_COMM_LEN 16
struct task_struct {
    pid_t tgid;
    char comm[TASK_COMM_LEN];
};
enum pid_type { PIDTYPE_PID };
static struct task_struct mock_task = {.tgid = 4321, .comm = "glxgears"};
static struct task_struct *current = &mock_task;
static inline pid_t pid_nr(struct pid *pid)
{
    return pid ? pid->nr : 0;
}
static inline pid_t pid_vnr(struct pid *pid)
{
    return pid_nr(pid);
}
static inline pid_t task_tgid_vnr(struct task_struct *task)
{
    return task->tgid;
}
static struct pid mock_found;
static inline struct pid *find_vpid(pid_t nr)
{
    mock_found.nr = nr;
    return &mock_found;
}
static inline struct task_struct *pid_task(struct pid *pid, enum pid_type type)
{
    (void)type;
    return pid && pid->nr == mock_task.tgid ? &mock_task : NULL;
}
static inline size_t strscpy(char *dest, const char *src, size_t count)
{
    snprintf(dest, count, "%s", src);
    return strlen(dest);
}

struct drm_device {
    struct mutex filelist_mutex;
    struct list_head filelist;
};
struct drm_file {
    void *driver_priv;
    struct pid *pid;
    struct list_head lhead;
};
struct drm_mm_node {
    u64 start, size;
};

/* seq_file into a buffer. */
struct seq_file {
    char buf[4096];
    size_t len;
};
static inline void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(m->buf + m->len, sizeof(m->buf) - m->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(m->buf) - m->len)
        abort();
    m->len += (size_t)n;
}
#endif
