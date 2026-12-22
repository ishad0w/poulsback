// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_CONTEXT_H
#define POULSBACK_CONTEXT_H
/* Constant buffer 0 in bytes, as the screen reports it per stage. A context binds up to the vertex
 * stage's size in either: st binds a fragment program's whole parameter list, state variables
 * included, which can pass the reported size. */
#define POULSBACK_VERTEX_UNIFORM_BYTES 65536U
#define POULSBACK_FRAGMENT_UNIFORM_BYTES 16384U
/* The aliased line width range in pixels: ISPA 31:28 holds the width - 1. A draw's width is clamped
 * to it. */
#define POULSBACK_LINE_WIDTH_MAX 16U
struct pipe_screen;
struct pipe_context;
/* NULL when the render client lacks the kernel's scene ABI or fences, for other create flags, or
 * without memory. A frame waits for a free slot without a deadline of its own: the kernel's job
 * timeout ends a hung job. */
struct pipe_context *poulsback_context_create(struct pipe_screen *, void *, unsigned);
#endif
