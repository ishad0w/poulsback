// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The same with an indexed float array of the struct in a loop's condition, which makes every
// indexed uniform selects.
struct Cell {
    float before;
    int step[4];
    float table[4];
    float after;
};
uniform Cell cell;
uniform int k;
varying vec4 v;
void main()
{
    int at = int(clamp(float(k), 0.0, 3.0));
    float n = 0.0;
    for (int i = 0; i < 8; i++) {
        if (float(i) >= cell.table[at] * 4.0)
            break;
        n += 0.125;
    }
    gl_FragColor = vec4(n * cell.before, v.x * float(cell.step[at]), v.y + cell.after, cell.before);
}
