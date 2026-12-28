// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An index by the loop's counter in the exit of a loop that each pixel leaves by itself, over an
// array too long for selects: a fetch, which runs in the invalid pixels as the loop does.
uniform float table[200];
uniform int n;
varying vec4 v;
void main()
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (table[i] > v.x)
            break;
        k = i;
    }
    gl_FragColor = vec4(table[k], table[k + 1], v.y, 1.0);
}
