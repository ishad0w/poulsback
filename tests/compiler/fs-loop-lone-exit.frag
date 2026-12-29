#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A lone loop with an exit of its own beside its counter's: its values take no register more for a
// loop that no round enters.
// instructions-at-most 27
varying vec4 v;
void main()
{
    vec4 r = vec4(0.0);
    for (int k = 0; k < 64; k++) {
        r += v;
        if (r.x > 3.0)
            break;
    }
    gl_FragColor = r;
}
