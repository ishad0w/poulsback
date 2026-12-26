#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A uniform array of two scalars at a uniform index: a compare and a select between two registers,
// not a read from the draw's copy.
// instructions-at-most 10
// waits-at-most 0
uniform int k;
uniform float table[2];
varying vec4 v;
void main()
{
    gl_FragColor = v * table[k];
}
