// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 40 rounds at most. Unrolled it compiles only with values spilled to local memory: it
// stays a loop, though the price of the unrolled form is the lower one.
// instructions-at-most 40
varying vec4 v;
void main()
{
    float a = v.x;
    for (int i = 0; i < 40; i++) {
        if (float(i) > v.y * 40.0)
            break;
        a = a * a + v.x;
    }
    gl_FragColor = vec4(a);
}
