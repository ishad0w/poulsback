// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 17 rounds at most beside a discard, whose rounds change eight values. Unrolled, their
// selects do not fit the temporaries: it stays a loop.
// instructions-at-most 60
varying vec4 v;
void main()
{
    vec4 a = v, b = v.wzyx;
    for (int i = 0; i < 17; i++) {
        if (float(i) > v.x * 17.0)
            break;
        a = a * b + v;
        b = b * v + a;
    }
    if (b.x < 0.5)
        discard;
    gl_FragColor = a + b;
}
