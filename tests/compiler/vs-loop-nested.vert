#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A loop in a loop whose sum the code behind both reads: the sum is read from its registers in
// place, and no round copies it.
// vertex-instructions-at-most 166
uniform int count;
uniform vec4 factor[8];
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 sum = position, scale = position;
    for (int i = 0; i < count; i++) {
        scale = scale.wxyz * 0.5;
        for (int j = 0; j < count; j++) {
            sum = sum.yzwx * (scale * factor[0]) + 0.25;
            sum = sum.yzwx * (scale * factor[1]) + 0.25;
            sum = sum.yzwx * (scale * factor[2]) + 0.25;
            sum = sum.yzwx * (scale * factor[3]) + 0.25;
            sum = sum.yzwx * (scale * factor[4]) + 0.25;
            sum = sum.yzwx * (scale * factor[5]) + 0.25;
            sum = sum.yzwx * (scale * factor[6]) + 0.25;
            sum = sum.yzwx * (scale * factor[7]) + 0.25;
        }
    }
    gl_Position = position;
    color = sum;
}
