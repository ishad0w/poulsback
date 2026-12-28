// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Members of two types, each read at an index: one copy of the array cannot hold both, so the
// integer is selects.
struct light { int kind; float power; };
uniform light lights[12];
varying vec4 v;
void main()
{
    int i = int(v.x);
    gl_FragColor = vec4(float(lights[i].kind), lights[i].power, v.zw);
}
