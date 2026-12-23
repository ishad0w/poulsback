#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Four of 48 matrices for each vertex, at indices from an attribute; no branch.
// vertex-instructions-at-most 310
uniform mat4 bone[48];
uniform mat4 view;
attribute vec4 position;
attribute vec3 normal;
attribute vec4 weights;
attribute vec4 bones;
varying vec4 color;
void main()
{
    vec4 weight = abs(weights);
    vec3 place = vec3(0.0), across = vec3(0.0);
    for (int i = 0; i < 4; i++) {
        mat4 m = bone[int(abs(bones[i]) * 31.0)];
        place += (m * position).xyz * weight[i];
        across += mat3(m) * normal * weight[i];
    }
    gl_Position = view * vec4(place, 1.0);
    color = vec4(across, 1.0);
}
