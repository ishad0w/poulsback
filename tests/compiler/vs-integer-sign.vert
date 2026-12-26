#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Mesa makes isign of an integer clamped to -1..1. vertex-instructions-at-most 27
uniform mat4 mvp;
attribute vec4 a;
varying float v;

void main()
{
    v = float(clamp(int(a.x), -1, 1));
    gl_Position = mvp * vec4(a.xyz, 1.0);
}
