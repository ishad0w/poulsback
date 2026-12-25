// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 42 values held across a loop that reads an array of 26 vec4, in a quad program. With selects over
// the array the registers do not fit without a spill; the fetches fit, and are taken before a spill
// is searched for.
// instructions-at-most 158
uniform sampler2D s;
uniform int count;
uniform vec4 table[26];
varying vec4 v;
varying vec4 w;

void main()
{
    vec4 t = texture2D(s, v.xy);
    vec4 c = t;
    vec4 h0 = t * w.x + v.x * w.yzwx;
    vec4 h1 = t * w.y + v.x * w.yzwx;
    vec4 h2 = t * w.z + v.x * w.yzwx;
    vec4 h3 = t * w.w + v.x * w.yzwx;
    vec4 h4 = t * w.x + v.y * w.yzwx;
    vec4 h5 = t * w.y + v.y * w.yzwx;
    vec4 h6 = t * w.z + v.y * w.yzwx;
    vec4 h7 = t * w.w + v.y * w.yzwx;
    vec4 h8 = t * w.x + v.z * w.yzwx;
    vec4 h9 = t * w.y + v.z * w.yzwx;
    vec2 h10 = t.xy * w.z + v.z * w.yz;
    for (int i = 0; i < 26; i++) {
        if (i >= count)
            break;
        c = c * table[i] + table[i].wxyz;
    }
    c = c * h0 + c.yzwx;
    c = c * h1 + c.yzwx;
    c = c * h2 + c.yzwx;
    c = c * h3 + c.yzwx;
    c = c * h4 + c.yzwx;
    c = c * h5 + c.yzwx;
    c = c * h6 + c.yzwx;
    c = c * h7 + c.yzwx;
    c = c * h8 + c.yzwx;
    c = c * h9 + c.yzwx;
    c.xy = c.xy * h10 + c.yz;
    gl_FragColor = c;
}
