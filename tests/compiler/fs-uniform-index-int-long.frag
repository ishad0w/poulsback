// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Arrays of integers and Booleans of more than eight elements are fetched like floats: the draw's
// copy holds their values as floats. Selects would read all 200 of the first.
// instructions-at-most 67
uniform int g[200];
uniform bool b[40];
uniform ivec3 t[12];
uniform vec4 f[16];
varying vec4 v;
void main()
{
    int i = int(v.x);
    vec4 sum = vec4(float(g[i]), b[int(v.y)] ? 0.25 : 0.5, float(g[i + 3] - 2), 1.0);
    gl_FragColor = sum + vec4(vec3(t[int(v.z)]), 0.0) * f[i];
}
