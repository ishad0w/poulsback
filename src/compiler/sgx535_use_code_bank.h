// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_USE_CODE_BANK_H
#define SGX535_USE_CODE_BANK_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

enum sgx535_use_code_bank_status {
    SGX535_USE_CODE_BANK_OK = 0,
    SGX535_USE_CODE_BANK_INVALID,
    SGX535_USE_CODE_BANK_RANGE
};

struct sgx535_use_code_bank_input {
    uint32_t code_va_bytes;
    uint32_t code_size_bytes;
    uint32_t entry_va_bytes;
    uint32_t bank_index;
    uint32_t data_master; /* 0 vertex, 1 pixel, 3 event (bank 15 only) */
};

struct sgx535_use_code_bank_projection {
    uint32_t bank_base_va_bytes;
    uint32_t entry_offset_bytes;
    uint32_t register_offset_bytes;
    uint32_t register_word;
};

/* The bank register and entry offset of a USE program (docs/hardware/shaders.md#bank-encoding).
 * Code and entry are whole 8-byte instructions, and the extent must lie in one 512-KiB bank and one
 * 32-KiB code page. The program counter holds 12 bits of instructions; inferred, not exercised: a
 * program past a page end would wrap (HW-LINK-H001). OUT is unchanged on refusal and may overlap
 * the input. */
enum sgx535_use_code_bank_status
sgx535_use_code_bank_project(const struct sgx535_use_code_bank_input *input,
                             struct sgx535_use_code_bank_projection *out);
#endif
