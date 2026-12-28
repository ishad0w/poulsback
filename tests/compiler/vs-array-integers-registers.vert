#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Integer and Boolean arrays that fit registers as they are read once each, beside values that
// leave no room for the accesses to a scratch area.
#define WRAP(k, n) ((k) - (k) / (n) * (n) + ((k) < (k) / (n) * (n) ? (n) : 0))
uniform int count;
attribute vec4 position;
varying vec4 color;
void main()
{
    int number[5];
    bool odd[24];
    float weight[24];
    for (int k = 0; k < 5; k++)
        number[k] = k * 3 - 4;
    for (int k = 0; k < 24; k++) {
        odd[k] = k > 2;
        weight[k] = position.x * float(k);
    }
    int at = int(position.x * 7.0);
    gl_Position = position;
    color = position + vec4(count, position.z, number[WRAP(at, 5)],
                            odd[WRAP(count, 24)] ? 1.0 : weight[14]);
}
