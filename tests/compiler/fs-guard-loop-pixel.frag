// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop to a uniform bound that a pixel leaves by itself, under a branch by pixel with an else side
// that loops too: each condition becomes a first exit of its loop.
uniform int n;
varying vec4 v;
void main()
{
    float s = v.x;
    if (v.y > 0.3) {
        for (int i = 0; i < n; i++) {
            if (s > 2.0)
                break;
            s = s * 1.25 + v.z;
        }
        s += v.w;
    } else {
        for (int i = 0; i < n; i++) {
            if (s < -2.0)
                break;
            s = s * 1.5 - v.z;
        }
    }
    gl_FragColor = vec4(s, v.yzw);
}
