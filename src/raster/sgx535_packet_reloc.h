// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PACKET_RELOC_H
#define SGX535_PACKET_RELOC_H
#include "sgx535_task_packet.h"
#include <stdint.h>

/* The relocation records every packet builder appends to its packet's relocations[] array. A record
 * names the word at OFFSET in packet section SECTION and the place it will address: byte TARGET of
 * the resource ROLE, of which BYTES from there belong to the target and which must be aligned to
 * ALIGNMENT. The frame writer stores the address bits once the resource has a place: for an OFFSET
 * record the address shifted right by RIGHT, then left by LEFT, into the bits of the word that MASK
 * selects; a USE bank or entry record takes its bits from the PDS program's USE link projection
 * (sgx535_reloc_value.h) and carries RIGHT and LEFT as data only. Each packet type has its own
 * struct, so a builder passes this view of the packet's array and of its fill count. */
struct sgx535_packet_relocs {
    struct sgx535_task_packet_reloc *list;
    uint32_t *count;
};

static inline void sgx535_packet_reloc(struct sgx535_packet_relocs rl, uint32_t kind,
                                       uint32_t section, uint32_t offset, uint32_t role,
                                       uint32_t target, uint32_t bytes, uint32_t alignment,
                                       uint32_t mask, uint32_t right, uint32_t left)
{
    rl.list[(*rl.count)++] = (struct sgx535_task_packet_reloc){
        kind, section, offset, role, target, bytes, alignment, mask, right, left};
}

/* An OFFSET record. */
static inline void sgx535_packet_address(struct sgx535_packet_relocs rl, uint32_t section,
                                         uint32_t offset, uint32_t role, uint32_t target,
                                         uint32_t bytes, uint32_t alignment, uint32_t mask,
                                         uint32_t right, uint32_t left)
{
    sgx535_packet_reloc(rl, SGX535_PACKET_DRI_OFFSET, section, offset, role, target, bytes,
                        alignment, mask, right, left);
}

/* A whole 32-bit address word. */
static inline void sgx535_packet_word_address(struct sgx535_packet_relocs rl, uint32_t section,
                                              uint32_t offset, uint32_t role, uint32_t target,
                                              uint32_t bytes, uint32_t alignment)
{
    sgx535_packet_address(rl, section, offset, role, target, bytes, alignment, 0xffffffffu, 0, 0);
}

/* A PDS-owner address in the 24-bit (MTE state) or 28-bit (TA stream) field that MASK selects, in
 * sixteen-byte units. */
static inline void sgx535_packet_pds_address(struct sgx535_packet_relocs rl, uint32_t section,
                                             uint32_t offset, uint32_t target, uint32_t bytes,
                                             uint32_t mask)
{
    sgx535_packet_address(rl, section, offset, SGX535_TASK_PDS, target, bytes, 32, mask, 4, 0);
}

/* A PDS program's link to its USE code: one word that holds the USE code bank selector in bits 3:0
 * and the code offset in bits 7:4 and 18:8, in 16-byte units, so three records for the same word
 * and target: the bank (mask 0xf), the high offset field (mask 0xf0, from the code start) and the
 * low offset field (mask 0x7ff00, from the entry). The entry is 16-byte aligned. */
static inline void sgx535_packet_use_link(struct sgx535_packet_relocs rl, uint32_t section,
                                          uint32_t offset, uint32_t role, uint32_t target,
                                          uint32_t bytes)
{
    sgx535_packet_reloc(rl, SGX535_PACKET_USE_BANK, section, offset, role, target, bytes, 16, 0xf,
                        0, 0);
    sgx535_packet_reloc(rl, SGX535_PACKET_USE_ENTRY, section, offset, role, target, bytes, 16, 0xf0,
                        15, 4);
    sgx535_packet_reloc(rl, SGX535_PACKET_USE_ENTRY, section, offset, role, target, bytes, 16,
                        0x7ff00, 4, 8);
}
#endif
