// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 64 rounds over 256 uniform dwords, which the registers do not hold. Unrolled, with the dwords past
// the registers read from the draw's copy, a pixel runs a third of what the loop costs it.
// instructions-at-least 400
varying vec4 v;
uniform vec4 t[64];
void main()
{
    vec4 r = vec4(0.0);
    for (int k = 0; k < 64; k++)
        r += t[k] * v;
    gl_FragColor = r;
}
