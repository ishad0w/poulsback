#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// More than the usual 1023 entries of the vertex compiler: 150 rounds written out, each with a
// product, a sum and a compare of two variables, whose uniforms are mostly fetched from the draw's
// copy of constant buffer 0. The program links to about 3800 of a page's 4096 instructions.
uniform vec4 table[150];
attribute vec4 position;
varying vec4 color;
varying vec4 count;
#define ONE(n) sum = sum.yzwx * 0.5 + table[n] * position; above.x += float(sum.x < position.y);
#define TEN(n) ONE(n) ONE(n + 1) ONE(n + 2) ONE(n + 3) ONE(n + 4) \
               ONE(n + 5) ONE(n + 6) ONE(n + 7) ONE(n + 8) ONE(n + 9)
void main()
{
    vec4 sum = position, above = vec4(0.0);
    TEN(0) TEN(10) TEN(20) TEN(30) TEN(40) TEN(50) TEN(60) TEN(70)
    TEN(80) TEN(90) TEN(100) TEN(110) TEN(120) TEN(130) TEN(140)
    gl_Position = position;
    color = sum;
    count = above;
}
