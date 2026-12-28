#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An integer array whose element decides a branch, beside a float one: the float one alone goes to
// the scratch area, as a branch may not read a word from there.
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    float weight[24];
    int kind[8];
    for (int k = 0; k < 24; k++)
        weight[k] = position.x * float(k);
    for (int k = 0; k < 8; k++)
        kind[k] = k * 3;
    weight[int(clamp(position.y, 0.0, 23.0))] = 1.0;
    kind[count] = 1;
    int at = int(clamp(position.w, 0.0, 7.0));
    vec4 c = vec4(weight[at]);
    if (kind[at] > 2)
        c = sin(c * weight[count] + position) * exp(position.z);
    gl_Position = position;
    color = c;
}
