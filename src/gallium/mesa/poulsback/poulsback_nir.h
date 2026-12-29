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
/* The lowest sampler unit below UNITS that the program does not read, for the pattern of a polygon
 * or line stipple (docs/internals/mesa/draw-state.md#polygon-stipple); UNITS when it reads them
 * all. */
unsigned poulsback_nir_stipple_unit(const struct nir_shader *, unsigned units);
/* A copy that first discards where the 32 x 32 pattern on UNIT is not clear at the window position
 * or, of a line (LINES), at the texel of row 0 that POULSBACK_LINE_PATTERN's (a, b, c) counts along
 * it, a x + b y + c rounded down; NULL without memory. */
#define POULSBACK_LINE_PATTERN VARYING_SLOT_VAR31 /* no program's: GL 2.1 has eight vec4 */
struct nir_shader *poulsback_nir_stipple_fragment(const struct nir_shader *, unsigned unit,
                                                  bool lines);
/* A copy for GL_COORD_REPLACE: reads of TEXk with bit k of MASK read gl_PointCoord as (x, y, 0, 1).
 * MASK is not 0 and names coordinates the program reads. NULL without memory. */
struct nir_shader *poulsback_nir_sprite_fragment(const struct nir_shader *, unsigned mask);
/* The same for a smooth point, drawn as a sprite one pixel larger: a pixel off the disc is
 * discarded and the alpha of the others is multiplied by what the disc covers of them. */
#define POULSBACK_SMOOTH_POINT 0x8000u /* a MASK alone, no unit's bit */
/* The bits a MASK for the program may have: the coordinates it reads and POULSBACK_SMOOTH_POINT. */
uint16_t poulsback_nir_sprite_units(const struct nir_shader *);
/* Bit k: a texture operation takes its projector from TEXk.w, as fixed-function TXP does. */
uint8_t poulsback_nir_proj_tex_mask(const struct nir_shader *);
/* A copy without those projectors for the bits in MASK, whose TEXk.w must be 1.0. */
struct nir_shader *poulsback_nir_drop_unit_projector_fragment(const struct nir_shader *,
                                                              uint8_t mask);
/* A copy of a vertex shader that computes its colours apart from its other outputs, by a second
 * body. That one reads input I of the mask SHARED at slot FIRST plus the number of SHARED's inputs
 * below I. NULL without memory. */
struct nir_shader *poulsback_nir_split_colours(const struct nir_shader *, uint32_t shared,
                                               unsigned first);
/* Whether REFUSAL names a resource limit. Only such a refusal may fail a GLSL link (GL 2.1 2.15.2,
 * GLSL ES 1.00 Appendix A 7); any other reason, an unlisted one included, leaves the program linked
 * and its draws skipped by name. */
bool poulsback_link_limit(const char *refusal);
#endif
