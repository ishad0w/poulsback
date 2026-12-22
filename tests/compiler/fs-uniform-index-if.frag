// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A table read at an index inside a uniform if (a branch the optimizer keeps above 16
// instructions a side): the fetch sits between IF and ENDIF. The table is the first uniform, so
// it starts at dword 0 and its fetch needs no ADD, only the clamp.
uniform float table[40];
uniform int k;
varying vec4 v;
void main()
{
    float x = v.x;
    if (k >= 2) {
        float t = table[k * 7];
        t = min(max(t * t, 0.5), 8.0);
        t = min(max(t * t, 0.75), 9.0);
        t = min(max(t * t, 1.0), 10.0);
        t = min(max(t * t, 1.25), 11.0);
        t = min(max(t * t, 1.5), 12.0);
        t = min(max(t * t, 1.75), 13.0);
        t = min(max(t * t, 2.0), 14.0);
        t = min(max(t * t, 2.25), 15.0);
        x = t;
    }
    gl_FragColor = vec4(x, v.y, 0.5, 1.0);
}
