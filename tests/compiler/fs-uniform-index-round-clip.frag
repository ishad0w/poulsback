// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A clip to up to ten boxes with elliptic corners, each with a matrix of its own, tested in a loop
// that discards. The texture read makes it a quad program, and the backend refuses the selects over
// both arrays (temporaries): the arrays are fetched in the invalid pixels too.
// instructions-at-most 297
uniform sampler2D s;
uniform int count;
uniform vec4 box[30]; // x, y, width, height; the radii of the left corners; of the right corners
uniform mat4 to_box[10];
varying vec4 position;
varying vec2 st;

float inside(vec2 from_center, vec2 radius)
{
    vec2 q = from_center / radius;
    return clamp(0.5 - (dot(q, q) - 1.0) / length(2.0 * q / radius), 0.0, 1.0);
}

void main()
{
    vec4 color = texture2D(s, st);
    for (int i = 0; i < 10; i++) {
        if (i >= count)
            break;
        vec2 p = (to_box[i] * position).xy;
        // grown by constants, so that a test's small random numbers give boxes that hold most pixels
        vec4 b = box[3 * i], left = abs(box[3 * i + 1]) + 2.0, right = abs(box[3 * i + 2]) + 2.0;
        vec2 low = b.xy - 4.0, high = b.xy + b.zw + 4.0;
        float cover = 1.0;
        if (p.x < low.x || p.y < low.y || p.x > high.x || p.y > high.y)
            cover = 0.0;
        else if (p.x < low.x + left.x && p.y < low.y + left.y)
            cover = inside(p - low - left.xy, left.xy);
        else if (p.x < low.x + left.z && p.y > high.y - left.w)
            cover = inside(p - vec2(low.x + left.z, high.y - left.w), left.zw);
        else if (p.x > high.x - right.x && p.y < low.y + right.y)
            cover = inside(p - vec2(high.x - right.x, low.y + right.y), right.xy);
        else if (p.x > high.x - right.z && p.y > high.y - right.w)
            cover = inside(p - high + right.zw, right.zw);
        if (cover == 0.0)
            discard;
        color *= cover;
    }
    gl_FragColor = color;
}
