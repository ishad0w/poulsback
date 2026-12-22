#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Two reads the USE issues (coordinates at a varying's z and w, its x read too) before one
// wait: both are in flight on drc0 together (fs_emit.c wait_to_issue); two waits before.
// waits-at-most 1
varying vec4 t;
uniform sampler2D a, b;

void main()
{
    vec4 x = texture2D(a, t.zw), y = texture2D(b, t.zw);
    gl_FragColor = vec4(x.r * 1.7 + y.g * 2.3 - t.x, x.b * y.a * 3.1, 0.25, 1.0);
}
