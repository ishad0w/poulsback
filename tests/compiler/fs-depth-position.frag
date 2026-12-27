// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// The pixel's own depth, which a polygon offset can move out of 0..1: cut like any other.
varying vec4 v;
void main()
{
    gl_FragColor = v;
    gl_FragDepth = gl_FragCoord.z;
}
