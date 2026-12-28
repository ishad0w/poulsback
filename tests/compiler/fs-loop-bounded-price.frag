// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (24) whose selects are shorter than its rounds: it unrolls.
// instructions-at-least 60 instructions-at-most 160
varying vec2 v;
void main()
{
    float a = v.x + gl_FragCoord.x * 0.01;
    for (int i = 0; i < 24; i++) {
        if (float(i) > v.x * 24.0)
            break;
        a = a * a + v.y;
    }
    gl_FragColor = vec4(a);
}
