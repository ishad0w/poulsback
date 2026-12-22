// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_PACKET_INTERNAL_H
#define SGX535_PACKET_INTERNAL_H
#include "sgx535_varying_packet.h"
#include <string.h>
/* Construction internals. Outputs and workspaces are disjoint scratch owned by the enclosing
 * constructor. The seed16 builders make the 16x16 seeds of the normalized COLOR0 task. */
/* P becomes a copy of SEED under a new version and profile with an empty byte stream: the sections
 * keep their places in the seed's list and the builder places each one's bytes anew. */
static inline void sgx535_task_packet_restart(struct sgx535_task_packet *p,
                                              const struct sgx535_task_packet *seed,
                                              uint32_t version, uint32_t profile)
{
    *p = *seed;
    p->version = version;
    p->profile = profile;
    p->byte_count = 0;
    memset(p->bytes, 0, sizeof(p->bytes));
}
/* The packed-constant request of CORE_ID and REVISION that every COLOR0 builder starts from. */
static inline struct sgx535_task_request sgx535_task_w1_constant_request(uint32_t core_id,
                                                                         uint32_t revision)
{
    struct sgx535_task_request r = {0};
    r.version = SGX535_TASK_PACKET_DRI_VERSION;
    r.profile = SGX535_TASK_W1_PACKED_CONSTANT;
    r.core_id = core_id;
    r.revision = revision;
    return r;
}
enum sgx535_task_status sgx535_task_packet_seed16(uint32_t, uint32_t, struct sgx535_task_packet *);
enum sgx535_task_status sgx535_varying_seed16(const struct sgx535_varying_request *,
                                              struct sgx535_task_packet *,
                                              struct sgx535_varying_workspace *);
/* The varying packet at DIMENSION, 16 or 64 (the product builds 16). */
enum sgx535_task_status sgx535_varying_construct(const struct sgx535_varying_request *,
                                                 struct sgx535_varying_workspace *, uint32_t);
#endif
