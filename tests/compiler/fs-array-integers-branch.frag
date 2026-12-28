#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An integer array whose elements decide a branch, beside a float one, in nested loops: the float
// one alone goes to the scratch area, as a branch may not read a word from there.
uniform int n;
void main()
{
    vec4 at[5], coord = gl_TexCoord[0], sum = vec4(0.0);
    int seen[5];
    for (int k = 0; k < 5; k++) {
        at[k] = coord * float(k);
        seen[k] = 0;
    }
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            at[j] = at[j] * 0.5 + at[i].yzwx;
            if (seen[j] > 2) {
                sum += sin(at[i]) * exp(coord.x) + cos(at[j]);
                seen[j] = 0;
            } else {
                seen[j] += 1;
            }
        }
        sum += at[i];
    }
    gl_FragColor = sum;
}
