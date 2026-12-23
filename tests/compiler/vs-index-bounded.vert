#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An integer array read at 6 or at twice a number of at most 2: it reaches four of the 200 elements,
// seven without the stride and a hundred without the bound.
// vertex-instructions-at-most 140
uniform int table[200];
uniform float last;
attribute vec4 position;
varying vec4 color;

void main()
{
    vec4 q = position;
    int at;
    if (position.x > 0.25) {
        for (int k = 0; k < 40; k++) {
            if (q.y * float(k) > last)
                break;
            q = q * position.yzwx + vec4(0.25);
        }
        at = 6;
    } else {
        at = 2 * (int(position.y > 0.5) + int(position.z > 0.5));
    }
    gl_Position = position;
    color = q + vec4(float(table[at]));
}
