// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Depths on both sides of 0..1, which GL cuts to the range before the depth test.
varying vec4 v;
void main()
{
    gl_FragColor = v;
    gl_FragDepth = v.x * 4.0 - 1.5;
}
