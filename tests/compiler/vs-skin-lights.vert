#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// vs-skin.vert and vs-lights.vert in one program: a large matrix array no branch reads beside the
// small one that ends the loop.
// vertex-instructions-at-most 552
uniform mat4 bone[48];
uniform vec4 light_kind[8]; // x: which light, or the list's end; y: its reach; z: its cone
uniform vec4 light_place[8];
uniform vec4 light_axis[8];
uniform vec4 light_color[8];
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
    vec3 sum = vec3(0.1);
    for (int i = 0; i < 8; i++) {
        vec4 kind = light_kind[i];
        if (kind.x > 1.6)
            break;
        vec3 toward = light_axis[i].xyz;
        float fade = 1.0;
        if (kind.x > 0.0) { // a point light
            toward = light_place[i].xyz - place;
            float far = length(toward);
            toward /= far + 0.01;
            fade = max(0.0, 1.0 - far * abs(kind.y) * 0.25);
        }
        if (kind.x > 0.8) // a spot light
            fade *= smoothstep(kind.z - 0.5, kind.z + 0.5, dot(toward, light_axis[i].xyz));
        sum += light_color[i].rgb * (max(0.0, dot(across, toward)) * fade);
    }
    gl_Position = view * vec4(place, 1.0);
    color = vec4(sum, 1.0);
}
