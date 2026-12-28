// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A rectangle texture's gradients are in texels: their level needs no texture size
// (sgx535_nir_gradient_level), which the coordinates alone are divided by.
#extension GL_ARB_shader_texture_lod : require
#extension GL_ARB_texture_rectangle : require
uniform sampler2DRect s;
varying vec4 v;
void main()
{
    gl_FragColor = texture2DRectGradARB(s, v.xy, v.zw, v.wz) +
                   texture2DRectProjGradARB(s, v.xyw, v.zz, v.ww);
}
