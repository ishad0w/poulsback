// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop that does not fit unrolled, beside 33 uniform vectors: it stays a loop, and the dwords
// that the registers do not hold beside it, 32 words left free, come from the draw's copy.
// instructions-at-most 500
// reserved-constants 32
varying vec4 v;
varying vec4 w;
uniform vec4 u[33];
#define U(k) s = s * v + u[k];
#define U8(k) U(k) U(k + 1) U(k + 2) U(k + 3) U(k + 4) U(k + 5) U(k + 6) U(k + 7)
void main()
{
    vec4 s = v;
    for (int i = 0; i < 30; i++) {
        s = sin(s * 0.25 + w * float(i));
        s = s * s.wzyx * 0.25 + cos(s.yzwx * 0.25);
        s = normalize(s) * 0.5 + v;
    }
    U8(0) U8(8) U8(16) U8(24) U(32)
    gl_FragColor = s;
}
