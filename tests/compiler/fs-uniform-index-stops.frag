#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A gradient of eight stops, five floats each, clipped to a rounded rectangle. Every return holds
// the clip, which makes the loop too long to unroll, so its conditions read the stops at an index.
// Code motion computes the clip once, and the loop unrolls.
// instructions-at-most 391
uniform float stops[40];
uniform vec4 bounds, radii;
varying vec4 v;

vec4 color(int k)
{
    return vec4(stops[5 * k + 1], stops[5 * k + 2], stops[5 * k + 3], stops[5 * k + 4]);
}

// how much of the pixel at p lies in the ellipse of a corner
float inside(vec2 p, vec2 center, vec2 radius)
{
    if (radius == vec2(0.0))
        return 0.5;
    vec2 q = (p - center) / radius;
    return clamp(0.5 - (dot(q, q) - 1.0) / length(2.0 * q / radius), 0.0, 1.0);
}

float cover(vec2 p)
{
    vec2 low = bounds.xy + radii.xy, high = bounds.zw - radii.zw;
    if (p.x < bounds.x || p.y < bounds.y || p.x >= bounds.z || p.y >= bounds.w)
        return 0.0;
    if (p.x >= low.x && p.x <= high.x)
        return 1.0;
    if (p.y >= low.y && p.y <= high.y)
        return 1.0;
    float first = inside(p, low, radii.xy), last = inside(p, high, radii.zw);
    return p.x < low.x && p.y < low.y ? first : p.x > high.x && p.y > high.y ? last : 1.0;
}

void put(vec4 c)
{
    gl_FragColor = c * cover(gl_FragCoord.xy);
}

void main()
{
    float at = dot(v.xy, v.zw), next = stops[0];
    if (at < next) {
        put(color(0));
        return;
    }
    for (int i = 0; i < 7; i++) {
        float from = next;
        next = stops[5 * i + 5];
        if (at < next) {
            put(mix(color(i), color(i + 1), (at - from) / (next - from)));
            return;
        }
    }
}
