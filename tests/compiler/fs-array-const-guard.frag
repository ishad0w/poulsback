#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A constant table that decides an if around a loop, in a loop under a guard only some pixels pass.
// Per-pixel flow takes no fetch, so the table stays out of constant memory.
// instructions-at-most 537
const float table[40] = float[40](
    0.00, 0.58, 0.16, 0.73, 0.31, 0.89, 0.47, 0.05, 0.62, 0.20,
    0.78, 0.36, 0.94, 0.52, 0.09, 0.67, 0.25, 0.83, 0.41, 0.98,
    0.56, 0.14, 0.72, 0.30, 0.88, 0.45, 0.03, 0.61, 0.19, 0.77,
    0.34, 0.92, 0.50, 0.08, 0.66, 0.23, 0.81, 0.39, 0.97, 0.55);
uniform int count, inner, k;
varying vec4 v;
void main()
{
    vec4 sum = vec4(0.0);
    if (v.x > 0.0) {
        for (int i = 0; i < 1000; i++) {
            if (i >= count)
                break;
            if (table[k] > 0.5) {
                for (int j = 0; j < 1000; j++) {
                    if (j >= inner)
                        break;
                    sum = sum * 0.5 + v * table[j];
                }
            }
            sum = sum * 0.9 + v;
        }
    }
    gl_FragColor = sum;
}
