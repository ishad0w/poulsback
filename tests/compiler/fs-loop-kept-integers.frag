// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// More integers than constant words, read in long loops. Unrolled, their fetches do not fit the
// program: the loops stay, and each round fetches its integer from the draw's copy.
// instructions-at-most 180
uniform bvec4 flags[70];
uniform int n[480];
uniform int m[360];
uniform int i, limit;
varying vec4 v;
void main()
{
    vec4 c = v;
    c = c * 0.5 + vec4(flags[int(clamp(float(i), 0.0, 69.0))]) * v;
    for (int k = 0; k < limit; k++) c = c * 0.5 + v.wwxy;
    for (int k = 0; k < 120; k++) c = c * 0.5 + float(n[4 * k]) * v.wzyx;
    for (int k = 0; k < 90; k++) c = c * 0.5 + float(m[4 * k]) * v.yxwz;
    gl_FragColor = c;
}
