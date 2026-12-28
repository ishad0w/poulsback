#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A nest that compiles with its table a variable, as a loop of trees, runs far fewer instructions
// unrolled: its table goes to memory.
// instructions-at-most 110
const float table[25] =
    float[25](0.600, 0.708, 0.498, 0.230, 0.798, 0.919, 0.320, 0.353, 0.944, 0.759, 0.215, 0.540,
              1.000, 0.557, 0.211, 0.744, 0.952, 0.366, 0.309, 0.909, 0.812, 0.236, 0.482, 0.990,
              0.610);
uniform float edge;
varying vec4 v;
void main()
{
    vec4 sum = v.yxwz;
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 5; j++) {
            if (v.x > -0.3)
                if (v.y > edge)
                    discard;
            sum = sum * 0.5 + vec4(table[j]) * 0.5;
        }
    gl_FragColor = sum;
}
