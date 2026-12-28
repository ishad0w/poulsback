#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// AND and OR of compares that nothing else reads are selects by a compare, which makes no 1.0 and
// 0.0 of its own.
// instructions-at-most 12
uniform vec4 a, b;
varying vec4 v;

void main()
{
    bool inside = v.x > a.x && v.x < a.y;
    bool beyond = v.y < b.x || v.y > b.y;
    gl_FragColor = vec4(inside ? v.z : a.z, beyond ? v.w : b.z,
                        inside && !beyond ? 0.75 : 0.25, 1.0);
}
