#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Eight vectors computed before a loop and read after it, the loop's end and its term from two
// uniform arrays at the counter: near the 48 temporaries a link ordinarily takes.
// vertex-instructions-at-most 252
uniform vec4 light_kind[8];
uniform vec4 light_color[8];
attribute vec4 position;
attribute vec4 normal;
varying vec4 color;
void main()
{
    vec4 a = position * normal.x, b = position * normal.y, c = position * normal.z;
    vec4 d = a * b.x, e = b * c.y, f = c * a.z;
    vec4 g = d * e.x, h = e * f.y;
    vec4 sum = position;
    for (int i = 0; i < 8; i++) {
        if (light_kind[i].x > 1.6)
            break;
        sum += light_color[i] * sum.wzyx * 0.5;
    }
    gl_Position = ((((a * sum.x + b) * sum.y + c) * sum.z + d) * sum.w + e) * 0.5;
    color = ((f * sum.x + g) * sum.y + h) * sum.z + (a + b * c + d * e) * sum;
}
