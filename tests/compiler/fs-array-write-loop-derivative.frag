// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// fs-array-write-loop.frag with dFdx and dFdy in its colour: the derivatives make it a quad
// program, which has no scratch accesses (fs_emit.c local_area), so the scratch form does not
// compile (fs_nir.c scratch_choice, compiled_cost) and the array keeps its if-else trees.
// instructions-at-least 1
uniform float one;
uniform int count;
uniform vec4 red;
varying vec4 v;

void main()
{
    vec4 array[8];
    array[0] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[1] = vec4(0.0, 0.2, 0.0, 0.0) * one;
    array[2] = vec4(0.0, 0.0, 0.2, 0.0) * one;
    array[3] = vec4(0.2, 0.2, 0.0, 0.0) * one;
    array[4] = vec4(0.0, 0.2, 0.2, 0.0) * one;
    array[5] = vec4(0.2, 0.0, 0.2, 0.0) * one;
    array[6] = vec4(0.0, 0.0, 0.0, 0.0) * one;
    array[7] = vec4(0.2, 0.2, 0.2, 0.0) * one;
    for (int i = 0; i < count; i++)
        array[int(mod(float(i) * 3.0, 8.0))] += red * float(i + 1);
    gl_FragColor = array[0] + array[1] + array[2] + array[3] + array[4] + array[5] + array[6] +
                   array[7] + vec4(dFdx(v.x), dFdy(v.y), 0.0, 0.0);
}
