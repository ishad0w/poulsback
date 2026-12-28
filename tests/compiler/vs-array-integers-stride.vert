#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A float array that fills the scratch area of an instance but for 60 bytes, and an integer one
// that has no room beside it.
#define WRAP(k, n) ((k) - (k) / (n) * (n))
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    vec4 at[60];
    int number[16];
    for (int k = 0; k < 60; k++)
        at[k] = position * float(k);
    for (int k = 0; k < 16; k++)
        number[k] = k;
    for (int k = 0; k < count; k++) {
        at[WRAP(k * 5, 60)] += position.yzwx;
        number[WRAP(k, 16)] += k;
    }
    int from = int(clamp(abs(position.w) * 60.0, 0.0, 59.0));
    gl_Position = position;
    color = at[from] + vec4(number[WRAP(from, 16)]);
}
