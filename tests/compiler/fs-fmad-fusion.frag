#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A 4x4 matrix times a varying plus an offset: each product only feeds a sum, so each is one
// FMAD with it (fs_nir.c, Mesa's late fusion).
// instructions-at-most 16
varying vec4 v;
uniform mat4 m;
uniform vec4 c;

void main()
{
    gl_FragColor = m * v + c;
}
