// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The rounds of a large nest fold so late that the offsets of its uniform reads are floats by then.
// table[i + 1] is outside the array in the last round, where no pixel reads it.
varying vec4 v;
uniform int k;
uniform vec2 table[4];
void main()
{
    vec4 a = v;
    if (v.y > 0.0) {
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 16 && j < k; j++)
                a = a * 0.5 + v * 0.5;
            a += table[i].xyxy;
            if (i + 4 < k)
                a.x += table[i + 1].y;
        }
    }
    gl_FragColor = a;
}
