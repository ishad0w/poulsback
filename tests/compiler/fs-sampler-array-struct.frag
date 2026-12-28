// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Samplers in an array of structs, read at an index by pixel: each member's elements are units of
// their own that follow one another.
struct layer {
    sampler2D color;
    vec4 tint;
    sampler2D mask;
};
uniform layer layers[3];
varying vec4 v;
void main()
{
    int k = int(clamp(v.w * 1.7 + 0.1, 0.0, 1.0)) + 1;
    vec4 c = texture2D(layers[k].color, v.xy) * layers[k].tint;
    gl_FragColor = mix(texture2D(layers[2].color, v.yx), c, texture2D(layers[k].mask, v.xz).x);
}
