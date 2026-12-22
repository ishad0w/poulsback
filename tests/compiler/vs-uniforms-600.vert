#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// 600 uniform components, past the 128 SA registers: the 124 or so dwords the program reads
// most stay SA registers and the others are fetched, a LOAD4 per vec4, from the draw's copy of
// constant buffer 0 (table[149] is its last vec4).
uniform vec4 table[150];
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 sum = table[0] + table[3] + table[6] + table[9] + table[12] + table[15] + table[18] +
        table[21] + table[24] + table[27] + table[30] + table[33] + table[36] + table[39] +
        table[42] + table[45] + table[48] + table[51] + table[54] + table[57] + table[60] +
        table[63] + table[66] + table[69] + table[72] + table[75] + table[78] + table[81] +
        table[84] + table[87] + table[90] + table[93] + table[96] + table[99] + table[102] +
        table[105] + table[108] + table[111] + table[114] + table[117] + table[100] +
        table[149];
    gl_Position = position;
    color = sum;
}
