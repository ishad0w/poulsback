# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The one release string of the module and userspace drivers
(docs/development/building.md#release-string).

`<version>+<build>`: the version is POULSBACK_VERSION in include/poulsback_release.h, the one
checked-in version; the build is `local` for every build outside packaging, so the string changes
only when that line does. Only the package build (packaging/build.py) passes its release id. Prints
the string; `--release-id ID` gives the packaged one.
"""

import argparse
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
HEADER = Path("include/poulsback_release.h")
LOCAL = "local"
VERSION = re.compile(
    r'^#define POULSBACK_VERSION "((?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2})"$', re.M
)
# packaging/tools/render-packages.py versions(): YYYYMMDD-<commit7>-<seconds of the day>.
RELEASE_ID = re.compile(r"[0-9]{8}-[0-9a-f]{7}-[0-9]{5}")


def version(root=ROOT):
    """The checked-in version, X.Y.Z."""
    found = VERSION.findall((root / HEADER).read_text())
    if len(found) != 1:
        raise ValueError(f"{HEADER} must define one X.Y.Z POULSBACK_VERSION")
    return found[0]


def build(release_id=None):
    """The build part: `local`, or the package build's release id."""
    if release_id is None:
        return LOCAL
    if not RELEASE_ID.fullmatch(release_id):
        raise ValueError("Invalid release id: " + release_id)
    return release_id


def release(release_id=None, root=ROOT):
    """`<version>+local`, or `<version>+<release_id>` for the package build."""
    return f"{version(root)}+{build(release_id)}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release-id", help="the package build's release id")
    args = parser.parse_args()
    try:
        print(release(args.release_id))
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
