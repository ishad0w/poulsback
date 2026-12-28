// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A discard behind a uniform loop inside a per-pixel guard: a second phase behind such a guard is
// not measured, so the guard becomes the loop's first exit. instructions-at-most 31
uniform int n;
varying vec4 v;
void main()
{
    float s = v.x;
    if (v.y > 0.3)
        for (int i = 0; i < n; i++)
            s = fract(s * 1.7 + v.z);
    if (s > 0.9)
        discard;
    gl_FragColor = vec4(s);
}
