// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Suballocated buffer storage (docs/internals/mesa/resources.md#buffer-storage).
 *
 * The owner numbers its jobs from 1 upwards. An entry is busy while a job that uses it
 * (poulsback_slab_use) has not been reported complete, or while an open frame pins it. Storage
 * freed or renamed while busy keeps its space and bytes until then.
 *
 * Not thread-safe: the owner serialises every call. */
#ifndef POULSBACK_SLAB_H
#define POULSBACK_SLAB_H
#include <stdbool.h>
#include <stdint.h>

#define POULSBACK_SLAB_BYTES (1u << 20)
#define POULSBACK_SLAB_ALIGN 256u
/* the empty slabs kept for later storage, until poulsback_slab_trim */
#define POULSBACK_SLAB_KEEP 6u

struct poulsback_slab_bo {
    uint32_t handle;
    uint64_t gpu_va, size;
    uint8_t *map;
};
struct poulsback_slab_ops {
    void *data;
    /* A mapped, zeroed BO of at least BYTES, a multiple of 4096. */
    int (*alloc)(void *data, uint64_t bytes, struct poulsback_slab_bo *out);
    void (*free)(void *data, struct poulsback_slab_bo *);
};

/* One buffer's storage; read-only for the owner. LAST_USE is the newest job that reads it, 0 for
 * none. With READS_NOTED every job that may still run reads bytes in [READ_FIRST, READ_END) alone;
 * else it may read any. */
struct poulsback_slab_entry {
    uint32_t handle;
    uint64_t gpu_va, offset, size;
    uint8_t *cpu;
    uint64_t last_use;
    uint64_t read_first, read_end;
    bool reads_noted;
};

struct poulsback_slab;
int poulsback_slab_create(const struct poulsback_slab_ops *, struct poulsback_slab **);
/* -EBUSY, freeing nothing, while an entry is allocated or kept. */
int poulsback_slab_destroy(struct poulsback_slab *);
/* Zeroed storage; BYTES is at least 1. */
int poulsback_slab_alloc(struct poulsback_slab *, uint32_t bytes,
                         struct poulsback_slab_entry **out);
void poulsback_slab_free(struct poulsback_slab *, struct poulsback_slab_entry *);
void poulsback_slab_use(struct poulsback_slab_entry *, uint64_t sequence);
/* No job reads the idle entry now. With PART, before a write of a part of it, the owner notes what
 * the next jobs read, unless none has read it yet. */
void poulsback_slab_note_reads(struct poulsback_slab_entry *, bool part);
/* A job reads [FIRST, END) of an entry whose reads are noted. */
void poulsback_slab_read(struct poulsback_slab_entry *, uint64_t first, uint64_t end);
/* Whether the noted reads spare [FIRST, END), so that a CPU write of it goes in place. */
bool poulsback_slab_spared(const struct poulsback_slab_entry *, uint64_t first, uint64_t end);
/* Pins the entry for the open frame SEQUENCE. TRUE when the pin is new; the owner unpins each TRUE
 * once. */
bool poulsback_slab_pin(struct poulsback_slab_entry *, uint64_t sequence);
void poulsback_slab_unpin(struct poulsback_slab_entry *);
/* Every job up to SEQUENCE has completed or will never run. SEQUENCE may fall: an open frame does
 * not count until it becomes a job, which makes the storage it reads busy again. */
void poulsback_slab_complete(struct poulsback_slab *, uint64_t sequence);
/* Frees every empty slab. */
void poulsback_slab_trim(struct poulsback_slab *);
/* RECLAIM_BYTES is the kept storage that poulsback_slab_complete(COMPLETED) would release; REPORTED
 * is the last report. ROLLS counts allocations of a whole slab or more, as a stream uploader's next
 * buffer. The pot and apron fields are the resource domain's. */
struct poulsback_slab_stats {
    uint64_t kept_entries, kept_bytes, reclaim_bytes, live_entries, bos, bo_bytes;
    uint64_t allocs, frees, rolls, upload_bytes, completed, reported;
    uint64_t pot_hits, pot_rebuilds, apron_hits, apron_rebuilds, apron_bytes;
};
void poulsback_slab_note_upload(struct poulsback_slab *, uint64_t bytes);
void poulsback_slab_read_stats(const struct poulsback_slab *, uint64_t completed,
                               struct poulsback_slab_stats *);
bool poulsback_slab_busy(const struct poulsback_slab *, const struct poulsback_slab_entry *);
/* Before a CPU write of [offset, offset + bytes): replaces busy storage by new storage with every
 * byte outside the range and frees the old as poulsback_slab_free does. Those inside are zero with
 * ZERO, else whatever the space held before, of any buffer. Idle storage stays. A failure keeps
 * *entry. The reads of new storage are noted when the range is a part of it. */
int poulsback_slab_rename(struct poulsback_slab *, struct poulsback_slab_entry **entry,
                          uint64_t offset, uint64_t bytes, bool zero);
#endif
