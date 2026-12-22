#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
varying vec4 v;
uniform sampler2D s;
void main()
{
    gl_FragColor = gl_Color * texture2D(s, gl_PointCoord) + v * vec4(gl_PointCoord, 1.0 - gl_PointCoord.x, 0.5);
}
