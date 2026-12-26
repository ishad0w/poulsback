/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* Tunnel Creek (Atom E6xx, 8086:4108): its chip setup, the GTT table the driver can own, and
 * the words of its display FIFO and LVDS port. */
#ifndef POULSBACK_TUNNEL_CREEK_H
#define POULSBACK_TUNNEL_CREEK_H

#include <linux/types.h>

#include <drm/drm_modes.h>

struct drm_device;
struct drm_encoder;
struct drm_psb_private;
struct psb_ops;

/* PP_CONTROL's word that unlocks the panel registers (HW-TNC-006) */
#define TNC_PANEL_UNLOCK 0xabcd0000

extern const struct psb_ops tnc_chip_ops;

bool tnc_gtt_firmware_root(struct drm_psb_private *dev_priv);
int tnc_gtt_own(struct drm_psb_private *dev_priv);
void tnc_gtt_disown(struct drm_psb_private *dev_priv);

void tnc_fifo(struct drm_device *dev);
u32 tnc_lvds_prepare(struct drm_encoder *encoder, const struct drm_display_mode *mode);

#endif
