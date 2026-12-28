// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 31 vec4 uniforms fill the constant words. For a draw whose textures want more of them, some are
// read from the draw's copy instead:
// reserved-constants 32
uniform vec4 u[31];
uniform sampler2D s;
varying vec4 v;
void main()
{
    vec4 sum = texture2D(s, v.xy);
    for (int i = 0; i < 31; i++)
        sum += u[i] * v.wzyx;
    gl_FragColor = sum;
}
