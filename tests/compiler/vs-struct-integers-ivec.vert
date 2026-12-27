#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An ivec2 array between a vec3 and a mat2 of its struct.
struct Grid {
    vec3 origin;
    ivec2 cell[4];
    mat2 turn;
};
uniform Grid grid;
attribute vec4 position;
varying vec4 color;

void main()
{
    int near = int(clamp(position.w * 4.0, 0.0, 3.0));
    gl_Position = vec4(grid.turn * position.xy + grid.origin.xy, grid.origin.z, 1.0);
    color = vec4(vec2(grid.cell[near]), grid.turn[1]);
}
