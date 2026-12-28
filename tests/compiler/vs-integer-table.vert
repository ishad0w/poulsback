#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Constant tables of integers and Booleans, indexed at run time: memory words the program converts.
#define ROW(n) n, 7 * n - 300, n * n, -n, 90000 + n, 3, 5 * n, 1 - n
#define ROWS(n) \
    ROW(n), ROW(n + 1), ROW(n + 2), ROW(n + 3), ROW(n + 4), ROW(n + 5), ROW(n + 6), ROW(n + 7)
#define BITS(a, b) a, b, b, a, b, a, a, a, b, b, a, b, a, b, b, a
const int table[256] = int[256](ROWS(0), ROWS(8), ROWS(16), ROWS(24));
const bool even[128] = bool[128](BITS(true, false), BITS(false, false), BITS(true, true),
                                 BITS(false, true), BITS(true, false), BITS(false, true),
                                 BITS(true, true), BITS(true, false));
attribute vec4 position;
varying vec4 color;
void main()
{
    gl_Position = position;
    color.x = float(table[int(abs(position.x) * 160.0)]);
    color.y = float(table[int(abs(position.y) * 160.0)] + table[3]);
    color.z = even[int(abs(position.z) * 80.0)] ? position.x : 2.0;
    color.w = even[int(abs(position.w) * 80.0)] ? 0.25 : position.y;
}
