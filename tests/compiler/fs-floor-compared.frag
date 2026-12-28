// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A floor that a compare for each element of an array reads: the FRC gives it negated, a compare
// takes no modifier for free, and one move serves them all.
// instructions-at-most 88
varying vec4 v;
void main()
{
    vec4 t[8];
    t[0] = v * 1.0;
    t[1] = v * 2.0;
    t[2] = v * 3.0;
    t[3] = v * 4.0;
    t[4] = v * 5.0;
    t[5] = v * 6.0;
    t[6] = v * 7.0;
    t[7] = v * 8.0;
    gl_FragColor = t[int(clamp(v.x, 0.0, 0.99) * 8.0)];
}
