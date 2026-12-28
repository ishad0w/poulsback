#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A table in constant memory beside more uniforms than fit in the registers: the shader is adapted
// several times, always from the same lowered beginning, which has already put the table there. Each
// time the program has the table's words.
// instructions-at-most 438
// instructions-at-least 438
uniform vec4 u[36];
uniform int rounds, kind;
varying vec4 v;
const vec4 table[8] = vec4[8](
    vec4(1.00, 0.50, 0.25, 1.00), vec4(0.75, 0.90, 0.10, 0.80), vec4(0.20, 0.30, 0.95, 0.60),
    vec4(0.55, 0.15, 0.70, 0.40), vec4(0.85, 0.65, 0.35, 0.20), vec4(0.05, 0.45, 0.60, 0.90),
    vec4(0.40, 0.80, 0.50, 0.70), vec4(0.95, 0.25, 0.85, 0.30));
#define U(k) s = s * v + u[k];
#define U8(k) U(k) U(k + 1) U(k + 2) U(k + 3) U(k + 4) U(k + 5) U(k + 6) U(k + 7)
void main()
{
    vec4 s = v * table[kind];
    for (int i = 0; i < rounds; i++)
        s = s * 0.5 + table[i];
    U8(0) U8(8) U8(16) U8(24) U(32) U(33) U(34) U(35)
    gl_FragColor = s;
}
