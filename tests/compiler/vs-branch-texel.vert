#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A loop that a texel ends: the program branches for each instance.
uniform sampler2D map;
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 sum = position;
    for (int k = 0; k < count; k++) {
        vec4 texel = texture2DLod(map, sum.xy, 0.0);
        if (texel.x > 0.6)
            break;
        sum = sum.yzwx + texel;
    }
    gl_Position = position;
    color = sum;
}
