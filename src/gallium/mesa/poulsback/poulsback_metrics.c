// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_metrics.h"
#include "poulsback_refuse.h"
#include "poulsback_resource.h"
#include "poulsback_slab.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* above every errno; slot 0 holds a refusal that is no errno */
#define REFUSAL_SLOTS 134u

/* swaps per gap window, and a gap that a user sees as a stop */
#define GAP_WINDOW 100u
#define STALL_US 100000u

static uint32_t refused[REFUSAL_SLOTS], skipped[POULSBACK_METRICS_SKIPS];

/* The log leaves out repeats, so the exit line gives the counts. */
static void refusals_at_exit(void)
{
    for (unsigned i = 0; i < REFUSAL_SLOTS; i++) {
        const uint32_t times = __atomic_load_n(&refused[i], __ATOMIC_RELAXED);
        if (times > 1u)
            fprintf(stderr, "poulsback: refused %u times with errno %u in this client\n", times, i);
    }
}
void poulsback_metrics_refused(int e)
{
    static unsigned armed;
    const unsigned slot = e < 0 && e > -(int)REFUSAL_SLOTS ? (unsigned)-e : 0u;
    __atomic_fetch_add(&refused[slot], 1u, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&armed, 1u, __ATOMIC_RELAXED))
        atexit(refusals_at_exit);
}
static const char *const skip_names[POULSBACK_METRICS_SKIPS] = {
    "skipped_draws", "skipped_clears",   "skipped_blits",
    "skipped_maps",  "programs_refused", "context_stops"};
/* The first SKIP_REASONS distinct pairs; later ones count only in their kind's total. The reason's
 * text is copied, since some lie in a refused program's own buffer. */
#define SKIP_REASONS 32u
static struct {
    uint8_t what;
    char why[96];
    uint32_t count;
} skip_reason[SKIP_REASONS];
static unsigned skip_reasons;
static pthread_mutex_t skip_lock = PTHREAD_MUTEX_INITIALIZER;
/* A skip names its reason in the log once per CSO, so the exit lines give the counts. */
static void skip_lines(FILE *f)
{
    for (unsigned i = 0; i < POULSBACK_METRICS_SKIPS; i++) {
        const uint32_t n = __atomic_load_n(&skipped[i], __ATOMIC_RELAXED);
        if (n)
            fprintf(f, "poulsback: %s %u in this client\n", skip_names[i], n);
    }
    /* other threads may still skip while atexit runs */
    pthread_mutex_lock(&skip_lock);
    for (unsigned i = 0; i < skip_reasons; i++)
        fprintf(f, "poulsback: %s %u: %s\n", skip_names[skip_reason[i].what], skip_reason[i].count,
                skip_reason[i].why);
    pthread_mutex_unlock(&skip_lock);
}
static void skips_at_exit(void)
{
    skip_lines(stderr);
}
void poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    static unsigned armed;
    unsigned i;
    __atomic_fetch_add(&skipped[what], 1u, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&armed, 1u, __ATOMIC_RELAXED))
        atexit(skips_at_exit);
    why = why ? why : "no reason";
    pthread_mutex_lock(&skip_lock);
    for (i = 0; i < skip_reasons; i++)
        if (skip_reason[i].what == what &&
            !strncmp(skip_reason[i].why, why, sizeof(skip_reason[i].why) - 1u))
            break;
    if (i == skip_reasons && i < SKIP_REASONS) {
        skip_reason[i].what = (uint8_t)what;
        snprintf(skip_reason[i].why, sizeof(skip_reason[i].why), "%s", why);
        skip_reasons++;
    }
    if (i < skip_reasons)
        skip_reason[i].count++;
    pthread_mutex_unlock(&skip_lock);
}
/* rendered as regions, and whole instead */
static uint32_t region_parts[2];
void poulsback_metrics_region(bool whole)
{
    const uint32_t n = __atomic_add_fetch(&region_parts[whole], 1u, __ATOMIC_RELAXED);
    if (whole)
        POULSBACK_TRACE("region frame part rendered whole, %u times\n", n);
}
static const char *const region_decline_names[POULSBACK_REGION_DECLINES] = {
    "colour", "zs_load", "mixed", "msaa", "twiddled", "offset", "pitch", "format"};
static uint32_t region_declined[POULSBACK_REGION_DECLINES];
void poulsback_metrics_region_declined(enum poulsback_metrics_region_decline why)
{
    const uint32_t n = __atomic_add_fetch(&region_declined[why], 1u, __ATOMIC_RELAXED);
    uint32_t power = 1u;
    while (power < n && power <= UINT32_MAX / 10u)
        power *= 10u;
    if (n == power)
        POULSBACK_TRACE("region frame part declined (%s), %u times\n", region_decline_names[why],
                        n);
}
/* rendered on the scratch, and kept on the attachment instead */
static uint32_t zfree_parts[2];
void poulsback_metrics_zfree(bool kept)
{
    __atomic_add_fetch(&zfree_parts[kept], 1u, __ATOMIC_RELAXED);
}
static uint32_t mixed_frames;
void poulsback_metrics_mixed_frame(void)
{
    __atomic_add_fetch(&mixed_frames, 1u, __ATOMIC_RELAXED);
}
#define TRUNCATED_NAMES 32u
static uint32_t loop_truncated;
static char truncated_name[TRUNCATED_NAMES][64];
static unsigned truncated_names;
static pthread_mutex_t truncated_lock = PTHREAD_MUTEX_INITIALIZER;
void poulsback_metrics_loop_truncated(const char *program)
{
    unsigned i;
    __atomic_add_fetch(&loop_truncated, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&truncated_lock);
    for (i = 0; i < truncated_names; i++)
        if (!strncmp(truncated_name[i], program, sizeof(truncated_name[i]) - 1u))
            break;
    if (i == truncated_names && i < TRUNCATED_NAMES) {
        snprintf(truncated_name[i], sizeof(truncated_name[i]), "%s", program);
        truncated_names++;
        fprintf(stderr,
                "poulsback: loop truncated at its round cap: %s (counted in loop_truncated)\n",
                program);
    }
    pthread_mutex_unlock(&truncated_lock);
}
static uint32_t loop_unwitnessed;
void poulsback_metrics_loop_unwitnessed(void)
{
    __atomic_add_fetch(&loop_unwitnessed, 1u, __ATOMIC_RELAXED);
}
static uint32_t work_given_up;
void poulsback_metrics_work_given_up(void)
{
    __atomic_add_fetch(&work_given_up, 1u, __ATOMIC_RELAXED);
}
/* holds taken, deleted bytes */
static uint32_t texture_room[2];
void poulsback_metrics_texture_room(bool deleted)
{
    __atomic_add_fetch(&texture_room[deleted], 1u, __ATOMIC_RELAXED);
}
static uint64_t renames[POULSBACK_METRICS_RENAMES], renamed_bytes;
void poulsback_metrics_rename(enum poulsback_metrics_rename outcome, uint64_t bytes)
{
    __atomic_fetch_add(&renames[outcome], 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&renamed_bytes, bytes, __ATOMIC_RELAXED);
}
static void count_copy(uint64_t *copies, uint64_t *copied, uint64_t bytes)
{
    if (!poulsback_metrics_active())
        return;
    __atomic_fetch_add(copies, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(copied, bytes, __ATOMIC_RELAXED);
}
static uint64_t shadow_copies, shadow_copy_bytes;
void poulsback_metrics_shadow_copy(uint64_t bytes)
{
    count_copy(&shadow_copies, &shadow_copy_bytes, bytes);
}
static uint64_t texture_moves[2], texture_moved_bytes[2];
void poulsback_metrics_texture_move(bool back, uint64_t bytes)
{
    count_copy(&texture_moves[back], &texture_moved_bytes[back], bytes);
}
static uint64_t target_copies, target_copy_bytes;
void poulsback_metrics_target_copy(uint64_t bytes)
{
    count_copy(&target_copies, &target_copy_bytes, bytes);
}
static uint64_t boxes[POULSBACK_METRICS_BOXES], box_vertices;
void poulsback_metrics_box(enum poulsback_metrics_box outcome, uint32_t units, uint32_t vertices)
{
    if (!poulsback_metrics_active())
        return;
    __atomic_fetch_add(&boxes[outcome], units, __ATOMIC_RELAXED);
    __atomic_fetch_add(&box_vertices, vertices, __ATOMIC_RELAXED);
}
static uint64_t biases[POULSBACK_METRICS_BIASES];
void poulsback_metrics_bias(enum poulsback_metrics_bias outcome, uint32_t units)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&biases[outcome], units, __ATOMIC_RELAXED);
}
static uint64_t opens[POULSBACK_METRICS_OPENS];
void poulsback_metrics_open(enum poulsback_metrics_open what)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&opens[what], 1u, __ATOMIC_RELAXED);
}
static uint64_t colour_loads[POULSBACK_METRICS_LOADS];
void poulsback_metrics_colour_load(enum poulsback_metrics_load what)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&colour_loads[what], 1u, __ATOMIC_RELAXED);
}
static uint64_t chained_draws, fog_draws, fog_byte_draws;
void poulsback_metrics_fog(uint32_t draws, bool bytes)
{
    if (poulsback_metrics_active()) {
        __atomic_fetch_add(&fog_draws, draws, __ATOMIC_RELAXED);
        if (bytes)
            __atomic_fetch_add(&fog_byte_draws, draws, __ATOMIC_RELAXED);
    }
}
static uint64_t mask_changes, mask_objects, mask_pixels;
void poulsback_metrics_mask(uint32_t changes, uint32_t objects, uint64_t pixels)
{
    if (poulsback_metrics_active()) {
        __atomic_fetch_add(&mask_changes, changes, __ATOMIC_RELAXED);
        __atomic_fetch_add(&mask_objects, objects, __ATOMIC_RELAXED);
        __atomic_fetch_add(&mask_pixels, pixels, __ATOMIC_RELAXED);
    }
}
void poulsback_metrics_chained(uint32_t draws)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&chained_draws, draws, __ATOMIC_RELAXED);
}
static uint64_t fold_generic;
void poulsback_metrics_fold_generic(void)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&fold_generic, 1u, __ATOMIC_RELAXED);
}
static uint64_t kept_stores, kept_draws;
void poulsback_metrics_kept(bool again)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(again ? &kept_draws : &kept_stores, 1u, __ATOMIC_RELAXED);
}
static uint64_t compiles[POULSBACK_METRICS_COMPILES];
void poulsback_metrics_compiled(enum poulsback_metrics_compile what)
{
    if (poulsback_metrics_active())
        __atomic_fetch_add(&compiles[what], 1u, __ATOMIC_RELAXED);
}
static uint64_t gpu_draws, gpu_vertices;
static uint64_t stage_ns[POULSBACK_METRICS_STAGES], stage_calls[POULSBACK_METRICS_STAGES];
void poulsback_metrics_draws(uint32_t draws, uint32_t vertices)
{
    if (!poulsback_metrics_active())
        return;
    __atomic_fetch_add(&gpu_draws, draws, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gpu_vertices, vertices, __ATOMIC_RELAXED);
}
/* [format][0]: every sampled unit; [format][1]: those the USE filters */
static uint64_t sampled_draws[POULSBACK_METRICS_TEXFORMATS][2],
    sampled_vertices[POULSBACK_METRICS_TEXFORMATS][2];
void poulsback_metrics_sampled(uint32_t format, bool use_filter, uint32_t draws, uint32_t vertices)
{
    if (!poulsback_metrics_active())
        return;
    for (unsigned k = 0; k <= (use_filter ? 1u : 0u); k++) {
        __atomic_fetch_add(&sampled_draws[format][k], draws, __ATOMIC_RELAXED);
        __atomic_fetch_add(&sampled_vertices[format][k], vertices, __ATOMIC_RELAXED);
    }
}
uint64_t poulsback_metrics_clock(void)
{
    struct timespec t;
    if (!poulsback_metrics_active())
        return 0;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
void poulsback_metrics_elapsed(enum poulsback_metrics_stage stage, uint64_t start)
{
    const uint64_t end = start ? poulsback_metrics_clock() : 0;
    if (!start || end < start)
        return;
    __atomic_fetch_add(&stage_ns[stage], end - start, __ATOMIC_RELAXED);
    __atomic_fetch_add(&stage_calls[stage], 1u, __ATOMIC_RELAXED);
}
/* all swaps of the client's contexts, under lock */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t frames, last_us, worst_us, stalls;
static uint32_t gaps[GAP_WINDOW];
static unsigned gap_count;

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static void note_swap(uint64_t now)
{
    if (frames++) {
        const uint64_t gap = now - last_us;
        gaps[gap_count++ % GAP_WINDOW] = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
        worst_us = gap > worst_us ? gap : worst_us;
        stalls += gap >= STALL_US;
    }
    last_us = now;
}
static int compare_gaps(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
/* The window's largest gap and its 99th percentile, nearest rank; sorts the window. */
static void window_gaps(uint32_t *worst, uint32_t *p99)
{
    const unsigned n = gap_count < GAP_WINDOW ? gap_count : GAP_WINDOW;
    *worst = *p99 = 0;
    if (!n)
        return;
    qsort(gaps, n, sizeof(gaps[0]), compare_gaps);
    *worst = gaps[n - 1u];
    *p99 = gaps[(n * 99u + 99u) / 100u - 1u];
}
/* the sample's file, under lock; -1 when off or failed */
static int output = -1;
static pid_t output_pid;
/* The live screens, the latest bound last; past BOUND_MAX the oldest is dropped. The final sample
 * reads the latest. */
#define BOUND_MAX 4u
static struct pipe_screen *bound[BOUND_MAX];
static unsigned bound_count;
static void bound_remove(struct pipe_screen *screen)
{
    for (unsigned i = 0; i < bound_count; i++)
        if (bound[i] == screen) {
            memmove(&bound[i], &bound[i + 1], (bound_count - i - 1u) * sizeof(bound[0]));
            bound_count--;
            return;
        }
}

int poulsback_metrics_state = -1;
bool poulsback_metrics_on(void)
{
    if (__atomic_load_n(&poulsback_metrics_state, __ATOMIC_RELAXED) < 0) {
        const char *path = secure_getenv("POULSBACK_METRICS");
        __atomic_store_n(&poulsback_metrics_state, path && *path, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&poulsback_metrics_state, __ATOMIC_RELAXED) > 0;
}
#define KEY(name) "\"" name "\":%" PRIu64 ","
/* A line cannot fill up with today's keys; if it did, it would be cut off. */
#define APPEND(...)                                                                                \
    (*used +=                                                                                      \
     (size_t)snprintf(line + *used, *used < LINE_BYTES ? LINE_BYTES - *used : 0u, __VA_ARGS__))
#define LINE_BYTES 8192u

static void append_buffers(char *line, size_t *used, const struct poulsback_slab_stats *b)
{
    APPEND(KEY("slab_kept_entries") KEY("slab_kept_bytes") KEY("slab_reclaim_bytes"),
           b->kept_entries, b->kept_bytes, b->reclaim_bytes);
    APPEND(KEY("slab_live_entries") KEY("slab_bos") KEY("slab_bo_bytes") KEY("slab_allocs")
               KEY("slab_frees") KEY("slab_rolls") KEY("upload_bytes") KEY("ws_completed_seq")
                   KEY("slab_completed_seq") KEY("pot_hits") KEY("pot_rebuilds"),
           b->live_entries, b->bos, b->bo_bytes, b->allocs, b->frees, b->rolls, b->upload_bytes,
           b->completed, b->reported, b->pot_hits, b->pot_rebuilds);
    APPEND(KEY("apron_hits") KEY("apron_rebuilds") KEY("apron_bytes"), b->apron_hits,
           b->apron_rebuilds, b->apron_bytes);
}
/* COUNT[i] as the key PREFIX NAMES[i] */
static void append_named(char *line, size_t *used, const char *prefix, const char *const *names,
                         const uint32_t *count, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        APPEND("\"%s%s\":%u,", prefix, names[i], __atomic_load_n(&count[i], __ATOMIC_RELAXED));
}
static void append_pair(char *line, size_t *used, const char *taken, const char *whole,
                        const uint32_t count[2])
{
    APPEND("\"%s\":%u,\"%s\":%u,", taken, __atomic_load_n(&count[0], __ATOMIC_RELAXED), whole,
           __atomic_load_n(&count[1], __ATOMIC_RELAXED));
}
static void append_refusals(char *line, size_t *used)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < REFUSAL_SLOTS; i++) {
        const uint32_t n = __atomic_load_n(&refused[i], __ATOMIC_RELAXED);
        total += n;
        if (n)
            APPEND("\"refused_e%u\":%u,", i, n);
    }
    APPEND(KEY("refused_total"), total);
    append_named(line, used, "", skip_names, skipped, POULSBACK_METRICS_SKIPS);
    append_pair(line, used, "region_parts", "region_whole", region_parts);
    append_named(line, used, "region_declined_", region_decline_names, region_declined,
                 POULSBACK_REGION_DECLINES);
    append_pair(line, used, "zfree_parts", "zfree_whole", zfree_parts);
    append_pair(line, used, "texture_room_holds", "texture_room_deleted", texture_room);
    APPEND("\"mixed_frames\":%u,", __atomic_load_n(&mixed_frames, __ATOMIC_RELAXED));
    APPEND("\"loop_truncated\":%u,", __atomic_load_n(&loop_truncated, __ATOMIC_RELAXED));
    APPEND("\"loop_unwitnessed\":%u,", __atomic_load_n(&loop_unwitnessed, __ATOMIC_RELAXED));
    APPEND("\"work_given_up\":%u,", __atomic_load_n(&work_given_up, __ATOMIC_RELAXED));
}
static void append_pairs(char *line, size_t *used, const char *first, const char *second,
                         const char *const *names, const uint64_t *a, const uint64_t *b, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        APPEND("\"%s%s\":%" PRIu64 ",\"%s%s\":%" PRIu64 ",", first, names[i],
               __atomic_load_n(&a[i], __ATOMIC_RELAXED), second, names[i],
               __atomic_load_n(&b[i], __ATOMIC_RELAXED));
}
static void append_counts(char *line, size_t *used, const char *const *names,
                          const uint64_t *counters, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        APPEND("\"%s\":%" PRIu64 ",", names[i], __atomic_load_n(&counters[i], __ATOMIC_RELAXED));
}
static void append_routes(char *line, size_t *used)
{
    static const char *const stages[POULSBACK_METRICS_STAGES] = {"vertex_gpu", "frame_writer",
                                                                 "upload", "fs_fold"};
    APPEND(KEY("draws_gpu") KEY("vertices_gpu"), __atomic_load_n(&gpu_draws, __ATOMIC_RELAXED),
           __atomic_load_n(&gpu_vertices, __ATOMIC_RELAXED));
    append_pairs(line, used, "cpu_ns_", "cpu_calls_", stages, stage_ns, stage_calls,
                 POULSBACK_METRICS_STAGES);
    static const char *const outcomes[POULSBACK_METRICS_RENAMES] = {
        "texture_renames",    "rename_flush_busy",  "rename_flush_size", "rename_flush_transfer",
        "rename_flush_alloc", "rename_flush_other", "shadow_retires"};
    append_counts(line, used, outcomes, renames, POULSBACK_METRICS_RENAMES);
    APPEND(KEY("texture_renamed_bytes"), __atomic_load_n(&renamed_bytes, __ATOMIC_RELAXED));
    APPEND(KEY("shadow_copies") KEY("shadow_copy_bytes"),
           __atomic_load_n(&shadow_copies, __ATOMIC_RELAXED),
           __atomic_load_n(&shadow_copy_bytes, __ATOMIC_RELAXED));
    static const char *const moves[2] = {"texture_moves", "texture_returns"},
                             *const moved[2] = {"texture_moved_bytes", "texture_returned_bytes"};
    append_counts(line, used, moves, texture_moves, 2);
    append_counts(line, used, moved, texture_moved_bytes, 2);
    APPEND(KEY("target_copies") KEY("target_copy_bytes"),
           __atomic_load_n(&target_copies, __ATOMIC_RELAXED),
           __atomic_load_n(&target_copy_bytes, __ATOMIC_RELAXED));
    static const char *const box[POULSBACK_METRICS_BOXES] = {
        "box_taken",   "box_program", "box_data",    "box_cap",
        "box_outside", "box_link",    "box_declined"};
    append_counts(line, used, box, boxes, POULSBACK_METRICS_BOXES);
    APPEND(KEY("box_vertices"), __atomic_load_n(&box_vertices, __ATOMIC_RELAXED));
    static const char *const bias[POULSBACK_METRICS_BIASES] = {"bias_vertex", "bias_none",
                                                               "bias_link", "bias_map"};
    append_counts(line, used, bias, biases, POULSBACK_METRICS_BIASES);
    static const char *const open[POULSBACK_METRICS_OPENS] = {"open_joins",
                                                              "open_kept",
                                                              "open_vb_absorbed",
                                                              "open_vb_closed_buffers",
                                                              "open_vb_closed_stride",
                                                              "open_vb_closed_back",
                                                              "open_vb_closed_span",
                                                              "open_map_kept",
                                                              "open_map_closed_usage",
                                                              "open_map_closed_overlap",
                                                              "open_join_closed_transfer",
                                                              "fetch_beside_map",
                                                              "fetch_refused_usage",
                                                              "fetch_refused_overlap"};
    append_counts(line, used, open, opens, POULSBACK_METRICS_OPENS);
    static const char *const load[POULSBACK_METRICS_LOADS] = {
        "colour_loads_draw", "colour_loads_sampled", "colour_loads_covered"};
    append_counts(line, used, load, colour_loads, POULSBACK_METRICS_LOADS);
    APPEND(KEY("colour_chained_draws"), __atomic_load_n(&chained_draws, __ATOMIC_RELAXED));
    APPEND(KEY("mask_changes"), __atomic_load_n(&mask_changes, __ATOMIC_RELAXED));
    APPEND(KEY("mask_objects"), __atomic_load_n(&mask_objects, __ATOMIC_RELAXED));
    APPEND(KEY("mask_pixels"), __atomic_load_n(&mask_pixels, __ATOMIC_RELAXED));
    APPEND(KEY("fog_draws"), __atomic_load_n(&fog_draws, __ATOMIC_RELAXED));
    APPEND(KEY("fog_byte_draws"), __atomic_load_n(&fog_byte_draws, __ATOMIC_RELAXED));
    static const char *const compiled[POULSBACK_METRICS_COMPILES] = {"fs_body_compiles", "vs_links",
                                                                     "fs_fold_compiles"};
    append_counts(line, used, compiled, compiles, POULSBACK_METRICS_COMPILES);
    APPEND(KEY("kept_stores") KEY("kept_draws"), __atomic_load_n(&kept_stores, __ATOMIC_RELAXED),
           __atomic_load_n(&kept_draws, __ATOMIC_RELAXED));
    APPEND(KEY("fs_fold_generic"), __atomic_load_n(&fold_generic, __ATOMIC_RELAXED));
    /* only the formats that some draw sampled */
    for (unsigned f = 0; f < POULSBACK_METRICS_TEXFORMATS; f++)
        if (__atomic_load_n(&sampled_draws[f][0], __ATOMIC_RELAXED))
            APPEND("\"sampled_draws_f%u\":%" PRIu64 ",\"sampled_vertices_f%u\":%" PRIu64
                   ",\"use_filter_draws_f%u\":%" PRIu64 ",\"use_filter_vertices_f%u\":%" PRIu64 ",",
                   f, __atomic_load_n(&sampled_draws[f][0], __ATOMIC_RELAXED), f,
                   __atomic_load_n(&sampled_vertices[f][0], __ATOMIC_RELAXED), f,
                   __atomic_load_n(&sampled_draws[f][1], __ATOMIC_RELAXED), f,
                   __atomic_load_n(&sampled_vertices[f][1], __ATOMIC_RELAXED));
}
/* One JSON line. Under lock; it empties the gap window. */
static size_t format_sample(char *line, struct pipe_screen *screen, uint64_t now, bool final)
{
    size_t storage = 0, *used = &storage;
    struct poulsback_slab_stats b;
    uint32_t worst, p99;
    window_gaps(&worst, &p99);
    gap_count = 0;
    APPEND("{" KEY("frame") KEY("t_us") "\"pid\":%ld,", frames, now, (long)getpid());
    if (screen && poulsback_resource_buffer_counts(screen, &b))
        append_buffers(line, used, &b);
    append_refusals(line, used);
    if (poulsback_metrics_active())
        append_routes(line, used);
    APPEND(KEY("frame_worst_gap_us") "\"frame_window_worst_us\":%u,\"frame_gap_p99_us\":%u," KEY(
               "frame_stalls") "\"final\":%d}\n",
           worst_us, worst, p99, stalls, final);
    return storage < LINE_BYTES ? storage : LINE_BYTES - 1u;
}
static void write_sample(struct pipe_screen *screen, bool final)
{
    char line[LINE_BYTES];
    size_t bytes;
    if (output < 0 || output_pid != getpid())
        return;
    bytes = format_sample(line, screen, now_us(), final);
    if (write(output, line, bytes) != (ssize_t)bytes) {
        close(output);
        output = -1;
    }
}
static void sample_at_exit(void)
{
    pthread_mutex_lock(&lock);
    write_sample(bound_count ? bound[bound_count - 1u] : NULL, true);
    pthread_mutex_unlock(&lock);
}
/* Once per process; a client that cannot have a file runs unmeasured. */
static void open_output(void)
{
    static bool opened;
    char path[4096];
    /* not in a setuid process, since the file is made where the caller names */
    const char *base = secure_getenv("POULSBACK_METRICS");
    if (opened || !base)
        return;
    opened = true;
    output_pid = getpid();
    if ((size_t)snprintf(path, sizeof(path), "%s.%ld", base, (long)output_pid) >= sizeof(path))
        return;
    output = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (output < 0)
        fprintf(stderr, "poulsback: metrics file %s: %s\n", path, strerror(errno));
    else
        atexit(sample_at_exit);
}
void poulsback_metrics_bind(struct pipe_screen *screen, bool alive)
{
    if (!poulsback_metrics_on())
        return;
    pthread_mutex_lock(&lock);
    bound_remove(screen);
    if (alive) {
        if (bound_count == BOUND_MAX)
            bound_remove(bound[0]);
        bound[bound_count++] = screen;
        open_output();
    }
    pthread_mutex_unlock(&lock);
}
void poulsback_metrics_swap(struct pipe_screen *screen)
{
    pthread_mutex_lock(&lock);
    note_swap(now_us());
    if (frames % GAP_WINDOW == 0)
        write_sample(screen, false);
    pthread_mutex_unlock(&lock);
}
void poulsback_metrics_sample(struct pipe_screen *screen)
{
    if (!poulsback_metrics_on())
        return;
    pthread_mutex_lock(&lock);
    write_sample(screen, false);
    pthread_mutex_unlock(&lock);
}
