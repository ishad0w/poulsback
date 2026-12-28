// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop under a branch by pixel, in a loop that all pixels leave together: in each round of the
// outer loop the branch, and the uniform one inside it, become first exits of the inner loop. The
// branch round no loop stays.
uniform int n;
uniform float u;
varying vec4 v;
void main()
{
    float s = v.x;
    for (int k = 0; k < n; k++) {
        if (v.y > float(k) * 0.25) {
            if (u > 0.5)
                for (int i = 0; i < n; i++)
                    s = s * 0.75 + v.z;
            s += v.w;
        }
        if (s > 2.0)
            s -= 1.5;
    }
    gl_FragColor = vec4(s, v.yzw);
}
