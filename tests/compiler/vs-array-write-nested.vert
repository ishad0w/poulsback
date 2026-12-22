#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A vec4[11] added to in two nested loops at i * 3 + j, then the sum of its entries: the trees
// take 654 instructions against the limit of 384, so the array goes to the instance's scratch
// area (an index past the array reaches its last entry).
uniform float one;
uniform int outer, inner;
uniform vec4 red;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 array[11];
    array[0] = vec4(0.125, 0.0, 0.0, 0.0) * one;
    array[1] = vec4(0.0, 0.125, 0.0, 0.0) * one;
    array[2] = vec4(0.0, 0.0, 0.125, 0.0) * one;
    array[3] = vec4(0.0, 0.125, 0.0, 0.0) * one;
    array[4] = vec4(0.0, 0.0, 0.125, 0.0) * one;
    array[5] = vec4(0.0, 0.0, 0.125, 0.0) * one;
    array[6] = vec4(0.125, 0.0, 0.0, 0.0) * one;
    array[7] = vec4(0.0, 0.125, 0.0, 0.0) * one;
    array[8] = vec4(0.0, 0.125, 0.125, 0.0) * one;
    array[9] = vec4(0.125, 0.125, 0.0, 0.0) * one;
    array[10] = vec4(0.125, 0.0, 0.125, 0.0) * one;
    for (int i = 0; i < outer; i++)
        for (int j = 0; j < inner; j++)
            array[i * 3 + j] += red * float(j + 1);
    gl_Position = position;
    color = array[0] + array[1] + array[2] + array[3] + array[4] + array[5] + array[6] + array[7] +
            array[8] + array[9] + array[10];
}
