#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Vertex texture reads: an explicit LOD (the attribute's w) and none (LOD 0), each of a
// 2D sampler; only the components used are read.
uniform sampler2D displacement;
attribute vec4 position;
attribute vec2 coord;
varying vec4 color;
void main()
{
    vec4 lod = texture2DLod(displacement, coord, position.w);
    vec4 base = texture2D(displacement, coord.yx);
    gl_Position = vec4(position.xyz, 1.0);
    color = vec4(lod.r, lod.a, base.g, 1.0);
}
