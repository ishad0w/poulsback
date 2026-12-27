#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Floats on both sides of an integer array of their struct, which is read at a uniform's index and
// at a clamped one of the attribute: the floats keep their bits.
struct Level {
    float before;
    int step[6];
    float after;
};
uniform Level level;
uniform int k;
attribute vec4 position;
varying vec4 color;

void main()
{
    int own = int(clamp(position.x * 6.0, 0.0, 5.0));
    gl_Position = vec4(position.xy * level.before, position.z + level.after, 1.0);
    color = vec4(float(level.step[k]), float(level.step[own]), level.before, level.after);
}
