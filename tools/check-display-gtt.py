#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""Check the display GTT and resume bodies on RAM edges."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import resource
import shutil
import sys

ROOT = Path(__file__).resolve().parent.parent
FIXTURE = ROOT / "tests/kernel/test_display_gtt.c"
IRQ_FIXTURE = ROOT / "tests/kernel/test_system_sleep_irq.c"
VBLANK_FIXTURE = ROOT / "tests/kernel/test_sleep_vblank.c"
DISPLAY_ACCESS_FIXTURE = ROOT / "tests/kernel/test_sleep_display_access.c"
UNWIND_FIXTURE = ROOT / "tests/kernel/test_sleep_unwind.c"
OPREGION_FIXTURE = ROOT / "tests/kernel/test_sleep_opregion.c"
LVDS_INIT_FIXTURE = ROOT / "tests/kernel/test_lvds_init.c"
CONSOLE_MEMORY_FIXTURE = ROOT / "tests/kernel/test_console_memory.c"
CEDARVIEW_FIXTURE = ROOT / "tests/kernel/test_cedarview.c"
SDVO_INIT_FIXTURE = ROOT / "tests/kernel/test_sdvo_init.c"
OAKTRAIL_PM_FIXTURE = ROOT / "tests/kernel/test_oaktrail_system_sleep.c"
PSB_BLANK_FIXTURE = ROOT / "tests/kernel/test_psb_sleep_blank.c"
PROBE_TAKEOVER_FIXTURE = ROOT / "tests/kernel/test_probe_takeover.c"
GMBUS_FIXTURE = ROOT / "tests/kernel/test_gmbus.c"
I2C_LINES_FIXTURE = ROOT / "tests/kernel/test_i2c_lines.c"
# The files that drive an I2C bus by its two lines: one build of the fixture for each.
I2C_LINES = {
    "gmbus": "intel_gmbus.c",
    "gpio": "intel_i2c.c",
    "lpc": "oaktrail_lvds_i2c.c",
}
ACPI_BACKLIGHT_FIXTURE = ROOT / "tests/kernel/test_acpi_backlight.c"
VBT_BACKLIGHT_FIXTURE = ROOT / "tests/kernel/test_vbt_backlight.c"
MID_BIOS_FIXTURE = ROOT / "tests/kernel/test_mid_bios.c"
GEM_FIXTURE = ROOT / "tests/kernel/test_legacy_gem.c"
MODESET_INIT_FIXTURE = ROOT / "tests/kernel/test_modeset_init.c"
TUNNEL_CREEK_FIXTURE = ROOT / "tests/kernel/test_tunnel_creek.c"
DISPLAY_SOURCE = ROOT / "kernel/display/poulsback_display_psb_source.c"
GATE_SOURCE = ROOT / "kernel/display/poulsback_display_gate.c"
SLEEP_SOURCE = ROOT / "kernel/integration/poulsback_sleep.c"
ATOMIC_SOURCE = ROOT / "kernel/display/poulsback_atomic.c"
LVDS_SOURCE = ROOT / "kernel/display/poulsback_lvds.c"
ACPI_BACKLIGHT_SOURCE = ROOT / "kernel/display/poulsback_acpi_backlight.c"
LID_SOURCE = ROOT / "kernel/display/poulsback_lid.c"
IRQ_SOURCE = ROOT / "kernel/integration/poulsback_irq.c"
IRQ_HEADER = ROOT / "kernel/integration/poulsback_irq.h"
ENGINE_POWER_SOURCE = ROOT / "kernel/integration/poulsback_engine_power.c"
CHIP_POWER_SOURCE = ROOT / "kernel/integration/poulsback_chip_power.c"
GEM_HOLD_SOURCE = ROOT / "kernel/gem/poulsback_gem_hold.c"
GEM_OBJECT_SOURCE = ROOT / "kernel/gem/poulsback_gem_object.c"
TUNNEL_CREEK_SOURCE = ROOT / "kernel/integration/poulsback_tunnel_creek.c"
# The project files whose functions the fixtures extract; every other function is kernel/gma500's.
PROJECT_SOURCES = (
    DISPLAY_SOURCE,
    GATE_SOURCE,
    SLEEP_SOURCE,
    ATOMIC_SOURCE,
    LVDS_SOURCE,
    ACPI_BACKLIGHT_SOURCE,
    LID_SOURCE,
    IRQ_SOURCE,
    IRQ_HEADER,
    ENGINE_POWER_SOURCE,
    CHIP_POWER_SOURCE,
    GEM_HOLD_SOURCE,
    GEM_OBJECT_SOURCE,
    TUNNEL_CREEK_SOURCE,
    TUNNEL_CREEK_SOURCE.with_suffix(".h"),
)
# The system-sleep part of the chips' ops.
SLEEP_FIELDS = (
    "max_vblank_count",
    *("mmio_size", "pgetbl_mask"),
    *("sleep_supported", "sleep_window", "sleep_ports", "sleep_blank", "sleep_gtt_wake"),
    *("sleep_no_gtt_bars", "sleep_pipes_off"),
)
# What a fixture compiles under another name, beside a model of the driver's.
RENAMED = {
    f"sdvo_{name}": f"psb_intel_sdvo_{name}"
    for name in ("read_byte", "write_cmd", "read_response", "exchange")
}
# Each fixture is built and run once with each flavor's flags.
FLAVORS = {"strict": [], "ubsan": ["-fsanitize=undefined", "-fno-sanitize-recover=all"]}
sys.path.insert(0, str(ROOT / "tools"))
import kernel_source  # noqa: E402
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


def function(text, name):
    """The one complete definition of function NAME in the pinned C source profile."""
    return item(
        text,
        r"(?:static )?(?:inline )?(?:(?:void|int|unsigned int|uint32_t|u32|bool|irqreturn_t|enum drm_connector_status)\s+|struct \w+ \*)"
        + name
        + r"\([^;]*?\)\n\{",
        "function " + name,
    )


def statement(text, source, name):
    """One exact statement that another owner's formula must keep."""
    if text.count(source) != 1:
        raise ValueError("Missing or ambiguous source statement: " + name)
    return source


def write_sleep_irq_fixture(stage, output, sleep):
    registers = (
        "PSB_HWSTAM",
        "PSB_INT_IDENTITY_R",
        "PSB_INT_MASK_R",
        "PSB_INT_ENABLE_R",
        "_PSB_PIPE_EVENT_FLAG",
        "_PSB_IRQ_ASLE",
        "_PSB_IRQ_SGX_FLAG",
        "_PSB_IRQ_MSVDX_FLAG",
        "_PSB_IRQ_DISP_HOTSYNC",
        "_MDFLD_PIPEB_EVENT_FLAG",
        "_PSB_VSYNC_PIPEA_FLAG",
        "_PSB_VSYNC_PIPEB_FLAG",
        "PORT_HOTPLUG_STAT",
        "PIPE_VBLANK_INTERRUPT_ENABLE",
        "PIPE_LEGACY_BLC_EVENT_ENABLE",
        "PIPEASTAT",
        "PIPEBSTAT",
        "PSB_LID_DELAY",
        "PP_CONTROL",
        "POWER_TARGET_ON",
        "ASLE_SET_BACKLIGHT",
        "ASLE_REQ_MSK",
    )
    opregion = (stage / "opregion.c").read_text()
    lid = LID_SOURCE.read_text()
    header = (stage / "psb_drv.h").read_text() + (stage / "psb_intel_reg.h").read_text()
    definitions = {}
    pattern = r"(?m)^#define (" + "|".join(registers) + r")[ \t]+(?:[^\n]*\\\n)*[^\n]*"
    for match in re.finditer(pattern, header + opregion + lid):
        definitions[match[1]] = match[0]
    if definitions.keys() != set(registers):
        raise ValueError(f"Missing IRQ fixture constants: {set(registers) - definitions.keys()}")
    (output / "sleep-irq-registers.current.inc").write_text("\n".join(definitions.values()) + "\n")
    groups = (
        (
            GATE_SOURCE.read_text(),
            ("gma_display_get", "gma_display_put"),
        ),
        (
            sleep,
            (
                "poulsback_sleep_command_read",
                "poulsback_sleep_command_write",
                "poulsback_sleep_intx_inhibit",
                "poulsback_sleep_intx_restore",
            ),
        ),
        (
            ENGINE_POWER_SOURCE.read_text(),
            (
                "psb_engine_irq",
                "psb_sgx_irq",
                "psb_sgx_restore",
                "psb_sgx_power",
                "psb_msvdx_irq",
            ),
        ),
        (
            (stage / "psb_irq.c").read_text(),
            (
                "gma_vdc_interrupt",
                "gma_irq_handler",
                "gma_irq_preinstall",
                "gma_irq_postinstall",
                "gma_irq_request",
                "gma_irq_install",
                "gma_irq_install_masked",
            ),
        ),
        (
            IRQ_SOURCE.read_text(),
            (
                "gma_irq_mask",
                "gma_irq_reconcile_vblank",
                "gma_irq_route",
                "gma_irq_open_route",
                "gma_irq_publish",
                "gma_irq_free",
                "gma_irq_seal",
                "gma_irq_unseal",
            ),
        ),
        (IRQ_HEADER.read_text(), ("gma_irq_hold",)),
        ((stage / "psb_irq.c").read_text(), ("gma_irq_uninstall",)),
        (
            lid,
            (
                "psb_lid_update",
                "psb_lid_poll",
                "psb_lid_init",
                "psb_lid_pause",
                "psb_lid_resume",
                "psb_lid_fini",
            ),
        ),
        (
            opregion,
            (
                "psb_intel_opregion_asle_work",
                "psb_intel_opregion_asle_intr",
                "psb_intel_opregion_asle_pause",
                "psb_intel_opregion_asle_resume",
            ),
        ),
    )
    (output / "sleep-irq.current.inc").write_text(
        "\n".join(function(source, name) for source, names in groups for name in names)
    )
    (output / "test-irq.c").write_bytes(IRQ_FIXTURE.read_bytes())


def write_oaktrail_pm_fixture(stage, output):
    """Oak Trail's power and system-sleep bodies, for test_oaktrail_system_sleep.c."""
    oaktrail = (stage / "oaktrail_device.c").read_text()
    chip_power = CHIP_POWER_SOURCE.read_text()
    stays = {  # kernel/gma500's, in oaktrail_device.c
        "oaktrail_save_display_registers",
        "oaktrail_restore_display_registers",
        "oaktrail_power_down",
        "oaktrail_power_up",
        "oaktrail_teardown",
        "oaktrail_lvds_bl_power",
    }
    header = (stage / "psb_drv.h").read_text()
    structures = []
    for name in ("psb_pipe", "psb_state", "cdv_state", "psb_save_area"):
        match = re.search(rf"(?ms)^struct {name} \{{.*?^\}};", header)
        if not match:
            raise ValueError("Missing Oak Trail PM structure: " + name)
        structures.append(match[0])
    (output / "oaktrail-state.current.inc").write_text("\n".join(structures) + "\n")
    (output / "oaktrail-pm.current.inc").write_text(
        "\n".join(
            function(oaktrail if name in stays else chip_power, name)
            for name in (
                "oaktrail_save_display_registers",
                "oaktrail_wait_panel",
                "oaktrail_sleep_blank",
                "oaktrail_restore_display_registers",
                "oaktrail_set_island",
                "oaktrail_display_island",
                "oaktrail_sleep_islands_note",
                "oaktrail_power_down",
                "oaktrail_power_up",
                "oaktrail_read_power_bases",
                "oaktrail_is_q550",
                "oaktrail_sleep_supported",
                "oaktrail_sleep_admitted",
                "oaktrail_sleep_note",
                "oaktrail_power_bases_sane",
                "oaktrail_power_bases",
                "oaktrail_video_islands",
                "oaktrail_sleep_ports",
                "oaktrail_sgx_island",
                "oaktrail_sgx_power",
                "oaktrail_msvdx_power",
                "oaktrail_init_pm",
                "oaktrail_teardown",
                "oaktrail_lvds_bl_power",
            )
        )
    )
    (output / "oaktrail-lvds-power.current.inc").write_text(
        "\n".join(
            function((stage / "oaktrail_lvds.c").read_text(), name)
            for name in ("oaktrail_panel_target", "oaktrail_lvds_set_power")
        )
    )
    tunnel_creek = TUNNEL_CREEK_SOURCE.read_text()
    unlock = re.findall(
        r"(?m)^#define TNC_PANEL_UNLOCK[^\n]+", TUNNEL_CREEK_SOURCE.with_suffix(".h").read_text()
    )
    if len(unlock) != 1:
        raise ValueError("Missing the panel's unlock word")
    (output / "tnc-chip.current.inc").write_text(
        "\n".join(
            unlock
            + [
                function(tunnel_creek, name)
                for name in (
                    "tnc_aux_function",
                    "tnc_chip_setup",
                    "tnc_chip_teardown",
                    "tnc_lvds_port",
                )
            ]
        )
    )
    bases = re.findall(r"(?m)^#define Q550_(?:APM|OSPM)_BASE[^\n]+", chip_power)
    if len(bases) != 2:
        raise ValueError("Missing Q550 PUnit base definitions")
    (output / "oaktrail-bases.current.inc").write_text("\n".join(bases) + "\n")
    for name in ("psb_intel_reg.h", "psb_reg.h"):
        shutil.copyfile(stage / name, output / name)
    shutil.copyfile(OAKTRAIL_PM_FIXTURE, output / "test-oaktrail-pm.c")


def write_tunnel_creek_fixture(stage, output):
    """Tunnel Creek's own display bodies and its table of hooks, for test_tunnel_creek.c."""
    source = TUNNEL_CREEK_SOURCE.read_text()
    texts = (TUNNEL_CREEK_SOURCE.with_suffix(".h").read_text(), source)
    offsets = re.findall(r"(?m)^#define MRST_SGX_OFFSET[^\n]+", (stage / "psb_drv.h").read_text())
    if len(offsets) != 1:
        raise ValueError("Missing Oak Trail's SGX offset")
    bodies = (
        "tnc_dsparb",
        "tnc_fifo",
        "tnc_sdvo_find_pll",
        "tnc_wait_pipe_b",
        "tnc_pipe_b_pair",
        "tnc_link_reset",
        "tnc_link_setup",
        "tnc_sdvo_mode_set",
        "tnc_plane_b",
        "tnc_sdvo_dpms",
        "tnc_lvds_port",
        "tnc_lvds_bpc",
        "tnc_lvds_prepare",
        "tnc_output_init",
    )
    (output / "tunnel-creek.current.inc").write_text(
        "\n".join(
            offsets
            + [line for text in texts for line in re.findall(r"(?m)^#define TNC_[^\n]+", text)]
        )
        + "\n"
        + function((stage / "psb_intel_drv.h").read_text(), "gma_sdvo_pixel_multiplier")
        + "\n".join(function(source, name) for name in bodies)
        + item(source, r"const struct psb_ops tnc_chip_ops = ", TUNNEL_CREEK_SOURCE.name)
    )
    (output / "test-tunnel-creek.c").write_bytes(TUNNEL_CREEK_FIXTURE.read_bytes())


def write_psb_blank_fixture(stage, output):
    """The stop of the pipes left lit, with Cedarview's registers too, for test_psb_sleep_blank.c."""
    offsets = re.search(r"(?ms)^struct psb_offset \{.*?^\};", (stage / "psb_drv.h").read_text())
    if not offsets:
        raise ValueError("Missing pipe register map structure")
    (output / "psb-offset.current.inc").write_text(offsets[0] + "\n")
    (output / "cdv-regmap.current.inc").write_text(
        item(
            (stage / "cdv_device.c").read_text(),
            r"static const struct psb_offset cdv_regmap\[2\] = \{",
            "cdv_device.c",
        )
    )
    (output / "psb-blank.current.inc").write_text(
        function(LVDS_SOURCE.read_text(), "psb_intel_lvds_wait_power")
        + function(CHIP_POWER_SOURCE.read_text(), "psb_clear_enable")
        + function(CHIP_POWER_SOURCE.read_text(), "psb_sleep_blank")
    )
    shutil.copyfile(PSB_BLANK_FIXTURE, output / "test-psb-blank.c")


def write_sdvo_init_fixture(stage, output):
    """The SDVO encoder's init, output setup and destroys, its check, mode set and DPMS, its commands
    and its DDC transfer, for test_sdvo_init.c."""
    sdvo = (stage / "psb_intel_sdvo.c").read_text()
    masks = re.findall(
        r"(?m)^#define (?:SDVO_\w+_MASK|IS_SDVOB\(reg\)|IS_(?:TV|TMDS|LVDS)\(c\)|SDVO_NAME\(svdo\)|MAX_ARG_LEN)[ \t]+(?:[^\n]*\\\n)*[^\n]*",
        sdvo,
    )
    port = re.findall(r"(?m)^#define SDVO\w+[ \t][^\n]*", (stage / "psb_intel_reg.h").read_text())
    (output / "sdvo-init-types.current.inc").write_text(
        "\n".join(port + masks)
        + "\n"
        + "".join(
            item(sdvo, pattern, "psb_intel_sdvo.c")
            for pattern in (
                r"static const char \*tv_format_names\[\]",
                r"struct psb_intel_sdvo \{",
                r"struct psb_intel_sdvo_connector \{",
            )
        )
    )
    (output / "sdvo-init.current.inc").write_text(
        function((stage / "gma_display.c").read_text(), "gma_encoder_destroy")
        + function(sdvo, "psb_intel_sdvo_destroy")
        + function(sdvo, "psb_intel_sdvo_enc_destroy")
        + item(
            sdvo,
            r"static const struct drm_encoder_funcs psb_intel_sdvo_enc_funcs",
            "psb_intel_sdvo.c",
        )
        + item(
            sdvo,
            r"static struct psb_intel_sdvo_connector \*\npsb_intel_sdvo_connector_alloc\(",
            "psb_intel_sdvo.c",
        )
        + "".join(
            function(sdvo, name)
            for name in (
                "psb_intel_sdvo_exchange",
                "psb_intel_sdvo_select_i2c_bus",
                "psb_intel_sdvo_connector_init",
                "psb_intel_sdvo_dvi_init",
                "psb_intel_sdvo_tv_init",
                "psb_intel_sdvo_analog_init",
                "psb_intel_sdvo_lvds_init",
                "psb_intel_sdvo_output_setup",
                "psb_intel_sdvo_init_ddc_proxy",
                "psb_intel_sdvo_init",
                "psb_intel_sdvo_multifunc_encoder",
                "psb_intel_sdvo_hdmi_sink_detect",
                "psb_intel_sdvo_detect_body",
            )
        )
    )
    (output / "sdvo-commit.current.inc").write_text(
        item(
            (stage / "psb_intel_drv.h").read_text(),
            r"static inline int gma_sdvo_pixel_multiplier\(",
            "psb_intel_drv.h",
        )
        + "".join(
            item(sdvo, pattern + r"\(", "psb_intel_sdvo.c")
            for pattern in (
                r"static struct psb_intel_sdvo_connector \*\npsb_intel_sdvo_driven_connector",
                r"static const struct drm_display_mode \*\npsb_intel_sdvo_panel_mode",
                r"static bool psb_intel_sdvo_set_target_input",
                r"static bool psb_intel_sdvo_get_trained_inputs",
                r"static bool psb_intel_sdvo_set_active_outputs",
                r"static bool psb_intel_sdvo_set_encoder_power_state",
                r"static bool psb_intel_sdvo_set_target_output",
                r"static bool psb_intel_sdvo_set_timing",
                r"static bool psb_intel_sdvo_set_input_timing",
                r"static bool psb_intel_sdvo_set_output_timing",
                r"static bool\npsb_intel_sdvo_create_preferred_input_timing",
                r"static bool psb_intel_sdvo_get_preferred_input_timing",
                r"static bool psb_intel_sdvo_set_clock_rate_mult",
                r"static void psb_intel_sdvo_get_dtd_from_mode",
                r"static void psb_intel_sdvo_get_mode_from_dtd",
                r"static bool psb_intel_sdvo_set_encode",
                r"static bool psb_intel_sdvo_set_colorimetry",
                r"static bool psb_intel_sdvo_set_tv_format",
                r"static bool\npsb_intel_sdvo_set_output_timings_from_mode",
                r"static bool\npsb_intel_sdvo_get_input_timings_for_mode",
                r"static int psb_intel_sdvo_atomic_check",
                r"static void psb_intel_sdvo_wake",
                r"static void psb_intel_sdvo_mode_set",
                r"static void psb_intel_sdvo_dpms",
                r"static enum drm_mode_status psb_intel_sdvo_mode_valid",
            )
        )
    )
    (output / "sdvo-ddc.current.inc").write_text(
        item(sdvo, r"static const char \*cmd_status_names\[\]", "psb_intel_sdvo.c")
        + "".join(
            function(sdvo, name)
            for name in (
                "psb_intel_sdvo_read_byte",
                "psb_intel_sdvo_send",
                "psb_intel_sdvo_write_cmd",
                "psb_intel_sdvo_read_response",
                "psb_intel_sdvo_exchange",
                "psb_intel_sdvo_get_tv_modes",
                "psb_intel_sdvo_set_control_bus_switch",
                "psb_intel_sdvo_ddc_proxy_xfer",
            )
        )
    )
    (output / "sdvo-modes.current.inc").write_text(
        "".join(
            function(sdvo, f"psb_intel_sdvo_get_{name}")
            for name in ("ddc_modes", "lvds_modes", "modes_body")
        )
    )
    shutil.copyfile(stage / "psb_intel_sdvo_regs.h", output / "psb_intel_sdvo_regs.h")
    shutil.copyfile(SDVO_INIT_FIXTURE, output / "test-sdvo-init.c")


def write_cedarview_fixture(stage, output):
    """Cedarview's chip and output files, whole but for their includes, for test_cedarview.c."""
    overlay = (ROOT / "kernel/display/poulsback_overlay_regs.h").read_text()
    chip = (stage / "psb_drv.h").read_text()
    outputs = (stage / "psb_intel_drv.h").read_text()
    (output / "cedarview-types.current.inc").write_text(
        "\n".join(
            re.findall(
                r"(?m)^#define\s+(?:MRST_SGX_OFFSET|_PSB_VSYNC_PIPE[AB]_FLAG|PSB_MAX_BRIGHTNESS|PSB_(?:MMIO|GATT|GTT)_RESOURCE|INTEL_OUTPUT_\w+)\s[^\n]*",
                chip + outputs,
            )
        )
        + "\n"
        + item(overlay, r"enum poulsback_overlay_chip \{", "poulsback_overlay_regs.h")
        + "".join(
            item(text, rf"struct {name} \{{", name)
            for text, names in (
                (chip, ("psb_offset", "psb_ops", "cdv_state")),
                (outputs, ("psb_intel_mode_device", "gma_encoder", "gma_connector")),
            )
            for name in names
        )
    )
    (output / "cedarview.current.inc").write_text(
        "".join(re.findall(r"(?m)^#define POULSBACK_OVL_DISPLAY_CLOCK .*\n", overlay))
        + function(
            (ROOT / "kernel/display/poulsback_overlay_regs.c").read_text(),
            "poulsback_overlay_max_clock",
        )
        + "#define POULSBACK_HDMI_DIP_DWORDS 8u\n"
        + function(
            (ROOT / "kernel/display/poulsback_hdmi_mode.h").read_text(),
            "poulsback_hdmi_dip_pack",
        )
        + "".join(
            re.sub(r"(?m)^#include .*\n", "", (stage / name).read_text())
            for name in ("cdv_device.h", "cdv_device.c", "cdv_intel_crt.c", "cdv_intel_hdmi.c")
        )
        + function(ENGINE_POWER_SOURCE.read_text(), "psb_sgx_restore")
    )
    shutil.copyfile(CEDARVIEW_FIXTURE, output / "test-cedarview.c")


def write_probe_takeover_fixture(stage, output, own_console):
    """The module's entry points, the probe, load and takeover bodies with the backlight helpers and OWN_CONSOLE's
    setup and teardown, for test_probe_takeover.c; their constants and register macros come from the stage."""
    definitions = []
    for header, names in (
        (
            "psb_drv.h",
            (
                "IS_TNC",
                "PSB_VDC_OFFSET",
                "PSB_VDC_SIZE",
                "PSB_SGX_SIZE",
                "PSB_MMIO_RESOURCE",
                "PSB_AUX_RESOURCE",
                "PSB_LPC_GBA",
                "PSB_HWSTAM",
                "PSB_INT_MASK_R",
                "PSB_INT_ENABLE_R",
                "PSB_MAX_BRIGHTNESS",
                "PSB_WVDC32",
            ),
        ),
        ("psb_intel_drv.h", ("INTEL_OUTPUT_LVDS", "INTEL_OUTPUT_MIPI")),
        (
            "psb_intel_reg.h",
            (
                "ADPA",
                "ADPA_DAC_ENABLE",
                "DP_B",
                "DP_C",
                "DP_PORT_EN",
                "HDMIB_PORT_EN",
                "LVDS",
                "LVDS_PORT_EN",
                "SDVOB",
                "SDVOC",
            ),
        ),
    ):
        text = (stage / header).read_text()
        for name in names:
            found = re.findall(rf"(?m)^#define\s+{name}\b[^\n]*", text)
            if len(found) != 1:
                raise ValueError("Missing or ambiguous probe definition: " + name)
            definitions.append(found[0])
    (output / "probe-takeover-defines.current.inc").write_text("\n".join(definitions) + "\n")
    probe = (stage / "psb_drv.c").read_text()
    backlight = (stage / "backlight.c").read_text()
    console = (stage / "framebuffer.c").read_text()
    if own_console:
        fbdev = (stage / "fbdev_6_1.c").read_text()
        names = ("psb_fbdev_destroy", "psb_fbdev_init", "psb_fbdev_setup", "psb_fbdev_fini")
        client = "\n".join(function(fbdev, name) for name in names)
    else:
        fbdev = (stage / "fbdev.c").read_text()
        names = (
            "psb_fbdev_reset",
            "psb_fbdev_free",
            "psb_fbdev_fb_destroy",
            "psb_fbdev_client_free",
            "psb_fbdev_client_unregister",
            "psb_fbdev_client_hotplug",
        )
        client = "\n".join(function(fbdev, name) for name in names if f"{name}(" in fbdev)
        funcs = re.findall(r"(?ms)^static const struct drm_client_funcs .*?^};\n", fbdev)
        if len(funcs) != 1:
            raise ValueError("Missing or ambiguous console client callbacks")
        client += "\n" + funcs[0]
        client += "\n".join(
            function(fbdev, name)
            for name in ("psb_fbdev_setup", "psb_fbdev_fini")
            if f"{name}(" in fbdev
        )
    (output / "probe-takeover.current.inc").write_text(
        client
        + "".join(
            function(backlight, f"gma_backlight_{name}")
            for name in ("enable", "disable", "set", "get_brightness", "update_status")
        )
        + item(backlight, r"static const struct backlight_ops gma_backlight_ops ", "backlight.c")
        + function(backlight, "gma_backlight_init")
        + function(backlight, "gma_backlight_exit")
        + "\n".join(
            function(source, name)
            for source, names in (
                (
                    console,
                    ("psb_modeset_cleanup",),
                ),
                (
                    probe,
                    (
                        "psb_device_release",
                        "psb_outputs_off",
                        "gma_remove_conflicting_framebuffers",
                        "psb_driver_load",
                        "psb_pci_probe",
                    ),
                ),
            )
            for name in names
        )
        + function((stage / "oaktrail_device.c").read_text(), "oaktrail_aux_setup")
        + "".join(
            function((stage / "cdv_device.c").read_text(), name)
            for name in ("cdv_only_dp_lit", "cdv_chip_setup")
        )
        + function(probe, "__init psb_init")
        + function(probe, "__exit psb_exit")
        + "".join(
            statement(probe, line, line)
            for line in ("late_initcall(psb_init);\n", "module_exit(psb_exit);\n")
        )
    )
    shutil.copyfile(PROBE_TAKEOVER_FIXTURE, output / "test-probe-takeover.c")


def run(output, series, i386=False, flavors=FLAVORS):
    """Build and run every fixture in OUTPUT, once for each of FLAVORS' flags: the report."""
    output = output.absolute()
    if output.parent.resolve(strict=True) != output.parent:
        raise ValueError("Use a canonical output parent")
    linked = [
        ROOT / name
        for name in (
            "kernel/memory/poulsback_vm_layout.c",
            "kernel/memory/poulsback_vm_layout.h",
            "kernel/engine/poulsback_twod.c",
            "kernel/engine/poulsback_twod.h",
            "src/raster/sgx535/sgx535_2d_encoder.c",
            "src/raster/sgx535/sgx535_2d_encoder.h",
            "kernel/engine/poulsback_sgx_regs.h",
        )
    ]
    display_header = ROOT / "kernel/display/poulsback_display.h"
    ddx_source = ROOT / "src/xorg/poulsback_drv.c"
    mesa_source = ROOT / "src/gallium/mesa/poulsback/poulsback_texture.c"
    inputs = (
        *sorted((ROOT / "kernel/gma500").iterdir()),
        FIXTURE,
        IRQ_FIXTURE,
        VBLANK_FIXTURE,
        DISPLAY_ACCESS_FIXTURE,
        UNWIND_FIXTURE,
        OPREGION_FIXTURE,
        LVDS_INIT_FIXTURE,
        CONSOLE_MEMORY_FIXTURE,
        CEDARVIEW_FIXTURE,
        ROOT / "kernel/display/poulsback_overlay_regs.h",
        SDVO_INIT_FIXTURE,
        OAKTRAIL_PM_FIXTURE,
        PSB_BLANK_FIXTURE,
        PROBE_TAKEOVER_FIXTURE,
        GMBUS_FIXTURE,
        I2C_LINES_FIXTURE,
        ACPI_BACKLIGHT_FIXTURE,
        VBT_BACKLIGHT_FIXTURE,
        MID_BIOS_FIXTURE,
        GEM_FIXTURE,
        MODESET_INIT_FIXTURE,
        TUNNEL_CREEK_FIXTURE,
        *PROJECT_SOURCES,
        display_header,
        ROOT / "kernel/display/poulsback_display_psb_source.h",
        ROOT / "kernel/display/poulsback_display_vblank.h",
        ddx_source,
        mesa_source,
        Path(__file__).resolve(),
        ROOT / "tools/kernel_fixture.py",
        *linked,
    )
    project = [identity(path) for path in inputs]
    output.mkdir()  # Existing and partial outputs are never reused.
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    stage = stage_sources(output, series)
    children = []
    gtt = (stage / "gtt.c").read_text()
    gem = (stage / "gem.c").read_text()
    gate = GATE_SOURCE.read_text()
    sleep = SLEEP_SOURCE.read_text()
    chip_power = CHIP_POWER_SOURCE.read_text()
    header = (stage / "gtt.h").read_text()
    probe = (stage / "psb_drv.c").read_text()
    structure = re.search(r"(?ms)^struct psb_gtt \{.*?^\};", header)
    if not structure:
        raise ValueError("Missing pinned GTT structure")
    # Keep the complete production bodies; only their kernel include directives
    # are replaced by the fixture's explicit RAM/PCI/I/O boundary.
    (output / "gtt.current.inc").write_text(without_includes(gtt))
    (output / "gtt-struct.current.inc").write_text(structure.group(0) + "\n")
    tnc = re.findall(r"(?m)^#define IS_TNC\(drm\)[^\n]+", (stage / "psb_drv.h").read_text())
    if len(tnc) != 1:
        raise ValueError("Missing Tunnel Creek identity")
    (output / "chip-tnc.current.inc").write_text(tnc[0] + "\n")
    tunnel_creek = TUNNEL_CREEK_SOURCE.read_text()
    limit = re.findall(r"(?m)^#define TNC_GTT_MAX_PAGES[^\n]+", tunnel_creek)
    if len(limit) != 1:
        raise ValueError("Missing the owned table's limit")
    (output / "tnc-gtt.current.inc").write_text(
        "\n".join(
            limit
            + [
                function(tunnel_creek, name)
                for name in (
                    "tnc_gtt_firmware_root",
                    "tnc_gtt_free",
                    "tnc_gtt_own",
                    "tnc_gtt_disown",
                )
            ]
        )
    )
    (output / "gem-stolen.current.inc").write_text(function(gem, "psb_gem_mm_populate_stolen"))
    (output / "gem-dumb.current.inc").write_text(function(gem, "psb_gem_dumb_create"))
    (output / "gem-init.current.inc").write_text(function(gem, "psb_gem_mm_init"))
    # An object's making, its pins and its end.
    pins = GEM_OBJECT_SOURCE.read_text()
    (output / "gem-entrypoints.current.inc").write_text(
        "".join(
            function(gate, name)
            for name in (
                "gma_display_get",
                "gma_display_put",
                "gma_display_bind",
                "gma_display_unbind",
            )
        )
        + "".join(
            function(pins, name)
            for name in ("psb_gem_pin_for", "psb_gem_pin", "psb_gem_unpin_for", "psb_gem_unpin")
        )
        + function(gem, "psb_gem_free_object")
        + item(gem, r"static const struct drm_gem_object_funcs psb_gem_object_funcs =", "gem.c")
        + item(gem, r"struct psb_gem_object \*\npsb_gem_create\(", "gem.c")
    )
    (output / "poulsback_gem_hold.current.inc").write_text(
        without_includes(GEM_HOLD_SOURCE.read_text())
    )
    (output / "test-gem.c").write_bytes(GEM_FIXTURE.read_bytes())
    (output / "sleep-pci-defines.current.inc").write_text(
        "\n".join(re.findall(r"(?m)^#define SCH_(?:MSAC|GC_GMS)[^\n]+", chip_power)) + "\n"
    )
    # Each chip's own steps over the PCI configuration, and the ops that name them.
    chips = {name: (stage / f"{name}_device.c").read_text() for name in ("psb", "oaktrail", "cdv")}
    (output / "sleep-chips.current.inc").write_text(
        function(chips["psb"], "psb_power_down")
        + "".join(
            function(chip_power, name)
            for name in (
                "psb_sleep_window",
                "gmch_sleep_config",
                "oaktrail_sleep_window",
                "gmch_sleep_check",
                "gmch_sleep_gtt_wake",
            )
        )
        + function(chips["cdv"], "cdv_sleep_window")
        + "".join(
            f"#define {name.upper()}_SLEEP_DATA {' '.join(chip_data(text, *SLEEP_FIELDS).split())}\n"
            for name, text in chips.items()
        )
    )
    park_limits = re.findall(r"(?m)^#define POULSBACK_SLEEP_USERS_(?:MS|POLL_MS)[^\n]+", sleep)
    if len(park_limits) != 2:
        raise ValueError("Missing sleep display wait limits")
    park_counts = re.search(
        r"(?ms)^struct poulsback_display_park \{.*?^\};",
        (ROOT / "kernel/display/poulsback_display_psb_source.h").read_text(),
    )
    if not park_counts:
        raise ValueError("Missing sleep park counts")
    notifier = re.search(
        r"(?ms)^static bool gma_restoring;.*?^static struct notifier_block gma_pm_notifier = \{.*?^\};",
        sleep,
    )
    if not notifier:
        raise ValueError("Missing hibernation notifier")
    (output / "power-resume.current.inc").write_text(
        park_counts.group(0)
        + "\n"
        + notifier.group(0)
        + "\n"
        + "\n".join(park_limits)
        + "\n"
        + "\n".join(
            function(gate, name)
            for name in (
                "gma_display_get",
                "gma_display_put",
                "gma_display_bind",
                "gma_display_unbind",
            )
        )
        + "\n"
        + "\n".join(
            function(sleep, name)
            for name in (
                "gma_loading_image",
                "gma_quiesce_display",
                "gma_unquiesce_display",
                "gma_display_reopen",
                "gma_sleep_supported",
                "poulsback_sleep_source",
                "poulsback_sleep_refuse",
                "poulsback_sleep_refuse_source",
                "poulsback_sleep_refuse_island",
                "poulsback_sleep_check_dstate",
                "poulsback_sleep_validate_bar",
                "poulsback_sleep_command_read",
                "poulsback_sleep_command_write",
                "poulsback_sleep_intx_inhibit",
                "poulsback_sleep_intx_reinhibit",
                "poulsback_sleep_intx_restore",
                "poulsback_sleep_validate_gtt_bars",
                "poulsback_sleep_validate_pci",
                "poulsback_sleep_validate_gtt",
                "poulsback_save_sleep_gtt",
                "poulsback_restore_sleep_gtt",
                "poulsback_sleep_table_fits",
                "poulsback_sleep_hold",
                "poulsback_sleep_hold_all",
                "poulsback_sleep_irq_publish",
                "poulsback_sleep_display_park",
                "poulsback_sleep_overlay_stays",
                "gma_system_prepare",
                "gma_system_complete",
                "poulsback_sleep_enter",
                "gma_system_suspend",
                "gma_system_freeze",
                "gma_system_poweroff",
                "poulsback_restore_stolen",
                "poulsback_sleep_vblank_on",
                "poulsback_sleep_leave",
                "gma_system_resume",
                "gma_system_restore",
            )
        )
    )
    # Compile the applied PCI registration and PM table with the same bodies
    # exercised below, so missing or miswired callbacks cannot pass as direct calls.
    declarations = []
    for kind, name in (
        ("const struct dev_pm_ops", "psb_pm_ops"),
        ("struct pci_driver", "psb_pci_driver"),
    ):
        match = re.search(r"(?ms)^static " + kind + r"\s+" + name + r"\s*=\s*\{.*?^\};", probe)
        if not match:
            raise ValueError("Missing PCI PM declaration: " + name)
        declarations.append(match.group(0))
    (output / "sleep-registration.current.inc").write_text("\n".join(declarations) + "\n")
    (output / "probe.current.inc").write_text(function(probe, "psb_do_init"))
    (output / "display-geometry.current.inc").write_text(
        function(DISPLAY_SOURCE.read_text(), "psb_base_geometry")
    )
    finish_limits = re.findall(
        r"(?m)^#define PSB_FINISH_(?:POLL_MS|POLLS)[^\n]+", DISPLAY_SOURCE.read_text()
    )
    if len(finish_limits) != 2:
        raise ValueError("Missing source finish polling limits")
    (output / "display-finish.current.inc").write_text(
        "\n".join(finish_limits)
        + "\n"
        + function(DISPLAY_SOURCE.read_text(), "psb_owner")
        + function(DISPLAY_SOURCE.read_text(), "poulsback_display_psb_finish")
        + function(DISPLAY_SOURCE.read_text(), "psb_plane_scans_binding")
        + function(DISPLAY_SOURCE.read_text(), "psb_owner_untyped")
        + function(DISPLAY_SOURCE.read_text(), "poulsback_display_psb_sleep_park")
        + function(DISPLAY_SOURCE.read_text(), "psb_owner_frames_after")
        + function(DISPLAY_SOURCE.read_text(), "psb_owner_fetch_done")
        + function(DISPLAY_SOURCE.read_text(), "poulsback_display_psb_retire")
        + function(DISPLAY_SOURCE.read_text(), "psb_legacy_request_unchanged")
        + function(DISPLAY_SOURCE.read_text(), "psb_commit_legacy")
    )
    # The console's bodies: the driver's own (Linux 6.1), or a DRM client's.
    own_console = not (stage / "fbdev.c").is_file()
    console = (stage / ("fbdev_6_1.c" if own_console else "fbdev.c")).read_text()
    window = "".join(
        statement(display_header.read_text(), line, line) + "\n"
        for line in (
            "#define POULSBACK_DISPLAY_SLOT_ALIGN SZ_256K",
            "#define POULSBACK_DISPLAY_WINDOW SZ_32M",
        )
    )
    # Each statement compiles unchanged over a stand-in for its own variables.
    if own_console:
        console_pitch = statement(
            console,
            "mode_cmd.pitches[0] = ALIGN(mode_cmd.width * DIV_ROUND_UP(bpp, 8), 64);",
            "console pitch",
        )
        console_row = (
            "    struct {\n        u32 width, pitches[1];\n    } mode_cmd = {width, {0}};\n"
            f"    {console_pitch}\n    return mode_cmd.pitches[0];\n"
        )
    else:
        pitch = statement(
            console,
            "pitch = ALIGN(drm_format_info_min_pitch(drm_format_info(fourcc), 0, sizes->surface_width),\n"
            "\t\t      SZ_64);",
            "console pitch",
        )
        console_row = (
            "    const u32 fourcc = bpp; /* the fixture's format codes */\n"
            "    const struct drm_fb_helper_surface_size size = {width, 0, bpp, 0}, *sizes = &size;\n"
            f"    u32 pitch;\n    {pitch}\n    return pitch;\n"
        )
    if own_console:
        console_probe = function(console, "psbfb_probe")
    else:
        # Up to the buffer: what follows describes it to fbdev.
        body = function(console, "psb_fbdev_driver_fbdev_probe")
        backing = statement(body, "\tobj = &backing->base;\n", "console buffer")
        head = re.sub(r"\A(?:static )?int \w+", "static int console_probe", body.split(backing)[0])
        console_probe = head + "\treturn 0;\n}\n"
    vt_switch = re.findall(r"\n\t(info->skip_vt_switch = [^;]*;)", console)
    if len(vt_switch) != 1:
        raise ValueError("Missing console switch over a system sleep")
    ddx_pitch = statement(
        ddx_source.read_text(),
        "uint32_t pitch = ((uint32_t)width * 4 + 127) & ~127u;",
        "DDX front pitch",
    )
    mesa_row = statement(
        mesa_source.read_text(),
        "row = ((uint64_t)t->width0 * 4u + 127u) & ~UINT64_C(127);",
        "Mesa linear stride",
    )
    (output / "display-join.current.inc").write_text(
        window
        + "static u32 console_pitch(u32 width, u32 bpp)\n{\n"
        + console_row
        + "}\n"
        + "static u32 ddx_front_pitch(u32 front_width)\n{\n"
        + "    const int width = (int)front_width;\n"
        + f"    {ddx_pitch}\n    return pitch;\n}}\n"
        + "static u32 mesa_linear_stride(u32 width)\n{\n"
        + "    const struct {\n        u32 width0;\n    } resource = {width}, *t = &resource;\n"
        + f"    uint64_t row;\n    {mesa_row}\n    return (u32)row;\n}}\n"
        + console_probe
    )
    (output / "console-switch.current.inc").write_text(
        "static bool console_skips_vt_switch(struct drm_device *dev)\n{\n"
        + "    struct {\n        bool skip_vt_switch;\n    } console, *info = &console;\n"
        + f"    {vt_switch[0]}\n    return info->skip_vt_switch;\n}}\n"
    )
    console_source = (stage / "framebuffer.c").read_text()
    (output / "console-mmap.current.inc").write_text(
        item(console_source, r"static vm_fault_t psb_fbdev_vm_fault\(", "framebuffer.c")
        + item(
            console_source,
            r"static const struct vm_operations_struct psb_fbdev_vm_ops =",
            "framebuffer.c",
        )
        + function(console_source, "psb_fbdev_mmap")
    )
    # What stolen memory holds when fbdev sizes its console. psb_modeset_init gives each
    # CRTC's cursor its stolen pages before the console's setup; the console's backing comes after.
    load = (stage / "psb_drv.c").read_text()
    setup = "psb_fbdev_setup(dev_priv);\n"
    modeset, fbdev = (
        load.find("\tret = psb_modeset_init(dev);\n"),
        load.find("\tret = " + setup),
    )
    if modeset < 0 or fbdev < 0 or load.count(setup) != 1 or modeset > fbdev:
        raise ValueError("Missing load order: CRTC cursors before the fbdev console")
    crtcs = (stage / "psb_intel_display.c").read_text()
    cursor = statement(
        crtcs,
        'cursor_pobj = psb_gem_create(dev, 4 * PAGE_SIZE, "cursor", true, PAGE_SIZE);',
        "cursor stolen pages",
    )
    console_backing = ""
    if own_console:
        backing = "\n    ".join(
            statement(console, line, line)
            for line in (
                "size = mode_cmd.pitches[0] * mode_cmd.height;",
                "size = ALIGN(size, PAGE_SIZE);",
                'backing = psb_gem_create(dev, size, "fb", true, PAGE_SIZE);',
            )
        )
        console_backing = (
            "static int console_backing(struct drm_device *dev, u32 width, u32 height, u32 bpp)\n{\n"
            "    struct {\n        u32 width, height, pitches[1];\n    } mode_cmd = {width, height, {0}};\n"
            "    struct psb_gem_object *backing;\n    int size;\n"
            f"    {console_pitch}\n    {backing}\n"
            "    return IS_ERR(backing) ? (int)PTR_ERR(backing) : 0;\n}\n"
        )
    # Each chip's CRTCs (num_pipe) take their cursor's stolen pages whatever cursor_needs_phys
    # says (Oak Trail reads them through the GTT), and nothing but the console joins them there:
    # the stage's only stolen psb_gem_create calls are these two, the cursor's unconditional.
    pipes = [
        re.findall(r"(?m)^\t\.pipes = (\d+),$", (stage / name).read_text())
        for name in ("psb_device.c", "oaktrail_device.c")
    ]
    if (
        any(len(found) != 1 for found in pipes)
        or "dev_priv->num_pipe = dev_priv->ops->pipes;" not in load
    ):
        raise ValueError("Missing Poulsbo or Oak Trail pipe count")
    init = function(crtcs, "psb_intel_cursor_init")
    if "\n\t" + cursor + "\n" not in init or "cursor_needs_phys) {" in init:
        raise ValueError("Missing unconditional cursor pages in stolen memory")
    stolen = sorted(
        call
        for path in sorted(stage.glob("*.c"))
        for call in re.findall(r"psb_gem_create\([^;]*,\s*true\s*,[^;]*\);", path.read_text())
    )
    if stolen != [
        'psb_gem_create(dev, 4 * PAGE_SIZE, "cursor", true, PAGE_SIZE);',
        'psb_gem_create(dev, size, "fb", true, PAGE_SIZE);',
    ]:
        raise ValueError(f"Stolen allocations other than the cursors and the console: {stolen}")
    (output / "console-stolen.current.inc").write_text(
        f"#define PSB_CRTC_CURSORS {pipes[0][0]} /* psb_chip_ops.pipes: num_pipe CRTCs, a cursor each */\n"
        + f"#define OAKTRAIL_CRTC_CURSORS {pipes[1][0]} /* oaktrail_chip_ops.pipes */\n"
        + "static struct psb_gem_object *cursor_stolen(struct drm_device *dev)\n{\n"
        + f"    struct psb_gem_object *cursor_pobj;\n    {cursor}\n    return cursor_pobj;\n}}\n"
        + console_backing
    )
    lvds = (stage / "psb_intel_lvds.c").read_text()
    panel_words = re.findall(
        r"(?m)^#\s*define (?:BLC_PWM_CTL|BACKLIGHT_(?:DUTY_CYCLE|MODULATION_FREQ)_\w+|PP_STATUS"
        r"|PP_ON|PP_CONTROL|POWER_TARGET_ON|PFIT_CONTROL|PFIT_PGM_RATIOS|LVDSPP_ON|LVDSPP_OFF"
        r"|PP_CYCLE|LVDS|DSPARB|DSPFW[1-6]|DSPCHICKENBIT|VGACNTRL)\s[^\n]*",
        (stage / "psb_intel_reg.h").read_text(),
    )
    panel_policy = re.findall(
        r"(?m)^#define (?:BRIGHTNESS_MAX_LEVEL|BLC_POLARITY_\w+|PSB_BACKLIGHT_PWM_\w+)\s[^\n]*",
        lvds,
    )
    lvds_priv = re.search(r"(?ms)^struct psb_intel_lvds_priv \{.*?^\};", lvds)
    if not lvds_priv:
        raise ValueError("Missing pinned LVDS state")
    (output / "display-lvds.current.inc").write_text(
        "\n".join(panel_words + panel_policy)
        + "\n"
        + lvds_priv.group(0)
        + "\n"
        + "".join(
            function(LVDS_SOURCE.read_text(), name)
            for name in ("psb_intel_lvds_wait_power", "psb_intel_lvds_dpms_on")
        )
        + "".join(
            function(lvds, name)
            for name in (
                "psb_intel_lvds_get_max_backlight",
                "psb_lvds_pwm_set_brightness",
                "psb_intel_lvds_set_backlight",
                "psb_intel_lvds_set_power",
                "psb_intel_lvds_encoder_dpms",
                "psb_intel_lvds_prepare",
                "psb_intel_lvds_commit",
                "psb_intel_lvds_save",
                "psb_intel_lvds_restore",
            )
        )
    )
    (output / "display-restore.current.inc").write_text(
        "\n".join(
            function((stage / "psb_device.c").read_text(), name)
            for name in ("psb_save_display_registers", "psb_restore_display_registers")
        )
    )
    (output / "test.c").write_bytes(FIXTURE.read_bytes())
    write_sleep_irq_fixture(stage, output, sleep)
    unload_source = (stage / "psb_drv.c").read_text()
    (output / "unload.current.inc").write_text(
        "\n".join(function(unload_source, n) for n in ("psb_unload_keep", "psb_driver_unload"))
    )
    (output / "shutdown.current.inc").write_text(
        "\n".join(
            function(unload_source, name)
            for name in ("psb_pci_detach", "psb_pci_remove", "psb_pci_shutdown", "__exit psb_exit")
        )
    )
    load_source = function(unload_source, "psb_driver_load")
    for name, field in (
        ("chip_setup", "chip_initialized"),
        ("psb_gtt_init", "gtt_initialized"),
        ("psb_gem_mm_init", "gem_initialized"),
    ):
        if not re.search(
            r"(?s)"
            + name
            + r"\(dev\);\s*if \(ret\)\s*goto out_err;\s*dev_priv->"
            + field
            + r" = true;",
            load_source,
        ):
            raise ValueError("Missing successful acquisition boundary: " + field)
    (output / "test-unwind.c").write_bytes(UNWIND_FIXTURE.read_bytes())
    opregion_source = (stage / "opregion.c").read_text()
    asle_constants = []
    for name in ("ASLE_BACKLIGHT_FAILED", "ASLE_BCLP_VALID", "ASLE_BCLP_MSK", "ASLE_CBLV_VALID"):
        match = re.search(r"(?m)^#define " + name + r"\b[^\n]*", opregion_source)
        if not match:
            raise ValueError("Missing ASLE constant: " + name)
        asle_constants.append(match[0])
    (output / "asle.current.inc").write_text(
        "\n".join(asle_constants)
        + "\n"
        + "\n".join(
            function(opregion_source, n)
            for n in (
                "asle_set_backlight",
                "psb_intel_opregion_video_event",
                "psb_intel_opregion_init",
                "psb_intel_opregion_asle_announce",
                "psb_intel_opregion_enable_asle",
                "psb_intel_opregion_disable_asle",
                "psb_intel_opregion_restore",
                "psb_intel_opregion_fini",
                "psb_intel_opregion_setup",
            )
        )
    )
    (output / "opregion-layout.current.inc").write_text(
        re.search(
            r"(?ms)^#define OPREGION_HEADER_OFFSET.*?^struct opregion_asle \{.*?^\} __packed;\n",
            opregion_source,
        )[0]
    )
    (output / "test-opregion.c").write_bytes(OPREGION_FIXTURE.read_bytes())
    # The LVDS init's error path and the unload's bus delete.
    lvds_init_source = (stage / "psb_intel_lvds.c").read_text()
    lvds_init_priv = re.search(r"(?ms)^struct psb_intel_lvds_priv \{.*?^\};", lvds_init_source)
    if not lvds_init_priv:
        raise ValueError("Missing source struct: psb_intel_lvds_priv")
    # Oak Trail's init, and the frees of the unload, the encoders and the connector.
    oaktrail_lvds_source = (stage / "oaktrail_lvds.c").read_text()
    gma_display_source = (stage / "gma_display.c").read_text()
    (output / "lvds-init.current.inc").write_text(
        "\n".join(
            (
                lvds_init_priv.group(0),
                function((stage / "intel_bios.c").read_text(), "psb_intel_init_bios"),
                function((stage / "intel_bios.c").read_text(), "psb_intel_destroy_bios"),
                function(gma_display_source, "gma_encoder_destroy"),
                item(gma_display_source, "const struct drm_encoder_funcs ", "gma_encoder_funcs"),
                function(lvds_init_source, "psb_intel_lvds_connector_setup"),
                function(lvds_init_source, "psb_intel_lvds_init"),
                function(lvds_init_source, "psb_intel_lvds_destroy"),
                function(oaktrail_lvds_source, "oaktrail_lvds_init"),
            )
        )
    )
    (output / "test-lvds-init.c").write_bytes(LVDS_INIT_FIXTURE.read_bytes())
    # The console's framebuffer probe.
    (output / "console-memory.current.inc").write_text(
        function(console, "psbfb_create") + function(console, "psbfb_probe")
        if own_console
        else function(console, "psb_fbdev_driver_fbdev_probe")
    )
    (output / "test-console-memory.c").write_bytes(CONSOLE_MEMORY_FIXTURE.read_bytes())
    write_sdvo_init_fixture(stage, output)
    write_oaktrail_pm_fixture(stage, output)
    write_psb_blank_fixture(stage, output)
    write_tunnel_creek_fixture(stage, output)
    write_cedarview_fixture(stage, output)
    write_probe_takeover_fixture(stage, output, own_console)
    gmbus_source = (stage / "intel_gmbus.c").read_text()
    (output / "gmbus-registers.current.inc").write_text(
        # The kernel builds with -fno-strict-overflow; here bit 31 must not shift a signed 1.
        "\n".join(
            re.findall(r"(?m)^#define\s+GMBUS\w+\s[^\n]*", (stage / "psb_intel_reg.h").read_text())
        ).replace("(1<<31)", "(1u<<31)")
        + "\n"
    )
    (output / "gmbus-wait.current.inc").write_text(
        re.search(r"(?ms)^#define _wait_for\(.*?^#define wait_for\([^\n]*\n", gmbus_source)[0]
    )
    (output / "gmbus.current.inc").write_text(
        function(gmbus_source, "gmbus_wait_idle")
        + "\n"
        + function(gmbus_source, "gmbus_xfer_body")
        + "\n"
        + function(gmbus_source, "gma_intel_del_gmbus")
        + "\n"
        + function(gmbus_source, "gma_intel_teardown_gmbus")
    )
    (output / "test-gmbus.c").write_bytes(GMBUS_FIXTURE.read_bytes())
    registers = (stage / "psb_intel_reg.h").read_text()
    (output / "i2c-registers.current.inc").write_text(
        "\n".join(re.findall(r"(?m)^#\s*define\s+GPIO(?:[A-F]|_\w+)\s[^\n]*", registers))
        + '\n#include "gmbus-registers.current.inc"\n'
    )
    for name, source in I2C_LINES.items():
        (output / f"i2c-{name}-lines.current.inc").write_text(
            without_includes((stage / source).read_text())
        )
        (output / f"test-i2c-{name}.c").write_text(
            f"#define I2C_{name.upper()}\n"
            + I2C_LINES_FIXTURE.read_text().replace(
                '"i2c-lines.current.inc"', f'"i2c-{name}-lines.current.inc"'
            )
        )
    (output / "gct.current.inc").write_text(
        re.search(
            r"(?ms)^struct oaktrail_timing_info \{.*?^struct oaktrail_gct_data \{.*?^\} __packed;\n",
            (stage / "oaktrail.h").read_text(),
        )[0]
    )
    (output / "mid-bios.current.inc").write_text(
        without_includes((stage / "mid_bios.c").read_text())
        + function((stage / "oaktrail_lvds.c").read_text(), "oaktrail_lvds_get_configuration_mode")
    )
    (output / "test-mid-bios.c").write_bytes(MID_BIOS_FIXTURE.read_bytes())
    # The CRTCs and the outputs as a load makes them, on each chip's pipes and masks.
    outputs = (stage / "psb_intel_drv.h").read_text()
    (output / "modeset-init.current.inc").write_text(
        "\n".join(re.findall(r"(?m)^#define INTEL_OUTPUT_\w+ \d+", outputs))
        + "\n"
        + "".join(
            f"#define {name}_CHIP_DATA "
            f"{' '.join(chip_data(text, 'pipes', 'hdmi_mask', 'lvds_mask', 'sdvo_mask').split())}\n"
            for name, text in (
                *((name.upper(), text) for name, text in chips.items()),
                ("TNC", tunnel_creek),
            )
        )
        + item(
            outputs,
            r"static inline struct gma_encoder \*gma_attached_encoder\(",
            "psb_intel_drv.h",
        )
        + "".join(
            item(crtcs, pattern, "psb_intel_display.c")
            for pattern in (
                r"int psb_intel_crtc_init\(",
                r"struct drm_crtc \*psb_intel_get_crtc_from_pipe\(",
                r"int gma_connector_clones\(",
            )
        )
        + "".join(
            function(console_source, name) for name in ("psb_setup_outputs", "psb_modeset_init")
        )
        + "".join(
            function(chips["oaktrail"], name)
            for name in ("oaktrail_output_init", "oaktrail_chip_setup")
        )
        + function(chips["psb"], "psb_chip_setup")
    )
    (output / "test-modeset-init.c").write_bytes(MODESET_INIT_FIXTURE.read_bytes())
    # Without the stubs of a kernel that has no ACPI.
    backlight_source = re.sub(
        r"(?s)\n#else\n.*?\n#endif", "\n#endif", ACPI_BACKLIGHT_SOURCE.read_text()
    )
    first_level = re.findall(r"(?m)^#define GMA_ACPI_FIRST_LEVEL[^\n]+\n", backlight_source)
    if len(first_level) != 1:
        raise ValueError("Missing the first level of ACPI's brightness list")
    (output / "acpi-backlight.current.inc").write_text(
        first_level[0]
        + item(backlight_source, r"struct gma_acpi_backlight \{", "ACPI backlight")
        + "\n".join(
            function(backlight_source, name)
            for name in (
                "gma_acpi_backlight_power",
                "gma_acpi_backlight_query",
                "gma_acpi_backlight_free",
                "gma_acpi_find_panel",
                "gma_acpi_backlight_get",
                "gma_acpi_backlight_update",
                "gma_acpi_backlight_init",
                "gma_acpi_backlight_restore",
                "gma_acpi_backlight_exit",
            )
        )
    )
    (output / "test-acpi-backlight.c").write_bytes(ACPI_BACKLIGHT_FIXTURE.read_bytes())
    shutil.copyfile(stage / "intel_bios.h", output / "intel_bios.h")
    bios_source = (stage / "intel_bios.c").read_text()
    psb_device_source = (stage / "psb_device.c").read_text()
    (output / "vbt-backlight.current.inc").write_text(
        "\n".join(
            re.findall(
                r"(?m)^#define (?:BLC_PWM|MHz|PSB_BLC|PSB_BACKLIGHT)[^\n]*", psb_device_source
            )
        )
        + "\n"
        + item(bios_source, r"static void \*find_section\(", "find_section")
        + item(bios_source, r"static u16\nget_blocksize\(", "get_blocksize")
        + "".join(
            re.findall(r"(?m)^#define\tTARGET_ADDR[^\n]*\n", bios_source)
            + [
                function(bios_source, name)
                for name in (
                    "fill_detail_timing_data",
                    "parse_backlight_data",
                    "parse_lfp_panel_data",
                    "parse_sdvo_panel_data",
                    "parse_general_features",
                    "find_child_devices",
                    "parse_sdvo_device_mapping",
                    "parse_driver_features",
                    "parse_device_mapping",
                )
            ]
        )
        + function(psb_device_source, "psb_backlight_setup")
    )
    (output / "test-vbt-backlight.c").write_bytes(VBT_BACKLIGHT_FIXTURE.read_bytes())
    # The extracted entry bodies matter only when each registered adapter uses them.
    for filename, assignments in (
        (
            "intel_i2c.c",
            (
                "chan->algo.pre_xfer = gma_i2c_pre_xfer;",
                "chan->algo.post_xfer = gma_i2c_post_xfer;",
            ),
        ),
        (
            "intel_gmbus.c",
            (
                "gpio->algo.pre_xfer = intel_gpio_pre_xfer;",
                "gpio->algo.post_xfer = intel_gpio_post_xfer;",
                ".master_xfer\t= gmbus_xfer,",
            ),
        ),
        ("psb_intel_sdvo.c", (".master_xfer\t= psb_intel_sdvo_ddc_proxy_xfer,",)),
    ):
        adapter_source = (stage / filename).read_text()
        for assignment in assignments:
            statement(adapter_source, assignment, filename + " adapter admission")
    access_groups = (
        (
            gate,
            (
                "gma_display_get",
                "gma_display_put",
                "gma_i2c_get",
                "gma_i2c_put",
                "gma_i2c_close",
            ),
        ),
        (
            (stage / "psb_intel_lvds.c").read_text(),
            ("psb_intel_lvds_get_modes",),
        ),
        (
            (stage / "psb_intel_sdvo.c").read_text(),
            (
                "psb_intel_sdvo_detect",
                "psb_intel_sdvo_get_modes",
                "psb_intel_sdvo_set_property",
                "psb_intel_sdvo_ddc_proxy_xfer",
            ),
        ),
        ((stage / "intel_i2c.c").read_text(), ("gma_i2c_pre_xfer", "gma_i2c_post_xfer")),
        (
            (stage / "intel_gmbus.c").read_text(),
            ("intel_gpio_pre_xfer", "intel_gpio_post_xfer", "gmbus_xfer"),
        ),
        (
            ACPI_BACKLIGHT_SOURCE.read_text(),
            ("gma_acpi_backlight_get", "gma_acpi_backlight_update"),
        ),
    )
    (output / "sleep-display-access.current.inc").write_text(
        "\n".join(function(source, name) for source, names in access_groups for name in names)
    )
    (output / "test-display-access.c").write_bytes(DISPLAY_ACCESS_FIXTURE.read_bytes())
    vblank_groups = (
        (
            IRQ_SOURCE,
            ("gma_irq_reconcile_vblank", "gma_irq_route", "gma_irq_open_route", "gma_irq_unseal"),
        ),
        (
            stage / "psb_irq.c",
            (
                "gma_crtc_enable_vblank",
                "gma_crtc_disable_vblank",
                "gma_crtc_get_vblank_counter",
            ),
        ),
        (ATOMIC_SOURCE, ("psb_intel_crtc_get_scanout_position",)),
        (
            DISPLAY_SOURCE,
            (
                "psb_pipe_position",
                "psb_owner_frames_after",
                "psb_flip_settle_locked",
                "psb_flip_arm",
            ),
        ),
    )
    (output / "sleep-vblank.current.inc").write_text(
        "#define PSB_LAST_LINE_READS "
        + re.search(r"^#define PSB_LAST_LINE_READS (\d+)", ATOMIC_SOURCE.read_text(), re.M)[1]
        + "\n"
        + item(DISPLAY_SOURCE.read_text(), r"struct psb_pipe_position \{", DISPLAY_SOURCE.name)
        + "\n"
        + "\n".join(
            function(source.read_text(), name) for source, names in vblank_groups for name in names
        )
    )
    for name, source in (
        ("psb", stage / "psb_device.c"),
        ("oaktrail", stage / "oaktrail_device.c"),
        ("tnc", TUNNEL_CREEK_SOURCE),
        ("cdv", stage / "cdv_device.c"),
    ):
        (output / f"{name}-vblank.current.inc").write_text(
            chip_data(
                source.read_text(), "vblank_irq", "max_vblank_count", "vblank_late", "scan_lines"
            )
        )
    (output / "test-vblank.c").write_bytes(VBLANK_FIXTURE.read_bytes())
    binaries = []
    for flavor, extra in flavors.items():
        flags = [
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wshadow",
            "-Wstrict-prototypes",
            f"-DLINUX_SERIES={series_number(series)}",
            *extra,
        ]
        if i386:
            flags += ["-m32"]
        binary = output / flavor
        children.append(
            command(
                [
                    "/usr/bin/cc",
                    *flags,
                    "-I" + str(ROOT / "kernel/memory"),
                    "-I" + str(ROOT / "kernel/engine"),
                    "-I" + str(ROOT / "src/raster"),
                    "-I" + str(ROOT / "src/raster/sgx535"),
                    "-I" + str(ROOT / "src/raster/sgx545"),
                    "-I" + str(ROOT / "kernel/source"),
                    "-I" + str(ROOT / "include/uapi/poulsback"),
                    "-I/usr/include/libdrm",
                    str(output / "test.c"),
                    str(linked[0]),
                    str(linked[2]),
                    str(linked[4]),
                    "-o",
                    str(binary),
                ],
                output,
                flavor + "-compile",
            )
        )
        elf = binary.read_bytes()[:20]
        if elf[:4] != b"\x7fELF" or (
            i386 and (elf[4] != 1 or int.from_bytes(elf[18:20], "little") != 3)
        ):
            raise ValueError("Unexpected compiled target")
        binaries.append(identity(binary))
        children.append(command([str(binary)], output, flavor + "-run"))
        irq_binary = output / f"sleep-irq-{flavor}"
        children.append(
            command(
                [
                    "/usr/bin/cc",
                    *flags,
                    "-Wno-unused-parameter",
                    "-I" + str(ROOT / "kernel/engine"),
                    str(output / "test-irq.c"),
                    "-o",
                    str(irq_binary),
                ],
                output,
                f"sleep-irq-{flavor}-compile",
            )
        )
        binaries.append(identity(irq_binary))
        children.append(command([str(irq_binary)], output, f"sleep-irq-{flavor}-run"))
        for fixture in (
            "unwind",
            "opregion",
            "lvds-init",
            "console-memory",
            "cedarview",
            "sdvo-init",
            "probe-takeover",
            "psb-blank",
            "gmbus",
            *(f"i2c-{name}" for name in I2C_LINES),
            "acpi-backlight",
            "vbt-backlight",
            "mid-bios",
            "gem",
            "modeset-init",
            "tunnel-creek",
        ):
            fixture_binary = output / f"sleep-{fixture}-{flavor}"
            children.append(
                command(
                    [
                        "/usr/bin/cc",
                        *flags,
                        str(output / f"test-{fixture}.c"),
                        "-o",
                        str(fixture_binary),
                    ],
                    output,
                    f"sleep-{fixture}-{flavor}-compile",
                )
            )
            binaries.append(identity(fixture_binary))
            cases = ("0", "1", "2", "3") if fixture == "unwind" else (None,)
            for case in cases:
                fixture_args = [str(fixture_binary)] + ([case] if case is not None else [])
                children.append(
                    command(fixture_args, output, f"sleep-{fixture}-{flavor}-run{case or ''}")
                )
        vblank_binary = output / f"sleep-vblank-{flavor}"
        children.append(
            command(
                [
                    "/usr/bin/cc",
                    *flags,
                    "-Wno-unused-parameter",
                    "-I" + str(ROOT / "kernel/display"),
                    "-I" + str(ROOT / "kernel/source"),
                    str(output / "test-vblank.c"),
                    "-o",
                    str(vblank_binary),
                ],
                output,
                f"sleep-vblank-{flavor}-compile",
            )
        )
        binaries.append(identity(vblank_binary))
        children.append(command([str(vblank_binary)], output, f"sleep-vblank-{flavor}-run"))
        access_binary = output / f"sleep-display-access-{flavor}"
        children.append(
            command(
                [
                    "/usr/bin/cc",
                    *flags,
                    "-Wno-unused-parameter",
                    str(output / "test-display-access.c"),
                    "-o",
                    str(access_binary),
                ],
                output,
                f"sleep-display-access-{flavor}-compile",
            )
        )
        binaries.append(identity(access_binary))
        children.append(command([str(access_binary)], output, f"sleep-display-access-{flavor}-run"))
        oaktrail_binary = output / f"oaktrail-pm-{flavor}"
        children.append(
            command(
                [
                    "/usr/bin/cc",
                    *flags,
                    str(output / "test-oaktrail-pm.c"),
                    "-o",
                    str(oaktrail_binary),
                ],
                output,
                f"oaktrail-pm-{flavor}-compile",
            )
        )
        binaries.append(identity(oaktrail_binary))
        children.append(command([str(oaktrail_binary)], output, f"oaktrail-pm-{flavor}-run"))
    if project != [identity(path) for path in inputs]:
        raise ValueError("Project inputs changed")
    report = {
        "status": "PASS_SOURCE_BOUND_DISPLAY_GTT_CPU",
        "scope": "I386_RAM_CPU" if i386 else "HOST_RAM_CPU",
        "project_inputs": project,
        "series": series,
        "staged_sources": [
            identity(stage / name)
            for name in (
                "backlight.c",
                "gtt.c",
                "gtt.h",
                "gem.c",
                "psb_drv.c",
                "psb_drv.h",
                "psb_reg.h",
                "psb_device.c",
                "psb_intel_drv.h",
                "psb_intel_lvds.c",
                "psb_intel_reg.h",
                "psb_irq.c",
                "intel_bios.c",
                "intel_bios.h",
                "opregion.c",
                "oaktrail_device.c",
            )
        ],
        "binaries": binaries,
        "children": children,
        "inputs_unchanged": True,
        "hardware": False,
        "GPU_retirement": False,
        "prewrite_firmware_root_authenticated": False,
    }
    write_json(output / "report.json", report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--series", choices=kernel_source.all_series(), default=kernel_source.SERIES
    )
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--i386", action="store_true")
    args = parser.parse_args()
    report = run(args.output, args.series, args.i386)
    print(
        json.dumps(
            {
                "status": report["status"],
                "scope": report["scope"],
                "report": str(args.output.absolute() / "report.json"),
            }
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
