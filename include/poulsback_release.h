/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_RELEASE_H
#define POULSBACK_RELEASE_H

/* The release string, <version>+<build> (docs/development/building.md#release-string). This
 * is the one checked-in version, X.Y.Z; tools/poulsback_release.py reads it from this line. */
#define POULSBACK_VERSION "0.1.0"
/* Every build outside packaging is "local"; only the package build defines its release id. */
#ifndef POULSBACK_BUILD
#define POULSBACK_BUILD "local"
#endif
#define POULSBACK_RELEASE POULSBACK_VERSION "+" POULSBACK_BUILD

#endif
