// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// An array behind another member of the first uniform, read one element below its start in a round
// that no pixel reaches: three lanes lie before the uniform, the fourth is the member.
uniform struct {
    float before;
    vec4 cells[2];
} first;
uniform int n;
varying vec4 v;
void main()
{
    vec4 sum = v * first.before;
    for (int j = 0; j < 2; j++)
        if (j + n > 5)
            sum += first.cells[j - 1];
    gl_FragColor = sum;
}
