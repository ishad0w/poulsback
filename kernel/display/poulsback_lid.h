/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2007, Intel Corporation.
 * SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
 */

/* The lid's poll, which switches the panel. */
#ifndef POULSBACK_LID_H
#define POULSBACK_LID_H

struct drm_psb_private;

/* Starts the poll, on a machine whose OpRegion has the lid's state. */
void psb_lid_init(struct drm_psb_private *dev_priv);
void psb_lid_pause(struct drm_psb_private *dev_priv);
void psb_lid_resume(struct drm_psb_private *dev_priv);
void psb_lid_fini(struct drm_psb_private *dev_priv);

#endif
