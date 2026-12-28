#version 120
#extension GL_ARB_texture_rectangle : require
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Rectangle reads in a vertex program: the coordinate, in texels, is divided by the size that the
// draw supplies, each unit's own.
uniform sampler2DRect wide, high;
attribute vec4 position;
varying vec4 color;
void main()
{
    gl_Position = position;
    color = texture2DRect(wide, position.xy * 16.0) + texture2DRect(high, position.zw * 8.0);
}
