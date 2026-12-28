// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop of 125 rounds with two literals each once unrolled: more than the registers hold, and made
// where they are read they do not fit in the instructions. It stays a loop.
// instructions-at-most 60
varying vec4 v;
void main()
{
    float s = 0.0;
    for (int i = 0; i < 125; i++)
        s = s * 0.99 + sin(float(i) * v.x + float(i * i) * 0.001 + v.y) * v.w;
    gl_FragColor = vec4(s * 0.01);
}
