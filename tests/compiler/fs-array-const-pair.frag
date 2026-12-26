#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A constant table of two scalars at a uniform index: a compare and a select, not a read from
// constant memory.
// instructions-at-most 10
// waits-at-most 0
const float table[2] = float[2](0.25, 0.75);
uniform int k;
varying vec4 v;
void main()
{
    gl_FragColor = v * table[k];
}
