// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (24) while 14 vec4 stand in the registers. Per-pixel flow
// has too few temporaries left and cannot spill; the loop unrolls and spills.
// instructions-at-least 1000
varying vec4 v;
varying vec4 w;
void main()
{
    vec4 a0 = sin(v * 1.5 + w.xyzw);
    vec4 a1 = sin(v * 2.5 + w.yzwx);
    vec4 a2 = sin(v * 3.5 + w.zwxy);
    vec4 a3 = sin(v * 4.5 + w.wxyz);
    vec4 a4 = sin(v * 5.5 + w.xyzw);
    vec4 a5 = sin(v * 6.5 + w.yzwx);
    vec4 a6 = sin(v * 7.5 + w.zwxy);
    vec4 a7 = sin(v * 8.5 + w.wxyz);
    vec4 a8 = sin(v * 9.5 + w.xyzw);
    vec4 a9 = sin(v * 10.5 + w.yzwx);
    vec4 a10 = sin(v * 11.5 + w.zwxy);
    vec4 a11 = sin(v * 12.5 + w.wxyz);
    vec4 a12 = sin(v * 13.5 + w.xyzw);
    vec4 a13 = sin(v * 14.5 + w.yzwx);
    float s = v.x;
    for (int i = 0; i < 24; i++) {
        if (s > 4.0)
            break;
        s = s * s + v.y;
    }
    vec4 c = vec4(s);
    c = c * a0 + a1.wzyx;
    c = c * a1 + a2.wzyx;
    c = c * a2 + a3.wzyx;
    c = c * a3 + a4.wzyx;
    c = c * a4 + a5.wzyx;
    c = c * a5 + a6.wzyx;
    c = c * a6 + a7.wzyx;
    c = c * a7 + a8.wzyx;
    c = c * a8 + a9.wzyx;
    c = c * a9 + a10.wzyx;
    c = c * a10 + a11.wzyx;
    c = c * a11 + a12.wzyx;
    c = c * a12 + a13.wzyx;
    c = c * a13 + a0.wzyx;
    if (c.x < 0.0)
        discard;
    gl_FragColor = c;
}
