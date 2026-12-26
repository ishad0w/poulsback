#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A 3x3 kernel in a nest of two loops, a third of its weights zero: the nest unrolls whole and
// every index folds, so the reads of zero weight go too, six samples being left of nine.
// instructions-at-most 73
// waits-at-most 6
const float kernel[9] = float[9](-1.0, 0.0, 1.0, -2.0, 0.0, 2.0, -1.0, 0.0, 1.0);
uniform sampler2D image;
uniform vec2 pixel;
varying vec2 at;
void main()
{
    vec4 sum = vec4(0.0);
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 3; x++)
            sum += texture2D(image, at + vec2(float(x), float(y)) * pixel) * kernel[y * 3 + x];
    gl_FragColor = sum;
}
