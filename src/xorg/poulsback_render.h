// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_RENDER_H
#define POULSBACK_RENDER_H

#include "poulsback_drv.h"
#include "poulsback_video_layout.h"
#include "../../include/uapi/poulsback/poulsback_exec_uapi.h"
#include "exa.h"

Bool poulsback_render_init(struct poulsback *, ExaDriverPtr);
void poulsback_render_capture_fb(struct poulsback *, ScreenPtr);
void poulsback_render_screen_init(struct poulsback *, ScreenPtr);
void poulsback_render_close(struct poulsback *);
/* Draws QUADS of an Xv frame onto TARGET from the PLANES its video SOURCE reads, decoded with
 * MATRIX (enum sgx535_render_matrix). Returns how many leading quads were drawn (0: refused, and
 * the CPU cannot draw them) and adds the GPU jobs accepted to *JOBS. */
uint32_t poulsback_render_video(struct poulsback *, uint8_t source, uint8_t matrix,
                                PixmapPtr const planes[POULSBACK_VIDEO_PLANES], PixmapPtr target,
                                const struct poulsback_video_quad *, uint32_t count,
                                unsigned long *jobs);
/* Whether the 3D core CORE can draw on PIXMAP, whose record is the third argument. */
Bool poulsback_render_target_fits(enum sgx_use_core core, PixmapPtr,
                                  const struct poulsback_pixmap *);
/* The copies OPS (GXcopy, inside both pixmaps) from SRC to DST by the 3D core, in their order. X's
 * open job is closed or the caller's own. Returns how many leading ones nobody has to draw any
 * more: the rest are known not to be submitted. After an unknown result that is all of them. Adds
 * the GPU jobs accepted to *JOBS. */
uint32_t poulsback_render_copy(struct poulsback *, PixmapPtr src, PixmapPtr dst,
                               const struct poulsback_2d_op *ops, uint32_t count,
                               unsigned long *jobs);
/* The same for the fills OPS of DST, all with the first one's pixel and GXcopy. */
uint32_t poulsback_render_fill(struct poulsback *, PixmapPtr dst, const struct poulsback_2d_op *ops,
                               uint32_t count, unsigned long *jobs);
/* Waits for the 3D core's jobs of X. TRUE when one failed or may have, which is the GPU's loss. */
Bool poulsback_render_jobs_failed(struct poulsback *);

#endif
