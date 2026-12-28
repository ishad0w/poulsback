// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 40 integers of a struct, each read by itself, and one of its floats at an index, beside more
// uniforms than fit: the copy has the struct's dwords as floats already, so the integers stay in
// registers and other dwords go to the copy.
struct light { int kind; float power; };
uniform light lights[40];
uniform vec4 f[24];
varying vec4 v;
void main()
{
    vec4 sum = v * lights[int(v.x)].power;
    for (int k = 0; k < 40; k++)
        sum += float(lights[k].kind) * v.wzyx;
    for (int k = 0; k < 24; k++)
        sum += f[k];
    gl_FragColor = sum;
}
