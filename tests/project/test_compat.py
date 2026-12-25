# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# ruff: noqa: E402

"""Helpers of kernel/compat/poulsback_compat.h as the kernel series compile them."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from kernel_fixture import item

COMPAT = ROOT / "kernel/compat/poulsback_compat.h"


def run(harness, functions, version, cases):
    """What HARNESS over the header's FUNCTIONS, compiled for the kernel VERSION, prints for each
    case's arguments."""
    major, minor, patch = version
    text = COMPAT.read_text()
    source = harness % "\n".join(
        item(text, r"static inline [\w \*\n]+\b" + name + r"\(", COMPAT.name) for name in functions
    )
    with tempfile.TemporaryDirectory() as directory:
        binary = f"{directory}/compat"
        subprocess.run(
            ["cc", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", binary]
            + [f"-DLINUX_VERSION_CODE={(major << 16) + (minor << 8) + patch}"]
            + [f"-I{ROOT / 'tests/kernel/compat-mocks'}"],
            input=source,
            text=True,
            check=True,
        )
        return [
            tuple(map(int, subprocess.check_output([binary, *arguments]).split()))
            for arguments in cases
        ]


# FAIL: the page whose call fails, counted from 1. Prints the calls, the pages they took, each
# call's first where the last one ended, and what poulsback_set_pages returned.
SET_PAGES = """
#include <linux/version.h>
#include <stdio.h>
#include <stdlib.h>
struct page;
static struct page *pages[64];
static int calls, taken, fail;
static int set(struct page **from, int count)
{
    if (from != pages + taken)
        abort();
    calls++;
    taken += count;
    return fail && taken >= fail ? -12 : 0;
}
%s
int main(int argc, char **argv)
{
    int ret;

    fail = argc > 2 ? atoi(argv[2]) : 0;
    ret = poulsback_set_pages(pages, atoi(argv[1]), set);
    printf("%%d %%d %%d", calls, taken, ret);
    return 0;
}
"""


# FAIL: 0 none, 1 the allocation, 2 the registration (6.12's cannot). Prints whether there is a
# shrinker, how many are allocated and how many are registered, then the last two once it is freed.
SHRINKER = """
#include <linux/version.h>
#include <stdio.h>
#include <stdlib.h>
#define GFP_KERNEL 0
#define DEFAULT_SEEKS 2
struct shrink_control;
struct shrinker {
    unsigned long (*count_objects)(struct shrinker *s, struct shrink_control *sc);
    unsigned long (*scan_objects)(struct shrinker *s, struct shrink_control *sc);
    int seeks;
};
static int fail, allocated, registered;
static unsigned long count(struct shrinker *s, struct shrink_control *sc)
{
    return !s + !sc;
}
static unsigned long scan(struct shrinker *s, struct shrink_control *sc)
{
    return !s - !sc;
}
static void *allocate(size_t size)
{
    allocated += fail != 1;
    return fail == 1 ? NULL : calloc(1, size);
}
static void publish(struct shrinker *s)
{
    if (s->count_objects != count || s->scan_objects != scan || s->seeks != DEFAULT_SEEKS)
        abort();
    registered++;
}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#define shrinker_alloc(flags, format, name) ((void)(name), allocate(sizeof(struct shrinker)))
#define shrinker_register publish
#else
#define kzalloc(size, gfp) allocate(size)
static void kfree(struct shrinker *s)
{
    if (registered)
        abort();
    allocated--;
    free(s);
}
static int register_shrinker(struct shrinker *s, const char *format, const char *name)
{
    (void)format, (void)name;
    if (fail == 2)
        return -12;
    publish(s);
    return 0;
}
static void unregister_shrinker(struct shrinker *s)
{
    (void)s;
    registered--;
}
#endif
%s
int main(int argc, char **argv)
{
    struct shrinker *s;

    fail = argc > 1 ? atoi(argv[1]) : 0;
    s = poulsback_shrinker("name", count, scan);
    printf("%%d %%d %%d", s != NULL, allocated, registered);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
    shrinker_free(s);
    printf(" %%d %%d", allocated, registered);
#endif
    return 0;
}
"""


class SetPages(unittest.TestCase):
    def results(self, *version):
        """(calls, pages taken, result) for 1, 2, 33 and 34 pages, and for 33 whose fifth fails."""
        cases = (["1"], ["2"], ["33"], ["34"], ["33", "5"])
        return run(SET_PAGES, ["poulsback_set_pages"], version, cases)

    def test_one_page_a_call_where_the_flush_takes_the_pages_as_contiguous(self):
        self.assertEqual(
            self.results(6, 18, 0), [(1, 1, 0), (2, 2, 0), (33, 33, 0), (1, 34, 0), (5, 5, -12)]
        )

    def test_one_call_elsewhere(self):
        for version in ((6, 12, 0), (7, 3, 0)):
            with self.subTest(version=version):
                self.assertEqual(
                    self.results(*version),
                    [(1, 1, 0), (1, 2, 0), (1, 33, 0), (1, 34, 0), (1, 33, -12)],
                )


class Shrinker(unittest.TestCase):
    def test_a_failure_leaves_nothing_and_the_free_ends_it(self):
        self.assertEqual(
            run(
                SHRINKER, ["poulsback_shrinker", "shrinker_free"], (6, 6, 0), (["0"], ["1"], ["2"])
            ),
            [(1, 1, 1, 0, 0), (0, 0, 0, 0, 0), (0, 0, 0, 0, 0)],
        )

    def test_the_kernels_own_allocation(self):
        self.assertEqual(
            run(SHRINKER, ["poulsback_shrinker"], (6, 12, 0), (["0"], ["1"])),
            [(1, 1, 1), (0, 0, 0)],
        )


if __name__ == "__main__":
    unittest.main()
