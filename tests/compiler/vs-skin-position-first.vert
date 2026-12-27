#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Three of 24 matrices for each vertex, the whole position before the whole normal: every matrix
// lives until the normal has read it, in more than the 48 temporaries of a link's first steps.
// vertex-instructions-at-most 267
uniform mat4 view;
uniform mat4 bone[24];
attribute vec4 position;
attribute vec4 weights;
attribute vec4 bones;
attribute vec3 normal;
varying vec3 across;
void main()
{
    int a = int(abs(bones.x) * 15.0), b = int(abs(bones.y) * 15.0), c = int(abs(bones.z) * 15.0);
    vec4 place = weights.x * (bone[a] * position) + weights.y * (bone[b] * position) +
                 weights.z * (bone[c] * position);
    across = weights.x * (mat3(bone[a]) * normal) + weights.y * (mat3(bone[b]) * normal) +
             weights.z * (mat3(bone[c]) * normal);
    gl_Position = view * place;
}
