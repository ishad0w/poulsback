#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// vs-matrix-write-dynamic.vert on a vec4[4]: the program its mat4 temporary must compile to.
// vertex-instructions-at-most 214
uniform int count, i0, i1, i2, i3;
attribute vec4 position, coords;
varying vec4 color;
void main()
{
    vec4 tmp[4];
    for (int i = 0; i < (count > 4 ? count : 4); i++)
        tmp[i] = vec4(coords.x + float(i), coords.y * float(i + 1), coords.z - float(i), coords.w);
    gl_Position = position;
    color = vec4(tmp[i0][i1], tmp[i1][i0], tmp[i2][i3], tmp[i3][i2]);
}
