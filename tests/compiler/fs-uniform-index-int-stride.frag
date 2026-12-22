// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An integer table at a stride of 3 (3k + 1): selects over the stride's elements, the
// fragment NIR keeping no uniform variable to name a layout.
// instructions-at-most 18
uniform int t[8];
uniform int k;
varying vec4 v;
void main(){ gl_FragColor = v * float(t[3*k+1]); }
