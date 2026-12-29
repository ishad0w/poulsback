// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_slab.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096u

/* A slab, or a large buffer's own BO. */
struct chunk {
    struct poulsback_slab *slab;
    struct chunk *next;
    struct poulsback_slab_bo bo;
    struct entry *entries; /* by offset, the owner's and the kept ones */
    /* First fit starts after DENSE (NULL: at the start), since no gap lies before its end. HOLE is
     * at least the widest gap, the tail included. */
    struct entry *dense;
    uint64_t hole;
    uint64_t clean; /* the bytes from here on were never handed out, so they are still zero */
    bool large;
};
struct entry {
    struct poulsback_slab_entry base;
    struct chunk *chunk;
    struct entry *next, *prev; /* in the chunk */
    struct entry *kept;        /* in the allocator's kept list */
    unsigned pins;             /* open frames that read it */
    uint64_t pinned;           /* the last frame that pinned it */
};
struct poulsback_slab {
    struct poulsback_slab_ops ops;
    struct chunk *slabs, *large;
    struct entry *kept; /* freed while busy */
    uint64_t completed;
    /* a pin has dropped to zero since the kept list was last walked, so storage may be idle under
     * the same completion report */
    bool unpinned;
    unsigned live, empty; /* entries the owner holds; slabs without an entry */
    struct poulsback_slab_stats counts;
};

static uint64_t extent(uint64_t bytes)
{
    return (bytes + POULSBACK_SLAB_ALIGN - 1u) & ~(uint64_t)(POULSBACK_SLAB_ALIGN - 1u);
}
int poulsback_slab_create(const struct poulsback_slab_ops *ops, struct poulsback_slab **out)
{
    struct poulsback_slab *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->ops = *ops;
    *out = s;
    return 0;
}
/* appended, so older slabs fill first */
static struct chunk *new_chunk(struct poulsback_slab *s, uint64_t bytes, bool large, int *ret)
{
    struct chunk *c = calloc(1, sizeof(*c)), **list = large ? &s->large : &s->slabs;
    if (!c) {
        *ret = -ENOMEM;
        return NULL;
    }
    *ret = s->ops.alloc(s->ops.data, bytes, &c->bo);
    if (*ret) {
        free(c);
        return NULL;
    }
    c->slab = s;
    c->hole = POULSBACK_SLAB_BYTES;
    c->large = large;
    while (*list)
        list = &(*list)->next;
    *list = c;
    return c;
}
static void free_chunk(struct poulsback_slab *s, struct chunk *c)
{
    struct chunk **list = c->large ? &s->large : &s->slabs;
    while (*list != c)
        list = &(*list)->next;
    *list = c->next;
    s->ops.free(s->ops.data, &c->bo);
    free(c);
}
int poulsback_slab_destroy(struct poulsback_slab *s)
{
    if (s->live || s->kept)
        return -EBUSY;
    /* large BOs went with their entries */
    while (s->slabs)
        free_chunk(s, s->slabs);
    free(s);
    return 0;
}
static uint64_t end_of(const struct entry *e)
{
    return e ? e->base.offset + extent(e->base.size) : 0;
}
/* First fit of NEED bytes in slab C: the offset, and the entry the new one follows (NULL: the
 * first). The walk extends the dense prefix, and a miss makes HOLE exact. */
static bool fit(struct chunk *c, uint64_t need, uint64_t *at, struct entry **after)
{
    struct entry *prev = c->dense, *e;
    uint64_t end = end_of(prev), widest = 0;
    bool dense = true;
    for (e = prev ? prev->next : c->entries; e; prev = e, e = e->next) {
        uint64_t gap = e->base.offset - end;
        if (gap >= need)
            break;
        if (gap)
            dense = false;
        else if (dense)
            c->dense = e;
        if (widest < gap)
            widest = gap;
        end = end_of(e);
    }
    if (!e && POULSBACK_SLAB_BYTES - end < need) {
        c->hole = widest > POULSBACK_SLAB_BYTES - end ? widest : POULSBACK_SLAB_BYTES - end;
        return false;
    }
    *at = end;
    *after = prev;
    return true;
}
static struct chunk *place(struct poulsback_slab *s, uint32_t bytes, uint64_t *at,
                           struct entry **after, int *ret)
{
    struct chunk *c, *empty = NULL;
    if (bytes > POULSBACK_SLAB_BYTES) {
        c = new_chunk(s, ((uint64_t)bytes + PAGE - 1u) & ~(uint64_t)(PAGE - 1u), true, ret);
    } else {
        for (c = s->slabs; c; c = c->next) {
            if (c->entries && c->hole >= extent(bytes) && fit(c, extent(bytes), at, after))
                return c;
            if (!c->entries && !empty)
                empty = c;
        }
        if (empty)
            s->empty--;
        c = empty ? empty : new_chunk(s, POULSBACK_SLAB_BYTES, false, ret);
    }
    if (c) {
        *at = 0;
        *after = NULL;
    }
    return c;
}
static int allocate(struct poulsback_slab *s, uint32_t bytes, bool zero,
                    struct poulsback_slab_entry **out)
{
    struct entry *e = calloc(1, sizeof(*e)), *after = NULL;
    struct chunk *c;
    uint64_t at = 0;
    int ret = 0;
    if (!e)
        return -ENOMEM;
    c = place(s, bytes, &at, &after, &ret);
    if (!c) {
        free(e);
        return ret;
    }
    e->chunk = c;
    e->prev = after;
    e->next = after ? after->next : c->entries;
    if (e->next)
        e->next->prev = e;
    *(after ? &after->next : &c->entries) = e;
    e->base = (struct poulsback_slab_entry){.handle = c->bo.handle,
                                            .gpu_va = c->bo.gpu_va + at,
                                            .offset = at,
                                            .size = bytes,
                                            .cpu = c->bo.map + at};
    if (zero && at < c->clean)
        memset(e->base.cpu, 0, (size_t)(c->clean - at < bytes ? c->clean - at : bytes));
    if (c->clean < at + bytes)
        c->clean = at + bytes;
    s->live++;
    s->counts.allocs++;
    s->counts.rolls += bytes >= POULSBACK_SLAB_BYTES;
    *out = &e->base;
    return 0;
}
int poulsback_slab_alloc(struct poulsback_slab *s, uint32_t bytes,
                         struct poulsback_slab_entry **out)
{
    return allocate(s, bytes, true, out);
}
static void release(struct poulsback_slab *s, struct entry *e)
{
    struct chunk *c = e->chunk;
    struct entry *prev = e->prev, *next = e->next;
    uint64_t gap = (next ? next->base.offset : POULSBACK_SLAB_BYTES) - end_of(prev);
    *(prev ? &prev->next : &c->entries) = next;
    if (next)
        next->prev = prev;
    if (c->dense && e->base.offset <= c->dense->base.offset)
        c->dense = prev;
    if (c->hole < gap)
        c->hole = gap;
    free(e);
    if (c->entries)
        return;
    if (c->large || s->empty == POULSBACK_SLAB_KEEP)
        free_chunk(s, c);
    else
        s->empty++;
}
void poulsback_slab_free(struct poulsback_slab *s, struct poulsback_slab_entry *base)
{
    struct entry *e = (struct entry *)base;
    s->live--;
    s->counts.frees++;
    if (poulsback_slab_busy(s, base)) {
        e->kept = s->kept;
        s->kept = e;
    } else
        release(s, e);
}
void poulsback_slab_use(struct poulsback_slab_entry *e, uint64_t sequence)
{
    if (e->last_use < sequence)
        e->last_use = sequence;
}
static void note_reads(struct poulsback_slab_entry *e, bool note)
{
    e->reads_noted = note;
    e->read_first = UINT64_MAX, e->read_end = 0;
}
void poulsback_slab_note_reads(struct poulsback_slab_entry *e, bool part)
{
    note_reads(e, part && e->last_use);
}
void poulsback_slab_read(struct poulsback_slab_entry *e, uint64_t first, uint64_t end)
{
    if (e->read_first > first)
        e->read_first = first;
    if (e->read_end < end)
        e->read_end = end;
}
bool poulsback_slab_spared(const struct poulsback_slab_entry *e, uint64_t first, uint64_t end)
{
    return e->reads_noted && (end <= e->read_first || first >= e->read_end);
}
bool poulsback_slab_pin(struct poulsback_slab_entry *base, uint64_t sequence)
{
    struct entry *e = (struct entry *)base;
    if (e->pinned == sequence)
        return false;
    e->pinned = sequence;
    e->pins++;
    return true;
}
void poulsback_slab_unpin(struct poulsback_slab_entry *base)
{
    struct entry *e = (struct entry *)base;
    if (!--e->pins)
        e->chunk->slab->unpinned = true;
}
/* Only a new report or an unpin can idle a kept entry, so any other call is free. */
void poulsback_slab_complete(struct poulsback_slab *s, uint64_t sequence)
{
    struct entry **p, *e;
    if (sequence == s->completed && !s->unpinned)
        return;
    s->completed = sequence;
    s->unpinned = false;
    for (p = &s->kept; (e = *p);) {
        if (poulsback_slab_busy(s, &e->base)) {
            p = &e->kept;
            continue;
        }
        *p = e->kept;
        release(s, e);
    }
}
void poulsback_slab_trim(struct poulsback_slab *s)
{
    for (struct chunk *c = s->slabs, *next; c; c = next) {
        next = c->next;
        if (!c->entries)
            free_chunk(s, c);
    }
    s->empty = 0;
}
void poulsback_slab_note_upload(struct poulsback_slab *s, uint64_t bytes)
{
    s->counts.upload_bytes += bytes;
}
static void count_chunks(const struct chunk *c, struct poulsback_slab_stats *out)
{
    for (; c; c = c->next) {
        out->bos++;
        out->bo_bytes += c->bo.size;
    }
}
void poulsback_slab_read_stats(const struct poulsback_slab *s, uint64_t completed,
                               struct poulsback_slab_stats *out)
{
    *out = s->counts;
    out->live_entries = s->live;
    out->completed = completed;
    out->reported = s->completed;
    for (const struct entry *e = s->kept; e; e = e->kept) {
        out->kept_entries++;
        out->kept_bytes += e->base.size;
        if (e->base.last_use <= completed && !e->pins)
            out->reclaim_bytes += e->base.size;
    }
    count_chunks(s->slabs, out);
    count_chunks(s->large, out);
}
bool poulsback_slab_busy(const struct poulsback_slab *s, const struct poulsback_slab_entry *e)
{
    return e->last_use > s->completed || ((const struct entry *)e)->pins;
}
int poulsback_slab_rename(struct poulsback_slab *s, struct poulsback_slab_entry **entry,
                          uint64_t offset, uint64_t bytes, bool zero)
{
    struct poulsback_slab_entry *old = *entry, *renamed;
    uint64_t end = offset + bytes;
    int ret;
    if (!poulsback_slab_busy(s, old))
        return 0;
    ret = allocate(s, (uint32_t)old->size, zero, &renamed);
    if (ret)
        return ret;
    memcpy(renamed->cpu, old->cpu, (size_t)(offset < old->size ? offset : old->size));
    if (end < old->size)
        memcpy(renamed->cpu + end, old->cpu + end, (size_t)(old->size - end));
    note_reads(renamed, bytes < old->size);
    poulsback_slab_free(s, old);
    *entry = renamed;
    return 0;
}
