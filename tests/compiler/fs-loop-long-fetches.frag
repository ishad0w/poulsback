// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 26 rounds that read an array of four ints at a pixel's index. As selects these reads do not fit
// unrolled, as fetches they do: the loop unrolls, which costs a pixel less than its rounds, and
// leaves 32 words free.
// instructions-at-least 1000
// reserved-constants 32
varying vec4 v;
varying vec4 w;
uniform int k[4];
uniform vec4 u[29];
#define U(k) s = s * v + u[k];
#define U8(k) U(k) U(k + 1) U(k + 2) U(k + 3) U(k + 4) U(k + 5) U(k + 6) U(k + 7)
void main()
{
    vec4 s = v;
    for (int i = 0; i < 26; i++) {
        s = sin(s * 0.25 + w * float(i));
        s = s * s.wzyx + float(k[int(mod(s.x * 4.0, 4.0))]);
    }
    U8(0) U8(8) U8(16) U(24) U(25) U(26) U(27) U(28)
    gl_FragColor = s;
}
