// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 120 rounds whose counters, unrolled, are more literals than the registers hold. Those
// past the registers are made where they are read, and a pixel runs little more than half of what
// the loop costs it: it unrolls.
// instructions-at-least 1000
varying vec4 v;
void main()
{
    float s = 0.0;
    for (int i = 0; i < 120; i++)
        s = s * 0.99 + sin(float(i) * v.x) * v.w;
    gl_FragColor = vec4(s * 0.01);
}
