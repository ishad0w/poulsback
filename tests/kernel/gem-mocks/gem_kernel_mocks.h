// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the `bo` host suite (test_poulsback_bo.c): the DRM GEM
 * core (objects, per-file handles that call the object's open and close, the
 * fake mmap offset, shmem pages), PRIME (dma-bufs as fds, import through the
 * driver's hook), the page attribute calls, the module reference and the
 * budget's wait, over the vm suite's allocator and locks. Each stand-in
 * counts what it hands out, and a countdown knob fails its nth call. */
#ifndef GEM_KERNEL_MOCKS_H
#define GEM_KERNEL_MOCKS_H

#include "vm_kernel_mocks.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define U32_MAX UINT32_MAX
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define data_race(x) (x)
#define IS_ERR_OR_NULL(p) (!(p) || IS_ERR(p))
#define GFP_USER 0U
#ifndef __GFP_ACCOUNT
#define __GFP_ACCOUNT 0U
#endif
static void atomic_dec(atomic_t *v)
{
    v->counter--;
}
static unsigned gem_drm_errs;
#define drm_err(dev, ...) ((void)(dev), gem_drm_errs++)

struct gem_fault {
    unsigned in;
    int error;
};
static int gem_fail(struct gem_fault *f)
{
    return f->in && !--f->in ? f->error : 0;
}
static struct gem_fault gem_init_fault, gem_pages_fault, gem_wc_fault, gem_wb_fault,
    gem_offset_fault, gem_handle_fault;

/* Lists. */
struct list_head {
    struct list_head *next, *prev;
};
#define LIST_HEAD(name) struct list_head name = {&(name), &(name)}
static void INIT_LIST_HEAD(struct list_head *l)
{
    l->next = l->prev = l;
}
static void list_add(struct list_head *n, struct list_head *head)
{
    n->next = head->next;
    n->prev = head;
    head->next->prev = n;
    head->next = n;
}
static void list_del(struct list_head *n)
{
    n->prev->next = n->next;
    n->next->prev = n->prev;
    n->next = n->prev = NULL;
}
static bool list_empty(const struct list_head *l)
{
    return l->next == l;
}
#define list_for_each_entry(pos, head, member)                                                     \
    for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);       \
         pos = container_of(pos->member.next, __typeof__(*pos), member))
#define DEFINE_MUTEX(name) struct mutex name

/* The budget's wait: no job ever releases memory here, so it times out unless
 * a suite's hook (another thread, while the charge sleeps) makes its condition
 * true (gem_waits_met); gem_wakes counts the wake-ups. */
struct wait_queue_head {
    int unused;
};
#define DECLARE_WAIT_QUEUE_HEAD(name) struct wait_queue_head name
static unsigned long jiffies;
static unsigned gem_waits, gem_waits_met, gem_wakes;
static void (*gem_wait_hook)(void);
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define wait_event_killable_timeout(wq, cond, timeout)                                             \
    (gem_waits++, gem_wait_hook ? gem_wait_hook() : (void)0, (cond) ? (gem_waits_met++, 1L) : 0L)
#define wake_up_all(wq) ((void)(wq), gem_wakes++)

/* The module reference every BO holds. */
struct module {
    int refs;
};
static struct module gem_module;
#define THIS_MODULE (&gem_module)
#define MODULE_INFO(tag, info) extern int gem_import_ns
static bool gem_module_gone;
static bool try_module_get(struct module *m)
{
    if (gem_module_gone)
        return false;
    m->refs++;
    return true;
}
static void module_put(struct module *m)
{
    if (--m->refs < 0)
        abort();
}

/* RCU: callbacks wait in a list until the test ends a grace period. */
struct rcu_head {
    struct rcu_head *next;
    void (*func)(struct rcu_head *);
};
static struct rcu_head *gem_rcu_pending;
static unsigned gem_rcu_queued;
static void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *))
{
    head->func = func;
    head->next = gem_rcu_pending;
    gem_rcu_pending = head;
    gem_rcu_queued++;
}
static void gem_rcu_grace(void)
{
    while (gem_rcu_pending) {
        struct rcu_head *head = gem_rcu_pending;
        gem_rcu_pending = head->next;
        head->func(head);
    }
}

/* Page attributes. */
static unsigned gem_wc_pages;
static int set_pages_array_wc(struct page **pages, int n)
{
    int ret = gem_fail(&gem_wc_fault);
    (void)pages;
    if (!ret)
        gem_wc_pages += (unsigned)n;
    return ret;
}
static int set_pages_array_wb(struct page **pages, int n)
{
    int ret = gem_fail(&gem_wb_fault);
    (void)pages;
    if (!ret)
        gem_wc_pages -= (unsigned)n;
    return ret;
}
static void *kmap_local_page(struct page *p)
{
    return page_address(p);
}
#define kunmap_local(p) ((void)(p))
static unsigned long page_to_pfn(const struct page *p)
{
    return (unsigned long)(page_to_phys(p) >> PAGE_SHIFT);
}

/* seq_file: a suite that checks the text keeps it itself. */
struct seq_file {
    int unused;
};
static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    (void)m, (void)fmt;
}
#define seq_puts(m, s) ((void)(m), (void)(s))

/* Devices, files and the GEM core. */
struct drm_master {
    struct drm_device *dev;
    struct drm_master *lessor;
    unsigned lease_objects;
};
struct drm_device {
    struct drm_master *master;
    struct mutex master_mutex;
};
struct poulsback_vm;
#define GEM_HANDLES 64
struct drm_gem_object;
struct idr {
    struct drm_gem_object *slot[GEM_HANDLES];
};
#define idr_for_each_entry(idr, entry, id)                                                         \
    for ((id) = 0; (id) < GEM_HANDLES; (id)++)                                                     \
        if (((entry) = (idr)->slot[id]) != NULL)
typedef struct {
    int unused;
} spinlock_t;
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))
struct drm_file {
    struct idr object_idr;
    spinlock_t table_lock;
    struct poulsback_vm *vm;
    struct drm_master *master;
    bool is_master;
    u64 client_id;
};
static bool drm_is_current_master(struct drm_file *file)
{
    struct drm_master *owner = file->master;
    if (!file->is_master)
        return false;
    while (owner->lessor)
        owner = owner->lessor;
    return owner == owner->dev->master;
}
static bool gem_unplugged;
static unsigned gem_dev_entered; /* drm_dev_enter sections still open */
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
    (void)dev;
    *idx = 0;
    gem_dev_entered += !gem_unplugged;
    return !gem_unplugged;
}
#define drm_dev_exit(idx) ((void)(idx), gem_dev_entered--)

struct vm_area_struct;
struct vm_fault;
typedef unsigned vm_fault_t;
struct vm_operations_struct {
    vm_fault_t (*fault)(struct vm_fault *vmf);
    void (*open)(struct vm_area_struct *vma);
    void (*close)(struct vm_area_struct *vma);
};
struct dma_buf;
struct drm_gem_object_funcs {
    void (*free)(struct drm_gem_object *obj);
    int (*open)(struct drm_gem_object *obj, struct drm_file *file);
    void (*close)(struct drm_gem_object *obj, struct drm_file *file);
    struct dma_buf *(*export)(struct drm_gem_object *obj, int flags);
    struct sg_table *(*get_sg_table)(struct drm_gem_object *obj);
    int (*mmap)(struct drm_gem_object *obj, struct vm_area_struct *vma);
    const struct vm_operations_struct *vm_ops;
};
struct drm_vma_offset_node {
    u64 start; /* in pages */
};
struct address_space {
    int unused;
};
struct file {
    struct address_space *f_mapping;
    void *private_data;
};
struct dma_resv {
    int unused;
};
struct drm_gem_object {
    const struct drm_gem_object_funcs *funcs;
    struct drm_device *dev;
    size_t size;
    struct kref refcount;
    struct drm_vma_offset_node vma_node;
    struct file *filp;
    struct dma_resv *resv, _resv;
};
static struct address_space gem_mapping;
static struct file gem_filp = {.f_mapping = &gem_mapping};
#define mapping_set_gfp_mask(m, gfp) ((void)(m))
static unsigned gem_objects_live; /* initialised and not yet released */
static void drm_gem_private_object_init(struct drm_device *dev, struct drm_gem_object *obj,
                                        size_t size)
{
    obj->dev = dev;
    obj->size = size;
    obj->resv = &obj->_resv;
    kref_init(&obj->refcount);
    gem_objects_live++;
    obj->filp = NULL;
}
static int drm_gem_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size)
{
    obj->dev = dev;
    obj->size = size;
    obj->resv = &obj->_resv;
    kref_init(&obj->refcount);
    gem_objects_live++;
    if (gem_fail(&gem_init_fault))
        return -ENOMEM; /* the object stays initialised: its put frees it */
    obj->filp = &gem_filp;
    return 0;
}
static void drm_gem_object_release(struct drm_gem_object *obj)
{
    (void)obj;
    gem_objects_live--;
}
static void gem_free(struct kref *ref)
{
    struct drm_gem_object *obj = container_of(ref, struct drm_gem_object, refcount);
    obj->funcs->free(obj);
}
static void drm_gem_object_get(struct drm_gem_object *obj)
{
    kref_get(&obj->refcount);
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
    if (obj)
        kref_put(&obj->refcount, gem_free);
}
static struct page **drm_gem_get_pages(struct drm_gem_object *obj)
{
    size_t n = obj->size >> PAGE_SHIFT;
    struct page **pages;
    int ret = gem_fail(&gem_pages_fault);
    if (ret)
        return ERR_PTR(ret);
    pages = kvcalloc(n, sizeof(*pages), GFP_KERNEL);
    if (!pages)
        return ERR_PTR(-ENOMEM);
    for (size_t i = 0; i < n; i++) {
        pages[i] = alloc_page(GFP_KERNEL | __GFP_DMA32);
        if (!pages[i]) {
            while (i--)
                __free_page(pages[i]);
            kvfree(pages);
            return ERR_PTR(-ENOMEM);
        }
    }
    return pages;
}
static void drm_gem_put_pages(struct drm_gem_object *obj, struct page **pages, bool dirty,
                              bool accessed)
{
    (void)dirty, (void)accessed;
    for (size_t i = 0; i < obj->size >> PAGE_SHIFT; i++)
        __free_page(pages[i]);
    kvfree(pages);
}
static u64 gem_next_offset = 0x100000;
static int drm_gem_create_mmap_offset(struct drm_gem_object *obj)
{
    int ret = gem_fail(&gem_offset_fault);
    /* An object that has one keeps it. */
    if (!ret && !obj->vma_node.start) {
        obj->vma_node.start = gem_next_offset;
        gem_next_offset += obj->size >> PAGE_SHIFT;
    }
    return ret;
}
static u64 drm_vma_node_start(const struct drm_vma_offset_node *n)
{
    return n->start;
}
static u64 drm_vma_node_offset_addr(const struct drm_vma_offset_node *n)
{
    return n->start << PAGE_SHIFT;
}
/* As drm_gem_handle_create_tail: the object's open, then the handle. A suite's
 * hook runs once the handle is published, as another thread of the file may
 * then close it and reuse its number. */
static void (*gem_after_handle_create)(struct drm_file *file, u32 handle);
static int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, u32 *handle)
{
    int ret = gem_fail(&gem_handle_fault);
    if (ret)
        return ret;
    for (u32 h = 1; h < GEM_HANDLES; h++)
        if (!file->object_idr.slot[h]) {
            ret = obj->funcs->open ? obj->funcs->open(obj, file) : 0;
            if (ret)
                return ret;
            drm_gem_object_get(obj);
            file->object_idr.slot[h] = obj;
            *handle = h;
            if (gem_after_handle_create)
                gem_after_handle_create(file, h);
            return 0;
        }
    return -ENOSPC;
}
static int drm_gem_handle_delete(struct drm_file *file, u32 handle)
{
    struct drm_gem_object *obj = handle < GEM_HANDLES ? file->object_idr.slot[handle] : NULL;
    if (!obj)
        return -EINVAL;
    file->object_idr.slot[handle] = NULL;
    if (obj->funcs->close)
        obj->funcs->close(obj, file);
    drm_gem_object_put(obj);
    return 0;
}
static struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, u32 handle)
{
    struct drm_gem_object *obj = handle < GEM_HANDLES ? file->object_idr.slot[handle] : NULL;
    if (obj)
        drm_gem_object_get(obj);
    return obj;
}

/* CPU mappings. */
#define VM_PFNMAP 1UL
#define VM_DONTEXPAND 2UL
#define VM_DONTDUMP 4UL
#define VM_SHARED 8UL
#define VM_MAYWRITE 16UL
#define VM_FAULT_OOM 1U
#define VM_FAULT_SIGBUS 2U
#define VM_FAULT_NOPAGE 0x100U
typedef unsigned long pgprot_t;
struct vm_area_struct {
    unsigned long vm_flags, vm_start, vm_end, vm_pgoff;
    pgprot_t vm_page_prot;
    const struct vm_operations_struct *vm_ops;
    void *vm_private_data;
};
struct vm_fault {
    struct vm_area_struct *vma;
    unsigned long address, pgoff;
};
static bool vma_is_cow_mapping(const struct vm_area_struct *vma)
{
    return (vma->vm_flags & (VM_SHARED | VM_MAYWRITE)) == VM_MAYWRITE;
}
static void vm_flags_set(struct vm_area_struct *vma, unsigned long flags)
{
    vma->vm_flags |= flags;
}
#define vm_get_page_prot(flags) ((pgprot_t)0)
#define pgprot_writecombine(p) ((p) | 1UL)
/* Each insert in order; the insert numbered gem_insert_fails (from 1) fails. */
static unsigned long gem_insert_addr[32], gem_insert_pfn[32];
static unsigned gem_inserts, gem_insert_fails;
static vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn)
{
    if (addr < vma->vm_start || addr >= vma->vm_end || gem_inserts >= 32)
        abort();
    if (++gem_inserts == gem_insert_fails)
        return VM_FAULT_OOM;
    gem_insert_addr[gem_inserts - 1] = addr;
    gem_insert_pfn[gem_inserts - 1] = pfn;
    return VM_FAULT_NOPAGE;
}
static void drm_gem_vm_open(struct vm_area_struct *vma)
{
    (void)vma;
}
static void drm_gem_vm_close(struct vm_area_struct *vma)
{
    (void)vma;
}

/* PRIME: a dma-buf is an fd of this suite's table. */
struct sg_table {
    int unused;
};
struct dma_buf_attachment;
struct dma_buf_ops {
    int (*attach)(struct dma_buf *, struct dma_buf_attachment *);
    void (*detach)(struct dma_buf *, struct dma_buf_attachment *);
    struct sg_table *(*map_dma_buf)(struct dma_buf_attachment *, int);
    void (*unmap_dma_buf)(struct dma_buf_attachment *, struct sg_table *, int);
    void (*release)(struct dma_buf *);
    int (*mmap)(struct dma_buf *, struct vm_area_struct *);
    int (*vmap)(struct dma_buf *, void *);
    void (*vunmap)(struct dma_buf *, void *);
};
struct dma_buf {
    const struct dma_buf_ops *ops;
    void *priv;
    struct kref ref;
};
struct dma_buf_export_info {
    const struct dma_buf_ops *ops;
    size_t size;
    int flags;
    void *priv;
    struct dma_resv *resv;
};
#define DEFINE_DMA_BUF_EXPORT_INFO(name) struct dma_buf_export_info name = {0}
static int drm_gem_map_attach(struct dma_buf *b, struct dma_buf_attachment *a)
{
    (void)b, (void)a;
    return 0;
}
static void drm_gem_map_detach(struct dma_buf *b, struct dma_buf_attachment *a)
{
    (void)b, (void)a;
}
static struct sg_table *drm_gem_map_dma_buf(struct dma_buf_attachment *a, int dir)
{
    (void)a, (void)dir;
    return NULL;
}
static void drm_gem_unmap_dma_buf(struct dma_buf_attachment *a, struct sg_table *s, int dir)
{
    (void)a, (void)s, (void)dir;
}
static unsigned gem_bufs_live;
/* As DRM's: the export's reference on the object goes with the dma-buf. */
static void drm_gem_dmabuf_release(struct dma_buf *buf)
{
    drm_gem_object_put(buf->priv);
}
/* As DRM's (drm_gem_prime_mmap with an object mmap): the fake offset added, a reference
 * held across the object's own mmap and kept by the map only when it succeeds. */
static int drm_gem_dmabuf_mmap(struct dma_buf *b, struct vm_area_struct *v)
{
    struct drm_gem_object *obj = b->priv;
    int ret;
    v->vm_pgoff += drm_vma_node_start(&obj->vma_node);
    v->vm_ops = obj->funcs->vm_ops;
    drm_gem_object_get(obj);
    ret = obj->funcs->mmap(obj, v);
    if (ret) {
        drm_gem_object_put(obj);
        return ret;
    }
    v->vm_private_data = obj;
    return 0;
}
static int drm_gem_dmabuf_vmap(struct dma_buf *b, void *map)
{
    (void)b, (void)map;
    return 0;
}
static void drm_gem_dmabuf_vunmap(struct dma_buf *b, void *map)
{
    (void)b, (void)map;
}
static struct sg_table gem_sgt;
/* The pages and count of the last call: a BO's sg table is its own pages. */
static struct page **gem_sgt_pages;
static unsigned gem_sgt_count;
static struct sg_table *drm_prime_pages_to_sg(struct drm_device *dev, struct page **pages,
                                              unsigned n)
{
    (void)dev;
    gem_sgt_pages = pages;
    gem_sgt_count = n;
    return &gem_sgt;
}
static struct dma_buf *drm_gem_dmabuf_export(struct drm_device *dev,
                                             struct dma_buf_export_info *info)
{
    struct dma_buf *buf = kzalloc(sizeof(*buf), GFP_KERNEL);
    (void)dev;
    if (!buf)
        abort();
    buf->ops = info->ops;
    buf->priv = info->priv;
    kref_init(&buf->ref);
    drm_gem_object_get(info->priv);
    gem_bufs_live++;
    return buf;
}
static void gem_buf_free(struct kref *ref)
{
    struct dma_buf *buf = container_of(ref, struct dma_buf, ref);
    if (buf->ops->release) /* a foreign exporter here holds nothing */
        buf->ops->release(buf);
    kfree(buf);
    gem_bufs_live--;
}
#define GEM_FDS 16
static struct dma_buf *gem_fds[GEM_FDS];
static struct dma_buf *dma_buf_get(int fd)
{
    if (fd < 0 || fd >= GEM_FDS || !gem_fds[fd])
        return ERR_PTR(-EBADF);
    kref_get(&gem_fds[fd]->ref);
    return gem_fds[fd];
}
static void dma_buf_put(struct dma_buf *buf)
{
    kref_put(&buf->ref, gem_buf_free);
}
static int gem_fd_install(struct dma_buf *buf)
{
    for (int fd = 3; fd < GEM_FDS; fd++)
        if (!gem_fds[fd]) {
            gem_fds[fd] = buf;
            return fd;
        }
    abort();
}
static int close_fd(int fd)
{
    struct dma_buf *buf = gem_fds[fd];
    if (!buf)
        return -EBADF;
    gem_fds[fd] = NULL;
    dma_buf_put(buf);
    return 0;
}
/* A foreign exporter's dma-buf (another driver's ops). */
static const struct dma_buf_ops gem_foreign_ops;
static int gem_foreign_fd(void)
{
    struct dma_buf *buf = kzalloc(sizeof(*buf), GFP_KERNEL);
    static struct drm_gem_object nobody;
    if (!buf)
        abort();
    buf->ops = &gem_foreign_ops;
    buf->priv = &nobody;
    kref_init(&buf->ref);
    gem_bufs_live++;
    return gem_fd_install(buf);
}
/* DRM's handle_to_fd: one dma-buf per export (no cache here). A suite's
 * hook may replace the handle first, as a racing close and create can. */
static void (*gem_before_export)(struct drm_file *file, u32 handle);
static int drm_gem_prime_handle_to_fd(struct drm_device *dev, struct drm_file *file, u32 handle,
                                      u32 flags, int *fd)
{
    struct drm_gem_object *obj;
    struct dma_buf *buf;
    (void)dev;
    if (gem_before_export)
        gem_before_export(file, handle);
    obj = drm_gem_object_lookup(file, handle);
    if (!obj)
        return -ENOENT;
    buf = obj->funcs->export(obj, (int)flags);
    drm_gem_object_put(obj);
    if (IS_ERR(buf))
        return (int)PTR_ERR(buf);
    *fd = gem_fd_install(buf);
    return 0;
}
struct drm_gem_object *poulsback_prime_import(struct drm_device *dev, struct dma_buf *buf);
/* DRM's fd_to_handle: the driver's import hook, then a handle (its open). */
static int drm_gem_prime_fd_to_handle(struct drm_device *dev, struct drm_file *file, int fd,
                                      u32 *handle)
{
    struct dma_buf *buf = dma_buf_get(fd);
    struct drm_gem_object *obj;
    int ret;
    if (IS_ERR(buf))
        return PTR_ERR(buf);
    obj = poulsback_prime_import(dev, buf);
    dma_buf_put(buf);
    if (IS_ERR(obj))
        return PTR_ERR(obj);
    ret = drm_gem_handle_create(file, obj, handle);
    drm_gem_object_put(obj);
    return ret;
}
#include "poulsback_colour.h"
#include "poulsback_wcpool.h"

#endif
