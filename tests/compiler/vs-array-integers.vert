#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Integer and Boolean arrays, and arrays in a struct, written and read at a run-time index and too
// large for registers: they go to the scratch area.
#define WRAP(k, n) ((k) - (k) / (n) * (n))
struct group {
    vec4 at[24];
    int number[8];
    float scale;
};
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    group g;
    int number[24];
    bool odd[24];
    g.scale = position.y;
    for (int k = 0; k < 24; k++) {
        number[k] = -7;
        odd[k] = false;
    }
    for (int k = 0; k < 8; k++) {
        g.at[k] = g.at[k + 8] = g.at[k + 16] = position * float(k);
        g.number[k] = 5;
    }
    for (int k = 0; k < count; k++) {
        number[WRAP(k * 5, 24)] = int(position.x * 8.0) - k * k;
        odd[WRAP(k * 3, 24)] = position.z * 4.0 > float(k);
        g.number[WRAP(k, 8)] += k;
    }
    int at = int(clamp(abs(position.w) * 24.0, 0.0, 23.0));
    gl_Position = position;
    color = g.at[at] * g.scale +
            vec4(number[at], g.number[WRAP(at, 8)], odd[at] ? 1.0 : 0.5, number[at] / 2);
}
