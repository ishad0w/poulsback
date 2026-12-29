// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_CONTEXT_H
#define POULSBACK_CONTEXT_H
#include "pipe/p_screen.h"
/* Constant buffer 0 in bytes, as the screen reports it per stage. A context binds up to the vertex
 * stage's size in either: st binds a fragment program's whole parameter list, state variables
 * included, which can pass the reported size. */
#define POULSBACK_VERTEX_UNIFORM_BYTES 65536U
#define POULSBACK_FRAGMENT_UNIFORM_BYTES 16384U
/* The aliased line width range in pixels: ISPA 31:28 holds the width - 1. A draw's width is clamped
 * to it. */
#define POULSBACK_LINE_WIDTH_MAX 16U
/* The chip of the platforms before GMA 600. */
static inline bool poulsback_gma500(const struct pipe_screen *s)
{
    return s->caps.device_id == 0x8108 || s->caps.device_id == 0x8109;
}
/* NULL, with errno, for a screen without fences, for other create flags, or without memory or a
 * render. A frame waits for a free slot without a deadline of its own: the kernel's job timeout ends
 * a hung job. */
struct pipe_context *poulsback_context_create(struct pipe_screen *, void *, unsigned);
/* KEEP: the context's swaps store the window's depth, whatever its frames do with it. DROP: no test
 * of its program needs the depth of an earlier frame, so the swaps that may leave it out do so from
 * the first one on. Without either it learns that; KEEP goes ahead of DROP. */
void poulsback_context_swapped_depth(struct pipe_context *, bool keep, bool drop);
#endif
