// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Two arrays of structures. The short one's integer, read at a pixel's index, becomes selects, as it
// lies beside a float. The integers of the long one, read at a uniform index from the draw's copy,
// keep its floats in the registers, and those are too many: it takes selects as well.
varying vec4 at;
uniform int i;
struct F { float w; int b; };
uniform F f[4];
struct S { vec3 v; int a; };
uniform S s[44];
#define ONE(k) c = c * 0.75 + vec4(s[k].v, 1.0) * at.wzyx;
#define FOUR(k) ONE(k) ONE(k + 1) ONE(k + 2) ONE(k + 3)
void main()
{
    vec4 c = at;
    FOUR(0) FOUR(4) FOUR(8) FOUR(12) FOUR(16) FOUR(20) FOUR(24) FOUR(28) FOUR(32) FOUR(36) FOUR(40)
    c *= float(s[int(clamp(float(i), 0.0, 43.0))].a);
    c *= float(f[int(clamp(at.x, 0.0, 3.0))].b) + f[int(clamp(at.x, 0.0, 3.0))].w;
    gl_FragColor = c;
}
