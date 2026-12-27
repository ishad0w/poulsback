// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A depth that can only leave 0..1 beyond 1: cut there.
varying vec4 v;
void main()
{
    gl_FragColor = v;
    gl_FragDepth = abs(v.x) * 2.0;
}
