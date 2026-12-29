// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Run metrics (docs/development/diagnostics.md#run-metrics has every key). Counters are plain and
 * process-wide, and may be bumped from any thread. A sample queries no fence, waits for nothing and
 * reports no job completion, so a measured client reclaims what an unmeasured one does. Refusals
 * are counted through poulsback_refuse.h. */
#ifndef POULSBACK_METRICS_H
#define POULSBACK_METRICS_H
#include <stdbool.h>
#include <stdint.h>
struct pipe_screen;

enum poulsback_metrics_skip {
    POULSBACK_METRICS_DRAW,
    POULSBACK_METRICS_CLEAR,
    POULSBACK_METRICS_BLIT,
    POULSBACK_METRICS_MAP, /* of a texture */
    POULSBACK_METRICS_PROGRAM,
    POULSBACK_METRICS_CONTEXT_STOP,
    POULSBACK_METRICS_SKIPS
};
/* One skip for the reason WHY, NULL when it has none. */
void poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
/* A frame part asked to render as its drawn region; WHOLE: it was rendered at the whole extent. */
void poulsback_metrics_region(bool whole);
/* Why a part with a drawn box smaller than its target was not asked to render as a region: the
 * first condition it failed. */
enum poulsback_metrics_region_decline {
    POULSBACK_REGION_DECLINE_COLOUR,  /* it did not begin from the target's colour */
    POULSBACK_REGION_DECLINE_ZS_LOAD, /* its depth or stencil would need a load */
    POULSBACK_REGION_DECLINE_MIXED,
    POULSBACK_REGION_DECLINE_MSAA,
    POULSBACK_REGION_DECLINE_TWIDDLED,
    POULSBACK_REGION_DECLINE_OFFSET, /* a target away from its storage's base */
    POULSBACK_REGION_DECLINE_PITCH,  /* attachments of different pitches */
    POULSBACK_REGION_DECLINE_FORMAT, /* not BGRA8 */
    POULSBACK_REGION_DECLINES
};
void poulsback_metrics_region_declined(enum poulsback_metrics_region_decline);
/* A Z-free part; KEPT: it kept its attachment instead of the engine's scratch. */
void poulsback_metrics_zfree(bool kept);
/* A mixed framebuffer's frame, counted when its last job is published. */
void poulsback_metrics_mixed_frame(void);
/* A draw whose loop cap cut a loop short. Only the first report of each of the first 32 programs
 * writes a stderr line. */
void poulsback_metrics_loop_truncated(const char *program);
/* A fragment body or a draw without the truncation witness its unknown loop bound asked for: its
 * cut loops go unreported. */
void poulsback_metrics_loop_unwitnessed(void);
/* A draw that left its work on uniforms to the fragment program, for a value whose result the CPU
 * does not know to the bit. */
void poulsback_metrics_work_given_up(void);
/* The open frame ended because it had no room for a new texture: its holds were taken, or DELETED,
 * the deleted textures it samples passed their bound. */
void poulsback_metrics_texture_room(bool deleted);
/* Whether POULSBACK_METRICS is set; only then does the driver take a clock or write a file. */
bool poulsback_metrics_on(void);
/* poulsback_metrics_on for hot paths. The counters from here on are kept only while it is true,
 * unless their caller counts anyway (poulsback_metrics_rename). */
extern int poulsback_metrics_state;
static inline bool poulsback_metrics_active(void)
{
    const int state = __atomic_load_n(&poulsback_metrics_state, __ATOMIC_RELAXED);
    return __builtin_expect(state > 0, 0) || (state < 0 && poulsback_metrics_on());
}

/* DRAWS are accepted subdraws, and VERTICES those the frame receives. */
void poulsback_metrics_draws(uint32_t draws, uint32_t vertices);
/* One fragment texture unit that an accepted draw samples; FORMAT is its hardware format (DOUTT1
 * 28:24). USE_FILTER: the program blends nearest reads itself (sgx535_fs_sampler.linear). */
#define POULSBACK_METRICS_TEXFORMATS 32u
void poulsback_metrics_sampled(uint32_t format, bool use_filter, uint32_t draws, uint32_t vertices);
/* CPU time in a stage, from a start read with poulsback_metrics_clock(); a start of 0 adds
 * nothing. */
enum poulsback_metrics_stage {
    POULSBACK_METRICS_NS_VERTEX_GPU,   /* a draw's preparation */
    POULSBACK_METRICS_NS_FRAME_WRITER, /* a frame's close and submission */
    POULSBACK_METRICS_NS_UPLOAD,       /* buffer and texture subdata, and other unmaps */
    POULSBACK_METRICS_NS_FS_FOLD,      /* a uniform-value variant's compile */
    POULSBACK_METRICS_STAGES
};
/* A write into a texture the open frame samples: renamed, its shadow given up, or the frame flushed
 * for the reason named
 * (docs/internals/mesa/resources.md#cpu-maps-of-textures-in-the-open-frame). */
enum poulsback_metrics_rename {
    POULSBACK_METRICS_RENAMED,
    /* a queued job writes or copies it, a slice owns it, or another context's open frame or copy
     * not yet submitted writes it */
    POULSBACK_METRICS_RENAME_BUSY,
    POULSBACK_METRICS_RENAME_SIZE,     /* over 1 MiB, or past the frame's rename budget */
    POULSBACK_METRICS_RENAME_TRANSFER, /* a transfer is open on it */
    POULSBACK_METRICS_RENAME_ALLOC,    /* no new storage without a wait */
    POULSBACK_METRICS_RENAME_OTHER, /* not private colour storage, or a failed copy or fence query */
    POULSBACK_METRICS_SHADOW_RETIRED, /* the frame held only its shadow: written in place */
    POULSBACK_METRICS_RENAMES
};
void poulsback_metrics_rename(enum poulsback_metrics_rename, uint64_t bytes);
/* A shadow that a submitted job samples, copied whole before parts of it are rewritten. */
void poulsback_metrics_shadow_copy(uint64_t bytes);
/* A colour level without target words, loaded into or stored from its stride image. */
void poulsback_metrics_target_copy(uint64_t bytes);
/* a texture's storage moved to write-combined memory, or BACK to write-back memory */
void poulsback_metrics_texture_move(bool back, uint64_t bytes);
/* The verdict for UNITS fragment units
 * (docs/internals/mesa/resources.md#npot-repeat-inside-the-box and
 * #npot-chain-within-one-period); VERTICES are those the scans read. A draw that is prepared again,
 * with another variant or viewport, counts here and in poulsback_metrics_bias again. */
enum poulsback_metrics_box {
    POULSBACK_METRICS_BOX_TAKEN,
    POULSBACK_METRICS_BOX_PROGRAM, /* a read, the varying or the vertex program is not a copy */
    POULSBACK_METRICS_BOX_DATA,    /* an element format, divisor or buffer the scan cannot read */
    POULSBACK_METRICS_BOX_CAP,     /* more vertices, or a container's indices, than are read */
    POULSBACK_METRICS_BOX_OUTSIDE,
    POULSBACK_METRICS_BOX_LINK,     /* the biased vertex program does not link */
    POULSBACK_METRICS_BOX_DECLINED, /* TAKEN before, and the call then drawn with the wrap */
    POULSBACK_METRICS_BOXES
};
void poulsback_metrics_box(enum poulsback_metrics_box, uint32_t units, uint32_t vertices);
/* How UNITS fragment units took the linear coordinate bias
 * (docs/internals/mesa/resources.md#linear-coordinate-bias): VERTEX in the varying, NONE not at
 * all, LINK not, as the biased program does not link, MAP in USE. */
enum poulsback_metrics_bias {
    POULSBACK_METRICS_BIAS_VERTEX,
    POULSBACK_METRICS_BIAS_NONE,
    POULSBACK_METRICS_BIAS_LINK,
    POULSBACK_METRICS_BIAS_MAP,
    POULSBACK_METRICS_BIASES
};
void poulsback_metrics_bias(enum poulsback_metrics_bias, uint32_t units);
/* What happened to the open calls (docs/internals/mesa/draw-state.md#open-calls). JOINED, KEPT,
 * VB_ABSORBED and MAP_KEPT leave them open; the others end them, for the reason named, or keep a
 * call from joining. FETCH_*: a vertex fetch beside open transfers, served or refused
 * (poulsback_resource_buffer_fetch). */
enum poulsback_metrics_open {
    POULSBACK_METRICS_OPEN_JOINED,
    POULSBACK_METRICS_OPEN_KEPT,
    POULSBACK_METRICS_OPEN_VB_ABSORBED,
    POULSBACK_METRICS_OPEN_VB_BUFFERS,
    POULSBACK_METRICS_OPEN_VB_STRIDE,
    POULSBACK_METRICS_OPEN_VB_BACK,
    POULSBACK_METRICS_OPEN_VB_SPAN,
    POULSBACK_METRICS_OPEN_MAP_KEPT,
    POULSBACK_METRICS_OPEN_MAP_USAGE,
    POULSBACK_METRICS_OPEN_MAP_OVERLAP,
    POULSBACK_METRICS_OPEN_JOIN_TRANSFER,
    POULSBACK_METRICS_FETCH_BESIDE,
    POULSBACK_METRICS_FETCH_USAGE,
    POULSBACK_METRICS_FETCH_OVERLAP,
    POULSBACK_METRICS_OPENS
};
void poulsback_metrics_open(enum poulsback_metrics_open);
/* Draw-mask changes, once emitted: their mask objects and the pixels those cover. */
void poulsback_metrics_mask(uint32_t changes, uint32_t objects, uint64_t pixels);
/* How a frame part got its colour; COVERED: no load, as its first draw writes every pixel
 * (docs/internals/mesa/frames.md#covering-first-draw). */
enum poulsback_metrics_load {
    POULSBACK_METRICS_LOAD_DRAW,
    POULSBACK_METRICS_LOAD_SAMPLED,
    POULSBACK_METRICS_LOAD_COVERED,
    POULSBACK_METRICS_LOADS
};
void poulsback_metrics_colour_load(enum poulsback_metrics_load);
/* draws whose pixel program packs COL0 under a chained colour word (poulsback_fragment_chained) */
void poulsback_metrics_chained(uint32_t draws);
/* Draws with GL's fog after the colour (poulsback_fragment_fog); BYTES: blended in bytes. */
void poulsback_metrics_fog(uint32_t draws, bool bytes);
/* Backend compiles on the draw path: a fragment body (two when it also tries its packed form) or an
 * attempt to link a vertex program. None after warm-up means the caches hold the client's
 * states. */
enum poulsback_metrics_compile {
    POULSBACK_METRICS_FS_BODY,
    POULSBACK_METRICS_VS_LINK,
    POULSBACK_METRICS_FS_FOLD,
    POULSBACK_METRICS_COMPILES
};
void poulsback_metrics_compiled(enum poulsback_metrics_compile);
/* A draw that runs its program because the uniform-value variant was over the compile budget or
 * refused, or because its value is new and not the program's first. Where the program is refused,
 * too, such a draw is skipped and counts as well. */
void poulsback_metrics_fold_generic(void);
/* A draw's resolved state was stored for later draws; or (AGAIN) a draw took a stored one's. */
void poulsback_metrics_kept(bool again);
uint64_t poulsback_metrics_clock(void);
void poulsback_metrics_elapsed(enum poulsback_metrics_stage, uint64_t start);
/* A context of SCREEN exists, which opens the client's file; or (ALIVE false) SCREEN goes away. */
void poulsback_metrics_bind(struct pipe_screen *, bool alive);
/* A client's frame has ended; every hundredth writes a sample. */
void poulsback_metrics_swap(struct pipe_screen *);
/* Writes a sample, when a context goes away. */
void poulsback_metrics_sample(struct pipe_screen *);
#endif
