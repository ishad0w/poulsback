// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef MSVDX_FIRMWARE_H
#define MSVDX_FIRMWARE_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#define MSVDX_FW_V2_HEADER_BYTES 16u
#define MSVDX_FW_MAX_CHUNKS 16u
#define MSVDX_FW_MAX_REGION_BYTES 32768u
#define MSVDX_FW_CODE_BASE 0x80900000u
#define MSVDX_FW_DATA_BASE 0x82880000u
#define MSVDX_FW_SIGNATURE 0xa5a5a5a5u
/* The container version of our firmware (kernel/video/fw). */
#define MSVDX_OURS_FW_VER 0x5042u
#define MSVDX_FW_MPEG4_FE_BASE 0x2000u
#define MSVDX_FW_VLR_BASE 0x2000u
#define MSVDX_FW_VLR_RING_FLOOR 0x2440u
#define MSVDX_FW_RING_MIN_WORDS 16u
#define MSVDX_FW_RING_MAX_WORDS 256u
enum msvdx_fw_chip { MSVDX_FW_CHIP_POULSBO = 0, MSVDX_FW_CHIP_LINCROFT = 1 };
enum msvdx_fw_status {
    MSVDX_FW_OK,
    MSVDX_FW_ARGUMENT,
    MSVDX_FW_LENGTH,
    MSVDX_FW_VERSION,
    MSVDX_FW_RANGE,
    MSVDX_FW_GEOMETRY,
    MSVDX_FW_ALIAS
};
struct msvdx_fw_profile {
    uint32_t comms_area_addr;
};
struct msvdx_fw_rings {
    uint32_t to_mtx_off, to_mtx_words;
    uint32_t to_host_off, to_host_words;
};
enum msvdx_fw_space { MSVDX_FW_CODE, MSVDX_FW_DATA };
struct msvdx_fw_view {
    uint32_t text_words, data_words, data_location;
    size_t text_offset, data_offset, bytes;
};
/* RAM sizes, read from the chip (poulsback_msvdx_fw.c); at most eight banks per region. */
struct msvdx_fw_geometry {
    uint32_t bank_bytes, code_bytes, data_bytes;
};
struct msvdx_fw_chunk {
    enum msvdx_fw_space space;
    uint32_t bank, region_byte_offset, word_address, words;
    size_t source_offset;
};
struct msvdx_fw_plan {
    struct msvdx_fw_view image;
    struct msvdx_fw_geometry geometry;
    uint32_t count;
    struct msvdx_fw_chunk chunks[MSVDX_FW_MAX_CHUNKS];
};
/* NULL for an unknown chip. */
const struct msvdx_fw_profile *msvdx_fw_profile(enum msvdx_fw_chip chip);
/* Checks the container's version and bounds. An error leaves the output unchanged. */
enum msvdx_fw_status msvdx_fw_parse_ours(const uint8_t *, size_t, struct msvdx_fw_view *);
/* Splits the image into chunks at RAM-bank boundaries. Word addresses are relative to their region.
 * The output must not overlap the inputs. */
enum msvdx_fw_status msvdx_fw_plan_ours(const uint8_t *, size_t, const struct msvdx_fw_geometry *,
                                        struct msvdx_fw_plan *);
/* The rings lie downward from the firmware's status word, host-to-MTX first. The two sizes are the
 * 32-bit word counts the firmware reports at boot. An error leaves the output unchanged. */
enum msvdx_fw_status msvdx_fw_resolve_rings(const struct msvdx_fw_profile *prof,
                                            uint32_t to_mtx_reg, uint32_t to_host_reg,
                                            struct msvdx_fw_rings *out);
#endif
