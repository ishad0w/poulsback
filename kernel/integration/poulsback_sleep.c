// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

/* The system-sleep code follows Linux gma500's power.c, which carries: */
/**************************************************************************
 * Copyright (c) 2009-2011, Intel Corporation.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Authors:
 *    Benjamin Defnet <benjamin.r.defnet@intel.com>
 *    Rajesh Poornachandran <rajesh.poornachandran@intel.com>
 * Massively reworked
 *    Alan Cox <alan@linux.intel.com>
 */

/* System sleep and hibernation (docs/internals/kernel/execution.md#system-sleep). */
#include "poulsback_sleep.h"

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <linux/delay.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <asm/smp.h>

#include "gem.h"
#include "poulsback_compat.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_engine.h"
#include "poulsback_errsite.h"
#include "poulsback_hdmi.h"
#include "poulsback_video.h"
#include "psb_drv.h"
#include "psb_intel_drv.h"
#include "psb_intel_reg.h"
#include "psb_irq.h"
#include "psb_reg.h"
#include "sgx535_source_epoch.h"

/*
 * This kernel is loading a hibernation image, and is about to be replaced by the
 * kernel in it: between PM_RESTORE_PREPARE and, if that failed, PM_POST_RESTORE.
 */
static bool gma_restoring;

/* Suspend to RAM with a CPU offline on Oak Trail: no idle deeper than C1E
 * (exit latency 10 us on the Z670) from the island cut until the resume
 * completes. */
#define POULSBACK_SLEEP_IDLE_US 10
static struct pm_qos_request poulsback_sleep_qos;

static int gma_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	if (event == PM_RESTORE_PREPARE)
		WRITE_ONCE(gma_restoring, true);
	else if (event == PM_POST_RESTORE)
		WRITE_ONCE(gma_restoring, false);
	return NOTIFY_DONE;
}

static struct notifier_block gma_pm_notifier = {
	.notifier_call = gma_pm_notify,
};

int gma_pm_notifier_register(void)
{
	return register_pm_notifier(&gma_pm_notifier);
}

void gma_pm_notifier_unregister(void)
{
	unregister_pm_notifier(&gma_pm_notifier);
}

/* /dev/snapshot opened for writing sets the flag too, and S3 may follow it. */
static bool gma_loading_image(void)
{
	return READ_ONCE(gma_restoring) && pm_suspend_target_state == PM_SUSPEND_ON;
}

/*
 * Before the jump into a hibernation image every pipe goes off, as a client (a
 * boot splash) or the console left it on and user space is frozen. The image's
 * kernel then finds no scanout of pages it is about to own, and nothing on the
 * display is left for the sleep to refuse. The state is kept for a jump that
 * fails. Failing here is not fatal: the freeze stops a pipe that is still lit.
 */
static void gma_quiesce_display(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_atomic_state *state;

	if (!gma_loading_image() || p->poulsback_quiesced)
		return;
	state = drm_atomic_helper_suspend(dev);
	if (IS_ERR(state))
		drm_warn(dev, "Display not turned off before the restore (%ld)\n", PTR_ERR(state));
	else
		p->poulsback_quiesced = state;
}

/*
 * A hotplug may light pipe B again before the display gate closes, and Oak
 * Trail's save_regs refuses it lit.
 */
static void gma_quiesce_pipe_b(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	if (gma_loading_image() && IS_MRST(dev) && (PSB_RVDC32(PIPEBCONF) & PIPEBCONF_ENABLE))
		poulsback_hdmi_pipe_stop(dev);
}

/*
 * The boot goes on after all: the display as gma_quiesce_display found it. The
 * mode set runs also where the software state says that nothing changed, as a
 * pipe that was lit again has been stopped behind it.
 */
static void gma_unquiesce_display(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_atomic_state *state = p->poulsback_quiesced;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	int i, ret;

	if (!state)
		return;
	p->poulsback_quiesced = NULL;
	for_each_new_crtc_in_state(state, crtc, crtc_state, i) if (crtc_state->enable)
		crtc_state->mode_changed = true;
	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
	ret = drm_atomic_helper_commit_duplicated_state(state, &ctx);
	DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
	drm_atomic_state_put(state);
	if (ret)
		drm_warn(dev, "Display not turned on again after a failed restore (%d)\n", ret);
}

static void gma_display_reopen(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	WRITE_ONCE(p->poulsback_sleep_prepared, false);
	spin_unlock_irqrestore(&dev->event_lock, flags);
	gma_unquiesce_display(dev);
	drm_kms_helper_poll_enable(dev);
	psb_lid_resume(p);
	psb_intel_opregion_asle_resume(dev);
	poulsback_hdmi_reprobe(dev);
}

/* System sleep preserves a drained source; a failed one closes it permanently. */
static int poulsback_sleep_source(struct drm_device *dev)
{
	struct sgx535_epoch_snapshot source;

	if (!IS_PSB(dev) && !oaktrail_sleep_admitted(dev))
		return -EOPNOTSUPP;
	sgx535_epoch_snapshot(&source);
	if (!source.bound || source.loss || psb_gem_retained(dev))
		return -EIO;
	return 0;
}

/* A refusal that stays until the sleep state changes or the next boot: the log
 * names it, and a change uevent of the card (POULSBACK_SLEEP=<reason>) lets user
 * space say why the machine stayed on (docs/using/limits.md). User space is
 * frozen here; the event waits in its socket until the failed cycle thaws it. */
static int poulsback_sleep_refuse(struct drm_device *dev, int ret, const char *reason,
				  const char *why)
{
	char env[32];
	char *envp[] = {env, NULL};

	drm_warn(dev, "System sleep refused (%s): %s\n", reason, why);
	snprintf(env, sizeof(env), "POULSBACK_SLEEP=%s", reason);
	kobject_uevent_env(&dev->primary->kdev->kobj, KOBJ_CHANGE, envp);
	return ret;
}

static int poulsback_sleep_refuse_source(struct drm_device *dev, int ret)
{
	if (ret == -EOPNOTSUPP)
		return poulsback_sleep_refuse(
			dev, ret, "board",
			"the driver does not support it on this board (on Oak "
			"Trail the load's log says why)");
	return poulsback_sleep_refuse(dev, ret, "held",
				      "the GPU was lost or keeps resources after an earlier error; "
				      "a reboot restores sleep");
}

static int poulsback_sleep_refuse_island(struct drm_device *dev)
{
	return poulsback_sleep_refuse(dev, -EBUSY, "display",
				      "a display power island is in an unknown state; "
				      "a reboot restores sleep");
}

/* With the gate closed, the transient display users (a lid or connector poll,
 * a flip's release, a framebuffer retirement, a blocking commit) leave within
 * this; idle owners and GEM bindings stay parked (docs/internals/kernel/display.md). */
#define POULSBACK_SLEEP_USERS_MS 1000
#define POULSBACK_SLEEP_USERS_POLL_MS 5
static int poulsback_sleep_display_park(struct drm_device *dev)
{
	struct poulsback_display_park counts;
	unsigned long start = jiffies;
	int ret;

	for (;;) {
		ret = poulsback_display_psb_sleep_park(dev, &counts);
		if (ret != -EAGAIN ||
		    time_after(jiffies, start + msecs_to_jiffies(POULSBACK_SLEEP_USERS_MS)))
			break;
		msleep(POULSBACK_SLEEP_USERS_POLL_MS);
	}
	if (ret == -EAGAIN) {
		drm_info(
			dev,
			"System sleep: display still in use after %u ms (users %u, owners %u, bindings %u)\n",
			jiffies_to_msecs(jiffies - start), counts.users, counts.owners,
			counts.bindings);
		return POULSBACK_ERRSITE(-EBUSY);
	}
	if (ret == -EBUSY)
		drm_info(
			dev,
			"System sleep refused (busy): a display plane still shows a client's image\n");
	if (ret == -EIO)
		poulsback_sleep_refuse(
			dev, ret, "held",
			"a display owner is held after an error; a reboot restores sleep");
	if (!ret && (counts.owners || counts.bindings))
		drm_info(dev, "System sleep: %u display owner(s), %u GEM binding(s) parked\n",
			 counts.owners, counts.bindings);
	return ret;
}

int gma_system_prepare(struct device *device)
{
	struct drm_device *dev = pci_get_drvdata(to_pci_dev(device));
	struct drm_psb_private *p = to_drm_psb_private(dev);
	unsigned long flags;
	bool island_unknown;
	int ret;

	/* The board first: where no state is supported, another one is no advice. */
	ret = poulsback_sleep_source(dev);
	if (ret == -EOPNOTSUPP)
		return poulsback_sleep_refuse_source(dev, ret);
	/* Hibernation's prepare runs with no suspend target (PM_SUSPEND_ON). */
	if (pm_suspend_target_state != PM_SUSPEND_MEM && pm_suspend_target_state != PM_SUSPEND_ON)
		return poulsback_sleep_refuse(
			dev, -EOPNOTSUPP,
			pm_suspend_target_state == PM_SUSPEND_TO_IDLE ? "s2idle" : "state",
			"only deep sleep (S3, mem_sleep \"deep\") and hibernation are supported");
	if (ret)
		return poulsback_sleep_refuse_source(dev, ret);
	gma_quiesce_display(dev);
	spin_lock_irqsave(&dev->event_lock, flags);
	/* An island of unknown state is not saved, slept or resumed (its HDMI
	 * sleep would reopen the line the cycle gated), as a held decoder. */
	if (p->poulsback_sleep_prepared) {
		spin_unlock_irqrestore(&dev->event_lock, flags);
		return -EBUSY;
	}
	if (p->poulsback_display_island_unknown) {
		spin_unlock_irqrestore(&dev->event_lock, flags);
		gma_unquiesce_display(dev);
		return poulsback_sleep_refuse_island(dev);
	}
	WRITE_ONCE(p->poulsback_sleep_prepared, true);
	spin_unlock_irqrestore(&dev->event_lock, flags);

	/* The gate refuses new display users; stop the polls that take them. */
	drm_kms_helper_poll_disable(dev);
	psb_lid_pause(p);
	ret = poulsback_sleep_display_park(dev);
	/*
	 * The session in the image is lost if this kernel refuses: the image's
	 * signature is gone from the disk by now (swsusp_check). A display still
	 * in use is not worth that, as its kernel only reads memory through it
	 * and is not coming back; an engine that may still write is.
	 */
	if (ret == -EBUSY && gma_loading_image()) {
		drm_warn(dev, "Display still in use before the restore: going on\n");
		ret = 0;
	}
	/* A cycle in flight across the test above (park waited behind its
	 * modeset locks) may have left the island unknown. */
	spin_lock_irqsave(&dev->event_lock, flags);
	island_unknown = p->poulsback_display_island_unknown;
	spin_unlock_irqrestore(&dev->event_lock, flags);
	if (!ret && island_unknown)
		ret = poulsback_sleep_refuse_island(dev);
	/* The last user may have recorded a loss before dropping its reference. */
	if (!ret) {
		ret = poulsback_sleep_source(dev);
		if (ret)
			poulsback_sleep_refuse_source(dev, ret);
	}
	/* An engine that is down or in HOLD refuses, and so does one whose drain
	 * stops ending jobs, which puts it in HOLD. Jobs still running at the
	 * drain's limit refuse only this attempt (-EAGAIN, not prepare's to return). */
	if (!ret) {
		ret = poulsback_engine_sleep_prepare(dev);
		if (ret == -EAGAIN) {
			drm_info(dev,
				 "System sleep refused (busy): the GPU still has jobs to finish\n");
			ret = -EBUSY;
		} else if (ret) {
			poulsback_sleep_refuse(dev, ret, "engine",
					       "the 3D engine is down or held after an error; "
					       "a reboot restores sleep");
		}
	}
	if (!ret) {
		ret = poulsback_video_sleep_prepare(dev);
		/* A decoder in HOLD refuses; any other failure puts it there. */
		if (ret) {
			poulsback_sleep_refuse(dev, ret, "video",
					       "the video decoder is held after an error; "
					       "a reboot restores sleep");
			poulsback_engine_sleep_complete(dev);
		}
	}
	if (ret) {
		gma_display_reopen(dev);
		return ret;
	}
	/* Failed platform restoration retains even a display-only device. */
	__module_get(THIS_MODULE);
	drm_dev_get(dev);
	return 0;
}

static int poulsback_sleep_hold(struct drm_device *dev, int ret, const char *stage)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);

	p->poulsback_sleep_error = ret;
	pcim_pin_device(to_pci_dev(dev->dev));
	sgx535_epoch_lost(dev, SGX535_EPOCH_PM);
	drm_err(dev, "System %s failed (%d); resources retained until reboot\n", stage, ret);
	return ret;
}

/* A HOLD exit with the handler drained and the engine's and the video's sleep
 * left with the error. */
static int poulsback_sleep_hold_all(struct drm_device *dev, int ret, const char *stage)
{
	gma_irq_hold(dev);
	poulsback_engine_sleep_resume(dev, ret);
	poulsback_video_sleep_resume(dev, ret);
	return poulsback_sleep_hold(dev, ret, stage);
}

void gma_system_complete(struct device *device)
{
	struct drm_device *dev = pci_get_drvdata(to_pci_dev(device));
	struct drm_psb_private *p = to_drm_psb_private(dev);

	p->poulsback_poweroff_entered = false;
	if (!READ_ONCE(p->poulsback_sleep_prepared))
		return;
	if (p->poulsback_sleeping && !p->poulsback_sleep_error) {
		int ret = POULSBACK_ERRSITE(-EIO);

		/* Seal an unfinished resume before the schedulers unpark. */
		poulsback_engine_sleep_resume(dev, ret);
		poulsback_video_sleep_resume(dev, ret);
		poulsback_sleep_hold(dev, ret, "complete");
	}
	poulsback_engine_sleep_complete(dev);
	poulsback_video_sleep_complete(dev);
	/* A HOLD keeps the CPUs out of deep idle until reboot: the island may
	 * still be cut with a CPU offline. */
	if (cpu_latency_qos_request_active(&poulsback_sleep_qos) && !p->poulsback_sleep_error)
		cpu_latency_qos_remove_request(&poulsback_sleep_qos);
	if (p->poulsback_sleeping)
		return;
	gma_display_reopen(dev);
	if (p->poulsback_restored) {
		p->poulsback_restored = false;
		gma_acpi_backlight_restore(dev);
	}
	drm_dev_put(dev);
	module_put(THIS_MODULE);
}

/* SCH datasheet sections 9.4.8–11, 9.4.16 and 9.4.18–19. */
#define SCH_MSAC 0x62
#define SCH_MSAC_APERTURE 0x3
#define SCH_GC_GMS_SHIFT 4
#define SCH_GC_GMS_MASK 0x7

static int poulsback_sleep_check_dstate(struct pci_dev *pci, pci_power_t state)
{
	u16 pmcsr;
	int ret;

	if (!pci->pm_cap)
		return POULSBACK_ERRSITE(-ENODEV);
	ret = pci_read_config_word(pci, pci->pm_cap + PCI_PM_CTRL, &pmcsr);
	if (ret)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	if (pmcsr == U16_MAX || (pmcsr & PCI_PM_CTRL_STATE_MASK) != state)
		return POULSBACK_ERRSITE(-EIO);
	return 0;
}

static int poulsback_sleep_validate_bar(struct pci_dev *pci, unsigned int bar,
					resource_size_t start, resource_size_t bytes, bool *unknown)
{
	u32 cfg;
	int ret;

	if (!start || pci_resource_start(pci, bar) != start ||
	    pci_resource_len(pci, bar) != bytes || !(pci_resource_flags(pci, bar) & IORESOURCE_MEM))
		return POULSBACK_ERRSITE(-ENODEV);
	ret = pci_read_config_dword(pci, PCI_BASE_ADDRESS_0 + bar * sizeof(cfg), &cfg);
	if (ret) {
		*unknown = true;
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	}
	if ((cfg & (PCI_BASE_ADDRESS_SPACE | PCI_BASE_ADDRESS_MEM_TYPE_MASK)) ||
	    (cfg & (u32)PCI_BASE_ADDRESS_MEM_MASK) != pci_bus_address(pci, bar)) {
		*unknown = true;
		return POULSBACK_ERRSITE(-ENODEV);
	}
	return 0;
}

/* PCI_COMMAND, or an error for one that reads as absent. */
static int poulsback_sleep_command_read(struct drm_device *dev, u16 *cmd)
{
	int ret = pci_read_config_word(to_pci_dev(dev->dev), PCI_COMMAND, cmd);

	if (ret)
		return pcibios_err_to_errno(ret);
	return *cmd == U16_MAX ? -EIO : 0;
}

/* Writes PCI_COMMAND; an error unless it reads back as written. */
static int poulsback_sleep_command_write(struct drm_device *dev, u16 cmd)
{
	u16 verify;
	int ret = pci_write_config_word(to_pci_dev(dev->dev), PCI_COMMAND, cmd);

	if (ret)
		return pcibios_err_to_errno(ret);
	ret = poulsback_sleep_command_read(dev, &verify);
	if (!ret && verify != cmd)
		ret = -EIO;
	return ret;
}

/* Keep the shared level INTx isolated through PCI save and restore.
 * These config accesses are independent of graphics BAR accessibility. */
static int poulsback_sleep_intx_inhibit(struct drm_device *dev, bool *unchanged)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	int read_error, write_error, readback_error;
	u16 cmd, verify;

	read_error = poulsback_sleep_command_read(dev, &cmd);
	if (read_error)
		return POULSBACK_ERRSITE(read_error);
	p->poulsback_intx_original_disabled = !!(cmd & PCI_COMMAND_INTX_DISABLE);
	write_error = pci_write_config_word(to_pci_dev(dev->dev), PCI_COMMAND,
					    cmd | PCI_COMMAND_INTX_DISABLE);
	if (write_error)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(write_error));
	readback_error = poulsback_sleep_command_read(dev, &verify);
	if (!readback_error && !(cmd & PCI_COMMAND_INTX_DISABLE) && verify == cmd) {
		*unchanged = true;
		return -EOPNOTSUPP;
	}
	if (!readback_error && verify != (cmd | PCI_COMMAND_INTX_DISABLE))
		readback_error = -EIO;
	if (readback_error)
		return POULSBACK_ERRSITE(readback_error);
	p->poulsback_intx_inhibited = true;
	return 0;
}

/* PCI MSI shutdown may clear INTX_DISABLE; retain the original snapshot. */
static int poulsback_sleep_intx_reinhibit(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	int read_error;
	u16 cmd;

	if (!p->poulsback_intx_inhibited)
		return 0;
	read_error = poulsback_sleep_command_read(dev, &cmd);
	if (read_error)
		return POULSBACK_ERRSITE(read_error);
	if (!(cmd & PCI_COMMAND_INTX_DISABLE)) {
		int write_error =
			poulsback_sleep_command_write(dev, cmd | PCI_COMMAND_INTX_DISABLE);

		if (write_error)
			return POULSBACK_ERRSITE(write_error);
	}
	return 0;
}

/* Called only once the normal handler can safely service pending interrupts. */
static int poulsback_sleep_intx_restore(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	int read_error, write_error;
	u16 cmd;

	if (!p->poulsback_intx_inhibited)
		return 0;
	read_error = poulsback_sleep_command_read(dev, &cmd);
	if (read_error)
		return POULSBACK_ERRSITE(read_error);
	if (p->poulsback_intx_original_disabled) {
		/* The disable was set before the sleep and must still be. */
		if (!(cmd & PCI_COMMAND_INTX_DISABLE))
			return POULSBACK_ERRSITE(-EIO);
	} else {
		write_error = poulsback_sleep_command_write(dev, cmd & ~PCI_COMMAND_INTX_DISABLE);
		if (write_error)
			return POULSBACK_ERRSITE(write_error);
	}
	p->poulsback_intx_inhibited = false;
	return 0;
}

/* The handler and the VDC route on again. When that fails the pin, which was
 * reopened before, is isolated once more and the device goes to HOLD. */
static int poulsback_sleep_irq_publish(struct drm_device *dev, const char *stage)
{
	bool unchanged = false;
	int isolate_ret, ret = gma_irq_publish(dev);

	if (!ret)
		return 0;
	isolate_ret = poulsback_sleep_intx_inhibit(dev, &unchanged);
	if (isolate_ret)
		drm_err(dev, "INTx isolation after IRQ failure: %d\n", isolate_ret);
	return poulsback_sleep_hold_all(dev, ret, stage);
}

/* Graphics control as suspend saved it, apart from the enable; anything else (a
 * stolen-size field) is unknown. */
static int poulsback_sleep_gmch_check(struct drm_device *dev, bool *unknown)
{
	u16 saved = to_drm_psb_private(dev)->poulsback_sleep_gmch, gc;
	int ret = pci_read_config_word(to_pci_dev(dev->dev), PSB_GMCH_CTRL, &gc);

	if (ret)
		return pcibios_err_to_errno(ret);
	if (gc == U16_MAX || ((gc ^ saved) & ~_PSB_GMCH_ENABLED)) {
		*unknown = true;
		return -EIO;
	}
	return 0;
}

static int poulsback_sleep_validate_pci(struct drm_device *dev, bool resume, bool *unknown,
					bool *irq_mmio_safe)
{
	static const u32 allocations[] = {0, SZ_1M, SZ_4M, SZ_8M};
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct psb_gtt *gtt = &p->gtt;
	struct pci_dev *pci = to_pci_dev(dev->dev);
	bool oaktrail = IS_MRST(dev);
	/* HW-GMA600-001 and -008: the Q550/C's fixed BARs and 8 MiB stolen window,
	 * the only layout oaktrail_sleep_admitted lets through. */
	u32 aperture = SZ_256M, window = SZ_8M;
	u32 table_bytes, stolen, vram, asls;
	u16 cmd;
	int ret;

	ret = poulsback_sleep_check_dstate(pci, PCI_D0);
	if (ret) {
		if (pci->pm_cap)
			*unknown = true;
		return ret;
	}
	ret = pci_read_config_word(pci, PCI_COMMAND, &cmd);
	if (ret) {
		*unknown = true;
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	}
	if (resume && p->poulsback_intx_inhibited && !(cmd & PCI_COMMAND_INTX_DISABLE)) {
		*unknown = true;
		return POULSBACK_ERRSITE(-EIO);
	}
	if (cmd == U16_MAX || (cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
				      (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
		*unknown = true;
		return POULSBACK_ERRSITE(-EIO);
	}

	/* The IRQ mask and vblank registers live solely in BAR0. Prove that
	 * mapping before layout checks so static refusals can cancel safely. */
	ret = poulsback_sleep_validate_bar(pci, PSB_MMIO_RESOURCE, p->vdc_phys_start,
					   oaktrail ? SZ_1M : PSB_VDC_SIZE, unknown);
	if (ret)
		return ret;
	*irq_mmio_safe = true;

	if (!oaktrail) {
		u32 gms;
		u16 gc;
		u8 msac;

		ret = pci_read_config_byte(pci, SCH_MSAC, &msac);
		if (!ret)
			ret = pci_read_config_word(pci, PSB_GMCH_CTRL, &gc);
		if (ret)
			return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
		switch (msac & SCH_MSAC_APERTURE) {
		case 2:
			aperture = SZ_256M;
			break;
		case 3:
			aperture = SZ_128M;
			break;
		default:
			return POULSBACK_ERRSITE(-ENODEV);
		}
		gms = (gc >> SCH_GC_GMS_SHIFT) & SCH_GC_GMS_MASK;
		if (gms >= ARRAY_SIZE(allocations))
			return POULSBACK_ERRSITE(-ENODEV);
		window = allocations[gms];
	} else if (!resume) {
		u16 gc;

		/* Compared and written back in poulsback_sleep_validate_gtt. It is valid
		 * for this suspend only: a cancel and a finished resume clear it. */
		ret = pci_read_config_word(pci, PSB_GMCH_CTRL, &gc);
		if (ret || gc == U16_MAX) {
			*unknown = true;
			return POULSBACK_ERRSITE(ret ? pcibios_err_to_errno(ret) : -EIO);
		}
		p->poulsback_sleep_gmch = gc;
	}
	ret = pci_read_config_dword(pci, PSB_BSM, &stolen);
	/* As ASLS below: an Oak Trail stolen base reset to 0 is restored at resume
	 * (its wake writes it back); on Poulsbo it stays unknown, and another
	 * nonzero base is not ours to replace. */
	if (!ret && oaktrail && resume && !stolen && p->stolen_base) {
		ret = pci_write_config_dword(pci, PSB_BSM, p->stolen_base);
		if (!ret)
			ret = pci_read_config_dword(pci, PSB_BSM, &stolen);
	}
	if (ret || stolen == U32_MAX || stolen != p->stolen_base) {
		*unknown = true;
		return POULSBACK_ERRSITE(ret ? pcibios_err_to_errno(ret) : -ENODEV);
	}
	table_bytes = (aperture >> PAGE_SHIFT) * sizeof(u32);
	if (window <= table_bytes + PAGE_SIZE || !stolen || (stolen & (SZ_1M - 1)))
		return POULSBACK_ERRSITE(-ENODEV);
	vram = window - table_bytes - PAGE_SIZE;
	if (gtt->gatt_pages != aperture >> PAGE_SHIFT ||
	    gtt->gtt_pages != table_bytes >> PAGE_SHIFT ||
	    gtt->gtt_phys_start != (u64)stolen + vram + PAGE_SIZE || gtt->stolen_size != vram ||
	    p->vram_stolen_size != vram || p->gtt_mem != &pci->resource[PSB_GATT_RESOURCE])
		return POULSBACK_ERRSITE(-ENODEV);
	ret = poulsback_sleep_validate_bar(pci, PSB_GATT_RESOURCE, gtt->gatt_start, aperture,
					   unknown);
	if (!ret)
		ret = poulsback_sleep_validate_bar(pci, PSB_GTT_RESOURCE, gtt->gtt_start,
						   table_bytes, unknown);
	/* The PUnit's ports and islands (poulsback_chip_power.c); a video island on
	 * refuses, and resume turns it off again. */
	if (!ret && oaktrail)
		ret = oaktrail_sleep_ports(dev, resume, unknown);
	if (ret)
		return ret;

	ret = pci_read_config_dword(pci, PSB_ASLS, &asls);
	if (ret) {
		if (p->opregion.header)
			*unknown = true;
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	}
	if (!p->opregion.header)
		return 0;
	if (asls == U32_MAX) {
		*unknown = true;
		return POULSBACK_ERRSITE(-EIO);
	}
	if (asls == p->opregion.asls)
		return 0;
	/* A reset scratch word can be restored. A new nonzero pointer could
	 * designate a different firmware allocation and must not be replaced. */
	if (!resume || asls) {
		*unknown = true;
		return POULSBACK_ERRSITE(-ENODEV);
	}
	ret = pci_write_config_dword(pci, PSB_ASLS, p->opregion.asls);
	if (!ret)
		ret = pci_read_config_dword(pci, PSB_ASLS, &asls);
	if (ret)
		return POULSBACK_ERRSITE(pcibios_err_to_errno(ret));
	return asls == p->opregion.asls ? 0 : POULSBACK_ERRSITE(-ENODEV);
}

static int poulsback_sleep_validate_gtt(struct drm_device *dev, bool resume, bool *unknown)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 expected = dev_priv->gtt.gtt_phys_start | _PSB_PGETBL_ENABLED;
	u32 live = PSB_RVDC32(PSB_PGETBL_CTL);
	bool oaktrail = IS_MRST(dev);
	/* HW-GMA600-008: Oak Trail's enable bit reads 0 while the table is in use. */
	u32 mask = (u32)PAGE_MASK | (oaktrail ? 0 : _PSB_PGETBL_ENABLED);

	if (live == U32_MAX) {
		*unknown = true;
		return POULSBACK_ERRSITE(-ENODEV);
	}
	/* A live pre-suspend mapping mismatch is not a static refusal. */
	if (!resume && (live & mask) != (expected & mask)) {
		*unknown = true;
		return POULSBACK_ERRSITE(-ENODEV);
	}
	/* A nonzero foreign root may still be owned by firmware. */
	if (resume && (live & (u32)PAGE_MASK) &&
	    (live & (u32)PAGE_MASK) != (expected & (u32)PAGE_MASK)) {
		*unknown = true;
		return POULSBACK_ERRSITE(-ENODEV);
	}
	if (resume && oaktrail) {
		int gmch_before_write, gmch_write, gmch_after_write;

		gmch_before_write = poulsback_sleep_gmch_check(dev, unknown);
		if (gmch_before_write)
			return POULSBACK_ERRSITE(gmch_before_write);
		/* The Oak Trail wake order: the table enable, then the saved graphics
		 * control word with its enable, before any display register restore. */
		PSB_WVDC32(expected, PSB_PGETBL_CTL);
		gmch_write =
			pci_write_config_word(to_pci_dev(dev->dev), PSB_GMCH_CTRL,
					      dev_priv->poulsback_sleep_gmch | _PSB_GMCH_ENABLED);
		if (gmch_write)
			return POULSBACK_ERRSITE(pcibios_err_to_errno(gmch_write));
		gmch_after_write = poulsback_sleep_gmch_check(dev, unknown);
		if (gmch_after_write)
			return POULSBACK_ERRSITE(gmch_after_write);
		live = PSB_RVDC32(PSB_PGETBL_CTL);
	} else if (resume && (live & mask) != expected) {
		PSB_WVDC32(expected, PSB_PGETBL_CTL);
		live = PSB_RVDC32(PSB_PGETBL_CTL);
	}
	return live != U32_MAX && (live & mask) == (expected & mask) ? 0
								     : POULSBACK_ERRSITE(-ENODEV);
}

static int poulsback_save_sleep_gtt(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 i, count = p->gtt.gatt_pages;

	if (p->poulsback_sleep_gtt || !count ||
	    (u64)count * sizeof(u32) > (u64)p->gtt.gtt_pages * PAGE_SIZE)
		return -EINVAL;
	p->poulsback_sleep_gtt = kvmalloc_array(count, sizeof(u32), GFP_KERNEL);
	if (!p->poulsback_sleep_gtt)
		return -ENOMEM;
	p->poulsback_sleep_entries = count;
	mutex_lock(&p->gtt_mutex);
	for (i = 0; i < count; i++) {
		u32 entry = ioread32(p->gtt_map + i);

		if (entry == U32_MAX) {
			p->poulsback_sleep_entries = i;
			mutex_unlock(&p->gtt_mutex);
			return POULSBACK_ERRSITE(-EIO);
		}
		p->poulsback_sleep_gtt[i] = entry;
	}
	mutex_unlock(&p->gtt_mutex);
	return 0;
}

static int poulsback_restore_sleep_gtt(struct drm_device *dev)
{
	struct drm_psb_private *p = to_drm_psb_private(dev);
	u32 i;
	int ret = 0;

	if (!p->poulsback_sleeping || !p->poulsback_sleep_gtt ||
	    p->poulsback_sleep_entries != p->gtt.gatt_pages)
		return -EINVAL;
	mutex_lock(&p->gtt_mutex);
	for (i = 0; i < p->poulsback_sleep_entries; i++)
		iowrite32(p->poulsback_sleep_gtt[i], p->gtt_map + i);
	for (i = 0; i < p->poulsback_sleep_entries; i++)
		if (ioread32(p->gtt_map + i) != p->poulsback_sleep_gtt[i]) {
			ret = POULSBACK_ERRSITE(-EIO);
			break;
		}
	mutex_unlock(&p->gtt_mutex);
	return ret;
}

/*
 * The one body of every transition into a sleep: drain, save, isolate and stop,
 * then PCI state (D3hot for suspend, D0 for hibernation).
 */
static int poulsback_sleep_enter(struct device *device, pci_power_t state)
{
	struct pci_dev *pci = to_pci_dev(device);
	struct drm_device *dev = pci_get_drvdata(pci);
	struct drm_psb_private *p = to_drm_psb_private(dev);
	struct drm_crtc *crtc;
	bool unknown = false, irq_mmio_safe = false, intx_unchanged = false;
	int ret = poulsback_sleep_source(dev);

	if (ret)
		return ret;
	if (!READ_ONCE(p->poulsback_sleep_prepared) || p->poulsback_sleeping ||
	    p->poulsback_sleep_gtt)
		return -EBUSY;
	/* Reject an internally inconsistent cached table before touching IRQs. */
	if (!p->gtt.gatt_pages ||
	    (u64)p->gtt.gatt_pages * sizeof(u32) != (u64)p->gtt.gtt_pages * PAGE_SIZE)
		return POULSBACK_ERRSITE(-ENODEV);
	/* Prepare stopped the lid and connector polls; complete restarts them. */
	ret = poulsback_sleep_intx_inhibit(dev, &intx_unchanged);
	if (ret && intx_unchanged)
		return ret;
	if (ret)
		return poulsback_sleep_hold_all(dev, ret, "intx-inhibit");
	gma_irq_seal(dev);
	ret = poulsback_sleep_validate_pci(dev, false, &unknown, &irq_mmio_safe);
	if (!ret)
		ret = poulsback_sleep_validate_gtt(dev, false, &unknown);
	if (unknown)
		return poulsback_sleep_hold_all(dev, ret, "validate");
	if (!ret) {
		ret = poulsback_save_sleep_gtt(dev);
		if (ret == -EIO)
			return poulsback_sleep_hold_all(dev, ret, "gtt-save");
	}
	if (!ret) {
		WRITE_ONCE(p->poulsback_pm_i2c_owner, current);
		gma_quiesce_pipe_b(dev);
		ret = p->ops->save_regs(dev);
		WRITE_ONCE(p->poulsback_pm_i2c_owner, NULL);
		/* Oak Trail reports an unreadable live display register as -EIO. */
		if (IS_MRST(dev) && ret == -EIO)
			return poulsback_sleep_hold_all(dev, ret, "save");
		/* Oak Trail keeps a lit HDMI pipe B (save_regs restores pipe A
		 * alone): the user is told, as for every other refusal. */
		if (IS_MRST(dev) && ret == -EOPNOTSUPP)
			poulsback_sleep_refuse(dev, ret, "hdmi",
					       "the HDMI output is lit; turn it off first");
	}
	/* A previously enabled pin cannot be reopened without first masking
	 * its live source. An unsafe mapping must remain in HOLD. */
	if (ret && p->poulsback_intx_inhibited && !p->poulsback_intx_original_disabled &&
	    !irq_mmio_safe) {
		return poulsback_sleep_hold_all(dev, ret, "intx-unvalidated");
	}
	if (!gma_irq_unseal(dev, irq_mmio_safe)) {
		ret = ret ? ret : POULSBACK_ERRSITE(-EIO);
		return poulsback_sleep_hold_all(dev, ret, "validate-vblank");
	}
	if (ret) {
		if (p->poulsback_sleep_gtt)
			goto discard;
		goto poll;
	}
	/* Save at the last reversible point. The PCI core owns the standard
	 * restore in both normal resume and the devices-test abort path. */
	ret = pci_save_state(pci);
	if (ret) {
		ret = POULSBACK_ERRSITE(ret);
		goto discard;
	}
	ret = poulsback_engine_sleep_suspend(dev);
	if (!ret)
		ret = poulsback_video_sleep_suspend(dev);
	if (ret)
		goto discard;
	drm_for_each_crtc(crtc, dev) if (crtc->state->active && !to_gma_crtc(crtc)->mode_failed)
		drm_crtc_vblank_off(crtc);
	gma_irq_seal(dev);
	/* The drain may have serviced an unowned SGX event that recorded a source
	 * loss (sgx535_engine_irq_capture_locked): an unknown outcome, retained
	 * before any platform power transition. */
	ret = poulsback_sleep_source(dev);
	if (ret)
		return poulsback_sleep_hold_all(dev, ret, "source");
	ret = gma_irq_mask(dev);
	if (ret)
		return poulsback_sleep_hold_all(dev, ret, "irq-mask");
	gma_irq_uninstall(dev);
	ret = poulsback_sleep_intx_reinhibit(dev);
	if (ret)
		return poulsback_sleep_hold_all(dev, ret, "intx-teardown");
	psb_intel_opregion_asle_pause(dev);
	/* The HDMI function's line and work stop with the GPU's (pipe B is off:
	 * save_regs refuses otherwise). */
	poulsback_hdmi_sleep(dev, true);
	/* The IRQ route is down before the platform can cut either island.
	 * On Oak Trail with a CPU already offline (SMT off) the Q550 hangs if
	 * the other CPU idles deep while the graphics island is cut. Hibernation
	 * keeps the island on (the engine's CPU hotplug hold owns it after).
	 * Suspend to RAM cuts it as always, since an island left on hangs the
	 * CPU's return after the wake, and keeps the CPUs out of deep idle until
	 * the resume completes. */
	if (p->ops->sgx_power) {
		bool away = IS_MRST(dev) && num_online_cpus() < num_present_cpus();
		bool keep = away && state == PCI_D0;

		if (away && !keep && !cpu_latency_qos_request_active(&poulsback_sleep_qos))
			cpu_latency_qos_add_request(&poulsback_sleep_qos, POULSBACK_SLEEP_IDLE_US);
		ret = p->ops->sgx_power(dev, keep);
		if (!ret && keep)
			poulsback_engine_sleep_island(dev);
		if (ret)
			ret = POULSBACK_ERRSITE(ret);
	}
	/*
	 * Oak Trail's power_down stops what is lit, Poulsbo's does nothing. A
	 * pipe gma_quiesce_display could not turn off stops only here: its
	 * registers may not be read once it is off (HW-DISP-001), and a jump
	 * that fails restores them. The image's kernel tries again, so a
	 * failure does not cost the session.
	 */
	if (!ret && gma_loading_image() && !IS_MRST(dev) && psb_sleep_blank(dev))
		drm_warn(dev, "Display left lit before the restore\n");
	if (!ret)
		ret = p->ops->power_down(dev);
	if (!ret && state != PCI_D0)
		ret = pci_set_power_state(pci, state);
	if (!ret)
		ret = poulsback_sleep_check_dstate(pci, state);
	if (ret) {
		/* A failed power transition is unknown: do not reset or retry it. */
		poulsback_engine_sleep_resume(dev, ret);
		poulsback_video_sleep_resume(dev, ret);
		return poulsback_sleep_hold(dev, ret, "sleep");
	}
	if (IS_MRST(dev))
		oaktrail_sleep_islands_note(dev);
	drm_info(dev, "System sleep: GPU drained, %u GTT entries saved\n",
		 p->poulsback_sleep_entries);
	return 0;
discard:
	pci_load_saved_state(pci, NULL);
	kvfree(p->poulsback_sleep_gtt);
	p->poulsback_sleep_gtt = NULL;
	p->poulsback_sleep_entries = 0;
poll:
	p->poulsback_sleep_gmch = 0;
	if (p->poulsback_intx_inhibited) {
		int intx_ret = 0;

		/* Source mask stays closed if config restore is uncertain. */
		if (irq_mmio_safe) {
			gma_irq_seal(dev);
			intx_ret = gma_irq_mask(dev);
		}
		if (!intx_ret)
			intx_ret = poulsback_sleep_intx_restore(dev);
		if (intx_ret)
			return poulsback_sleep_hold_all(dev, intx_ret, "intx-cancel");
		if (irq_mmio_safe) {
			int publish_ret = poulsback_sleep_irq_publish(dev, "irq-cancel");

			if (publish_ret)
				return publish_ret;
		}
	}
	return ret;
}

int gma_system_suspend(struct device *device)
{
	return poulsback_sleep_enter(device, PCI_D3hot);
}

/*
 * Hibernation's freeze and power-off leave the function in D0. The PCI core
 * runs .thaw without returning a device to D0 (pci_pm_thaw) when the kernel
 * that loads an image gives up before the noirq phase, and firmware of this age may hang
 * entering S4 with graphics in D3 (i915_drm_suspend_late).
 */
int gma_system_freeze(struct device *device)
{
	return poulsback_sleep_enter(device, PCI_D0);
}

/*
 * The power-off runs after the image was written. A failed platform power-off
 * resumes this kernel through .restore with stolen memory never lost: the mark
 * keeps the console's text. A resumed image carries the mark clear, as the
 * snapshot predates this call.
 */
int gma_system_poweroff(struct device *device)
{
	struct drm_psb_private *p = to_drm_psb_private(pci_get_drvdata(to_pci_dev(device)));

	p->poulsback_poweroff_entered = true;
	return poulsback_sleep_enter(device, PCI_D0);
}

/*
 * Stolen memory is not part of a hibernation image, so it holds what the boot
 * left there. The console is cleared and redraws at the VT switch back; a
 * cursor that is still shown is loaded again.
 */
static void poulsback_restore_stolen(struct drm_device *dev)
{
	struct drm_crtc *crtc;

	psb_fbdev_clear(dev);
	drm_for_each_crtc(crtc, dev) if (crtc->cursor && crtc->cursor->state->fb)
		gma_cursor_load(crtc, crtc->cursor->state->fb);
}

/* Each lit pipe's vblanks, which sleep turned off. */
static void poulsback_sleep_vblank_on(struct drm_device *dev)
{
	struct drm_crtc *crtc;

	drm_for_each_crtc(crtc, dev)
	{
		if (!crtc->state->active || to_gma_crtc(crtc)->mode_failed)
			continue;
		/* vblank_off cleared the clock used for timestamping. */
		drm_calc_timestamping_constants(crtc, &crtc->state->adjusted_mode);
		drm_crtc_vblank_on(crtc);
	}
}

/* The one body of every way back; image: memory came from a hibernation image. */
static int poulsback_sleep_leave(struct device *device, bool image)
{
	struct pci_dev *pci = to_pci_dev(device);
	struct drm_device *dev = pci_get_drvdata(pci);
	struct drm_psb_private *p = to_drm_psb_private(dev);
	bool unknown = false, irq_mmio_safe = false, irq_attempted = false;
	int ret;

	if (p->poulsback_sleep_error)
		return p->poulsback_sleep_error;
	if (!p->poulsback_sleeping)
		return 0;
	ret = poulsback_sleep_source(dev);
	if (!ret)
		ret = poulsback_sleep_validate_pci(dev, true, &unknown, &irq_mmio_safe);
	if (!ret)
		ret = p->ops->power_up(dev);
	/* The PCI core restored the HDMI function before this phase. */
	if (!ret)
		poulsback_hdmi_sleep(dev, false);
	if (!ret)
		ret = gma_irq_mask(dev);
	/*
	 * Scanout left lit (firmware, an earlier kernel) stops before its GTT
	 * is replaced.
	 */
	if (!ret)
		ret = IS_MRST(dev) ? oaktrail_sleep_blank(dev) : psb_sleep_blank(dev);
	if (!ret)
		ret = poulsback_sleep_validate_gtt(dev, true, &unknown);
	if (!ret)
		ret = poulsback_restore_sleep_gtt(dev);
	if (!ret && image && !p->poulsback_poweroff_entered)
		poulsback_restore_stolen(dev);
	p->poulsback_poweroff_entered = false;
	if (!ret) {
		struct drm_crtc *lost;

		WRITE_ONCE(p->poulsback_pm_i2c_owner, current);
		ret = p->ops->restore_regs(dev);
		WRITE_ONCE(p->poulsback_pm_i2c_owner, NULL);
		/* The next DPMS on of any pipe is a full mode set: the sleep
		 * lost what restore_regs does not write (a pipe that was off;
		 * pipe B, the HDMI unit and its PLL on Oak Trail). An
		 * unchanged cursor is written again with it. */
		drm_for_each_crtc(lost, dev)
		{
			to_gma_crtc(lost)->programmed = false;
			if (!lost->state->active || to_gma_crtc(lost)->mode_failed)
				to_gma_crtc(lost)->cursor_lost = true;
		}
	}
	if (!ret)
		ret = psb_sgx_restore(dev);
	if (!ret) {
		irq_attempted = true;
		ret = gma_irq_install_masked(dev);
	}
	ret = poulsback_engine_sleep_resume(dev, ret);
	if (!ret) {
		ret = poulsback_video_sleep_resume(dev, 0);
		/* The engine just programmed takes the video's error: off
		 * before its handler goes, so the unpark feeds it no job. */
		if (ret)
			(void)poulsback_engine_sleep_resume(dev, ret);
	} else {
		(void)poulsback_video_sleep_resume(dev, ret);
	}
	if (ret) {
		int isolate_ret = 0;

		gma_irq_free(dev);
		if (irq_attempted)
			isolate_ret = poulsback_sleep_intx_reinhibit(dev);
		if (isolate_ret)
			drm_err(dev, "INTx isolation after resume failure: %d\n", isolate_ret);
		return poulsback_sleep_hold(dev, ret, "resume");
	}
	/* IRQ is installed but the VDC route remains masked until the
	 * function pin has been restored and verified. */
	ret = poulsback_sleep_intx_restore(dev);
	if (ret)
		return poulsback_sleep_hold_all(dev, ret, "intx-resume");
	ret = poulsback_sleep_irq_publish(dev, "irq-publish");
	if (ret)
		return ret;
	poulsback_sleep_vblank_on(dev);
	kvfree(p->poulsback_sleep_gtt);
	p->poulsback_sleep_gtt = NULL;
	p->poulsback_sleep_entries = 0;
	p->poulsback_sleep_gmch = 0;
	if (image) {
		psb_intel_opregion_restore(dev);
		p->poulsback_restored = true;
	}
	drm_info(dev, "System resume: display mappings and GPU restored\n");
	return 0;
}

int gma_system_resume(struct device *device)
{
	return poulsback_sleep_leave(device, false);
}

/*
 * The restore wrote every page of memory through cached mappings, and neither it
 * nor the hibernation core flushes them. The GPU's pages are write-combined and
 * the GPU does not snoop them, so the caches are written back before the first
 * access through either.
 */
int gma_system_restore(struct device *device)
{
	wbinvd_on_all_cpus();
	return poulsback_sleep_leave(device, true);
}
