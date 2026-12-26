#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A vec4[65] written in a loop and read at an index: 1040 bytes of area, past the 1020 the
// instance stride allows, so scratch is refused too and the shader keeps the trees' refusal.
// refused-as registers
uniform int count, index;
uniform vec4 red;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 array[65];
    for (int i = 0; i < count; i++)
        array[i] = red * float(i);
    gl_Position = position;
    color = array[index];
}
