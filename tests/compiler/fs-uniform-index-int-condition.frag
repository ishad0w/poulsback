// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An integer of an array of more than eight elements ends a loop, which no fetch can serve: that
// array is selects, and the floats beside it stay a fetch.
// instructions-at-most 76
uniform int n[12];
uniform vec4 f[16];
uniform int i;
varying vec4 v;
void main()
{
    vec4 sum = f[int(v.x)];
    for (int k = 0; k < n[i]; k++)
        sum = sum * 0.5 + v;
    gl_FragColor = sum;
}
