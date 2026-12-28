// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Structures of ints and bools read at indexes, all in the registers as selects: the literals that
// the selects compare with make the room, not a fetch of an int for each element.
// instructions-at-most 186
// waits-at-most 0
struct part { bvec2 on; int step; bvec4 mask; };
uniform part parts[12];
uniform bvec4 flags[5];
uniform int i, j;
varying vec4 v;
void main()
{
    vec4 sum = v * vec4(parts[int(clamp(float(j), 0.0, 11.0))].mask);
    sum += vec4(parts[int(clamp(float(i), 0.0, 11.0))].on, 1.0, 0.5) * v.wzyx;
    sum += float(parts[int(clamp(float(j * 2), 0.0, 11.0))].step) * v.yxwz;
    gl_FragColor = sum + vec4(flags[int(clamp(float(i + 1), 0.0, 4.0))]) * v.wzyx;
}
