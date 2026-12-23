#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A branch on a constant table and on a uniform array, both at the loop's counter, beside a larger
// uniform array no branch reads.
// vertex-instructions-at-most 205
uniform vec4 light_kind[6];
uniform vec4 color_table[40];
attribute vec4 position;
varying vec4 color;
void main()
{
    float least[6];
    least[0] = 1.0;
    least[1] = 0.5;
    least[2] = 0.75;
    least[3] = 0.25;
    least[4] = -0.5;
    least[5] = -1.0;
    vec4 sum = vec4(0.1);
    for (int i = 0; i < 6; i++) {
        if (least[i] < light_kind[i].y)
            break;
        sum += color_table[i * 5] * position.x + sin(sum.wzyx);
    }
    gl_Position = position;
    color = sum;
}
