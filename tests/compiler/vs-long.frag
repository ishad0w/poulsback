#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

varying vec4 color;
varying vec4 count;
void main()
{
    gl_FragColor = color + count;
}
