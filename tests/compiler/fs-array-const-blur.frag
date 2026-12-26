#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A blur of five taps whose weights are a constant table: the loop unrolls, every index folds, and
// the weights are literals, not reads from constant memory.
// instructions-at-most 73
const float weight[5] = float[5](0.227, 0.194, 0.121, 0.054, 0.016);
uniform sampler2D image;
uniform vec2 pixel;
varying vec2 at;
void main()
{
    vec4 sum = vec4(0.0);
    for (int i = 0; i < 5; i++)
        sum += texture2D(image, at + pixel * float(i)) * weight[i] * 0.5;
    gl_FragColor = sum;
}
