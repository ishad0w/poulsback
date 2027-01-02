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
import kernel_source  # noqa: E402

# stage_sources is also tools/coverage.py's way to this fixture's stage.
from kernel_fixture import (  # noqa: E402
    chip_data,
    command,
    identity,
    item,
    series_number,
    stage_sources,
    without_includes,
    write_json,
)

FIXTURE = ROOT / "tests/kernel/test_display_modeset.c"
TUNNEL_CREEK = ROOT / "kernel/integration/poulsback_tunnel_creek.c"
# Each run of the fixture by its argument, and its log. Cedarview's is a prediction from Linux's
# gma500, not a recording of a board.
GOLDENS = {
    None: ROOT / "tests/kernel/display-modeset.golden",
    "cedarview": ROOT / "tests/kernel/display-modeset-cedarview.golden",
}

# Complete items of the kernel/gma500 files, in the order the fixture compiles them.
# A pattern names the first line of a function or initializer; its body runs to the
# matching brace (and the initializer's semicolon).
ITEMS = {
    "gma_display.h": (
        r"struct gma_clock_t \{",
        r"struct gma_range_t \{",
        r"struct gma_p2_t \{",
        r"struct gma_limit_t \{",
        r"struct gma_clock_funcs \{",
    ),
    "psb_drv.h": (r"struct psb_offset \{",),
    "psb_intel_drv.h": (
        r"struct psb_intel_crtc_state \{",
        r"static inline int gma_sdvo_pixel_multiplier\(",
    ),
    "psb_device.c": (r"static const struct psb_offset psb_regmap\[2\] =",),
    "oaktrail_device.c": (r"const struct psb_offset oaktrail_regmap\[2\] =",),
    "cdv_device.c": (
        r"static const struct psb_offset cdv_regmap\[2\] =",
        r"static void cdv_firmware_off\(",
    ),
    "gma_display.c": (
        r"bool gma_pipe_has_type\(",
        r"void gma_wait_for_vblank\(",
        r"void gma_pipe_timings\(",
        r"static int gma_pipe_set_base_common\(",
        r"int gma_pipe_set_base\(",
        r"void gma_pipe_set_base_prepared\(",
        r"void gma_crtc_load_lut\(",
        r"void gma_crtc_dpms\(",
        r"void gma_crtc_save\(",
        r"void gma_crtc_restore\(",
        r"void gma_crtc_prepare\(",
        r"void gma_crtc_commit\(",
        r"void gma_crtc_disable\(",
        r"bool gma_pll_is_valid\(",
        r"bool gma_find_best_pll\(",
        r"void gma_encoder_prepare\(",
        r"void gma_encoder_commit\(",
    ),
    "psb_intel_lvds.c": (
        r"static u32 psb_intel_lvds_get_max_backlight\(",
        r"static void psb_intel_lvds_set_backlight\(",
        r"int psb_intel_lvds_set_power\(",
        r"static void psb_intel_lvds_encoder_dpms\(",
        r"static enum drm_mode_status psb_intel_lvds_mode_check\(",
        r"static enum drm_mode_status psb_intel_lvds_mode_valid\(",
        r"u32 gma_lvds_fitter\(",
        r"static bool psb_intel_lvds_fixup\(",
        r"static void psb_intel_lvds_prepare\(",
        r"static void psb_intel_lvds_commit\(",
        r"static void psb_intel_lvds_mode_set\(",
        r"static int psb_intel_lvds_get_modes_body\(",
        r"static int psb_intel_lvds_get_modes\(",
        r"bool psb_intel_lvds_mode_fixup\(",
        r"int psb_intel_lvds_atomic_check\(",
        r"static const struct drm_encoder_helper_funcs psb_intel_lvds_helper_funcs =",
    ),
    "psb_intel_display.c": (
        r"static const struct gma_limit_t psb_intel_limits\[\] =",
        r"static const struct gma_limit_t \*psb_intel_limit\(",
        r"static void psb_intel_clock\(",
        r"static int psb_intel_panel_fitter_pipe\(",
        r"static bool psb_intel_crtc_pll\(",
        r"static void psb_intel_crtc_program\(",
        r"static int psb_intel_crtc_mode_set\(",
        r"static void psb_intel_cursor_init\(",
        r"static enum drm_mode_status psb_intel_crtc_mode_valid\(",
        r"const struct drm_crtc_helper_funcs psb_intel_helper_funcs =",
        r"const struct gma_clock_funcs psb_clock_funcs =",
    ),
    # The GTT helpers a display window and its images go through.
    "gtt.c": (
        r"int psb_gtt_allocate_resource\(",
        r"uint32_t psb_gtt_mask_pte\(",
    ),
    # psb_framebuffer_is_legacy, and the legacy ADDFB2's checks (psb_user_framebuffer_create's init).
    "framebuffer.c": (
        r"bool psb_framebuffer_is_legacy\(",
        r"struct drm_framebuffer \*psb_framebuffer_create\(",
        r"static struct drm_framebuffer \*\npsb_user_framebuffer_create\(",
        r"static void psb_create_scaling_property\(",
    ),
    "gem.c": (r"static vm_fault_t psb_gem_fault\(struct vm_fault \*vmf\)\n\{",),
    # The SDVO encoder's mode set, DPMS, restore, connector check and property body over
    # the fixture's recording command model (psb_intel_sdvo_write_cmd and read_response).
    "psb_intel_sdvo.c": (
        r"static const char \*tv_format_names\[\] =",
        r"struct psb_intel_sdvo \{",
        r"struct psb_intel_sdvo_connector \{",
        r"static struct psb_intel_sdvo \*to_psb_intel_sdvo\(",
        r"static struct psb_intel_sdvo \*intel_attached_sdvo\(",
        r"static struct psb_intel_sdvo_connector \*\npsb_intel_sdvo_driven_connector\(",
        r"static const struct drm_display_mode \*\npsb_intel_sdvo_panel_mode\(",
        r"static void psb_intel_sdvo_write_sdvox\(",
        r"static bool psb_intel_sdvo_exchange\(",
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
        r"static bool\npsb_intel_sdvo_create_preferred_input_timing\(",
        r"static bool psb_intel_sdvo_get_preferred_input_timing\(",
        r"static bool psb_intel_sdvo_set_clock_rate_mult\(",
        r"static void psb_intel_sdvo_get_dtd_from_mode\(",
        r"static bool psb_intel_sdvo_set_encode\(",
        r"static bool psb_intel_sdvo_set_colorimetry\(",
        r"static bool psb_intel_sdvo_set_avi_infoframe\(",
        r"static bool psb_intel_sdvo_set_tv_format\(",
        r"static bool\npsb_intel_sdvo_set_output_timings_from_mode\(",
        r"static bool\npsb_intel_sdvo_get_input_timings_for_mode\(",
        r"static void psb_intel_sdvo_wake\(",
        r"static void psb_intel_sdvo_mode_set\(",
        r"static void psb_intel_sdvo_dpms\(",
        r"static int psb_intel_sdvo_restore\(",
        r"static int psb_intel_sdvo_atomic_set_property\(",
        r"static int psb_intel_sdvo_connector_atomic_check\(",
        r"static int\npsb_intel_sdvo_set_property_body\(",
    ),
    "psb_irq.c": (
        r"void gma_enable_pipestat\(",
        r"static void gma_disable_pipestat\(",
        r"static void gma_pipe_event_handler\(",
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
        r"int oaktrail_panel_fitter_pipe\(",
        r"void oaktrail_sdvo_pll\(",
        r"static void oaktrail_crtc_dpms\(",
        r"static int oaktrail_crtc_mode_set\(",
        r"const struct drm_crtc_helper_funcs oaktrail_helper_funcs =",
    ),
    "oaktrail_lvds.c": (
        r"static void oaktrail_lvds_mode_set\(",
        r"static void oaktrail_lvds_panel_clock\(",
    ),
    "cdv_intel_display.c": (
        r"static const struct gma_limit_t cdv_intel_limits_lvds =",
        r"static const struct gma_limit_t cdv_intel_limits_dac_hdmi_27 =",
        r"static const struct gma_limit_t cdv_intel_limits_dac_hdmi_96 =",
        r"static int cdv_sb_idle\(",
        r"static int cdv_sb_read\(",
        r"static int cdv_sb_write\(",
        r"static int cdv_sb_rmw\(",
        r"static u32 cdv_vco_band\(",
        r"static int cdv_dpll_set_clock\(",
        r"static const struct gma_limit_t \*cdv_intel_limit\(",
        r"static void cdv_intel_clock\(",
        r"static bool cdv_intel_find_pll\(",
        r"static bool cdv_intel_crtc_mode_fixup\(",
        r"void cdv_update_wm\(",
        r"static int cdv_intel_pipe_start\(",
        r"static int cdv_intel_crtc_mode_set\(",
        r"static void cdv_intel_crtc_dpms\(",
        r"void cdv_lit_panel_report\(",
        r"struct drm_display_mode \*cdv_lit_panel_mode\(",
        r"const struct drm_crtc_helper_funcs cdv_intel_helper_funcs =",
        r"const struct gma_clock_funcs cdv_clock_funcs =",
    ),
    "cdv_intel_crt.c": (
        r"static void cdv_intel_crt_dpms\(",
        r"static void cdv_intel_crt_mode_set\(",
    ),
    "cdv_intel_hdmi.c": (
        r"struct cdv_hdmi \{",
        r"static void cdv_hdmi_mode_set\(",
        r"static void cdv_hdmi_dpms\(",
    ),
}
# Single-line definitions the bodies use, from the same files.
DEFINES = {
    "cdv_device.c": r"#define VGA_SR_\w+\s[^\n]*",
    "psb_intel_drv.h": r"#define (?:INTEL_OUTPUT_\w+ \d+|DDI(?:\d_SELECT|_MASK)\s\S+)",
    "cdv_intel_hdmi.c": r"#define HDMIB?_\w+\s[^\n]*",
    "psb_intel_display.c": r"#define INTEL_LIMIT_I9XX_\w+\s+\d+",
    "psb_intel_lvds.c": r"#define (?:BRIGHTNESS_MAX_LEVEL|BLC_POLARITY_\w+|PSB_BACKLIGHT_PWM_POLARITY_BIT_CLEAR)\s[^\n]*",
    "oaktrail_crtc.c": r"#define MRST_(?:LIMIT|DOT|M|P1)_\w+\s+\d+",
    "gma_display.c": r"#define GMA_PLL_INVALID\(s\)[^\n]*",
    "psb_intel_sdvo.c": r"#define (?:SDVO_(?:TMDS|LVDS|TV)_MASK|IS_(?:TV|TMDS|LVDS|TV_OR_LVDS)\(c\))\s[^\n]*",
    "psb_drv.h": r"#define (?:_?PSB_PGETBL_\w+|PSB_MMU_\w+_MEMORY|PSB_PTE_\w+|_PSB_VSYNC_PIPE[AB]_FLAG|_MDFLD_PIPEB_EVENT_FLAG)[ \t][^\n]*",
}
# The typed source path (kernel/display) and the files it compiles over, by path: each whole but
# for its #include lines, for which the fixture's models stand in.
PROJECT_ITEMS = (
    "kernel/debug/poulsback_errsite.h",
    "include/uapi/poulsback/poulsback_bo_uapi.h",
    "include/uapi/poulsback/poulsback_exec_uapi.h",
    "kernel/source/poulsback_source_epoch.h",
    "kernel/memory/poulsback_vm_layout.h",
    "kernel/memory/poulsback_vm_layout.c",
    "kernel/display/poulsback_display_vblank.h",
    "kernel/display/poulsback_display_gate.h",
    "kernel/display/poulsback_display_gate.c",
    "kernel/display/poulsback_display.h",
    "kernel/display/poulsback_display.c",
    "kernel/display/poulsback_display_psb_source.h",
    "kernel/display/poulsback_display_psb_source.c",
    "kernel/display/poulsback_connector.h",
    "kernel/display/poulsback_connector.c",
    "kernel/display/poulsback_lvds.h",
    "kernel/display/poulsback_lvds.c",
    "kernel/display/poulsback_atomic.h",
    "kernel/display/poulsback_atomic.c",
    "kernel/integration/poulsback_irq.h",
    "kernel/gem/poulsback_gem_object.h",
    "kernel/gem/poulsback_gem_object.c",
)
# The debug category the fixture's switch answers for, and the registers its model names before
# the source that defines them.
PROJECT_DEFINES = {
    "kernel/debug/poulsback_debug.h": r"#define POULSBACK_DEBUG_DISPLAY [^\n]*",
    "kernel/display/poulsback_display_psb_source.c": (
        r"#define PSB_(?:FW_BLC[123]|MI_ARB_STATE|G_DEBUG) [^\n]*"
    ),
}
PROJECT = tuple(ROOT / name for name in dict.fromkeys((*PROJECT_ITEMS, *PROJECT_DEFINES)))
# The functions that the fixture includes from a file of their own: where they come from, and the
# driver's name of one that stands beside a model of the same name.
APART = {
    "mrst-sdvo-pll.current.inc": "kernel/gma500/oaktrail_crtc.c",
    "tnc-crtc.current.inc": "kernel/integration/poulsback_tunnel_creek.c",
}
RENAMED = {"driver_mrst_sdvo_find_best_pll": "mrst_sdvo_find_best_pll"}


# The chips' plane data; the fixture's psb_ops take them from the drivers' own.
CHIP_FIELDS = (
    "max_vblank_count",
    "vblank_late",
    "scan_lines",
    "no_xrgb1555",
    "plane_surf",
    "rotate_mask",
    "lvds_center",
    "center_timings",
    "pfit_mode",
    "pgetbl_mask",
    "dspfw4",
    "overlay",
)


def write_chip_data(stage, output):
    chips = {
        "PSB_CHIP_DATA": stage / "psb_device.c",
        "OAKTRAIL_CHIP_DATA": stage / "oaktrail_device.c",
        "TNC_CHIP_DATA": TUNNEL_CREEK,
        "CDV_CHIP_DATA": stage / "cdv_device.c",
    }
    regs = (ROOT / "kernel/display/poulsback_overlay_regs.h").read_text()
    (output / "chip-data.current.inc").write_text(
        item(regs, r"enum poulsback_overlay_chip ", "poulsback_overlay_regs.h")
        + "".join(
            f"#define {macro} {' '.join(chip_data(path.read_text(), *CHIP_FIELDS).split())}\n"
            for macro, path in chips.items()
        )
    )


def include_name(name, kind=""):
    """The file that the fixture includes for NAME, by which tools/coverage.py finds NAME again."""
    return Path(name).name.replace(".", "-") + kind + ".current.inc"


def extract_defines(texts, defines, output):
    for name, pattern in defines.items():
        lines = re.findall(r"(?m)^" + pattern, texts[name])
        if not lines:
            raise ValueError(f"Missing source definitions in {name}: {pattern}")
        (output / include_name(name, "-defines")).write_text("\n".join(lines) + "\n")


def series_items(series):
    """ITEMS with the last close's restore: the console client's, on 6.1 the driver's own hook."""
    if series == "6.1":
        return {**ITEMS, "psb_drv.c": (r"static void psb_lastclose\(",)}
    return {**ITEMS, "fbdev.c": (r"static int psb_fbdev_client_restore\(",)}


def extract(stage, output, series):
    items = series_items(series)
    texts = {name: (stage / name).read_text() for name in {*items, *DEFINES}}
    extract_defines(texts, DEFINES, output)
    for name, patterns in items.items():
        body = "".join(item(texts[name], pattern, name) for pattern in patterns)
        (output / include_name(name)).write_text(body)
    write_chip_data(stage, output)
    # What the CRTC's init declares of its gamma; the fixture checks that nothing is missing.
    gamma = r"(?m)^\t(?:drm_mode_crtc_set_gamma_size|drm_crtc_enable_color_mgmt)\(.*\);\n"
    (output / "crtc-gamma-init.current.inc").write_text(
        "".join(re.findall(gamma, texts["psb_intel_display.c"]))
    )
    # The driver's SDVO divisor search under a name of its own, beside the fixture's fixed one.
    search = r"static bool mrst_sdvo_find_best_pll\([^;{]*\)\n\{"
    body = item(texts["oaktrail_crtc.c"], search, "oaktrail_crtc.c")
    for alias, name in RENAMED.items():
        body = body.replace(name, alias, 1)
    (output / "mrst-sdvo-pll.current.inc").write_text(body)
    tunnel_creek = TUNNEL_CREEK.read_text()
    (output / "tnc-crtc.current.inc").write_text(
        "".join(
            item(tunnel_creek, pattern, TUNNEL_CREEK.name)
            for pattern in (
                r"static bool tnc_sdvo_find_pll\(",
                r"enum drm_mode_status tnc_crtc_mode_valid\(",
            )
        )
    )
    texts = {name: (ROOT / name).read_text() for name in {*PROJECT_ITEMS, *PROJECT_DEFINES}}
    extract_defines(texts, PROJECT_DEFINES, output)
    for name in PROJECT_ITEMS:
        (output / include_name(name)).write_text(without_includes(texts[name]))
    shutil.copyfile(stage / "psb_intel_reg.h", output / "psb_intel_reg.h")
    shutil.copyfile(stage / "psb_intel_sdvo_regs.h", output / "psb_intel_sdvo_regs.h")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--series", choices=kernel_source.all_series(), default=kernel_source.SERIES
    )
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--i386", action="store_true")
    parser.add_argument(
        "--update-golden",
        action="store_true",
        help="write the recorded logs to the golden files instead of comparing",
    )
    args = parser.parse_args()
    series = args.series
    output = args.output.absolute()
    if output.parent.resolve(strict=True) != output.parent:
        raise ValueError("Use a canonical output parent")
    inputs = (
        *sorted((ROOT / "kernel/gma500").iterdir()),
        FIXTURE,
        TUNNEL_CREEK,
        Path(__file__).resolve(),
        ROOT / "tools/kernel_fixture.py",
        *PROJECT,
    )
    project = [identity(path) for path in inputs]
    output.mkdir()  # Existing and partial outputs are never reused.
    stage = stage_sources(output, series)
    children = []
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
        for run in GOLDENS:
            name = "-".join(filter(None, (flavor, run)))
            log = output / (name + ".log")
            argv = [str(binary), *filter(None, (run,))]
            children.append(command(argv, output, name + "-run", log))
            logs.setdefault(run, []).append(log.read_bytes())
    if any(strict != ubsan for strict, ubsan in logs.values()):
        raise ValueError("Strict and UBSAN logs differ")
    if project != [identity(path) for path in inputs]:
        raise ValueError("Project inputs changed")
    differences = []
    for run, golden in GOLDENS.items():
        recorded = logs[run][0]
        if args.update_golden:
            golden.write_bytes(recorded)
        elif golden.read_bytes() != recorded:
            differences += diff(golden, recorded.decode())
    if differences:
        (output / "golden.diff").write_text("".join(line + "\n" for line in differences))
        status = "FAIL_DISPLAY_MODESET_SEQUENCE"
    else:
        status = "GOLDEN_WRITTEN" if args.update_golden else "PASS_DISPLAY_MODESET_SEQUENCE"
    report = {
        "status": status,
        "scope": "I386_RAM_CPU" if args.i386 else "HOST_RAM_CPU",
        "project_inputs": project,
        "goldens": [identity(golden) for golden in GOLDENS.values()],
        "events": sum(recorded[0].count(b"\n") for recorded in logs.values()),
        "series": series,
        "staged_sources": [identity(stage / name) for name in sorted(series_items(series))],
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
        golden.read_text().splitlines(),
        recorded.splitlines(),
        golden.name,
        "recorded",
        lineterm="",
        n=2,
    )


if __name__ == "__main__":
    raise SystemExit(main())
