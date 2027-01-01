/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SGX_H
#define POULSBACK_SGX_H

/* The SGX core outside a running engine (docs/internals/kernel/engine.md#the-core-outside-the-engine):
 * its clocks, identity, reset, empty context 0 and host events. The display side cuts and restores
 * the power island and routes the interrupt line; it writes no SGX register itself. */

#include <linux/types.h>

struct drm_device;
struct drm_file;

/* Context 0's directory, empty for the module's life: a stray request faults. */
int poulsback_sgx_init(struct drm_device *dev);
void poulsback_sgx_fini(struct drm_device *dev);

/* The power-on clock gating, before any reset. OVERRIDE also clears SGX535's CLKGATECTLOVR. */
void poulsback_sgx_clocks(struct drm_device *dev, bool override);
/* Whether the core is the one the chip's profile describes; reported if not. A core without an engine
 * may have another revision. */
bool poulsback_sgx_known(struct drm_device *dev);
/* GPU_INFO: the core's identity and the profile's capabilities. */
int poulsback_gpu_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
/* The BIF as the engine expects it and a soft reset of every unit. */
void poulsback_sgx_reset(struct drm_device *dev);
/* After the reset of a known core: context 0's directory and the PDS and 3D request bases. */
void poulsback_sgx_bases(struct drm_device *dev);

/* The host's events until the engine routes its own: the 2D core's and a BIF fault's, if any. */
void poulsback_sgx_events(struct drm_device *dev, bool on);
/* The events pending now, taken and acknowledged by the engine; without one they are a loss of the
 * source, reported and acknowledged here. */
void poulsback_sgx_service(struct drm_device *dev);

#endif
