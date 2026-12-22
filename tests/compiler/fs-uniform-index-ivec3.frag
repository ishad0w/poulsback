// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An ivec3 table (stride 3 dwords): selects over its elements.
// instructions-at-most 41
uniform ivec3 t[4];
uniform int k;
varying vec4 v;
void main(){ gl_FragColor = v * vec4(t[k], 1.0); }
