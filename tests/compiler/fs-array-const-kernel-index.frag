#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The kernel of fs-array-const-kernel-zero.frag with one more read of its table at a uniform index:
// the table is in constant memory, and the reads whose indices fold are literals all the same.
// instructions-at-most 85
// waits-at-most 7
const float kernel[9] = float[9](-1.0, 0.0, 1.0, -2.0, 0.0, 2.0, -1.0, 0.0, 1.0);
uniform sampler2D image;
uniform vec2 pixel;
uniform int k;
varying vec2 at;
void main()
{
    vec4 sum = vec4(0.0);
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 3; x++)
            sum += texture2D(image, at + vec2(float(x), float(y)) * pixel) * kernel[y * 3 + x];
    gl_FragColor = sum * kernel[k];
}
