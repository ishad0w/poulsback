#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A 3x3 kernel in a nest of two loops: the nest unrolls whole, and each weight folds with the
// factor beside it.
// instructions-at-most 111
const float kernel[9] =
    float[9](0.0625, 0.125, 0.0625, 0.125, 0.25, 0.125, 0.0625, 0.125, 0.0625);
uniform sampler2D image;
uniform vec2 pixel;
varying vec2 at;
void main()
{
    vec4 sum = vec4(0.0);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            sum += texture2D(image, at + vec2(float(x), float(y)) * pixel) *
                   kernel[(y + 1) * 3 + x + 1] * 0.5;
    gl_FragColor = sum;
}
