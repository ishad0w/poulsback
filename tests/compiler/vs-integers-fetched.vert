#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Integers and Booleans the vertex program reads from the draw's copy of constant buffer 0 and
// converts itself: indexed arrays with more dwords than SA registers, and direct reads past them.
uniform int table[130];
uniform bvec4 flags[35];
uniform ivec4 all[31];
attribute vec4 position;
varying vec4 color;
void main()
{
    ivec4 sum = ivec4(table[int(abs(position.x) * 80.0)]);
    for (int k = 0; k < 31; k++)
        sum = sum.yzwx + all[k];
    bvec4 flag = flags[int(abs(position.y) * 20.0)];
    gl_Position = position;
    color = vec4(sum) + vec4(flag);
}
