#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// fs-array-const-nest-skip.frag with a condition that reads a uniform array too long for selects:
// the form that fetches it in every pixel keeps the constant table a variable as well.
// instructions-at-most 120
const vec4 table[32] = vec4[32](
    vec4(0.600, 0.937, 0.964, 0.656), vec4(0.997, 0.771, 0.388, 0.200),
    vec4(0.498, 0.219, 0.291, 0.647), vec4(0.230, 0.527, 0.892, 0.988),
    vec4(0.798, 0.999, 0.834, 0.453), vec4(0.919, 0.570, 0.248, 0.250),
    vec4(0.320, 0.208, 0.457, 0.837), vec4(0.353, 0.731, 0.989, 0.889),
    vec4(0.944, 0.958, 0.643, 0.289), vec4(0.759, 0.377, 0.200, 0.391),
    vec4(0.215, 0.300, 0.660, 0.965), vec4(0.540, 0.901, 0.984, 0.715),
    vec4(1.000, 0.823, 0.441, 0.205), vec4(0.557, 0.242, 0.257, 0.587),
    vec4(0.211, 0.469, 0.848, 0.998), vec4(0.744, 0.992, 0.880, 0.510),
    vec4(0.952, 0.630, 0.280, 0.225), vec4(0.366, 0.201, 0.403, 0.786),
    vec4(0.309, 0.673, 0.970, 0.927), vec4(0.909, 0.981, 0.702, 0.330),
    vec4(0.812, 0.429, 0.203, 0.343), vec4(0.236, 0.264, 0.600, 0.937),
    vec4(0.482, 0.858, 0.997, 0.771), vec4(0.990, 0.874, 0.498, 0.219),
    vec4(0.610, 0.260, 0.230, 0.527), vec4(0.203, 0.415, 0.798, 0.999),
    vec4(0.688, 0.976, 0.919, 0.570), vec4(0.973, 0.688, 0.320, 0.208),
    vec4(0.415, 0.203, 0.353, 0.731), vec4(0.260, 0.610, 0.944, 0.958),
    vec4(0.874, 0.990, 0.759, 0.377), vec4(0.858, 0.482, 0.215, 0.300));
uniform float skip, limit[100];
uniform int k;
varying vec4 v;
void main()
{
    vec4 sum = v;
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 3; j++) {
            if (skip > limit[k])
                continue;
            sum = sum.yzwx * 0.5 + table[i] * 0.5;
        }
    gl_FragColor = sum;
}
