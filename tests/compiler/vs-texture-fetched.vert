#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// 116 uniform components beside a texture read. They are SA registers all with the three words of a
// texture that the unit reads; an RGBA32F one has twelve, and uniforms are fetched to make room.
// vertex-fetches-at-least 1
uniform sampler2D bones;
uniform vec4 table[29];
attribute vec4 position;
attribute vec2 coord;
varying vec4 color;
void main()
{
    vec4 sum = position;
    sum = sum * position.y + table[0] + table[1] + table[2] +
        table[3] + table[4] + table[5];
    sum = sum * position.y + table[6] + table[7] + table[8] +
        table[9] + table[10] + table[11];
    sum = sum * position.y + table[12] + table[13] + table[14] +
        table[15] + table[16] + table[17];
    sum = sum * position.y + table[18] + table[19] + table[20] +
        table[21] + table[22] + table[23];
    sum = sum * position.y + table[24] + table[25] + table[26] +
        table[27] + table[28];
    gl_Position = position + texture2DLod(bones, coord, 0.0);
    color = sum;
}
