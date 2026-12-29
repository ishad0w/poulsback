#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Vertex reads with gradients of their own, one for each kind of texture.
#extension GL_ARB_shader_texture_lod : require
#extension GL_ARB_texture_rectangle : require
uniform sampler1D line;
uniform sampler2D plane;
uniform sampler3D volume;
uniform samplerCube cube;
uniform sampler2DRect rectangle;
attribute vec4 position;
varying vec4 color;
void main()
{
    gl_Position = position;
    color = texture1DGradARB(line, position.x, position.z, position.w) +
            texture2DGradARB(plane, position.xy, position.zw, position.wz) +
            texture3DGradARB(volume, position.xyz, position.yzw, position.wzy) +
            textureCubeGradARB(cube, position.xyz, position.yzw, position.wzy) +
            texture2DRectGradARB(rectangle, position.xy, position.zw, position.wz);
}
