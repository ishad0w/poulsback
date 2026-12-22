// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_VARYING_PACKET_H
#define SGX535_VARYING_PACKET_H
#include "sgx535_task_packet.h"

#define SGX535_VARYING_PACKET_VERSION 5u
#define SGX535_VARYING_W1_COLOR0 2u
#define SGX535_VARYING_SMOOTH 1u
/* The CPU vertex stage has already copied the flat attribute to every vertex; the builder checks
 * that the three are equal. Not the hardware's flat shading. */
#define SGX535_VARYING_FLAT_REPLICATED 2u

struct sgx535_varying_request {
    uint32_t version, profile, core_id, revision;
    uint32_t rgba[3][4]; /* binary32 in [0, 1]; negative zero refuses */
    uint32_t interpolation, reserved[3];
};
struct sgx535_varying_workspace {
    struct sgx535_task_packet base, result;
};
#endif
