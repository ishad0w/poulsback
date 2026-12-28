// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop that each pixel leaves by itself under a uniform branch, with no static bound to unroll by:
// the branch becomes the loop's first exit.
uniform int n;
uniform float u;
varying vec4 v;
void main()
{
    float s = v.x;
    if (u > 0.5)
        for (int i = 0; i < n; i++) {
            if (s > 2.0)
                break;
            s = s * 1.25 + v.z;
        }
    gl_FragColor = vec4(s, v.yzw);
}
