// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the kernel, the command validator and the sources of our firmware (kernel/video/fw) share
 * of the firmware's memory. */
#ifndef MSVDX_FIRMWARE_H
#define MSVDX_FIRMWARE_H

#define MSVDX_FW_CODE_BASE 0x80900000u
#define MSVDX_FW_DATA_BASE 0x82880000u
#define MSVDX_FW_SIGNATURE 0xa5a5a5a5u
#define MSVDX_FW_MPEG4_FE_BASE 0x2000u
#define MSVDX_FW_VLR_BASE 0x2000u
#define MSVDX_FW_VLR_RING_FLOOR 0x2440u
enum msvdx_fw_chip {
    MSVDX_FW_CHIP_POULSBO = 0,
    MSVDX_FW_CHIP_LINCROFT = 1,
    MSVDX_FW_CHIP_TUNNEL_CREEK = 2,
};

#endif
