#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A Boolean array before a colour of its struct.
struct Lamp {
    bool lit[6];
    vec4 tint;
};
uniform Lamp lamp;
uniform int k;
attribute vec4 position;
varying vec4 color;

void main()
{
    int near = int(clamp(position.y * 6.0, 0.0, 5.0));
    vec4 c = lamp.tint;
    if (lamp.lit[k])
        c = c.wzyx;
    gl_Position = position;
    color = lamp.lit[near] ? c : c * 0.5;
}
