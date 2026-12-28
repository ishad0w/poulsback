#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Integer and Boolean arrays beside a float one, all written in a loop at a run-time index: the
// trees do not hold them, the scratch area takes all three.
#define WRAP(k, n) int(mod(float(k), float(n)))
uniform int count;
void main()
{
    int number[24];
    bool odd[24];
    vec4 at[11], coord = gl_TexCoord[0];
    for (int k = 0; k < 24; k++) {
        number[k] = -7;
        odd[k] = false;
    }
    for (int k = 0; k < 11; k++)
        at[k] = coord * float(k);
    for (int k = 0; k < count; k++) {
        number[WRAP(k * 5, 24)] = int(coord.x * 8.0) - k * k;
        odd[WRAP(k * 3, 24)] = coord.z * 4.0 > float(k);
        at[WRAP(k, 11)] += coord.yzwx;
    }
    int j = int(clamp(abs(coord.w) * 24.0, 0.0, 23.0));
    gl_FragColor = at[WRAP(j, 11)] + vec4(number[j], odd[j] ? 1.0 : 0.5, number[j] * 2, 0.0);
}
