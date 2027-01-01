#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// The read past shift[] is on purpose: the driver defines it as 0, and only then the index folds.
varying vec4 v;
uniform float shift[8];
void main()
{
    int first[16] = int[16](3, 1, -9, 5, -7, 0, 7, -5, 2, 9, -3, 4, -8, -1, 6, -6);
    int table[16] = int[16](
        1, 16777217, -16777217, 4, 16777217, 16777217, -5, 7, -9, -2, 5, 3, 0, 2, 9, -3);
    int k = int(clamp(v.x, 0.0, 1.0) * 15.0);
    int sum = 0;
    for (int i = 0; i < 2; i++)
        sum += table[int(clamp(shift[i + 8], 0.0, 1.0)) + first[1] + 3] - 16777216;
    gl_FragColor = vec4(float(sum) * 0.1, float(table[k]) * 0.1, shift[k / 2], float(first[k]));
}
