// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An array of samplers read at the counter of a loop to a uniform bound, which stays a loop: every
// round reads all three elements, at an explicit level.
#extension GL_ARB_shader_texture_lod : enable
uniform sampler2D t[3];
uniform int n;
varying vec4 v;
void main()
{
    vec4 c = vec4(0.0);
    for (int i = 0; i < n; i++)
        c = c * 0.5 + texture2DLod(t[i], v.xy, 0.0);
    gl_FragColor = c;
}
