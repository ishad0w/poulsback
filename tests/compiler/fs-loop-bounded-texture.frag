// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (20) unrolls into selects; per-pixel flow would refuse
// the texture reads before and after it.
uniform sampler2D s;
varying vec4 v;
void main()
{
    vec4 c = texture2D(s, v.xy);
    float d = c.x;
    int k = int(v.y * 10.0);
    for (int i = 0; i < 20; i++) {
        if (i >= k)
            break;
        d = fract(d * 3.0);
    }
    gl_FragColor = texture2D(s, vec2(d, v.z)) * c;
}
