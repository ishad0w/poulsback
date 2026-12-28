#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// 200 different literals, more than SA registers: the least read lie in the draw's copy. The loop's
// step and limit stay registers, so that its rounds are known.
uniform float bound;
attribute vec4 position;
varying vec4 color;
#define ONE(n) sum = sum.yzwx * (float(n) + 0.375) / 64.0 + vec4(0.1, 0.2, 0.3, 0.4) + float(n);
#define TEN(n) ONE(n) ONE(n + 1) ONE(n + 2) ONE(n + 3) ONE(n + 4) \
               ONE(n + 5) ONE(n + 6) ONE(n + 7) ONE(n + 8) ONE(n + 9)
void main()
{
    vec4 sum = position;
    TEN(0) TEN(10) TEN(20) TEN(30)
    for (float k = 0.0; k < min(bound, 21.5); k += 2.5)
        sum = sum.yzwx * 0.625 + 0.875;
    gl_Position = position;
    color = sum;
}
