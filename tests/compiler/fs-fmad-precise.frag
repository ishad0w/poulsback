#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#extension GL_ARB_gpu_shader5 : require
// fs-fmad-fusion.frag's sum as a precise value: its adds may not contract, so every product
// stays a multiply of its own.
// instructions-at-least 32
varying vec4 v;
uniform mat4 m;
uniform vec4 c;

void main()
{
    precise vec4 r = m * v + c;
    gl_FragColor = r;
}
