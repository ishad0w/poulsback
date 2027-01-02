# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Each quality gate fails on its planted case; the debt list only shrinks."""

import contextlib
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import tempfile
import textwrap
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("poulsback_quality", ROOT / "tools/quality.py")
QUALITY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(QUALITY)


class Tree(unittest.TestCase):
    def setUp(self):
        storage = tempfile.TemporaryDirectory(prefix="poulsback-quality-")
        self.addCleanup(storage.cleanup)
        self.root = Path(storage.name)

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(textwrap.dedent(text))
        return path

    def compile(self, relative, *flags):
        obj = self.root / (relative + ".o")
        subprocess.run(
            ["cc", "-c", "-O2", "-g", "-ffunction-sections", "-fdata-sections", *QUALITY.GRAPH,
             *flags, str(self.root / relative), "-o", str(obj)],
            check=True, capture_output=True,
        )  # fmt: skip
        return obj

    def path_of(self, file):
        prefix = str(self.root) + "/"
        return file[len(prefix) :] if file.startswith(prefix) else None

    def facts(self, *pairs):
        return QUALITY.facts_of([(obj, relative, self.path_of) for obj, relative in pairs])


LIBRARY = """\
    int used(int x);
    int planted_dead(int x);
    int api(int x);
    __attribute__((visibility("default"))) int api(int x) { return used(x) + 1; }
    int planted_dead(int x) { return x * 7; }
"""
HELPER = """\
    int used(int x);
    int planted_global = 3;
    int used(int x) { return x + planted_global; }
"""


class DeadAndStatic(Tree):
    def link(self):
        objects = [self.compile("src/lib.c", "-fPIC", "-fvisibility=hidden"),
                   self.compile("src/helper.c", "-fPIC", "-fvisibility=hidden")]  # fmt: skip
        link_map = self.root / "link.map"
        done = subprocess.run(
            ["cc", "-shared", "-Wl,--gc-sections", "-Wl,--print-gc-sections", f"-Wl,-Map={link_map}",
             "-Wl,--cref", "-o", str(self.root / "lib.so"), *map(str, objects)],
            check=True, capture_output=True, text=True,
        )  # fmt: skip
        facts = self.facts((objects[0], "src/lib.c"), (objects[1], "src/helper.c"))
        return facts, done.stderr, link_map.read_text()

    def test_planted_dead_function_is_dropped(self):
        self.write("src/lib.c", LIBRARY)
        self.write("src/helper.c", HELPER)
        facts, log, link_map = self.link()
        state = QUALITY.link_dropped(facts, log, link_map)
        self.assertFalse(state["src/lib.c", "planted_dead"])
        self.assertTrue(state["src/lib.c", "api"])
        self.assertTrue(state["src/helper.c", "used"])

    def test_planted_unused_global_must_be_static(self):
        self.write("src/lib.c", LIBRARY)
        self.write("src/helper.c", HELPER)
        facts, _, _ = self.link()
        hits = QUALITY.gate_static(facts, {"api"})
        self.assertIn("src/helper.c:planted_global", hits)
        self.assertIn("src/lib.c:planted_dead", hits)
        self.assertNotIn("src/helper.c:used", hits)
        self.assertNotIn("src/lib.c:api", hits)

    def test_va_driver_keeps_only_what_it_uses_in_the_files_it_links(self):
        self.write("src/va/va.h", "static inline int fits(int x) { return x < 9; }\n")
        va = self.write(
            "src/va/va.c",
            """\
            #include "va.h"
            int engine_draw(int x);
            int va_shared = 2;
            int va_alone = 3;
            /* copied by hand */
            int flush(int x) { return fits(x) ? engine_draw(x) : va_alone; }
            """,
        )
        user = self.write("src/va/user.c", "extern int va_shared;\nint *user = &va_shared;\n")
        # The archive member that defines what the driver calls, and files it does not link.
        self.write(
            "src/engine.c",
            "int copied(int x) { return x * 5; }\nint engine_draw(int x) { return x + 1; }\n",
        )
        self.write(
            "src/other.c",
            """\
            __attribute__((used)) static int flush(int x) { return x * 3; }
            __attribute__((used)) static int fits(int x) { return x * 4; }
            """,
        )
        self.write("kernel/module.c", "int fits(int x) { return x + 2; }\n")
        names = ("src/engine.c", "src/other.c", "kernel/module.c", "src/va/va.c")
        facts = self.facts(*((self.compile(name), name) for name in names))
        defined = {(path, name) for fact in facts for name, (_, path) in fact.functions.items()}
        defined |= {(path, name) for fact in facts for name, path in fact.globals.items()}
        defined.add(("src/va/va.h", "fits"))  # inlined: no symbol of its own
        sources = {"src/va/va.c": va.read_text(), "src/va/user.c": user.read_text()}
        used = QUALITY.va_uses(sources, {*sources, "src/va/va.h"}, facts[:2], defined)
        self.assertEqual(
            used,
            {
                ("src/engine.c", "engine_draw"),
                ("src/va/va.h", "fits"),
                ("src/va/va.c", "va_shared"),
            },
        )
        dead, _ = QUALITY.classify_dropped({key: key in used for key in defined}, {}, {}, set())
        self.assertIn("src/other.c:flush", dead)
        self.assertIn("src/other.c:fits", dead)
        self.assertIn("src/engine.c:copied", dead)
        self.assertNotIn("src/engine.c:engine_draw", dead)
        static = QUALITY.gate_static(facts, set(), used)
        self.assertIn("src/va/va.c:va_alone", static)
        self.assertIn("kernel/module.c:fits", static)
        self.assertNotIn("src/va/va.c:va_shared", static)
        self.assertNotIn("src/engine.c:engine_draw", static)

    def test_a_function_gone_from_the_link_order_is_named(self):
        text = """
.init           0x0000000000000100        0x1
 *(.text.elsewhere .text.elsewhere.*)
.text.first     0x0000000000001000      0x100
 *(.text.kept .text.kept.*)
 .text.kept     0x0000000000001000       0x10 a.o
                0x0000000000001000                kept
 *(.text.split .text.split.*)
 *fill*         0x0000000000001010        0x4
 .text.split.constprop.0
                0x0000000000001014       0x10 a.o
 *(.text.inlined .text.inlined.*)
 *(.text.renamed .text.renamed.*)
.text           0x0000000000001100      0x100
 *(.text.unlikely .text.unlikely.*)
"""
        self.assertEqual(QUALITY.order_unmatched(text), ["inlined", "renamed"])
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "a.c").write_text(
                "static void inlined(void) {}\nvoid renamed_now(void) {}\n"
            )
            Path(folder, "tests").mkdir()
            Path(folder, "tests/test_a.c").write_text("static void renamed(void) {}\n")
            self.assertEqual(QUALITY.order_gone(text, folder), ["renamed"])

    def test_shared_archive_is_inside_ddx_and_keeps_real_reach(self):
        self.write(
            "src/shared.c",
            "int same_tu(int x); int needed(int x); int unused(int x);\n"
            "int same_tu(int x) { return x + 2; }\n"
            "int needed(int x) { return same_tu(x); }\n"
            "int unused(int x) { return x - 2; }\n",
        )
        self.write(
            "src/glue.c",
            "int needed(int x); int shared_draw(int x);\n"
            "int shared_draw(int x) { return needed(x); }\n",
        )
        self.write(
            "src/ddx/draw.c",
            "int shared_draw(int x);\n"
            '__attribute__((visibility("default"))) int api(int x);\n'
            "int api(int x) { return shared_draw(x); }\n",
        )
        shared = self.compile("src/shared.c", "-fPIC")
        glue = self.compile("src/glue.c", "-fPIC")
        draw = self.compile("src/ddx/draw.c", "-fPIC", "-fvisibility=hidden")
        archive, mapping = self.root / "libcommon.a", self.root / "shared.map"
        subprocess.run(
            ["ar", "rcs", str(archive), str(shared), str(glue)], check=True, capture_output=True
        )
        linked = subprocess.run(
            ["cc", "-shared", "-Wl,--gc-sections", "-Wl,--print-gc-sections",
             "-Wl,--exclude-libs,libcommon.a",
             "-Wl,--cref", f"-Wl,-Map={mapping}", "-o", str(self.root / "shared.so"),
             str(draw), str(archive)], check=True, capture_output=True, text=True,
        )  # fmt: skip
        text = mapping.read_text()
        owned = ("/ddx/", "libcommon.a(")
        self.assertIn("needed", QUALITY.outside_references(text, ("/ddx/",)))
        self.assertNotIn("same_tu", QUALITY.outside_references(text, owned))
        self.assertNotIn("needed", QUALITY.outside_references(text, owned))
        facts = self.facts((shared, "src/shared.c"), (glue, "src/glue.c"), (draw, "src/ddx/draw.c"))
        state = QUALITY.link_dropped(facts[:2], linked.stderr, text, "libcommon.a")
        self.assertTrue(state["src/shared.c", "needed"])
        self.assertFalse(state["src/shared.c", "unused"])
        hits = QUALITY.gate_static(facts, {"api"} | QUALITY.outside_references(text, owned))
        self.assertIn("src/shared.c:same_tu", hits)
        exports = subprocess.check_output(
            ["readelf", "--dyn-syms", "-W", str(self.root / "shared.so")], text=True
        )
        names = {line.split()[7] for line in exports.splitlines() if len(line.split()) >= 8}
        self.assertTrue(names.isdisjoint({"needed", "same_tu", "shared_draw", "unused"}))
        self.assertIn("api", names)

    def test_foreign_archive_callers_remain_external(self):
        text = (
            "Cross Reference Table\n\nSymbol File\nhelper /out/mesa/libcommon.a(helper.o)\n"
            "    /out/ddx/draw.o\n    /sdk/libforeign.a(caller.o)\n"
        )
        self.assertIn("helper", QUALITY.outside_references(text, ("/ddx/", "libcommon.a(")))

    def test_callee_of_a_test_only_builder_is_test_reach_and_an_orphan_is_dead(self):
        self.write(
            "src/b.c",
            """\
            static int helper(int x) { return x * 2; }
            __attribute__((used)) static int orphan(int x) { return x - 1; }
            int builder(int x);
            int builder(int x) { return helper(x) + 1; }
            __attribute__((visibility("default"))) int api(int x);
            __attribute__((visibility("default"))) int api(int x) { return x; }
            """,
        )
        obj = self.compile("src/b.c", "-fPIC", "-fvisibility=hidden")
        facts = self.facts((obj, "src/b.c"))
        link_map = self.root / "b.map"
        done = subprocess.run(
            ["cc", "-shared", "-Wl,--gc-sections", "-Wl,--print-gc-sections", f"-Wl,-Map={link_map}",
             "-o", str(self.root / "b.so"), str(obj)], check=True, capture_output=True, text=True,
        )  # fmt: skip
        state = QUALITY.link_dropped(facts, done.stderr, link_map.read_text())
        nodes = {}
        for name, (section, location) in facts[0].functions.items():
            nodes.setdefault((location, QUALITY.base_name(name)), set()).add(("mesa", 0, section))
        dead, test_reach = QUALITY.classify_dropped(
            state, nodes, {"mesa": QUALITY.section_edges(facts)}, {"builder"}
        )
        self.assertEqual(set(test_reach), {"src/b.c:builder", "src/b.c:helper"})
        self.assertIn("through builder", test_reach["src/b.c:helper"][1])
        self.assertEqual(set(dead), {"src/b.c:orphan"})

    def test_planted_never_running_function_leaves_the_lto_link(self):
        # The constant flag crosses a translation unit, so only the LTO link folds it.
        self.write(
            "src/flag.c",
            "static int capture(int x) { return x * 3; }\n"
            "int work(int x, int flag);\nint work(int x, int flag) { return flag ? capture(x) : x + 1; }\n",
        )
        self.write(
            "src/api.c",
            "int work(int x, int flag);\n__attribute__((visibility(\"default\"))) int api(int x);\n"
            "__attribute__((visibility(\"default\"))) int api(int x) { return work(x, 0); }\n",
        )
        objects = [
            self.compile(n, "-fPIC", "-fvisibility=hidden") for n in ("src/flag.c", "src/api.c")
        ]
        facts = self.facts((objects[0], "src/flag.c"), (objects[1], "src/api.c"))
        link_map = self.root / "normal.map"
        done = subprocess.run(
            ["cc", "-shared", "-Wl,--gc-sections", "-Wl,--print-gc-sections", f"-Wl,-Map={link_map}",
             "-o", str(self.root / "normal.so"), *map(str, objects)], check=True, capture_output=True, text=True,
        )  # fmt: skip
        state = QUALITY.link_dropped(facts, done.stderr, link_map.read_text())
        linked = {key for key, kept in state.items() if kept}
        self.assertIn(("src/flag.c", "capture"), linked)
        lto = []
        for name in ("src/flag.c", "src/api.c"):
            lto.append(self.root / (name + ".lto.o"))
            subprocess.run(["cc", "-c", "-g", "-fPIC", "-fvisibility=hidden", *QUALITY.LTO, str(self.root / name),
                            "-o", str(lto[-1])], check=True, capture_output=True)  # fmt: skip
        subprocess.run(["cc", "-shared", "-fPIC", "-g", *QUALITY.LTO, "-o", str(self.root / "lto.so"), *map(str, lto)],
                       check=True, capture_output=True)  # fmt: skip
        # A test's function is no product; other is in the first library only, api in the second.
        self.write("src/other.c", "int other(void);\nint other(void) { return 1; }\n")
        subprocess.run(["cc", "-shared", "-fPIC", "-g", "-o", str(self.root / "other.so"),
                        str(self.root / "src/other.c")], check=True, capture_output=True)  # fmt: skip
        libraries = [self.root / "other.so", self.root / "lto.so"]
        linked |= {("src/other.c", "other"), ("tests/unit/test_flag.c", "main")}
        never = QUALITY.never_runs(linked, set(), libraries, self.path_of)
        self.assertIn(("src/flag.c", "capture"), never)
        self.assertNotIn(("src/other.c", "other"), never)
        self.assertNotIn(("src/api.c", "api"), never)
        self.assertNotIn(("tests/unit/test_flag.c", "main"), never)
        in_module = {("src/flag.c", "capture")}
        self.assertNotIn(
            ("src/flag.c", "capture"),
            QUALITY.never_runs(linked, in_module, libraries, self.path_of),
        )

    def test_two_live_statics_of_one_name_both_stay_runnable(self):
        for name in ("a", "b"):
            self.write(
                f"src/{name}.c",
                f"static int same(int x) {{ return x + {len(name)}; }}\n"
                f"__attribute__((visibility(\"default\"))) int api_{name}(int x);\n"
                f"__attribute__((visibility(\"default\"))) int api_{name}(int x) {{ return same(x); }}\n",
            )
        objects = []
        for name in ("src/a.c", "src/b.c"):
            objects.append(self.root / (name + ".lto.o"))
            subprocess.run(["cc", "-c", "-g", "-fPIC", "-fvisibility=hidden", *QUALITY.LTO, str(self.root / name),
                            "-o", str(objects[-1])], check=True, capture_output=True)  # fmt: skip
        subprocess.run(["cc", "-shared", "-fPIC", "-g", *QUALITY.LTO, "-o", str(self.root / "lto.so"), *map(str, objects)],
                       check=True, capture_output=True)  # fmt: skip
        found = {
            (Path(file).name, QUALITY.base_name(f))
            for f, file in QUALITY.symbol_pairs(self.root / "lto.so")
        }
        self.assertLessEqual({("a.c", "same"), ("b.c", "same")}, found)

    def test_module_reach_follows_relocations_from_loader_sections(self):
        self.write(
            "kernel/mod.c",
            """\
            static int helper(int x) { return x + 1; }
            static int entry(void) { return helper(2); }
            static int planted(void) { return helper(3); }
            __attribute__((used, section(".gnu.linkonce.this_module"))) static void *module[] = {entry};
            __attribute__((used, section("__mcount_loc"))) static void *metadata[] = {planted};
            """,
        )
        facts = self.facts((self.compile("kernel/mod.c"), "kernel/mod.c"))
        reached = QUALITY.kernel_reach(facts)
        sections = {name: section for name, (section, _) in facts[0].functions.items()}
        self.assertIn((0, sections["entry"]), reached)
        self.assertIn((0, sections["helper"]), reached)
        self.assertNotIn((0, sections["planted"]), reached)

    def test_header_inline_belongs_to_its_header_with_the_kernel_flags(self):
        # A kernel without debug info leaves nm -l no file, so gfp.h's
        # warn_if_node_offline, emitted out of line under -fno-inline, must not count as the driver's.
        with tempfile.TemporaryDirectory(prefix="poulsback-header-") as include:
            Path(include, "helper.h").write_text(
                "static inline int helper(int x) { return x + 1; }\n"
            )
            self.write(
                "kernel/mod.c",
                "#include <helper.h>\nint entry(int x);\nint entry(int x) { return helper(x); }\n",
            )
            built = {}
            for name, flags in (
                ("kernel", QUALITY.KERNEL_FLAGS),
                ("bare", ("-ffunction-sections", *QUALITY.GRAPH)),
            ):
                built[name] = self.root / f"{name}.o"
                subprocess.run(
                    ["cc", "-c", "-O2", *flags, f"-I{include}", str(self.root / "kernel/mod.c"), "-o", str(built[name])],
                    check=True, capture_output=True,
                )  # fmt: skip
        facts = QUALITY.require_line_info(self.facts((built["kernel"], "kernel/mod.c")))
        self.assertEqual(facts[0].functions["helper"][1], None)
        self.assertEqual(facts[0].functions["entry"][1], "kernel/mod.c")
        with self.assertRaisesRegex(ValueError, "bare.o"):
            QUALITY.require_line_info(self.facts((built["bare"], "kernel/mod.c")))

    def test_unknown_module_section_fails_loudly(self):
        self.write(
            "kernel/mod.c",
            """\
            static int entry(void) { return 1; }
            __attribute__((used, section(".gnu.linkonce.this_module"))) static void *module[] = {entry};
            __attribute__((used, section("mystery"))) static void *odd[] = {entry};
            """,
        )
        facts = self.facts((self.compile("kernel/mod.c"), "kernel/mod.c"))
        with self.assertRaisesRegex(ValueError, "mystery"):
            QUALITY.kernel_reach(facts)

    def test_warning_gate_counts_product_diagnostics_once(self):
        text = (
            "src/a.c:3:5: warning: declaration of 'x' shadows a parameter [-Wshadow]\n"
            "src/a.c:3:5: warning: declaration of 'x' shadows a parameter [-Wshadow]\n"
            "src/a.c:9:1: warning: no previous prototype for 'f' [-Wmissing-prototypes]\n"
            "/usr/include/x.h:1:1: warning: declaration of 'y' shadows a global [-Wshadow]\n"
            "src/a.c:12:1: warning: format string [-Wformat]\n"
        )
        hits = QUALITY.gate_warning([text, text], lambda f: f if f.startswith("src/") else None)
        self.assertEqual(hits["src/a.c:-Wshadow"][0], 1)
        self.assertEqual(hits["src/a.c:-Wmissing-prototypes"][0], 1)
        self.assertEqual(len(hits), 2)

    def test_a_module_build_refuses_every_other_warning(self):
        known = (
            "  CC [M]  drm_plane.o\n"
            "include/linux/wait.h:9:1: warning: declaration of 'x' shadows a local [-Wshadow]\n"
            "v.c:9:1: warning: the frame size of 1116 bytes is larger [-Wframe-larger-than=]\n"
            'WARNING: modpost: "drm_dev_put" [poulsback.ko] undefined!\n'
        )
        QUALITY.refuse_warnings(known)
        for warning in (
            "include/drm/drm_print.h:5:3: warning: format '%u' expects an int [-Wformat=]",
            "psb_drv.c:7:2: warning: makes integer from pointer without a cast [-Wint-conversion]",
            "psb_drv.c:9:2: warning: 'f' defined but not used [-Wunused-function]",
            "engine.h:1:2: warning: 'a' defined but not used [-Wunused-const-variable=]",
            "engine.c:1:2: warning: no option names this one",
        ):
            with self.subTest(warning), self.assertRaisesRegex(ValueError, "Compiler warnings"):
                QUALITY.refuse_warnings(known + warning + "\n")

    def test_a_module_build_refuses_calls_of_libgcc(self):
        known = "".join(
            f"                 U {name}\n"
            for name in ("__kmalloc", "__x86_indirect_thunk_eax", "__sw_hweight32", "kvfree")
        )
        QUALITY.refuse_libgcc(known)
        for name in ("__udivdi3", "__divdi3", "__umoddi3", "__udivmoddi4", "__popcountdi2"):
            with self.subTest(name), self.assertRaisesRegex(ValueError, name):
                QUALITY.refuse_libgcc(known + f"                 U {name}\n")


class TextGates(Tree):
    def test_planted_long_function_and_file(self):
        body = "".join(f"    x += {i};\n" for i in range(QUALITY.FUNCTION_LINES))
        text = (
            "int long_one(int x)\n{\n"
            + body
            + "    return x;\n}\nint short_one(void) { return 1; }\n"
        )
        text += "/* filler */\n" * QUALITY.FILE_LINES
        hits = QUALITY.gate_size(self.root, {"src/big.c": text})
        self.assertIn("src/big.c", hits)
        self.assertIn("src/big.c:long_one", hits)
        self.assertNotIn("src/big.c:short_one", hits)

    def test_size_hits_are_reported_and_never_fail_check(self):
        body = "".join(f"    x += {i};\n" for i in range(QUALITY.FUNCTION_LINES))
        self.write("src/big.c", "int long_one(int x)\n{\n" + body + "    return x;\n}\n")
        self.write(QUALITY.DEBTS, "open: Q1\n")
        argv = ["--root", str(self.root), "check", "--gates", "size", "--inputs", str(self.root)]
        with (
            contextlib.redirect_stdout(io.StringIO()) as out,
            contextlib.redirect_stderr(io.StringIO()),
        ):
            self.assertEqual(QUALITY.main(argv), 0)
        self.assertIn("report: size src/big.c:long_one:", out.getvalue())
        self.write(QUALITY.DEBTS, "open: Q1\nsize src/big.c:long_one Q1 split\n")
        with self.assertRaisesRegex(ValueError, "size is only reported"):
            QUALITY.load_debts(self.root)

    def test_planted_clone_is_counted_in_both_files(self):
        body = "".join(f"    if (a[{i}] > b) total += a[{i}] * {i};\n" for i in range(6))
        first = (
            "int sum(const int *a, int b)\n{\n    int total = 0;\n"
            + body
            + "    return total;\n}\n"
        )
        second = (
            first.replace("sum", "add")
            .replace("total", "acc")
            .replace("a[", "v[")
            .replace("*a", "*v")
        )
        hits = QUALITY.gate_clones(
            self.root, {"src/one.c": first, "src/two.c": second, "src/other.c": "int z;\n"}
        )
        self.assertEqual(hits["src/one.c"][0], 1)
        self.assertEqual(hits["src/two.c"][0], 1)
        self.assertNotIn("src/other.c", hits)

    def test_names_of_one_core_count_in_shared_code_only(self):
        text = (
            '// SGX535 /*\n#include "sgx545_spm.h"\n#include "sgx_spm.h"\n'
            'int a(void) { return sgx535_spm() + SGX_USE_SGX545; } /* sgx545 */ char b[] = "SGX535";\n'
            "int c(void) { return sgx535_2d_raster_fill(); }\n"
        )
        names = (
            "src/raster/x.c",
            "src/raster/sgx545/y.c",
            "src/compiler/sgx535_z.c",
            "kernel/engine/poulsback_gpu.c",
        )
        hits = QUALITY.gate_core_names(dict.fromkeys(names, text))
        self.assertEqual({name: count for name, (count, _) in hits.items()}, {"src/raster/x.c": 3})
        # a table without a name of a core needs no entry, which would hide the name that comes next
        tables = {name: (ROOT / name).read_text("utf-8") for name in QUALITY.CORE_TABLES}
        with patch.object(QUALITY, "CORE_TABLES", frozenset()):
            self.assertEqual(QUALITY.gate_core_names(tables).keys(), tables.keys())

    def test_clone_windows_compare_equal_after_a_hash_collision(self):
        class Operator(str):
            def __hash__(self):
                return 0

        tokenize = QUALITY.c_tokens

        def colliding_tokens(text):
            return [
                (Operator(value) if value in ("+", "-") else value, kind, line)
                for value, kind, line in tokenize(text)
            ]

        texts = {
            "src/one.c": "int a = 1 + 2;",
            "src/two.c": "int b = 3 + 4;",
            "src/other.c": "int c = 5 - 6;",
        }
        with patch.object(QUALITY, "c_tokens", side_effect=colliding_tokens):
            hits = QUALITY.gate_clones(self.root, texts, window=7)
        self.assertEqual(
            {relative: count for relative, (count, _) in hits.items()},
            {
                "src/one.c": 1,
                "src/two.c": 1,
            },
        )

    @staticmethod
    def words_table(qualifier="static const", odd="", count=80):
        """One long periodic initialiser; `odd` replaces the middle element."""
        items = [f"0x{index:04x}" for index in range(count)]
        if odd:
            items[count // 2] = odd
        return f"{qualifier} unsigned int words[] = {{\n    " + ",\n    ".join(items) + "\n};\n"

    def clones_of(self, text):
        """Clone hits of the same text in two files."""
        return QUALITY.gate_clones(self.root, {"src/one.c": text, "src/two.c": text})

    def test_const_literal_table_is_not_a_clone(self):
        qualifiers = (
            "static const",
            "const",
            "static const volatile",
            "static const unsigned *const",
        )
        for qualifier in qualifiers:
            with self.subTest(qualifier):
                self.assertEqual(self.clones_of(self.words_table(qualifier)), {})

    @staticmethod
    def enum_text(odd="", count=80, tag="names"):
        """One long enumerator list; `odd` replaces the middle value."""
        items = [f"    NAME_{index} = {index}" for index in range(count)]
        if odd:
            items[count // 2] = f"    NAME_ODD = {odd}"
        return f"enum {tag} {{\n" + ",\n".join(items) + "\n};\n"

    def test_enum_of_names_and_values_is_not_a_clone(self):
        bare = "enum {\n" + ",\n".join(f"    BARE_{index}" for index in range(80)) + "\n};\n"
        shifts = (
            "enum shifts {\n"
            + ",\n".join(f"    SH_{i} = (1u << {i % 32}) | BASE_{i}" for i in range(80))
            + "\n};\n"
        )
        for label, text in {
            "values": self.enum_text(),
            "bare": bare,
            "anonymous": self.enum_text(tag="")[:5] + self.enum_text()[11:],
            "expressions": shifts,
        }.items():
            with self.subTest(label):
                self.assertEqual(self.clones_of(text), {})

    def test_one_non_data_enumerator_makes_the_enum_code(self):
        odd = {
            "call": "MAKE_WORD(3)",
            "sizeof": "sizeof(int)",
            "conditional": "flag ? 2 : 3",
            "pointer cast": "(char *)16",
            "comparison": "A < B",
            "division": "SIZE / 4",
        }
        for label, value in odd.items():
            with self.subTest(label):
                self.assertEqual(
                    sorted(self.clones_of(self.enum_text(odd=value))), ["src/one.c", "src/two.c"]
                )

    def test_struct_fields_in_the_same_shape_are_still_clones(self):
        fields = (
            "struct names {\n" + "".join(f"    unsigned field_{i};\n" for i in range(80)) + "};\n"
        )
        self.assertEqual(sorted(self.clones_of(fields)), ["src/one.c", "src/two.c"])

    def test_same_tokens_as_code_or_mutable_data_are_clones(self):
        lines = "".join(f"    w[{i}] = {i};\n" for i in range(40))
        statements = "void fill(unsigned *w)\n{\n" + lines + "}\n"
        local = "void fill(void)\n{\n" + self.words_table("const") + "}\n"
        kept = {
            "not const": self.words_table("static"),
            "plain statements": statements,
            "block-scope const that is not static": local,
        }
        for label, text in kept.items():
            with self.subTest(label):
                hits = self.clones_of(text)
                self.assertEqual(sorted(hits), ["src/one.c", "src/two.c"])
        skipped = "void fill(void)\n{\n" + self.words_table("static const") + "}\n"
        self.assertEqual(self.clones_of(skipped), {})

    def test_one_non_data_element_makes_the_table_code(self):
        odd = {
            "call": "MAKE_WORD(3)",
            "macro row": "ROW(1, 2)",
            "sizeof": "sizeof(int)",
            "conditional": "flag ? 2 : 3",
            "pointer cast": "(char *)16",
            "compound literal": "(word_t){ 5 }",
            "statement expression": "({ 3; })",
            "comparison": "A < B",
            "division": "SIZE / 4",
        }
        for label, element in odd.items():
            with self.subTest(label):
                hits = self.clones_of(self.words_table(odd=element))
                self.assertEqual(sorted(hits), ["src/one.c", "src/two.c"])

    def test_named_constants_and_designators_are_data(self):
        rows = "".join(
            f"    [REG_{i}] = {{ .reg = BASE_{i} + 4, .value = MASK_{i} | (SHIFT_{i} << 2) }},\n"
            for i in range(12)
        )
        body = "{\n    unsigned reg;\n    unsigned value;\n}"
        plain = "static const struct " + body + " regs[] = {\n" + rows + "};\n"
        tagged = plain.replace("struct " + body, "struct pair " + body)
        for label, text in (("anonymous struct body", plain), ("tagged struct body", tagged)):
            with self.subTest(label):
                self.assertEqual(self.clones_of(text), {})
        for label, text in (
            ("not const", plain.replace("static const", "static")),
            ("a call among the elements", plain.replace("BASE_1 + 4", "base(1)")),
        ):
            with self.subTest(label):
                self.assertEqual(sorted(self.clones_of(text)), ["src/one.c", "src/two.c"])

    def test_const_in_parentheses_does_not_make_a_table_const(self):
        items = ",\n    ".join(f"0x{index:04x}" for index in range(80))
        declarations = {
            "parameter of an earlier declarator": "static int f(const char *), t[]",
            "sizeof operand of an earlier initialiser": "static int x = (int)sizeof(const char *), t[]",
            "cast in an earlier initialiser": "static int x = (const int)3, t[]",
        }
        for label, declaration in declarations.items():
            with self.subTest(label):
                text = f"{declaration} = {{\n    {items}\n}};\n"
                self.assertEqual(sorted(self.clones_of(text)), ["src/one.c", "src/two.c"])
        for label, declaration in {
            "const before the first declarator": "static const int x = 1, t[]",
            "const pointer": "static unsigned *const t[]",
        }.items():
            with self.subTest(label):
                self.assertEqual(self.clones_of(f"{declaration} = {{\n    {items}\n}};\n"), {})

    def test_code_next_to_a_table_is_counted_but_the_table_is_not(self):
        body = "".join(f"    if (a[{i}] > b) total += a[{i}] * {i};\n" for i in range(6))
        first = "int sum(const int *a, int b)\n{\n    int total = 0;\n" + body
        first += "    return total;\n}\n"
        second = first.replace("sum", "add").replace("total", "acc").replace("a[", "v[")
        second = second.replace("*a", "*v")
        for table, regions in ((self.words_table(), 1), (self.words_table("static"), 2)):
            # `int gap;` keeps the table's region apart from the function's
            texts = {
                "src/one.c": table + "int gap;\n" + first,
                "src/two.c": second + "int gap;\n" + table,
            }
            hits = QUALITY.gate_clones(self.root, texts)
            self.assertEqual((hits["src/one.c"][0], hits["src/two.c"][0]), (regions, regions))

    def test_windows_across_a_skipped_table_are_not_spliced(self):
        # two 27-token functions: joined they hold a 50-token window, apart they hold none
        first = "void f(void)\n{\n" + "".join(f"    x{i} = 1;\n" for i in range(5)) + "}\n"
        second = "void g(void)\n{\n" + "".join(f"    y{i}[0] = 1;\n" for i in range(3))
        second += "    z = 2;\n}\n"
        apart = first + self.words_table() + second
        hits = QUALITY.gate_clones(self.root, {"src/one.c": apart, "src/two.c": first + second})
        self.assertEqual(hits, {})
        joined = first + second
        hits = QUALITY.gate_clones(self.root, {"src/one.c": joined, "src/two.c": joined})
        self.assertEqual(sorted(hits), ["src/one.c", "src/two.c"])

    def test_planted_unused_tool_and_its_test(self):
        self.write("Makefile", "check:\n\tpython3 tools/used.py\n")
        self.write("AGENTS.md", "## Commands\n")
        self.write("tools/used.py", "import helper\n")
        self.write("tools/helper.py", "DATA = 'tests/vectors/set/one.bin'\n")
        self.write("tests/vectors/set/one.bin", "x")
        self.write("tools/unused.py", "print('nobody runs me')\n")
        self.write("tests/project/test_unused.py", "import alone\nLOAD = 'tools/unused.py'\n")
        self.write("tests/project/alone.py", "")
        self.write("tests/project/test_used.py", "import shared\nLOAD = 'tools/used.py'\n")
        self.write("tests/project/shared.py", "")
        self.write("tests/unit/test_dead_code.c", '#include "orphan.h"\n')
        self.write(
            "tests/corpus/shader.frag", "void main() {}\n"
        )  # a data directory a package recipe stages
        self.write("tests/unit/test_gen_x.c", '#include "live.c"\n')  # built by a meson foreach
        self.write(
            "src/gallium/mesa/poulsback/meson.build",
            "foreach v : ['x']\n  t = executable('t', 'test_gen_' + v + '.c')\nendforeach\n",
        )
        lists = QUALITY.BuildLists.__new__(QUALITY.BuildLists)
        lists.root, lists.components = (
            self.root,
            {"dead": (["src/orphan.c", "tests/unit/test_dead_code.c"], [])},
        )
        hits = QUALITY.gate_tools(
            self.root, lists, {"src/live.c"}, "cp -r driver/tests/corpus out\n"
        )
        self.assertEqual(
            set(hits),
            {
                "tools/unused.py",
                "tests/project/test_unused.py",
                "tests/project/alone.py",
                "tests/unit/test_dead_code.c",
            },
        )

    def test_planted_unbuilt_and_test_only_files(self):
        self.write("kernel/a.c", '#include "a.h"\n')
        self.write("kernel/a.h", "int a;\n")
        self.write("kernel/orphan.c", "int orphan;\n")
        self.write("src/tested.c", "int tested;\n")
        self.write("tests/test_t.c", '#include "tested.c"\n')
        lists = QUALITY.BuildLists.__new__(QUALITY.BuildLists)
        lists.root = self.root
        lists.product_seeds = {"module": ["kernel/a.c"]}
        lists.test_seeds = ["tests/test_t.c"]
        sources, test_only, _ = QUALITY.gate_sources(
            self.root, lists, QUALITY.product_files(self.root)
        )
        self.assertEqual(set(sources), {"kernel/orphan.c"})
        self.assertEqual(set(test_only), {"src/tested.c"})

    def test_a_header_that_a_mesa_patch_includes_is_built(self):
        self.write(
            "src/gallium/mesa/patches/driver.patch",
            '+      #include "poulsback/options.h"\n #include "poulsback/context.h"\n'
            '-#include "poulsback/gone.h"\n+#include "loader/mesa.h"\n',
        )
        self.assertEqual(
            QUALITY.included_by_mesa(self.root), ["src/gallium/mesa/poulsback/options.h"]
        )


class SizeLiterals(Tree):
    def setUp(self):
        super().setUp()
        self.write(
            "docs/re/register.md",
            "### HW-TEX-001 — defined fact\n\n**HW-TEX-002:** Another defined fact.\n\n"
            "| ID | Claim | Evidence | Details |\n| --- | --- | --- | --- |\n"
            '| <a id="hw-tex-003--row"></a>HW-TEX-003 | A table fact | T | See HW-TEX-004 |\n',
        )
        self.write(
            "docs/re/register-sgx545.md",
            '| <a id="hw-545-001"></a>HW-545-001 | A fact of the second page | T | Here |\n',
        )

    def hits(self, text, relative="src/a.c"):
        return QUALITY.gate_size_literals(self.root, {relative: text})

    def test_normal_reversed_and_parenthesized_members(self):
        hits = self.hits(
            "if (p->width0 == 64u) return 0;\n"
            "if (16 == frame.buffer_height0) return 0;\n"
            "if ((textures[i].height) == (0x10UL)) return 0;\n"
        )
        self.assertEqual(
            set(hits),
            {
                "src/a.c:global:p->width0==64u",
                "src/a.c:global:16==frame.buffer_height0",
                "src/a.c:global:(textures[i].height)==(0x10UL)",
            },
        )

    def test_a_mode_table_row_is_no_panel_policy(self):
        row = '{ DRM_MODE("1280x1024", DRM_MODE_TYPE_DRIVER, 87265, 1280, 1281, 1344) },\n'
        self.assertEqual(self.hits(row, "kernel/a.c"), {})
        self.assertEqual(
            set(self.hits(row + "x = 1280;\n", "kernel/a.c")), {"kernel/a.c:global:1280"}
        )

    def test_only_real_same_line_comment_citations_allow_the_comparison(self):
        hits = self.hits(
            "if (width == 64) return 0; /* HW-TEX-001 */\n"
            "if (64 == p->height0) return 0; // HW-TEX-002\n"
            "if (width == 32) return 0; /* HW-TEX-999 */\n"
            "/* HW-TEX-001 */\nif (width == 16) return 0;\n"
            'if (height == 8) log("HW-TEX-001");\n'
            '/* height == 4 */ const char *s = "width == 2";\n'
            "if (width == 128) return 0; /* HW-TEX-003 */\n"
            "if (width == 256) return 0; /* HW-TEX-004 */\n"
            "if (width == 512) return 0; /* HW-545-001 */\n"
        )
        # A table row defines only the ID in its first cell, not IDs named in other cells.
        self.assertEqual(
            set(hits),
            {
                "src/a.c:global:width==32",
                "src/a.c:global:width==16",
                "src/a.c:global:height==8",
                "src/a.c:global:width==256",
            },
        )

    def test_arithmetic_calls_and_dynamic_dimensions_are_not_literal_equalities(self):
        self.assertEqual(
            self.hits(
                "if (width + 1 == 64 || 64 == height - 1) return 0;\n"
                "if (width == 1 << shift || count + 4 == height) return 0;\n"
                "if (get(width) == 64 || width == expected_width) return 0;\n"
            ),
            {},
        )

    def test_macro_bodies_and_multiline_comparisons_keep_the_operator_line(self):
        hits = self.hits(
            "#define MATCH(width0) ((width0) == 64)\n"
            "if (image_height0\n == 32 /* HW-TEX-001 */) return 0;\n"
            "if (image_height0 /* HW-TEX-001 */\n == 16) return 0;\n"
        )
        self.assertEqual(len(hits), 2)
        self.assertEqual(
            {value[1].split(":", 1)[0] for value in hits.values()}, {"line 1", "line 5"}
        )

    def test_production_scope_keeps_test_shaped_product_code(self):
        text = "assert(box.width0 == 64);\n"
        self.assertTrue(self.hits(text, "src/raster/demo_packet.c"))
        self.assertEqual(self.hits(text, "src/gallium/mesa/poulsback/tests/test_frame.c"), {})
        self.assertTrue(self.hits(text, "kernel/display.c"))
        self.assertTrue(self.hits(text, "src/xorg/display.c"))

    def test_platform_panel_pitch_and_physical_initializers_are_detected(self):
        source = (
            "if (mode.hdisplay != 1366 || fb->pitches[0] != 5504) return -1;\n"
            "uint64_t aperture_start = 0xF0000000;\n"
            "#define PANEL_HEIGHT 768\n"
            "image.stride_bytes = 5120;\n"
        )
        for path in ("kernel/display/source.c", "src/xorg/display.c"):
            with self.subTest(path=path):
                hits = self.hits(source, path)
                self.assertEqual(len(hits), 4)
                self.assertTrue(
                    any("mode.hdisplay!=1366,fb->pitches[0]!=5504" in key for key in hits)
                )
                self.assertTrue(any("aperture_start=0xF0000000" in key for key in hits))
                self.assertTrue(any("#definePANEL_HEIGHT768" in key for key in hits))
                self.assertTrue(any("image.stride_bytes=5120" in key for key in hits))

    def test_gallium_is_a_platform_scope_above_its_structural_values(self):
        source = (
            "if (mode.hdisplay != 1366 || fb->pitches[0] != 5504) return -1;\n"
            "uint64_t aperture_start = 0xF0000000;\n"
            "#define PANEL_HEIGHT 768\n"
        )
        hits = self.hits(source, "src/gallium/mesa/poulsback/screen.c")
        self.assertEqual(len(hits), 3)
        structural = (
            "if (t->height0 != 1) return false;\n"
            "stride = 4;\n"
            "#define RECT_STRIDE 16\n"
            "if (mode.hdisplay == 0) return false;\n"
        )
        self.assertEqual(self.hits(structural, "src/gallium/mesa/poulsback/resource.c"), {})
        self.assertTrue(self.hits("if (t->height0 != 64) return false;\n", "src/gallium/a.c"))
        self.assertEqual(len(self.hits(structural, "kernel/display/source.c")), 3)

    def test_reference_panel_values_are_refused_in_any_platform_expression(self):
        source = (
            "static const int mode[2] = {1280, 800};\n"
            "if (fb->width > 1280u) return -1;\n"
            "show(1280, 5120);\n"
            "pitch = 5120; /* HW-TEX-001 */\n"
        )
        for path in ("kernel/display/source.c", "src/xorg/display.c", "src/gallium/a.c"):
            with self.subTest(path=path):
                hits = self.hits(source, path)
                self.assertEqual(len(hits), 3)
                self.assertTrue(any(key.endswith(":1280,5120") for key in hits))
        self.assertEqual(self.hits(source, "src/raster/encoder.c"), {})
        self.assertEqual(self.hits("/* a 1280x800 panel */\n", "kernel/display/source.c"), {})

    def test_mapping_literal_casts_and_inequalities_cannot_hide_platform_values(self):
        source = (
            "addr = ioremap((resource_size_t)0xC0000000, bytes);\n"
            "if ((uint32_t)5120 != scanout.pitch) return -1;\n"
            "uint64_t physical_base = ((u64)0xD0000000);\n"
        )
        self.assertEqual(len(self.hits(source, "kernel/display/source.c")), 3)

    def test_device_derived_values_and_private_gpu_va_are_separate_domains(self):
        source = (
            "#define POULSBACK_VM_TWOD_REQ_BASE 0xD0000000U\n"
            "#define REG_CORE_ID 0x0010U\n"
            "#define REGISTER_MASK 0xffff0000U\n"
            "#define PANEL_WIDTH 0\n"
            "#define PANEL_HEIGHT 2 * live_height\n"
            "physical_base = pci_resource_start(pdev, 2);\n"
            "fb->pitch = ALIGN(mode.hdisplay * 4, 64);\n"
            "if (fb->width != mode.hdisplay || fb->pitch != firmware.pitch) return -1;\n"
            "physical_base = 0; pitch = 0; addr = ioremap(0, bytes);\n"
        )
        self.assertEqual(self.hits(source, "kernel/display/source.c"), {})

    def test_platform_facts_still_need_real_operator_line_comments(self):
        source = (
            "pitch = 128; /* HW-TEX-001 */\n"
            "if (mode.hdisplay != 1024) return 1; /* HW-TEX-999 */\n"
            "/* HW-TEX-001 */\nphysical_base = 0xF0000000;\n"
            'const char *s = "HW-TEX-001"; panel_height = 600;\n'
        )
        hits = self.hits(source, "kernel/display/source.c")
        self.assertEqual(len(hits), 3)
        self.assertFalse(any("pitch=128" in key for key in hits))

    def test_platform_hit_blocks_admission_and_has_no_new_debt_escape(self):
        self.write("kernel/display.c", "int panel_height = 768;\n")
        found = QUALITY.collect(self.root, ["size-literals"], self.root, 1)
        self.assertIn("new hit", QUALITY.compare(["size-literals"], found, {}, set())[0])
        subject = next(iter(found["size-literals"]))
        self.write(
            QUALITY.DEBTS,
            f"open: PORT-01\nsize-literals {subject}=1 PORT-01 old panel assumption\n",
        )
        with self.assertRaises(ValueError):
            QUALITY.load_debts(self.root)

    def test_new_hit_fails_collect_and_cannot_be_hidden_in_debts(self):
        self.write("src/a.c", "int accepted = 1;\n")
        self.assertEqual(
            QUALITY.collect(self.root, ["size-literals"], self.root, 1), {"size-literals": {}}
        )
        self.write("src/a.c", "int accepted = image_width == 300;\n")
        hits = QUALITY.collect(self.root, ["size-literals"], self.root, 1)
        self.assertIn("new hit", QUALITY.compare(["size-literals"], hits, {}, set())[0])
        self.write(
            QUALITY.DEBTS,
            "open: Q1\nsize-literals src/a.c:global:image_width==300=1 Q1 grandfathered\n",
        )
        with self.assertRaisesRegex(ValueError, "size-literals permits no debt entry"):
            QUALITY.load_debts(self.root)

    def test_original_comparison_keys_survive_line_moves_but_not_added_checks(self):
        relative = "src/raster/sgx535/sgx535_frame_emit.c"
        text = "int construct_words(void) {\nif (width == 64u && height == 64u) return 1;\nreturn 0;\n}\n"
        hits = self.hits(text, relative)
        subject = relative + ":construct_words:width==64u,height==64u"
        self.assertEqual(hits[subject][0], 1)
        self.assertEqual(self.hits("\n\n" + text, relative)[subject][0], 1)
        self.write(
            QUALITY.DEBTS,
            f"open: Q1\nsize-literals {subject}=1 Q1 old internal profile, not silicon\n",
        )
        with self.assertRaisesRegex(ValueError, "size-literals permits no debt entry"):
            QUALITY.load_debts(self.root)


class DebtList(Tree):
    def debts(self, text):
        self.write(QUALITY.DEBTS, text)
        return QUALITY.load_debts(self.root)

    def test_entries_of_unjudged_gates_must_name_existing_paths(self):
        # A rebase that re-adds rows a deletion had removed must not pass.
        self.write("src/a.c", "DEFINE_SHOW_ATTRIBUTE(engine);\n")
        debts, _ = self.debts(
            "open: dead-code drop-gone\n"
            "dead src/a.c:engine_open dead-code a macro-made name stays\n"
            "coverage src/gone.c:generated_name drop-gone the file went\n"
            "static src/b.c:other dead-code judged by the static gate itself\n"
        )
        errors = QUALITY.stale_entries(self.root, debts, {"static"})
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("coverage src/gone.c:generated_name: src/gone.c no longer exists", errors[0])
        self.assertEqual(QUALITY.stale_entries(self.root, debts, {"static", "coverage"}), [])
        # reconcile (after a union merge) deletes what this refuses, never a computed gate's entry
        text, changes = QUALITY.reconcile_text(
            (self.root / QUALITY.DEBTS).read_text(),
            {"static": {"src/b.c:other": (1, "")}},
            {"static"},
            lambda name: (self.root / name).exists(),
        )
        self.assertNotIn("src/gone.c", text)
        self.assertIn("dead src/a.c:engine_open", text)
        self.assertIn("static src/b.c:other", text)
        self.assertEqual(changes["entries of gone paths deleted"], 1)

    def test_hits_and_entries_must_match(self):
        debts, closed = self.debts(
            "dead src/a.c:f dead-code reason\n"
            "dead src/a.c:gone Q1 fixed already\n"
            "clones src/b.c=3 shared-clones copies\n"
            "static src/c.c:g static-names should be static\n"
            "open: dead-code Q1 shared-clones\n"
            "closed: static-names\n"
        )
        hits = {
            "dead": {"src/a.c:f": (1, ""), "src/a.c:new": (1, "")},
            "clones": {"src/b.c": (2, "")},
            "static": {"src/c.c:g": (1, "")},
        }
        errors = "\n".join(QUALITY.compare(["dead", "clones", "static"], hits, debts, closed))
        self.assertIn("dead src/a.c:new: new hit", errors)
        self.assertIn("src/a.c:gone no longer hits", errors)
        self.assertIn("fell to 2", errors)
        self.assertIn("static-names, which is closed", errors)
        self.assertNotIn("src/a.c:f:", errors)

    def test_rising_count_fails(self):
        debts, closed = self.debts("open: Q1\nwarning src/a.c:-Wshadow=1 Q1 reason\n")
        errors = QUALITY.compare(
            ["warning"], {"warning": {"src/a.c:-Wshadow": (2, "")}}, debts, closed
        )
        self.assertTrue(any("2 hits, the list allows 1" in e for e in errors))

    def test_ratchet_lets_a_move_or_rename_through_and_refuses_a_new_debt(self):
        import argparse

        def commit_list(text):
            self.write(QUALITY.DEBTS, text)
            subprocess.run(["git", "-C", str(self.root), "add", QUALITY.DEBTS], check=True)
            subprocess.run(["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base"],
                           check=True)  # fmt: skip

        def ratchet(text):
            # the base (HEAD's list) is not judged on its open: line; the staged list is
            self.write(QUALITY.DEBTS, "open: dead-code fail-paths Q1 board-coverage\n" + text)
            args = argparse.Namespace(root=self.root, base="HEAD", repo=None)
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                return QUALITY.ratchet(args), errors.getvalue()

        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        commit_list("coverage src/a.c:fail_at fail-paths r\ncoverage src/a.c:other fail-paths r\n")
        moved = "coverage src/b.c:poulsback_context_fail_at fail-paths r\ncoverage src/b.c:other fail-paths r\n"
        self.assertEqual(ratchet(moved)[0], 0)
        planted = "coverage src/a.c:fail_at fail-paths r\ncoverage src/a.c:other fail-paths r\ncoverage src/c.c:brand_new fail-paths r\n"
        code, errors = ratchet(planted)
        self.assertEqual(code, 1)
        self.assertIn("new entry for fail-paths", errors)
        doubled = "coverage src/b.c:fail_at fail-paths r\ncoverage src/c.c:fail_at fail-paths r\ncoverage src/a.c:other fail-paths r\n"
        self.assertEqual(ratchet(doubled)[0], 1)  # one removed entry continues at most one new one
        code, errors = ratchet("coverage src/b.c:fail_at board-coverage r\n")
        self.assertEqual(code, 1)  # every label shrinks: another label continues nothing
        self.assertIn("new entry for board-coverage", errors)
        # A union merge leaves duplicates in the base: counted once, at the higher count.
        commit_list(
            "clones src/x.c=3 Q1 r\nclones src/x.c=5 Q1 r\ndead src/y.c:f dead-code r\ndead src/y.c:f dead-code r\n"
        )
        self.assertEqual(ratchet("clones src/x.c=5 Q1 r\ndead src/y.c:f dead-code r\n")[0], 0)
        self.assertEqual(ratchet("clones src/x.c=6 Q1 r\ndead src/y.c:f dead-code r\n")[0], 1)

    def test_only_a_same_text_clones_entry_may_be_added_or_raised(self):
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        labels = "open: shared-clones SAME-TEXT\n"
        kept = "clones src/b.c=1 shared-clones r\n"
        self.write(QUALITY.DEBTS, labels + "clones src/a.c=1 SAME-TEXT r\n" + kept)
        subprocess.run(["git", "-C", str(self.root), "add", QUALITY.DEBTS], check=True)
        subprocess.run(["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base"],
                       check=True)  # fmt: skip

        def ratchet(text):
            self.write(QUALITY.DEBTS, labels + text)
            with contextlib.redirect_stderr(io.StringIO()):
                return QUALITY.main(["--root", str(self.root), "ratchet"])

        self.assertEqual(
            ratchet("clones src/a.c=2 SAME-TEXT one copy per register bank\n" + kept), 0
        )
        self.assertEqual(
            ratchet(
                "clones src/a.c=1 SAME-TEXT r\nclones src/c.c=1 SAME-TEXT other units\n" + kept
            ),
            0,
        )
        # Any other clone still fails: a raised or new entry, the label on another gate.
        self.assertEqual(
            ratchet("clones src/a.c=1 SAME-TEXT r\nclones src/b.c=2 shared-clones r\n"), 1
        )
        self.assertEqual(
            ratchet("clones src/a.c=1 SAME-TEXT r\n" + kept + "clones src/c.c=1 shared-clones r\n"),
            1,
        )
        self.assertEqual(
            ratchet("clones src/a.c=1 SAME-TEXT r\n" + kept + "dead src/c.c:f SAME-TEXT r\n"), 1
        )
        with self.assertRaisesRegex(ValueError, "SAME-TEXT never closes"):
            self.debts("open: shared-clones\nclosed: SAME-TEXT\nclones src/a.c=1 SAME-TEXT r\n")
        debts, closed = self.debts(labels + "clones src/a.c=1 SAME-TEXT r\n")
        found = {"clones": {"src/a.c": (1, ""), "src/c.c": (1, "")}}
        self.assertIn(
            "clones src/c.c: new hit", "\n".join(QUALITY.compare(["clones"], found, debts, closed))
        )

    def test_an_existing_clones_entry_cannot_be_relabelled_same_text(self):
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        labels = "open: shared-clones plan-step SAME-TEXT\n"
        base = "clones src/a.c=1 SAME-TEXT r\nclones src/b.c=2 shared-clones r\nclones src/p.c=1 plan-step r\n"
        self.write(QUALITY.DEBTS, labels + base)
        subprocess.run(["git", "-C", str(self.root), "add", QUALITY.DEBTS], check=True)
        subprocess.run(["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base"],
                       check=True)  # fmt: skip

        def ratchet(old, new):
            self.write(QUALITY.DEBTS, labels + base.replace(old, new))
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                return QUALITY.main(["--root", str(self.root), "ratchet"]), errors.getvalue()

        for old, new in (("src/b.c=2 shared-clones", "src/b.c=2 SAME-TEXT"), ("src/b.c=2 shared-clones", "src/b.c=5 SAME-TEXT"),
                         ("src/p.c=1 plan-step", "src/p.c=1 SAME-TEXT")):  # fmt: skip
            with self.subTest(new=new):
                code, errors = ratchet(old, new)
                self.assertEqual(code, 1)
                self.assertIn("an existing entry cannot be relabelled SAME-TEXT", errors)
        self.assertEqual(ratchet("src/a.c=1", "src/a.c=4")[0], 0)  # already SAME-TEXT in HEAD
        self.write(
            "tools/quality.py", "# a changed gate tool\n"
        )  # the gate-tool exception does not cover it
        self.assertEqual(ratchet("src/b.c=2 shared-clones", "src/b.c=2 SAME-TEXT")[0], 1)
        # With a changed gate tool, a rise in a file the commit leaves alone is a new hit of old
        # code; a rise in a file the commit changes is not.
        self.assertEqual(ratchet("src/b.c=2 shared-clones", "src/b.c=3 shared-clones")[0], 0)
        self.write("src/b.c", "int b;\n")
        code, errors = ratchet("src/b.c=2 shared-clones", "src/b.c=3 shared-clones")
        self.assertEqual(code, 1)
        self.assertIn("rose from 2 to 3", errors)

    def test_ratchet_file_moves_require_the_tokens_of_a_removed_source(self):
        import argparse

        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        original = self.write("src/old.c", "int original_source;\n")
        finding = "src/old.c=3 shared-clones original finding\n"
        self.write(QUALITY.DEBTS, f"clones {finding}core-names {finding}")
        subprocess.run(["git", "-C", str(self.root), "add", "."], check=True)
        subprocess.run(
            [
                "git",
                "-C",
                str(self.root),
                "-c",
                "user.name=t",
                "-c",
                "user.email=t@t",
                "commit",
                "-qm",
                "original clone finding",
            ],
            check=True,
        )
        moved = self.root / "src/shared/renamed.c"
        moved.parent.mkdir()
        original.rename(moved)

        def ratchet(count=3, label="shared-clones", reason="original finding", gate="clones"):
            self.write(
                QUALITY.DEBTS,
                f"open: shared-clones static-names\n{gate} src/shared/renamed.c={count} {label} {reason}\n",
            )
            with contextlib.redirect_stderr(io.StringIO()):
                return QUALITY.ratchet(argparse.Namespace(root=self.root, base="HEAD", repo=None))

        self.assertEqual(ratchet(), 0)
        self.assertEqual(ratchet(count=4), 1)
        self.assertEqual(ratchet(gate="core-names"), 0)
        self.assertEqual(ratchet(count=4, gate="core-names"), 1)
        self.assertEqual(ratchet(label="static-names"), 1)
        self.assertEqual(ratchet(reason="different finding"), 1)
        original.write_bytes(moved.read_bytes())
        self.assertEqual(ratchet(), 1)  # A copy while the old source remains is new.
        original.unlink()
        moved.write_text("int different_source(void);\n")
        self.assertEqual(ratchet(), 1)  # Same basename/count is insufficient.
        moved.write_text('#include "new.h"\n/* moved */\nint new_name;\n')
        self.assertEqual(ratchet(), 0)  # New names make no clone.
        moved.write_text("int original_source;\n")
        self.assertEqual(ratchet(), 0)

    def test_ratchet_a_merged_clones_file_may_not_raise_the_sum_of_the_files_it_replaces(self):
        import argparse

        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        self.write("src/a.c", "int a;\n")
        self.write("src/b.c", "int b;\n")
        self.write("src/k.c", "int k;\n")
        self.write(
            QUALITY.DEBTS,
            "clones src/a.c=24 shared-clones r\nclones src/b.c=16 shared-clones r\nclones src/k.c=5 static-names r\n",
        )
        subprocess.run(["git", "-C", str(self.root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base"],
                       check=True)  # fmt: skip
        (self.root / "src/a.c").unlink()
        (self.root / "src/b.c").unlink()
        self.write("src/m.c", "int merged_and_rewritten;\n")

        def ratchet(text):
            self.write(
                QUALITY.DEBTS,
                "open: shared-clones static-names SAME-TEXT\nclones src/k.c=5 static-names r\n"
                + text,
            )
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                return QUALITY.ratchet(
                    argparse.Namespace(root=self.root, base="HEAD", repo=None)
                ), errors.getvalue()

        self.assertEqual(
            ratchet("clones src/m.c=39 shared-clones merged\n")[0], 0
        )  # a real deduplication
        self.assertEqual(ratchet("clones src/m.c=40 shared-clones merged\n")[0], 0)  # a pure merge
        code, errors = ratchet("clones src/m.c=41 shared-clones merged\n")
        self.assertEqual(code, 1)
        self.assertIn("new entry for shared-clones", errors)
        self.assertEqual(
            ratchet(
                "clones src/m.c=30 shared-clones merged\nclones src/n.c=10 shared-clones split\n"
            )[0],
            1,
        )  # consumed once
        self.assertEqual(
            ratchet("clones src/m.c=6 static-names merged\n")[0], 1
        )  # k.c still exists: nothing of static-names is gone
        self.assertEqual(
            ratchet("clones src/m.c=1 SAME-TEXT merged\n")[0], 0
        )  # the waiver is not taken away
        self.write(
            "src/b.c", "int b;\n"
        )  # b.c stays: one file replaced by one needs a byte-identical move
        self.assertEqual(
            ratchet("clones src/m.c=24 shared-clones merged\nclones src/b.c=16 shared-clones r\n")[
                0
            ],
            1,
        )

    def test_reconcile_deletes_lowers_and_merges_only(self):
        merged = (
            "# header\nopen: dead-code Q1 board-coverage\nclosed: old-label\n"
            "dead src/a.c:gone dead-code fixed by the series\n"
            "dead src/a.c:kept dead-code still there\n"
            "clones src/b.c=5 Q1 tip's count\n"
            "clones src/b.c=3 Q1 series' count\n"
            "warning src/c.c:-Wshadow=1 Q1 rises: reconcile must not raise it\n"
            "coverage src/d.c:f board-coverage a\n"
            "coverage src/d.c:f board-coverage a\n"
        )
        hits = {
            "dead": {"src/a.c:kept": (1, ""), "src/a.c:new": (1, "")},
            "clones": {"src/b.c": (4, "")},
            "warning": {"src/c.c:-Wshadow": (2, "")},
        }
        text, changes = QUALITY.reconcile_text(merged, hits, {"dead", "clones", "warning"})
        self.assertEqual(
            text,
            "# header\nopen: dead-code Q1 board-coverage\nclosed: old-label\ndead src/a.c:kept dead-code still there\n"
            "clones src/b.c=4 Q1 tip's count\n"
            "warning src/c.c:-Wshadow=1 Q1 rises: reconcile must not raise it\ncoverage src/d.c:f board-coverage a\n",
        )
        self.assertEqual(
            changes, {"duplicates merged": 2, "stale entries deleted": 1, "counts lowered": 1}
        )
        self.assertNotIn("src/a.c:new", text)  # a new hit is never added; check still fails on it
        self.assertEqual(
            QUALITY.reconcile_text(text, hits, {"dead", "clones", "warning"}), (text, {})
        )

    def test_an_ending_must_be_declared_open_or_closed(self):
        self.assertEqual(
            len(self.debts("open: plan-step\nclosed: Q1\ndead a plan-step r\ndead b Q1 r\n")[0]), 2
        )
        with self.assertRaisesRegex(
            ValueError, r"quality-debts.txt:2: plan-other is on neither open: nor closed:"
        ):
            self.debts("open: plan-step\ndead src/a.c:f plan-other a step nobody declared\n")
        with self.assertRaisesRegex(ValueError, "on both open: and closed: plan-step"):
            self.debts("open: plan-step\nclosed: plan-step\ndead src/a.c:f plan-step r\n")
        self.write(QUALITY.DEBTS, "dead src/a.c:f plan-other r\n")  # a merged base is not judged
        self.assertEqual(len(QUALITY.load_debts(self.root, merged=True)[0]), 1)

    def test_malformed_entries_are_refused(self):
        for text, message in (
            ("dead src/a.c:f\n", "expected GATE SUBJECT ENDS REASON"),
            ("nosuch src/a.c Q1 r\n", "unknown gate nosuch"),
            ("dead src/a.c:f SAME-TEXT r\n", "SAME-TEXT waives clones only"),
            ("clones src/a.c Q1 r\n", "clones needs SUBJECT=COUNT"),
            ("clones src/a.c=0 Q1 r\n", "clones needs SUBJECT=COUNT"),
            ("dead src/a.c:f !bad r\n", "ENDS must be an `open:` label: !bad"),
            ("dead x Q1 r\ndead x Q1 r\n", "duplicate entry dead x"),
        ):
            with self.subTest(text=text), self.assertRaisesRegex(ValueError, message):
                self.debts("open: Q1 SAME-TEXT\n" + text)


class Stale(Tree):
    def test_planted_stale_comment_and_path(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_check_project", ROOT / "tools/check-project.py"
        )
        project = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(project)
        self.write(
            "src/raster/a.c",
            """\
            /* poulsback_real() calls poulsback_gone() after old_helper(), SGX545_GONE and sgx_gone. */
            int poulsback_real(void) { return 0; }
            const char *poulsback_named = "POULSBACK_TRACE";
            """,
        )
        self.write(
            "docs/x.md",
            "`poulsback_real` and `POULSBACK_TRACE`; see `src/raster/missing.c` and `src/raster/a.c`.\n",
        )
        hits = project.stale_names(self.root)
        self.assertEqual(
            set(hits),
            {
                "src/raster/a.c:poulsback_gone",
                "src/raster/a.c:old_helper",
                "src/raster/a.c:SGX545_GONE",
                "src/raster/a.c:sgx_gone",
                "docs/x.md:src/raster/missing.c",
            },
        )


class Coverage(Tree):
    def test_planted_unexecuted_function(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_coverage", ROOT / "tools/coverage.py"
        )
        coverage = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(coverage)
        live = [("src/a.c", "tested"), ("src/a.c", "planted"), ("kernel/k.c", "next")]
        hits = coverage.debts(live, {("src/a.c", "tested")}, {})
        self.assertEqual(set(hits), {"src/a.c:planted", "kernel/k.c:next"})
        self.assertEqual(hits["src/a.c:planted"][1], coverage.UNEXECUTED)

    def test_staged_mesa_sources_are_the_repository_s(self):
        coverage = QUALITY.load_tool(ROOT, "coverage.py")
        mesa_py = QUALITY.load_tool(ROOT, "../packaging/tools/mesa.py")
        self.assertEqual(coverage.OVERLAY, mesa_py.OVERLAY + "/")
        copied = []
        with tempfile.TemporaryDirectory() as scratch:
            target = Path(scratch) / mesa_py.OVERLAY
            mesa_py.overlay(ROOT, target, lambda a, b: copied.append((a, b)))
        shared = {Path(name).name for name in mesa_py.FIXTURE_SOURCES}
        for origin, staged in copied:
            if Path(staged).name not in shared:
                self.assertEqual(
                    coverage.overlaid("../" + str(staged)),
                    Path(origin).relative_to(ROOT).as_posix(),
                )
        self.assertIsNone(coverage.overlaid("../mesa-source/src/util/ralloc.c"))

    def test_named_exclusions_are_not_hits_until_they_go_stale(self):
        spec = importlib.util.spec_from_file_location(
            "poulsback_coverage", ROOT / "tools/coverage.py"
        )
        coverage = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(coverage)
        live = [("kernel/t.h", "glue"), ("kernel/t.h", "dead"), ("kernel/t.h", "run")]
        exclusions = {"kernel/t.h:glue": "r", "kernel/t.h:run": "r", "kernel/t.h:gone": "r"}
        hits = coverage.debts(live, {("kernel/t.h", "run")}, exclusions)
        self.assertEqual(set(hits), {"kernel/t.h:dead", "kernel/t.h:run", "kernel/t.h:gone"})
        self.assertEqual(hits["kernel/t.h:dead"][1], coverage.UNEXECUTED)
        self.assertIn("no longer needed", hits["kernel/t.h:run"][1])
        self.assertIn("stale coverage exclusion", hits["kernel/t.h:gone"][1])
        hits = coverage.debts(live, {("kernel/t.h", "glue")}, exclusions)  # a suite runs it
        self.assertIn("no longer needed", hits["kernel/t.h:glue"][1])
        listed = {
            ("coverage", "kernel/t.h:glue"): None,
            ("coverage", "kernel/t.h:dead"): None,
            ("clones", "kernel/t.h:run"): None,
        }
        self.assertEqual(len(coverage.excluded_debts(listed, exclusions)), 1)
        self.assertIn("kernel/t.h:glue", coverage.excluded_debts(listed, exclusions)[0])
        names = [
            n for files in coverage.EXCLUDED.values() for n in " ".join(files.values()).split()
        ]
        self.assertEqual(len(coverage.COVERAGE_EXCLUSIONS), len(names))  # one reason each
        # Every exclusion is named here again, so that none joins the table unseen.
        expected = {
            "kernel/compat/poulsback_compat.h": """
                bus_get_dev_root poulsback_i2c_class_ddc poulsback_plane_blend_modes
                poulsback_set_pages poulsback_shrinker shrinker_free vm_flags_set""",
            "kernel/debug/poulsback_metrics.c": "metrics_open poulsback_engine_hang_open",
            "kernel/debug/poulsback_debug.c": "__SCT__tp_func_poulsback_cached_lifecycle",
            "kernel/debug/poulsback_trace.h": "trace_poulsback_cached_lifecycle",
            "kernel/display/poulsback_hdmi.c": "hdmi_connector_destroy hdmi_ddc_functionality",
            "kernel/display/poulsback_overlay.c": "ovl_debugfs_open",
            "kernel/gma500/framebuffer.c": "psb_fbdev_clear",
            "kernel/gma500/psb_device.c": "psb_chip_sgx_power",
            "kernel/gma500/psb_drv.c": "psb_master_drop psb_master_set psb_postclose",
            "kernel/integration/poulsback_engine_power.c": """
                psb_msvdx_power psb_sgx_has_island psb_sgx_island""",
            "kernel/integration/poulsback_sleep.c": """
                gma_pm_notifier_register gma_pm_notifier_unregister""",
            "kernel/video/poulsback_video.c": "video_fence_driver",
        }
        self.assertEqual(
            set(coverage.COVERAGE_EXCLUSIONS),
            {f"{path}:{name}" for path, names in expected.items() for name in names.split()},
        )
        self.assertIs(coverage.debts.__defaults__[0], coverage.COVERAGE_EXCLUSIONS)


class VendorStrings(Tree):
    """vendor-strings: the vendor driver's name in a product string literal (kernel/, src/,
    include/) is a hit, at any case and across adjacent literals;
    comments, comment markers inside strings, #include names, tests and docs are not."""

    def hits(self):
        return QUALITY.collect(self.root, ["vendor-strings"], self.root, 1)["vendor-strings"]

    def test_literals_are_hits_and_comments_tests_and_docs_are_not(self):
        self.write(
            "src/a.c",
            """\
            const char *a = "a \\"quoted\\" "  /* EMGD */
                            "Em" "gd's layout";
            // the EMGD layout
            /* EMGD's
               layout */
            const char *b = "a // b"; // EMGD
            const char *c = "/* "; char q = '"'; /* emgd */ const char *d = " */";
            #include "emgd.h"
            const char *e = "a // b eMgD";
            """,
        )
        self.write("include/uapi/x.h", '#define NAME "EMGD"\n')
        self.write("src/test_a.c", 'const char *t = "EMGD";\n')
        self.write("tests/a.c", 'const char *t = "EMGD";\n')
        self.write("docs/a.md", '"EMGD"\n')
        self.assertEqual(
            sorted(self.hits()),
            ["include/uapi/x.h:1", "src/a.c:1-2", "src/a.c:9"],
        )

    def test_a_hit_fails_and_cannot_be_hidden_in_debts(self):
        self.write("src/a.c", 'const char *a = "a layout";\n')
        self.assertEqual(self.hits(), {})
        self.write("src/a.c", 'const char *a = "EMGD\'s layout";\n')
        hits = {"vendor-strings": self.hits()}
        self.assertIn("new hit", QUALITY.compare(["vendor-strings"], hits, {}, set())[0])
        self.write(QUALITY.DEBTS, "open: Q1\nvendor-strings src/a.c:1 Q1 grandfathered\n")
        with self.assertRaisesRegex(ValueError, "vendor-strings permits no debt entry"):
            QUALITY.load_debts(self.root)


class Keep(Tree):
    """--keep never deletes: a synthetic failing build with an existing directory, the
    checkout or a path in it as --keep is refused before it builds, and a fresh
    directory receives the outputs."""

    def setUp(self):
        super().setUp()
        outside = tempfile.TemporaryDirectory(prefix="poulsback-quality-keep-")
        self.addCleanup(outside.cleanup)
        self.outside = Path(outside.name)
        for name in ("source_inputs", "build_product", "host_objects"):
            self.addCleanup(setattr, QUALITY, name, getattr(QUALITY, name))
        QUALITY.source_inputs = lambda *args: {}

        def failed_build(*args, **kwargs):
            raise RuntimeError("synthetic compile failure")

        QUALITY.build_product = failed_build
        QUALITY.host_objects = lambda *args: ([], "")

    def build_gates(self, keep):
        return QUALITY.build_gates(self.root, None, self.root, 1, keep, self.root / "scratch")

    def test_an_existing_directory_is_refused_and_kept(self):
        keep = self.outside / "existing"
        keep.mkdir()
        (keep / "sentinel.txt").write_text("not the tool's\n")
        with self.assertRaisesRegex(ValueError, "new directory"):
            self.build_gates(keep)
        self.assertEqual((keep / "sentinel.txt").read_text(), "not the tool's\n")

    def test_the_checkout_and_a_path_in_it_are_refused(self):
        self.write("src/kept.c", "int kept;\n")
        with self.assertRaisesRegex(ValueError, "new directory"):
            self.build_gates(self.root)
        with self.assertRaisesRegex(ValueError, "outside the source"):
            self.build_gates(self.root / "kept-outputs")
        self.assertTrue((self.root / "src/kept.c").is_file())
        self.assertFalse((self.root / "kept-outputs").exists())

    def test_a_fresh_directory_receives_the_outputs(self):
        keep = self.outside / "fresh"
        with self.assertRaisesRegex(RuntimeError, "synthetic"):
            self.build_gates(keep)
        self.assertTrue(keep.is_dir())
        self.assertEqual(sorted(p.name for p in self.outside.iterdir()), ["fresh"])


class ModuleGate(Tree):
    """The module gate's prepared Linux tree is built once per digest of its inputs (archive,
    config inputs and resolver, release, toolchain), and each series' newest is kept; --kernel
    belongs to check."""

    def setUp(self):
        super().setUp()
        self.config = self.write("k/config/i686.config", "CONFIG_X86_32=y\n")
        self.base = self.write("k/config/base.config", "CONFIG_X86_32=y\n")
        self.common = self.write("k/config/common.fragment", "")
        self.fragment = self.write("k/config/i686.fragment", "")
        self.resolver = self.write("tools/kernel_config.py", "")
        self.gcc, self.commands, self.resolve_error = "1" * 64, [], None
        lock = {
            "version": "6.1.193",
            "config": "config/i686.config",
            "config_base": "config/base.config",
            "config_common": "config/common.fragment",
            "config_fragment": "config/i686.fragment",
            "archive": {"sha256": "a" * 64},
        }

        def extract(archive, destination):
            destination.mkdir()

        self.builder = types.SimpleNamespace(
            build_targets=types.SimpleNamespace(ARCHITECTURES=("i686", "x86_64")),
            kernel_source=types.SimpleNamespace(
                CONFIG_INPUTS=("config", "config_base", "config_common", "config_fragment"),
                all_series=lambda: ["6.1", "6.6"],
                series_directory=lambda series: self.root / "k",
                load_lock=lambda directory, arch: lock,
                verified_archive=lambda inputs, output, directory: (inputs / "linux.tar.xz", None),
                extract_archive=extract,
                patch_linux=lambda linux, directory, lock, log: self.commands.append("patch"),
                checked_input=lambda inputs, item: None,
            ),
            collect_toolchain=lambda output, env, report: {"tools": {"gcc": {"sha256": self.gcc}}},
            identity=lambda path: {"sha256": QUALITY.hashlib.sha256(path.read_bytes()).hexdigest()},
        )

        def resolve(linux, directory, release, env, log, *, arch, compare):
            self.assertEqual((directory, release), (self.root / "k", "6.1.193-poulsback"))
            self.assertFalse(compare)
            self.assertEqual(arch, self.arch)
            if self.resolve_error:
                raise ValueError(self.resolve_error)
            self.commands.append("resolve")

        self.kernel_config = types.SimpleNamespace(
            __file__=str(self.resolver), resolve=resolve, MAKE=("make",)
        )

        def logged(argv, log, **kwargs):
            self.commands.append(argv[-1])

        self.addCleanup(setattr, QUALITY, "logged", QUALITY.logged)
        QUALITY.logged = logged

    def prepared(self, series="6.1", arch="i686"):
        self.arch, cache = arch, self.root / "cache"
        tree, _ = QUALITY.prepared_linux(
            self.builder, self.kernel_config, self.root, cache, 2, {}, series, arch
        )
        return tree

    def test_the_tree_is_reused_until_an_input_changes(self):
        first = self.prepared()
        self.assertEqual(self.commands, ["patch", "resolve", "modules_prepare"])
        self.assertEqual(self.prepared(), first)
        self.assertEqual(self.commands.count("modules_prepare"), 1)
        trees = [first]
        for path in (self.config, self.base, self.common, self.fragment, self.resolver):
            path.write_text(path.read_text() + "# changed\n")
            trees.append(self.prepared())
        self.gcc = "2" * 64
        trees.append(self.prepared())
        self.assertEqual(self.commands.count("modules_prepare"), 7)
        self.assertEqual(len(set(trees)), 7)
        kept = [p.name for p in (self.root / "cache").iterdir() if p.name.startswith("linux-")]
        self.assertEqual(kept, [trees[-1].name])

    def test_each_series_and_architecture_keeps_its_own_tree(self):
        (self.root / "cache").mkdir()
        (self.root / "cache/linux-prepared-5.10-0").mkdir()
        cells = (("6.1", "i686"), ("6.6", "i686"), ("6.1", "x86_64"))
        trees = [self.prepared(*cell) for cell in (*cells, *cells)]
        self.assertEqual(self.commands.count("modules_prepare"), 3)
        self.assertEqual(trees[:3], trees[3:])
        kept = sorted(p for p in (self.root / "cache").iterdir() if p.is_dir())
        self.assertEqual(kept, sorted(trees[:3]))

    def test_a_failed_resolution_leaves_no_tree(self):
        self.resolve_error = "The configured Linux tree is not 6.1.193-poulsback"
        with self.assertRaisesRegex(ValueError, "not 6.1.193-poulsback"):
            self.prepared()
        self.assertEqual(
            [p.name for p in (self.root / "cache").iterdir()], [".linux-prepared.lock"]
        )

    def test_kernel_selection_belongs_to_check(self):
        class Selected(Exception):
            pass

        def collect(*args):
            raise Selected(args[-1])

        self.addCleanup(setattr, QUALITY, "collect", QUALITY.collect)
        QUALITY.collect = collect
        for option, kernel in (("yes", "module"), ("full", "full"), ("no", None)):
            with self.subTest(option=option), self.assertRaises(Selected) as raised:
                QUALITY.main(["--root", str(ROOT), "check", "--kernel", option])
            self.assertEqual(raised.exception.args[0], kernel)
        with self.assertRaises(Selected) as raised:
            QUALITY.main(["--root", str(ROOT), "reach"])
        self.assertEqual(raised.exception.args[0], "module")
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            QUALITY.main(["--root", str(ROOT), "reach", "--kernel", "no"])


class Tokens(unittest.TestCase):
    def test_functions_skip_initializers_strings_and_comments(self):
        text = textwrap.dedent(
            """\
            static const int table[] = { 1, 2 };
            /* int fake(void) { } */
            static int real(int x)
            {
                const char *s = "}{";
                if (x) { return 1; }
                return 0;
            }
            #define MACRO(x) { x }
            struct s { int a; };
            """
        )
        self.assertEqual(QUALITY.functions(QUALITY.c_tokens(text)), [("real", 3, 8)])


class PrefixMap(unittest.TestCase):
    def test_a_repeated_prefix_names_the_same_file(self):
        for file in ("driver/src/a.c", "driver/driver/src/a.c", "driver/driver/driver/src/a.c"):
            self.assertEqual(QUALITY.mapped_once(file), "driver/src/a.c")
        self.assertEqual(QUALITY.mapped_once("/usr/include/stdio.h"), "/usr/include/stdio.h")


class DdxLoad(unittest.TestCase):
    UNDEFINED = textwrap.dedent(
        """\
                 U drmIoctl
                 U memcpy@GLIBC_2.0
                 U xf86DrvMsg
                 w poulsback_metrics_refused
                 w __gmon_start__
        """
    )
    EXPORTED, SDK = {"drmIoctl", "memcpy", "free"}, {"xf86DrvMsg", "fbBlt"}

    def unloadable(self, undefined, *needed):
        return QUALITY.ddx_unloadable(undefined, needed, self.EXPORTED, self.SDK)

    def test_libc_libdrm_and_x_server_symbols_load(self):
        self.assertEqual(self.unloadable(self.UNDEFINED, "libdrm.so.2", "libc.so.6"), [])

    def test_planted_mesa_util_symbol_and_library_do_not(self):
        # A strong reference into the Mesa driver's layers links, and fails at dlopen.
        planted = self.UNDEFINED + " U u_default_buffer_subdata\n U poulsback_metrics_region\n"
        self.assertEqual(
            self.unloadable(planted, "libc.so.6"),
            ["poulsback_metrics_region", "u_default_buffer_subdata"],
        )
        self.assertEqual(
            self.unloadable(self.UNDEFINED, "libc.so.6", "libgallium-26.2.4.so"),
            ["needs libgallium-26.2.4.so"],
        )

    def test_a_failing_tool_is_a_ddx_failure_with_its_stderr(self):
        self.assertEqual(QUALITY.ddx_tool(["sh", "-c", "echo defined"]), "defined\n")
        with self.assertRaisesRegex(RuntimeError, r"^ddx: load check: sh failed \(3\)\nno symbols"):
            QUALITY.ddx_tool(["sh", "-c", "echo no symbols >&2; exit 3"])


class OverlaySync(unittest.TestCase):
    def test_a_reused_tree_keeps_unchanged_files_and_loses_removed_ones(self):
        with tempfile.TemporaryDirectory() as directory:
            source, target = Path(directory) / "source", Path(directory) / "target"
            (source / "tests").mkdir(parents=True)
            (source / "kept.c").write_text("same\n")
            (source / "tests/changed.c").write_text("new\n")
            (target / "tests").mkdir(parents=True)
            (target / "gone").mkdir()
            (target / "kept.c").write_text("same\n")
            (target / "tests/changed.c").write_text("old\n")
            (target / "tests/removed.h").write_text("stale\n")
            (target / "gone/old.c").write_text("stale\n")
            kept = (target / "kept.c").stat().st_mtime_ns - 10**9
            os.utime(target / "kept.c", ns=(kept, kept))

            def overlay(destination, copy):
                for path in sorted(source.rglob("*.c")):
                    copy(path, destination / path.relative_to(source))

            QUALITY.overlay_sync(overlay, target)
            self.assertEqual(
                sorted(p.relative_to(target).as_posix() for p in target.rglob("*")),
                ["kept.c", "tests", "tests/changed.c"],
            )
            self.assertEqual((target / "tests/changed.c").read_text(), "new\n")
            self.assertEqual((target / "kept.c").stat().st_mtime_ns, kept)


if __name__ == "__main__":
    unittest.main()
