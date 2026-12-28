// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A root by Newton's rule in 20 rounds at most, left by each pixel once a round changes little: it
// stays a loop. instructions-at-most 40
varying vec2 v;
void main()
{
    float a = abs(v.x) * 8.0 + 0.5, x = a;
    for (int i = 0; i < 20; i++) {
        float y = 0.5 * (x + a / x);
        if (abs(y - x) < 0.01)
            break;
        x = y;
    }
    gl_FragColor = vec4(x * 0.25, v.y, 0.0, 1.0);
}
