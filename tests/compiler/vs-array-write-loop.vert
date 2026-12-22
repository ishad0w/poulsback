#version 110
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A vec4[8] set from constants, a loop writing it at an index a uniform bounds, then the sum of
// its entries as the front colour, the position through the matrix. The if-else trees hold the
// IR but not the link (the outputs add to it), so the array goes to the instance's scratch area.
uniform float one;
uniform int count;
uniform vec4 red;

void main()
{
    vec4 array[8];
    array[0] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[1] = vec4(0.0, 0.2, 0.0, 0.0) * one;
    array[2] = vec4(0.0, 0.0, 0.2, 0.0) * one;
    array[3] = vec4(0.2, 0.2, 0.0, 0.0) * one;
    array[4] = vec4(0.0, 0.2, 0.2, 0.0) * one;
    array[5] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[6] = vec4(0.0, 0.0, 0.0, 0.0) * one;
    array[7] = vec4(0.2, 0.2, 0.2, 0.0) * one;
    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;
    for (int i = 0; i < count; i++)
        array[i] = red;
    gl_FrontColor = array[0] + array[1] + array[2] + array[3] +
                    array[4] + array[5] + array[6] + array[7];
}
