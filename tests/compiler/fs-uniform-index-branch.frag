// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A table read decides a loop's trip: the branch condition must be an SA register, so the read
// is selects among direct reads of the elements.
uniform float table[8];
uniform int k;
varying vec4 v;
void main()
{
    float n = 0.0;
    for (int i = 0; i < 8; i++) {
        if (float(i) >= table[k] * 8.0)
            break;
        n += 0.125;
    }
    gl_FragColor = vec4(n, v.x, v.y, 1.0);
}
