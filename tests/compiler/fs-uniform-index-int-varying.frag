// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Integer and Boolean tables of a few elements at a pixel's index: fetches, faster than selects.
// instructions-at-most 33
uniform int steps[8];
uniform bool flags[6];
varying vec4 v;
void main()
{
    vec4 c = v * float(steps[int(v.x)]);
    if (flags[int(v.y)])
        c = c.wzyx;
    gl_FragColor = c;
}
