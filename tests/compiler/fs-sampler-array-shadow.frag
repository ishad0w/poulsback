// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An array of shadow samplers read at an index by pixel: each element compares.
uniform sampler2DShadow t[4];
varying vec4 v;
void main()
{
    int k = int(clamp(v.w * 3.0, 0.0, 3.0));
    gl_FragColor = shadow2D(t[k], v.xyz) * 0.5 + shadow2D(t[1], v.yxz) * 0.25;
}
