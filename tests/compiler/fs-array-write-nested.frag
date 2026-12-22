// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A vec4[11] added to in two nested loops at i * 3 + j, then the sum of its entries (piglit's
// glsl-fs-vec4-indexing-temp-dst-in-nested-loop-combined): the trees cost 583 loop instructions
// a round, the loop cap stops it at 9 rounds on a 250 x 250 target, so the array goes to the
// instance's scratch area.
uniform float one;
uniform int count1, count2;
uniform vec4 red;

void main()
{
    vec4 array[11];
    array[0] = vec4(0.1, 0.0, 0.0, 0.0) * one;
    array[1] = vec4(0.0, 0.1, 0.0, 0.0) * one;
    array[2] = vec4(0.0, 0.0, 0.1, 0.0) * one;
    array[3] = vec4(0.0, 0.1, 0.0, 0.0) * one;
    array[4] = vec4(0.0, 0.0, 0.1, 0.0) * one;
    array[5] = vec4(0.0, 0.0, 0.1, 0.0) * one;
    array[6] = vec4(0.1, 0.0, 0.0, 0.0) * one;
    array[7] = vec4(0.0, 0.1, 0.0, 0.0) * one;
    array[8] = vec4(0.0, 0.1, 0.1, 0.0) * one;
    array[9] = vec4(0.1, 0.1, 0.0, 0.0) * one;
    array[10] = vec4(0.1, 0.0, 0.1, 0.0) * one;
    for (int i = 0; i < count1; i++)
        for (int j = 0; j < count2; j++)
            array[i * 3 + j] += red * float(j + 1);
    gl_FragColor = array[0] + array[1] + array[2] + array[3] + array[4] + array[5] + array[6] +
                   array[7] + array[8] + array[9] + array[10];
}
