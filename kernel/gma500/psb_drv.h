/* SPDX-License-Identifier: GPL-2.0-only */
/**************************************************************************
 * Copyright (c) 2007-2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#ifndef _PSB_DRV_H_
#define _PSB_DRV_H_

#include <linux/kref.h>
#include <linux/mm_types.h>

#include <drm/drm_device.h>

#include "gtt.h"
#include "intel_bios.h"
#include "oaktrail.h"
#include "opregion.h"
#include "power.h"
#include "poulsback_acpi_backlight.h"
#include "poulsback_chip_power.h"
#include "poulsback_compat.h"
#include "poulsback_display_psb_source.h"
#include "poulsback_engine_power.h"
#include "poulsback_lid.h"
#include "poulsback_overlay_regs.h"
#include "psb_intel_drv.h"
#include "psb_reg.h"

#define DRIVER_AUTHOR "Alan Cox <alan@linux.intel.com> and others; ishad0w and the poulsback contributors"

#define DRIVER_NAME "poulsback"
#define DRIVER_DESC "DRM driver for the Intel GMA500 (poulsback)"
#define DRIVER_DATE "20260201" /* before 6.18 */

#define DRIVER_MAJOR 1
#define DRIVER_MINOR 0
#define DRIVER_PATCHLEVEL 0

/* Append new drm mode definition here, align with libdrm definition */
#define DRM_MODE_SCALE_NO_SCALE   	2

#define IS_MRST(drm) ((to_pci_dev((drm)->dev)->device & 0xfff0) == 0x4100)
/* Tunnel Creek (Atom E6xx, HW-TNC-001 to HW-TNC-016): IS_MRST matches it too. */
#define IS_TNC(drm) (to_pci_dev((drm)->dev)->device == 0x4108)

/* HW-TNC-008: the numbers of Tunnel Creek's I2C buses. The driver of the companion chip's controller
 * takes number 0 or fails, and loads later. */
#define TNC_I2C_GMBUS 32 /* the first of GMBUS_NUM_PORTS */
#define TNC_I2C_SDVO_DDC 40
#define TNC_I2C_LVDS_DDC 41

/* Hardware offsets */
#define PSB_VDC_OFFSET		 0x00000000
#define PSB_VDC_SIZE		 0x000080000
#define MRST_MMIO_SIZE		 0x0000C0000
#define PSB_SGX_SIZE		 0x8000
#define PSB_SGX_OFFSET		 0x00040000
#define MRST_SGX_OFFSET		 0x00080000

/* PCI resource identifiers */
#define PSB_MMIO_RESOURCE	 0
#define PSB_AUX_RESOURCE	 0
#define PSB_GATT_RESOURCE	 2
#define PSB_GTT_RESOURCE	 3

/* PCI configuration */
#define PSB_GMCH_CTRL		 0x52
#define PSB_BSM			 0x5C
#define PSB_ASLS		 0xFC
#define _PSB_GMCH_ENABLED	 0x4
#define PSB_PGETBL_CTL		 0x2020
#define _PSB_PGETBL_ENABLED	 0x00000001
#define PSB_SGX_2D_SLAVE_PORT	 0x4000
#define PSB_LPC_GBA		 0x44

/* TODO: To get rid of */
#define PSB_TT_PRIV0_LIMIT	 (256*1024*1024)
#define PSB_TT_PRIV0_PLIMIT	 (PSB_TT_PRIV0_LIMIT >> PAGE_SHIFT)

/* SGX side MMU definitions (these can probably go) */

/* Flags for external memory type field */
#define PSB_MMU_CACHED_MEMORY	  0x0001	/* Bind to MMU only */
#define PSB_MMU_RO_MEMORY	  0x0002	/* MMU RO memory */
#define PSB_MMU_WO_MEMORY	  0x0004	/* MMU WO memory */

/* PTE's and PDE's */
#define PSB_PDE_MASK		  0x003FFFFF
#define PSB_PDE_SHIFT		  22
#define PSB_PTE_SHIFT		  12

/* Cache control */
#define PSB_PTE_VALID		  0x0001	/* PTE / PDE valid */
#define PSB_PTE_WO		  0x0002	/* Write only */
#define PSB_PTE_RO		  0x0004	/* Read only */
#define PSB_PTE_CACHED		  0x0008	/* CPU cache coherent */

/* VDC registers and bits */
#define PSB_MSVDX_CLOCKGATING	  0x2064
#define PSB_TOPAZ_CLOCKGATING	  0x2068
#define PSB_HWSTAM		  0x2098
#define PSB_INSTPM		  0x20C0
#define PSB_INT_IDENTITY_R        0x20A4
#define _PSB_IRQ_ASLE		  (1<<0)
#define _MDFLD_PIPEC_EVENT_FLAG   (1<<2)
#define _MDFLD_PIPEC_VBLANK_FLAG  (1<<3)
#define _PSB_DPST_PIPEB_FLAG      (1<<4)
#define _MDFLD_PIPEB_EVENT_FLAG   (1<<4)
#define _PSB_VSYNC_PIPEB_FLAG	  (1<<5)
#define _PSB_DPST_PIPEA_FLAG      (1<<6)
#define _PSB_PIPEA_EVENT_FLAG     (1<<6)
#define _PSB_VSYNC_PIPEA_FLAG	  (1<<7)
#define _PSB_IRQ_DISP_HOTSYNC	  (1<<17)
#define _PSB_IRQ_SGX_FLAG	  (1<<18)
#define _PSB_IRQ_MSVDX_FLAG	  (1<<19)
#define _LNC_IRQ_TOPAZ_FLAG	  (1<<20)

#define _PSB_PIPE_EVENT_FLAG	(_PSB_VSYNC_PIPEA_FLAG | \
				 _PSB_VSYNC_PIPEB_FLAG)

#define PSB_INT_IDENTITY_R	  0x20A4
#define PSB_INT_MASK_R		  0x20A8
#define PSB_INT_ENABLE_R	  0x20A0

#define GPIOA			0x5010
#define GPIOB			0x5014
#define GPIOC			0x5018
#define GPIOD			0x501c
#define GPIOE			0x5020
#define GPIOF			0x5024
#define GPIOG			0x5028
#define GPIOH			0x502c
#define GPIO_CLOCK_DIR_MASK		(1 << 0)
#define GPIO_CLOCK_DIR_IN		(0 << 1)
#define GPIO_CLOCK_DIR_OUT		(1 << 1)
#define GPIO_CLOCK_VAL_MASK		(1 << 2)
#define GPIO_CLOCK_VAL_OUT		(1 << 3)
#define GPIO_CLOCK_VAL_IN		(1 << 4)
#define GPIO_CLOCK_PULLUP_DISABLE	(1 << 5)
#define GPIO_DATA_DIR_MASK		(1 << 8)
#define GPIO_DATA_DIR_IN		(0 << 9)
#define GPIO_DATA_DIR_OUT		(1 << 9)
#define GPIO_DATA_VAL_MASK		(1 << 10)
#define GPIO_DATA_VAL_OUT		(1 << 11)
#define GPIO_DATA_VAL_IN		(1 << 12)
#define GPIO_DATA_PULLUP_DISABLE	(1 << 13)

#define VCLK_DIVISOR_VGA0   0x6000
#define VCLK_DIVISOR_VGA1   0x6004
#define VCLK_POST_DIV	    0x6010

#define PSB_COMM_2D (PSB_ENGINE_2D << 4)
#define PSB_COMM_3D (PSB_ENGINE_3D << 4)
#define PSB_COMM_TA (PSB_ENGINE_TA << 4)
#define PSB_COMM_HP (PSB_ENGINE_HP << 4)
#define PSB_COMM_USER_IRQ (1024 >> 2)
#define PSB_COMM_USER_IRQ_LOST (PSB_COMM_USER_IRQ + 1)
#define PSB_COMM_FW (2048 >> 2)

#define PSB_UIRQ_VISTEST	       1
#define PSB_UIRQ_OOM_REPLY	       2
#define PSB_UIRQ_FIRE_TA_REPLY	       3
#define PSB_UIRQ_FIRE_RASTER_REPLY     4

#define PSB_2D_SIZE (256*1024*1024)
#define PSB_MAX_RELOC_PAGES 1024

#define PSB_LOW_REG_OFFS 0x0204
#define PSB_HIGH_REG_OFFS 0x0600

#define PSB_NUM_VBLANKS 2

#define PSB_WATCHDOG_DELAY (HZ * 2)

#define PSB_MAX_BRIGHTNESS		100

#define PSB_PWR_STATE_ON		1
#define PSB_PWR_STATE_OFF		2

#define PSB_PMPOLICY_NOPM		0
#define PSB_PMPOLICY_CLOCKGATING	1
#define PSB_PMPOLICY_POWERDOWN		2

#define PSB_PMSTATE_POWERUP		0
#define PSB_PMSTATE_CLOCKGATED		1
#define PSB_PMSTATE_POWERDOWN		2
#define PSB_PCIx_MSI_ADDR_LOC		0x94
#define PSB_PCIx_MSI_DATA_LOC		0x98

/* Medfield crystal settings */
#define KSEL_CRYSTAL_19 1
#define KSEL_BYPASS_19 5
#define KSEL_BYPASS_25 6
#define KSEL_BYPASS_83_100 7

struct drm_atomic_state;
struct drm_fb_helper;
struct drm_fb_helper_surface_size;
struct fb_info;
struct poulsback_hdmi;

struct opregion_header;
struct opregion_acpi;
struct opregion_swsci;
struct opregion_asle;

struct psb_intel_opregion {
	struct opregion_header *header;
	u32 asls;
	struct opregion_acpi *acpi;
	struct opregion_swsci *swsci;
	struct opregion_asle *asle;
	void *vbt;
	u32 __iomem *lid_state;
	struct work_struct asle_work;
	bool asle_ready;
};

struct sdvo_device_mapping {
	u8 initialized;
	u8 dvo_port;
	u8 target_addr;
	u8 dvo_wiring;
	u8 i2c_pin;
	u8 i2c_speed;
	u8 ddc_pin;
};

struct intel_gmbus {
	struct i2c_adapter adapter;
	struct i2c_adapter *force_bit;
	bool hw_only; /* never bit-banged, the STOP a cycle of its own (HW-TNC-008, -010) */
	u32 reg0;
};

/* Register offset maps */
struct psb_offset {
	u32	fp0;
	u32	fp1;
	u32	cntr;
	u32	conf;
	u32	src;
	u32	dpll;
	u32	dpll_md;
	u32	htotal;
	u32	hblank;
	u32	hsync;
	u32	vtotal;
	u32	vblank;
	u32	vsync;
	u32	stride;
	u32	size;
	u32	pos;
	u32	surf;
	u32	base;
	u32	status;
	u32	linoff;
	u32	palette;
};

/*
 *	Register save state. This is used to hold the context when the
 *	device is powered off. In the case of Oaktrail this can (but does not
 *	yet) include screen blank. Operations occuring during the save
 *	update the register cache instead.
 */

/* Common status for pipes */
struct psb_pipe {
	u32	fp0;
	u32	fp1;
	u32	cntr;
	u32	conf;
	u32	src;
	u32	dpll;
	u32	htotal;
	u32	hblank;
	u32	hsync;
	u32	vtotal;
	u32	vblank;
	u32	vsync;
	u32	stride;
	u32	surf;
	u32	linoff;
	u32	tileoff;
	u32	palette[256];
};

struct psb_state {
	uint32_t saveLVDS;
	uint32_t savePP_CONTROL;
	uint32_t savePFIT_CONTROL;
	uint32_t saveDSPARB;
	uint32_t savePFIT_AUTO_RATIOS;
	uint32_t savePFIT_PGM_RATIOS;
	uint32_t savePP_ON_DELAYS;
	uint32_t savePP_OFF_DELAYS;
	uint32_t savePP_DIVISOR;
	uint32_t saveBCLRPAT_A;
	uint32_t savePERF_MODE;
	uint32_t saveDSPFW1;
	uint32_t saveDSPFW2;
	uint32_t saveDSPFW3;
	uint32_t saveDSPFW4;
	uint32_t saveDSPFW5;
	uint32_t saveDSPFW6;
	uint32_t saveCHICKENBIT;
	uint32_t saveDSPACURSOR_CTRL;
	uint32_t saveDSPACURSOR_BASE;
	uint32_t saveDSPACURSOR_POS;
};

/* cdv_sleep_regs' values, the panel's power control, and the PCI byte that scales the backlight */
struct cdv_state {
	u32 regs[18], pp_control;
	u8 lbpc;
};

struct psb_save_area {
	struct psb_pipe pipe[3];
	struct psb_state psb;
	struct cdv_state cdv;
	uint32_t saveBLC_PWM_CTL2;
	uint32_t saveBLC_PWM_CTL;
};

struct psb_ops;

#define PSB_NUM_PIPE		3

struct drm_psb_private {
	struct drm_device dev;

	struct pci_dev *aux_pdev; /* Currently only used by mrst */
	struct pci_dev *lpc_pdev; /* Currently only used by mrst */
	const struct psb_ops *ops;
	const struct psb_offset *regmap;

	/* The VBT's child devices, and its LVDS and DPLL settings below: Cedarview reads them */
	struct child_device_config *child_dev;
	int child_dev_num;

	struct psb_gtt gtt;

	struct page *scratch_page;
	u32 __iomem *gtt_map;
	uint32_t stolen_base;
	u8 __iomem *vram_addr;
	unsigned long vram_stolen_size;
	u16 gmch_ctrl;		/* Saved GTT setup */
	u32 pge_ctl;

	struct mutex gtt_mutex;
	struct resource *gtt_mem;	/* Our PCI resource */

	struct mutex mmap_mutex;

	struct page *sgx_empty_pd;	/* context 0's (poulsback_sgx.c) */
	u32 sgx_revision;		/* the core's, as the probe read it */

	/* Register base */
	resource_size_t vdc_phys_start;
	uint8_t __iomem *sgx_reg;
	uint8_t __iomem *vdc_reg;
	uint8_t __iomem *aux_reg; /* Auxillary vdc pipe regs */
	uint16_t lpc_gpio_base;

	/* Fencing / irq */
	uint32_t vdc_irq_mask;
	uint32_t pipestat[PSB_NUM_PIPE];
	/* Protected by irqmask_lock; valid across a sealed sleep. */
	u32 poulsback_vblank_count[PSB_NUM_PIPE];
	u32 poulsback_vblank_disable_pending;

	spinlock_t irqmask_lock;
	/* Oak Trail's PIPEBCONF read and FIFO split writes (oaktrail_crtc_dpms). */
	spinlock_t poulsback_fifo_lock;
	bool irq_enabled;

	/* Power */
	bool pm_initialized;
	bool chip_initialized, gtt_initialized, gem_initialized;

	/* Modesetting */
	struct psb_intel_mode_device mode_dev;
	bool modeset;	/* true if we have done the mode_device setup */

	struct drm_crtc *plane_to_crtc_mapping[PSB_NUM_PIPE];
	/* Bounded roots for the existing static PSB source owners. */
	struct poulsback_display_owner *poulsback_display_owners[2];
	/* A pipe the hardware no longer shows as its state has it, until a
	 * mode set (poulsback_display_psb_plane_audit). */
	bool poulsback_display_plane_lost[2];
	/* Oak Trail pipe A: a turned typed front's return on a stopped pipe
	 * leaves the plane turned; the next legacy base change unturns it,
	 * with or without an owner left. */
	bool poulsback_display_unturn[2];
	u32 *poulsback_sleep_gtt;
	u32 poulsback_sleep_entries;
	u16 poulsback_sleep_gmch; /* graphics control at suspend (gmch_sleep_config) */
	bool cdv_panel; /* Cedarview: this board has an LVDS panel */
	int poulsback_sleep_error;
	bool poulsback_sleeping;
	/* The display state that a sleep turned off (gma_quiesce_display). */
	struct drm_atomic_state *poulsback_quiesced;
	bool poulsback_restored; /* memory came from a hibernation image, until complete */
	bool poulsback_poweroff_entered; /* .poweroff ran: stolen memory kept, until the way back */
	bool poulsback_intx_inhibited, poulsback_intx_original_disabled;
	/* Protected by dev.event_lock. */
	bool poulsback_sleep_prepared;
	/* An overlay display island cycle runs (poulsback_overlay_master_drop):
	 * gma_display_get refuses. Protected by dev.event_lock. */
	bool poulsback_display_cycling;
	/* That cycle left the display island in an unknown state (the gate
	 * stays closed): system sleep is refused until reboot. Protected by
	 * dev.event_lock. */
	bool poulsback_display_island_unknown;
	/* Held across that cycle and every APM island change (Oak Trail): no
	 * graphics or video island switches while the display island is off. */
	struct mutex poulsback_island_lock;
	/* The unbind teardown ran (PCI shutdown or unload); it runs once. */
	bool poulsback_released;
	/* An unload that kept the SGX (HOLD) released the display side, once. */
	bool poulsback_display_released;
	/* This driver found G_DEBUG bit 11 clear and set it (Poulsbo's display
	 * priority): the unload clears it again. */
	bool poulsback_display_priority_set;
	/* The PCI shutdown ran: remove and unload have nothing left to do. */
	bool poulsback_shut_down;
	struct task_struct *poulsback_pm_i2c_owner;
	/* Running I2C transfers; negative once the unload closed them. */
	atomic_t poulsback_i2c_users;
	unsigned int poulsback_display_users;
	/* Published nonstolen GEM bindings, each holding one display user. */
	unsigned int poulsback_display_bindings;
	struct poulsback_display_flips poulsback_display_flips;
	/* The flips' release work: drained at PCI remove, destroyed at unload. */
	struct workqueue_struct *poulsback_display_wq;
	struct drm_crtc *pipe_to_crtc_mapping[PSB_NUM_PIPE];
	uint32_t num_pipe;

	/* OSPM info (Power management base) (TODO: can go ?) */
	uint16_t ospm_base;

	/* gmbus */
	struct intel_gmbus *gmbus;
	uint8_t __iomem *gmbus_reg;

	/* FIXME: The mappings should be parsed from bios but for now we can
		  pretend there are no mappings available */
	struct sdvo_device_mapping sdvo_mappings[2];

	/* LVDS info */
	struct drm_display_mode *lfp_lvds_vbt_mode;
	struct drm_display_mode *sdvo_lvds_vbt_mode;

	struct bdb_lvds_backlight *lvds_bl; /* LVDS backlight info from VBT */
	struct gma_i2c_chan *lvds_i2c_bus; /* FIXME: Remove this? */

	/* Feature bits from the VBIOS */
	unsigned int lvds_dither:1;
	unsigned int lvds_use_ssc:1;
	int lvds_ssc_freq;
	bool is_lvds_on;
	bool lvds_enabled_in_vbt;
	bool dplla_96mhz;

	unsigned int core_freq;
	uint32_t iLVDS_enable;

	/* MID specific */
	bool use_msi;
	bool has_gct;
	struct oaktrail_gct_data gct_data;

	/* Oaktrail HDMI state */
	struct poulsback_hdmi *hdmi; /* the Oak Trail HDMI function, or NULL */

	/* Register state */
	struct psb_save_area regs;

	/* Hotplug handling */
	struct work_struct hotplug_work;

	/* LID-Switch */
	struct delayed_work lid_work;
	bool lid_enabled;
	u32 lid_last_state;
	struct psb_intel_opregion opregion;

	/* SGX resets that found a BIF fault pending (HW-BOOT-005). */
	u32 bif_reset_fault_clears;

	uint16_t apm_base;
	/* Oak Trail: APM_STS as the firmware handed it over (U32_MAX unknown). */
	u32 apm_sts_load;

	struct backlight_device *backlight_device;
	/* The panel's ACPI _BCM when ACPI video registered none (poulsback_acpi_backlight.c). */
	struct backlight_device *acpi_backlight;
	struct drm_property *backlight_property;
	bool backlight_enabled;
	int backlight_level;
	/* Its init failed: gma_backlight_* leave the firmware's level as it is. */
	bool backlight_uncontrolled;
	/* The firmware's framebuffer and console were removed. */
	bool taken_over;
	uint32_t blc_adj1;
	uint32_t blc_adj2;

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
	struct drm_fb_helper *fb_helper; /* fbdev_6_1.c's */
#endif

	/* HW-TNC-005: the GTT table the driver owns, NULL while the firmware's
	 * table is in use. */
	struct page *tnc_gtt_table;
	unsigned int tnc_gtt_order;
};

static inline struct drm_psb_private *to_drm_psb_private(struct drm_device *dev)
{
	return container_of(dev, struct drm_psb_private, dev);
}

/* Operations for each board type */
struct psb_ops {
	const char *name;
	int pipes;		/* Number of output pipes */
	int sgx_offset;		/* Base offset of SGX device */
	int mmio_size;		/* Bytes of the register BAR (system sleep) */
	const struct poulsback_gpu *gpu;	/* its core (poulsback_gpu.h) */
	/* its decoder (poulsback_msvdx_platform.h), NULL: none that the driver runs */
	const struct poulsback_msvdx_platform *msvdx;
	int hdmi_mask;		/* Mask of HDMI CRTCs */
	int lvds_mask;		/* Mask of LVDS CRTCs */
	int sdvo_mask;		/* Mask of SDVO CRTCs */
	int cursor_needs_phys;  /* If cursor base reg need physical address */
	u32 vblank_irq[2];	/* IIR bit that carries each pipe's vblank */
	u32 max_vblank_count;	/* Largest value of the pipes' frame counters */
	int vblank_late;	/* CRTCs whose count goes on past the hsync start (HW-TNC-012) */
	bool scan_lines;	/* The scan's place is read in lines: the pixel count stands still */
	/* The regmap's base is DSPxSURF, the plane fetches at DSPxSURF + DSPxLINOFF
	 * and takes its size from PIPExSRC; else it is DSPxBASE with DSPxSIZE. */
	bool plane_surf;
	int rotate_mask;	/* CRTCs whose primary plane turns 180 degrees */
	bool no_xrgb1555;	/* The primary plane has no 15-bit format (HW-TNC-016) */
	bool lvds_center;	/* The panel's mode set centres (scaling mode) */
	bool center_timings;	/* The commit's check centres instead, in the timings */
	bool pfit_mode;		/* PFIT_CONTROL has a pipe and a scaling mode field */
	u32 pgetbl_mask;	/* PGETBL_CTL bits that read back as written */
	u32 dspfw4;		/* DSPFW4 to DSPFW6 lie here; 0: at DSPFW4 */
	enum poulsback_overlay_chip overlay;

	/* Sub functions */
	struct drm_crtc_helper_funcs const *crtc_helper;
	const struct gma_clock_funcs *clock_funcs;

	/* Setup hooks */
	int (*chip_setup)(struct drm_device *dev);
	void (*chip_teardown)(struct drm_device *dev);
	/* Optional helper caller after modeset */
	void (*errata)(struct drm_device *dev);

	/* Display management hooks */
	int (*output_init)(struct drm_device *dev);
	int (*hotplug)(struct drm_device *dev); /* in the interrupt handler */
	void (*hotplug_enable)(struct drm_device *dev, bool on);
	/* Waits for the work that hotplug queued, once the polling ended (with hotplug) */
	void (*hotplug_flush)(struct drm_device *dev);
	/* System sleep (poulsback_sleep.c); a chip without sleep_blank has none */
	bool (*sleep_supported)(struct drm_device *dev); /* the board's part (optional) */
	/* The aperture and stolen window the PCI configuration names; a suspend
	 * saves what the wake loses of it, a resume writes that back */
	int (*sleep_window)(struct drm_device *dev, bool resume, u32 *aperture, u32 *window,
			    bool *unknown);
	int (*sleep_ports)(struct drm_device *dev, bool resume, bool *unknown); /* power ports (optional) */
	/* The aperture and its page table have no BAR: sleep_window names no sizes */
	bool sleep_no_gtt_bars;
	int (*sleep_blank)(struct drm_device *dev); /* stops every pipe left lit */
	/* Every sleep begins with all pipes off and ends with a full mode set: restore_regs
	 * brings no pipe back */
	bool sleep_pipes_off;
	/* The wake's own order to bring back the GTT at root (optional) */
	int (*sleep_gtt_wake)(struct drm_device *dev, u32 root, bool *unknown);
	/* Reads the outputs again once the sleep is over (optional) */
	void (*sleep_probe)(struct drm_device *dev);
	/* Power management hooks */
	void (*init_pm)(struct drm_device *dev);
	/* The SGX's power for the engine's idle power-down: on restores its
	 * power and clock gating, off may cut its island (psb_sgx_power). */
	int (*sgx_power)(struct drm_device *dev, bool on);
	/* Before the decoder's first access and after its last: Oak Trail switches
	 * the island, Cedarview only checks that its port is closed (optional). */
	int (*msvdx_power)(struct drm_device *dev, bool on);
	int (*save_regs)(struct drm_device *dev);
	int (*restore_regs)(struct drm_device *dev);
	void (*save_crtc)(struct drm_crtc *crtc);
	void (*restore_crtc)(struct drm_crtc *crtc);
	int (*power_up)(struct drm_device *dev);
	int (*power_down)(struct drm_device *dev);

	/* The FIFO's split and watermarks, after each gma_crtc_dpms (optional) */
	void (*update_wm)(struct drm_device *dev, struct drm_crtc *crtc);

	void (*lvds_bl_power)(struct drm_device *dev, bool on);
	/* The mode the firmware left on the panel's pipe, for a panel that neither
	 * EDID nor VBT describes; NULL: none that fits */
	struct drm_display_mode *(*lit_panel_mode)(struct drm_device *dev, struct drm_crtc *crtc);

	/* Backlight */
	int (*backlight_init)(struct drm_device *dev);
	void (*backlight_set)(struct drm_device *dev, int level);
	const char *backlight_name;
};

/* modesetting */
extern int psb_modeset_init(struct drm_device *dev);
extern void psb_modeset_cleanup(struct drm_device *dev);

/* framebuffer */
struct drm_framebuffer *psb_framebuffer_create(struct drm_device *dev,
					       const struct drm_format_info *info,
					       const struct drm_mode_fb_cmd2 *cmd,
					       struct drm_gem_object *obj);

int psb_fbdev_mmap(struct fb_info *info, struct vm_area_struct *vma);
void psb_fbdev_clear(struct drm_device *dev);

/* fbdev.c, on 6.1 fbdev_6_1.c */
int psb_fbdev_driver_fbdev_probe(struct drm_fb_helper *fb_helper,
				 struct drm_fb_helper_surface_size *sizes);
int psb_fbdev_setup(struct drm_psb_private *dev_priv);
void psb_fbdev_fini(struct drm_device *dev);

/* backlight.c */
int gma_backlight_init(struct drm_device *dev);
void gma_backlight_exit(struct drm_device *dev);
void gma_backlight_disable(struct drm_device *dev);
void gma_backlight_enable(struct drm_device *dev);
void gma_backlight_set(struct drm_device *dev, int v);

/* oaktrail_crtc.c */
extern const struct drm_crtc_helper_funcs oaktrail_helper_funcs;
int oaktrail_lvds_pll_clock(struct drm_device *dev, int target);
void oaktrail_sdvo_pll(struct drm_crtc *crtc, int target, struct gma_clock_t *best);
int oaktrail_panel_fitter_pipe(struct drm_device *dev);

/* oaktrail_device.c */
int oaktrail_aux_setup(struct drm_device *dev, struct pci_dev *aux);

/* oaktrail_lvds.c */
extern void oaktrail_lvds_init(struct drm_device *dev,
		    struct psb_intel_mode_device *mode_dev);

/* psb_intel_display.c */
extern const struct drm_crtc_helper_funcs psb_intel_helper_funcs;

/* psb_intel_lvds.c */
extern const struct drm_connector_funcs psb_intel_lvds_connector_funcs;
void psb_intel_lvds_connector_setup(struct drm_connector *connector);

/* gem.c */
extern int psb_gem_dumb_create(struct drm_file *file, struct drm_device *dev,
			struct drm_mode_create_dumb *args);

/* psb_device.c */
extern const struct psb_ops psb_chip_ops;
void psb_init_pm(struct drm_device *dev);
int psb_chip_sgx_power(struct drm_device *dev, bool on);

/* cdv_device.c */
extern const struct psb_ops cdv_chip_ops;

/* oaktrail_device.c */
extern const struct psb_ops oaktrail_chip_ops;
extern const struct psb_offset oaktrail_regmap[2];

/* Utilities */
static inline uint32_t REGISTER_READ(struct drm_device *dev, uint32_t reg)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	return ioread32(dev_priv->vdc_reg + reg);
}

static inline uint32_t REGISTER_READ_AUX(struct drm_device *dev, uint32_t reg)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	return ioread32(dev_priv->aux_reg + reg);
}

#define REG_READ(reg)	       REGISTER_READ(dev, (reg))
#define REG_READ_AUX(reg)      REGISTER_READ_AUX(dev, (reg))

/* Useful for post reads */
static inline uint32_t REGISTER_READ_WITH_AUX(struct drm_device *dev,
					      uint32_t reg, int aux)
{
	uint32_t val;

	if (aux)
		val = REG_READ_AUX(reg);
	else
		val = REG_READ(reg);

	return val;
}

#define REG_READ_WITH_AUX(reg, aux) REGISTER_READ_WITH_AUX(dev, (reg), (aux))

static inline void REGISTER_WRITE(struct drm_device *dev, uint32_t reg,
				  uint32_t val)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	iowrite32((val), dev_priv->vdc_reg + (reg));
}

static inline void REGISTER_WRITE_AUX(struct drm_device *dev, uint32_t reg,
				      uint32_t val)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	iowrite32((val), dev_priv->aux_reg + (reg));
}

#define REG_WRITE(reg, val)	REGISTER_WRITE(dev, (reg), (val))
#define REG_WRITE_AUX(reg, val)	REGISTER_WRITE_AUX(dev, (reg), (val))

static inline void REGISTER_WRITE_WITH_AUX(struct drm_device *dev, uint32_t reg,
				      uint32_t val, int aux)
{
	if (aux)
		REG_WRITE_AUX(reg, val);
	else
		REG_WRITE(reg, val);
}

#define REG_WRITE_WITH_AUX(reg, val, aux) REGISTER_WRITE_WITH_AUX(dev, (reg), (val), (aux))

static inline void REGISTER_WRITE16(struct drm_device *dev,
					uint32_t reg, uint32_t val)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	iowrite16((val), dev_priv->vdc_reg + (reg));
}

#define REG_WRITE16(reg, val)	  REGISTER_WRITE16(dev, (reg), (val))

static inline void REGISTER_WRITE8(struct drm_device *dev,
				       uint32_t reg, uint32_t val)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	iowrite8((val), dev_priv->vdc_reg + (reg));
}

#define REG_WRITE8(reg, val)		REGISTER_WRITE8(dev, (reg), (val))

#define PSB_WVDC32(_val, _offs)		iowrite32(_val, dev_priv->vdc_reg + (_offs))
#define PSB_RVDC32(_offs)		ioread32(dev_priv->vdc_reg + (_offs))


#define PSB_WMSVDX32(_val, _offs)	iowrite32(_val, dev_priv->msvdx_reg + (_offs))
#define PSB_RMSVDX32(_offs)		ioread32(dev_priv->msvdx_reg + (_offs))

#endif
