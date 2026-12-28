// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Two branches round a loop, a discard on their way and a value of the loop's rounds used behind it:
// only the pixels that take both run the loop, and only those that take the first may discard.
uniform int n;
varying vec4 v;
void main()
{
    float s = v.x, last = 0.5;
    if (v.y > 0.2) {
        if (v.w > 0.9)
            discard;
        if (v.z > 0.4) {
            for (int i = 0; i < n; i++) {
                last = s;
                if (s > 2.0)
                    break;
                s = s * 1.25 + v.z;
            }
            s -= last;
        }
        s *= 0.5;
    }
    gl_FragColor = vec4(s, last, v.yz);
}
