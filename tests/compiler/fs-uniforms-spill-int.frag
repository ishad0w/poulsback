// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 200 dwords of integers, Booleans and floats, more than the constant words: some of each kind are
// read from the draw's copy.
uniform ivec4 g[24];
uniform bvec4 b[14];
uniform vec4 f[12];
varying vec4 v;
void main()
{
    vec4 sum = v;
    for (int k = 0; k < 24; k++)
        sum += vec4(g[k]) * v.wzyx;
    for (int k = 0; k < 14; k++)
        sum += vec4(b[k]);
    for (int k = 0; k < 12; k++)
        sum *= f[k];
    gl_FragColor = sum;
}
