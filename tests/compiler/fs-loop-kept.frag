// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 30 rounds that do not fit in the instructions unrolled: it stays a loop. A round shrinks
// the differences of the one before.
// instructions-at-most 140
varying vec4 v;
varying vec4 w;
void main()
{
    vec4 s = v;
    for (int i = 0; i < 30; i++) {
        s = sin(s * 0.25 + w * float(i));
        s = s * s.wzyx * 0.25 + cos(s.yzwx * 0.25);
        s = normalize(s) * 0.5 + v;
    }
    gl_FragColor = s;
}
