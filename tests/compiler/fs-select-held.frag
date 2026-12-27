#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// One compare for five selects: p0 keeps its test across the read, and a select writes over the
// arm that ends there.
// instructions-at-most 20
uniform sampler2D t;
uniform vec4 a, b;
varying vec4 v;

void main()
{
    bool c = v.x < v.y;
    vec2 q = c ? v.zw : v.wz;
    vec4 s = texture2D(t, q * 0.5 + 0.1);
    float r = c ? s.r : a.y + v.z;
    float g = c ? s.g : b.x * v.w;
    gl_FragColor = vec4(r, g, s.b, c ? a.x : b.y);
}
