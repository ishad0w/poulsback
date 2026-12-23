# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""The advertised GL extension set is pinned to its evidence file."""

import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "src/gallium/mesa/poulsback"
EVIDENCE = json.loads((DRIVER / "gl-extensions.json").read_text())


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
        hidden = sorted(n for n, e in EVIDENCE["extensions"].items() if e["state"] == "hidden")
        self.assertEqual(names, hidden)

    def test_advertised_set_is_the_measured_set_without_the_hidden_names(self):
        measured = set(EVIDENCE["measured"]["names"])
        self.assertEqual(set(EVIDENCE["extensions"]), measured)
        advertised = {n for n, e in EVIDENCE["extensions"].items() if e["state"] == "advertised"}
        self.assertEqual(advertised, measured - set(n[4:] for n in hidden_in_source()))
        self.assertEqual(len(advertised), 138)

    def test_reference_names_stay_unless_excluded_or_separate(self):
        reference = set(EVIDENCE["reference"])
        excluded, separate = set(EVIDENCE["excluded"]), set(EVIDENCE["separate"])
        self.assertLessEqual(excluded | separate, reference)
        for name in reference - excluded - separate:
            self.assertEqual(EVIDENCE["extensions"][name]["state"], "advertised", name)
        for name in excluded | separate:
            self.assertNotIn(name, EVIDENCE["extensions"], name)

    def test_classes_and_counts(self):
        classes = {}
        for name, entry in EVIDENCE["extensions"].items():
            self.assertIn(entry["class"], EVIDENCE["classes"], name)
            self.assertEqual(entry["state"] == "hidden", entry["class"] == "hidden", name)
            classes.setdefault(entry["class"], set()).add(name)
        self.assertEqual(
            {k: len(v) for k, v in classes.items()},
            {
                "reference": 65,
                "mesa-always-on": 48,
                "alias": 8,
                "evidence": 11,
                "window-system": 1,
                "robust-context": 3,
                "egl-image": 2,
                "hidden": 21,
            },
        )
        self.assertFalse(classes["reference"] - set(EVIDENCE["reference"]))
        # always-on names are visible without evidence, never counted as evidence-backed
        for name in (
            classes["mesa-always-on"]
            | classes["alias"]
            | classes["window-system"]
            | classes["robust-context"]
            | classes["egl-image"]
        ):
            self.assertNotIn(name, EVIDENCE["reference"], name)
        for name in classes["evidence"]:
            entry = EVIDENCE["extensions"][name]
            piglit = entry["piglit"]
            self.assertGreater(piglit.get("pass", 0), 0, name)
            self.assertLessEqual(set(piglit), {"pass", "skip", "fail"}, name)
            # a failure is advertised only as a recorded known failure with a stated decision and reason
            known = entry.get("known_failure")
            self.assertEqual(piglit.get("fail", 0), len(known["tests"]) if known else 0, name)
            if known:
                decision = known["decision"]
                self.assertTrue(known["why"], name)
                self.assertTrue(decision.startswith("advertise with the gap recorded"), name)

    def test_extra_names_have_a_reason_and_hidden_names_no_passing_evidence(self):
        reference = set(EVIDENCE["reference"])
        for name, entry in EVIDENCE["extensions"].items():
            self.assertTrue(entry["reason"], name)
            if name in reference:
                continue
            piglit = entry.get("piglit", {})
            if entry["state"] == "hidden":
                self.assertFalse(piglit and set(piglit) <= {"pass", "skip"}, name)

    def test_egl_mesa_always_on_names(self):
        """The EGL names Mesa sets for every driver with no override: recorded, sorted, under the mesa-always-on
        class, the same rule as the GL always-on names (no driver code, no conformance evidence)."""
        egl = EVIDENCE["egl"]
        self.assertIn(egl["class"], EVIDENCE["classes"])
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
        # EGL names are their own set: the GL ledger's names carry no API prefix, so an EGL_ one there is
        # an EGL name mixed into it
        self.assertFalse([name for name in EVIDENCE["extensions"] if name.startswith("EGL_")])


if __name__ == "__main__":
    unittest.main()
