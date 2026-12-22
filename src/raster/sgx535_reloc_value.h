// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_RELOC_VALUE_H
#define SGX535_RELOC_VALUE_H
#include "sgx535_pds_use_link.h"
#include "sgx535_task_packet.h"
#include <stdbool.h>
#include <stdint.h>

/* The bits relocation R stores for its target at VA in an owner at OWNER_VA of OWNER_BYTES. BANK is
 * the USE code bank, [0] for vertex code and [1] for fragment code. false for a form R cannot have.
 * The caller checks the extents. */
static inline bool sgx535_reloc_value(const struct sgx535_task_packet_reloc *r, uint64_t owner_va,
                                      uint64_t owner_bytes, uint64_t va, const uint32_t bank[2],
                                      uint32_t *value)
{
    struct sgx535_pds_use_link_projection link;
    uint32_t dm;
    if (r->kind == SGX535_PACKET_DRI_OFFSET) {
        *value = (uint32_t)((va >> r->right_shift) << r->left_shift);
        return true;
    }
    if (r->role != SGX535_TASK_USE_VERTEX && r->role != SGX535_TASK_USE_FRAGMENT)
        return false;
    dm = r->role - SGX535_TASK_USE_VERTEX;
    const struct sgx535_use_code_bank_input code = {(uint32_t)owner_va, (uint32_t)owner_bytes,
                                                    (uint32_t)va, bank[dm], dm};
    if (sgx535_pds_use_link_project(&code, &link) != SGX535_PDS_USE_LINK_OK)
        return false;
    if (r->kind == SGX535_PACKET_USE_BANK)
        *value = link.bank_selector_fields;
    else if (r->kind == SGX535_PACKET_USE_ENTRY)
        *value = link.address_fields;
    else
        return false;
    return true;
}
#endif
