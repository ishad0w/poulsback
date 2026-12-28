// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (24) that unrolls for its uniforms' sake: a round's product
// of uniforms and the round's number is the draw's work once the number is a constant.
// instructions-at-least 300 instructions-at-most 520
varying vec2 v;
uniform vec4 u, w, x;
void main()
{
    float a = v.x;
    for (int i = 0; i < 24; i++) {
        float f = float(i);
        if (f > v.x * 24.0)
            break;
        a = a * v.y + (f * w.x + w.y) * (f * x.x + x.y) * (f * u.x + u.z) * (f * u.y + w.z) *
                          (f * u.w + x.z) * (f * x.w + w.w);
    }
    gl_FragColor = vec4(a);
}
