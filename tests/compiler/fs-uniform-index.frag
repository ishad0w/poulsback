// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A vec4 table of 16, a float table of 40 and a table of mat2 read at an index of the constant
// buffer: each a FETCH of the draw's copy at the index clamped to its table, and the 121
// dwords not a power of two. The tables' dwords are not SA words.
uniform vec4 table[16];
uniform float weights[40];
uniform mat2 basis[4];
uniform int k;
varying vec4 v;
void main()
{
    gl_FragColor = table[k + 9] * v + vec4(weights[k * 7]) + vec4(basis[k] * v.xy, 0.0, 0.0);
}
