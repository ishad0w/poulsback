/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* cpu_power_control: opt-in CPU power controls of Bonnell Atoms (docs/hardware/cpu-power.md),
 * /sys/devices/system/cpu/poulsback_cpu_power_control. Nothing changes until a write. */
#ifndef POULSBACK_CPU_POWER_CONTROL_H
#define POULSBACK_CPU_POWER_CONTROL_H

/* psb_init's and psb_exit's. Start never fails the module: on other CPUs, without
 * poulsback.cpu_power_control=1 (off by default), or on any error it leaves the controls
 * out. Stop puts back what cpu_power_control changed. */
void poulsback_cpu_power_control_start(void);
void poulsback_cpu_power_control_stop(void);

#endif
