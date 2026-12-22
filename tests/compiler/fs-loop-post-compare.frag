// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Compares and selects after a loop with a per-pixel exit (per-pixel flow):
// the harness's mixed rounds give vn = 0, 1, 2, 3 per pixel, so the pixels
// leave at different rounds and the compares after the loop disagree.
varying float vn;
varying vec4 col;
void main()
{
    float a = 0.0;
    for (int i = 0; i < 1000; i++) {
        if (a >= vn * 0.5)
            break;
        a += 0.25;
    }
    float s = step(0.6, a);
    vec3 c = a < 0.3 ? col.rgb : col.bgr;
    float e = a == 0.5 ? 1.0 : 0.25;
    gl_FragColor = vec4(col.rgb * s + c * 0.5, e);
}
