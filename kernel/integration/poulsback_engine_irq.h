/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* SGX interrupt routing between the engine and poulsback_sgx_service. The engine sets the host's
 * event enables and changes them as events move between the host and the microkernel; its handler
 * acknowledges only the events the host owns. */
#ifndef POULSBACK_ENGINE_IRQ_H
#define POULSBACK_ENGINE_IRQ_H

#include <linux/types.h>
struct drm_device;
/* The one engine IRQ lock, for the router and the engine. */
unsigned long poulsback_engine_irq_lock(void);
void poulsback_engine_irq_unlock(unsigned long flags);
/* Every SGX interrupt of the device goes to the handler, under the engine IRQ lock, until the
 * engine stops and unbinds it. After an unload that was refused the host enables may still be
 * set. */
int poulsback_engine_irq_bind_executor_locked(struct drm_device *,
					      void (*handler)(struct drm_device *, u32, u32));
void poulsback_engine_irq_unbind_executor_locked(struct drm_device *);
/* For an event no engine takes: a loss of the source. The caller holds the lock around its
 * read and acknowledge. */
void poulsback_engine_irq_capture_locked(struct drm_device *dev, u32 status1, u32 status2);
/* True: the engine took the event and owns its acknowledge. False: the caller captures and
 * acknowledges it. */
bool poulsback_engine_irq_route_locked(struct drm_device *, u32, u32);
#endif
