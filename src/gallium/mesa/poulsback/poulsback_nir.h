// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_NIR_H
#define POULSBACK_NIR_H
#include <stdbool.h>
#include <stdint.h>
struct pipe_screen;
struct nir_shader;
/* The compiler options, which have static lifetime. Not the API's or the screen's caps. */
void poulsback_nir_screen_init(struct pipe_screen *);
/* Structural passes on a driver-owned fragment shader: globals to locals, variables to SSA, dead
 * derefs and variables removed. No floating-point change and nothing pruned as unsupported: the
 * fragment compiler decides that. Finalizing twice is harmless. */
void poulsback_nir_finalize_fragment(struct nir_shader *);
/* Gallium's utility shaders come as TGSI: their NIR as st leaves a GLSL shader's, noperspective as
 * smooth (w is 1), finalized, marked internal. NULL without tokens or memory. */
struct nir_shader *poulsback_nir_from_tgsi(const void *tokens, struct pipe_screen *);
/* The lowest sampler unit below UNITS that the program does not read, for GL_POLYGON_STIPPLE's
 * pattern (docs/internals/mesa/draw-state.md#polygon-stipple); UNITS when it reads them all. */
unsigned poulsback_nir_stipple_unit(const struct nir_shader *, unsigned units);
/* A copy that first discards where the 32 x 32 pattern on UNIT is not clear at the window position;
 * NULL without memory. */
struct nir_shader *poulsback_nir_stipple_fragment(const struct nir_shader *, unsigned unit);
/* A copy for GL_COORD_REPLACE: reads of TEXk with bit k of MASK read gl_PointCoord as (x, y, 0, 1).
 * MASK is not 0 and names coordinates the program reads. NULL without memory. */
struct nir_shader *poulsback_nir_sprite_fragment(const struct nir_shader *, unsigned mask);
/* Bit k: a texture operation takes its projector from TEXk.w, as fixed-function TXP does. */
uint8_t poulsback_nir_proj_tex_mask(const struct nir_shader *);
/* A copy without those projectors for the bits in MASK, whose TEXk.w must be 1.0. */
struct nir_shader *poulsback_nir_drop_unit_projector_fragment(const struct nir_shader *,
                                                              uint8_t mask);
/* Whether REFUSAL names a resource limit. Only such a refusal may fail a GLSL link (GL 2.1 2.15.2,
 * GLSL ES 1.00 Appendix A 7); any other reason, an unlisted one included, leaves the program linked
 * and its draws skipped by name. */
bool poulsback_link_limit(const char *refusal);
#endif
