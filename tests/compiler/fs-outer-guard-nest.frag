// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A nest of loops of known rounds inside a per-pixel guard compiles with the guard as per-pixel flow
// round the loops, so no pass on the way may unroll them: the innermost alone would make it more
// than 800 instructions.
// instructions-at-most 60
varying vec4 v;
void main()
{
    vec4 c = v;
    if (v.x > 0.5) {
        for (int i = 0; i < 14; i++)
            for (int j = 0; j < 14; j++)
                for (int k = 0; k < 14; k++)
                    c = c.yzwx * 0.5 + v;
    }
    gl_FragColor = c;
}
