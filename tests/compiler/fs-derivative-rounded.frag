// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A texture cut by a rounded box one pixel wide at its edge: the gradient of a distance beside a
// texture read whose own coordinate is the last varying read, and an integer uniform. fract keeps
// random inputs from saturating the coverage.
// instructions-at-most 28
varying vec4 v;
uniform sampler2D s;
uniform vec4 box;
uniform int inset;
void main()
{
    vec2 q = abs(v.zw) - box.xy + box.z + float(inset);
    float d = length(max(q, 0.0)) - box.z;
    float cover = fract(0.5 - d / max(fwidth(d), 0.0001));
    gl_FragColor = texture2D(s, v.xy) * cover;
}
