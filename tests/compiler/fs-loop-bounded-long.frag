// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The loop of fs-loop-bounded-price.frag with a bound of 60, whose selects do not fit the
// temporaries: it stays a loop rather than spill. instructions-at-most 26
varying vec2 v;
void main()
{
    float a = v.x + gl_FragCoord.x * 0.01;
    for (int i = 0; i < 60; i++) {
        if (float(i) > v.x * 60.0)
            break;
        a = a * a + v.y;
    }
    gl_FragColor = vec4(a);
}
