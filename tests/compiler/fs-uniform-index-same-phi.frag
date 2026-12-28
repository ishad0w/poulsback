// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An unrolled loop after a pixel's branch: the counter is a phi whose sources are one constant. The
// table's reads are constants' reads, no indexed ones.
// instructions-at-most 88
struct S { bvec2 a; vec4 b; bool c; bvec4 d; };
uniform S s[9];
uniform int limit;
varying vec4 v;
void main()
{
    vec4 c = v;
    if (v.x > 0.5) {
        c = c.wzyx * v;
        for (int k = 0; k < limit; k++) c = c * 0.5 + v.wwxy;
    }
    for (int k = 0; k < 9; k++) c = c * 0.5 + vec4(s[k].a, 1.0, 0.5) * v.wzyx;
    gl_FragColor = c;
}
