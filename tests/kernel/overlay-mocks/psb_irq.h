// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `overlay` host suite's stand-in for <psb_irq.h>. */
static inline void gma_irq_route(struct drm_psb_private *dev_priv)
{
    PSB_WVDC32(~dev_priv->vdc_irq_mask, PSB_INT_MASK_R);
    PSB_WVDC32(dev_priv->vdc_irq_mask, PSB_INT_ENABLE_R);
}
