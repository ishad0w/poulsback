#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An array of 520 vec4 (2080 components) read at an index a uniform bounds: the backend reads
// it from the draw's copy of constant buffer 0, one LOAD4 a round, whatever its size.
uniform vec4 table[520];
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 sum = vec4(0.0);
    for (int i = 0; i < count; i++)
        sum += table[i];
    gl_Position = position;
    color = sum;
}
