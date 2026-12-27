// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Reads with gradients of their own become reads at the level made of them (nir_lower_tex).
#extension GL_ARB_shader_texture_lod : require
uniform sampler2D s;
varying vec4 v;
void main()
{
    gl_FragColor = texture2DGradARB(s, v.xy, v.zw, v.wz) +
                   texture2DProjGradARB(s, v.xyw, v.zz, v.ww);
}
