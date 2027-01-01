#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Integer and Boolean constant tables: memory words that hold each element's value as F32, read by
// one fetch each, as a float table's are.
// instructions-at-most 35
varying vec4 v;
void main()
{
    int table[64] = int[64](
        -2, 9, 8, -5, 2, 6, 9, -7, -9, 6, -1, 8, -2, -3, 6, 8, 8, 6, 3, -5, -2, -5, 7, 3, -9, -7,
        -4, 9, -8, 0, -9, -1, 6, 3, 4, 3, 9, 5, -5, 2, -6, -8, -5, 6, -3, -1, 4, 0, 4, 7, 3, 9,
        2, 8, 9, 4, 9, -2, 1, -9, -1, -4, 1, 8);
    bool flags[16] = bool[16](
        true, true, false, false, true, true, false, false, true, false, true, false, true, true,
        false, false);
    int k = int(clamp(v.x, 0.0, 1.0) * 63.0);
    gl_FragColor = vec4(float(table[k]) * 0.1, flags[k / 4] ? v.y : v.z, v.z, v.w);
}
