/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The engine owns the SGX from the first context to a successful unload and is then the only writer
 * of its registers (docs/internals/kernel/engine.md). */
#ifndef POULSBACK_ENGINE_H
#define POULSBACK_ENGINE_H

#include <linux/types.h>

struct dma_fence;
struct drm_device;
struct drm_file;
struct drm_gpu_scheduler;
struct drm_sched_job;
struct poulsback_engine;
struct poulsback_exec_file;
struct poulsback_job;
struct poulsback_vm;

/* The device's engine, brought up on first use. ERR_PTR(-EIO) once it is lost, the one error the
 * engine ioctls publish after a loss; -EBUSY when a failed system sleep or removal closed the SGX
 * source, or another errno of a refused allocation: the next call tries again. A lost engine pins
 * the module for good. */
struct poulsback_engine *poulsback_engine_get(struct drm_device *dev);
struct drm_gpu_scheduler *poulsback_engine_scheduler(struct poulsback_engine *engine, bool twod);
/* Before pushing a 2D job (FENCE its finished fence): before Linux 6.12 sched2d's credit bound is 1
 * while any pushed 2D job of any context waits on another context's fence, else
 * POULSBACK_MK_BUF_SLOTS under the MK. At 1, a push while an earlier 2D job runs does not wake
 * poulsback-2d early on the sibling hardware thread. */
void poulsback_engine_twod_prepare_push(struct poulsback_engine *engine, struct poulsback_job *job,
					const struct dma_fence *fence);
/* Before pushing a 3D job: a wait for an unsignalled fence of another context keeps it out of the
 * MK job chain. */
void poulsback_engine_prepare_push3d(struct poulsback_job *job, const struct dma_fence *fence);
bool poulsback_engine_mk_enabled(const struct poulsback_engine *engine);
/* Whether a recovery held VM: its jobs would only fail in run_job, and each that starts gives the
 * scheduler's one timer a new 2 s from Linux 6.12 on, so a client that went on submitting would hide
 * another client's hang. SUBMIT and SUBMIT_2D refuse it. */
bool poulsback_engine_vm_lost(const struct poulsback_engine *engine, const struct poulsback_vm *vm);
/* SUBMIT's CPU time by phase (docs/internals/kernel/diagnostics.md, submit_us_per_job). */
enum poulsback_submit_phase {
	POULSBACK_SUBMIT_BEGIN,
	POULSBACK_SUBMIT_RESOLVE,
	POULSBACK_SUBMIT_BUILD,
	POULSBACK_SUBMIT_PUSH,
	POULSBACK_SUBMIT_PHASES
};
void poulsback_engine_account_submit(struct poulsback_engine *engine,
				     const u64 ns[POULSBACK_SUBMIT_PHASES], u32 bos);
void poulsback_engine_account_submit_2d(struct poulsback_engine *engine, u64 ns);
/* Points the file's directory at the device ranges (parameter buffer, DPM tables). */
void poulsback_engine_link_vm(struct poulsback_engine *engine, struct poulsback_vm *vm);

/* gma500's unload, first: the engine's teardown (docs/internals/kernel/engine.md#teardown), nothing
 * without an engine. Quiesce (both schedulers parked, the engine drained and idle), EMGD's
 * power-down writes, then free every page and release the claim. A refusal (at rmmod a bug: an engine
 * in use or lost pins the module; at a PCI shutdown also a job lost in the drain) stops the engine's
 * code and keeps its memory until reboot. */
void poulsback_engine_unload(struct drm_device *dev);
bool poulsback_engine_lost(struct drm_device *dev);

/* System sleep (docs/internals/kernel/execution.md#system-sleep). prepare closes the idle
 * power-down and drains both schedulers; -EAGAIN: healthy jobs still run at the drain's limit (the
 * next attempt may pass), any other error: the engine is lost or holds jobs. suspend writes the
 * deinit; the platform cuts the island after it. On resume it restores power and installs the
 * handler with its route masked, resume programs the engine, and only then the route opens. complete
 * reopens the schedulers after a cancellation or resume, also of a lost engine, whose jobs then
 * drain. */
int poulsback_engine_sleep_prepare(struct drm_device *dev);
void poulsback_engine_sleep_complete(struct drm_device *dev);
int poulsback_engine_sleep_suspend(struct drm_device *dev);
/* System sleep kept the Oak Trail island on because a CPU was offline at its entry: the CPU hotplug
 * hold owns it. */
void poulsback_engine_sleep_island(struct drm_device *dev);
int poulsback_engine_sleep_resume(struct drm_device *dev, int restore_error);

struct poulsback_exec_file *poulsback_exec_file_create(void);
void poulsback_exec_file_destroy(struct poulsback_exec_file *exec);
int poulsback_context_status_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
/* Jobs in the file's entities, not yet at the scheduler. */
void poulsback_exec_file_queued(struct poulsback_exec_file *exec, u32 *queued3d, u32 *queued2d);

int poulsback_context_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_context_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_context_fence_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_submit_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int poulsback_submit_2d_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
#endif
