// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_FRAGMENT_H
#define POULSBACK_FRAGMENT_H

#include "poulsback_engine.h"
#include "poulsback_frame.h"
#include "sgx535_fs.h"
#include "sgx535_isp_words.h"
#include "sgx535_vertex_nir.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Fragment programs of GPU-shaded draws (docs/internals/compiler/fragment.md#window-integration):
 * the CSO's NIR read once, compiled per colour interpolation and sampler form, linked per epilogue
 * key. */

struct nir_shader;
struct poulsback_fragment;

/* The program for CORE. NULL with *REFUSAL set. */
struct poulsback_fragment *poulsback_fragment_create(enum sgx_use_core core,
                                                     const struct nir_shader *nir,
                                                     const char **refusal);
/* The same with RESERVED constant words left free (sgx535_fs_from_nir_reserved). */
struct poulsback_fragment *poulsback_fragment_create_reserved(enum sgx_use_core core,
                                                              const struct nir_shader *nir,
                                                              uint32_t reserved,
                                                              const char **refusal);
/* Whether its per-pixel loops stand in an if, which leaves no room for a second phase: a draw with
 * an alpha test or a stencil write takes the program of
 * poulsback_fragment_create_unguarded. */
bool poulsback_fragment_guarded(const struct poulsback_fragment *f);
struct poulsback_fragment *poulsback_fragment_create_unguarded(enum sgx_use_core core,
                                                               const struct nir_shader *nir,
                                                               uint32_t reserved,
                                                               const char **refusal);
/* The load draw's program: unit 0 at TC0 is the colour. NULL without memory. */
struct poulsback_fragment *poulsback_fragment_create_load(enum sgx_use_core core);
/* Reads one logical slice of a physical volume into its 2D staging image. */
struct poulsback_fragment *poulsback_fragment_create_slice_load(enum sgx_use_core core, uint32_t px,
                                                                uint32_t py, uint32_t pz,
                                                                uint32_t width, uint32_t height,
                                                                uint32_t slice);
/* A raw-volume pass, preserving the mip or replacing the selected slice. The state's height is that
 * of the raw rows from the drawn band's first to the mip's last. */
struct poulsback_fragment *poulsback_fragment_create_slice(enum sgx_use_core core, uint32_t px,
                                                           uint32_t py, uint32_t pz, uint32_t width,
                                                           uint32_t height, uint32_t slice,
                                                           bool preserve);
void poulsback_fragment_destroy(struct poulsback_fragment *f);
bool poulsback_fragment_reads_color(const struct poulsback_fragment *f);
/* gl_PointCoord is always TC0, two components. */
bool poulsback_fragment_reads_point_coord(const struct poulsback_fragment *f);
/* Of the last poulsback_fragment_draw's program; 0 without a loop. */
uint32_t poulsback_fragment_loop_instructions(const struct poulsback_fragment *f);
/* Of the last poulsback_fragment_draw; NULL without a loop. */
const struct sgx535_loop_draw *poulsback_fragment_loops(const struct poulsback_fragment *f);
/* Whether the last poulsback_fragment_draw's program takes a read's gradients inside an if or a
 * loop, for a level or a filter that USE makes. sgx535_fs_program.level_in_flow names the reads that
 * this leaves out. */
bool poulsback_fragment_level_in_flow(const struct poulsback_fragment *f);
/* Whether the program has a loop, whatever variant draws it. */
bool poulsback_fragment_loops_at_all(const struct poulsback_fragment *f);
const char *poulsback_fragment_name(const struct poulsback_fragment *f);
/* Whether its loops were unrolled to their static bound: the whole code runs per pixel, without a
 * cap. */
bool poulsback_fragment_unrolled(const struct poulsback_fragment *f);
/* In the order the vertex program outputs them; their count. */
uint32_t poulsback_fragment_tcs(const struct poulsback_fragment *f,
                                struct sgx535_vertex_tc tc[SGX535_VERTEX_TCS]);
/* The dwords that key the variants of F, made of NIR. */
uint32_t poulsback_fragment_folds(const struct poulsback_fragment *f, const struct nir_shader *nir,
                                  struct sgx535_fs_fold out[SGX535_FS_FOLDS]);
uint32_t poulsback_fragment_samplers(const struct poulsback_fragment *f);
/* The object that counts for the last draw, before it, where the core's counters leave its program
 * out (sgx535_isp_counting). false: there is none. */
bool poulsback_fragment_count(const struct poulsback_fragment *f,
                              struct poulsback_frame_fragment *out);
/* Whether the last draw's body packs COL0 under a chained colour word
 * (docs/internals/compiler/fragment.md). */
bool poulsback_fragment_chained(const struct poulsback_fragment *f);
/* GL's fog after the colour: none, in the program, or blended in bytes by the last draw's body
 * (docs/internals/compiler/index.md). */
enum poulsback_fragment_fog {
    POULSBACK_FRAGMENT_FOG_NONE,
    POULSBACK_FRAGMENT_FOG_PROGRAM,
    POULSBACK_FRAGMENT_FOG_BYTES,
};
enum poulsback_fragment_fog poulsback_fragment_fog(const struct poulsback_fragment *f);
/* The varying whose components 0 and 1 every read of UNIT takes unchanged, or -1: a 2D read at the
 * implicit LOD without offset or projector, and no other use of the varying. The units that share
 * it into *READERS. */
int poulsback_fragment_unit_varying(const struct poulsback_fragment *f, unsigned unit,
                                    uint32_t *readers);
/* Whether TC slot V has no use but such reads, of components 0 and 1 or of 2 and 3 (a pair the
 * linker packed there). The units into *READERS, the pairs into *PAIRS (bit 0 s and t, bit 1 p and
 * q). */
bool poulsback_fragment_varying_readers(const struct poulsback_fragment *f, uint32_t v,
                                        uint32_t *readers, uint32_t *pairs);
/* Whether every read of UNIT is such a read; the TC slots it reads into *SLOTS. */
bool poulsback_fragment_unit_slots(const struct poulsback_fragment *f, unsigned unit,
                                   uint32_t *slots);
/* A unit's coordinate: s and t of TC slot SLOT, each times uniform dword SCALE[0] and SCALE[1]
 * (UINT16_MAX: unscaled). Compared with memcmp: no byte without a name. */
struct poulsback_fragment_coordinate {
    uint16_t slot;
    uint16_t scale[2];
};
/* Whether every read of UNIT takes one such coordinate at the implicit LOD, into *C
 * (docs/internals/mesa/resources.md#coordinates-of-their-own). */
bool poulsback_fragment_unit_coordinate(const struct poulsback_fragment *f, unsigned unit,
                                        struct poulsback_fragment_coordinate *c);
/* The units a draw may give a coordinate of their own: scaled, or on a slot that another such unit
 * reads unscaled. */
uint32_t poulsback_fragment_twin_candidates(const struct poulsback_fragment *f);
/* F's variant whose units of each nonzero GROUP, which share one coordinate, read a TC slot of
 * their own that the vertex program fills (SGX535_VERTEX_TWIN) and scales. NULL: a unit without
 * such a coordinate, a program with derivatives, no slot or iteration left, or no memory. */
struct poulsback_fragment *
poulsback_fragment_create_twins(const struct poulsback_fragment *f,
                                const uint8_t group[SGX535_FS_MAX_SAMPLERS]);
/* Whether the vertex program scales TC slot SLOT's s and t by uniform dwords SCALE. */
bool poulsback_fragment_slot_scale(const struct poulsback_fragment *f, uint32_t slot,
                                   uint16_t scale[2]);
/* A unit a draw samples. */
struct poulsback_fragment_texture {
    struct sgx535_fs_sampler form;
    struct sgx_texture_words words;
    uint32_t lod[4]; /* F32: LOD bias, MIN_LOD, MAX_LOD, bias limit */
    struct sgx_texture_words lod_words;
    /* the whole levels by which MIN_LOD moved the words (sgx535_texture_rebase) */
    uint8_t lod_rebase;
    /* the eighths by which the words' bias is less than the sampler's, as a resampled copy's levels
     * are larger than the texture's: right for gradients, not for a read at a LOD */
    uint8_t lod_copy;
    uint8_t rows_bias;    /* the eighths that sgx535_texture_rows_bias took off their LOD bias */
    uint32_t plane_bytes; /* a float texture's step from plane to plane, else 0 */
    uint32_t border[4];   /* the border colour per GL component, F32 */
    uint32_t width, height, depth;
    uint32_t stored_size[3];
    uint32_t handle;
    /* a vertex unit's: min NEAREST_MIPMAP_*, mag LINEAR (sgx535_vertex_sampler.lod_cutoff) */
    uint8_t lod_cutoff;
    /* a vertex unit's target (enum sgx535_vertex_target), and whether USE takes GL's lambda
     * (sgx535_vertex_sampler.lod): the words then carry no bias or minimum LOD */
    uint8_t vertex_target, lod_use;
    /* a vertex unit whose levels USE decodes and filters (sgx535_vertex_sampler.levels), each
     * through its own nearest words; the mip filter: 1 NEAREST, 2 LINEAR, 0 none */
    uint8_t vertex_levels, vertex_mip, vertex_min_linear, vertex_mag_linear;
    /* whatever a read's LOD, its texel is level 0's through one filter (sgx535_fs_key.level0) */
    bool level0;
    /* From here on a form with levels of its own alone has contents
     * (poulsback_fragment_texture_bytes): each level's words, a stride one's by plane, and size */
    struct sgx_texture_words level_words[SGX535_FS_MAX_STRIDE_LEVELS][4];
    uint32_t level_size[SGX535_FS_MAX_STRIDE_LEVELS][2];
    /* a padded cube's levels, and a vertex POT_BASE read's: F32 logical size, F32 2 / stored size
     */
    uint32_t cube_scale[SGX535_FS_MAX_CUBE_LEVELS][2];
};
/* The bytes of T that have contents: what a copy takes and a compare may look at. */
static inline size_t poulsback_fragment_texture_bytes(const struct poulsback_fragment_texture *t)
{
    const struct sgx535_fs_sampler *f = &t->form;
    return f->stride_levels | f->volume_levels | f->depth_levels | f->padded_levels
               ? sizeof(*t)
               : offsetof(struct poulsback_fragment_texture, level_words);
}
struct poulsback_fragment_state {
    bool flat;
    bool clamped; /* the vertex colour lies in [0, 1] (clamp_vertex_color) */
    /* the vertex outputs that are the same on every vertex, by location below 64: a draw of filled
     * triangles may iterate them flat */
    uint64_t invariant;
    /* the vertex outputs, by location below 64, that are a vertex attribute of four unsigned
     * normalized bytes unchanged: their values lie in [0, 1] */
    uint64_t unorm;
    const void *cb0;
    /* HEIGHT: the window's rows above the target's row 0 plus its own (gl_FragCoord.y = height -
     * y); FRAG_X: the window's column of the target's column 0 (a wide window's stage origin) */
    uint32_t bytes, height, frag_x;
    /* the loops' instances (the last-draw match compares their cap's SA word): the whole draw's,
     * and those of its narrowest band */
    uint64_t pixels, band_pixels;
    uint64_t vertex_loops; /* the whole draw's charge for the vertex program's loops */
    bool second_face;      /* of a pair: its loops keep the first one's cap */
    struct sgx535_isp_state isp;
    struct sgx535_fs_epilogue_key key;
    bool swap_rb; /* the target's tile holds R and B exchanged (poulsback_scene_color_swap_rb) */
    uint32_t blend_color; /* B8G8R8A8, R and B exchanged with swap_rb */
    struct sgx535_fs_feedback feedback;
    const struct poulsback_fragment_texture *texture[SGX535_FS_MAX_SAMPLERS];
    /* the draw's viewport as the MTE's words (Tx, Sx, Ty, Sy, Tz, Sz), NULL:
     * the window's */
    const uint32_t *viewport;
    uint64_t frame; /* the open frame's number (0: none yet): its memory copy */
};
/* The SA word of a constant of KIND and VALUE from the textures T of UNITS into *WORD. False for a
 * kind that is no texture's or a word the capture did not fill. */
bool poulsback_fragment_texture_constant(const struct poulsback_fragment_texture *t, uint32_t units,
                                         uint32_t kind, uint32_t value, uint32_t *word);
struct pipe_rasterizer_state;
struct pipe_depth_stencil_alpha_state;
struct pipe_blend_state;
struct pipe_blend_color;
struct pipe_stencil_ref;
struct pipe_framebuffer_state;
/* Whether RS asks for multisampling that FB does not have. GL has it on by default, but Mesa hands
 * it on for a target that declares samples only; over one declared sample a draw goes out as
 * without it. */
bool poulsback_fragment_multisample(const struct pipe_rasterizer_state *rs,
                                    const struct pipe_framebuffer_state *fb);
/* False: a dual-source blend factor. The caller sets the constant buffer. */
bool poulsback_fragment_state(const struct pipe_rasterizer_state *rs,
                              const struct pipe_depth_stencil_alpha_state *z,
                              const struct pipe_blend_state *b,
                              const struct pipe_blend_color *color,
                              const struct pipe_stencil_ref *ref,
                              const struct pipe_framebuffer_state *fb, bool flat,
                              struct poulsback_fragment_state *s);
bool poulsback_fragment_offset_supported(const struct pipe_rasterizer_state *r);
bool poulsback_fragment_writes_stencil(const struct sgx535_isp_state *s);
/* Whether both faces take one stencil reference, value mask and write mask: the single set
 * a visibility test feeds back. */
bool poulsback_fragment_one_reference(const struct sgx535_isp_state *s);
/* The refusal of a draw that needs two such sets and has a program that decides on its pixel. */
extern const char poulsback_two_references[];
/* Gives both faces the stencil state of one: the draw then is that of a state without two-sided
 * stencil. For a draw that has this face alone. */
void poulsback_fragment_one_face(struct poulsback_fragment_state *s, bool back);
/* Whether S's alpha test changes colour only: no depth or stencil test, no depth write, no
 * occlusion query. Not measured: points, lines and polygon-mode objects, whose draws keep the
 * visibility feedback. */
bool poulsback_fragment_alpha_translucent(const struct poulsback_fragment_state *s);
/* The bytes of the program's constant memory (0: none), copied into the frame's stream after
 * poulsback_fragment_draw and before use: its own array words once a FRAME, with dwords of CB0 once
 * a draw. */
uint32_t poulsback_fragment_memory_bytes(const struct poulsback_fragment *f);
struct poulsback_ws_render;
int poulsback_fragment_memory(struct poulsback_fragment *f, struct poulsback_ws_render *render,
                              uint64_t frame, const void *cb0, uint32_t bytes);
/* Sets the truncation witness's address (docs/internals/compiler/index.md#truncation-reports),
 * after the draw's constants; 0 also without a witness. When its BO was refused the draw stores to
 * a sink. */
int poulsback_fragment_witness(struct poulsback_fragment *f, struct poulsback_ws_render *render);
/* The scratch area of the last draw's program, SLOT 0 without one. Its address is taken after
 * poulsback_fragment_draw, before use; errors are poulsback_local_area_take's. */
void poulsback_fragment_local_area(const struct poulsback_fragment *f,
                                   struct poulsback_local_area *local);
int poulsback_fragment_local(struct poulsback_fragment *f, struct poulsback_ws_render *render);
/* NULL with *REFUSAL set: the draw is refused. The result lives until the next call. */
const struct poulsback_frame_fragment *
poulsback_fragment_draw(struct poulsback_fragment *f, const struct poulsback_fragment_state *s,
                        const char **refusal);
/* A copy of a draw's pixel state, whose texture words alone may change. */
struct poulsback_fragment_kept {
    struct poulsback_frame_fragment frame; /* its CONSTANTS are SA */
    uint32_t sa[SGX535_FS_MAX_CONSTANTS];
    uint32_t units, level0_units;
    uint8_t unit[POULSBACK_FRAME_FRAGMENT_ITERATIONS]; /* of the iterations in TEXTURE_MASK */
    bool chained;
    bool memory; /* the constants name the frame's copy of its memory */
    enum poulsback_fragment_fog fog;
};
/* Copies F's last draw DRAWN into K under GENERATION. False: a draw that holds more than its
 * iterated words of a texture, or its scratch area. The copy of its memory (poulsback_fragment_memory)
 * is the frame's, so K serves only that frame's draws with the same constants. */
bool poulsback_fragment_keep(const struct poulsback_fragment *f,
                             const struct poulsback_frame_fragment *drawn, uint32_t generation,
                             struct poulsback_fragment_kept *k);
/* Whether F still has the linked program ID, whose words K names, and its body. USE: a draw takes
 * them, which counts as for its own draws, or others would push them out. */
bool poulsback_fragment_holds(struct poulsback_fragment *f, uint64_t id, bool use);
/* Gives K the words of TEXTURES, under a new *GENERATION if they are others. False: more buffers
 * than a draw's list takes. */
bool poulsback_fragment_kept_textures(struct poulsback_fragment_kept *k,
                                      const struct poulsback_fragment_texture *textures,
                                      uint32_t *generation);
/* Only for a logically depth-only draw to the context's private PBE sink. */
const struct poulsback_frame_fragment *
poulsback_fragment_draw_depth_sink(struct poulsback_fragment *f,
                                   const struct poulsback_fragment_state *s, const char **refusal,
                                   bool depth_copy);

#endif
