#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An array of structs, each a float, an integer array and a vec2: both the struct and the array's
// element are chosen at run time, once by one index and once by two.
struct Bone {
    float weight;
    int parent[3];
    vec2 bend;
};
uniform Bone bone[4];
attribute vec4 position;
varying vec4 color;

void main()
{
    int which = int(clamp(position.x * 4.0, 0.0, 3.0));
    int step = int(clamp(position.y * 3.0, 0.0, 2.0));
    gl_Position = vec4(position.xy + bone[which].bend, bone[2].weight, 1.0);
    color = vec4(float(bone[1].parent[step]), float(bone[which].parent[2]),
                 float(bone[which].parent[step]), bone[1].bend.y);
}
