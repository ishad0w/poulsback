# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# The minimum CPU check (docs/development/building.md#build-targets-and-compatibility): install and
# upgrade refuse a CPU without MOVBE and SSSE3 before any file is unpacked. The preinst of
# every Debian package that ships our machine code runs it, the kernel image's included; the
# Void, Alpine and Gentoo kernel packages run it before they unpack. On Alpine it only warns: apk
# reports the failure and installs the package.
cpuinfo=/proc/cpuinfo
if [ "$1" = install ] || [ "$1" = upgrade ]; then
    if [ ! -r "$cpuinfo" ]; then
        echo "poulsback: cannot read $cpuinfo to check this CPU for MOVBE and SSSE3;" \
            "install on the target system (or in a chroot with /proc mounted)" >&2
        exit 1
    fi
    flags=$(sed -n 's/^flags[[:space:]]*:[[:space:]]*//p' "$cpuinfo" | head -n 1)
    for flag in movbe ssse3; do
        case " $flags " in
        *" $flag "*) ;;
        *)
            echo "poulsback: this CPU lacks $flag in $cpuinfo; Poulsback needs an Intel Atom" \
                "(Bonnell or later: MOVBE and SSSE3), as on GMA 500 and GMA 600 boards" >&2
            exit 1
            ;;
        esac
    done
fi
