// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What a client asks of the kernel about the GPU, for Mesa and the X driver alike. */
#ifndef POULSBACK_GPU_CAPS_H
#define POULSBACK_GPU_CAPS_H
#include "poulsback_exec_uapi.h"
#include "sgx535_use_encode.h"
#include <errno.h>
#include <stdint.h>
#include <xf86drm.h>

/* 0 with the core and its POULSBACK_GPU_CAP_*, when the compiler and the raster library have words
 * for it and the kernel an engine: whether the client draws on that core is the client's to say.
 * -EOPNOTSUPP for any other core; else GPU_INFO's error, which says nothing about the core. EINVAL
 * is a kernel from before the query: it drives only SGX535, with every capability. */
static inline int poulsback_gpu_caps(int fd, enum sgx_use_core *core, uint32_t *caps)
{
    struct poulsback_gpu_info gpu = {.abi = POULSBACK_GPU_INFO_ABI};
    *core = SGX_USE_SGX535;
    *caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D;
    if (drmIoctl(fd, DRM_IOCTL_PB_GPU_INFO, &gpu))
        return errno == EINVAL ? 0 : -errno;
    *caps = gpu.caps;
    if (gpu.core_id == POULSBACK_GPU_CORE_SGX545)
        *core = SGX_USE_SGX545;
    else if (gpu.core_id != POULSBACK_GPU_CORE_SGX535)
        return -EOPNOTSUPP;
    return gpu.caps & POULSBACK_GPU_CAP_ENGINE ? 0 : -EOPNOTSUPP;
}
#endif
