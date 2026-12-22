// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A table read in a loop of a uniform bound: the fetch is in the loop and reads the table's
// element of each round, the last rounds' beyond the table.
uniform vec4 table[30];
uniform int count;
varying vec4 v;
void main()
{
    vec4 sum = vec4(0.0);
    for (int i = 0; i < count; i++)
        sum += table[i * 8] * (v.x + float(i));
    gl_FragColor = sum * 0.25;
}
