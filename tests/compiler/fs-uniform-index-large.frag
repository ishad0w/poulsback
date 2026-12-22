// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A table of 28 vec4 read at two indexes, one beyond the table: the clamp to the nearest
// element, and the other uniforms' dwords still SA words.
uniform vec4 table[28];
uniform vec4 tint;
uniform int k;
uniform int j;
varying vec4 v;
void main()
{
    gl_FragColor = tint * (table[k * 5 + j] + table[27 - k]) * v;
}
