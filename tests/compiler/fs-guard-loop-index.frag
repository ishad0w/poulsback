// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop under a branch by pixel that reads a uniform array too large for selects at its round: the
// branch becomes the loop's first exit and the read a fetch.
uniform int n;
uniform vec4 table[24];
varying vec4 v;
void main()
{
    vec4 s = v;
    if (v.y > 0.3)
        for (int i = 0; i < n; i++)
            s = s * 0.5 + table[i];
    gl_FragColor = s;
}
