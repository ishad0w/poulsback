// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A fractal of 32 rounds at most, left by each pixel once its value has escaped, which is mostly
// soon: it stays a loop.
// instructions-at-most 45
varying vec2 v;
void main()
{
    vec2 c = v * vec2(3.0, 2.0) - vec2(2.2, 1.0);
    vec2 z = vec2(0.0);
    float n = 0.0;
    for (int i = 0; i < 32; i++) {
        if (dot(z, z) > 4.0)
            break;
        z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c;
        n += 1.0;
    }
    gl_FragColor = vec4(n * 0.03125, z * 0.25, 1.0);
}
