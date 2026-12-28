// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// More integers than constant words, whose fetches make the program longer than there is room for:
// the form that keeps them in words stands, short of constants, as a draw's values may still make it
// fit. As "instructions" it would fail its link.
// refused-as constants
uniform bvec4 flags[70];
uniform int n[480];
uniform int m[360];
uniform int i, limit;
varying vec4 v;
#define N(k) c = c * 0.5 + float(n[4 * (k)]) * v.wzyx;
#define M(k) c = c * 0.5 + float(m[4 * (k)]) * v.yxwz;
#define N10(k) N(k) N(k + 1) N(k + 2) N(k + 3) N(k + 4) N(k + 5) N(k + 6) N(k + 7) N(k + 8) N(k + 9)
#define M10(k) M(k) M(k + 1) M(k + 2) M(k + 3) M(k + 4) M(k + 5) M(k + 6) M(k + 7) M(k + 8) M(k + 9)
#define N50(k) N10(k) N10(k + 10) N10(k + 20) N10(k + 30) N10(k + 40)
#define N100(k) N50(k) N50(k + 50)
void main()
{
    vec4 c = v;
    c = c * 0.5 + vec4(flags[int(clamp(float(i), 0.0, 69.0))]) * v;
    for (int k = 0; k < limit; k++) c = c * 0.5 + v.wwxy;
    N100(0) N10(100) N10(110)
    M10(0) M10(10) M10(20) M10(30) M10(40) M10(50) M10(60) M10(70) M10(80)
    gl_FragColor = c;
}
