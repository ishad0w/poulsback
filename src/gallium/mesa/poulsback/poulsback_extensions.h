// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_EXTENSIONS_H
#define POULSBACK_EXTENSIONS_H
#include <stdbool.h>
struct pipe_screen_config;

/* Reads the driconf files into config's option cache and puts the driver's own overrides ahead of
 * the user's: the GL extensions without conformance evidence (gl-extensions.json) in
 * mesa_extension_override, there too GL_ARB_texture_float for the programs that would render into
 * float textures, and the GLX ones in glx_extension_override. Without a cache it does nothing.
 * On -ENOMEM the screen is not created. */
int poulsback_extensions_configure(const struct pipe_screen_config *config);
/* Whether this process runs one of the COUNT PROGRAMS: file names without what follows a dot, so
 * that ioquake3 is ioquake3.x86, too. */
bool poulsback_program_among(const char *const *programs, unsigned count);
#endif
