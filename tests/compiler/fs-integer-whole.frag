// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Whole numbers that a sum follows. Were the truncation of x made as x - fract(x), a pass could
// regroup the sum to (x + 1) - fract(x), no whole number for many an x where x + 1 passes a
// power of two: an index would take the last element, and a compare would be false.
uniform int marks[20];
uniform float f[8];
uniform int n;
varying vec4 v;
void main()
{
    float x = v.x * v.y * 3.0 + 1.1;
    float mark = float(marks[int(clamp(x, 0.0, 18.0)) + 1]);
    float next = f[int(floor(clamp(x, 0.0, 6.0)) + 1.0)];
    float second = int(x) + 1 == 2 ? 1.0 : 0.0;
    int k = min(int(abs(x)) + 1, 7);
    gl_FragColor = vec4(mark, next + (k == n ? 100.0 : 0.0), second, float(int(x) + 1));
}
