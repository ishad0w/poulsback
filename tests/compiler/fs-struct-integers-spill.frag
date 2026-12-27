// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// The same where the registers do not hold every constant: the floats that an integer read also
// selects stay in registers, others are read from the draw's copy.
struct Cell {
    float before;
    int step[8];
    float after;
};
uniform Cell cell;
uniform vec4 table[34];
uniform int k;
varying vec4 v;
void main()
{
    vec4 c = v * cell.before + vec4(float(cell.step[k]) + cell.after);
    c = c * v.yzwx + table[0];
    c = c * v.yzwx + table[1];
    c = c * v.yzwx + table[2];
    c = c * v.yzwx + table[3];
    c = c * v.yzwx + table[4];
    c = c * v.yzwx + table[5];
    c = c * v.yzwx + table[6];
    c = c * v.yzwx + table[7];
    c = c * v.yzwx + table[8];
    c = c * v.yzwx + table[9];
    c = c * v.yzwx + table[10];
    c = c * v.yzwx + table[11];
    c = c * v.yzwx + table[12];
    c = c * v.yzwx + table[13];
    c = c * v.yzwx + table[14];
    c = c * v.yzwx + table[15];
    c = c * v.yzwx + table[16];
    c = c * v.yzwx + table[17];
    c = c * v.yzwx + table[18];
    c = c * v.yzwx + table[19];
    c = c * v.yzwx + table[20];
    c = c * v.yzwx + table[21];
    c = c * v.yzwx + table[22];
    c = c * v.yzwx + table[23];
    c = c * v.yzwx + table[24];
    c = c * v.yzwx + table[25];
    c = c * v.yzwx + table[26];
    c = c * v.yzwx + table[27];
    c = c * v.yzwx + table[28];
    c = c * v.yzwx + table[29];
    c = c * v.yzwx + table[30];
    c = c * v.yzwx + table[31];
    c = c * v.yzwx + table[32];
    c = c * v.yzwx + table[33];
    gl_FragColor = c;
}
