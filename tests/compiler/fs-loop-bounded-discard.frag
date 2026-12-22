// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A per-pixel loop with a static bound (20) unrolls into selects; per-pixel flow would refuse
// the discard and the depth output after it.
varying vec4 v;
void main()
{
    float d = v.x;
    int k = int(v.y * 10.0);
    for (int i = 0; i < 20; i++) {
        if (i >= k)
            break;
        d = fract(d * 3.0);
    }
    if (d < 0.2)
        discard;
    gl_FragColor = vec4(d);
    gl_FragDepth = d;
}
