// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An integer table read at a signed base plus a positive bias: min(k - 5, 0) is -5..0, so every
// element 0..5 is reachable, the ones below the bias included (the selects hold them all).
// instructions-at-most 50
uniform int table[8];
uniform int k;
varying vec4 v;
void main()
{
    int base = min(k - 5, 0);
    gl_FragColor = v * float(table[base + 5]);
}
