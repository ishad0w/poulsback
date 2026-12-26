// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An indexed uniform with a varying index in a quad program (an implicit-LOD texture read and a
// derivative): one fetch, which runs in the quad's invalid pixels too.
// instructions-at-most 29
uniform sampler2D s;
uniform vec4 table[4];
varying vec4 v;
void main()
{
    gl_FragColor = texture2D(s, v.xy) * table[int(v.z * 3.99)] + vec4(dFdx(v.w));
}
