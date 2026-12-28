// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 17 rounds at most with a long body. Unrolled it fits the temporaries, but it saves only
// the count and the exit of each round, less than a third of the price: it stays a loop.
// instructions-at-most 100
varying vec2 v;
float next(float a)
{
    a = sqrt(abs(a) + v.y);
    return a * a + v.x;
}
void main()
{
    float a = v.x;
    for (int i = 0; i < 17; i++) {
        if (float(i) > v.y * 17.0)
            break;
        a = next(next(next(next(next(next(a))))));
        a = next(next(next(next(next(next(a))))));
        a = next(next(next(next(next(next(a))))));
        a = next(next(next(next(next(next(a))))));
    }
    gl_FragColor = vec4(a);
}
