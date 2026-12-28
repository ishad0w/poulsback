// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 5 rounds at most round one of 17. Each counts with its own bound, 85 rounds of the
// inner body, and both unroll.
// instructions-at-least 150
varying vec2 v;
void main()
{
    float a = v.x;
    for (int k = 0; k < 5; k++) {
        if (float(k) > v.x * 5.0)
            break;
        for (int i = 0; i < 17; i++) {
            if (float(i) > v.y * 17.0)
                break;
            a = a * a + v.y;
        }
    }
    gl_FragColor = vec4(a);
}
