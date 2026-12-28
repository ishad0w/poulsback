// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An array of samplers read at an index by pixel, and once more at a uniform one: a read of each
// element and selects between them.
uniform sampler2D t[4];
uniform int n;
varying vec4 v;
void main()
{
    gl_FragColor = texture2D(t[int(v.z * 3.99)], v.xy) + 0.5 * texture2D(t[n], v.yx);
}
