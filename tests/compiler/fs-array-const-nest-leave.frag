#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Pixels leave the inner loop on what its rounds compute. The program becomes one without per-pixel
// flow only with that loop unrolled, and only that form has the table in memory. The one with the
// table a variable is made as well and stays.
// instructions-at-most 35
const vec4 table[16] = vec4[16](
    vec4(0.600, 0.937, 0.964, 0.656), vec4(0.997, 0.771, 0.388, 0.200),
    vec4(0.498, 0.219, 0.291, 0.647), vec4(0.230, 0.527, 0.892, 0.988),
    vec4(0.798, 0.999, 0.834, 0.453), vec4(0.919, 0.570, 0.248, 0.250),
    vec4(0.320, 0.208, 0.457, 0.837), vec4(0.353, 0.731, 0.989, 0.889),
    vec4(0.944, 0.958, 0.643, 0.289), vec4(0.759, 0.377, 0.200, 0.391),
    vec4(0.215, 0.300, 0.660, 0.965), vec4(0.540, 0.901, 0.984, 0.715),
    vec4(1.000, 0.823, 0.441, 0.205), vec4(0.557, 0.242, 0.257, 0.587),
    vec4(0.211, 0.469, 0.848, 0.998), vec4(0.744, 0.992, 0.880, 0.510));
varying vec4 v;
void main()
{
    vec4 sum = v;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 17; j++) {
            if (sum.x > 1.4)
                break;
            sum = max(sum, table[i]);
        }
    gl_FragColor = clamp(sum, 0.0, 1.0);
}
