#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A mat4 temporary set one column at a time in a loop a uniform bounds, of at least four rounds as
// GLSL leaves an unwritten column undefined, then four of its elements read at indices the uniforms
// give. To the vertex adapter its columns are the entries of a vec4[4]: the if-else trees hold the
// IR, but link only by the last step, as 360 instructions, so the matrix goes to the instance's
// scratch area and the program is vs-matrix-write-array.vert's word for word.
// vertex-instructions-at-most 214
uniform int count, i0, i1, i2, i3;
attribute vec4 position, coords;
varying vec4 color;
void main()
{
    mat4 tmp;
    for (int i = 0; i < (count > 4 ? count : 4); i++)
        tmp[i] = vec4(coords.x + float(i), coords.y * float(i + 1), coords.z - float(i), coords.w);
    gl_Position = position;
    color = vec4(tmp[i0][i1], tmp[i1][i0], tmp[i2][i3], tmp[i3][i2]);
}
