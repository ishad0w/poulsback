#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Vertex texture reads of a cube map: an explicit LOD (the attribute's w) and none (LOD 0),
// each of a samplerCube; only the components used are read.
uniform samplerCube environment;
attribute vec4 position;
attribute vec3 direction;
varying vec4 color;
void main()
{
    vec4 lod = textureCubeLod(environment, direction, position.w);
    vec4 base = textureCube(environment, direction.zyx);
    gl_Position = vec4(position.xyz, 1.0);
    color = vec4(lod.r, lod.a, base.g, 1.0);
}
