// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SGX535_PDS_USE_LINK_H
#define POULSBACK_SGX535_PDS_USE_LINK_H

#include "sgx535_use_code_bank.h"

enum sgx535_pds_use_link_status {
    SGX535_PDS_USE_LINK_OK = 0,
    SGX535_PDS_USE_LINK_ERR_ARGUMENT = -1,
    SGX535_PDS_USE_LINK_ERR_RANGE = -2
};

struct sgx535_pds_use_link_projection {
    uint32_t bank_selector_fields;
    uint32_t entry_high_fields;
    uint32_t entry_low_fields;
    uint32_t address_fields;
};

/* The code address fields of a PDS task word that starts a USE program: bits 3:0 the bank, then
 * the entry in 16-byte units in two parts: its high four bits in 7:4, its low eleven in 18:8 (docs/hardware/shaders.md#pds-task-entry). The entry must be 16-byte
 * aligned, and the whole code extent must lie in one 32-KiB code page. OUTPUT is unchanged on
 * refusal and may overlap the input. */
enum sgx535_pds_use_link_status
sgx535_pds_use_link_project(const struct sgx535_use_code_bank_input *,
                            struct sgx535_pds_use_link_projection *);

#endif
