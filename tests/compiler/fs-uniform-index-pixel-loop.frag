// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An indexed uniform read in a per-pixel loop (a varying trip count): selects over the array.
uniform float table[8];
varying vec4 v;
void main()
{
    float r = 0.0;
    int n = int(v.x * 7.99);
    for (int i = 0; i < n; i++)
        r += table[i];
    gl_FragColor = vec4(r * 0.1, v.y, 0.0, 1.0);
}
