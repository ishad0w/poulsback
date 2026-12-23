#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Fog written as mix(fog colour, colour, factor) with a clamped factor: the colour word and the
// factor's pair, blended in bytes by the epilogue as GL's own fog is. The factor's range passes
// both clamps.
// instructions-at-most 2
uniform sampler2D tex;
uniform vec4 fog_colour;
varying float distance_to_eye;

void main()
{
    vec4 c = texture2D(tex, gl_TexCoord[0].xy);
    float f = clamp(1.0 - distance_to_eye * 0.75, 0.0, 1.0);
    gl_FragColor = vec4(mix(fog_colour.rgb, c.rgb, f), c.a);
}
