// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the kernel interfaces kernel/debug/poulsback_metrics.c uses;
 * linux/ here maps its includes to this file. */
#ifndef METRICS_KERNEL_MOCKS_H
#define METRICS_KERNEL_MOCKS_H
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef unsigned long long u64;
typedef long long loff_t;
#define READ_ONCE(value) (value)
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
/* One thread: the locks only count their pairs. */
static int mock_locks_held;
#define DEFINE_SPINLOCK(name) int name
#define DEFINE_MUTEX(name) int name
#define spin_lock_irqsave(lock, flags) ((void)(lock), (flags) = 0, mock_locks_held++)
#define spin_unlock_irqrestore(lock, flags) ((void)(lock), (void)(flags), mock_locks_held--)
#define spin_lock_irq(lock) ((void)(lock), mock_locks_held++)
#define spin_unlock_irq(lock) ((void)(lock), mock_locks_held--)
#define mutex_lock(lock) ((void)(lock), mock_locks_held++)
#define mutex_unlock(lock) ((void)(lock), mock_locks_held--)
#define GFP_KERNEL 0
static unsigned mock_allocs, mock_frees;
static bool mock_alloc_fails;
static inline void *kvmalloc(size_t size, unsigned gfp)
{
    (void)gfp;
    if (mock_alloc_fails)
        return NULL;
    mock_allocs++;
    return malloc(size);
}
static inline void *kvzalloc(size_t size, unsigned gfp)
{
    void *p = kvmalloc(size, gfp);
    return p ? memset(p, 0, size) : NULL;
}
static inline void kvfree(const void *p)
{
    mock_frees += p != NULL;
    free((void *)p);
}
typedef struct {
    long long counter;
} atomic64_t;
static inline long long atomic64_inc_return(atomic64_t *value)
{
    return ++value->counter;
}
static inline long long atomic64_read(const atomic64_t *value)
{
    return value->counter;
}
struct llist_node {
    struct llist_node *next;
};
struct llist_head {
    struct llist_node *first;
};
#define LLIST_HEAD(name) struct llist_head name = {NULL}
static inline void llist_add(struct llist_node *node, struct llist_head *head)
{
    node->next = head->first;
    head->first = node;
}
#define llist_for_each_entry(pos, node, member)                                                    \
    for (const struct llist_node *at_ = (node);                                                    \
         at_ &&                                                                                    \
         ((pos) = (const void *)((const char *)at_ - offsetof(__typeof__(*(pos)), member)), 1);    \
         at_ = at_->next)
struct seq_file {
    char text[1 << 23];
    size_t used;
};
__attribute__((format(printf, 2, 3))) static inline void seq_printf(struct seq_file *m,
                                                                    const char *format, ...)
{
    va_list args;
    va_start(args, format);
    m->used += (size_t)vsnprintf(m->text + m->used, sizeof(m->text) - m->used, format, args);
    va_end(args);
}
static inline void seq_putc(struct seq_file *m, char c)
{
    seq_printf(m, "%c", c);
}
static inline const char *kbasename(const char *path)
{
    const char *tail = strrchr(path, '/');
    return tail ? tail + 1 : path;
}
/* 1234 unless a suite steps it. */
static u64 mock_ns = 1234;
static inline u64 ktime_get_ns(void)
{
    return mock_ns;
}
struct dentry {
    int created;
};
struct module;
#define THIS_MODULE ((struct module *)NULL)
struct inode {
    int unused;
};
/* single_open_size's show and size, for the suite to run. */
struct file {
    int (*show)(struct seq_file *, void *);
    size_t size;
};
static inline int single_open_size(struct file *file, int (*show)(struct seq_file *, void *),
                                   void *data, size_t size)
{
    (void)data;
    file->show = show;
    file->size = size;
    return 0;
}
static inline ssize_t seq_read(struct file *file, char *buf, size_t size, loff_t *pos)
{
    (void)file, (void)buf, (void)size, (void)pos;
    return 0;
}
static inline loff_t seq_lseek(struct file *file, loff_t offset, int whence)
{
    (void)file, (void)whence;
    return offset;
}
static inline int single_release(struct inode *inode, struct file *file)
{
    (void)inode, (void)file;
    return 0;
}
struct file_operations {
    struct module *owner;
    int (*open)(struct inode *, struct file *);
    ssize_t (*read)(struct file *, char *, size_t, loff_t *);
    loff_t (*llseek)(struct file *, loff_t, int);
    int (*release)(struct inode *, struct file *);
    int (*show)(struct seq_file *, void *);
};
#define DEFINE_SHOW_ATTRIBUTE(name)                                                                \
    static const struct file_operations name##_fops = {.show = name##_show}
static struct dentry mock_dir;
static const struct file_operations *mock_file_fops, *mock_transitions_fops, *mock_hang_fops;
static unsigned mock_dir_removed;
static inline struct dentry *debugfs_create_dir(const char *name, struct dentry *parent)
{
    (void)parent;
    mock_dir.created = !strcmp(name, "poulsback");
    return &mock_dir;
}
static inline struct dentry *debugfs_create_file(const char *name, unsigned mode,
                                                 struct dentry *parent, void *data,
                                                 const struct file_operations *fops)
{
    (void)data;
    if (!strcmp(name, "metrics") && mode == 0444 && parent == &mock_dir)
        mock_file_fops = fops;
    if (!strcmp(name, "transitions") && mode == 0400 && parent == &mock_dir)
        mock_transitions_fops = fops;
    if (!strcmp(name, "hang") && mode == 0400 && parent == &mock_dir)
        mock_hang_fops = fops;
    return parent;
}
static inline void debugfs_remove(struct dentry *dir)
{
    mock_dir_removed += dir == &mock_dir;
}
#endif
