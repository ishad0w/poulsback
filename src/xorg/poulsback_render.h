// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_RENDER_H
#define POULSBACK_RENDER_H

#include "poulsback_drv.h"
#include "poulsback_video_layout.h"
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

#endif
