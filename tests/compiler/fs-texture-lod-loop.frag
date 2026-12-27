// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Reads at an explicit level inside and behind a loop that each pixel leaves by itself and that has
// no static bound: per-pixel flow takes them (fs_flow.c).
#extension GL_ARB_shader_texture_lod : require
uniform sampler2D s;
varying vec4 v;
void main()
{
    vec2 at = v.xy;
    float i = 0.0;
    while (i < v.z) {
        at += texture2DLod(s, at, 1.0).xy * 0.25;
        i += 1.0;
    }
    gl_FragColor = texture2DLod(s, at, v.w);
}
