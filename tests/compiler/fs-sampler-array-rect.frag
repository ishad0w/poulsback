// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An array of rectangle samplers read at an index by pixel. Each read divides its coordinate by the
// size of the element that it reads, a size query of the same index.
#extension GL_ARB_texture_rectangle : enable
uniform sampler2DRect t[3];
varying vec4 v;
void main()
{
    gl_FragColor = texture2DRect(t[int(abs(v.z) * 2.99)], v.xy * 64.0);
}
