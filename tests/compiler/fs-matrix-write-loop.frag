// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// fs-array-write-loop.frag with a mat4 beside the vec4[8]: the loop adds to both at indices
// computed from the counter. The array goes to the instance's scratch area when the loop costs
// less there than as if-else trees, and the matrix, as an array of its columns, goes with it.
uniform float one;
uniform int count;
uniform vec4 red;

void main()
{
    vec4 array[8];
    mat4 tmp = mat4(one);
    array[0] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[1] = vec4(0.0, 0.2, 0.0, 0.0) * one;
    array[2] = vec4(0.0, 0.0, 0.2, 0.0) * one;
    array[3] = vec4(0.2, 0.2, 0.0, 0.0) * one;
    array[4] = vec4(0.0, 0.2, 0.2, 0.0) * one;
    array[5] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[6] = vec4(0.0, 0.0, 0.0, 0.0) * one;
    array[7] = vec4(0.2, 0.2, 0.2, 0.0) * one;
    for (int i = 0; i < count; i++) {
        array[int(mod(float(i) * 3.0, 8.0))] += red * float(i + 1);
        tmp[int(mod(float(i) * 3.0, 4.0))] += red * float(i + 2);
    }
    gl_FragColor = array[0] + array[1] + array[2] + array[3] + array[4] + array[5] + array[6] +
                   array[7] + tmp[0] + tmp[1] + tmp[2] + tmp[3];
}
