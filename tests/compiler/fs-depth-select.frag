// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A sprite shader's form: a nearly transparent fragment gets alpha 0 and the far
// depth instead of a discard, and is drawn blended (the colour phase after depthf).
// Both depths lie in 0..1, so no cut is added: instructions-at-most 23
uniform sampler2D tex;
varying vec2 tc;
varying vec4 col;
varying float vz;
void main()
{
    vec4 c = texture2D(tex, tc) * col;
    float depth = clamp(vz, 0.0, 1.0);
    if (c.a < 4.0 / 255.0) {
        c.a = 0.0;
        depth = 1.0;
    }
    gl_FragDepth = depth;
    gl_FragColor = c;
}
