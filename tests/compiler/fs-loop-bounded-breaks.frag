// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (24), two per-pixel breaks and a continue, before a
// discard that per-pixel flow refuses: unrolled where Mesa's unroller takes it, else refused.
varying vec4 v;
void main()
{
    float d = v.x;
    int k = int(v.y * 12.0);
    for (int i = 0; i < 24; i++) {
        if (i >= k)
            break;
        if (d > 0.95)
            break;
        if (fract(d * 7.0) < 0.25) {
            d += 0.03;
            continue;
        }
        d = fract(d * 3.0 + 0.1);
    }
    if (d < 0.2)
        discard;
    gl_FragColor = vec4(d, v.z, 0.0, 1.0);
}
