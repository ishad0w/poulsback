#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A loop with 40 breaks.
uniform vec4 bounds[8];
uniform int count;
attribute vec4 position;
varying vec4 color;
#define ONE(k) sum = sum.yzwx * 0.75 + sum; \
               if (sum.x > bounds[(k) / 4][(k) - (k) / 4 * 4]) { which = float(k); break; }
#define TEN(k) ONE(k) ONE(k + 1) ONE(k + 2) ONE(k + 3) ONE(k + 4) \
               ONE(k + 5) ONE(k + 6) ONE(k + 7) ONE(k + 8) ONE(k + 9)
void main()
{
    vec4 sum = position;
    float which = -1.0;
    for (int k = 0; k < count; k++) {
        TEN(0) TEN(10) TEN(20) ONE(0) ONE(1) ONE(2) ONE(3) ONE(4) ONE(5) ONE(6) ONE(7) ONE(8) ONE(9)
    }
    gl_Position = position;
    color = sum + which;
}
