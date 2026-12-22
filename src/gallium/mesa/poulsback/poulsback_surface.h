// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SURFACE_H
#define POULSBACK_SURFACE_H
#include <stdbool.h>
#include <stdint.h>
struct pipe_screen;
struct pipe_framebuffer_state;
enum poulsback_mixed_framebuffer {
    POULSBACK_MIXED_NONE,
    POULSBACK_MIXED_HEIGHT, /* a height differs, no width: the attachments keep the frame's pitch */
    POULSBACK_MIXED_AXES    /* a width differs: the depth attachment keeps its own ZLS pitch */
};
/* The texture's format, or an sRGB texture's UNORM twin. */
struct pipe_surface;
bool poulsback_surface_format(const struct pipe_surface *s);
/* Whether surface S has a render form: its format on a target kind the context renders (a texture
 * in EMGD's layouts: a 1D or 2D level or a cube face; a stride image: 1D, 2D or rectangle). A
 * volume slice has one in the formats below. The framebuffer binder refuses a surface without one,
 * so its draws are skipped. */
bool poulsback_surface_form(const struct pipe_surface *s);
/* Whether a volume of this enum pipe_format renders into its slices. */
bool poulsback_surface_slice_format(unsigned format);
/* Colour and depth attachments of different sizes: the framebuffer is their intersection. */
enum poulsback_mixed_framebuffer poulsback_surface_mixed(const struct pipe_framebuffer_state *);
/* A depth attachment alone, within the frame's extent. The binder still validates its storage. */
bool poulsback_surface_depth_only(const struct pipe_framebuffer_state *);
/* Validates SRC and replaces DST's references; a failure leaves DST unchanged. The two may be the
 * same. -EOPNOTSUPP: a framebuffer that no frame renders. */
int poulsback_surface_framebuffer_set(struct pipe_screen *, struct pipe_framebuffer_state *dst,
                                      const struct pipe_framebuffer_state *src);
/* More than one colour target, all of one form (GL_FRONT_AND_BACK, GL_LEFT), which the context
 * binds and draws one at a time. */
bool poulsback_surface_fanout(const struct pipe_framebuffer_state *);
void poulsback_surface_fanout_target(const struct pipe_framebuffer_state *all, unsigned t,
                                     struct pipe_framebuffer_state *one);
unsigned poulsback_surface_fanout_clear(unsigned buffers, uint32_t colors, unsigned t,
                                        uint32_t *target_colors);
#endif
