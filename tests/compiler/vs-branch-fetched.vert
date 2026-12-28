#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Branches decided by words that only a fetch reads: a loop that ends at a row of a large uniform
// array, one with a limit from another array, and a constant table. The program branches for each
// instance.
uniform vec4 rows[96];
uniform float limits[96];
uniform int pick;
attribute vec4 position;
varying vec4 color;
const float table[40] = float[40](
    1.0, 4.0, 2.0, 8.0, 5.0, 7.0, 0.0, 3.0, 1.0, 4.0, 2.0, 8.0, 5.0, 7.0, 0.0, 3.0,
    1.0, 4.0, 2.0, 8.0, 5.0, 7.0, 0.0, 3.0, 1.0, 4.0, 2.0, 8.0, 5.0, 7.0, 0.0, 3.0,
    1.0, 4.0, 2.0, 8.0, 5.0, 7.0, 0.0, 3.0);
void main()
{
    vec4 sum = vec4(0.0);
    float steps = 0.0;
    int at = int(mod(float(pick), 40.0));
    for (int k = 0; k < 96; k++) {
        if (rows[k].w > 0.5)
            break;
        sum += rows[k] * position.x;
    }
    for (float k = 0.0; k < min(limits[at], 9.0); k += 1.0) {
        steps = steps * 0.5 + position.y;
        if (steps > table[at])
            break;
    }
    gl_Position = position;
    color = sum + steps;
}
