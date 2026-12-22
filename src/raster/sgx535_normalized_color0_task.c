// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_normalized_color0_task.h"
#include "sgx535_secondary_upload_internal.h"
#include "sgx535_packet_internal.h"
#include "sgx535_mesh.h"
#include "sgx535_vertex_dma.h"
#include "sgx535_window_programs.h"
#include <string.h>
#include "sgx535_bytes.h"

#include "sgx535_normalized_color0_mask.inc"

static enum sgx535_task_status pa0_construct(const struct sgx535_normalized_pa0_request *r,
                                             struct sgx535_normalized_pa0_workspace *w)
{
    struct sgx535_normalized_pa0_task *out = &w->result;
    struct sgx535_normalized_color0_workspace *c = &w->common;
    struct sgx535_task_request seed;
    struct sgx535_ordinary_secondary_dms dms;
    enum sgx535_task_status result;
    if (r->policy != SGX535_NORMALIZED_PA0_RESERVED_SA0_V1 || r->constant_flags || r->reserved[0] ||
        r->reserved[1])
        return SGX535_TASK_UNSUPPORTED;
    memset(out, 0, sizeof(*out));
    if (!sgx535_window_program_build(SGX535_WINDOW_PROGRAM_SOLID, &out->fragment))
        return SGX535_TASK_UNSUPPORTED;
    out->logical_uniform_extent = SGX535_WINDOW_SOLID_UNIFORMS;
    out->logical_uniform_words_used[0] = (1u << SGX535_WINDOW_SOLID_UNIFORMS) - 1u;
    if (out->logical_uniform_extent > r->uniform_word_count)
        return SGX535_TASK_UNSUPPORTED;
    out->reserved_sa_words = 1;
    out->uniform_sa_words = out->logical_uniform_extent;
    out->physical_sa_words = out->uniform_sa_words + 1u;
    seed = sgx535_task_w1_constant_request(r->core_id, r->revision);
    result = sgx535_task_packet_build_words(&seed, &c->seed, &c->varying.base, &c->packet_words);
    if (result != SGX535_TASK_OK)
        return result;
    if (!sgx535_ordinary_secondary_dms(0, out->fragment.encoding.temp_register_count,
                                       out->physical_sa_words, &dms))
        return SGX535_TASK_UNSUPPORTED;
    out->dms_word = dms.word;
    return SGX535_TASK_OK;
}

enum sgx535_task_status
sgx535_normalized_pa0_task_build(const struct sgx535_normalized_pa0_request *r,
                                 struct sgx535_normalized_pa0_task *out,
                                 struct sgx535_normalized_pa0_workspace *w)
{
    enum sgx535_task_status status;
    if (!r || !out || !w)
        return SGX535_TASK_INVALID;
    status = pa0_construct(r, w);
    if (status == SGX535_TASK_OK)
        *out = w->result;
    return status;
}
