// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Two long ifs. The per-pixel one becomes selects among the passes' rounds, whatever its length. Left
// to the end it would take the uniform one with it, which keeps its branch: without that the program
// is five instructions shorter, and every draw runs all of them.
// instructions-at-least 110
varying vec4 v;
uniform vec4 a, b;
uniform float on;
vec4 long_way(vec4 c)
{
    for (int i = 0; i < 3; i++) {
        c = c * a + b;
        c = c.yzwx * a + v;
        c = c * c + b;
        c = c.wzyx * b + v;
    }
    return c;
}
void main()
{
    vec4 c = v;
    if (v.x > 0.5)
        c = long_way(c);
    if (on > 0.5)
        c = long_way(c);
    gl_FragColor = c;
}
