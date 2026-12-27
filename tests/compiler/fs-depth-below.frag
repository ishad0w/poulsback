// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A depth that can only leave 0..1 below 0: cut there.
varying vec4 v;
void main()
{
    gl_FragColor = v;
    gl_FragDepth = min(v.x, 1.0);
}
