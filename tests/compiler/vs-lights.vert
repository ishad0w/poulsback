#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Eight lights in a loop that stays a loop, whose end the array itself gives: the loop's
// condition reads light_kind at the counter.
// vertex-instructions-at-most 264
uniform vec4 light_kind[8]; // x: which light, or the list's end; y: its reach; z: its cone
uniform vec4 light_place[8];
uniform vec4 light_axis[8];
uniform vec4 light_color[8];
uniform mat4 view;
attribute vec4 position;
attribute vec3 normal;
varying vec4 color;
void main()
{
    vec3 sum = vec3(0.1);
    for (int i = 0; i < 8; i++) {
        vec4 kind = light_kind[i];
        if (kind.x > 1.6)
            break;
        vec3 toward = light_axis[i].xyz;
        float fade = 1.0;
        if (kind.x > 0.0) { // a point light
            toward = light_place[i].xyz - position.xyz;
            float far = length(toward);
            toward /= far + 0.01;
            fade = max(0.0, 1.0 - far * abs(kind.y) * 0.25);
        }
        if (kind.x > 0.8) // a spot light
            fade *= smoothstep(kind.z - 0.5, kind.z + 0.5, dot(toward, light_axis[i].xyz));
        sum += light_color[i].rgb * (max(0.0, dot(normal, toward)) * fade);
    }
    gl_Position = view * position;
    color = vec4(sum, 1.0);
}
