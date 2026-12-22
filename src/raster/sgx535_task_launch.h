// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX535_TASK_LAUNCH_H
#define SGX535_TASK_LAUNCH_H
#include "sgx535_task_packet.h"
#include "sgx535_engine121.h"

#define SGX535_TASK_LAUNCH_ACTIONS 32u
#define SGX535_PAIR_BACKGROUND_SOURCE_DEFAULT 0u
#define SGX535_PAIR_BACKGROUND_DISABLED_FIXED16 1u
struct sgx535_task_launch_role {
    uint64_t storage_id, gpu_va_bytes, allocation_bytes;
    uint32_t access, reserved;
};
enum sgx535_task_launch_stage {
    SGX535_TASK_LAUNCH_CODE = 0,
    SGX535_TASK_LAUNCH_TA,
    SGX535_TASK_LAUNCH_RASTER,
    SGX535_TASK_LAUNCH_STAGE_COUNT
};
struct sgx535_task_launch_stage_plan {
    uint32_t count, reserved[3];
    struct sgx535_engine121_action actions[SGX535_TASK_LAUNCH_ACTIONS];
    /* Value bits nothing has resolved: an action with any set must not run. */
    uint32_t unknown_value_masks[SGX535_TASK_LAUNCH_ACTIONS];
};
#endif
