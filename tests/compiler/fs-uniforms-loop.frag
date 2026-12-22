// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 31 uniform vec4 in a loop of a uniform bound: 124 dwords with the count and the offset are 126,
// and the literal, the loop's cap and the copy's mask leave SA short: the highest dwords come
// from the draw's copy of the constant buffer.
uniform vec4 table[31];
uniform int count;
uniform float delta;
varying vec4 v;
void main()
{
    gl_FragColor = vec4(0.0, v.x, 0.75, 0.0);
    for (int i = 0; i < count; i++) {
        if (table[i] - delta != vec4(i, i + 1, i + 2, i + 4))
            gl_FragColor.z = 0.25;
    }
}
