// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's register programs for a scene that runs out of parameter memory. The types and the
 * rules are those of sgx535_spm.h, whose abort, ends of a render and global list's limit serve this
 * core, too.
 * Here the TA's limit rises once, after a render that gave too little back, and then stays up until
 * the scene's end. */
#ifndef SGX545_SPM_H
#define SGX545_SPM_H
#include "sgx535_spm.h"

/* The limit from BASE to BASE + 2, with the allocations paused; the caller writes RESTART (0x69c = 1)
 * after it. */
enum sgx535_engine121_status sgx545_spm_raise_build(uint32_t base, struct sgx535_spm_program *out);

/* The limit back to BASE, for a scene that has ended: after the flush of its end. */
enum sgx535_engine121_status sgx545_spm_lower_build(uint32_t base, struct sgx535_spm_program *out);

/* sgx535_spm_handoff_build's. Each context has a state address of its own: 0x62c and 0x674. */
enum sgx535_engine121_status sgx545_spm_handoff_build(uint32_t dpm_id, uint32_t context,
                                                      uint32_t state_table, int partial,
                                                      struct sgx535_spm_program *out);

/* sgx535_spm_render_build's. Without planes nothing of depth or stencil passes from one render to
 * the next. The depth plane keeps the draw mask, so there is no scratch for it. */
enum sgx535_engine121_status sgx545_spm_render_build(const struct sgx535_spm_render *render,
                                                     struct sgx535_spm_program *out);
#endif
