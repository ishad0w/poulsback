// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// As fs-uniform-array-late-offset.frag, with table[i - 1]: in the first round, where no pixel reads
// it, that lies before the first uniform, which shows only once the offsets are floats.
uniform vec2 table[4];
uniform int k;
varying vec4 v;
void main()
{
    vec4 a = v;
    if (v.y > 0.0) {
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 16 && j < k; j++)
                a = a * 0.5 + v * 0.5;
            a += table[i].xyxy;
            if (k < i)
                a.x += table[i - 1].y;
        }
    }
    gl_FragColor = a;
}
