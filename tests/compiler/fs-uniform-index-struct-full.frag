// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A bool of 34 structures read at an index, beside all their floats: fetched, its range would hold
// 136 floats in the registers. The selects leave them to the draw's copy.
// instructions-at-most 583
// waits-at-most 26
struct part { bool on; vec4 colour; };
uniform part parts[34];
varying vec4 v;
void main()
{
    vec4 sum = v;
    for (int i = 0; i < 34; i++)
        sum = sum * 0.5 + parts[i].colour * v.zxyw;
    gl_FragColor = parts[int(v.x)].on ? sum : v;
}
