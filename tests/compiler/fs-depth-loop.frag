// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A depth that comes out of a loop with an unknown bound: cut like any other.
varying vec4 v;
uniform vec4 u;
void main()
{
    float d = v.y;
    for (int i = 0; i < 40; i++) {
        if (float(i) > u.x * 8.0)
            break;
        d = d * 1.1 + v.x;
    }
    gl_FragColor = v;
    gl_FragDepth = d;
}
