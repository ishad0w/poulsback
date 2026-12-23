#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Fog written as mix(colour, fog colour, amount) after a product, which Mesa fuses into the
// mix()'s sums: the same byte blend with the factor weighing the fog colour.
// instructions-at-most 2
uniform sampler2D tex, light;
uniform vec4 fog_colour;
varying float amount;

void main()
{
    vec4 c = texture2D(tex, gl_TexCoord[0].xy) * texture2D(light, gl_TexCoord[0].xy);
    gl_FragColor = vec4(mix(c.rgb, fog_colour.rgb, clamp(amount, 0.0, 1.0)), c.a);
}
