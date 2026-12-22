// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_VIDEO_DRAW_H
#define POULSBACK_VIDEO_DRAW_H

/* The X-free part of a Render-program draw through the frame writer, shared by the DDX's Render and
 * Xv path (src/xorg/poulsback_render.c) and vaPutSurface's draw (src/va/va_draw.c). Each caller
 * keeps its own state, counters and the submit of its target. */

#include "poulsback_engine.h"
#include "poulsback_frame.h"
#include "sgx535_fs.h"
#include "sgx535_render.h"
#include <stdbool.h>
#include <stdint.h>

/* The vertex layout of every draw here: position xyzw, TC0 st, TC1 st. */
#define POULSBACK_VIDEO_DRAW_FLOATS 8u

/* Whether the variant's outputs, its texture reads counted as the fragment marks them in the
 * frame's texture mask, fit the pixel PDS program (SGX535_PIXEL_PDS_MAX_OUTPUTS). */
bool poulsback_video_pds_fits(const struct sgx535_fs_variant *);

/* KEY's program with EPILOGUE, compiled and linked; false when it does not fit the frame writer
 * (iterations, pixel PDS outputs, constants) or needs a second phase or writes no colour. */
bool poulsback_video_program(const struct sgx535_render_key *key,
                             const struct sgx535_fs_epilogue_key *epilogue,
                             struct sgx535_fs_variant *out);

/* The same for a program built as IR (its key and epilogue in IR). */
bool poulsback_video_program_ir(const struct sgx535_render_ir *ir, struct sgx535_fs_variant *out);

/* The window state of a WIDTH x HEIGHT target without depth. */
void poulsback_video_shape(uint32_t width, uint32_t height, poulsback_frame_shape *);

/* A constant the variant reads that is neither a literal nor a texture word: the caller's value
 * in *OUT, or false to refuse the draw. */
typedef bool (*poulsback_video_constant_fn)(void *user, const struct sgx535_fs_constant *,
                                            uint32_t *out);

/* What a fragment samples: the DOUTT0-2 of each sampler (WORDS[sampler]), the BOs read, and
 * CONSTANT for the constants that are neither literals nor texture words (USER its first
 * argument; NULL: none allowed). */
struct poulsback_video_sources {
    const uint32_t (*words)[3];
    uint32_t samplers;
    const uint32_t *bos;
    uint32_t bo_count;
    poulsback_video_constant_fn constant;
    void *user;
};

/* V's pixel state into F: its ISP words, iterations, textures and BOs from SRC, and CONSTANTS
 * (SGX535_FS_MAX_CONSTANTS words, zeroed then filled; F reads them, so they must outlive F). ID
 * names the program, GENERATION the state. False when SRC lacks a sampler or constant or has too
 * many BOs; F is then incomplete. */
bool poulsback_video_fragment(const struct sgx535_fs_variant *v, uint64_t id, uint32_t generation,
                              const struct poulsback_video_sources *src, uint32_t *constants,
                              struct poulsback_frame_fragment *f);

void poulsback_video_draw_init(const struct poulsback_frame_gpu_program *vertex,
                               const struct poulsback_frame_fragment *fragment,
                               struct poulsback_frame_gpu_draw *draw);

/* Room for COUNT quads of DRAW with shape S in the open frame (POULSBACK_PREPARE_NO_FIT when
 * they do not fit). */
int poulsback_video_prepare(struct poulsback_engine *, const poulsback_frame_shape *s,
                            const struct poulsback_frame_gpu_draw *draw, uint32_t count);

typedef void (*poulsback_video_vertices_fn)(void *user, uint32_t i,
                                            float out[6][POULSBACK_VIDEO_DRAW_FLOATS]);

/* The background load and COUNT quads of DRAW, six vertices each: the job then needs only its
 * submit. */
int poulsback_video_draws(struct poulsback_engine *, const poulsback_frame_shape *s,
                          struct poulsback_frame_gpu_draw *draw, uint32_t count,
                          poulsback_video_vertices_fn vertices, void *user);
/* The same without the background load, for quads that cover every pixel of the target with opaque
 * colour: a MONO8 or MONO16 target cannot be loaded as a B8G8R8A8 background. */
int poulsback_video_draws_covered(struct poulsback_engine *, const poulsback_frame_shape *s,
                                  struct poulsback_frame_gpu_draw *draw, uint32_t count,
                                  poulsback_video_vertices_fn vertices, void *user);
#endif
