# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""gl-extensions.json: its hidden names are the driver's, and each name has a class. Which names a
context lists is checked by the Gallium fixtures poulsback-extensions and, for the names of
OpenGL ES alone (es_hidden), poulsback-half-floats."""

from collections import Counter
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "src/gallium/mesa/poulsback"
POLICY = json.loads((DRIVER / "gl-extensions.json").read_text())

# The names of the reference list that Mesa has: visible, whatever the file says.
REFERENCE = """
    ARB_depth_texture ARB_draw_buffers ARB_fragment_program ARB_fragment_shader
    ARB_half_float_pixel ARB_multisample ARB_multitexture ARB_occlusion_query
    ARB_pixel_buffer_object ARB_point_parameters ARB_point_sprite ARB_shader_objects
    ARB_shading_language_100 ARB_shadow ARB_texture_border_clamp ARB_texture_compression
    ARB_texture_cube_map ARB_texture_env_add ARB_texture_env_combine ARB_texture_env_crossbar
    ARB_texture_env_dot3 ARB_texture_float ARB_texture_mirrored_repeat
    ARB_texture_non_power_of_two ARB_texture_rectangle ARB_transpose_matrix
    ARB_vertex_buffer_object ARB_vertex_program ARB_vertex_shader ARB_window_pos EXT_abgr
    EXT_bgra EXT_blend_color EXT_blend_equation_separate EXT_blend_func_separate
    EXT_blend_minmax EXT_blend_subtract EXT_compiled_vertex_array EXT_draw_range_elements
    EXT_fog_coord EXT_framebuffer_blit EXT_framebuffer_object EXT_multi_draw_arrays
    EXT_packed_pixels EXT_rescale_normal EXT_secondary_color EXT_separate_specular_color
    EXT_shadow_funcs EXT_stencil_two_side EXT_stencil_wrap EXT_texture3D
    EXT_texture_compression_s3tc EXT_texture_cube_map EXT_texture_edge_clamp
    EXT_texture_env_add EXT_texture_env_combine EXT_texture_env_dot3 EXT_texture_lod_bias
    EXT_texture_object EXT_vertex_array NV_blend_square NV_texgen_reflection
    NV_texture_rectangle S3_s3tc SGIS_generate_mipmap
""".split()


def hidden_in_source():
    """The names of poulsback_hidden_gl_extensions, in source order."""
    text = (DRIVER / "poulsback_extensions.c").read_text()
    body = re.search(r"poulsback_hidden_gl_extensions\[\] =\s*((?:\"[^\"]*\"\s*)+);", text)
    value = "".join(re.findall(r"\"([^\"]*)\"", body.group(1)))
    return value.split(" ")


class GlExtensions(unittest.TestCase):
    def test_source_hides_exactly_the_hidden_names(self):
        tokens = hidden_in_source()
        self.assertTrue(all(token.startswith("-GL_") for token in tokens), tokens)
        names = [token[len("-GL_") :] for token in tokens]
        self.assertEqual(names, sorted(set(names)))
        desktop = [n for n, c in POLICY["extensions"].items() if c == "hidden"]
        self.assertEqual(names, sorted([*desktop, *POLICY["es_hidden"]]))
        self.assertFalse(set(POLICY["es_hidden"]) & set(POLICY["extensions"]))
        self.assertTrue(all(POLICY["es_hidden"].values()))

    def test_every_name_has_a_known_class_and_every_note_a_name(self):
        names = POLICY["extensions"]
        self.assertEqual(list(names), sorted(names))
        self.assertEqual(set(names.values()), set(POLICY["classes"]))
        self.assertEqual([n for n, c in names.items() if c == "reference"], REFERENCE)
        # A name of another class that moves changes these.
        self.assertEqual(
            Counter(names.values()),
            {
                "reference": 65,
                "mesa-always-on": 48,
                "alias": 8,
                "evidence": 14,
                "host-tested": 1,
                "window-system": 1,
                "robust-context": 3,
                "egl-image": 2,
                "memory-size": 2,
                "hidden": 18,
            },
        )
        self.assertLessEqual(set(POLICY["notes"]), set(names))
        self.assertFalse(set(POLICY["absent"]) & set(names))
        for reason in (*POLICY["notes"].values(), *POLICY["absent"].values()):
            self.assertTrue(reason)

    def test_every_known_failure_is_of_a_visible_name_and_says_what_fails(self):
        named, unnamed = (POLICY["known_failures"][key] for key in ("named", "unnamed"))
        # A failure that is gone leaves the file and these counts in one change.
        self.assertEqual((sum(map(len, named.values())), len(unnamed)), (6, 10))
        for name in (*named, *unnamed):
            self.assertNotEqual(POLICY["extensions"][name], "hidden", name)
        for name in named:
            self.assertTrue(named[name] and all(named[name].values()), name)
        self.assertTrue(all(unnamed.values()))
        # A name visible for its passing tests has every failure named.
        for name in unnamed:
            self.assertEqual(POLICY["extensions"][name], "mesa-always-on", name)

    def test_egl_mesa_always_on_names(self):
        """The EGL names Mesa sets for every driver with no override: recorded, sorted, under the mesa-always-on
        class, the same rule as the GL always-on names (no driver code, no conformance evidence)."""
        egl = POLICY["egl"]
        self.assertIn(egl["class"], POLICY["classes"])
        self.assertEqual(egl["class"], "mesa-always-on")
        self.assertTrue(egl["rule"])
        names = egl["names"]
        self.assertTrue(all(name.startswith("EGL_") for name in names), names)
        self.assertEqual(names, sorted(set(names)))
        self.assertEqual(
            set(names),
            {
                "EGL_ANDROID_blob_cache",
                "EGL_ANGLE_sync_control_rate",
                "EGL_EXT_config_select_group",
                "EGL_EXT_explicit_device",
                "EGL_EXT_platform_xcb",
                "EGL_KHR_cl_event2",
                "EGL_KHR_context_flush_control",
                "EGL_MESA_gl_interop",
                "EGL_NOK_texture_from_pixmap",
            },
        )
        # EGL names are their own set: the GL names carry no API prefix, so an EGL_ one there is
        # an EGL name mixed into it
        self.assertFalse([name for name in POLICY["extensions"] if name.startswith("EGL_")])


if __name__ == "__main__":
    unittest.main()
