// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// gl_FragDepth with a discard: the survivors feed back their own depth, a killed
// pixel none (pass type 5, the depthf predicated on the discard's keep predicate).
varying vec4 col;
varying float vz;
void main()
{
    if (col.a < 0.25)
        discard;
    gl_FragDepth = clamp(vz * 0.5 + 0.25, 0.0, 1.0);
    gl_FragColor = col;
}
