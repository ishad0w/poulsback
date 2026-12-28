// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 40 structures of a vec3 and an int, whose ints are read at an index. The program compiles with
// these read from the draw's copy, but leaves 2 words free only with them as selects.
// reserved-constants 2
varying vec4 at;
uniform int i;
struct F { float w; int b; };
uniform F f[4];
struct S { vec3 v; int a; };
uniform S s[40];
#define ONE(k) c = c * 0.75 + vec4(s[k].v, 1.0) * at.wzyx;
#define FOUR(k) ONE(k) ONE(k + 1) ONE(k + 2) ONE(k + 3)
void main()
{
    vec4 c = at;
    FOUR(0) FOUR(4) FOUR(8) FOUR(12) FOUR(16) FOUR(20) FOUR(24) FOUR(28) FOUR(32) FOUR(36)
    c *= float(s[int(clamp(float(i), 0.0, 39.0))].a);
    c *= float(f[int(clamp(at.x, 0.0, 3.0))].b) + f[int(clamp(at.x, 0.0, 3.0))].w;
    gl_FragColor = c;
}
