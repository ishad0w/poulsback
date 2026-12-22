#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run inside the build container against the exact packaged headers.
set -eu
test "$#" -eq 3
package=$1
release=$2
output=$3
mkdir "$output"
if test -d "$package"; then
    headers=$package
else
    dpkg-deb --extract "$package" "$output/headers"
    headers=$output/headers/usr/src/linux-headers-$release
fi
test -s "$headers/Module.symvers"
cat > "$output/Makefile" <<'KBUILD'
obj-m := pb_header_probe.o
KBUILD
cat > "$output/pb_header_probe.c" <<'C'
#include <linux/init.h>
#include <linux/module.h>

static int __init probe_start(void)
{
	return 0;
}
static void __exit probe_stop(void)
{
}

module_init(probe_start);
module_exit(probe_stop);
MODULE_LICENSE("GPL");
C
make -C "$headers" M="$output" ARCH=x86 modules
strings "$output/pb_header_probe.ko" | grep -F "vermagic=$release "
