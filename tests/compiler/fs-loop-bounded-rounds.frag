// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 20 rounds at most that is dearer than its unrolled form by more than half: it unrolls.
// Counted for 16 rounds, as a loop without a static bound is, it would not be.
// instructions-at-least 300
varying vec2 v;
float next(float a)
{
    a = sqrt(abs(a) + v.y);
    return a * a + v.x;
}
void main()
{
    float a = v.x;
    for (int i = 0; i < 20; i++) {
        if (float(i) > v.x * 20.0)
            break;
        a = next(next(next(next(next(next(next(a)))))));
    }
    gl_FragColor = vec4(a);
}
