/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 * SPDX-License-Identifier: MIT
 */

#include "sgx535_pixel_event.h"

/* The pixel-event program. A PDS program is a 16-word data area followed by its code; the link and
 * address words are zero, the frame writer puts them in.
 *
 * A PTOFF event launches the PTOFF end task and halts. Else the program tests input register 1
 * against the event mask and halts without an event, or issues the state task and the PBE task,
 * whose payload it builds from three shifted, masked input fields (IR0 twice, IR1).
 *
 * The DOUTU2 field masks (IR0 TILEX 7:0 and TILEY 15:8 both move up by 11, IR1 bit 2 up by 25):
 * TILEX 18:11 0x0007f800, TILEY 26:19 0x07f80000 (all eight bits: without the lowest, an odd tile
 * row lands on the even row above, which shows when a tile is 8 rows high), END_OF_RENDER bit 27
 * 0x08000000; PBENABLE bit 28 is in the payload base 0x10000000. EMGD's end-of-tile program carries
 * the same four words.
 *
 * The two PIXELBE messages carry their sideband in the USE words (bits 5:0 in the low word's 27:22,
 * 11:6 in the high word's 8:3, 13:12 in its 23:22). The first message's is 0x10 (TWOEMITS). The
 * final one's is 0x004: TILERELATIVE (bit 2) with SCALE (1:0), DITHER (bit 3) and SRCSEL (8:6)
 * zero; bit 9 is no field of this core. DITHER stays clear because every target and draw shares the
 * program. */
const struct sgx535_pixel_event_program sgx535_pixel_event = {
    .pds_words =
        {/* data: state descriptor [3], PBE descriptor [4], PTOFF mask [8], event mask [10], payload base
         * and field masks [11..14] */
         0x00000000, 0x00000000, 0x00000000, 0x80000003, 0x00200000, 0x00000000, 0x00000000,
         0x00000000, 0x00000008, 0x00000000, 0x00000002, 0x10000000, 0x0007f800, 0x07f80000,
         0x08000000, 0x00000000,
         /* code: the PTOFF part (5 words), then the event part */
         0xcf820030, 0x87600000, 0x90000005, 0x070003e5, 0xaf000000, 0xcf820830, 0x87600000,
         0x90000014, 0x07042363, 0x170086e0, 0xf7800b31, 0xcf621031, 0xc762c070, 0xf7800b32,
         0xcf641432, 0xc764c070, 0xf7811933, 0xcf661833, 0xc766c070, 0x070b0345, 0xaf000000},
    .use_words =
        {/* the PTOFF end task, then the two PIXELBE messages */
         0x00000000, 0xf8348000, 0x00000000, 0x00000000, 0xa4208182, 0xfb200004, 0xa1200082,
         0xfb240004},
};
