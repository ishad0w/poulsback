// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The pixel PDS program and pixel state of the SGX545 (docs/hardware/3d.md#pixel-state-of-the-sgx545).
 * The requests are the SGX535's; the program's data are packed, and a program with several phases
 * names them itself, so PHASE2 is not read. */
#ifndef SGX545_PIXEL_PDS_H
#define SGX545_PIXEL_PDS_H
#include "sgx535_pixel_pds.h"

/* An iteration's word, without the last value's mark. COLOR says nothing here: a varying is F32 and
 * flat by its own fields. The packed colour is one DWORD, its first component in bits 23:16 and its
 * third in 7:0, as a B8G8R8A8 target has them. */
uint32_t sgx545_pixel_pds_iterate(const struct sgx535_fs_iteration *iteration, bool color);
/* Beside such a word, in a bit that it leaves free: the value is the pixel's place in its point, not
 * the set's. The program has it in the iteration's second word. */
#define SGX545_PIXEL_PDS_POINT_PLACE (UINT32_C(1) << 31)
/* The iteration that reads a texture at the first set of coordinates, linear on the screen: for the
 * background, whose corners have no W. */
#define SGX545_PIXEL_PDS_SCREEN_TEXTURE 0x06012001u
/* Whether a vertex has all that the COUNT iterations take, a colour flat on both sides or on
 * neither, and no coordinate flat, which the core would interpolate: by its output words, the
 * selection, the sizes in threes of bits and the control word. No pixel program is started with an
 * input that its vertices lack. */
bool sgx545_pixel_pds_inputs(const uint32_t *iteration, uint32_t count, uint32_t selection,
                             uint32_t sizes, uint32_t control);
/* A texture's texels come as one attribute dword. false: a request the SGX535 refuses too, or a
 * texture that is read at the pixel's place in a point. */
bool sgx545_pixel_pds_build(const struct sgx535_pixel_pds_request *request,
                            struct sgx535_pixel_pds *program);
/* Whether the iterations take a colour of the vertex flat. */
bool sgx545_pixel_pds_flat(const uint32_t *iteration, uint32_t count);
/* The middle word of the pixel state. false: more attributes than PRIMARY's room beside SECONDARY
 * words, 96 up to 64 of them and 80 up to 128, or a limit of the SGX535. */
bool sgx545_pixel_pds_state(uint32_t primary, uint32_t temps, uint32_t secondary, uint32_t *word);
#endif
