// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// floor and ceil of numbers from 0.6 down to 0.6 / 2^30 on either side of 0, in a compare and in an
// index. Either must be a whole number, though the fraction 1 + x has more bits than an F32 holds.
// instructions-at-most 40
uniform float marks[4];
varying vec4 v;
void main()
{
    float x = exp2(-30.0 * fract(v.x)) * (v.y > 0.0 ? 0.6 : -0.6);
    float compared = (floor(x) == -1.0 ? 1.0 : 0.0) + (ceil(x) == 1.0 ? 4.0 : 0.0);
    gl_FragColor = vec4(compared, marks[int(floor(x)) + 1], marks[int(ceil(x)) + 2], x);
}
