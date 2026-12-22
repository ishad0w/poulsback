#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A vec4[4] with one write at an index a uniform gives: the if-else trees take it, scratch is
// never tried, and its words are what they were before scratch.
uniform float one;
uniform int index;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 array[4];
    array[2] = vec4(0.125, 0.0, 0.0, 0.0) * one;
    array[0] = vec4(0.0, 0.125, 0.0, 0.0) * one;
    array[3] = vec4(0.0, 0.0, 0.125, 0.0) * one;
    array[1] = vec4(0.0, 0.125, 0.125, 0.0) * one;
    array[index] = vec4(0.5, 0.5, 0.5, 0.0);
    gl_Position = position;
    color = array[0] + array[1] + array[2] + array[3];
}
