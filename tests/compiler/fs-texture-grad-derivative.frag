// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Reads with their coordinate's own derivatives for gradients, and at an explicit level beside a
// derivative (derivative_ir).
#extension GL_ARB_shader_texture_lod : require
uniform sampler2D s;
varying vec4 v;
void main()
{
    gl_FragColor = texture2DGradARB(s, fract(v.xy), dFdx(v.xy), dFdy(v.xy)) +
                   texture2DLod(s, v.zw, 1.0) * fwidth(v.x);
}
