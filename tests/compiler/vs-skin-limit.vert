#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Twelve of 48 matrices for each vertex, no loop: near the backend's instruction limit, every matrix
// column a fetch.
// vertex-instructions-at-most 879
uniform mat4 bone[48];
attribute vec4 position;
attribute vec3 normal;
attribute vec4 weights;
attribute vec4 bones;
varying vec4 color;
vec3 place, across;
void blend(float at, float weight)
{
    mat4 m = bone[int(abs(at) * 31.0)];
    place += (m * position).xyz * weight;
    across += mat3(m) * normal * weight;
}
void main()
{
    place = across = vec3(0.0);
    blend(bones.x, weights.x);
    blend(bones.y, weights.y);
    blend(bones.z, weights.z);
    blend(bones.w, weights.w);
    blend(position.x, bones.x);
    blend(position.y, bones.y);
    blend(position.z, bones.z);
    blend(position.w, bones.w);
    blend(normal.x, position.x);
    blend(normal.y, position.y);
    blend(normal.z, position.z);
    blend(weights.x, position.w);
    gl_Position = vec4(place, 1.0);
    color = vec4(across, 1.0);
}
