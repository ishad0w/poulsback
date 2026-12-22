// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The integer member of a struct array (stride 5 dwords): selects over its elements.
// instructions-at-most 18
struct S { float a; vec3 b; int c; };
uniform S s[3];
uniform int k;
varying vec4 v;
void main(){ gl_FragColor = v * float(s[k].c); }
