#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Integers that F32 does not hold, in tables that loops read as well as a pixel's own index. The
// loops' reads fold to the integers themselves: 16777217 - 16777216 is 1, and the largest integer
// is above 100. So do reads at an index computed from an element of the other table, which are no
// constants before that element is. The tables lie in memory for the pixel's reads.
// instructions-at-most 60
varying vec4 v;
void main()
{
    int table[32] = int[32](
        16777217, -16777217, 33554435, 2147483647, -2147483647 - 1, -2147483647, 7, 3, 9, -2, 6,
        -3, -1, 9, 8, 5, -2, -3, 7, -5, -4, 1, 4, 8, -6, -4, -4, 3, 16777217, -16777217,
        16777216, -16777216);
    int steps[16] = int[16](14, 15, -9, 3, -5, 2, 7, -1, 8, -6, 4, 9, -3, 1, 6, -2);
    int k = int(clamp(v.x, 0.0, 1.0) * 25.0);
    int sum = 0, most = 0, least = 0;
    for (int i = 0; i < 2; i++)
        sum += (i == 0 ? table[i] - 16777216 : table[i] + 16777216) * (4 - 3 * i);
    for (int i = 2; i < 6; i++) {
        most = table[i] > most ? table[i] : most;
        least = table[i] < least ? table[i] : least;
    }
    int above = 0, equal = 0;
    for (int i = 0; i < 2; i++) {
        above += table[steps[i] * 2] - 16777216;
        if (table[steps[i] * 2 + 1] == -16777216)
            equal += 3;
    }
    sum += table[2] - 33554432 + above + equal;
    gl_FragColor = vec4(float(sum) * 0.1, most > 100 ? v.x : v.y,
                        least + 2147483647 == -1 ? v.y : v.z,
                        float(table[k + 6]) * 0.1 + float(table[k / 5]) * 0.0000000001 +
                            float(steps[k / 2]));
}
