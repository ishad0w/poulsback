#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Record the legacy display path's register sequences and compare them to the golden log."""

from __future__ import annotations

import argparse
import difflib
import json
from pathlib import Path
import re
import resource
import shutil
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
# stage_sources is also tools/coverage.py's way to this fixture's stage.
from kernel_fixture import (  # noqa: E402
    command,
    identity,
    item,
    series_inputs,
    series_number,
    source_series,
    stage_sources,
    write_json,
)

FIXTURE = ROOT / "tests/kernel/test_display_modeset.c"
GOLDEN = ROOT / "tests/kernel/display-modeset.golden"

# Complete items of the patched gma500 files, in the order the fixture compiles them.
# A pattern names the first line of a function or initializer; its body runs to the
# matching brace (and the initializer's semicolon).
ITEMS = {
    "gma_display.h": (
        r"struct gma_clock_t \{",
        r"struct gma_range_t \{",
        r"struct gma_p2_t \{",
        r"struct gma_limit_t \{",
        r"struct gma_clock_funcs \{",
        r"struct gma_connector_state \{",
    ),
    "psb_drv.h": (r"struct psb_offset \{",),
    "psb_intel_drv.h": (
        r"struct psb_intel_crtc_state \{",
        r"static inline int gma_sdvo_pixel_multiplier\(",
    ),
    "psb_device.c": (r"static const struct psb_offset psb_regmap\[2\] =",),
    "oaktrail_device.c": (r"static const struct psb_offset oaktrail_regmap\[2\] =",),
    "gma_display.c": (
        r"bool gma_pipe_has_type\(",
        r"void gma_wait_for_vblank\(",
        r"static int gma_pipe_set_base_common\(",
        r"int gma_pipe_set_base\(",
        r"int gma_pipe_set_base_prepared\(",
        r"void gma_crtc_load_lut\(",
        r"bool gma_crtc_dpms_keeps_pipe\(",
        r"bool gma_crtc_plane_shown\(",
        r"void gma_crtc_dpms\(",
        r"void gma_cursor_load\(",
        r"void gma_cursor_update\(",
        r"void gma_crtc_save\(",
        r"void gma_crtc_restore\(",
        r"void gma_crtc_prepare\(",
        r"void gma_crtc_commit\(",
        r"struct drm_framebuffer \*gma_crtc_scanout_swap\(",
        r"void gma_crtc_scanout_release\(",
        r"void gma_crtc_disable\(",
        r"bool gma_pll_is_valid\(",
        r"bool gma_find_best_pll\(",
        r"static int gma_connector_slot\(",
        r"u64 \*gma_connector_property\(",
        r"int gma_connector_atomic_get_property\(",
        r"int gma_connector_atomic_set_value\(",
        r"void gma_connector_unapply\(",
        r"int gma_connector_apply\(",
    ),
    "psb_intel_lvds.c": (
        r"static u32 psb_intel_lvds_get_max_backlight\(",
        r"static void psb_intel_lvds_set_backlight\(",
        r"int psb_intel_lvds_wait_power\(",
        r"int psb_intel_lvds_set_power\(",
        r"static void psb_intel_lvds_encoder_dpms\(",
        r"static enum drm_mode_status psb_intel_lvds_mode_check\(",
        r"enum drm_mode_status psb_intel_lvds_mode_valid\(",
        r"static void psb_intel_lvds_pillarbox\(",
        r"static void psb_intel_lvds_letterbox\(",
        r"static bool psb_intel_lvds_fixup\(",
        r"static int psb_intel_lvds_atomic_set_property\(",
        r"int psb_intel_lvds_apply\(",
        r"static void psb_intel_lvds_prepare\(",
        r"static void psb_intel_lvds_commit\(",
        r"static void psb_intel_lvds_mode_set\(",
        r"static int psb_intel_lvds_get_modes_body\(",
        r"static int psb_intel_lvds_get_modes\(",
        r"bool psb_intel_lvds_mode_fixup\(",
        r"int psb_intel_lvds_atomic_check\(",
        r"static int psb_intel_lvds_connector_atomic_check\(",
        r"static const struct drm_encoder_helper_funcs psb_intel_lvds_helper_funcs =",
    ),
    "psb_intel_display.c": (
        r"static const struct gma_limit_t psb_intel_limits\[\] =",
        r"static const struct gma_limit_t \*psb_intel_limit\(",
        r"static void psb_intel_clock\(",
        r"static int psb_intel_panel_fitter_pipe\(",
        r"static bool psb_intel_crtc_mode_fixup\(",
        r"static bool psb_intel_crtc_pll\(",
        r"static void psb_intel_crtc_program\(",
        r"static int psb_intel_crtc_mode_set\(",
        r"static void psb_intel_cursor_init\(",
        r"static int psb_intel_cursor_atomic_check\(",
        r"static int psb_intel_cursor_prepare_fb\(",
        r"static void psb_intel_cursor_cleanup_fb\(",
        r"static int psb_intel_cursor_async_check\(",
        r"static void psb_intel_cursor_async_update\(",
        r"static bool psb_intel_cursor_done\(",
        r"static bool psb_intel_cursor_held\(",
        r"static int psb_intel_cursor_update_plane\(",
        r"static struct drm_framebuffer \*psb_intel_old_fb\(",
        r"static bool psb_intel_base_changed\(",
        r"static bool psb_intel_connectors_off\(",
        r"static int psb_intel_check_step\(",
        r"int psb_intel_atomic_check\(",
        r"static void psb_intel_encoders_dpms\(",
        r"static int psb_intel_connectors_dpms\(",
        r"static void psb_intel_set_config_dpms\(",
        r"static bool psb_intel_crtc_set_mode\(",
        r"static void psb_intel_cursors\(",
        r"static void psb_intel_atomic_commit_tail\(",
        r"static void psb_intel_commit_cleanup\(",
        r"static void psb_intel_commit_finish\(",
        r"struct psb_intel_commit \{",
        r"static void psb_intel_commit_work\(",
        r"static void psb_intel_count_swaps\(",
        r"int psb_intel_atomic_commit\(",
        r"void psb_intel_disable_unused\(",
        r"static int psb_intel_primary_atomic_check\(",
        r"static enum drm_mode_status psb_intel_crtc_mode_valid\(",
        r"bool psb_intel_crtc_get_scanout_position\(",
        r"const struct drm_crtc_helper_funcs psb_intel_helper_funcs =",
        r"const struct gma_clock_funcs psb_clock_funcs =",
    ),
    # The GTT helpers a display window and its images go through.
    "gtt.c": (
        r"int psb_gtt_allocate_resource\(",
        r"uint32_t psb_gtt_mask_pte\(",
        r"static u32 __iomem \*psb_gtt_entry\(",
        r"void psb_gtt_insert_pages\(",
        r"void psb_gtt_remove_pages\(",
    ),
    # psb_framebuffer_is_legacy, and the legacy ADDFB2's checks (psb_user_framebuffer_create's init).
    "framebuffer.c": (
        r"bool psb_framebuffer_is_legacy\(",
        r"static int psb_framebuffer_init\(",
        r"static void psb_create_scaling_property\(",
    ),
    "mmu.h": (r"struct psb_mmu_driver \{", r"struct psb_mmu_pt \{", r"struct psb_mmu_pd \{"),
    "mmu.c": (
        r"static void psb_mmu_flush_pd_locked\(",
        r"static void psb_mmu_set_pd_context_unguarded\(",
        r"static void psb_mmu_free_pt\(",
        r"static void psb_mmu_free_pagedir_unguarded\(",
        r"static void psb_mmu_driver_takedown_unguarded\(",
        r"static struct psb_mmu_driver \*psb_mmu_driver_init_unguarded\(",
    ),
    "gem.c": (
        r"static int psb_gem_pin_for\(",
        r"int psb_gem_display_pin\(",
        r"static void psb_gem_unpin_for\(",
        r"void psb_gem_display_unpin\(",
        r"static struct dma_buf \*psb_gem_export\(",
        r"static int psb_gem_mmap\(",
        r"static vm_fault_t psb_gem_fault\(struct vm_fault \*vmf\)\n\{",
    ),
    # The SDVO encoder's mode set, DPMS, restore, connector check and property body over
    # the fixture's recording command model (psb_intel_sdvo_write_cmd and read_response).
    "psb_intel_sdvo.c": (
        r"static const char \*tv_format_names\[\] =",
        r"struct psb_intel_sdvo \{",
        r"struct psb_intel_sdvo_connector \{",
        r"static struct psb_intel_sdvo \*to_psb_intel_sdvo\(",
        r"static struct psb_intel_sdvo \*intel_attached_sdvo\(",
        r"static void psb_intel_sdvo_write_sdvox\(",
        r"static bool psb_intel_sdvo_set_value\(",
        r"static bool\npsb_intel_sdvo_get_value\(",
        r"static bool psb_intel_sdvo_set_target_input\(",
        r"static bool psb_intel_sdvo_get_trained_inputs\(",
        r"static bool psb_intel_sdvo_set_active_outputs\(",
        r"static bool psb_intel_sdvo_set_encoder_power_state\(",
        r"static bool psb_intel_sdvo_set_target_output\(",
        r"static bool psb_intel_sdvo_set_timing\(",
        r"static bool psb_intel_sdvo_set_input_timing\(",
        r"static bool psb_intel_sdvo_set_output_timing\(",
        r"static bool psb_intel_sdvo_set_clock_rate_mult\(",
        r"static void psb_intel_sdvo_get_dtd_from_mode\(",
        r"static bool psb_intel_sdvo_set_encode\(",
        r"static bool psb_intel_sdvo_set_colorimetry\(",
        r"static bool psb_intel_sdvo_set_avi_infoframe\(",
        r"static bool psb_intel_sdvo_set_tv_format\(",
        r"static void psb_intel_sdvo_mode_set\(",
        r"static void psb_intel_sdvo_dpms\(",
        r"static int psb_intel_sdvo_restore\(",
        r"static int psb_intel_sdvo_atomic_set_property\(",
        r"static int psb_intel_sdvo_connector_atomic_check\(",
        r"static int\npsb_intel_sdvo_set_property_body\(",
    ),
    "psb_drv.c": (r"static void psb_lastclose\(",),
    "psb_irq.c": (
        r"static inline u32 gma_pipestat\(",
        r"void gma_enable_pipestat\(",
        r"void gma_disable_pipestat\(",
        r"static void gma_pipe_event_handler\(",
    ),
    "power.c": (
        r"int gma_display_get\(",
        r"int gma_display_cycle_wait\(",
        r"void gma_display_put\(",
        r"void gma_display_bind\(",
        r"void gma_display_unbind\(",
    ),
    "oaktrail_crtc.c": (
        r"static void mrst_lvds_clock\(",
        r"static bool mrst_lvds_find_best_pll\(const struct gma_limit_t \*limit,\n\t\t\t\t    struct drm_crtc \*crtc, int target,\n\t\t\t\t    int refclk, struct gma_clock_t \*best_clock\)\n\{",
        r"static const struct gma_limit_t mrst_limits\[\] =",
        r"static const u32 oaktrail_m_converts\[\] =",
        r"static const struct gma_limit_t \*mrst_lvds_limit\(",
        r"static const struct gma_limit_t \*mrst_limit\(",
        r"int oaktrail_lvds_pll_clock\(",
        r"static void mrst_print_pll\(",
        r"static int oaktrail_panel_fitter_pipe\(",
        r"static void oaktrail_crtc_dpms\(",
        r"static int oaktrail_crtc_mode_set\(",
        r"const struct drm_crtc_helper_funcs oaktrail_helper_funcs =",
    ),
    "oaktrail_lvds.c": (
        r"static void oaktrail_lvds_mode_set\(",
        r"static void oaktrail_lvds_panel_clock\(",
    ),
}
# What a series after 6.1 has in place of an item: from this series on, {file: patterns}.
LATER_ITEMS = {
    # The console is a DRM client, whose restore is the last close's.
    "6.6": {
        "psb_drv.c": (),
        "fbdev.c": (r"static int psb_fbdev_client_restore\(",),
    },
    # The core's drm_gem_fb_create_with_funcs makes the framebuffer after gma500's checks.
    "7.3": {
        "framebuffer.c": (
            r"bool psb_framebuffer_is_legacy\(",
            r"static struct drm_framebuffer \*\npsb_user_framebuffer_create\(",
            r"static void psb_create_scaling_property\(",
        ),
    },
}
# Single-line definitions the bodies use, from the same patched files.
DEFINES = {
    "psb_reg.h": r"#define (?:PSB_CR_BIF_(?:CTRL|DIR_LIST_BASE[01])|_PSB_CB_CTRL_(?:INVALDC|CLEAR_FAULT))\s[^\n]*",
    "psb_intel_drv.h": r"#define INTEL_OUTPUT_\w+ \d+",
    "psb_intel_display.c": r"#define (?:INTEL_LIMIT_I9XX_\w+|PSB_CURSOR_SIZE)\s+\d+",
    "psb_intel_lvds.c": r"#define (?:BRIGHTNESS_MAX_LEVEL|BLC_POLARITY_\w+|PSB_BACKLIGHT_PWM_POLARITY_BIT_CLEAR)\s[^\n]*",
    "oaktrail_crtc.c": r"#define MRST_(?:LIMIT|DOT|M|P1)_\w+\s+\d+",
    "gma_display.c": r"#define GMA_PLL_INVALID\(s\)[^\n]*",
    "psb_intel_sdvo.c": r"#define (?:SDVO_(?:LVDS|TV)_MASK|IS_TV_OR_LVDS\(c\))\s[^\n]*",
    "psb_drv.h": r"#define (?:_?PSB_PGETBL_\w+|PSB_MMU_\w+_MEMORY|PSB_PTE_\w+)[ \t][^\n]*",
}
# The typed source path (kernel/display, plain files in the tree) and the
# boundaries it compiles over, by path, in the fixture's order.
PROJECT_ITEMS = {
    "kernel/display/poulsback_display_vblank.h": (
        r"static inline sgx535_u32 poulsback_display_vblank_count\(",
    ),
    "kernel/source/sgx535_source_epoch.h": (
        r"enum sgx535_epoch_loss \{",
        r"struct sgx535_epoch_snapshot \{",
    ),
    "kernel/memory/poulsback_vm_layout.h": (r"enum poulsback_vm_status \{",),
    "kernel/memory/poulsback_vm_layout.c": (
        r"enum poulsback_vm_status poulsback_vm_pte\(",
        r"int poulsback_vm_scanout_view_ok\(",
    ),
    "kernel/display/poulsback_display.h": (
        r"struct poulsback_display_window \{",
        r"struct poulsback_display_image \{",
    ),
    "kernel/display/poulsback_display_psb_source.h": (
        r"enum poulsback_display_flip_kind \{",
        r"struct poulsback_display_flip_record \{",
        r"struct poulsback_display_flips \{",
        r"struct poulsback_display_park \{",
    ),
    "kernel/display/poulsback_display.c": (
        r"int poulsback_display_window_init\(",
        r"void poulsback_display_window_fini\(",
        r"int poulsback_display_exit\(",
        r"int poulsback_display_enter\(",
        r"int poulsback_display_gtt_store\(",
        r"static int store_words\(",
        r"int poulsback_display_map\(",
        r"int poulsback_display_unmap\(",
        r"u32 poulsback_display_offset\(",
    ),
    "kernel/display/poulsback_display_psb_source.c": (
        r"static struct drm_framebuffer \*psb_plane_fb\(",
        r"static struct drm_crtc \*psb_plane_crtc\(",
        r"static bool psb_mode_fits\(",
        r"static bool psb_base_geometry\(",
        r"static bool psb_fb_layout\(",
        r"static bool psb_legacy_layout\(",
        r"static bool psb_fb_covers\(",
        r"struct poulsback_display_owner \{",
        r"static struct poulsback_display_owner \*psb_owner\(",
        r"bool poulsback_display_psb_source_retained\(",
        r"struct psb_pipe_position \{",
        r"static int psb_pipe_position\(",
        r"static void psb_flips_record\(",
        r"static int psb_owner_legacy\(",
        r"static u32 psb_legacy_pixformat\(",
        r"static int psb_owner_regmap\(",
        r"static void psb_plane_read\(",
        r"static bool psb_words_show\(",
        r"static int psb_owner_words\(",
        r"static bool psb_plane_lost\(",
        r"void poulsback_display_psb_plane_audit\(",
        r"bool poulsback_display_psb_pipe_running\(",
        r"bool poulsback_display_psb_pipe_held\(",
        r"static int psb_owner_create\(",
        r"struct psb_flip_release \{",
        r"static void psb_flip_release_work\(",
        r"static bool psb_flip_settle_locked\(",
        r"static bool psb_flip_pending\(",
        r"static int psb_flip_refs\(",
        r"static void psb_flip_arm\(",
        r"static u32 psb_turn_writes\(",
        r"static int psb_rotate_store\(",
        r"static int psb_owner_store_enter\(",
        r"static int psb_owner_store_exit\(",
        r"static int psb_owner_store\(",
        r"static int psb_owner_store_dark\(",
        r"static int psb_owner_frames_after\(",
        r"static int psb_owner_fetch_done\(",
        r"static int psb_owner_reclaim\(",
        r"int poulsback_display_psb_retire\(",
        r"void poulsback_display_psb_pipe_stopping\(",
        r"static int psb_owner_witness\(",
        r"int poulsback_display_psb_pipe_stopped\(",
        r"int poulsback_display_psb_mode_base\(",
        r"bool poulsback_display_psb_stopped_back\(",
        r"bool poulsback_display_psb_unturn\(",
        r"static bool psb_owner_untyped\(",
        r"static int psb_owner_finish\(",
        r"static void psb_owner_undo\(",
        r"void poulsback_display_psb_drain\(",
        r"static bool psb_plane_scans_binding\(",
        r"int poulsback_display_psb_sleep_park\(",
        r"void poulsback_display_psb_finish\(",
        r"bool poulsback_display_psb_borrowed\(",
        r"static struct drm_framebuffer \*psb_plane_shows\(",
        r"int poulsback_display_psb_plane_check\(",
        r"enum psb_commit_kind \{",
        r"struct psb_commit_pipe \{",
        r"struct poulsback_display_psb_commit \{",
        r"int poulsback_display_psb_atomic_lock\(",
        r"int poulsback_display_psb_legacy_back\(",
        r"static int psb_check_typed\(",
        r"static int psb_check_late\(",
        r"static int psb_check_switch\(",
        r"int poulsback_display_psb_atomic_check\(",
        r"bool poulsback_display_psb_commit_async\(",
        r"bool poulsback_display_psb_event_real\(",
        r"static int psb_commit_pin\(",
        r"static int psb_commit_switch\(",
        r"static int psb_commit_flip\(",
        r"static bool psb_legacy_request_unchanged\(",
        r"static int psb_commit_legacy\(",
        r"static int psb_commit_legacy_pin\(",
        r"static void psb_commit_pipe_release\(",
        r"int poulsback_display_psb_commit_prepare\(",
        r"int poulsback_display_psb_prepare_writers\(",
        r"int poulsback_display_psb_prepare_fb\(",
        r"int poulsback_display_psb_commit_writers\(",
        r"static int psb_commit_store_off\(",
        r"static int psb_commit_store\(",
        r"static void psb_event_unknown\(",
        r"void poulsback_display_psb_event_error\(",
        r"bool poulsback_display_psb_commit_plane\(",
        r"void poulsback_display_psb_commit_dark\(",
        r"bool poulsback_display_psb_late\(",
        r"bool poulsback_display_psb_mode_set_return\(",
        r"bool poulsback_display_psb_commit_arm\(",
        r"void poulsback_display_psb_commit_free\(",
        r"void poulsback_display_psb_vblank\(",
        r"static u32 psb_display_cursor_hash\(",
        r"static bool psb_display_show_pipe\(",
        r"void poulsback_display_psb_priority\(",
        r"void poulsback_display_psb_priority_fini\(",
        r"void poulsback_display_psb_fifo\(",
        r"static void psb_display_show_fifo\(",
        r"static int psb_display_show\(",
        r"static int psb_position_show\(",
        r"struct psb_scanout \{",
        r"static u32 psb_scanout_bpp\(",
        r"static u32 psb_scanout_frame\(",
        r"struct psb_scanout_source \{",
        r"static bool psb_scanout_after\(",
        r"static const char \*psb_scanout_check\(",
        r"static void psb_scanout_take\(",
        r"static int psb_scanout_open\(",
        r"static ssize_t psb_scanout_read\(",
        r"static int psb_scanout_release\(",
        r"static int psb_flips_show\(",
        r"DEFINE_SHOW_ATTRIBUTE\(psb_display\);",
        r"DEFINE_SHOW_ATTRIBUTE\(psb_position\);",
        r"DEFINE_SHOW_ATTRIBUTE\(psb_flips\);",
        r"int poulsback_display_info_ioctl\(",
        r"void poulsback_display_debugfs_init\(",
    ),
    "include/uapi/poulsback/poulsback_bo_uapi.h": (r"struct poulsback_display_info \{",),
}
PROJECT_DEFINES = {
    "kernel/debug/poulsback_errsite.h": r"#define POULSBACK_(?:ERRSITE|REFUSE)\(err\) \(err\)",
    "kernel/debug/sgx535_debug.h": r"#define SGX535_DEBUG_DISPLAY [^\n]*",
    "kernel/memory/poulsback_vm_layout.h": r"#define POULSBACK_VM_(?:PAGE|PTE_VALID|PTE_SNOOPED) [^\n]*",
    "include/uapi/poulsback/poulsback_exec_uapi.h": r"#define POULSBACK_2D_STRIDE_ALIGN [^\n]*",
    "include/uapi/poulsback/poulsback_bo_uapi.h": r"#define POULSBACK_BO_ABI [^\n]*",
    "kernel/display/poulsback_display.h": (
        r"#define POULSBACK_DISPLAY_(?:SLOT_ALIGN|IMAGES|WINDOW) [^\n]*"
    ),
    "kernel/display/poulsback_display_psb_source.c": (
        r"#define PSB_(?:FINISH_POLL(?:_MS|S)|PLANE_ROTATE_180|FW_BLC[123]|MI_ARB_STATE|G_DEBUG(?:_DISPLAY_FIRST)?|DSPARB_EMGD|SCANOUT_MAX|STORE_PIPE_OFF) "
        r"[^\n]*"
    ),
}
PROJECT = tuple(ROOT / name for name in {**PROJECT_ITEMS, **PROJECT_DEFINES})


def extract_items(texts, items, defines, output):
    for name, pattern in defines.items():
        lines = re.findall(r"(?m)^" + pattern, texts[name])
        if not lines:
            raise ValueError(f"Missing source definitions in {name}: {pattern}")
        stem = Path(name).name.replace(".", "-")
        (output / (stem + "-defines.current.inc")).write_text("\n".join(lines) + "\n")
    for name, patterns in items.items():
        body = "".join(item(texts[name], pattern, name) for pattern in patterns)
        (output / (Path(name).name.replace(".", "-") + ".current.inc")).write_text(body)


def series_items(series):
    """ITEMS of a kernel series; a file it has no item of is left out."""
    items = dict(ITEMS)
    for first, later in LATER_ITEMS.items():
        if series_number(series) >= series_number(first):
            items.update(later)
    return {name: patterns for name, patterns in items.items() if patterns}


def extract(stage, output, series):
    items = series_items(series)
    texts = {name: (stage / name).read_text() for name in {*items, *DEFINES}}
    extract_items(texts, items, DEFINES, output)
    # What the CRTC's init declares of its gamma; the fixture checks that nothing is missing.
    gamma = r"(?m)^\t(?:drm_mode_crtc_set_gamma_size|drm_crtc_enable_color_mgmt)\(.*\);\n"
    (output / "crtc-gamma-init.current.inc").write_text(
        "".join(re.findall(gamma, texts["psb_intel_display.c"]))
    )
    texts = {name: (ROOT / name).read_text() for name in {*PROJECT_ITEMS, *PROJECT_DEFINES}}
    extract_items(texts, PROJECT_ITEMS, PROJECT_DEFINES, output)
    shutil.copyfile(stage / "psb_intel_reg.h", output / "psb_intel_reg.h")
    shutil.copyfile(stage / "psb_intel_sdvo_regs.h", output / "psb_intel_sdvo_regs.h")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--i386", action="store_true")
    parser.add_argument(
        "--update-golden",
        action="store_true",
        help="write the recorded log to the golden file instead of comparing",
    )
    args = parser.parse_args()
    source = args.linux_source.resolve(strict=True)
    series = source_series(source)
    output = args.output.absolute()
    if output.parent.resolve(strict=True) != output.parent:
        raise ValueError("Use a canonical output parent")
    inputs = (
        *series_inputs(series),
        FIXTURE,
        Path(__file__).resolve(),
        ROOT / "tools/kernel_fixture.py",
        *PROJECT,
    )
    project = [identity(path) for path in inputs]
    output.mkdir()  # Existing and partial outputs are never reused.
    selected, stage, patched = stage_sources(source, output, series)
    children = [patched]
    extract(stage, output, series)
    (output / "test.c").write_bytes(FIXTURE.read_bytes())
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    logs, binaries = {}, []
    for flavor in ("strict", "ubsan"):
        flags = [
            "-std=gnu11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wshadow",
            "-Wstrict-prototypes",
            "-Wno-unused-parameter",
            f"-DLINUX_SERIES={series_number(series)}",
        ]
        if args.i386:
            flags += ["-m32"]
        if flavor == "ubsan":
            flags += ["-fsanitize=undefined", "-fno-sanitize-recover=all"]
        binary = output / flavor
        children.append(
            command(
                ["/usr/bin/cc", *flags, "test.c", "-o", str(binary)], output, flavor + "-compile"
            )
        )
        elf = binary.read_bytes()[:20]
        if elf[:4] != b"\x7fELF" or (
            args.i386 and (elf[4] != 1 or int.from_bytes(elf[18:20], "little") != 3)
        ):
            raise ValueError("Unexpected compiled target")
        binaries.append(identity(binary))
        log = output / (flavor + ".log")
        children.append(command([str(binary)], output, flavor + "-run", log))
        logs[flavor] = log.read_bytes()
    if logs["strict"] != logs["ubsan"]:
        raise ValueError("Strict and UBSAN logs differ")
    if project != [identity(path) for path in inputs]:
        raise ValueError("Project inputs changed")
    if selected != {relative: identity(source / relative) for relative in selected}:
        raise ValueError("Linux inputs changed")
    recorded = logs["strict"]
    if args.update_golden:
        GOLDEN.write_bytes(recorded)
        status = "GOLDEN_WRITTEN"
    else:
        golden = GOLDEN.read_bytes()
        if golden != recorded:
            (output / "golden.diff").write_text(
                "".join(line + "\n" for line in diff(golden.decode(), recorded.decode()))
            )
            status = "FAIL_DISPLAY_MODESET_SEQUENCE"
        else:
            status = "PASS_DISPLAY_MODESET_SEQUENCE"
    report = {
        "status": status,
        "scope": "I386_RAM_CPU" if args.i386 else "HOST_RAM_CPU",
        "project_inputs": project,
        "golden": identity(GOLDEN),
        "events": recorded.count(b"\n"),
        "linux_inputs": selected,
        "patched_sources": [identity(stage / name) for name in sorted(series_items(series))],
        "binaries": binaries,
        "children": children,
        "hardware": False,
    }
    write_json(output / "report.json", report)
    print(
        json.dumps(
            {"status": status, "events": report["events"], "report": str(output / "report.json")}
        )
    )
    return 0 if status != "FAIL_DISPLAY_MODESET_SEQUENCE" else 1


def diff(golden, recorded):
    return difflib.unified_diff(
        golden.splitlines(), recorded.splitlines(), "golden", "recorded", lineterm="", n=2
    )


if __name__ == "__main__":
    raise SystemExit(main())
