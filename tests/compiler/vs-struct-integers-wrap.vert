#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An index three times a uniform, whose arithmetic may wrap: the selects then reach every integer of
// the struct, and the floats between them stay floats.
struct Walk {
    int stride[16];
    float pace;
    int turn[2];
    vec2 lean;
};
uniform Walk walk;
uniform int k;
attribute vec4 position;
varying vec4 color;

void main()
{
    gl_Position = vec4(position.xy * walk.pace + walk.lean, position.zw);
    color = vec4(float(walk.stride[3 * k]), float(walk.turn[1]), walk.pace, walk.lean.y);
}
